#include "Bench.h"

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <exception>
#include <utility>

namespace {
using clk = std::chrono::steady_clock;

std::uint64_t now_us() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            clk::now().time_since_epoch())
            .count());
}
}  // namespace

// ONE SOURCE, MANY CARDS.
//
// A V4L2 capture node streams to one opener; the second card's worker would
// simply fail to start streaming. So the camera is opened once here, on its
// own thread, and each worker taps the newest frame. A FILE goes through the
// same bus for a different reason -- nothing stops N openers, but N decodes
// means N independent frame counters and N different pictures, which breaks
// the one assumption the Stream view makes. See BenchEngine::start().
//
// NEWEST WINS, NOTHING QUEUES. A card slower than the camera skips frames
// rather than falling behind, which keeps its End-to-End rate an honest
// measure of that card's pipeline instead of a backlog being drained. A card
// FASTER than the camera is capped at the camera's rate -- which is the real
// answer for a live stream, and the reason a cross-card comparison wants the
// File source instead (the C920 here caps the pipeline near 34 fps, against
// 5.8 ms of SAKURA-II inference).
class BenchEngine::FrameBus {
public:
    // `gate` makes the producer wait until a consumer has taken the current
    // frame before decoding the next.
    //
    // ON FOR A FILE, OFF FOR A CAMERA, AND THE ASYMMETRY IS THE POINT. A file
    // decodes as fast as the host allows, and with nobody to pace it a still
    // image loops at thousands of frames a second -- a core spent copying
    // ~900 kB over a frame no card will ever see, since every tap takes only
    // the newest. Gating makes the bus run at the FASTEST card's rate, which
    // is exactly the rate any frame gets used at.
    //
    // A camera must NOT be gated: `next()` already blocks at the capture rate,
    // and holding off the next read leaves frames ageing in the driver's queue,
    // so the "newest" frame would be one we chose not to collect. The spin that
    // gating cures cannot happen there in the first place.
    explicit FrameBus(std::unique_ptr<FrameSource> src, bool gate = false)
        : src_(std::move(src)), gate_(gate) {
        th_ = std::thread([this] { loop(); });
    }
    ~FrameBus() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        if (th_.joinable()) th_.join();
    }

    // Blocks until a frame newer than `seen` exists, then copies it out and
    // advances `seen`. False means the bus is shutting down or the source died.
    bool wait_for(std::uint64_t& seen, Frame& out) {
        std::unique_lock<std::mutex> lk(mu_);
        cv_.wait(lk, [&] { return stop_ || dead_ || seq_ > seen; });
        if (stop_ || (dead_ && seq_ <= seen)) return false;
        out = latest_;
        seen = seq_;
        // Releases a gated producer. The FIRST card to take a frame does it, so
        // the bus follows whichever card is fastest rather than the slowest.
        consumed_ = true;
        cv_.notify_all();
        return true;
    }

    std::string describe() const { return src_ ? src_->describe() : std::string(); }
    std::string note() const {
        std::lock_guard<std::mutex> lk(mu_);
        return note_;
    }

private:
    void loop() {
        Frame f;
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(mu_);
                // seq_ == 0 primes the first frame: nothing can have consumed
                // anything yet, and every card is still in load().
                if (gate_ && seq_ != 0)
                    cv_.wait(lk, [this] { return stop_ || consumed_; });
                if (stop_) return;
                consumed_ = false;
            }
            const bool ok = src_ && src_->next(f);
            std::lock_guard<std::mutex> lk(mu_);
            if (!ok) {
                dead_ = true;
                note_ = src_ ? src_->note() : "no source";
                if (note_.empty()) note_ = "capture ended";
                cv_.notify_all();
                return;
            }
            note_ = src_->note();
            latest_ = f;
            latest_.index = ++seq_;
            cv_.notify_all();
        }
    }

    std::unique_ptr<FrameSource> src_;
    std::thread th_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    Frame latest_;
    std::string note_;
    std::uint64_t seq_ = 0;
    bool dead_ = false;
    bool stop_ = false;
    const bool gate_ = false;      // wait for a consumer before producing
    bool consumed_ = false;
};

