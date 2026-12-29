// The benchmark engine: one worker thread per card, each looping inference on
// its own device as fast as it can (or paced to a target frame rate).
//
// Deliberately kept off the GUI thread and lock-free on the hot path: a worker
// only ever bumps a free-running atomic frame counter, and the GUI derives the
// frame rate from that counter's delta on its 1 Hz tick.
//
// The independence has to hold in BOTH directions, and originally it did not.
// No worker waits on the UI — but `stop()` used to join the workers, so a card
// wedged inside a vendor SDK call froze the whole window on "Stop benchmark".
// `stop()` now signals and returns; a detached reaper does the joining.
//
// No GTK dependency.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "Catalog.h"
#include "frame_source.h"
#include "postprocess_yolo.h"

#include <stdexcept>

// `enum class ApiMode` lives in Catalog.h — BenchItem carries it per card.

const char* api_mode_name(ApiMode m);
// True when the backend implements `m` with a native SDK API.
bool api_mode_is_native(Accel a, ApiMode m);
// Short qualifier for the legend when a mode is not native, else "".
const char* api_mode_note(Accel a, ApiMode m);
// True when the vendor ships BOTH a blocking and an async inference API, i.e.
// when offering the user a choice is honest. False for Axelera and Qualcomm,
// whose runtimes have no async inference entry point at all.
bool accel_has_both_api_modes(Accel a);
// The mode a card's row starts in. Async wherever it is the faster path, which
// is every card but Axelera — see bench_runners.cpp.
ApiMode accel_default_api_mode(Accel a);
// True when this card has an End-to-End path. Asked by the panel before any
// device exists, so it is a table rather than a runner query -- see
// bench_runners.cpp for what each missing card needs first.
bool accel_has_e2e(Accel a);
// For a card with only one mode: the mode it always runs, and why, e.g.
// "Sync only - the runtime has no async inference API". Empty when the card
// has both.
const char* accel_sole_api_mode_note(Accel a);

// One backend's inference loop, minus the threading. Implemented per SDK in
// bench_<backend>.cpp and compiled out when that SDK is absent.
//
// Lifetime note: a runner is created, used and destroyed entirely on its own
// worker thread — several of these SDKs keep thread-affine state.
class BenchRunner {
public:
    virtual ~BenchRunner() = default;

    // Per-card settings from the accelerator tabs (Axelera streams, MemryX
    // clock). Applied before load(); default is "leave the device alone".
    virtual void configure(const BenchItem&) {}

    // Open the device and load every stage. Throws std::runtime_error on
    // failure (message goes to the UI verbatim).
    virtual void load(const std::vector<BenchMember>& members) = 0;

    // Retire at least one benchmark frame: every stage, `reps` times each, in
    // order. An async runner keeps its pipeline full and blocks until a frame
    // *completes*, so the engine's counter stays honest in both modes.
    //
    // **Returns the number of frames actually retired**, which is 1 for every
    // backend except a fixed-batch Axelera artifact: those are compiled for a
    // batch of N and one invocation genuinely produces N results, so counting
    // the call rather than the frames under-reports throughput by exactly N.
    // Return only what the device really completed — never a padded or assumed
    // count, or the frame rate stops being a measurement.
    virtual unsigned run_frame() = 0;

    // Short description of what got loaded (input geometry), for the status
    // line — e.g. "640x640x3 uint8".
    virtual std::string describe() const { return {}; }

    // ---- Stream mode -------------------------------------------------------
    //
    // THE MODEL-ONLY PATH ABOVE IS DELIBERATELY UNTOUCHED BY ALL OF THIS. Both
    // of these default to "not supported", so a backend that has not been
    // taught End-to-End keeps behaving exactly as it did and the engine simply
    // declines to offer it that mode. That is what protects every figure in
    // docs/reports/accel-compare from this feature.

    // True when this runner can take a frame in and give detections out.
    // Phase 1 (2026-12-20): Hailo, DeepX and the SAKURA-II. MemryX and Axelera
    // need a full DFL decode and an unpad/dequant respectively — see
    // postprocess_yolo.h.
    virtual bool supports_e2e() const { return false; }

    // Fill the device's input buffer once at load() from this provider rather
    // than from fill_pattern() directly. Called before load(); ignoring it is
    // legal and means "synthetic", which is what every runner did before.
    //
    // The provider is owned by the engine and outlives the runner.
    virtual void set_input_provider(FrameSource*) {}

