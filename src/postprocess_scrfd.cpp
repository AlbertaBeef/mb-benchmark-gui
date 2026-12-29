#include "postprocess_scrfd.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace {

// Same reader the YOLO thresholds use, duplicated rather than exported: it is
// four lines, and widening postprocess_yolo.h's surface to share them would
// make the two files depend on each other in both directions.
float env_float(const char* name, float def, float lo, float hi) {
    const char* s = std::getenv(name);
    if (!s || !*s) return def;
    char* end = nullptr;
    const double v = std::strtod(s, &end);
    if (end == s || (end && *end) || !(v >= lo && v <= hi)) return def;
    return static_cast<float>(v);
}

// The three levels every SCRFD-{500M, 2.5G, 10G} FPN uses. Stated once, and
// CHECKED against the tensor sizes in scrfd_branches() rather than assumed --
// an artifact that disagrees gets no boxes instead of wrong ones.
constexpr int kStrides[] = {8, 16, 32};
constexpr int kLevels = 3;
constexpr int kLandmarkCoords = 10;   // 5 points x 2

}  // namespace

float scrfd_conf_threshold() {
    static const float v = env_float("MB_SCRFD_CONF", 0.30f, 0.0f, 1.0f);
    return v;
}

float scrfd_iou_threshold() {
    static const float v = env_float("MB_SCRFD_IOU", 0.60f, 0.0f, 1.0f);
    return v;
}

bool scrfd_branches(const std::vector<ScrfdTensor>& tensors, int net_w,
                    int net_h, std::vector<ScrfdBranch>& out) {
    out.clear();
    if (net_w <= 0 || net_h <= 0) return false;
    if (tensors.size() != static_cast<std::size_t>(kLevels) * 3 &&
        tensors.size() != static_cast<std::size_t>(kLevels) * 2)
        return false;

    // Group by row count. A level's three tensors share it by construction --
    // they are three heads on one feature map.
    struct Group {
        int rows = 0;
        std::vector<const ScrfdTensor*> t;
    };
    std::vector<Group> groups;
    for (const auto& t : tensors) {
        if (!t.data || t.rows <= 0 || t.cols <= 0) return false;
        auto it = std::find_if(groups.begin(), groups.end(),
                               [&](const Group& g) { return g.rows == t.rows; });
        if (it == groups.end()) {
            groups.push_back(Group{t.rows, {&t}});
        } else {
            it->t.push_back(&t);
        }
    }
    if (groups.size() != static_cast<std::size_t>(kLevels)) return false;

    // Largest feature map first == smallest stride first, which is the order
    // kStrides is written in.
    std::sort(groups.begin(), groups.end(),
              [](const Group& a, const Group& b) { return a.rows > b.rows; });

    int per_cell = 0;    // anchors per feature-map cell, the same at every level
    for (std::size_t l = 0; l < groups.size(); ++l) {
        const Group& g = groups[l];
        if (g.t.size() != tensors.size() / kLevels) return false;

        // The smallest column count is A -- one score per anchor. bbox is 4A
        // and kps 10A, and both must be EXACT: a head where they are not is
        // not this one.
        int a = g.t.front()->cols;
        for (const auto* t : g.t) a = std::min(a, t->cols);
        if (a <= 0) return false;

        ScrfdBranch br;
        br.stride = kStrides[l];
        br.anchors = g.rows * a;
        for (const auto* t : g.t) {
            if (t->cols == a) br.score = t->data;
            else if (t->cols == 4 * a) br.bbox = t->data;
            else if (t->cols == kLandmarkCoords * a) br.kps = t->data;
            else return false;
        }
        if (!br.score || !br.bbox) return false;

        // THE GEOMETRY CHECK, and it is the one that catches a head with the
        // right shapes and the wrong strides.
        //
        // IT MUST NOT BE `fw*fh*a == anchors`, WHICH IS WHAT IT WAS AND WHICH
        // PASSED ON HAILO AND FAILED ON DEEPX: `a` is the anchor multiplicity
        // *in the channel dimension*, and only Hailo puts it there. DeepX has
        // already folded the anchors into the row count, so there a == 1 and
        // rows == 12800 where Hailo has a == 2 and rows == 6400. Both give
        // the same 12800 anchors -- which is exactly why `anchors` is the
        // quantity to test and `a` is not.
        //
        // So: the anchor count must divide evenly into the cells, and the
        // quotient must be the SAME at every level. That is the real
        // invariant of an FPN head and it holds wherever the vendor chose to
        // put the anchor dimension. For 640x640 all three levels give 2.
        const int fw = net_w / br.stride, fh = net_h / br.stride;
        const int cells = fw * fh;
        if (fw <= 0 || fh <= 0 || cells <= 0) return false;
        if (br.anchors % cells != 0) return false;
        const int n = br.anchors / cells;
        if (n < 1) return false;
        if (l == 0) per_cell = n;
        else if (n != per_cell) return false;

        out.push_back(br);
    }
    return true;
}

Detections decode_scrfd(const std::vector<ScrfdBranch>& branches, int net_w,
                        int net_h, float conf_threshold) {
    Detections dets;
    for (const auto& br : branches) {
        if (!br.score || !br.bbox || br.stride <= 0 || br.anchors <= 0) continue;
        const int fw = net_w / br.stride;
        const int fh = net_h / br.stride;
        if (fw <= 0 || fh <= 0) continue;
        const int per_cell = br.anchors / (fw * fh);
        if (per_cell <= 0) continue;
        const float stride = static_cast<float>(br.stride);

        // Anchor order is (row, col, anchor) with the anchor index innermost,
        // which is both what the HEF's channel dimension holds and what the
        // reference Python's `np.stack([centers]*A, axis=1)` produces. Getting
        // this backwards at A = 2 halves the recall and offsets every other
        // box by one cell -- plausible, and wrong.
        int i = 0;
        for (int row = 0; row < fh; ++row) {
            const float cy = static_cast<float>(row) * stride;
            for (int col = 0; col < fw; ++col) {
                const float cx = static_cast<float>(col) * stride;
                for (int k = 0; k < per_cell; ++k, ++i) {
                    const float s = br.score[i];
                    if (s < conf_threshold) continue;
                    const float* b = br.bbox + static_cast<std::size_t>(i) * 4;
                    Detection d;
                    d.x1 = cx - b[0] * stride;
                    d.y1 = cy - b[1] * stride;
                    d.x2 = cx + b[2] * stride;
                    d.y2 = cy + b[3] * stride;
                    d.score = s;
                    d.cls = 0;            // one class: face
                    if (br.kps) {
                        const float* p =
                            br.kps + static_cast<std::size_t>(i) * kLandmarkCoords;
                        for (int j = 0; j < kLandmarkCoords; j += 2) {
                            d.lm[j]     = cx + p[j] * stride;
                            d.lm[j + 1] = cy + p[j + 1] * stride;
                        }
                        d.nlm = kLandmarkCoords / 2;
                    }
                    dets.push_back(d);
                }
            }
        }
    }
    return dets;
}
