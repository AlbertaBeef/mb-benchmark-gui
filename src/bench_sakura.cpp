// EdgeCortix SAKURA-II (DNA-II) — MERA 2.x C++ runtime.
//
// The artifact is a *deployment directory* produced by MERA's deploy.py, not a
// single file: it holds mera.plan, mera.json and the compiled subgraphs. So
// `BenchMember::path` names a directory here, the way it does for Axelera.
//
// The whole public surface used below is in mera_runtime.h and is plain C++17
// standard library — no asio, no spdlog, no OpenCV. Those appear in the
// vendor's cpp_runtime example and are the *example's* dependencies, not the
// runtime's; don't copy its CMakeLists.
#include "Bench.h"
#include "bench_input.h"
#include "postprocess_scrfd.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <locale>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "mera2_runtime_plan/plan_io.h"
#include "mera_runtime.h"

namespace {

using Clock = std::chrono::steady_clock;

// THE MERA LOAD MUST RUN UNDER THE CLASSIC C++ LOCALE, AND THIS IS NOT
// COSMETIC — without it the three SCRFD deployments cannot load at all
// (diagnosed 2026-12-20; they had never once loaded in the GUI).
//
// MERA bundles Apache TVM, and TVM parses a host-CPU subgraph's graph JSON
// with dmlc's JSONReader, which reads integers through `std::istream >> int`.
// `Glib::init()` calls std::locale::global(std::locale("")) — measured here,
// the global locale goes "C" -> "en_US.UTF-8" — so std::numpunct acquires a
// grouping rule with ',' as the thousands separator. mod.json's line 19 opens
// `[0, 0, 0]`, the file's first numeric array: `>> int` takes the 0, reads the
// ',' as a group separator, demands another digit, finds a space and sets
// failbit. The result is
//
//     dmlc/json.h:718: Check failed: (!is_->fail()) is false:
//     Error at Line 19, around ^``, Expect number
//
// which names neither the locale nor the file and reads like a corrupt
// artifact. It is not: strace shows all 933 bytes of mod.json read correctly
// in one call. dmlc/TVM is simply not locale-safe, and we are the GTK process
// that exposes it.
//
// Only a deployment carrying a CPU_TVM subgraph reaches that parser — here,
// exactly the three SCRFDs, whose NCHW->NHWC transpose MERA put on the host.
// ResNet-50, the YOLOs, OSNet and ArcFace are pure DNA and never touch it,
// which is why the failure looked model-specific.
//
// THE GUARD IS SCOPED TO THE LOAD, not applied process-wide: std::locale
//::global also changes how every std::ostringstream in the app formats
// numbers, and the graph axis labels are not ours to reformat as a side
// effect. Classic is the safe value for the brief window it is held.
//
// NO HEADLESS DRIVER CAN REPRODUCE THIS. Nothing in a headless driver calls
// Glib::init(), so the global locale stays classic and the bug cannot appear;
// nine such reproductions passed before the GUI was straced. `LC_NUMERIC=C`
// is the zero-code confirmation — it leaves std::locale("") without grouping.
// Note setlocale() is a red herring: that moves the C locale, this is C++'s.
struct ClassicNumericLocale {
    std::locale prev;
    ClassicNumericLocale() : prev(std::locale::global(std::locale::classic())) {}
    ~ClassicNumericLocale() { std::locale::global(prev); }
    ClassicNumericLocale(const ClassicNumericLocale&) = delete;
    ClassicNumericLocale& operator=(const ClassicNumericLocale&) = delete;
};

// WHERE mera.plan ACTUALLY LIVES. The vendor's cpp_runtime example opens
// `<deploy_dir>/mera.plan`, which is NOT where deploy.py puts it: a real
// deployment has the plan under build/<target>/compilation/ and declares that
// path in its own manifest, project.mdp:
//
//     artifact_list:
//       IP:
//       - build/IP/compilation/mera.plan
//
// Read the manifest rather than hardcoding the target subdirectory, so an
// InterpreterHw or Simulator deployment resolves too; fall back to the two
// known layouts so a hand-assembled directory still loads.
std::string find_plan(const std::string& dir) {
    namespace fs = std::filesystem;
    std::error_code ec;

    const fs::path mdp = fs::path(dir) / "project.mdp";
    if (fs::exists(mdp, ec)) {
        std::ifstream in(mdp);
        std::string line;
        while (std::getline(in, line)) {
            const std::size_t d = line.find('-');
            if (d == std::string::npos) continue;
            if (line.find(".plan") == std::string::npos) continue;
            std::string rel = line.substr(d + 1);
            const std::size_t b = rel.find_first_not_of(" \t");
            const std::size_t e = rel.find_last_not_of(" \t\r");
            if (b == std::string::npos) continue;
            rel = rel.substr(b, e - b + 1);
            const fs::path cand = fs::path(dir) / rel;
            if (fs::exists(cand, ec)) return cand.string();
        }
    }
    for (const char* rel : {"mera.plan", "build/IP/compilation/mera.plan"}) {
        const fs::path cand = fs::path(dir) / rel;
        if (fs::exists(cand, ec)) return cand.string();
    }
    throw std::runtime_error("no mera.plan under " + dir +
                             " (not a MERA deployment directory?)");
}

// THE RUN MUST RECORD ITS OWN PRECISION, because on this card the catalog
// cannot be trusted to. MERA deploys whatever it is given: a pre-quantized
// INT8 source stays INT8, but a float ONNX put through
// deploy_with_mera_wrapper compiles to float with NO calibration step and no
// warning -- the `IP BF16` line in the compile log says the same thing for
// both, so it does not distinguish them. Every other card in this project is
// INT8, so a float artifact here would silently put a half-rate figure (the
// part is 60 TOPS INT8 against 30 TFLOPS BF16) into a table of INT8 ones.
// HOST-SIDE INPUT NORMALIZATION, and the ONE place this card needs it.
//
// Every other artifact in this tree folds its preprocessing into the compile:
// a Hailo HEF carries it in the quantization, a DeepX .dxnn in the DX-COM
// JSON, and both take uint8 so letterbox()'s bytes go straight in. The
// SAKURA-II `*_bf16` deployments are the exception -- they were compiled
// straight from the source ONNX by `deploy_with_mera_wrapper()`, which does
// no calibration and folds nothing -- so they take FLOAT32 and the host owes
// them the recipe the ONNX was trained with.
//
// THE RULE IS SELF-LIMITING, which is what makes keying it on the HEAD safe:
// the host normalizes only when the input dtype is float32, and an artifact
// that folded its preprocessing in takes uint8. So a future SCRFD compiled
// WITH normalization would arrive as uint8 and never reach this table.
//
// A HEAD WITH NO ENTRY IS REFUSED, not defaulted. `(x-127.5)/128` applied to
// a model trained on ImageNet statistics produces perfectly plausible timings
// for nonsense -- exactly the failure `in_dtype8` was guarding against before
// this existed, and the reason that guard is being narrowed rather than
// dropped.
struct InputNorm {
    bool known = false;
    float mean = 0.0f;    // dst = (byte - mean) * scale
    float scale = 1.0f;
};
InputNorm input_norm(const std::string& head) {
    // SCRFD: InsightFace's published recipe, and the one this project's
    // reference runner uses --
    // `ai_reference/ai_detector_scrfd.py`: `(rgb - 127.5) / 128.0`.
    if (head == BenchSubject::kScrfdHead)
        return InputNorm{true, 127.5f, 1.0f / 128.0f};
    // `embed` IS DELIBERATELY ABSENT. ArcFace and OSNet are the other two
    // float32 deployments on this card and they want DIFFERENT recipes --
    // `(x-127.5)/127.5` and ImageNet mean/std respectively, both in
    // ai_reference/ -- so one entry each, when each has been measured. They
    // stay refused rather than borrowing SCRFD's.
    return InputNorm{};
}

// Putting the dtype in describe() lands it in the CSV's `sakura_cfg`, where a
// log can be read back and told apart.
const char* dtype_str(mera2_runtime_plan::Plan::MemoryPlan::DType t) {
    using D = mera2_runtime_plan::Plan::MemoryPlan::DType;
    switch (t) {
        case D::BOOL:    return "bool";
        case D::UINT8:   return "uint8";
        case D::INT8:    return "int8";
        case D::INT32:   return "int32";
        case D::FLOAT16: return "float16";
        case D::FLOAT32: return "float32";
        case D::INT64:   return "int64";
        case D::UNDEFINED: break;
    }
    return "?";
}

std::string shape_str(const std::vector<std::size_t>& s) {
    std::ostringstream o;
    for (std::size_t i = 0; i < s.size(); ++i) o << (i ? "x" : "") << s[i];
    return o.str();
}

// One deployment per stage, driven in order, exactly like the other runners.
class SakuraRunner : public BenchRunner {
public:
    explicit SakuraRunner(ApiMode mode) : mode_(mode) {}

