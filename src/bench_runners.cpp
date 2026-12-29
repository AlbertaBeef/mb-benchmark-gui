// make_runner(): picks the per-backend BenchRunner implementation, or explains
// why there isn't one. Keeps every SDK #ifdef in a single place, and records
// which (accelerator, mode) pairs the SDKs actually implement natively.
#include "Bench.h"

#include <cstdlib>
#include <dlfcn.h>
#include <thread>

#ifdef MB_HAVE_HAILO
std::unique_ptr<BenchRunner> make_hailo_runner(ApiMode mode);
#endif
#ifdef MB_HAVE_DEEPX
std::unique_ptr<BenchRunner> make_deepx_runner(ApiMode mode);
#endif
#ifdef MB_HAVE_AXELERA
std::unique_ptr<BenchRunner> make_axelera_runner(ApiMode mode);
#endif
#ifdef MB_HAVE_MEMRYX
std::unique_ptr<BenchRunner> make_memryx_runner(ApiMode mode);
#endif
#ifdef MB_HAVE_QUALCOMM
std::unique_ptr<BenchRunner> make_qualcomm_runner(ApiMode mode);
#endif
#ifdef MB_HAVE_SAKURA
std::unique_ptr<BenchRunner> make_sakura_runner(ApiMode mode);
#endif
#ifdef MB_HAVE_AKIDA
std::unique_ptr<BenchRunner> make_akida_runner(ApiMode mode);
#endif
#ifdef MB_HAVE_AXELERA
void axelera_prepare_environment();
#endif
#ifdef MB_HAVE_QUALCOMM
void qualcomm_prepare_environment();
#endif

// MERA's host-side ops are OpenMP, and OpenMP's default thread count is the
// core count. ON A 128-CORE HOST THAT IS CATASTROPHIC, and the right cap is
// NOT the vendor's. Measured 2026-12-09 through this runner at 800 MHz, 1000
// frames, fps:
//
//     OMP   ResNet-50   YOLOv8s      ResNet-50 is 4 subgraphs and almost no
//       4      788.6      126.4      host work; YOLOv8s is 26 subgraphs with
//       8      788.3      139.1      0.28 ms of reorder+ops per frame, so it
//      16      786.6      146.7      scales with threads where ResNet-50 is
//      24      752.7      149.2      flat and then degrades.
//      64      697.7      148.8
//     128      227.3        -        (unconstrained: a 71% loss)
//
// 16 is within 2% of BOTH models' own best. The vendor's measure.py caps
// itself at min(4, cores), which is right for ResNet-50 and costs YOLOv8s
// 15% -- that cap is what made our runner look 20% slower than their tool
// until the sweep above was run. At 16 the two agree to 1.7% on YOLOv8s
// (6.70 ms against their 6.59) and to 0.4% on ResNet-50.
//
// SETENV IS TOO LATE AND THAT IS THE WHOLE POINT. libmera2_runtime.so is
// LINKED, not dlopened, so libgomp.so.1 initialises during program startup --
// before main(), and therefore before this function can run. It reads
// OMP_NUM_THREADS exactly once, so setting the variable here moves ResNet-50
// from 260 to only ~324 fps instead of 789. Measured; do not "fix" this back
// to a setenv.
//
// omp_set_num_threads() is the runtime API and works after initialisation.
//
// BUT IT SETS A PER-THREAD ICV, AND THAT DOES BITE -- an earlier version of
// this comment said "identical to within 0.1%, so the per-thread ICV concern
// does not bite here", which was measured with a headless driver that loads
// and runs on the MAIN thread. The GUI does not: `BenchEngine::Worker` owns
// its runner for the worker thread's whole life, so capping on the main
// thread in prepare_backend_environment() left every actual benchmark running
// at libgomp's default of one thread per core. Caught 2026-12-09 from
// logs/mb-benchmark-20261209-075934.csv -- GUI best against the headless
// figure: ResNet-50 499.7 vs 787.4, YOLOv8m 62.0 vs 101.5, ArcFace 1210.6 vs
// 1726.3, YOLOv8s 146.9 vs 200.0 -- 60-73% of the rate, and erratic with it
// (ResNet-50 bounced 188.8 / 334.6 / 499.7 across one 8 s run), which is what
// 128-way oversubscription looks like rather than a slow card.
//
// So it is called from make_runner() as well, which the Worker runs on its own
// thread (the stagger wait sits immediately before it). Both call sites stay:
// the cap is idempotent and costs one dlsym, and keeping the main-thread one
// means a headless driver that only calls prepare_backend_environment() still
// gets it. It is reached with dlsym
// rather than -fopenmp so the build gains no OpenMP dependency of its own --
// libgomp is already in the process, pulled in by the MERA libraries. If it
// ever isn't, the lookup fails and this degrades to a no-op: a slow
// benchmark, never a broken one.
//
// CAVEAT, not yet measured: this is PROCESS-WIDE, so it caps any other
// backend that uses OpenMP too. Nothing here suggests harm -- per-thread CPU
// during a MemryX depth-4 run peaks at 19% of one core -- but it is not
// verified against the other four cards. Only set when the user has not, so
// an explicit OMP_NUM_THREADS always wins.
static void sakura_prepare_environment() {
    if (::getenv("OMP_NUM_THREADS")) return;   // an explicit value always wins
    unsigned n = std::thread::hardware_concurrency();
    if (n == 0) n = 4;                          // unknowable: the vendor's cap
    if (n > 16) n = 16;                         // see the table above
    if (auto* f = reinterpret_cast<void (*)(int)>(
            ::dlsym(RTLD_DEFAULT, "omp_set_num_threads")))
        f(static_cast<int>(n));
}

