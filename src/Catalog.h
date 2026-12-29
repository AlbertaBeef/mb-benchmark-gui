// What can be benchmarked, where it comes from, and where it lives locally.
//
// The catalog is *data*, read from `config/models.conf` — see that file for the
// format. Nothing about which models exist is compiled in; adding one is an
// edit to the config.
//
// It is organised around *logical* subjects rather than files: one row is
// "YOLOv8s", not "yolov8s.hef". Each row resolves to a different artifact per
// vendor (`yolov8s.hef` / `YoloV8S.dxnn` / `yolov8s-coco-onnx`), which is what
// makes the interesting comparison possible — the same model run on several
// accelerators at once, their FPS and FPS/W side by side.
//
// Artifacts live under `models/<vendor>/<accelerator>/` and are downloaded on
// demand by Fetcher; see `local_path()`.
//
// No GTK dependency: pure data, like Probes.
#pragma once

#include <string>
#include <vector>

// Accelerators this GUI can drive. The order fixes the series order in every
// graph and indexes the per-accelerator arrays below.
// Qualcomm is appended rather than inserted: accel_index()/accel_at() are raw
// casts, so the position of an existing card is load-bearing (graph series
// order, the watts[] slots, Catalog::vendors_[]).
// ALPHABETICAL, since 2026-10-31 (was Hailo, MemryX, DeepX, Axelera — the
// order the backends were written in). Changed deliberately, as a whole-project
// reorder: see the note on "append, never insert" below, and keep
// Probes::discover() and tools/csv-to-html-plot.py's ACCEL_ORDER in step.
// APPENDED, NEVER INSERTED -- accel_index()/accel_at() are raw casts, so a
// card's position indexes watts[], Catalog::vendors_[] and every graph series.
// Sakura (2026-12-09) appends AND keeps the alphabetical order this enum has
// had since 2026-10-31, because S follows Q; that is luck, not licence. An
// insert is still a whole-project change -- see CLAUDE.md.
// Akida (2026-12-09) is the first append that BREAKS the alphabetical order
// (A belongs first). Appended anyway: moving every card's index to keep the
// order cosmetic is exactly the whole-project change the rule above forbids.
enum class Accel { Axelera, DeepX, Hailo, MemryX, Qualcomm, Sakura, Akida };
inline constexpr int kAccelCount = 7;

inline int accel_index(Accel a) { return static_cast<int>(a); }
inline Accel accel_at(int i) { return static_cast<Accel>(i); }

// Display name — also the `device_name` Probes reports for this card, which is
// what pairs a benchmark's frame rate with the watts that produced it.
const char* accel_name(Accel a);
// Lowercase vendor key used in the config and in the models path ("hailo").
const char* accel_vendor(Accel a);

// Was this backend's SDK found at build time?
bool accel_compiled_in(Accel a);
// Why a backend is unavailable, or "" when it is fine.
const char* accel_unavailable_reason(Accel a);

// Should this card appear in the UI at all?
//
// A card that fails this is hidden *completely* — no Inference checkbox, no
// settings tab, no Graphs filter checkbox, no legend entry and no trace on the
// benchmark graphs. This replaced showing every card greyed-out with its
// reason: on a host that builds one or two backends (the IQ-9075 builds Hailo
// and Qualcomm only) the greyed majority was most of the panel, and a Qualcomm
// card greyed because a model has no artifact looked identical to a MemryX card
// greyed because the SDK is absent.
//
// Two tests, both must pass: the backend is compiled in, AND (for the four
// M.2 cards) a PCI device with that vendor's id is enumerated in sysfs. The
// second half was added 2026-11-16: until then this was build-time only, so a
// host with every SDK installed but one card fitted (the Strix Halo, Hailo
// only) showed four cards, and ticking the absent three stalled every run in
// "starting" and made Stop wait out their load timeouts.
//
// The original objection to runtime detection was that it needed each
// vendor's enumeration API on the GUI thread, and that a false negative would
// hide a working card. Reading sysfs avoids the first entirely, and testing
// enumeration rather than driver binding keeps the second to "the card is not
// on the bus". The Qualcomm NSP is part of the SoC and stays build-time.
// $MB_BENCH_ALL_ACCELS=1 restores the build-time rule. Every UI site asks this
// one question; extend here, not at the call sites.
bool accel_present(Accel a);
// Why accel_present() is false — "no backend in this build" or "compiled in,
// but no such PCI device" — or "" when the card is shown.
const char* accel_hidden_reason(Accel a);