    void configure(const BenchItem& it) override {
        e2e_ = it.mode == BenchMode::EndToEnd;
        head_ = it.task;
    }

    void load(const std::vector<BenchMember>& members) override {
        if (members.empty()) throw std::runtime_error("no model selected");
        // Held across every stage's plan load and Init() — see
        // ClassicNumericLocale above. Restored on the way out, including on
        // the throw paths below.
        const ClassicNumericLocale numeric_guard;
        for (const auto& m : members) {
            Stage st;
            st.name = m.name;
            st.reps = m.reps;
            // Mera2RuntimePlanLoad throws on a missing or malformed plan; its
            // message names the file, which is what we want in the status line.
            const std::string plan_file = find_plan(m.path);
            st.plan = std::make_unique<mera2_runtime_plan::Plan>(
                mera2_runtime_plan::Mera2RuntimePlanLoad(plan_file));
            // root_dir is the directory holding the plan, because the compiled
            // subgraph (sub_0000__DNA_MERA) sits beside it -- not the project
            // root, which only carries the manifest.
            st.rt = std::make_unique<MeraRuntime>(
                *st.plan, std::filesystem::path(plan_file).parent_path().string());
            st.rt->Init();

            // Fill every input ONCE, outside the timed loop. The data is
            // synthetic and identical every frame, so re-filling would time
            // this host's memset rather than the accelerator — the same rule
            // every other runner here follows.
            // InputNames() hands back the plan's own Buffer for each input,
            // which carries both the shape and the allocated byte count. Use
            // `bytes_size` rather than multiplying the shape by a guessed
            // element width: these models are quantised, so the dtype varies
            // and the buffer is padded to its alignment.
            for (const auto& in : st.rt->InputNames()) {
                const std::size_t bytes = in.second.bytes_size;
                if (void* p = st.rt->GetInputPtr(in.first); p && bytes)
                    fill_pattern(p, bytes);
                if (st.geom.empty()) {
                    st.geom = shape_str(in.second.shape);
                    st.dtype = dtype_str(in.second.data_type);
                }
            }
            // Cache what End-to-End needs. Harmless in Model-only: these are
            // pointers the runtime already owns, and nothing reads them unless
            // run_frame_e2e() is called.
            for (const auto& in : st.rt->InputNames()) {
                st.in_ptr = st.rt->GetInputPtr(in.first);
                st.in_bytes = in.second.bytes_size;
                // The plan's shape is the authority on geometry. NHWC on this
                // card's YOLO artifacts ([1,640,640,3] uint8), which is the
                // layout letterbox() already produces, so pre-processing is a
                // letterbox and nothing else.
                const auto& sh = in.second.shape;
                // LAYOUT IS READ, NOT ASSUMED. MERA deploys the SCRFDs with
                // their NCHW->NHWC transpose split out to the host
                // (sub_0000__CPU_TVM, the subgraph behind the locale bug), so
                // the DEPLOYMENT's own input is [1,3,640,640] where the YOLO
                // artifacts are [1,640,640,3]; assuming NHWC read in_c = 640.
                //
                // THAT IS NOT WHAT REFUSES THEM, THOUGH -- READ THE DTYPE
                // BEFORE BLAMING THE LAYOUT. `deploy_scrfd_*_bf16` are BF16
                // builds, so `model/input_desc.json` says
                // `[[1,3,640,640], "float32"]`: the planar write below cannot
                // help, because letterbox() produces BYTES and this input
                // wants floats (SCRFD also expects (x-127.5)/128, which the
                // catalog does not state). `in_dtype8` is what declines them,
                // and feeding bytes as floats would have produced perfectly
                // plausible timings for nonsense. The planar path stays
                // because the layout read is right either way and an 8-bit
                // NCHW artifact is a plan change away.
                if (sh.size() == 4) {
                    if (sh[3] == 3) {               // NHWC
                        st.in_h = static_cast<int>(sh[1]);
                        st.in_w = static_cast<int>(sh[2]);
                        st.in_c = 3;
                    } else if (sh[1] == 3) {        // NCHW, planar
                        st.in_c = 3;
                        st.in_h = static_cast<int>(sh[2]);
                        st.in_w = static_cast<int>(sh[3]);
                        st.nchw = true;
                    } else {                        // neither: not an image
                        st.in_h = static_cast<int>(sh[1]);
                        st.in_w = static_cast<int>(sh[2]);
                        st.in_c = static_cast<int>(sh[3]);
                    }
                }
                // The 8-bit test cannot be `bytes == w*h*3` on this card: the
                // buffer is padded to its alignment, so the size is an upper
                // bound and the DTYPE is the authority. A float input would
                // otherwise pass every shape test and then be handed RGB bytes
                // read as floats.
                using D = mera2_runtime_plan::Plan::MemoryPlan::DType;
                st.in_dtype8 = in.second.data_type == D::UINT8 ||
                               in.second.data_type == D::INT8;
                st.in_float = in.second.data_type == D::FLOAT32;
                break;
            }
            // EVERY output, not just the first -- this loop ended in a bare
            // `break`, which was enough while every decodable head was one
            // tensor and is useless for SCRFD, which is nine. The
            // single-tensor tests keep their old meaning by asking for index
            // 0 explicitly. Same change as bench_deepx.cpp.
            int oi = 0;
            for (const auto& out : st.rt->OutputNames()) {
                const auto& sh = out.second.shape;
                const bool first = (oi++ == 0);
                if (first && sh.size() == 3) {
                    st.out_ptr = static_cast<const float*>(st.rt->GetOutputPtr(out.first));
                    st.out_channels = static_cast<int>(sh[1]);
                    st.out_anchors = static_cast<int>(sh[2]);
                }
                // SCRFD: nine float32 [1, N, k] tensors, the same shape the
                // M1 produces -- MERA flattens the anchors into N, so the
                // one decoder serves this card unchanged.
                using D2 = mera2_runtime_plan::Plan::MemoryPlan::DType;
                if (sh.size() == 3 && sh[0] == 1 &&
                    out.second.data_type == D2::FLOAT32) {
                    ScrfdTensor t;
                    t.rows = static_cast<int>(sh[1]);
                    t.cols = static_cast<int>(sh[2]);
                    t.data = static_cast<const float*>(st.rt->GetOutputPtr(out.first));
                    if (t.data) st.scrfd.push_back(t);
                }
                // A CLASS VECTOR: [1,N]. `io_desc.json` for
                // deploy_resnet50_perf says Int8, and the MERA runtime exposes
                // NO scale or zero point for it (mera_runtime.h / rt.h carry
                // none), so the top-5 here is an exact RANKING with
                // uncalibrated scores -- see postprocess_yolo.h. Reading the
                // dtype is what keeps an Int8 head from being reinterpreted as
                // float, which would rank by bit pattern.
                if (first && sh.size() == 2 && sh[0] == 1 && sh[1] >= 2) {
                    st.cls_ptr = st.rt->GetOutputPtr(out.first);
                    st.cls_n = static_cast<int>(sh[1]);
                    st.cls_dt = out.second.data_type;
                }
            }
            stages_.push_back(std::move(st));
        }
    }

