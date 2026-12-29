// Hailo-8 benchmark runner (HailoRT C++ API).
//
// One VDevice per run with the ROUND_ROBIN scheduler, so a multi-stage pipeline
// can keep several network groups configured at once and HailoRT multiplexes
// them internally — no per-frame activate/deactivate, which would otherwise
// dominate the measurement.
//
// Output vstreams are created with HAILO_FORMAT_TYPE_AUTO (the device's native
// format) rather than FLOAT32. FLOAT32 would make HailoRT dequantize every
// output on the host inside infer(), so the number would include this CPU's
// dequantization cost rather than the card's throughput.
#include <hailo/hailort.hpp>
#include <hailo/infer_model.hpp>

#include <unistd.h>

#include <cstdlib>
#include <new>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <mutex>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "Bench.h"
#include "bench_input.h"
#include "postprocess_scrfd.h"
#include "postprocess_yolo.h"

#include <algorithm>
#include <cstring>

namespace {

using namespace hailort;

// HailoRT DMAs directly out of the buffers we hand it. Two consequences, both
// stated in infer_model.hpp and neither optional:
//   * an unaligned address forces a bounce copy — the runtime warns
//     "read_async() was provided an unaligned buffer ... performance degradation";
//   * an *output* buffer whose allocation is not a whole number of pages risks
//     "memory corruption ... at the end of the last page".
// So allocate page-aligned and round the allocation up to a page, while still
// showing the SDK a view of the logical frame size.
class PageBuffer {
public:
    PageBuffer() = default;
    explicit PageBuffer(size_t size) : size_(size) {
        const size_t page = static_cast<size_t>(::sysconf(_SC_PAGESIZE));
        const size_t alloc = ((size + page - 1) / page) * page;
        void* p = nullptr;
        if (alloc == 0 || ::posix_memalign(&p, page, alloc) != 0 || !p) {
            throw std::bad_alloc();
        }
        data_ = static_cast<std::uint8_t*>(p);
    }
    ~PageBuffer() { std::free(data_); }

    PageBuffer(const PageBuffer&) = delete;
    PageBuffer& operator=(const PageBuffer&) = delete;
    PageBuffer(PageBuffer&& o) noexcept : data_(o.data_), size_(o.size_) {
        o.data_ = nullptr;
        o.size_ = 0;
    }
    PageBuffer& operator=(PageBuffer&& o) noexcept {
        if (this != &o) {
            std::free(data_);
            data_ = o.data_;
            size_ = o.size_;
            o.data_ = nullptr;
            o.size_ = 0;
        }
        return *this;
    }

    std::uint8_t* data() const { return data_; }
    size_t size() const { return size_; }

private:
    std::uint8_t* data_ = nullptr;
    size_t size_ = 0;
};

void check(hailo_status s, const char* what) {
    if (s != HAILO_SUCCESS) {
        throw std::runtime_error(std::string("Hailo ") + what +
                                 " failed (status=" + std::to_string(s) + ")");
    }
}

template <typename T>
T unwrap(Expected<T>&& e, const char* what) {
    if (!e) {
        throw std::runtime_error(std::string("Hailo ") + what +
                                 " failed (status=" + std::to_string(e.status()) + ")");
    }
    return e.release();
}

class HailoSyncRunner : public BenchRunner {
public:
    // The HEF is the one artifact here that already carries its own NMS: the
    // YOLOv8 HEFs declare a YOLOV8-Post-Process net_flow op, and HailoRT runs
    // it ON THE HOST inside infer() (libhailort/src/net_flow/ops/
    // yolov8_post_process.cpp is compiled into the library). So End-to-End on
    // this card is PARSE-ONLY -- there is no DFL decode and no NMS to do, and
    // writing one would be post-processing the post-processing.
    void configure(const BenchItem& it) override {
        e2e_ = it.mode == BenchMode::EndToEnd;
        head_ = it.task;
    }