void prepare_backend_environment() {
#ifdef MB_HAVE_AXELERA
    axelera_prepare_environment();
#endif
#ifdef MB_HAVE_QUALCOMM
    qualcomm_prepare_environment();
#endif
#ifdef MB_HAVE_SAKURA
    sakura_prepare_environment();
#endif
}

// Which cards can run End-to-End. A STATIC TABLE, and it must agree with each
// runner's own `supports_e2e()`: the panel has to answer this before any device
// is opened, and make_runner() wants a device. They are checked against each
// other at run time -- a card the table claims but the runner refuses fails
// loudly with "no End-to-End path on this backend", it does not quietly drop
// to model-only.
//
// What is missing is `run_frame_e2e()` itself -- a letterbox into that card's
// own input buffer and a sync run -- NOT a decoder. Said that way since
// 2026-12-28, because the mode no longer needs one: a model whose head this
// host cannot decode runs End-to-End and reports no boxes. So the four
// outstanding cards are outstanding for less than they were:
//   MemryX   was blocked on the decode (its `<name>_post` head is deliberately
//            never extracted). For a CLASSIFIER that blocker is now gone --
//            what is left is writing the path.
//   Axelera  same: the unpad/dequant was only ever needed to decode. The path
//            itself is unwritten.
//   Qualcomm outputs stay quantized on purpose -- dequantizing a detection
//            head on that SoC costs more than the inference did. Again, only
//            the boxes needed it.
//   Akida    genuinely structural: one model per run, and the mesh is
//            reprogrammed per sequence.
bool accel_has_e2e(Accel a) {
    switch (a) {
        case Accel::Hailo:
        case Accel::DeepX:
        case Accel::Sakura:
            return true;
        case Accel::MemryX:
        case Accel::Axelera:
        case Accel::Qualcomm:
        case Accel::Akida:
            return false;
    }
    return false;
}

const char* api_mode_name(ApiMode m) {
    return m == ApiMode::Sync ? "Sync API" : "Async API";
}

