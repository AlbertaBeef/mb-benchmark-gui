// Per-subgraph timing for SAKURA-II MERA deployments — the NPU/host time split.
//
//   g++ -std=c++17 -O2 -I$SAKURA_DIR/examples/cpp_runtime/include \
//       tools/sakura-profile.cpp -o /tmp/sakura-profile \
//       -L$MERA2_LIB -lmera2_runtime -lmera2_plan_io -Wl,-rpath,$MERA2_LIB
//   /tmp/sakura-profile models/sakura/sakura2/deploy_* > out.json
//
// where $MERA2_LIB is the mera2 directory inside the MERA venv's
// site-packages (ldd build/mb-benchmark | grep mera2_runtime finds it).
//
// WHY C++ AND NOT A tools/ PYTHON SCRIPT like everything else here. The MERA
// Python runner exposes `get_runtime_metrics()`, and it returns `{}` — the
// per-unit timings are only reachable through `MeraRuntime::ProfileReport()`
// in the C++ runtime. This is the one measurement in the tree that cannot be
// a script, so it is kept deliberately tiny and emits JSON for
// `tools/model-partition.py` to merge.
//
// WHAT IT MEASURES, and why it is the number that matters. MERA splits a model
// into subgraphs with a backend each: `mera_dna` is silicon, while BOTH
// `apache_tvm` and `mera_block` execute on the host — `RuntimeTvm::Run` and
// `RuntimeMeraBlock::Run` live side by side in libmera2_runtime.so. Counting
// layers says 99.8 % of YOLOv8s is on the NPU; counting TIME says 91 %,
// because the one host layer is a DFL decode. Op share and time share are
// different questions and this answers the second.
//
// IT RUNS INFERENCE, so the card must be free. It pins the classic C++ locale
// for the same reason bench_sakura.cpp does — see ClassicNumericLocale there.

#include "mera_runtime.h"
#include "rt.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <locale>
#include <map>
#include <string>
#include <vector>

namespace {

constexpr int kWarmup = 20;
constexpr int kFrames = 200;

// The plan says which backend each subgraph unit uses; everything that is not
// mera_dna is host. Reported per unit so a future third host backend shows up
// as itself rather than being folded into "CPU".
using Backend = mera2_runtime_plan::Plan::ExecutionPlan::Backend;

const char* backend_name(Backend b) {
    switch (b) {
        case Backend::UNDEFINED:               return "undefined";
        case Backend::DEBUG:                   return "debug";
        case Backend::MERA_DNA:                return "mera_dna";
        case Backend::MERA_DNAX:               return "mera_dnax";
        case Backend::MERA_DRP:                return "mera_drp";
        case Backend::MERA_DRPAI:              return "mera_drpai";
        case Backend::ACL:                     return "acl";
        case Backend::APACHE_TVM:              return "apache_tvm";
        case Backend::DRP_TVM:                 return "drp_tvm";
        case Backend::MERA_BLOCK:              return "mera_block";
        case Backend::MERA_C99_SOURCE_CPU:     return "mera_c99_cpu";
        case Backend::MERA_C99_SOURCE_ETHOS_U55: return "mera_c99_ethos_u55";
        case Backend::ETHOS_U55:               return "ethos_u55";
    }
    return "unknown";
}

// "host" is asserted only for backends confirmed to execute in
// libmera2_runtime.so on this stack, and "accelerator" only for the DNA parts.
// Anything else reports `null` rather than being guessed into one bucket — a
// wrong answer here would silently mis-attribute a model's whole frame time.
const char* host_flag(Backend b) {
    switch (b) {
        case Backend::MERA_DNA:
        case Backend::MERA_DNAX:
            return "false";
        case Backend::APACHE_TVM:
        case Backend::MERA_BLOCK:
        case Backend::MERA_C99_SOURCE_CPU:
            return "true";
        default:
            return "null";
    }
}

std::map<std::string, Backend> unit_backends(const mera2_runtime_plan::Plan& p) {
    std::map<std::string, Backend> out;
    for (const auto& stage : p.execution.stages)
        for (const auto& group : stage)
            for (const auto& [unit, alloc] : group) {
                (void)alloc;
                out[unit.name] = unit.backend;
            }
    return out;
}

std::string find_plan(const std::string& dir) {
    namespace fs = std::filesystem;
    for (const char* rel : {"build/IP/compilation/mera.plan", "mera.plan"}) {
        const fs::path c = fs::path(dir) / rel;
        if (fs::exists(c)) return c.string();
    }
    return {};
}

}  // namespace

int main(int argc, char** argv) {
    std::locale::global(std::locale::classic());
    if (argc < 2) {
        std::fprintf(stderr, "usage: sakura-profile -o <out.json> <deployment-dir>...\n");
        return 2;
    }
    // -o IS NOT OPTIONAL POLISH. The MERA runtime prints its own banner
    // (`[sakura2] DmaManager[0]: alloc mode = ...`) to STDOUT at Init(), so a
    // `> out.json` redirect produces a file that is not JSON. Write the
    // document to its own file and leave stdout to the library.
    const char* out_path = nullptr;
    int first_dir = 1;
    if (argc >= 3 && std::string(argv[1]) == "-o") {
        out_path = argv[2];
        first_dir = 3;
    } else {
        std::fprintf(stderr, "sakura-profile: -o <out.json> is required "
                             "(the MERA runtime writes to stdout)\n");
        return 2;
    }
    std::string doc;
    char buf[512];
    std::snprintf(buf, sizeof(buf), "{\n  \"frames\": %d,\n  \"deployments\": {\n", kFrames);
    doc += buf;
    const int argc_dirs = argc;
    for (int i = first_dir; i < argc_dirs; ++i) {
        const std::string dir = argv[i];
        const std::string base = std::filesystem::path(dir).filename().string();
        const std::string plan_file = find_plan(dir);
        if (plan_file.empty()) {
            std::fprintf(stderr, "skip %s: no mera.plan\n", base.c_str());
            continue;
        }
        auto plan = mera2_runtime_plan::Mera2RuntimePlanLoad(plan_file);
        const auto backends = unit_backends(plan);
        MeraRuntime rt(plan, std::filesystem::path(plan_file).parent_path().string());
        rt.Init();
        for (int w = 0; w < kWarmup; ++w) rt.Run();
        for (int n = 0; n < kFrames; ++n) rt.Run();

        const auto rep = rt.ProfileReport();
        double total = 0;
        for (const auto& kv : rep) total += kv.second;
        std::snprintf(buf, sizeof(buf),
                      "    \"%s\": { \"total_us\": %.3f, \"units\": [", base.c_str(), total);
        doc += buf;
        bool first = true;
        for (const auto& [unit, us] : rep) {
            const auto it = backends.find(unit);
            const bool known = it != backends.end();
            std::snprintf(buf, sizeof(buf),
                          "%s\n      { \"unit\": \"%s\", \"backend\": \"%s\", \"us\": %.3f, "
                          "\"pct\": %.2f, \"host\": %s }",
                          first ? "" : ",", unit.c_str(),
                          known ? backend_name(it->second) : "unknown", us,
                          total > 0 ? 100.0 * us / total : 0.0,
                          known ? host_flag(it->second) : "null");
            doc += buf;
            first = false;
        }
        std::snprintf(buf, sizeof(buf), "\n    ]}%s\n", i + 1 < argc_dirs ? "," : "");
        doc += buf;
    }
    doc += "  }\n}\n";
    std::ofstream(out_path) << doc;
    std::fprintf(stderr, "sakura-profile: wrote %s\n", out_path);
    return 0;
}
