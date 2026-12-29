// DeepX M1 benchmark runner (DXRT C++ API).
//
// DeepX bakes preprocessing and output dequantization into the .dxnn at compile
// time, so a frame is just: hand the engine a uint8 NHWC buffer, let it run.
// Run() returns TensorPtrs that the engine owns until the next call, so nothing
// is copied out here — the benchmark measures the device, not a memcpy.
#include "dxrt/dxrt_api.h"

#include <cstdint>
#include <deque>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "Bench.h"
#include "bench_input.h"
#include "postprocess_scrfd.h"

#include <chrono>
#include <cstring>

namespace {

using Clock = std::chrono::steady_clock;


class DeepXBenchRunner : public BenchRunner {
public:
    explicit DeepXBenchRunner(ApiMode mode) : mode_(mode) {}

    ~DeepXBenchRunner() override { drain(); }

    void configure(const BenchItem& item) override {
        if (item.depth >= 1) async_depth_ = static_cast<size_t>(item.depth);
        e2e_ = item.mode == BenchMode::EndToEnd;
        head_ = item.task;
    }

    void load(const std::vector<BenchMember>& members) override {
        for (const auto& m : members) {
            auto st = std::make_unique<Stage>();
            st->reps = m.reps > 0 ? m.reps : 1;
            st->engine = std::make_unique<dxrt::InferenceEngine>(m.path);

            const std::uint64_t bytes = st->engine->GetInputSize();
            if (bytes == 0) {
                throw std::runtime_error("DeepX: zero-sized input for " + m.path);
            }
            st->input.resize(static_cast<std::size_t>(bytes));
            fill_pattern(st->input.data(), st->input.size());
            // Cache the End-to-End geometry. Model-only never reads these.
            for (const auto& i : st->engine->GetInputs()) {
                const auto& sh = i.shape();
                if (sh.size() == 4) {                 // [1,H,W,C]
                    st->in_h = static_cast<int>(sh[1]);
                    st->in_w = static_cast<int>(sh[2]);
                    st->in_c = static_cast<int>(sh[3]);
                }
                st->in_bytes = static_cast<std::size_t>(bytes);
                break;
            }
            // GetOutputs() returns Tensors by value and type() is non-const,
            // so this binding must not be const -- the same trap as GetInputs().
            // EVERY output, not just the first. This loop ended in a bare
            // `break` until 2026-12-28, so nothing in this tree had ever
            // looked past output 0 -- fine while every decodable head was one
            // tensor, and useless for SCRFD, which is nine. The single-tensor
            // tests below keep their old meaning by asking for index 0
            // explicitly rather than by leaving the loop.
            int oi = 0;
            for (auto& o : st->engine->GetOutputs()) {
                const auto& sh = o.shape();
                const bool first = (oi++ == 0);
                if (first && sh.size() == 3) {        // [1,84,8400]
                    st->out_channels = static_cast<int>(sh[1]);
                    st->out_anchors = static_cast<int>(sh[2]);
                }
                // A CLASS VECTOR: [1,N] or [N]. Its dtype is read rather than
                // assumed, because `topk_logits` reinterprets the buffer as
                // float and an INT8 head read that way ranks by the bit
                // pattern of four adjacent classes.
                if (first && sh.size() == 2 && sh[0] == 1 && sh[1] >= 2) {
                    st->cls_n = static_cast<int>(sh[1]);
                    st->cls_type = o.type();
                } else if (first && sh.size() == 1 && sh[0] >= 2) {
                    st->cls_n = static_cast<int>(sh[0]);
                    st->cls_type = o.type();
                }
                // SCRFD: nine [1, N, k] tensors. Collected for EVERY output,
                // which is why the loop no longer stops at the first one --
                // it used to `break`, so nothing in this tree had ever seen a
                // model's second output. The first-output-only tests above
                // keep their old behaviour by guarding on their own index.
                if (sh.size() == 3 && sh[0] == 1 && o.type() == dxrt::FLOAT) {
                    ScrfdTensor t;
                    t.rows = static_cast<int>(sh[1]);
                    t.cols = static_cast<int>(sh[2]);
                    st->scrfd.push_back(t);
                }
            }

            if (describe_.empty()) {
                // GetInputs() returns Tensors by value and Tensor::type() is
                // non-const, so this binding must not be const.
                auto ins = st->engine->GetInputs();
                if (!ins.empty()) {
                    std::string shape;
                    for (auto d : ins.front().shape()) {
                        if (!shape.empty()) shape += "x";
                        shape += std::to_string(d);
                    }
                    describe_ = shape + " uint8";
                    if (mode_ == ApiMode::Async)
                        describe_ += " · depth " + std::to_string(async_depth_);
                }
            }
            stages_.push_back(std::move(st));
        }
    }