    unsigned run_frame() override {
        for (auto& st : stages_)
            for (int r = 0; r < st.reps; ++r) {
                if (mode_ == ApiMode::Sync) {
                    st.rt->Run();
                } else {
                    // RunAsync() submits to a per-session worker and returns.
                    // It CANNOT pipeline: the header states only one run may be
                    // in flight per MeraRuntime, and a second submission throws.
                    // So this retires exactly one frame too, and the mode costs
                    // a thread hop rather than buying overlap — which is what
                    // api_mode_note() tells the user.
                    RunHandle h = st.rt->RunAsync();
                    h.Wait();
                }
            }
        return 1;  // never batched: one Run() is one frame on this part
    }

    // THE SAKURA-II NEEDS NMS AND NOT A DECODE. Its YOLOv8 deployment already
    // emits [1,84,8400] because MERA put the DFL decode in a `mera_block`
    // subgraph -- which runs on the HOST and costs ~9% of frame time, measured.
    // So End-to-End here adds only the NMS, and the card is already paying for
    // part of the post-processing even in Model-only mode.
    // THE TEST IS "CAN A FRAME GO IN" (2026-12-28), not "is there a YOLOv8
    // head". The old `out_channels > 4` refused every classifier and all three
    // SCRFDs -- including the SCRFDs whose End-to-End figures were measured on
    // this very card once the locale bug was fixed. Boxes are `e2e_decodes()`,
    // asked separately and never as a refusal.
    bool supports_e2e() const override {
        return !stages_.empty() && image_input(stages_.front());
    }