    // Retire exactly one frame END TO END: pre-process `in`, run, post-process
    // into `out` and `top`. Same contract as run_frame() about what it may
    // return -- report only frames the device really completed.
    //
    // TWO OUTPUTS BECAUSE THERE ARE TWO KINDS OF ANSWER, and a model produces
    // one or the other: `out` is boxes (a YOLOv8 head), `top` is a class
    // ranking (a classifier). Both empty is legitimate -- an embedder has
    // neither, and the frame was still captured, pre-processed and inferred,
    // which is what this mode measures.
    //
    // `stage_us` receives the host-side split (pre, post) so the per-stage
    // timing can separate the accelerator from this host's data preparation;
    // the engine times capture and the total itself.
    virtual unsigned run_frame_e2e(const Frame& in, Detections& out,
                                   ClassResult& top, StageTimes& stage_us) {
        (void)in; (void)out; (void)top; (void)stage_us;
        throw std::runtime_error("this backend has no End-to-End path");
    }
};

// Returns nullptr when the backend was not compiled in; *err says why.
std::unique_ptr<BenchRunner> make_runner(Accel a, ApiMode mode, std::string* err);

// Host-side environment some backends need before any worker starts (today:
// putting Axelera's RISC-V toolchain on PATH). Call once from the main thread —
// it uses setenv(), which must not race with the workers' getenv().
void prepare_backend_environment();

class BenchEngine {
public:
    // Waiting: a staggered start has not reached this card's turn yet — no
    // runner exists and the device has not been touched. Appended, not
    // inserted, so the existing values keep their numbers.
    enum class State { Idle, Loading, Running, Failed, Stopped, Waiting };

    // One running (or failed) benchmark: a subject on a card.
    struct Series {
        std::string label;  // subject name, e.g. "YOLOv8s"
        Accel accel = Accel::Hailo;
        State state = State::Idle;
        std::string error;    // set when state == Failed
        std::string detail;   // runner->describe(), once loaded

        double fps = 0.0;               // most recent sampled rate
        std::uint64_t frames = 0;       // frames since start
        double fps_per_w = 0.0;  // instantaneous fps / watts
        // Raw per-sample energy cost: this second's watts / this second's fps.
        // SI joules; the UI shows millijoules, the readable scale for these
        // parts. Unlike every other series on screen, LOWER IS BETTER.
        double joules_per_frame = 0.0;

        // ---- End-to-End only; all zero in ModelOnly ------------------------
        //
        // Per-frame means over the last sample interval, in MILLISECONDS. They
        // are what makes an End-to-End figure readable: the first measurement
        // taken this way showed capture costing 29 ms against 5.8 ms of
        // SAKURA-II inference, i.e. the pipeline was camera-bound and the
        // cards' own numbers were invisible in the total.
        //
        // `infer_ms` is DERIVED (total - capture - pre - post), not timed: the
        // vendor call is the one span left over, and timing it separately
        // would double-count the clock reads. Say "derived" when quoting it.
        bool e2e = false;
        double total_ms = 0.0;
        double capture_ms = 0.0;
        double pre_ms = 0.0;
        double post_ms = 0.0;
        double infer_ms = 0.0;
        double boxes = 0.0;        // mean detections per frame, after NMS
        std::string source;        // FrameSource::describe(), once opened
    };

    // The newest annotated frame, for the Stream view.
    //
    // EVERY CARD CARRIES ITS OWN LATEST FRAME, and that is the whole design.
    // It was one shared image chosen as the newest frame EVERY card had
    // reached, i.e. the MINIMUM index across cards -- which pinned the whole
    // view to the slowest card and left every faster one labelled "catching
    // up" while it was in fact running flat out. Backwards, and it made a
    // healthy three-card run read as two stalled cards.
    //
    // NOW: a card publishes whatever frame it just finished, that frame is
    // what its own window shows, and the combined window uses the newest of
    // them as the backdrop. `FrameBus` already drops rather than queues, so no
    // card is working on anything but a recent frame -- there is no backlog for
    // the display to drain and nothing to wait for.
    //
    // `behind` is how many frames a card's result is older than the backdrop,
    // so the combined view can say so as a NUMBER instead of blanking the card.
    // Zero in every per-card window by construction.
    //
    // Frame indices are comparable across cards because every card in a run
    // draws from one source -- the shared camera bus, or the same looping file.
    struct CardDets {
        Accel accel = Accel::Hailo;
        Detections dets;
        ClassResult top;        // a classifier's ranking; empty for a detector
        std::uint64_t at = 0;                 // frame these detections are for
        // That card's own frame. Shared, never copied: four windows at 30 Hz
        // copying a 900 kB frame each is 108 MB/s of memcpy for nothing.
        std::shared_ptr<const Frame> frame;
        int behind = 0;                       // frames older than the backdrop
    };
    struct DisplayFrame {
        std::shared_ptr<const Frame> frame;   // newest any card has finished
        std::vector<CardDets> cards;          // in Accel order, e2e cards only
        std::uint64_t seq = 0;
    };