// Verified 2026-08-04 against the installed headers AND `nm -D` on the shipped
// libraries — not assumed, and not taken from vendor docs:
//   Hailo    — InferVStreams::infer() / ConfiguredInferModel::run(), and
//              ConfiguredInferModel::run_async() + AsyncInferJob::wait().
//              (Two further async surfaces exist — raw Stream read_async/
//              write_async, and the internal ConfiguredNetworkGroup::infer_async
//              — neither is used here.)
//   DeepX    — InferenceEngine::Run(), and RunAsync() -> jobId + Wait(jobId).
//              RegisterCallback() also exists; unused. No queue-depth query, so
//              the depth is ours to self-throttle.
//   MemryX   — MxAcclMT::run() blocks with a timeout; MxAccl::connect_stream()
//              is the callback/streaming surface. NOTE: it is the *class* that
//              differs, not the SDK — an earlier version of this file claimed
//              MemryX had no blocking call, which was wrong.
//   Axelera  — axr_run_model_instance() only. All 41 axr_* symbols enumerated;
//              exactly one is inference and it blocks. The 233 ze* symbols are
//              the statically linked oneAPI Level Zero loader — model-agnostic,
//              so not an async path without reimplementing the model loader.
//   Qualcomm — QnnGraph_execute() only; the shim exposes no submit/poll pair and
//              nothing in it references executeAsync. Verified on the aarch64
//              IQ-9075; the QNN headers are absent on x86_64 hosts, so this one
//              cannot be re-checked here.
bool api_mode_is_native(Accel a, ApiMode m) {
    switch (a) {
        case Accel::Hailo:
        case Accel::DeepX:
        case Accel::MemryX:
            return true;  // both modes native
        // Axelera's async entry point is real and, since 2026-09-20, measured
        // WORKING on 1.8.0 (axr::AsyncExecutor, 387.7 fps on ResNet-50 batch 1)
        // — but the vendor still marks it INTERNAL and not part of the stable
        // ABI, and it refuses any multi-kernel artifact, so it cannot reach the
        // 4-core batched build that sync uses. Not "native" in the sense this
        // predicate means: "the vendor supports it".
        case Accel::Axelera:
        case Accel::Qualcomm:
            return m == ApiMode::Sync;
        // Sakura has BOTH natively: MeraRuntime::Run() and RunAsync(), which
        // returns a RunHandle with Wait/WaitFor/Ready. The vendor supports it,
        // which is what this predicate means -- see api_mode_note() for why it
        // nevertheless buys no throughput.
        case Accel::Sakura:
            return true;
        // Akida's public C++ API is Model::forward(), which blocks until the
        // whole batch is back. The engine-level HardwareDevice::enqueue()/
        // fetch() pair exists, but it is below the Model API (no mapping, no
        // multi-pass handling) and not what BrainChip documents for inference.
        case Accel::Akida:
            return m == ApiMode::Sync;
    }
    return false;
}

// No `default:` on purpose — -Wswitch then catches a newly added Accel here.
// (make_runner()'s switch below *does* have one and will not warn; check it by
// hand when adding a card.)
bool accel_has_both_api_modes(Accel a) {
    switch (a) {
        case Accel::Hailo:
        case Accel::DeepX:
        case Accel::MemryX:
            return true;
        // Axelera joined this list with Voyager 1.8, which added
        // axr_run_async_model_instance(). The mode is OFFERED even though the
        // call currently returns AXR_ERROR_NOT_IMPLEMENTED — same principle as
        // the Qualcomm Backend control: the entry point genuinely exists, the
        // failure is loud and names its own cause, and hiding it would mean the
        // UI disagreeing with the SDK. See api_mode_note().
        case Accel::Axelera:
            return true;
        case Accel::Qualcomm:
            return false;
        case Accel::Sakura:
            return true;
        case Accel::Akida:
            return false;
    }
    return false;
}

// The mode a card's row starts in.
//
// Async everywhere it is the faster path — and on four of the five cards it is,
// by 3-4x. Axelera is the exception and starts in **Sync**: its 1.8 async
// executor refuses any multi-kernel artifact, so choosing Async drops the run
// to the batch-1 build and ~1/5 of the throughput (387.7 fps against 1967 for
// 4-core batched sync, ResNet-50, measured 2026-09-20). A default that quietly
// costs 5x is not a default.
//
// No `default:` — -Wswitch then catches a newly added Accel here.
ApiMode accel_default_api_mode(Accel a) {
    switch (a) {
        case Accel::Hailo:
        case Accel::DeepX:
        case Accel::MemryX:
        case Accel::Qualcomm:
            return ApiMode::Async;
        case Accel::Axelera:
        case Accel::Sakura:
        case Accel::Akida:
            return ApiMode::Sync;
    }
    return ApiMode::Async;
}