    unsigned run_frame_e2e(const Frame& in, Detections& out, ClassResult& top,
                           StageTimes& stage_us) override {
        if (stages_.empty()) throw std::runtime_error("no model loaded");
        Stage& st = stages_.front();
        if (!image_input(st))
            throw std::runtime_error(
                "this deployment does not take an 8-bit RGB image");

        const auto t0 = Clock::now();
        lb_buf_.resize(static_cast<std::size_t>(st.in_w) * st.in_h * 3);
        const Letterbox lb = letterbox(in, st.in_w, st.in_h, lb_buf_.data());
        // Copy only what the device buffer holds: it is padded to its
        // alignment, so in_bytes is the authority, not the pixel count.
        const std::size_t px = static_cast<std::size_t>(st.in_w) * st.in_h;
        const std::uint8_t* src = lb_buf_.data();
        if (st.in_float) {
            // A BF16 DEPLOYMENT WANTS FLOATS AND ITS OWN NORMALIZATION.
            // Both the de-interleave and the scale land in `pre_us`, where
            // they belong: this is host work the pipeline genuinely has to
            // do, and it is precisely the cost End-to-End exists to expose.
            const InputNorm n = input_norm(head_);
            auto* dst = static_cast<float*>(st.in_ptr);
            if (st.in_bytes >= px * 3 * sizeof(float)) {
                if (st.nchw) {
                    for (std::size_t i = 0; i < px; ++i) {
                        dst[i]          = (src[i * 3 + 0] - n.mean) * n.scale;
                        dst[px + i]     = (src[i * 3 + 1] - n.mean) * n.scale;
                        dst[2 * px + i] = (src[i * 3 + 2] - n.mean) * n.scale;
                    }
                } else {
                    for (std::size_t i = 0; i < px * 3; ++i)
                        dst[i] = (src[i] - n.mean) * n.scale;
                }
            }
        } else if (st.nchw) {
            // letterbox() writes interleaved RGB; this input wants three
            // planes. The de-interleave lands in pre_us, where it belongs --
            // it is host work this pipeline genuinely has to do.
            auto* dst = static_cast<std::uint8_t*>(st.in_ptr);
            if (st.in_bytes >= px * 3) {
                for (std::size_t i = 0; i < px; ++i) {
                    dst[i]          = src[i * 3 + 0];
                    dst[px + i]     = src[i * 3 + 1];
                    dst[2 * px + i] = src[i * 3 + 2];
                }
            }
        } else {
            std::memcpy(st.in_ptr, lb_buf_.data(),
                        std::min(lb_buf_.size(), st.in_bytes));
        }
        const auto t1 = Clock::now();

        st.rt->Run();

        const auto t2 = Clock::now();
        out.clear();
        // A head this host cannot decode leaves `out` empty, and the frame was
        // still captured, letterboxed and inferred. Not a failure.
        if (e2e_decodes()) {
            Detections cand = decode_yolov8_output(st.out_ptr, st.out_channels,
                                                   st.out_anchors, conf_threshold());
            out = nms(std::move(cand), iou_threshold());
            unletterbox(out, lb);
        } else if (scrfd_decodes()) {
            std::vector<ScrfdBranch> br;
            if (scrfd_branches(st.scrfd, st.in_w, st.in_h, br)) {
                Detections cand = decode_scrfd(br, st.in_w, st.in_h,
                                               scrfd_conf_threshold());
                out = nms(std::move(cand), scrfd_iou_threshold());
                unletterbox(out, lb);
            }
        } else if (class_head() && st.cls_ptr && st.cls_n > 0) {
            top = parse_classes(st);
        }
        const auto t3 = Clock::now();

        stage_us.pre_us = std::chrono::duration<double, std::micro>(t1 - t0).count();
        stage_us.post_us = std::chrono::duration<double, std::micro>(t3 - t2).count();
        return 1;
    }