namespace {

// A worker's view of the shared camera, so everything downstream of here takes
// a plain FrameSource* and neither the runner nor the loop knows the camera is
// shared.
class BusTap : public FrameSource {
public:
    explicit BusTap(std::shared_ptr<BenchEngine::FrameBus> bus)
        : bus_(std::move(bus)) {}
    bool next(Frame& out) override {
        return bus_ && bus_->wait_for(seen_, out);
    }
    std::string describe() const override {
        return bus_ ? bus_->describe() : std::string("camera");
    }
    std::string note() const override {
        return bus_ ? bus_->note() : std::string();
    }

private:
    std::shared_ptr<BenchEngine::FrameBus> bus_;
    std::uint64_t seen_ = 0;
};

std::unique_ptr<FrameSource> make_source(const SourceSpec& spec) {
    switch (spec.kind) {
        case SourceKind::File:   return make_file_source(spec.file);
        case SourceKind::Camera: break;  // the engine's bus, never per worker
        case SourceKind::Synthetic: break;
    }
    return make_synthetic_source();
}

}  // namespace

// A worker owns one device for the duration of a run. `frames` is the only
// thing the GUI thread reads on the hot path.
struct BenchEngine::Worker {
    BenchItem item;
    double target_fps = 0.0;
    ApiMode mode = ApiMode::Sync;

    std::atomic<std::uint64_t> frames{0};
    std::atomic<int> state{static_cast<int>(State::Loading)};
    std::atomic<bool> stop_flag{false};

    std::mutex info_mu;   // guards error/detail, written once by the worker
    std::string error;
    std::string detail;
    std::string source;

    // Where this worker's bytes come from. Owned per worker, except for the
    // camera, where it is a tap on the engine's shared bus. Declared BEFORE
    // `th` so it is still alive while the thread is being joined.
    std::unique_ptr<FrameSource> src;

    // End-to-End accounting. Running totals in microseconds, read by the GUI
    // as deltas -- the same trick the frame counter uses, so the hot path
    // stays a handful of relaxed stores and never a lock.
    std::atomic<std::uint64_t> cap_us{0}, pre_us{0}, post_us{0}, tot_us{0};
    std::atomic<std::uint64_t> det_count{0}, e2e_frames{0};
    bool e2e = false;              // set before the loop, read after
    BenchEngine* owner = nullptr;  // for the display slot only

    std::thread th;
    std::uint64_t last_frames = 0;  // GUI-thread only, for the rate delta
    std::uint64_t last_cap = 0, last_pre = 0, last_post = 0, last_tot = 0;
    std::uint64_t last_det = 0, last_e2e = 0;

    void set_failed(const std::string& msg) {
        {
            std::lock_guard<std::mutex> lk(info_mu);
            error = msg;
        }
        state.store(static_cast<int>(State::Failed), std::memory_order_release);
    }