const char* accel_sole_api_mode_note(Accel a) {
    switch (a) {
        case Accel::Hailo:
        case Accel::DeepX:
        case Accel::MemryX:
            return "";
        case Accel::Axelera:
            return "";   // both modes offered since 1.8; see api_mode_note()
        case Accel::Qualcomm:
            return "Sync only \u2014 QNN has no async graph-execute";
        case Accel::Sakura:
            return "";   // both offered; see api_mode_note()
        case Accel::Akida:
            return "Sync only \u2014 Model::forward() blocks per batch";
    }
    return "";
}

const char* api_mode_note(Accel a, ApiMode m) {
    // Sakura is checked BEFORE the native early-return, because its async mode
    // is native AND WORSE: mera_runtime.h states only one run may be in flight
    // per MeraRuntime and a second RunAsync() throws, so it is a thread hop
    // around the same serialised device rather than a pipeline.
    //
    // Measured 2026-12-09, ResNet-50, 800 MHz, 1000 frames, this runner:
    //     sync   788.7 / 788.4 / 788.2 fps   (0.06% spread)
    //     async  295.7 / 197.8 fps           (2.7-4x slower, and erratic)
    // The variance is the handoff, not the device -- sync on this part is one
    // of the most repeatable figures in this project.
    //
    // Offered anyway, on the Axelera precedent: the entry point is genuinely
    // the vendor's, so hiding it would make the UI disagree with the SDK. But
    // without this note a mode that is "supported" reads as the faster one.
    if (a == Accel::Sakura && m == ApiMode::Async)
        return "1 run in flight \xc2\xb7 measured 2.7-4x SLOWER than sync";
    if (api_mode_is_native(a, m)) return "";
    if (a == Accel::Axelera) {
        // Measured, not feared: it runs. What it cannot do is use a
        // multi-core build — AsyncExecutor takes one kernel at stage 0 — so
        // the runner drops to batch 1 and the card runs ~5x slower than
        // 4-core sync. The note has to say that, or a mode that "works" reads
        // as the faster one.
        return "1.8 internal API · batch-1 build only · slower than sync";
    }
    // Unlike Axelera's, this one is a measured ~1.45x at depth 4 — but it is
    // host-side pipelining, not a vendor async API, and must not read as one.
    if (a == Accel::Qualcomm) return "host threads · no async API";
    return "emulated";
}

std::unique_ptr<BenchRunner> make_runner(Accel a, ApiMode mode, std::string* err) {
    switch (a) {
#ifdef MB_HAVE_HAILO
        case Accel::Hailo: return make_hailo_runner(mode);
#endif
#ifdef MB_HAVE_DEEPX
        case Accel::DeepX: return make_deepx_runner(mode);
#endif
#ifdef MB_HAVE_AXELERA
        case Accel::Axelera: return make_axelera_runner(mode);
#endif
#ifdef MB_HAVE_MEMRYX
        case Accel::MemryX: return make_memryx_runner(mode);
#endif
#ifdef MB_HAVE_QUALCOMM
        case Accel::Qualcomm: return make_qualcomm_runner(mode);
#endif
#ifdef MB_HAVE_AKIDA
        case Accel::Akida: return make_akida_runner(mode);
#endif
#ifdef MB_HAVE_SAKURA
        case Accel::Sakura:
            // On THIS thread, not just the main one: the OpenMP cap is a
            // per-thread ICV and the Worker owns the runner for its own
            // thread's life. See sakura_prepare_environment() above.
            sakura_prepare_environment();
            return make_sakura_runner(mode);
#endif
        default: break;
    }
    if (err) {
        *err = std::string(accel_name(a)) + ": " + accel_unavailable_reason(a);
    }
    return nullptr;
}