    void load(const std::vector<BenchMember>& members) override {
        hailo_vdevice_params_t params{};
        check(hailo_init_vdevice_params(&params), "init vdevice params");
        params.scheduling_algorithm = HAILO_SCHEDULING_ALGORITHM_ROUND_ROBIN;
        device_ = unwrap(VDevice::create(params), "VDevice::create");

        for (const auto& m : members) {
            auto st = std::make_unique<Stage>();
            st->reps = m.reps > 0 ? m.reps : 1;
            st->hef = std::make_shared<Hef>(unwrap(Hef::create(m.path), "Hef::create"));

            auto groups = unwrap(device_->configure(*st->hef), "VDevice::configure");
            if (groups.empty()) {
                throw std::runtime_error("Hailo: no network groups in " + m.path);
            }
            st->group = groups[0];

            auto in_params = unwrap(
                st->group->make_input_vstream_params(
                    false, HAILO_FORMAT_TYPE_UINT8, HAILO_DEFAULT_VSTREAM_TIMEOUT_MS,
                    HAILO_DEFAULT_VSTREAM_QUEUE_SIZE),
                "make_input_vstream_params");
            // AUTO is the device's native type and is what every model-only
            // figure was measured with -- it keeps HailoRT's dequantize off
            // the timed call. End-to-End needs the DETECTIONS as numbers, and
            // the NMS host format is documented as FLOAT32 only, so a HEF that
            // carries an NMS op asks for floats. Model-only is untouched.
            //
            // IT IS THE HEF THAT PICKS THE TYPE, NOT THE MODE (2026-12-28).
            // `e2e_ ? FLOAT32 : AUTO` was right while End-to-End ran YOLOv8
            // alone; now that every image model runs it, a classifier would
            // have had HailoRT dequantize a 1000-wide head INSIDE the timed
            // infer() call for a vector nothing reads -- host cost attributed
            // to the card, in the one mode whose whole purpose is separating
            // the two. Peek the HEF instead; nothing to parse means AUTO.
            const bool want_nms_floats = e2e_ && yolov8_head() &&
                                         hef_has_nms(*st->hef);
            auto out_params = unwrap(
                st->group->make_output_vstream_params(
                    false, want_nms_floats ? HAILO_FORMAT_TYPE_FLOAT32
                                           : HAILO_FORMAT_TYPE_AUTO,
                    HAILO_DEFAULT_VSTREAM_TIMEOUT_MS,
                    HAILO_DEFAULT_VSTREAM_QUEUE_SIZE),
                "make_output_vstream_params");

            st->pipeline = std::make_unique<InferVStreams>(
                unwrap(InferVStreams::create(*st->group, in_params, out_params),
                       "InferVStreams::create"));

            for (auto& ref : st->pipeline->get_input_vstreams()) {
                InputVStream& vs = ref.get();
                Buf b;
                b.name = vs.name();
                b.bytes = PageBuffer(vs.get_frame_size());
                fill_pattern(b.bytes.data(), b.bytes.size());
                // The vstream's own frame size, NOT b.bytes.size(): PageBuffer
                // rounds up to a page, so the buffer is routinely larger than
                // the tensor and comparing against it would call every input
                // "not 8-bit".
                if (st->inputs.empty())
                    st->in_bytes = static_cast<std::size_t>(vs.get_frame_size());
                st->inputs.push_back(std::move(b));
            }
            for (auto& ref : st->pipeline->get_output_vstreams()) {
                OutputVStream& vs = ref.get();
                Buf b;
                b.name = vs.name();
                b.bytes = PageBuffer(vs.get_frame_size());
                st->outputs.push_back(std::move(b));

                // Remember which output carries finished detections, and how
                // it is laid out. BY_CLASS is what the YOLOv8 HEFs produce.
                const auto info = vs.get_info();
                if (st->nms_out < 0 &&
                    (info.format.order == HAILO_FORMAT_ORDER_HAILO_NMS_BY_CLASS ||
                     info.format.order == HAILO_FORMAT_ORDER_HAILO_NMS)) {
                    st->nms_out = static_cast<int>(st->outputs.size()) - 1;
                    st->nms_classes = info.nms_shape.number_of_classes;
                    st->nms_max_per_class = info.nms_shape.max_bboxes_per_class;
                }
                // A CLASS VECTOR, for the classifier top-5. Recognised by
                // shape, not by name: a classifier's output is 1x1xN, so
                // height and width are 1 and `features` is the class count.
                // `quant_info` comes from the same info struct, which is what
                // makes the dequantize EXACT rather than a guess -- AUTO hands
                // back the device's own uint8 and this is its scale.
                if (st->cls_out < 0 &&
                    info.format.order != HAILO_FORMAT_ORDER_HAILO_NMS_BY_CLASS &&
                    info.format.order != HAILO_FORMAT_ORDER_HAILO_NMS &&
                    info.shape.height == 1 && info.shape.width == 1 &&
                    info.shape.features >= 2) {
                    st->cls_out = static_cast<int>(st->outputs.size()) - 1;
                    st->cls_n = static_cast<int>(info.shape.features);
                    st->cls_type = info.format.type;
                    st->cls_scale = info.quant_info.qp_scale;
                    st->cls_zero = info.quant_info.qp_zp;
                }
                // SCRFD: nine spatial UINT8 outputs. FCR and NHWC are the SAME
                // layout on the host -- hailort.h says of FCR "Host side:
                // [N, H, W, C]" and only the DEVICE side pads -- which the
                // frame sizes confirm (80x80x20 arrives as exactly 128000
                // bytes, not the 153600 an 8-aligned 24 channels would give).
                // So both orders are taken and read as plain NHWC.
                if (info.format.type == HAILO_FORMAT_TYPE_UINT8 &&
                    (info.format.order == HAILO_FORMAT_ORDER_NHWC ||
                     info.format.order == HAILO_FORMAT_ORDER_FCR) &&
                    info.shape.height > 1 && info.shape.width > 1 &&
                    info.shape.features >= 1) {
                    Stage::ScrfdOut so;
                    so.idx = static_cast<int>(st->outputs.size()) - 1;
                    so.rows = static_cast<int>(info.shape.height) *
                              static_cast<int>(info.shape.width);
                    so.cols = static_cast<int>(info.shape.features);
                    so.scale = info.quant_info.qp_scale;
                    so.zero = info.quant_info.qp_zp;
                    st->scrfd.push_back(so);
                }
            }

            {
                auto infos = st->hef->get_input_vstream_infos();
                if (infos && !infos->empty()) {
                    const auto& sh = infos->front().shape;
                    if (describe_.empty()) {
                        describe_ = std::to_string(sh.height) + "x" +
                                    std::to_string(sh.width) + "x" +
                                    std::to_string(sh.features) + " uint8";
                    }
                    st->in_w = static_cast<int>(sh.width);
                    st->in_h = static_cast<int>(sh.height);
                    st->in_c = static_cast<int>(sh.features);
                }
            }
            stages_.push_back(std::move(st));
        }

        // Built after every stage exists so the views point at final storage.
        for (auto& st : stages_) {
            for (auto& b : st->inputs)
                st->in_views.emplace(b.name, MemoryView(b.bytes.data(), b.bytes.size()));
            for (auto& b : st->outputs)
                st->out_views.emplace(b.name, MemoryView(b.bytes.data(), b.bytes.size()));
        }
    }