// How a vendor's artifacts are obtained.
enum class Fetch {
    File,     // GET <url>/<artifact>, save as-is
    Zip,      // GET <url>/<artifact>.zip, extract `strip` flat into <artifact>/
    ZipFile,  // GET <url>/<stem(artifact)>.zip, extract the single <artifact>
    None,     // no public source; the user drops files in by hand
};

// One vendor's download source and local layout, from a [vendor:*] section.
struct VendorSource {
    std::string vendor;       // "hailo"
    std::string accelerator;  // "hailo-8" — the models/<vendor>/<here>/ segment
    std::string url;          // base URL, artifact name appended
    Fetch fetch = Fetch::None;
    std::string strip;        // Zip only; %m -> artifact name, %c -> core build
    // Zip only. Which per-core-count subtrees to pull out of the ONE archive.
    // Voyager ships every core build in a single zip (1/ 2/ 3/ 4/ quantized/),
    // and bench_axelera.cpp looks for them on disk as <artifact>-<N>core — so
    // without this they had to be extracted by hand and a fresh checkout fell
    // back to batch 1 on every model. The first entry lands in <artifact>
    // itself; the rest in <artifact>-<N>core. Empty means {1}, i.e. the old
    // single-subtree behaviour.
    std::vector<int> core_builds;
    std::string dir;          // resolved models/<vendor>/<accelerator>
};

// One inference stage of a benchmark subject.
struct BenchMember {
    std::string name;  // "yolov8s"
    std::string path;  // absolute path to the artifact (Axelera: its directory)
    // How many times this stage runs per benchmark frame. Detectors run once;
    // a recognizer in a real cascade would run once per detected object, but a
    // synthetic benchmark has no detections, so every stage is 1 here. Kept as
    // a field so a "crops per frame" knob can be added without a redesign.
    int reps = 1;
};

// One artifact that may need downloading.
struct Artifact {
    Accel accel = Accel::Hailo;
    std::string name;   // artifact name as it appears in the config
    std::string path;   // where it must end up locally
    bool local = false;  // no public source — never fetch, just use if present
    bool present = false;
};

// A logical model or pipeline, plus the per-vendor resolution of its stages.
// `members[i]` is empty when accelerator `i` has no artifact configured.
struct BenchSubject {
    std::string id;      // "yolov8s" / "track_yolov8s"
    std::string name;    // "YOLOv8s"
    std::string detail;  // "person detection · 640×640"
    // WHAT THIS MODEL'S OUTPUT IS, from `task =` in the config -- the only
    // per-model metadata the catalog has ever carried beyond its name.
    //
    // It exists for ONE question: can End-to-End decode this model? The panel
    // has to answer that before a run starts, and until 2026-12-24 it could
    // not -- it gated on the CARD alone (accel_has_e2e), so ResNet-50 in
    // End-to-End left all three capable cards ticked, started, and sat at
    // 0 fps on every one of them while each runner's supports_e2e() correctly
    // refused. Three such runs are in logs/mb-benchmark-20261222-194949.csv.
    //
    // The value names the HEAD, not the job: "detect.scrfd" is as much a
    // detector as "detect.yolov8" and this host cannot decode it, so a bare
    // `detect` would have re-created the same bug one model over.
    // Unstated means unknown, and unknown draws no boxes -- see has_e2e_head().
    std::string task;
    // WHAT THIS MODEL TAKES IN, from `input =` in the config: `image` or
    // `audio`. The output above says whether the overlay can draw; this says
    // whether End-to-End applies at all, and they are genuinely independent --
    // DS-CNN is `classify` on an MFCC and ResNet-50 is `classify` on a frame.
    // Unstated means unknown, and unknown is not offered -- has_image_input().
    std::string input;
    // WHICH NAMES ITS CLASS INDICES MEAN, from `labels =`. Only a classifier
    // needs one, and only the overlay reads it -- a runner returns indices and
    // has no business knowing what they are called. Empty means "print the
    // index", which is what an unlabelled model honestly produces.
    std::string labels;
    bool is_pipeline = false;
    std::vector<BenchMember> members[kAccelCount];
    // True when every stage's artifact is on disk for that accelerator. A
    // subject that is configured but not yet downloaded shows as pending.
    bool ready[kAccelCount] = {false, false, false, false, false, false, false};