    void run() {
        // Staggered start. Wait BEFORE make_runner(): the point is that this
        // card's device is not touched at all until its turn, so the load and
        // its inrush happen alone. Polled rather than slept whole so Stop is
        // honoured within 50 ms instead of after the full delay.
        if (item.start_delay_s > 0.0) {
            state.store(static_cast<int>(State::Waiting), std::memory_order_release);
            const auto until = clk::now() + std::chrono::duration_cast<clk::duration>(
                                   std::chrono::duration<double>(item.start_delay_s));
            while (clk::now() < until) {
                if (stop_flag.load(std::memory_order_relaxed)) return;
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            state.store(static_cast<int>(State::Loading), std::memory_order_release);
        }

        std::string err;
        std::unique_ptr<BenchRunner> runner = make_runner(item.accel, mode, &err);
        if (!runner) { set_failed(err.empty() ? "backend unavailable" : err); return; }

        e2e = item.mode == BenchMode::EndToEnd;

        if (src) {
            runner->set_input_provider(src.get());
            std::lock_guard<std::mutex> lk(info_mu);
            source = src->describe();
        }

        try {
            runner->configure(item);
            runner->load(item.members);
        } catch (const std::exception& e) {
            set_failed(e.what());
            return;
        } catch (...) {
            set_failed("unknown error while loading");
            return;
        }

        // Asked AFTER load, because every runner answers it from the artifact
        // it has actually opened: the question is whether the thing it opened
        // takes an 8-bit RGB frame, which only the loaded tensor shapes know.
        //
        // IT IS NO LONGER ABOUT THE OUTPUT (2026-12-28). It used to refuse any
        // artifact with no decodable head, which cost every classifier, every
        // embedder and all three SCRFDs a mode they can genuinely be measured
        // in. A head this host cannot decode now simply yields no boxes.
        //
        // This still FAILS THE CARD rather than quietly running model-only: a
        // run that silently measured a different thing on one card is exactly
        // the row that gets compared against the others later. Other cards in
        // the run are unaffected.
        if (e2e && !runner->supports_e2e()) {
            set_failed("no End-to-End path for this model on this card "
                       "(its input is not an 8-bit RGB image, so there is "
                       "nothing to letterbox a frame into)");
            return;
        }

        {
            std::lock_guard<std::mutex> lk(info_mu);
            detail = runner->describe();
        }
        state.store(static_cast<int>(State::Running), std::memory_order_release);

        // Pacing uses absolute deadlines off a fixed origin so a target rate
        // doesn't drift. If the device can't keep up and we fall far behind,
        // the origin is rebased — otherwise a temporary stall would be repaid
        // as a burst of un-paced frames once it clears.
        const double period = target_fps > 0.0 ? 1.0 / target_fps : 0.0;
        auto origin = clk::now();
        std::uint64_t n = 0, since_origin = 0;

        if (e2e) { run_e2e(*runner, period); return; }

        while (!stop_flag.load(std::memory_order_relaxed)) {
            // What one call retires. Always 1 except on a fixed-batch Axelera
            // artifact, where the model is compiled for a batch of N and one
            // invocation genuinely produces N results. Pacing advances by the
            // same amount, so a target frame rate stays a *frame* rate rather
            // than becoming an invocation rate on those models.
            unsigned retired = 0;
            try {
                retired = runner->run_frame();
            } catch (const std::exception& e) {
                set_failed(e.what());
                return;
            } catch (...) {
                set_failed("unknown error during inference");
                return;
            }
            if (retired == 0) retired = 1;  // a runner that forgot to report
            n += retired;
            since_origin += retired;
            frames.store(n, std::memory_order_relaxed);

            if (period > 0.0) {
                const auto deadline =
                    origin + std::chrono::duration_cast<clk::duration>(
                                 std::chrono::duration<double>(since_origin * period));
                const auto now = clk::now();
                if (now < deadline) {
                    std::this_thread::sleep_until(deadline);
                } else if (now - deadline > std::chrono::seconds(1)) {
                    origin = now;          // can't keep up — stop accumulating debt
                    since_origin = 0;
                }
            }
        }
        state.store(static_cast<int>(State::Stopped), std::memory_order_release);
    }

    // The End-to-End loop. Four spans per frame, and the split is the point:
    // capture, pre-process, the vendor call, post-process. Only three are
    // timed -- the vendor call is what is left of the total, which avoids
    // charging it with the clock reads around it.
    void run_e2e(BenchRunner& runner, double period) {
        Frame f;
        Detections dets;
        ClassResult top;
        StageTimes st;
        auto origin = clk::now();
        std::uint64_t n = 0, since_origin = 0;

        while (!stop_flag.load(std::memory_order_relaxed)) {
            const std::uint64_t t0 = now_us();
            if (!src || !src->next(f)) {
                // A finished file never gets here (file sources loop), so this
                // is a camera that went away or a path that would not open.
                std::string why = src ? src->note() : std::string();
                set_failed(why.empty() ? "the input source stopped" : why);
                return;
            }
            const std::uint64_t t1 = now_us();

            unsigned retired = 0;
            st = StageTimes{};
            dets.clear();
            top = ClassResult{};
            try {
                retired = runner.run_frame_e2e(f, dets, top, st);
            } catch (const std::exception& e) {
                set_failed(e.what());
                return;
            } catch (...) {
                set_failed("unknown error during inference");
                return;
            }
            const std::uint64_t t2 = now_us();
            if (retired == 0) retired = 1;

            cap_us.fetch_add(t1 - t0, std::memory_order_relaxed);
            pre_us.fetch_add(static_cast<std::uint64_t>(st.pre_us),
                             std::memory_order_relaxed);
            post_us.fetch_add(static_cast<std::uint64_t>(st.post_us),
                              std::memory_order_relaxed);
            tot_us.fetch_add(t2 - t0, std::memory_order_relaxed);
            det_count.fetch_add(dets.size(), std::memory_order_relaxed);
            e2e_frames.fetch_add(1, std::memory_order_relaxed);

            n += retired;
            since_origin += retired;
            frames.store(n, std::memory_order_relaxed);

            // EVERY End-to-End card publishes: the view composites them.
            if (owner) owner->publish_display(item.accel, f, dets, top);

            if (period > 0.0) {
                const auto deadline =
                    origin + std::chrono::duration_cast<clk::duration>(
                                 std::chrono::duration<double>(since_origin * period));
                const auto now = clk::now();
                if (now < deadline) {
                    std::this_thread::sleep_until(deadline);
                } else if (now - deadline > std::chrono::seconds(1)) {
                    origin = now;
                    since_origin = 0;
                }
            }
        }
        state.store(static_cast<int>(State::Stopped), std::memory_order_release);
    }
};

BenchEngine::BenchEngine() = default;

BenchEngine::~BenchEngine() {
    stop();
    // Give a clean shutdown a moment, but never hang exit on a wedged device:
    // the reaper is detached and the Worker objects outlive us via shared_ptr.
    for (int i = 0; i < 40 && pending_stops_->load() > 0; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

void BenchEngine::start(const std::vector<BenchItem>& items, double target_fps) {
    stop();
    if (items.empty()) return;

    target_fps_ = target_fps;
    workers_.clear();
    series_.clear();
    workers_.reserve(items.size());
    series_.reserve(items.size());

    // The source is per RUN, not per card (there is one input), so the first
    // item decides it -- ControlPanel::selection() gives every item the same
    // spec. Camera AND File are opened ONCE here and shared; see FrameBus.
    //
    // THE FILE WAS NOT SHARED UNTIL 2026-12-28, AND THAT BROKE TWO THINGS
    // SILENTLY. Each card built its own FileSource, so each had its OWN
    // `Frame::index` counter and its own decode position: the indices were not
    // comparable across cards, which is the one assumption the Stream view
    // rests on -- a fast card's counter simply ran ahead, and every other card
    // was declared behind by a number that meant nothing. Worse, the cards were
    // not even looking at the same picture, so "four cards' opinions of one
    // frame" was not what a File run showed. The camera was shared from the
    // start only because V4L2 physically refuses a second opener; nothing
    // forced the issue for a file.
    //
    // SYNTHETIC IS DELIBERATELY NOT SHARED. Its whole contract is that the
    // bytes reaching the device are bit-identical to what fill_pattern() wrote
    // (frame_source.h), which `prime_raw()` does per runner; routing it through
    // a bus would change what every existing measurement was taken with.
    bus_.reset();
    const SourceSpec& spec = items.front().source;
    if (spec.kind == SourceKind::Camera) {
        const auto cams = enumerate_cameras();
        const CameraInfo* cam = find_camera(cams, spec.camera_bus);
        // Fall back to the first capture device rather than to /dev/video0 by
        // name: node numbers move, so "video0" is not the same camera twice.
        if (!cam && !cams.empty()) cam = &cams.front();
        if (cam) bus_ = std::make_shared<FrameBus>(make_camera_source(*cam, 640, 480));
    } else if (spec.kind == SourceKind::File) {
        bus_ = std::make_shared<FrameBus>(make_file_source(spec.file),
                                          /*gate=*/true);
    }

    for (const auto& it : items) {
        auto w = std::make_unique<Worker>();
        w->item = it;
        w->owner = this;
        if (bus_) {
            w->src = std::make_unique<BusTap>(bus_);
        } else if (spec.kind == SourceKind::Camera) {
            // Asked for a camera and there is none. Say so on the card rather
            // than silently substituting the synthetic pattern, which would
            // read as a working stream at an impossible frame rate.
            w->src.reset();
        } else {
            w->src = make_source(spec);
        }

        // The runner sees the target too: a backend whose producer free-runs
        // has to pace at submission, because this loop's sleep only slows the
        // counter. See bench_pacer.h.
        w->item.target_fps = target_fps;
        w->target_fps = target_fps;
        w->mode = it.api_mode;

        Series s;
        s.label = it.label;
        s.accel = it.accel;
        s.state = it.start_delay_s > 0.0 ? State::Waiting : State::Loading;
        series_.push_back(std::move(s));

        Worker* raw = w.get();
        workers_.push_back(std::move(w));
        // Started last so the Worker is fully constructed and owned first.
        raw->th = std::thread([raw] { raw->run(); });
    }
    active_ = true;
}

void BenchEngine::stop() {
    for (auto& w : workers_) w->stop_flag.store(true, std::memory_order_relaxed);

    // Hand the workers to a detached reaper rather than joining here. `stop_flag`
    // is only tested between frames, so a worker blocked inside a vendor SDK
    // call — HailoRT's ioctl, DXRT's message queue, MemryX's driver open — would
    // otherwise hold the caller forever. This used to be the GUI thread, so one
    // wedged device froze the whole window on "Stop benchmark".
    if (!workers_.empty()) {
        auto orphans = std::make_shared<std::vector<std::unique_ptr<Worker>>>(
            std::move(workers_));
        auto pending = pending_stops_;
        pending->fetch_add(static_cast<int>(orphans->size()));
        std::thread([orphans, pending] {
            for (auto& w : *orphans) {
                if (w->th.joinable()) w->th.join();
                pending->fetch_sub(1);
            }
        }).detach();
    }
    workers_.clear();
    // Drop the shared camera LAST-ish: the workers have been signalled but the
    // reaper may still be joining them, and a BusTap only reads through the
    // shared_ptr it holds, so the bus outlives this reset if anyone still has
    // a tap. Releasing our reference is what eventually closes the node.
    bus_.reset();
    {
        std::lock_guard<std::mutex> lk(display_mu_);
        for (auto& r : display_ring_) r.reset();
        display_ring_next_ = 0;
        for (auto& slot : display_dets_) slot = DetSlot{};
        display_seq_ = 0;
        display_taken_ = 0;
    }
    // Series are kept so the UI can still show why a run failed, but their
    // live numbers drop to zero: an idle card does zero frames per second.
    for (auto& s : series_) {
        if (s.state != State::Failed) s.state = State::Stopped;
        s.fps = 0.0;
        s.fps_per_w = 0.0;
        // Zero this too: with the traces never reset, a retained value would
        // keep drawing as a flat line and read as an ongoing measurement.
        s.joules_per_frame = 0.0;
    }
    active_ = false;
}

void BenchEngine::sample(double dt_s, const double watts[kAccelCount]) {
    if (dt_s <= 0.0) dt_s = 1.0;

    for (size_t i = 0; i < workers_.size() && i < series_.size(); ++i) {
        Worker& w = *workers_[i];
        Series& s = series_[i];

        s.state = static_cast<State>(w.state.load(std::memory_order_acquire));
        if (s.state == State::Failed || s.detail.empty() || s.source.empty()) {
            std::lock_guard<std::mutex> lk(w.info_mu);
            if (s.state == State::Failed) s.error = w.error;
            if (s.detail.empty()) s.detail = w.detail;
            if (s.source.empty()) s.source = w.source;
        }

        const std::uint64_t now = w.frames.load(std::memory_order_relaxed);
        const std::uint64_t delta = now - w.last_frames;
        w.last_frames = now;
        s.frames = now;
        s.fps = (s.state == State::Running) ? static_cast<double>(delta) / dt_s : 0.0;

        // Both efficiency views are raw per-sample figures, and both need the
        // watts of the card that produced the frames — a card with no power
        // sensor gets neither. They are exact reciprocals of one another;
        // having both is a units choice, not two different measurements.
        const double p = watts[accel_index(s.accel)];
        const bool have_power = !std::isnan(p) && p > 0.0;
        s.fps_per_w = have_power ? s.fps / p : 0.0;
        s.joules_per_frame = (have_power && s.fps > 0.0) ? p / s.fps : 0.0;

        // The stage split, as per-frame means over THIS interval. Deltas, like
        // the frame counter, so a long run cannot drift and a stalled card
        // reports zeros rather than its last good average.
        s.e2e = w.e2e;
        if (w.e2e) {
            const std::uint64_t ef = w.e2e_frames.load(std::memory_order_relaxed);
            const std::uint64_t d = ef - w.last_e2e;
            const std::uint64_t cap = w.cap_us.load(std::memory_order_relaxed);
            const std::uint64_t pre = w.pre_us.load(std::memory_order_relaxed);
            const std::uint64_t pst = w.post_us.load(std::memory_order_relaxed);
            const std::uint64_t tot = w.tot_us.load(std::memory_order_relaxed);
            const std::uint64_t det = w.det_count.load(std::memory_order_relaxed);
            if (d > 0) {
                const double n = static_cast<double>(d);
                s.capture_ms = (cap - w.last_cap) / n / 1000.0;
                s.pre_ms     = (pre - w.last_pre) / n / 1000.0;
                s.post_ms    = (pst - w.last_post) / n / 1000.0;
                s.total_ms   = (tot - w.last_tot) / n / 1000.0;
                // Derived, never timed: what the total has left after the three
                // host stages is the vendor call.
                s.infer_ms = s.total_ms - s.capture_ms - s.pre_ms - s.post_ms;
                if (s.infer_ms < 0.0) s.infer_ms = 0.0;
                s.boxes = (det - w.last_det) / n;
            } else {
                s.capture_ms = s.pre_ms = s.post_ms = 0.0;
                s.total_ms = s.infer_ms = s.boxes = 0.0;
            }
            w.last_e2e = ef;
            w.last_cap = cap;
            w.last_pre = pre;
            w.last_post = pst;
            w.last_tot = tot;
            w.last_det = det;
        }
    }
}

void BenchEngine::publish_display(Accel a, const Frame& f, const Detections& d,
                                  const ClassResult& top) {
    std::lock_guard<std::mutex> lk(display_mu_);
    DetSlot& slot = display_dets_[accel_index(a)];
    slot.dets = d;
    slot.top = top;
    slot.at = f.index;
    slot.used = true;
    // Keep the frame itself only once per index: several cards report the same
    // index, and copying a 900 kB frame per card per frame would be the most
    // expensive thing on this path.
    std::shared_ptr<const Frame> held;
    for (const auto& r : display_ring_)
        if (r && r->index == f.index) { held = r; break; }
    if (!held) {
        held = std::make_shared<const Frame>(f);
        display_ring_[display_ring_next_] = held;
        display_ring_next_ = (display_ring_next_ + 1) % kDisplayRing;
    }
    slot.frame = std::move(held);
    ++display_seq_;
}

bool BenchEngine::take_display(DisplayFrame& out) {
    std::lock_guard<std::mutex> lk(display_mu_);
    if (display_seq_ == display_taken_) return false;
    display_taken_ = display_seq_;

    // THE NEWEST FRAME ANY CARD HAS FINISHED. It used to be the newest frame
    // EVERY card had reached -- the minimum index -- which paced the whole view
    // off the slowest card and reported every faster one as "catching up",
    // the exact inverse of what was happening. A card is never made to wait
    // for another card now, and nothing queues: `FrameBus` hands out only the
    // latest frame, so a slow card has already dropped whatever it missed.
    std::uint64_t newest = 0;
    for (int i = 0; i < kAccelCount; ++i) {
        const DetSlot& slot = display_dets_[i];
        if (slot.used && slot.at > newest) newest = slot.at;
    }

    std::shared_ptr<const Frame> pick;
    for (const auto& r : display_ring_) {
        if (!r) continue;
        if (r->index == newest) { pick = r; break; }
        if (!pick || r->index > pick->index) pick = r;
    }
    if (!pick) return false;

    out.frame = pick;
    out.seq = display_seq_;
    out.cards.clear();
    for (int i = 0; i < kAccelCount; ++i) {
        const DetSlot& slot = display_dets_[i];
        if (!slot.used) continue;
        CardDets cd;
        cd.accel = accel_at(i);
        cd.at = slot.at;
        cd.dets = slot.dets;                 // ALWAYS: a card is never blanked
        cd.top = slot.top;
        // Its own picture when the ring still holds it -- which is what the
        // per-card window draws, so that window is never stale at all. The
        // combined window reports the gap as a number instead.
        cd.frame = slot.frame ? slot.frame : pick;
        cd.behind = slot.at < out.frame->index
                        ? static_cast<int>(out.frame->index - slot.at)
                        : 0;
        out.cards.push_back(std::move(cd));
    }
    return true;
}