    unsigned run_frame() override {
        for (auto& st : stages_) {
            for (int r = 0; r < st->reps; ++r) {
                check(st->pipeline->infer(st->in_views, st->out_views, 1), "infer");
            }
        }
        return 1;
    }

    // Said in the CSV's hailo_cfg, because a run reporting 0 boxes/frame is
    // otherwise indistinguishable from a run that found nothing.
    std::string describe() const override {
        if (!e2e_ || stages_.empty()) return describe_;
        if (e2e_decodes()) return describe_ + " - decode yolov8";
        if (scrfd_decodes()) return describe_ + " - decode scrfd";
        return describe_ + " - no decode";
    }

    // Asked AFTER load(), so this answers for the artifact that is actually
    // open rather than for the backend in general.
    //
    // THE TEST IS "CAN A FRAME GO IN", NOT "CAN BOXES COME OUT" (2026-12-28).
    // It was `nms_out >= 0`, which refused every classifier and every SCRFD --
    // models that take exactly the frame this path letterboxes and have a real
    // capture/pre-process/infer cost to measure. Only the overlay needed the
    // NMS op, and `e2e_decodes()` is that question, asked separately and never
    // as a refusal.
    bool supports_e2e() const override {
        return !stages_.empty() && image_input(*stages_.front());
    }