    // The detection head postprocess_yolo.{h,cpp} decodes. A second decoder
    // means a second value here and a test that accepts both; it does NOT
    // mean relaxing this to a prefix match on "detect".
    static constexpr const char* kE2EHead = "detect.yolov8";

    // ...AND HERE IS THAT SECOND VALUE (2026-12-28), decoded by
    // postprocess_scrfd.{h,cpp}. It is a separate constant and a separate
    // file because SCRFD shares no decode with YOLOv8 -- anchors instead of
    // DFL, four distances instead of a centre and a size, nine tensors
    // instead of one -- so the rule above is followed rather than bent.
    static constexpr const char* kScrfdHead = "detect.scrfd";

    // What End-to-End can actually push through a card: a frame.
    static constexpr const char* kImageInput = "image";

    // The head whose output is a class vector, i.e. the one the overlay can
    // turn into a top-1. AN EMBEDDING IS NOT A CLASS VECTOR: OSNet's output is
    // 1x1x512 and satisfies every shape test a classifier's does, so without
    // this the view confidently reported "class 210, 1.3%" for a
    // re-identification embedding. Same class of mistake as reading an SCRFD
    // tensor as a YOLOv8 head -- shape is not a head.
    static constexpr const char* kClassifyTask = "classify";

    // MAY THIS SUBJECT BE RUN End-to-End AT ALL? Asked by the panel BEFORE any
    // device is opened, so it answers from the catalog and not from an
    // artifact -- the per-artifact half of the same question is
    // BenchRunner::supports_e2e(), asked after load(), and both must say yes.
    //
    // THE TEST IS THE INPUT, NOT THE OUTPUT, and that correction is the whole
    // of 2026-12-28. It was `task == kE2EHead` for one day, which refused
    // every classifier, all three SCRFDs and both embedders -- eleven of the
    // twelve rows -- on the grounds that their boxes could not be drawn. But
    // End-to-End measures capture + pre-process + inference, and every one of
    // those models has that cost; only the OVERLAY needs a decoder. Conflating
    // the two questions threw away the mode for most of the catalog to protect
    // a picture.
    //
    // DS-CNN is why this cannot be derived from `task`: it is `classify` like
    // ResNet-50 and takes a 49x10 MFCC, not a frame. There is nothing to
    // letterbox into it, so the catalog has to say.
    bool has_image_input() const {
        return stage_input() == kImageInput;
    }

    // Can the overlay draw boxes? A separate question, and the one `task`
    // answers. False is not a refusal: the run goes ahead and reports no
    // detections, which is what `no decode` in <vendor>_cfg records.
    bool has_e2e_head() const {
        const std::string& t = stage_task();
        return t == kE2EHead || t == kScrfdHead;
    }

    // A PIPELINE ANSWERS FOR ITS FIRST STAGE, because run_frame_e2e() on every
    // runner uses stages_.front() and nothing else -- there is no multi-stage
    // End-to-End path anywhere in this tree. So a cascade in this mode is a
    // measurement of its detector, and `bench_mode` says `end-to-end (stage 0)`
    // rather than letting the row's name imply the whole chain ran.
    //
    // Set from the member model at parse time (Catalog.cpp), since a
    // [pipeline:] section states neither key itself.
    std::string stage0_task;
    std::string stage0_input;
    const std::string& stage_task() const {
        return is_pipeline ? stage0_task : task;
    }
    const std::string& stage_input() const {
        return is_pipeline ? stage0_input : input;
    }

    bool configured(Accel a) const { return !members[accel_index(a)].empty(); }
    bool runnable(Accel a) const {
        return configured(a) && ready[accel_index(a)];
    }
    bool configured_anywhere() const;
};

