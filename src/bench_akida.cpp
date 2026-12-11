// BrainChip Akida (AKD1000) — the C++ API inside the `akida` Python wheel.
//
// BrainChip ships no separate C++ SDK. The wheel carries libakida.so.2 plus
// its public headers under akida/api/, and three of those headers include
// akida/{dense,shape,span}.h, which only exist under akida/engine/api/. Both
// directories go on the include path (see CMakeLists.txt). The headers use
// defaulted operator== and so need C++20; this translation unit alone is built
// that way, which is why nothing else in the project includes them.
//
// The artifact is a single .fbz (an Akida flatbuffer), produced by MetaTF's
// cnn2snn.convert() — BrainChip publishes the zoo as .h5 weights only.
//
// WHAT THIS CARD CAN RUN. AKD1000 is Akida 1.0 silicon: InputConvolutional,
// Convolutional, SeparableConvolutional and FullyConnected only, so the graph
// must be strictly sequential (no Add, no Concatenate) with bounded ReLU and
// 1/2/4-bit weights. No ResNet, no YOLOv8, no MobileNet-V2. A model that does
// not fit fails here at map(), not at load — see load().
#include "Bench.h"
#include "bench_input.h"

#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "akida/dense.h"
#include "akida/map_constraints.h"
#include "akida/model.h"
#include "host/hardware_devices.h"

namespace {

// AN .fbz IS SNAPPY-COMPRESSED. Model::from_buffer() takes the raw flatbuffer
// and answers a compressed one with "Unable to parse model." -- the Python
// extension (core.so) decompresses before it calls in, and nothing in the C++
// headers says so. The snappy it uses is linked into core.so, NOT exported by
// libakida.so.2, and this host has libsnappy.so.1 but no headers. The raw
// snappy format is small and fixed (github.com/google/snappy,
// format_description.txt), so it is decoded here rather than adding a
// dependency for one function.
//
// ONE block, then ZERO PADDING: an .fbz written by akida 2.19.3 is a single
// snappy block followed by tens of KB of zeros (the writer saves its whole
// max-compressed-length buffer). So decoding stops at the declared length and
// ignores the tail; a decoder that insists on consuming every byte rejects
// every real .fbz.
//
// Returns false on anything malformed.
bool snappy_uncompress(const std::vector<char>& in, std::string& out) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(in.data());
    const std::uint8_t* const end = p + in.size();
    // Preamble: the uncompressed length as a little-endian varint.
    std::uint64_t len = 0;
    for (int shift = 0;; shift += 7) {
        if (p == end || shift > 28) return false;
        const std::uint8_t b = *p++;
        len |= std::uint64_t(b & 0x7f) << shift;
        if (!(b & 0x80)) break;
    }
    if (len == 0 || len > (std::uint64_t(1) << 31)) return false;
    out.clear();
    out.reserve(len);
    while (out.size() < len) {
        if (p == end) return false;
        const std::uint8_t tag = *p++;
        std::size_t n = 0, off = 0;
        switch (tag & 3) {
            case 0: {  // literal; lengths above 60 follow in 1-4 bytes
                n = tag >> 2;
                if (n >= 60) {
                    const int extra = int(n) - 59;
                    if (end - p < extra) return false;
                    n = 0;
                    for (int i = 0; i < extra; ++i) n |= std::size_t(p[i]) << (8 * i);
                    p += extra;
                }
                ++n;
                if (std::size_t(end - p) < n || out.size() + n > len) return false;
                out.append(reinterpret_cast<const char*>(p), n);
                p += n;
                continue;
            }
            case 1:  // copy, 11-bit offset
                if (p == end) return false;
                n = 4 + ((tag >> 2) & 7);
                off = (std::size_t(tag >> 5) << 8) | *p++;
                break;
            case 2:  // copy, 16-bit offset
                if (end - p < 2) return false;
                n = 1 + (tag >> 2);
                off = std::size_t(p[0]) | (std::size_t(p[1]) << 8);
                p += 2;
                break;
            default:  // copy, 32-bit offset
                if (end - p < 4) return false;
                n = 1 + (tag >> 2);
                off = std::size_t(p[0]) | (std::size_t(p[1]) << 8) |
                      (std::size_t(p[2]) << 16) | (std::size_t(p[3]) << 24);
                p += 4;
                break;
        }
        if (off == 0 || off > out.size() || out.size() + n > len) return false;
        // Byte by byte: a copy may overlap its own output (offset < length),
        // which is how snappy encodes runs.
        const std::size_t from = out.size() - off;
        for (std::size_t i = 0; i < n; ++i) out.push_back(out[from + i]);
    }
    return out.size() == len;
}