    unsigned run_frame_e2e(const Frame& in, Detections& out, ClassResult& top,
                           StageTimes& stage_us) override {
        if (stages_.empty()) throw std::runtime_error("no model loaded");
        Stage& st = *stages_.front();
        if (!image_input(st))
            throw std::runtime_error(
                "this HEF does not take an 8-bit RGB image");

        const auto t0 = Clock::now();
        lb_buf_.resize(static_cast<std::size_t>(st.in_w) * st.in_h * 3);
        const Letterbox lb = letterbox(in, st.in_w, st.in_h, lb_buf_.data());
        Buf& ib = st.inputs.front();
        std::memcpy(ib.bytes.data(), lb_buf_.data(),
                    std::min(lb_buf_.size(), ib.bytes.size()));
        const auto t1 = Clock::now();

        // Sync, deliberately: the overlay has to be drawn on the frame that was
        // captured. The async path stays the model-only one.
        check(st.pipeline->infer(st.in_views, st.out_views, 1), "infer");
        const auto t2 = Clock::now();

        out.clear();
        // No NMS op means no boxes, and that is a legitimate End-to-End run:
        // the frame was captured, letterboxed and inferred, which is what the
        // timing measures. Do NOT turn this into a failure.
        if (st.nms_out >= 0) {
            parse_nms(st, out);
            unletterbox(out, lb);
        } else if (scrfd_decodes()) {
            decode_scrfd_stage(st, out);
            unletterbox(out, lb);
        } else if (class_head() && st.cls_out >= 0) {
            top = parse_classes(st);
        }
        const auto t3 = Clock::now();

        stage_us.pre_us = std::chrono::duration<double, std::micro>(t1 - t0).count();
        stage_us.post_us = std::chrono::duration<double, std::micro>(t3 - t2).count();
        return 1;
    }

private:
    using Clock = std::chrono::steady_clock;

    // Does this HEF declare a host-side NMS output? Asked of the HEF rather
    // than of a configured vstream because the output FORMAT has to be chosen
    // before the pipeline exists.
    static bool hef_has_nms(Hef& hef) {
        auto infos = hef.get_output_vstream_infos();
        if (!infos) return false;
        for (const auto& i : *infos)
            if (i.format.order == HAILO_FORMAT_ORDER_HAILO_NMS_BY_CLASS ||
                i.format.order == HAILO_FORMAT_ORDER_HAILO_NMS)
                return true;
        return false;
    }

    struct Buf {
        std::string name;
        PageBuffer bytes;
    };
    struct Stage {
        std::shared_ptr<Hef> hef;
        std::shared_ptr<ConfiguredNetworkGroup> group;
        std::unique_ptr<InferVStreams> pipeline;
        std::vector<Buf> inputs, outputs;
        std::map<std::string, MemoryView> in_views, out_views;
        int reps = 1;
        // End-to-End only.
        int in_w = 0, in_h = 0, in_c = 0;
        std::size_t in_bytes = 0;      // the vstream's frame size, unpadded
        int nms_out = -1;              // index into `outputs`
        int cls_out = -1;              // index into `outputs`: a class vector
        int cls_n = 0;                 // its length
        hailo_format_type_t cls_type = HAILO_FORMAT_TYPE_AUTO;
        float cls_scale = 0.0f, cls_zero = 0.0f;
        // SCRFD: one entry per output vstream, in `outputs` order. The HEF
        // hands these back as the device's own UINT8, so each carries the
        // quantization it has to be undone with -- `qp_scale`/`qp_zp` from
        // the same vstream info, which is what makes the dequantize EXACT
        // rather than a guess (the same argument the classifier path makes).
        //
        // IT IS DELIBERATELY NOT FLOAT32 OUTPUT. Asking HailoRT for float
        // would move this dequantize INSIDE infer(), i.e. onto the card's
        // timing, in the one mode whose whole purpose is separating host cost
        // from device cost. Here it lands in `post_us`, where it belongs.
        struct ScrfdOut {
            int idx = -1;        // into `outputs`
            int rows = 0;        // H*W
            int cols = 0;        // features, i.e. A*k
            float scale = 1.0f, zero = 0.0f;
        };
        std::vector<ScrfdOut> scrfd;
        std::uint32_t nms_classes = 0;
        std::uint32_t nms_max_per_class = 0;
    };