    unsigned run_frame() override {
        for (auto& st : stages_) {
            for (int r = 0; r < st->reps; ++r) {
                if (mode_ == ApiMode::Sync) {
                    (void)st->engine->Run(st->input.data());
                } else {
                    // DXRT's native job queue. Top the pipeline up, then retire
                    // the oldest job — one call still means one finished frame.
                    while (st->jobs.size() < async_depth_) {
                        const int id = st->engine->RunAsync(st->input.data());
                        if (id < 0) throw std::runtime_error("DeepX: RunAsync failed");
                        st->jobs.push_back(id);
                    }
                    (void)st->engine->Wait(st->jobs.front());
                    st->jobs.pop_front();
                }
            }
        }
        return 1;
    }

    // THE M1 NEEDS NMS AND NOT A DECODE EITHER, but for a different reason
    // from the SAKURA-II: it produces [1,84,8400] entirely ON THE NPU. The
    // card has an on-chip post-processing unit (PPU_YOLO in libdxrt) and our
    // artifacts do not enable it, so the DFL decode is already done and the
    // NMS is not. Measured by reading the output shape, not assumed.
    // THE TEST IS "CAN A FRAME GO IN" (2026-12-28). It was
    // `out_channels > 4`, i.e. "is there a YOLOv8 head to decode", which
    // refused ResNet-50, MobileNet, OSNet, ArcFace and all three SCRFDs -- all
    // of them models this path can genuinely capture, letterbox and infer.
    // Whether boxes come out is `e2e_decodes()`, and that is not a refusal.
    bool supports_e2e() const override {
        return !stages_.empty() && image_input(*stages_.front());
    }

    unsigned run_frame_e2e(const Frame& in, Detections& out, ClassResult& top,
                           StageTimes& stage_us) override {
        if (stages_.empty()) throw std::runtime_error("no model loaded");
        Stage& st = *stages_.front();
        if (!image_input(st))
            throw std::runtime_error(
                "this artifact does not take an 8-bit RGB image");

        const auto t0 = Clock::now();
        lb_buf_.resize(static_cast<std::size_t>(st.in_w) * st.in_h * 3);
        const Letterbox lb = letterbox(in, st.in_w, st.in_h, lb_buf_.data());
        std::memcpy(st.input.data(), lb_buf_.data(),
                    std::min(lb_buf_.size(), st.input.size()));
        const auto t1 = Clock::now();

        // Sync only: an async job queue would decouple the frame we post-process
        // from the frame we captured, and an overlay drawn on the wrong frame
        // is worse than a slower one. Model-only keeps its async path.
        auto outs = st.engine->Run(st.input.data());

        const auto t2 = Clock::now();
        out.clear();
        // A head this host cannot decode leaves `out` empty, and the run is
        // still a real End-to-End measurement of capture + pre-process +
        // inference. Do NOT turn it into a failure.
        if (e2e_decodes() && !outs.empty() && outs.front()) {
            const auto* d = static_cast<const float*>(outs.front()->data());
            Detections cand = decode_yolov8_output(d, st.out_channels,
                                                   st.out_anchors, conf_threshold());
            out = nms(std::move(cand), iou_threshold());
            unletterbox(out, lb);
        } else if (scrfd_decodes() && outs.size() == st.scrfd.size()) {
            // The M1 hands back float32 already, so there is nothing to
            // dequantize and the tensors go straight in -- the whole of the
            // per-card difference between this and the Hailo path.
            //
            // The pointers are taken HERE and not at load(): Run() returns
            // engine-owned buffers, so an address cached once is a dangling
            // read on every later frame.
            std::vector<ScrfdTensor> ts = st.scrfd;
            bool ok = true;
            for (std::size_t i = 0; i < ts.size(); ++i) {
                if (!outs[i]) { ok = false; break; }
                ts[i].data = static_cast<const float*>(outs[i]->data());
            }
            std::vector<ScrfdBranch> br;
            if (ok && scrfd_branches(ts, st.in_w, st.in_h, br)) {
                Detections cand = decode_scrfd(br, st.in_w, st.in_h,
                                               scrfd_conf_threshold());
                out = nms(std::move(cand), scrfd_iou_threshold());
                unletterbox(out, lb);
            }
        } else if (class_head() && st.cls_n > 0 && !outs.empty() &&
                   outs.front()) {
            top = parse_classes(st, outs.front()->data());
        }
        const auto t3 = Clock::now();

        stage_us.pre_us = std::chrono::duration<double, std::micro>(t1 - t0).count();
        stage_us.post_us = std::chrono::duration<double, std::micro>(t3 - t2).count();
        return 1;
    }