std::vector<char> read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) throw std::runtime_error("cannot open " + path);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string shape_str(const akida::Shape& s) {
    std::ostringstream o;
    for (std::size_t i = 0; i < s.size(); ++i) o << (i ? "x" : "") << s[i];
    return o.str();
}

// THE C++ map() IS PYTHON'S MapMode.Minimal, NOT ITS DEFAULT. Python's
// Model.map() defaults to MapMode.AllNps, which is not in libakida at all: it
// is a Python-side search (akida/mapping.py, _map_search) that bisects
// MapConstraints::cnp_max_filters to spread each layer over more NPs, keeping
// the mapping that maps the most layers, in the fewest sequences, then the
// fewest passes, then the MOST NPs. Calling Model::map() directly gets the
// minimal mapping instead, and that is SLOW: measured 2026-12-09 on a small
// 3-layer v1 model, batch 8, identical input and bit-identical outputs --
// C++ 325 fps against Python's 1239. The time was all on the device (polling
// for job completion, 0.14 s of user CPU in 5 s), i.e. fewer NPs doing the
// same work. So the search is reproduced here, criterion for criterion.
struct MapScore {
    std::size_t mapped = 0, sequences = 0, passes = 0, nps = 0;
};

std::optional<MapScore> try_map(akida::Model& m, const akida::DevicePtr& dev,
                                const akida::MapConstraintsPtr& c) {
    try {
        m.map(dev, /*hw_only=*/false, c);
    } catch (const std::exception&) {
        return std::nullopt;
    }
    // A mapping with any non-Hardware sequence is no mapping at all here: it
    // would put host-CPU work in the timed loop. Scoring it as a failure keeps
    // the search on all-hardware candidates.
    for (const auto& seq : m.sequences())
        if (seq->backend() != akida::BackendType::Hardware) return std::nullopt;
    MapScore s;
    for (const auto& l : m.get_layers()) {
        const auto mp = static_cast<const akida::Layer&>(*l).mapping();
        if (!mp) continue;
        ++s.mapped;
        // NPs only: the input layer's HRC is not an NP, as in _get_model_nps.
        if (mp->components)
            for (const auto& comp : *mp->components)
                if (comp.np) ++s.nps;
    }
    for (const auto& seq : m.sequences()) {
        ++s.sequences;
        s.passes += seq->passes().size();
    }
    return s;
}

// _is_better_map(ref, cur, consider_pass_nb=True)
bool better(const std::optional<MapScore>& ref, const std::optional<MapScore>& cur) {
    if (!ref) return true;
    if (!cur) return false;
    if (ref->mapped != cur->mapped) return ref->mapped < cur->mapped;
    if (ref->sequences != cur->sequences) return cur->sequences < ref->sequences;
    if (ref->passes != cur->passes) return cur->passes < ref->passes;
    return ref->nps <= cur->nps;
}

// _map_search(model, device, hw_only=False, min_pass=True). Leaves the model
// mapped with the best constraint found. Fewest sequences ranks above passes
// and NPs, so a model that fits the mesh in one sequence still maps in one;
// only a model too big for it is split. The final map() may throw.
void map_all_nps(akida::Model& m, const akida::DevicePtr& dev) {
    auto c = std::make_shared<akida::MapConstraints>(dev);
    const std::uint32_t initial = c->cnp_max_filters();
    std::optional<MapScore> best;
    std::uint32_t best_filters = initial;
    bool splittable = false;
    for (const auto& l : m.get_layers()) splittable |= l->is_splittable();
    if (splittable) {
        best = try_map(m, dev, c);
        std::uint32_t lo = 0, hi = initial;
        while (lo + 2 <= hi) {
            const std::uint32_t mid = (lo + hi) / 2;
            c->set_cnp_max_filters(mid);
            const auto cur = try_map(m, dev, c);
            if (better(best, cur)) {
                best = cur;
                best_filters = mid;
                hi = mid;
            } else {
                lo = mid;
            }
        }
    }
    c->set_cnp_max_filters(best ? best_filters : initial);
    m.map(dev, /*hw_only=*/false, c);  // the final map; this one may throw
}

class AkidaRunner : public BenchRunner {
public:
    void configure(const BenchItem& item) override {
        // Depth is the batch handed to one forward() call. Akida pipelines the
        // frames of a batch through its NPs, so this is the card's real
        // concurrency knob — and the frames are genuinely all computed, so
        // run_frame() returns the batch, like a fixed-batch Axelera build.
        batch_ = item.depth < 1 ? 1 : static_cast<unsigned>(item.depth);
    }