    // HAILO_NMS_BY_CLASS, as hailort.h documents it: for each class a float32
    // count, then that many {y_min, x_min, y_max, x_max, score} float32, all
    // normalised to the network input. HailoRT has already suppressed, so this
    // is a read, not a decode -- do NOT run nms() over it again.
    void parse_nms(const Stage& st, Detections& out) const {
        const Buf& b = st.outputs[static_cast<std::size_t>(st.nms_out)];
        const auto* p = reinterpret_cast<const float*>(b.bytes.data());
        const auto* end = p + b.bytes.size() / sizeof(float);
        const float w = static_cast<float>(st.in_w);
        const float h = static_cast<float>(st.in_h);

        for (std::uint32_t c = 0; c < st.nms_classes; ++c) {
            if (p >= end) break;
            const float count_f = *p++;
            if (!(count_f >= 0.0f)) break;           // NaN or junk: stop, don't guess
            auto count = static_cast<std::uint32_t>(count_f);
            count = std::min(count, st.nms_max_per_class);
            for (std::uint32_t i = 0; i < count; ++i) {
                if (p + 5 > end) return;
                Detection d;
                // The bbox is normalised 0..1; letterbox pixels is what
                // unletterbox() expects, so scale by the network input.
                d.y1 = p[0] * h;
                d.x1 = p[1] * w;
                d.y2 = p[2] * h;
                d.x2 = p[3] * w;
                d.score = p[4];
                d.cls = static_cast<int>(c);
                p += 5;
                if (d.score >= conf_threshold()) out.push_back(d);
            }
        }
    }

    // conf_threshold() is shared with every other card (postprocess_yolo.h),
    // so a detection count is a comparison. HailoRT's own op has already
    // applied the HEF's threshold; this only drops what it let through below
    // ours.

    std::unique_ptr<VDevice> device_;
    std::vector<std::unique_ptr<Stage>> stages_;
    std::string describe_;
    bool e2e_ = false;
    std::string head_;          // BenchItem::task, i.e. what the catalog says
    static constexpr int kTopK = 5;

    // An image this path can build: three 8-bit channels, which is what
    // letterbox() writes. The byte test is what excludes a float or
    // multi-plane input -- DS-CNN's 49x10 MFCC fails on channels alone, but a
    // future float-input artifact would pass every shape test and then be fed
    // RGB bytes read as floats, producing plausible timings for nonsense.
    static bool image_input(const Stage& st) {
        return st.in_w > 0 && st.in_h > 0 && st.in_c == 3 &&
               st.in_bytes ==
                   static_cast<std::size_t>(st.in_w) * st.in_h * 3;
    }
    // TWO CONDITIONS, AND THE CATALOG'S IS THE OUTER ONE. HailoRT's NMS output
    // is its own decode and would parse correctly for any detector that carries
    // the op -- but a run must not decode on one card and not on another, so
    // every backend asks the same question first and the layout test is the
    // confirmation. Relaxing this is what a second decoder would do.
    bool yolov8_head() const { return head_ == BenchSubject::kE2EHead; }
    bool class_head() const { return head_ == BenchSubject::kClassifyTask; }