    std::string describe() const override {
        std::ostringstream o;
        if (stages_.empty()) {
            o << "?";
        } else {
            o << stages_.front().geom << " " << stages_.front().dtype;
        }
        o << (mode_ == ApiMode::Sync ? " \xc2\xb7 sync" : " \xc2\xb7 async (1 in flight)");
        if (stages_.size() > 1) o << " \xc2\xb7 " << stages_.size() << " stages";
        // Said in the CSV's sakura_cfg, because a run reporting 0 boxes/frame
        // is otherwise indistinguishable from one that found nothing.
        if (e2e_ && !stages_.empty())
            o << (e2e_decodes()     ? " \xc2\xb7 decode yolov8"
                 : scrfd_decodes()  ? " \xc2\xb7 decode scrfd"
                                    : " \xc2\xb7 no decode");
        return o.str();
    }

private:
    struct Stage {
        std::string name, geom, dtype;
        int reps = 1;
        // End-to-End plumbing, resolved once at load() so the per-frame path
        // does no string lookups: GetInputPtr/GetOutputPtr take names.
        void* in_ptr = nullptr;
        std::size_t in_bytes = 0;
        int in_w = 0, in_h = 0, in_c = 0;  // network input geometry, from the plan
        bool in_dtype8 = false;          // uint8/int8: what letterbox() writes
        bool in_float = false;           // float32: needs input_norm()
        bool nchw = false;               // planar input: letterbox then split
        // SCRFD: one entry per output tensor. Unlike DXRT, MERA's output
        // pointers are owned by the runtime and stable for its lifetime, so
        // these are resolved once at load() rather than per frame.
        std::vector<ScrfdTensor> scrfd;
        const float* out_ptr = nullptr;  // [1, channels, anchors]
        const void* cls_ptr = nullptr;   // [1, N] class vector
        int cls_n = 0;
        mera2_runtime_plan::Plan::MemoryPlan::DType cls_dt =
            mera2_runtime_plan::Plan::MemoryPlan::DType::UNDEFINED;
        int out_channels = 0, out_anchors = 0;
        // Plan must outlive the runtime that was constructed from it.
        std::unique_ptr<mera2_runtime_plan::Plan> plan;
        std::unique_ptr<MeraRuntime> rt;
    };
    // NO SCALE EXISTS TO PASS, and that is a property of this SDK rather than
    // an omission: the ranking is exact and the scores are not probabilities.
    static ClassResult parse_classes(const Stage& st) {
        using D = mera2_runtime_plan::Plan::MemoryPlan::DType;
        switch (st.cls_dt) {
            case D::FLOAT32:
                return topk_logits(static_cast<const float*>(st.cls_ptr),
                                   st.cls_n, kTopK);
            case D::INT8:
                return topk_quantized(st.cls_ptr, st.cls_n, kTopK, true, 0.0f,
                                      0.0f);
            case D::UINT8:
                return topk_quantized(st.cls_ptr, st.cls_n, kTopK, false, 0.0f,
                                      0.0f);
            default:
                return {};
        }
    }