    void load(const std::vector<BenchMember>& members) override {
        if (members.empty()) throw std::runtime_error("no model selected");
        // ONE MODEL AT A TIME. map() programs the whole mesh; mapping a second
        // model reprograms it, so a multi-stage pipeline would reprogram the
        // device every frame and time the programming, not inference.
        if (members.size() > 1)
            throw std::runtime_error(
                "AKD1000 holds one mapped model at a time; pipelines are not "
                "supported on this card");
        reps_ = members.front().reps < 1 ? 1 : members.front().reps;

        const auto& devs = akida::get_devices();
        if (devs.empty())
            throw std::runtime_error(
                "no Akida device (is akida_pcie loaded and /dev/akida0 present?)");
        device_ = devs.front();

        const std::vector<char> buf = read_file(members.front().path);
        // Snappy first. A raw flatbuffer (Model::to_buffer() output) is also
        // accepted: its first bytes can happen to decode as a short snappy
        // block, so a failed parse of the decoded bytes falls back to the
        // file as it is rather than trusting the decoder's verdict alone.
        std::string fb;
        if (snappy_uncompress(buf, fb)) {
            try {
                model_ = akida::Model::from_buffer(fb.data(), fb.size());
            } catch (const std::exception&) {
            }
        }
        if (!model_) model_ = akida::Model::from_buffer(buf.data(), buf.size());

        // hw_only=FALSE, then reject any non-Hardware sequence. hw_only=true
        // does NOT mean "no CPU": it means "ONE hardware sequence", i.e. the
        // whole model resident on the mesh at once. MobileNet-V1 1.0/224
        // (110 NPs minimal, 78 on this card) fails that outright -- "Not
        // enough hardware components of type CNP1 available" -- yet maps with
        // hw_only=false into 2 sequences, BOTH Hardware (verified 2026-12-10).
        // The device is reprogrammed between them on every forward(), which
        // is slow (Python: 3 / 9 / 14 fps at batch 1 / 4 / 8) but is genuinely
        // Akida work. Software sequences (host CPU) are what must never be
        // timed as Akida, and the check below refuses them.
        // And the AllNps search, not a bare map(): see map_all_nps().
        map_all_nps(*model_, device_);
        for (const auto& seq : model_->sequences()) {
            if (seq->backend() != akida::BackendType::Hardware)
                throw std::runtime_error(
                    "model mapped with a " + akida::backend_name(seq->backend()) +
                    " sequence; refusing to time host-CPU work as Akida");
            passes_ += seq->passes().size();
        }
        for (const auto& l : model_->get_layers()) {
            const auto mp = static_cast<const akida::Layer&>(*l).mapping();
            if (mp && mp->components)
                for (const auto& comp : *mp->components)
                    if (comp.np) ++nps_;
        }
        sequences_ = model_->sequences().size();

        // Inputs are uint8 (Akida folds normalisation into the model's input
        // scaling). Filled ONCE, outside the timed loop, like every runner.
        const akida::Shape in = model_->input_shape();
        if (in.size() != 3)
            throw std::runtime_error("unexpected input rank " +
                                     std::to_string(in.size()));
        geom_ = shape_str(in);
        signed_ = model_->input_signed();
        input_ = akida::Dense::create(
            signed_ ? akida::TensorType::int8 : akida::TensorType::uint8,
            akida::Shape{batch_, in[0], in[1], in[2]},
            akida::Dense::Layout::RowMajor);
        fill_pattern(input_->buffer()->data(), input_->buffer()->size());

        // One untimed forward: the first call carries one-off DMA setup.
        model_->forward(input_);
    }

    unsigned run_frame() override {
        for (int r = 0; r < reps_; ++r) model_->forward(input_);
        return batch_;
    }

    std::string describe() const override {
        std::ostringstream o;
        o << geom_ << (signed_ ? " int8" : " uint8") << " \xc2\xb7 batch " << batch_
          << " \xc2\xb7 " << nps_ << " NPs";
        // Passes (NPs reprogrammed inside one sequence) and extra sequences
        // (the whole program reloaded per forward) are how a model larger
        // than the mesh still runs on it. Both cost throughput, so the log
        // says when either happened.
        if (passes_ > 1) o << " \xc2\xb7 " << passes_ << " passes";
        if (sequences_ > 1) o << " \xc2\xb7 " << sequences_ << " sequences";
        return o.str();
    }

private:
    unsigned batch_ = 4;
    int reps_ = 1;
    bool signed_ = false;
    std::size_t passes_ = 0, sequences_ = 0, nps_ = 0;
    std::string geom_;
    akida::DevicePtr device_;
    akida::ModelPtr model_;
    akida::DensePtr input_;
};

}  // namespace

std::unique_ptr<BenchRunner> make_akida_runner(ApiMode) {
    return std::make_unique<AkidaRunner>();
}