    // THE DEQUANTIZE IS EXACT HERE, and that is worth stating because the
    // SAKURA-II's is not possible at all: `quant_info` arrives with the vstream
    // and gives the real scale, so these scores are probabilities rather than a
    // ranking. The arithmetic stays in post_us, where host work belongs --
    // asking HailoRT for FLOAT32 outputs instead would put the same dequantize
    // inside the timed infer() call and charge it to the card.
    ClassResult parse_classes(const Stage& st) const {
        const Buf& b = st.outputs[static_cast<std::size_t>(st.cls_out)];
        const int n = st.cls_n;
        switch (st.cls_type) {
            case HAILO_FORMAT_TYPE_FLOAT32:
                return topk_logits(reinterpret_cast<const float*>(b.bytes.data()),
                                   n, kTopK);
            case HAILO_FORMAT_TYPE_UINT8:
                return topk_quantized(b.bytes.data(), n, kTopK, false,
                                      st.cls_scale, st.cls_zero);
            default:
                // uint16 and anything added later: the ranking is still exact
                // (quantization is monotonic), the probabilities are not
                // claimed. Better than decoding 16-bit data as 8-bit, which
                // would rank by the low byte of every other value.
                return {};
        }
    }
    bool e2e_decodes() const {
        return yolov8_head() && !stages_.empty() &&
               stages_.front()->nms_out >= 0;
    }
    // THE CATALOG DECIDES, THE SHAPE CONFIRMS. `scrfd_branches()` does the
    // confirming, per frame, where the data is; this only says the catalog
    // called this head SCRFD and the HEF has enough spatial outputs for one.
    bool scrfd_decodes() const {
        return head_ == BenchSubject::kScrfdHead && !stages_.empty() &&
               stages_.front()->scrfd.size() >= 6;
    }

    // Dequantize every SCRFD output into one scratch buffer and decode.
    //
    // ONE BUFFER, SIZED ONCE, holding all nine tensors end to end: that is
    // ~222k floats for a 640x640 three-level head, and a per-frame allocation
    // of 890 kB on the host would be charged to `post_us` and look like
    // decode cost. The offsets are recomputed each call because the layout is
    // fixed at load, not because it could change.
    void decode_scrfd_stage(Stage& st, Detections& out) {
        std::size_t total = 0;
        for (const auto& so : st.scrfd)
            total += static_cast<std::size_t>(so.rows) * so.cols;
        if (total == 0) return;
        scrfd_buf_.resize(total);

        std::vector<ScrfdTensor> ts;
        ts.reserve(st.scrfd.size());
        std::size_t off = 0;
        for (const auto& so : st.scrfd) {
            if (so.idx < 0 ||
                static_cast<std::size_t>(so.idx) >= st.outputs.size())
                return;
            const Buf& b = st.outputs[static_cast<std::size_t>(so.idx)];
            const std::size_t n = static_cast<std::size_t>(so.rows) * so.cols;
            // PageBuffer rounds up to a page, so the buffer is routinely
            // LARGER than the tensor; the shape is the authority for how much
            // of it is real. Short is a corrupt HEF, and silently decoding
            // past the end would be the worst way to find out.
            if (b.bytes.size() < n) return;
            const auto* q = b.bytes.data();
            float* dst = scrfd_buf_.data() + off;
            for (std::size_t i = 0; i < n; ++i)
                dst[i] = (static_cast<float>(q[i]) - so.zero) * so.scale;
            ScrfdTensor t;
            t.rows = so.rows;
            t.cols = so.cols;
            t.data = dst;
            ts.push_back(t);
            off += n;
        }

        std::vector<ScrfdBranch> br;
        if (!scrfd_branches(ts, st.in_w, st.in_h, br)) return;
        Detections cand =
            decode_scrfd(br, st.in_w, st.in_h, scrfd_conf_threshold());
        out = nms(std::move(cand), scrfd_iou_threshold());
    }

