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

#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "mera2_runtime_plan/plan_io.h"
#include "mera_runtime.h"

namespace {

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

    void load(const std::vector<BenchMember>& members) override {
        if (members.empty()) throw std::runtime_error("no model selected");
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

    std::string describe() const override {
        std::ostringstream o;
        if (stages_.empty()) {
            o << "?";
        } else {
            o << stages_.front().geom << " " << stages_.front().dtype;
        }
        o << (mode_ == ApiMode::Sync ? " \xc2\xb7 sync" : " \xc2\xb7 async (1 in flight)");
        if (stages_.size() > 1) o << " \xc2\xb7 " << stages_.size() << " stages";
        return o.str();
    }

private:
    struct Stage {
        std::string name, geom, dtype;
        int reps = 1;
        // Plan must outlive the runtime that was constructed from it.
        std::unique_ptr<mera2_runtime_plan::Plan> plan;
        std::unique_ptr<MeraRuntime> rt;
    };
    ApiMode mode_;
    std::vector<Stage> stages_;
};

}  // namespace

std::unique_ptr<BenchRunner> make_sakura_runner(ApiMode mode) {
    return std::make_unique<SakuraRunner>(mode);
}