// A single unit of work handed to the engine: one subject on one card.
// Which of a vendor's two inference APIs to drive. Lives here rather than in
// Bench.h because BenchItem carries it per card, and Bench.h already includes
// this header; putting it the other way round would invert the dependency.
//
// The five SDKs are NOT symmetric — see accel_has_both_api_modes(). Hailo,
// DeepX and MemryX ship both a blocking and an async/streaming surface; Axelera
// and Qualcomm have no async inference API at all.
enum class ApiMode { Sync, Async };

// HOW MUCH WORK IS IN THE TIMED LOOP. A second axis, independent of `Source`
// in frame_source.h: Source says where bytes come from, this says what is
// measured around them. All six combinations are meaningful.
//
// ModelOnly is the pre-2026-12-20 behaviour and the DEFAULT, because it is
// what every figure in docs/reports/accel-compare was taken with: the input
// buffer is filled once at load() and the same bytes are pushed through the
// device for the whole run, so the number is the accelerator and its SDK
// rather than this host preparing a frame.
//
// EndToEnd adds per-frame capture, pre-processing and post-processing. Its
// frame rate is NOT comparable with a ModelOnly one and its fps/W measures a
// different thing -- which is why `bench_mode` is a CSV column rather than a
// detail: without it two runs' rates are silently incomparable.
enum class BenchMode { ModelOnly, EndToEnd };

const char* bench_mode_name(BenchMode m);

// Where Stream mode takes its bytes from. Synthetic is the default and is
// bit-identical to the old fill_pattern() path -- see frame_source.h.
enum class SourceKind { Synthetic, File, Camera };

const char* source_kind_name(SourceKind s);

// Resolved once per run and handed to every worker, so all cards in a run see
// the same source description in the log.
struct SourceSpec {
    SourceKind kind = SourceKind::Synthetic;
    std::string file;        // SourceKind::File
    std::string camera_bus;  // SourceKind::Camera -- bus_info, NEVER /dev/videoN
};

// One line naming the source, kind first: "synthetic", "file <path>",
// "camera <bus_info>". This is what the CSV's `bench_source` column carries,
// so it lives here beside the enum rather than in the logger -- a second
// spelling somewhere else is a second thing to keep in step.
std::string source_label(const SourceSpec& s);

// CLASS NAMES FOR A CLASSIFIER'S TOP-K, read from config/labels-<set>.txt
// beside the binary like every other config file here. `set` is a model's
// `labels =` key.
//
// A MISSING FILE IS A GAP, NOT A FAILURE: the overlay then prints "class 207"
// instead of "golden retriever", which is still the model's answer. Losing the
// whole top-5 because a text file moved would be the wrong trade. Loaded once
// per set and cached; safe to call from the GTK thread only.
const std::vector<std::string>& class_labels(const std::string& set);

// `cls` -> a name, accounting for a 1001-long vector's leading background
// class. Never empty: falls back to "class <n>".
std::string class_label_name(const std::vector<std::string>& labels, int cls,
                             int classes);