    // Said in the CSV's deepx_cfg, because a run reporting 0 boxes/frame is
    // otherwise indistinguishable from a run that found nothing.
    std::string describe() const override {
        if (!e2e_ || stages_.empty()) return describe_;
        if (e2e_decodes()) return describe_ + " - decode yolov8";
        if (scrfd_decodes()) return describe_ + " - decode scrfd";
        return describe_ + " - no decode";
    }

private:
    // Retire every outstanding job before the engine is destroyed.
    //
    // DXRT delivers completions on a SysV message queue, and `RunAsync` leaves
    // up to `async_depth_ - 1` jobs in flight when the loop exits on stop.
    // Destroying the engine with those still queued leaves their responses to
    // arrive with nobody to consume them; a later run's `Wait()` can then take a
    // stale response, leaving its own unconsumed, and the Wait after that blocks
    // in `do_msgrcv` forever — with the card perfectly healthy. That is the
    // "waiting for the device to release" stall.
    //
    // Same class of bug as Hailo's `Stage::drain()`. Note this CAN block if a
    // job genuinely never completes, but it blocks on the detached reaper
    // thread, never the GUI — and it is strictly better than poisoning the queue
    // for the next run. DXRT's Wait() takes no timeout, so there is nothing to
    // bound it with.
    void drain() {
        for (auto& st : stages_) {
            if (!st->engine) continue;
            while (!st->jobs.empty()) {
                (void)st->engine->Wait(st->jobs.front());
                st->jobs.pop_front();
            }
        }
        stages_.clear();
    }

    struct Stage {
        std::unique_ptr<dxrt::InferenceEngine> engine;
        std::vector<std::uint8_t> input;
        // End-to-End: network input geometry, read from the engine rather than
        // assumed. DeepX takes NHWC uint8, which is what letterbox() produces.
        int in_w = 0, in_h = 0, in_c = 0;
        std::size_t in_bytes = 0;     // GetInputSize(), for the 8-bit test
        int out_channels = 0, out_anchors = 0;
        // SCRFD: one entry per output tensor, in GetOutputs() order, carrying
        // the two numbers scrfd_branches() groups on. The POINTER is not
        // cached -- DXRT hands back engine-owned buffers from Run(), so the
        // address is only valid inside the frame that produced it.
        std::vector<ScrfdTensor> scrfd;
        int cls_n = 0;                            // class-vector length
        dxrt::DataType cls_type = dxrt::NONE_TYPE;
        std::deque<int> jobs;  // async only: job ids awaiting Wait()
        int reps = 1;
    };

    // Enough outstanding jobs to keep the NPU fed without turning the figure
    // into a latency-hiding contest; matches a realistic pipeline depth.
    static constexpr size_t kDefaultAsyncDepth = 4;
    size_t async_depth_ = kDefaultAsyncDepth;  // set from the Depth control
    ApiMode mode_ = ApiMode::Sync;
    bool e2e_ = false;
    std::string head_;          // BenchItem::task, i.e. what the catalog says
    static constexpr int kTopK = 5;

    // Three 8-bit channels: what letterbox() writes. The byte test excludes a
    // float or multi-plane input, which every shape test would pass and then
    // be fed RGB bytes read as floats.
    static bool image_input(const Stage& st) {
        return st.in_w > 0 && st.in_h > 0 && st.in_c == 3 &&
               st.in_bytes == static_cast<std::size_t>(st.in_w) * st.in_h * 3;
    }
    // THE CATALOG DECIDES, THE SHAPE CONFIRMS. `out_channels > 4` alone is not
    // a YOLOv8 head: SCRFD-2.5G on this card satisfies it and was decoded into
    // a fictional box the first time every image model was let into this mode.
    // The M1 dequantizes its own classifier head, so this is usually plain
    // float32 and the scores are real probabilities. The quantized branches
    // exist because the dtype is read and not assumed; with no scale available
    // from DXRT they report the ranking and say so.
    static ClassResult parse_classes(const Stage& st, const void* data) {
        switch (st.cls_type) {
            case dxrt::FLOAT:
                return topk_logits(static_cast<const float*>(data), st.cls_n,
                                   kTopK);
            case dxrt::UINT8:
                return topk_quantized(data, st.cls_n, kTopK, false, 0.0f, 0.0f);
            case dxrt::INT8:
                return topk_quantized(data, st.cls_n, kTopK, true, 0.0f, 0.0f);
            default:
                return {};
        }
    }

    bool class_head() const { return head_ == BenchSubject::kClassifyTask; }

    bool e2e_decodes() const {
        return head_ == BenchSubject::kE2EHead && !stages_.empty() &&
               stages_.front()->out_channels > 4 &&
               stages_.front()->out_anchors > 0;
    }

    // THE CATALOG DECIDES, THE SHAPE CONFIRMS -- the same order as every
    // other head here, and for the same reason the SCRFD-read-as-YOLOv8 bug
    // gives: nine float tensors is a shape, not a promise. `head_` has to say
    // SCRFD first; scrfd_branches() then checks the artifact agrees, inside
    // run_frame_e2e(), where the pointers exist.
    bool scrfd_decodes() const {
        return head_ == BenchSubject::kScrfdHead && !stages_.empty() &&
               stages_.front()->scrfd.size() >= 6;
    }

    std::vector<std::unique_ptr<Stage>> stages_;
    std::vector<std::uint8_t> lb_buf_;   // letterbox scratch, reused per frame
    std::string describe_;
};

}  // namespace

std::unique_ptr<BenchRunner> make_deepx_runner(ApiMode mode) {
    return std::make_unique<DeepXBenchRunner>(mode);
}
