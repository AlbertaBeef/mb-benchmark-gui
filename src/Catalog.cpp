#include "Catalog.h"

#include <sstream>

#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>

namespace fs = std::filesystem;

namespace {

// Directory holding this executable; the repo is one level up (binary lives in
// build/), so config/ and models/ resolve regardless of working directory.
fs::path exe_dir() {
    char buf[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return fs::current_path();
    buf[n] = '\0';
    return fs::path(buf).parent_path();
}

std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

// Minimal INI reader: [section] headers and `key = value` lines, '#' comments.
// Sections are kept in file order (the config's order is the UI's order) and
// duplicate keys within a section take the last value.
struct Section {
    std::string header;                            // "model:yolov8s"
    std::vector<std::pair<std::string, std::string>> kv;

    const std::string* get(const std::string& key) const {
        for (const auto& p : kv)
            if (p.first == key) return &p.second;
        return nullptr;
    }
    std::string value(const std::string& key, const std::string& dflt = {}) const {
        const std::string* v = get(key);
        return v ? *v : dflt;
    }
    // "model:yolov8s" with prefix "model:" -> "yolov8s"; "" if it doesn't match.
    std::string id_for(const std::string& prefix) const {
        if (header.rfind(prefix, 0) != 0) return {};
        return header.substr(prefix.size());
    }
};

std::vector<Section> parse_ini(const std::string& path) {
    std::vector<Section> out;
    std::ifstream f(path);
    if (!f) return out;
    std::string line;
    while (std::getline(f, line)) {
        const size_t hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        line = trim(line);
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']') {
            Section s;
            s.header = trim(line.substr(1, line.size() - 2));
            out.push_back(std::move(s));
            continue;
        }
        const size_t eq = line.find('=');
        if (eq == std::string::npos || out.empty()) continue;
        out.back().kv.emplace_back(trim(line.substr(0, eq)),
                                   trim(line.substr(eq + 1)));
    }
    return out;
}

// "a, b ,c" -> {"a","b","c"}
std::vector<std::string> split_list(const std::string& s) {
    std::vector<std::string> out;
    size_t start = 0;
    while (start <= s.size()) {
        const size_t comma = s.find(',', start);
        const std::string tok =
            trim(s.substr(start, comma == std::string::npos ? std::string::npos
                                                           : comma - start));
        if (!tok.empty()) out.push_back(tok);
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return out;
}

Fetch parse_fetch(const std::string& s) {
    if (s == "file") return Fetch::File;
    if (s == "zip") return Fetch::Zip;
    if (s == "zipfile") return Fetch::ZipFile;
    return Fetch::None;
}

}  // namespace

// Spelled as the CSV wants to read them: lower case, no spaces, so
// `bench_mode` and `bench_source` can be grouped on without quoting.
const char* bench_mode_name(BenchMode m) {
    switch (m) {
        case BenchMode::ModelOnly: return "model-only";
        case BenchMode::EndToEnd:  return "end-to-end";
    }
    return "model-only";
}

const char* source_kind_name(SourceKind s) {
    switch (s) {
        case SourceKind::Synthetic: return "synthetic";
        case SourceKind::File:      return "file";
        case SourceKind::Camera:    return "camera";
    }
    return "synthetic";
}

const std::vector<std::string>& class_labels(const std::string& set) {
    static std::map<std::string, std::vector<std::string>> cache;
    auto it = cache.find(set);
    if (it != cache.end()) return it->second;

    std::vector<std::string> names;
    if (!set.empty()) {
        std::error_code ec;
        // $MB_BENCH_LABELS_DIR exists for the same reason
        // $MB_BENCH_MODELS_CONFIG does: every config path here resolves
        // relative to the BINARY, so a headless driver built into a scratch
        // directory finds no config at all and silently reports every class as
        // "class 207" -- which reads exactly like a model with no labels.
        const char* dir = std::getenv("MB_BENCH_LABELS_DIR");
        const fs::path base = dir && *dir ? fs::path(dir)
                                          : exe_dir() / ".." / "config";
        const fs::path p =
            fs::weakly_canonical(base / ("labels-" + set + ".txt"), ec);
        std::ifstream in(p);
        std::string line;
        while (std::getline(in, line)) {
            while (!line.empty() &&
                   (line.back() == '\r' || line.back() == '\n'))
                line.pop_back();
            names.push_back(line);
        }
    }
    return cache.emplace(set, std::move(names)).first->second;
}

std::string class_label_name(const std::vector<std::string>& labels, int cls,
                             int classes) {
    // A 1001-LONG VECTOR HAS A BACKGROUND CLASS AT INDEX 0, which is how the
    // TF-derived MobileNets are exported. Ignoring it shifts every name by one
    // -- the kind of wrong that reads perfectly until somebody checks it.
    int idx = cls;
    if (classes == 1001) {
        if (cls == 0) return "background";
        idx = cls - 1;
    }
    if (idx >= 0 && idx < static_cast<int>(labels.size()) &&
        !labels[static_cast<std::size_t>(idx)].empty())
        return labels[static_cast<std::size_t>(idx)];
    return "class " + std::to_string(cls);
}

std::string source_label(const SourceSpec& s) {
    std::string out = source_kind_name(s.kind);
    // Kind first, then what identifies this particular one, so the column
    // sorts and greps by kind. The camera is named by bus_info and never by
    // /dev/videoN -- node numbers move between boots, so a logged "video0" is
    // not the same camera twice.
    if (s.kind == SourceKind::File && !s.file.empty()) out += " " + s.file;
    if (s.kind == SourceKind::Camera && !s.camera_bus.empty())
        out += " " + s.camera_bus;
    return out;
}

const char* accel_name(Accel a) {
    switch (a) {
        case Accel::Hailo:   return "Hailo";
        case Accel::DeepX:   return "DeepX";
        case Accel::Axelera: return "Axelera";
        case Accel::MemryX:  return "MemryX";
        // Deliberately the vendor, not the board. QualcommIQProbe names itself
        // after the device tree ("IQ9075", "QCS9075", …) because a thermal row
        // wants to say which board it is; this name has to be stable across
        // parts, since it labels a checkbox, a settings tab and a graph series.
        // Consequence: the Graphs/Accelerators filter cannot fold the board's
        // thermal rows onto this card — see MainWindow::apply_graph_filter.
        case Accel::Qualcomm: return "Qualcomm";
        // Like Qualcomm, the vendor rather than the board: the BMC reports
        // boardName "S2M2" / variant "S16NFN" for this M.2 module, which says
        // nothing a user would recognise. SakuraProbe names its telemetry rows
        // "Sakura" too, so unlike Qualcomm this one DOES fold onto the card.
        case Accel::Sakura:   return "Sakura";
        // The vendor's product name rather than the part (AKD1000). There is
        // no AkidaProbe: the M.2 module has no power meter (see CLAUDE.md), so
        // watts reach this card only from an INA228 mapped `= Akida` in
        // config/ina228.conf, which folds onto this name like the other M.2s.
        case Accel::Akida:    return "Akida";
    }
    return "?";
}

const char* accel_vendor(Accel a) {
    switch (a) {
        case Accel::Hailo:   return "hailo";
        case Accel::DeepX:   return "deepx";
        case Accel::Axelera: return "axelera";
        case Accel::MemryX:  return "memryx";
        case Accel::Qualcomm: return "qualcomm";
        case Accel::Sakura:   return "sakura";
        case Accel::Akida:    return "akida";
    }
    return "?";
}

bool accel_compiled_in(Accel a) {
    switch (a) {
        case Accel::Hailo:
#ifdef MB_HAVE_HAILO
            return true;
#else
            return false;
#endif
        case Accel::DeepX:
#ifdef MB_HAVE_DEEPX
            return true;
#else
            return false;
#endif
        case Accel::Axelera:
#ifdef MB_HAVE_AXELERA
            return true;
#else
            return false;
#endif
        case Accel::MemryX:
#ifdef MB_HAVE_MEMRYX
            return true;
#else
            return false;
#endif
        case Accel::Qualcomm:
#ifdef MB_HAVE_QUALCOMM
            return true;
#else
            return false;
#endif
        case Accel::Sakura:
#ifdef MB_HAVE_SAKURA
            return true;
#else
            return false;
#endif
        case Accel::Akida:
#ifdef MB_HAVE_AKIDA
            return true;
#else
            return false;
#endif
    }
    return false;
}

const char* accel_unavailable_reason(Accel a) {
    if (accel_compiled_in(a)) return "";
    return "SDK not found at build time";
}

// PCI vendor id of each M.2 card — the same ids the telemetry probes in
// Probes.cpp and tools/npu-status.sh identify the cards by, so the UI and the
// telemetry agree on which cards exist. 0 = not a PCIe card (the Qualcomm NSP
// is part of the SoC, so for it presence stays a build-time question).
static unsigned accel_pci_vendor(Accel a) {
    switch (a) {
        case Accel::Axelera:  return 0x1f9d;
        case Accel::DeepX:    return 0x1ff4;
        case Accel::Hailo:    return 0x1e60;
        case Accel::MemryX:   return 0x1fe9;
        case Accel::Qualcomm: return 0;  // SoC-integrated, nothing on the bus
        case Accel::Sakura:   return 0x1fdc;
        case Accel::Akida:    return 0x1e7c;  // BrainChip; AKD1000 is device bca1
    }
    return 0;
}

// Is any PCI function with this vendor id enumerated? Pure sysfs reads: no
// vendor API, no device open, nothing that can block on a wedged card — which
// is what made runtime detection unattractive when this was build-time only.
// Deliberately tests ENUMERATION, not whether the driver is bound: a card on
// the bus with no driver (the MemryX D3cold case) is still shown, and fails
// its load with a clear error, rather than vanishing. Hiding is reserved for a
// card that is physically not there.
static bool pci_vendor_present(unsigned vendor) {
    std::error_code ec;
    for (fs::directory_iterator it("/sys/bus/pci/devices", ec), end; !ec && it != end;
         it.increment(ec)) {
        std::ifstream f(it->path() / "vendor");
        std::string v;
        if (f >> v && std::strtoul(v.c_str(), nullptr, 16) == vendor) return true;
    }
    return false;
}

const char* accel_hidden_reason(Accel a) {
    if (!accel_compiled_in(a)) return "no backend in this build";
    // Escape hatch back to the old build-time rule, should detection ever
    // hide a card that is really there.
    if (const char* e = std::getenv("MB_BENCH_ALL_ACCELS"); e && *e && *e != '0')
        return "";
    const unsigned vendor = accel_pci_vendor(a);
    if (vendor == 0) return "";
    // Scanned once per card for the process lifetime: the UI is built once,
    // series slots never change, and a card hot-plugged later could not be
    // shown without rebuilding the panel anyway.
    static int cached[kAccelCount] = {};  // 0 unknown, 1 present, 2 absent
    int& c = cached[accel_index(a)];
    if (c == 0) c = pci_vendor_present(vendor) ? 1 : 2;
    return c == 1 ? "" : "compiled in, but no such PCI device";
}

bool accel_present(Accel a) { return *accel_hidden_reason(a) == '\0'; }

bool BenchSubject::configured_anywhere() const {
    for (int i = 0; i < kAccelCount; ++i)
        if (!members[i].empty()) return true;
    return false;
}

void Catalog::discover(std::vector<std::string>* notes) {
    models_.clear();
    pipelines_.clear();
    artifacts_.clear();
    for (auto& v : vendors_) v = VendorSource{};

    const fs::path repo = exe_dir() / "..";

    // Config: $MB_BENCH_MODELS_CONFIG, else <repo>/config/models.conf.
    config_path_.clear();
    {
        std::vector<fs::path> candidates;
        if (const char* e = std::getenv("MB_BENCH_MODELS_CONFIG")) candidates.emplace_back(e);
        candidates.push_back(repo / "config" / "models.conf");
        for (const auto& c : candidates) {
            std::error_code ec;
            if (fs::is_regular_file(c, ec)) {
                config_path_ = fs::weakly_canonical(c, ec).string();
                break;
            }
        }
    }
    if (config_path_.empty()) {
        if (notes) notes->push_back("catalog: config/models.conf not found — no models offered");
        return;
    }

    // Local models tree: $MB_BENCH_MODELS_ROOT, else <repo>/models.
    {
        std::error_code ec;
        const char* e = std::getenv("MB_BENCH_MODELS_ROOT");
        models_root_ = fs::weakly_canonical(e ? fs::path(e) : repo / "models", ec).string();
    }

    const auto sections = parse_ini(config_path_);

    // ---- vendors ----
    for (const auto& s : sections) {
        const std::string vendor = s.id_for("vendor:");
        if (vendor.empty()) continue;
        for (int i = 0; i < kAccelCount; ++i) {
            if (vendor != accel_vendor(accel_at(i))) continue;
            VendorSource& v = vendors_[i];
            v.vendor = vendor;
            v.accelerator = s.value("accelerator", vendor);
            v.url = s.value("url");
            v.fetch = parse_fetch(s.value("fetch", "none"));
            v.strip = s.value("strip");
            // "cores = 1 2 3 4" — whitespace-separated, order fixes which
            // subtree is the plain artifact (the first one).
            {
                std::istringstream cs(s.value("cores"));
                int n = 0;
                while (cs >> n)
                    if (n > 0) v.core_builds.push_back(n);
            }
            v.dir = (fs::path(models_root_) / v.vendor / v.accelerator).string();
            if (v.url.empty()) v.fetch = Fetch::None;
        }
    }

    // ---- models ----
    // Track each model's per-vendor artifact name so pipelines can reuse it.
    std::map<std::string, std::string> artifact_of[kAccelCount];  // model id -> name
    std::map<std::string, bool> local_of[kAccelCount];

    for (const auto& s : sections) {
        const std::string id = s.id_for("model:");
        if (id.empty()) continue;

        BenchSubject sub;
        sub.id = id;
        sub.name = s.value("name", id);
        sub.detail = s.value("detail");
        // Absent is left empty rather than defaulted: "the config did not say"
        // and "the config said classify" are different, and only the first is
        // worth telling the user to go and fix.
        sub.task = s.value("task");
        sub.input = s.value("input");
        sub.labels = s.value("labels");
        sub.is_pipeline = false;

        for (int i = 0; i < kAccelCount; ++i) {
            const char* vk = accel_vendor(accel_at(i));
            const std::string* art = s.get(vk);
            if (!art || art->empty()) continue;
            const bool local = s.value(std::string(vk) + ".source") == "local";
            artifact_of[i][id] = *art;
            local_of[i][id] = local;
            // path filled in by resolve_paths()
            sub.members[i].push_back(BenchMember{sub.name, *art, 1});

            Artifact a;
            a.accel = accel_at(i);
            a.name = *art;
            a.local = local;
            // De-duplicate: the same artifact appears in several pipelines.
            const bool seen = std::any_of(
                artifacts_.begin(), artifacts_.end(), [&](const Artifact& x) {
                    return x.accel == a.accel && x.name == a.name;
                });
            if (!seen) artifacts_.push_back(std::move(a));
        }
        if (sub.configured_anywhere()) models_.push_back(std::move(sub));
    }

    // ---- pipelines: offered for a vendor only when every stage resolves ----
    for (const auto& s : sections) {
        const std::string id = s.id_for("pipeline:");
        if (id.empty()) continue;

        BenchSubject sub;
        sub.id = id;
        sub.name = s.value("name", id);
        sub.detail = s.value("detail");
        // Read for the record; a pipeline normally states neither, and both
        // are answered from stage 0 below.
        sub.task = s.value("task");
        sub.input = s.value("input");
        sub.is_pipeline = true;

        const auto member_ids = split_list(s.value("members"));

        // STAGE 0 DECIDES BOTH End-to-End QUESTIONS, because run_frame_e2e()
        // runs stages_.front() and nothing else. Taken from the member model
        // rather than restated here, so a pipeline cannot disagree with the
        // model it is built from; an explicit key on the section still wins,
        // which is the escape hatch for a cascade whose first stage is not
        // what the catalog says it is.
        if (!member_ids.empty()) {
            for (const auto& m : models_) {
                if (m.id != member_ids.front()) continue;
                sub.stage0_task = sub.task.empty() ? m.task : sub.task;
                sub.stage0_input = sub.input.empty() ? m.input : sub.input;
                break;
            }
        }
        for (int i = 0; i < kAccelCount; ++i) {
            std::vector<BenchMember> stages;
            bool complete = !member_ids.empty();
            for (const auto& mid : member_ids) {
                auto it = artifact_of[i].find(mid);
                if (it == artifact_of[i].end()) { complete = false; break; }
                // Display the stage under its model's own name.
                std::string stage_name = mid;
                for (const auto& m : models_)
                    if (m.id == mid) { stage_name = m.name; break; }
                stages.push_back(BenchMember{stage_name, it->second, 1});
            }
            if (complete) sub.members[i] = std::move(stages);
        }
        if (sub.configured_anywhere()) pipelines_.push_back(std::move(sub));
    }

    resolve_paths();
    refresh_presence();

    if (notes) {
        notes->push_back("catalog: " + config_path_);
        notes->push_back("models tree: " + models_root_);
        notes->push_back("catalog: " + std::to_string(models_.size()) + " models, " +
                         std::to_string(pipelines_.size()) + " pipelines, " +
                         std::to_string(artifacts_.size()) + " artifacts");
    }
}

void Catalog::resolve_paths() {
    // Rewrite every member's `path` from the artifact name to its local path.
    auto fix = [&](std::vector<BenchSubject>& subjects) {
        for (auto& s : subjects) {
            for (int i = 0; i < kAccelCount; ++i) {
                for (auto& m : s.members[i]) {
                    m.path = (fs::path(vendors_[i].dir) / m.path).string();
                }
            }
        }
    };
    fix(models_);
    fix(pipelines_);
    for (auto& a : artifacts_) {
        a.path = (fs::path(vendors_[accel_index(a.accel)].dir) / a.name).string();
    }
}

void Catalog::refresh_presence() {
    // Two cards ship a DIRECTORY rather than a file, for different reasons:
    // an Axelera artifact is a directory of blobs, and a MERA deployment is a
    // project tree (mera.plan + mera.json + compiled subgraphs). Everything
    // else is a single file. Getting this wrong is silent -- the artifact just
    // reads as "(pending)" forever while sitting on disk.
    auto exists = [](Accel a, const std::string& p) {
        std::error_code ec;
        const bool dir = (a == Accel::Axelera || a == Accel::Sakura);
        return dir ? fs::is_directory(p, ec) : fs::is_regular_file(p, ec);
    };
    for (auto& a : artifacts_) a.present = exists(a.accel, a.path);

    auto mark = [&](std::vector<BenchSubject>& subjects) {
        for (auto& s : subjects) {
            for (int i = 0; i < kAccelCount; ++i) {
                bool ok = !s.members[i].empty();
                for (const auto& m : s.members[i]) {
                    if (!exists(accel_at(i), m.path)) { ok = false; break; }
                }
                s.ready[i] = ok;
            }
        }
    };
    mark(models_);
    mark(pipelines_);
}

std::vector<Artifact> Catalog::missing_downloadable() const {
    std::vector<Artifact> out;
    for (const auto& a : artifacts_) {
        if (a.present || a.local) continue;
        if (vendors_[accel_index(a.accel)].fetch == Fetch::None) continue;
        out.push_back(a);
    }
    return out;
}