struct BenchItem {
    std::string label;  // "YOLOv8s"
    Accel accel = Accel::Hailo;
    std::vector<BenchMember> members;
    // Per-card settings from the accelerator tabs. Defaults mean "leave alone".
    // Axelera: AIPU cores to claim (num_sub_devices on axr_device_connect).
    // The Metis has 4. This is the card's real concurrency primitive — an
    // earlier version exposed "streams" (host threads) instead and derived the
    // core count from it, which opened one device connection per stream and
    // made each connect reload the card's firmware.
    // 2 by default: claiming all four wedges this Metis, and 3 sits one step
    // from that cliff (see bench_axelera.cpp and Known issues).
    int cores = 2;
    int freq_mhz = 0;   // MemryX: MPU clock to request, 0 = don't touch it
    // Which inference API this card drives. Per card, not per run: the SDKs are
    // not symmetric, so one global choice offered a mode that does not exist on
    // some of them. Cards without both modes ignore this and always run the one
    // they have.
    ApiMode api_mode = ApiMode::Async;
    // Frames this card keeps in flight. Every backend has some form of it, but
    // the mechanism differs — see the Depth control in each tab:
    //   Hailo    async queue depth (capped by get_async_queue_size())
    //   DeepX    RunAsync job depth
    //   MemryX   connect_stream permit depth
    //   Axelera  double_buffer — the card's ONLY buffering knob, so 1 or 2
    //   Qualcomm engines in flight per NSP
    // On a card offering both API modes, Sync forces it to 1 by definition.
    int depth = 4;
    // Stream mode. Per RUN, not per card -- there is one input source, so
    // these are the same for every item in a run (like the frame-rate cap and
    // the fan, and unlike cores/depth/api_mode).
    BenchMode mode = BenchMode::ModelOnly;
    // End-to-End on a PIPELINE: only stage 0 is fed and timed, so the CSV must
    // not record it as if the cascade ran. Set by ControlPanel::selection();
    // MainWindow writes `end-to-end (stage 0)` into bench_mode when it is set.
    bool e2e_stage0 = false;
    // WHICH HEAD THE CATALOG SAYS THIS IS, so a runner decodes only what it was
    // told to. `BenchSubject::stage_task()`, copied in because a runner has no
    // Catalog -- and because SHAPE IS NOT A HEAD: DeepX's SCRFD-2.5G hands back
    // a 3-D tensor with more than four channels, passed the old "looks like
    // [1,84,8400]" test, and was decoded as YOLOv8 into one confident, entirely
    // fictional box. Plausibly placed and consistently wrong is the hardest
    // kind of wrong to see in a demo.
    std::string task;
    SourceSpec source;
    // Target frame rate for this run, 0 = unpaced. BenchEngine paces its own
    // loop from the same number, which is enough for a backend that submits
    // inside run_frame(). Backends whose producers free-run on their own
    // threads (MemryX's SDK callbacks, Qualcomm's workers, Axelera under
    // MB_AXELERA_MULTI_INSTANCE) must pace at the point of submission instead,
    // or the cap throttles the frame counter while the card runs flat out —
    // measured, see bench_pacer.h.
    double target_fps = 0.0;
    // Seconds this card waits before it even creates its runner. Set by
    // ControlPanel::selection() when Inference -> Stagger is on: the k-th
    // enabled card, in Accel order, gets k x the delay. Exists to test
    // whether four cards ramping on the shared 3.3 V supply in the same
    // second is what wedges the Axelera. 0 = start at once.
    double start_delay_s = 0.0;
    // Qualcomm: how many of the SoC's NSPs to claim. QCS9075 has 2, each with
    // its own VTCM, addressed as QNN device ids 0 and 1. Measured ~2.3x on
    // OSNet, so unlike Axelera's cores there is no reason to default below the
    // maximum — nothing here wedges.
    int nsps = 2;
    // Qualcomm: HTP DCVS mode. Empty means "leave the governor alone", which is
    // not a neutral choice — a short inference can finish before the governor
    // ramps, so the default states a mode rather than inheriting one.
    std::string perf_mode = "burst";
    // Qualcomm: which QNN backend library to dlopen. Only the HTP one can load
    // the context binaries the catalog ships; see bench_qualcomm.cpp.
    std::string qnn_backend;
};

class Catalog {
public:
    // Read config/models.conf and resolve every artifact against the local
    // models tree. `notes` (optional) collects human-readable diagnostics.
    // Safe to call again to pick up newly downloaded files.
    void discover(std::vector<std::string>* notes = nullptr);
    // Re-stat every artifact and refresh the `ready` flags, without re-parsing.
    void refresh_presence();

    const std::vector<BenchSubject>& models() const { return models_; }
    const std::vector<BenchSubject>& pipelines() const { return pipelines_; }

    // Every distinct artifact the config names, in download order.
    const std::vector<Artifact>& artifacts() const { return artifacts_; }
    const VendorSource& vendor(Accel a) const { return vendors_[accel_index(a)]; }

    // Root of the local models tree (`<repo>/models`), and the config file
    // actually read (empty when none was found).
    const std::string& models_root() const { return models_root_; }
    const std::string& config_path() const { return config_path_; }
    // Artifacts that are missing and have a source — what Fetcher will pull.
    std::vector<Artifact> missing_downloadable() const;

private:
    void resolve_paths();

    std::vector<BenchSubject> models_, pipelines_;
    std::vector<Artifact> artifacts_;
    VendorSource vendors_[kAccelCount];
    std::string models_root_, config_path_;
};