    // CAN A FRAME GO IN? Two ways now, and the float one is NARROWER than
    // the byte one rather than a relaxation of it: it additionally requires
    // that input_norm() knows this head's recipe, because a float input with
    // no recipe is the case that produces plausible timings for nonsense.
    bool image_input(const Stage& st) const {
        if (!st.in_ptr || st.in_c != 3 || st.in_w <= 0 || st.in_h <= 0)
            return false;
        const std::size_t px = static_cast<std::size_t>(st.in_w) * st.in_h;
        if (st.in_dtype8) return st.in_bytes >= px * 3;
        if (st.in_float)
            return input_norm(head_).known && st.in_bytes >= px * 3 * sizeof(float);
        return false;
    }
    // THE CATALOG DECIDES, THE SHAPE CONFIRMS -- see bench_deepx.cpp for the
    // SCRFD tensor that passes the shape test and is not a YOLOv8 head.
    bool class_head() const { return head_ == BenchSubject::kClassifyTask; }

    bool e2e_decodes() const {
        return head_ == BenchSubject::kE2EHead && !stages_.empty() &&
               stages_.front().out_ptr && stages_.front().out_channels > 4 &&
               stages_.front().out_anchors > 0;
    }

    // THE CATALOG DECIDES, THE SHAPE CONFIRMS -- scrfd_branches() does the
    // confirming, per frame.
    bool scrfd_decodes() const {
        return head_ == BenchSubject::kScrfdHead && !stages_.empty() &&
               stages_.front().scrfd.size() >= 6;
    }

    ApiMode mode_;
    bool e2e_ = false;
    std::string head_;          // BenchItem::task, i.e. what the catalog says
    static constexpr int kTopK = 5;
    std::vector<std::uint8_t> lb_buf_;   // letterbox scratch, reused per frame
    std::vector<Stage> stages_;
};

}  // namespace

std::unique_ptr<BenchRunner> make_sakura_runner(ApiMode mode) {
    return std::make_unique<SakuraRunner>(mode);
}