    std::vector<float> scrfd_buf_;       // dequantize scratch, reused per frame
    std::vector<std::uint8_t> lb_buf_;
};

// Async path: HailoRT's InferModel / ConfiguredInferModel::run_async. Each
// stage keeps a pool of Bindings in flight; run_frame() tops the pipeline back
// up and then blocks until one frame retires, so one call still means one
// completed frame and the engine's counter needs no special case.
class HailoAsyncRunner : public BenchRunner {
public:
    // HailoRT invokes completion callbacks on its own worker threads, and those
    // callbacks touch Stage state. Detached jobs can therefore still be in
    // flight when the run ends, so every stage must be drained *and* have its
    // ConfiguredInferModel torn down before the state the callback writes to
    // goes away. Without this the callback lands on a freed `free_slots`
    // vector — a use-after-free that ASAN catches and that shows up in the
    // wild as "corrupted double-linked list", intermittently and only on
    // models slow enough to still have work outstanding at teardown.
    ~HailoAsyncRunner() override {
        for (auto& st : stages_) st->drain();
        stages_.clear();
    }

    void configure(const BenchItem& item) override {
        if (item.depth >= 1) want_depth_ = item.depth;
    }

    void load(const std::vector<BenchMember>& members) override {
        hailo_vdevice_params_t params{};
        check(hailo_init_vdevice_params(&params), "init vdevice params");
        params.scheduling_algorithm = HAILO_SCHEDULING_ALGORITHM_ROUND_ROBIN;
        device_ = unwrap(VDevice::create(params), "VDevice::create");

        for (const auto& m : members) {
            auto st = std::make_unique<Stage>();
            st->reps = m.reps > 0 ? m.reps : 1;

            // create_infer_model already hands back a shared_ptr; InferModel is
            // abstract, so it must be held by pointer.
            st->model = unwrap(device_->create_infer_model(m.path),
                               "create_infer_model");
            // Device-native output format, same reasoning as the sync path: a
            // FLOAT32 request would dequantize on this CPU inside the call.
            for (const auto& name : st->model->get_output_names()) {
                st->model->output(name)->set_format_type(HAILO_FORMAT_TYPE_AUTO);
            }
            for (const auto& name : st->model->get_input_names()) {
                st->model->input(name)->set_format_type(HAILO_FORMAT_TYPE_UINT8);
            }

            st->configured = std::make_unique<ConfiguredInferModel>(
                unwrap(st->model->configure(), "InferModel::configure"));

            // The Depth control asks for a depth; HailoRT's own reported
            // queue size is a hard ceiling, so take the smaller of the two.
            size_t depth = std::max<size_t>(1, static_cast<size_t>(want_depth_));
            if (auto q = st->configured->get_async_queue_size()) {
                depth = std::min<size_t>(depth, std::max<size_t>(1, *q));
            }
            depth = std::max<size_t>(1, std::min<size_t>(depth, 8));
            st->depth = depth;

            for (size_t i = 0; i < depth; ++i) {
                auto slot = std::make_unique<Slot>();
                slot->bindings = std::make_unique<ConfiguredInferModel::Bindings>(
                    unwrap(st->configured->create_bindings(), "create_bindings"));
                for (const auto& name : st->model->get_input_names()) {
                    Buf b;
                    b.name = name;
                    b.bytes = PageBuffer(st->model->input(name)->get_frame_size());
                    fill_pattern(b.bytes.data(), b.bytes.size());
                    slot->bufs.push_back(std::move(b));
                    auto& back = slot->bufs.back();
                    check(slot->bindings->input(name)->set_buffer(
                              MemoryView(back.bytes.data(), back.bytes.size())),
                          "bind input");
                }
                for (const auto& name : st->model->get_output_names()) {
                    Buf b;
                    b.name = name;
                    b.bytes = PageBuffer(st->model->output(name)->get_frame_size());
                    slot->bufs.push_back(std::move(b));
                    auto& back = slot->bufs.back();
                    check(slot->bindings->output(name)->set_buffer(
                              MemoryView(back.bytes.data(), back.bytes.size())),
                          "bind output");
                }
                st->free_slots.push_back(slot.get());
                st->slots.push_back(std::move(slot));
            }

            if (describe_.empty()) {
                const auto& names = st->model->get_input_names();
                if (!names.empty()) {
                    const auto shape = st->model->input(names.front())->shape();
                    describe_ = std::to_string(shape.height) + "x" +
                                std::to_string(shape.width) + "x" +
                                std::to_string(shape.features) + " uint8 · " +
                                "depth " + std::to_string(depth);
                }
            }
            stages_.push_back(std::move(st));
        }
    }