    // Both defined in Bench.cpp: Worker is incomplete here, so the vector of
    // unique_ptr<Worker> can only be constructed/destroyed where it is defined.
    BenchEngine();
    ~BenchEngine();

    // Start one worker per item. target_fps <= 0 means "run flat out".
    // Each item carries its own `api_mode`; there is no run-wide mode.
    void start(const std::vector<BenchItem>& items, double target_fps);
    // Signal every worker to stop. Returns **immediately** — the join happens
    // on a detached reaper thread. A worker only notices `stop_flag` between
    // frames, so joining here would freeze the caller until the device came
    // back, which for a wedged card is never. Safe to call when idle.
    void stop();

    bool active() const { return active_; }
    // Workers signalled but not yet joined. Start must stay disabled until this
    // is false, or a new run would race the old one for the device.
    bool stopping() const { return pending_stops_->load() > 0; }
    double target_fps() const { return target_fps_; }

    // Refresh the per-series numbers. `dt_s` is the elapsed wall time since the
    // previous call; `watts[i]` is the power drawn by accelerator i right now
    // (NaN when that card reports none), used for the efficiency figures.
    void sample(double dt_s, const double watts[kAccelCount]);

    const std::vector<Series>& series() const { return series_; }

    // Take the newest results if anything has arrived since the last call.
    // Returns false when there is nothing new, so the view redraws only on a
    // change. NEWEST WINS: frames are dropped rather than queued, because a
    // display that falls behind a 30 Hz camera and then catches up is worse
    // than one that skips -- it shows a stale overlay as if it were live.
    bool take_display(DisplayFrame& out);

    // The shared camera. Defined only in Bench.cpp -- it is named here rather
    // than kept private because the per-worker tap that reads it lives in that
    // file's anonymous namespace and has to be able to spell the type.
    class FrameBus;

private:
    struct Worker;

    // Called by the display worker, off the GUI thread. The mutex is held for
    // a swap only; the frame is moved, not copied.
    void publish_display(Accel a, const Frame& f, const Detections& d,
                         const ClassResult& top);
    std::vector<std::unique_ptr<Worker>> workers_;
    // Shared with the reaper thread so the count outlives this object if a
    // worker never comes back.
    std::shared_ptr<std::atomic<int>> pending_stops_ =
        std::make_shared<std::atomic<int>>(0);
    std::vector<Series> series_;
    bool active_ = false;
    double target_fps_ = 0.0;

    // ONE camera, many cards. Each worker opening /dev/video0 itself would
    // fail for the second card onwards (V4L2 streaming is exclusive per node),
    // so the engine opens the camera once and every worker taps the newest
    // frame off it. A file or synthetic source needs none of this and gets its
    // own instance per worker, free-running.
    std::shared_ptr<FrameBus> bus_;

    std::mutex display_mu_;
    // A SHORT RING OF RECENT FRAMES, held by shared_ptr so several cards --
    // and several windows -- reference one copy. Deep enough that a card a few
    // frames behind still has its own picture to be drawn on rather than
    // borrowing a newer one; past that it falls back to the backdrop and says
    // how far back it is.
    static constexpr int kDisplayRing = 8;
    std::shared_ptr<const Frame> display_ring_[kDisplayRing];
    int display_ring_next_ = 0;
    // One slot per card, keyed by Accel index. `at` is the frame index those
    // detections belong to; `frame` is that frame, so the card's own window
    // never has to go looking for it.
    struct DetSlot {
        Detections dets;
        ClassResult top;
        std::uint64_t at = 0;
        std::shared_ptr<const Frame> frame;
        bool used = false;             // this card is running End-to-End
    };
    DetSlot display_dets_[kAccelCount];
    std::uint64_t display_seq_ = 0;    // bumped on write
    std::uint64_t display_taken_ = 0;  // last seq handed out
};