    unsigned run_frame() override {
        for (auto& st : stages_) {
            for (int r = 0; r < st->reps; ++r) {
                fill_pipeline(*st);
                wait_one(*st);
            }
        }
        return 1;
    }

    std::string describe() const override { return describe_; }

private:
    struct Buf {
        std::string name;
        PageBuffer bytes;
    };
    struct Slot {
        std::unique_ptr<ConfiguredInferModel::Bindings> bindings;
        std::deque<Buf> bufs;  // stable addresses: bound once, reused per job
    };
    struct Stage {
        std::shared_ptr<InferModel> model;
        std::unique_ptr<ConfiguredInferModel> configured;
        std::vector<std::unique_ptr<Slot>> slots;
        std::vector<Slot*> free_slots;   // guarded by mu
        size_t depth = 1;
        size_t in_flight = 0;            // guarded by mu
        size_t completed = 0;            // guarded by mu
        std::mutex mu;
        std::condition_variable cv;
        int reps = 1;

        // Wait for every outstanding job to retire, then drop the configured
        // model so no further callback can fire, all before ~Stage lets the
        // slot bookkeeping die. Bounded: a wedged device must not hang exit.
        void drain() {
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait_for(lk, std::chrono::seconds(5),
                            [this] { return in_flight == 0; });
            }
            configured.reset();
        }
    };

    void fill_pipeline(Stage& st) {
        while (true) {
            Slot* slot = nullptr;
            {
                std::unique_lock<std::mutex> lk(st.mu);
                if (st.in_flight >= st.depth || st.free_slots.empty()) break;
                slot = st.free_slots.back();
                st.free_slots.pop_back();
                ++st.in_flight;
            }
            // Backpressure from the SDK itself, outside the lock.
            check(st.configured->wait_for_async_ready(std::chrono::milliseconds(10000)),
                  "wait_for_async_ready");
            auto job = st.configured->run_async(
                *slot->bindings, [&st, slot](const AsyncInferCompletionInfo&) {
                    std::lock_guard<std::mutex> lk(st.mu);
                    st.free_slots.push_back(slot);
                    --st.in_flight;
                    ++st.completed;
                    // notify_all, not notify_one: run_frame() and drain() can
                    // both be waiting on this condvar.
                    st.cv.notify_all();
                });
            if (!job) {
                std::lock_guard<std::mutex> lk(st.mu);
                st.free_slots.push_back(slot);
                --st.in_flight;
                throw std::runtime_error("Hailo run_async failed (status=" +
                                         std::to_string(job.status()) + ")");
            }
            job->detach();
        }
    }

    void wait_one(Stage& st) {
        std::unique_lock<std::mutex> lk(st.mu);
        if (!st.cv.wait_for(lk, std::chrono::seconds(10),
                            [&st] { return st.completed > 0; })) {
            throw std::runtime_error("Hailo async inference timed out");
        }
        --st.completed;
    }

    std::unique_ptr<VDevice> device_;
    std::vector<std::unique_ptr<Stage>> stages_;
    std::string describe_;
    // Requested in-flight depth (the Depth control). HailoRT's own reported
    // async queue size still caps it — asking for more than the SDK will queue
    // would just fail at bind time.
    int want_depth_ = 4;
};

}  // namespace

std::unique_ptr<BenchRunner> make_hailo_runner(ApiMode mode) {
    if (mode == ApiMode::Async) return std::make_unique<HailoAsyncRunner>();
    return std::make_unique<HailoSyncRunner>();
}
