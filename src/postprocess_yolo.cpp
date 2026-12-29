#include "postprocess_yolo.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

// Read once. getenv() is not thread-safe against setenv(), and the runners
// call these from several worker threads.
float env_float(const char* name, float dflt, float lo, float hi) {
    const char* v = std::getenv(name);
    if (!v || !*v) return dflt;
    try {
        const float f = std::stof(v);
        if (f >= lo && f <= hi) return f;
    } catch (...) {
    }
    return dflt;
}

}  // namespace

float conf_threshold() {
    static const float v = env_float("MB_YOLO_CONF", 0.25f, 0.0f, 1.0f);
    return v;
}

float iou_threshold() {
    static const float v = env_float("MB_YOLO_IOU", 0.70f, 0.0f, 1.0f);
    return v;
}


#include "frame_source.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace {

constexpr std::uint8_t kPad = 114;   // YOLO's own letterbox grey

const char* kCoco[] = {
    "person","bicycle","car","motorcycle","airplane","bus","train","truck","boat",
    "traffic light","fire hydrant","stop sign","parking meter","bench","bird","cat",
    "dog","horse","sheep","cow","elephant","bear","zebra","giraffe","backpack",
    "umbrella","handbag","tie","suitcase","frisbee","skis","snowboard","sports ball",
    "kite","baseball bat","baseball glove","skateboard","surfboard","tennis racket",
    "bottle","wine glass","cup","fork","knife","spoon","bowl","banana","apple",
    "sandwich","orange","broccoli","carrot","hot dog","pizza","donut","cake","chair",
    "couch","potted plant","bed","dining table","toilet","tv","laptop","mouse",
    "remote","keyboard","cell phone","microwave","oven","toaster","sink",
    "refrigerator","book","clock","vase","scissors","teddy bear","hair drier",
    "toothbrush"};

float iou(const Detection& a, const Detection& b) {
    const float x1 = std::max(a.x1, b.x1), y1 = std::max(a.y1, b.y1);
    const float x2 = std::min(a.x2, b.x2), y2 = std::min(a.y2, b.y2);
    const float w = x2 - x1, h = y2 - y1;
    if (w <= 0 || h <= 0) return 0.0f;
    const float inter = w * h;
    const float ua = (a.x2 - a.x1) * (a.y2 - a.y1) + (b.x2 - b.x1) * (b.y2 - b.y1) - inter;
    return ua > 0 ? inter / ua : 0.0f;
}

}  // namespace

Letterbox letterbox(const Frame& in, int w, int h, std::uint8_t* dst) {
    Letterbox lb;
    if (!in.valid() || w <= 0 || h <= 0) return lb;

    lb.scale = std::min(static_cast<float>(w) / in.width,
                        static_cast<float>(h) / in.height);
    const int nw = std::max(1, static_cast<int>(std::lround(in.width * lb.scale)));
    const int nh = std::max(1, static_cast<int>(std::lround(in.height * lb.scale)));
    lb.dx = (w - nw) / 2;
    lb.dy = (h - nh) / 2;

    std::fill(dst, dst + static_cast<std::size_t>(w) * h * 3, kPad);

    // Nearest-neighbour on purpose. This runs per frame on the host and is
    // reported in the `pre` stage; bilinear roughly triples it for a change
    // no demo overlay can see. If accuracy ever matters here, measure the
    // cost before switching — that is exactly what the stage split is for.
    for (int y = 0; y < nh; ++y) {
        const int sy = std::min(in.height - 1, static_cast<int>(y / lb.scale));
        const std::uint8_t* srow = in.rgb.data() +
            static_cast<std::size_t>(sy) * in.width * 3;
        std::uint8_t* drow = dst + (static_cast<std::size_t>(y + lb.dy) * w + lb.dx) * 3;
        for (int x = 0; x < nw; ++x) {
            const int sx = std::min(in.width - 1, static_cast<int>(x / lb.scale));
            const std::uint8_t* s = srow + static_cast<std::size_t>(sx) * 3;
            drow[0] = s[0]; drow[1] = s[1]; drow[2] = s[2];
            drow += 3;
        }
    }
    return lb;
}

void unletterbox(Detections& dets, const Letterbox& lb) {
    if (lb.scale <= 0) return;
    for (auto& d : dets) {
        d.x1 = (d.x1 - lb.dx) / lb.scale;
        d.y1 = (d.y1 - lb.dy) / lb.scale;
        d.x2 = (d.x2 - lb.dx) / lb.scale;
        d.y2 = (d.y2 - lb.dy) / lb.scale;
        // Landmarks ride the same transform. Mapping the box and forgetting
        // these puts five dots in letterbox coordinates on top of a correctly
        // placed box -- which looks like a decode bug in the head rather than
        // what it is.
        for (int i = 0; i < d.nlm * 2; ++i)
            d.lm[i] = (d.lm[i] - ((i & 1) ? lb.dy : lb.dx)) / lb.scale;
    }
}

Detections decode_yolov8_output(const float* data, int channels, int anchors,
                                float conf_threshold) {
    Detections out;
    if (!data || channels < 5 || anchors <= 0) return out;
    const int ncls = channels - 4;

    // CHANNEL-MAJOR: element (c, a) is data[c * anchors + a]. See the header —
    // reading this as per-anchor-contiguous yields boxes that look nearly
    // right and are consistently wrong.
    for (int a = 0; a < anchors; ++a) {
        int best = 0;
        float bs = data[4 * anchors + a];
        for (int c = 1; c < ncls; ++c) {
            const float v = data[(4 + c) * anchors + a];
            if (v > bs) { bs = v; best = c; }
        }
        if (bs < conf_threshold) continue;
        const float cx = data[0 * anchors + a], cy = data[1 * anchors + a];
        const float w = data[2 * anchors + a], h = data[3 * anchors + a];
        Detection d;
        d.x1 = cx - w * 0.5f;
        d.y1 = cy - h * 0.5f;
        d.x2 = cx + w * 0.5f;
        d.y2 = cy + h * 0.5f;
        d.score = bs;
        d.cls = best;
        out.push_back(d);
    }
    return out;
}

Detections decode_yolov8_head(const std::vector<const float*>&,
                              const std::vector<int>&, int, int, float) {
    // Phase 2 (MemryX). Deliberately empty rather than approximated: a wrong
    // DFL decode produces plausible boxes, so a stub that "mostly works" is
    // worse than one that visibly does nothing.
    return {};
}

Detections nms(Detections dets, float iou_threshold) {
    std::sort(dets.begin(), dets.end(),
              [](const Detection& a, const Detection& b) { return a.score > b.score; });
    Detections keep;
    std::vector<char> dead(dets.size(), 0);
    for (std::size_t i = 0; i < dets.size(); ++i) {
        if (dead[i]) continue;
        keep.push_back(dets[i]);
        for (std::size_t j = i + 1; j < dets.size(); ++j) {
            // Per class: suppressing across classes merges a person standing
            // in front of a car into whichever scored higher.
            if (!dead[j] && dets[j].cls == dets[i].cls &&
                iou(dets[i], dets[j]) > iou_threshold)
                dead[j] = 1;
        }
    }
    return keep;
}

const char* coco_name(int cls) {
    static thread_local char buf[16];
    if (cls >= 0 && cls < static_cast<int>(sizeof(kCoco) / sizeof(*kCoco)))
        return kCoco[cls];
    std::snprintf(buf, sizeof(buf), "cls %d", cls);
    return buf;
}

// ---------------------------------------------------------------------------
// Classifier top-k.

namespace {

ClassResult finish_topk(std::vector<float> v, int k, bool calibrated) {
    ClassResult out;
    out.classes = static_cast<int>(v.size());
    out.calibrated = calibrated;
    if (v.empty() || k <= 0) return out;

    // DO NOT SOFTMAX A DISTRIBUTION. Several of these HEFs end in a softmax
    // already, so the tensor IS the probabilities -- and softmaxing it a second
    // time flattens 1000 classes to within a hair of uniform. Measured on
    // ResNet-50 through the Hailo-8: top-1 came out at 0.15 % against a true
    // ~90 %, which is wrong in a way that still looks like a number. The
    // ranking survives (softmax is monotonic), so this cannot be caught by
    // checking which class won -- only by reading the score.
    //
    // The test is the tensor's own shape as a distribution: bounded in [0,1]
    // and summing to roughly one. A logit vector fails it on every count --
    // logits go negative, a top logit is 10-30, and 1000 of them in [0,1] would
    // sum near 500, not near 1.
    //
    // THE SUM BAND IS WIDE BECAUSE QUANTIZATION EATS IT, and a tight one is a
    // bug I shipped for an hour. A uint8-quantized distribution rounds each of
    // 1000 small probabilities down by up to half a step, and that error is
    // systematic, not cancelling: measured on this host against the same image,
    // ResNet-50's output sums to 1.0039 while MobileNet-V2's sums to 0.8353 and
    // V1's to 0.9098. A +/-5 % test passed the first and failed the other two,
    // which then got softmaxed a second time and reported their top-1 at 0.1 %
    // -- against a true 36.1 % and 20.8 %. The BOUNDS are what identify a
    // distribution here; the sum only has to rule out a logit vector.
    const auto mm = std::minmax_element(v.begin(), v.end());
    double total = 0.0;
    for (float x : v) total += x;
    const bool already_normalised = *mm.first >= 0.0f &&
                                    *mm.second <= 1.0001f && total > 0.5 &&
                                    total < 1.5;

    if (!already_normalised) {
        // Softmax in the numerically safe order: subtract the max first, or a
        // logit of 30 overflows expf() and every score comes back NaN.
        const float hi = *mm.second;
        double sum = 0.0;
        for (float& x : v) { x = std::exp(x - hi); sum += x; }
        if (sum > 0.0)
            for (float& x : v) x = static_cast<float>(x / sum);
    }

    const int n = static_cast<int>(v.size());
    const int want = std::min(k, n);
    std::vector<int> idx(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) idx[static_cast<std::size_t>(i)] = i;
    std::partial_sort(idx.begin(), idx.begin() + want, idx.end(),
                      [&](int a, int b) { return v[a] > v[b]; });
    out.top.reserve(static_cast<std::size_t>(want));
    for (int i = 0; i < want; ++i) {
        ClassScore cs;
        cs.cls = idx[static_cast<std::size_t>(i)];
        cs.score = v[static_cast<std::size_t>(cs.cls)];
        out.top.push_back(cs);
    }
    return out;
}

}  // namespace

ClassResult topk_logits(const float* logits, int n, int k) {
    if (!logits || n <= 0) return {};
    return finish_topk(std::vector<float>(logits, logits + n), k, true);
}

ClassResult topk_quantized(const void* data, int n, int k, bool is_signed,
                           float scale, float zero) {
    if (!data || n <= 0) return {};
    std::vector<float> v(static_cast<std::size_t>(n));
    const auto* u = static_cast<const std::uint8_t*>(data);
    const auto* s = static_cast<const std::int8_t*>(data);
    for (int i = 0; i < n; ++i) {
        const float q = is_signed ? static_cast<float>(s[i])
                                  : static_cast<float>(u[i]);
        v[static_cast<std::size_t>(i)] = q;
    }
    if (scale > 0.0f) {
        for (float& x : v) x = (x - zero) * scale;
        return finish_topk(std::move(v), k, true);
    }

    // NO SCALE: rank only. Deliberately NOT softmaxed -- softmax of raw
    // quantized values is a softmax at the wrong temperature, which produces a
    // confident-looking percentage that is simply not the model's. Report the
    // ranking with each score as a share of the top one, which is monotonic in
    // the true score and cannot be mistaken for a probability once the view
    // marks it uncalibrated.
    ClassResult out;
    out.classes = n;
    out.calibrated = false;
    const int want = std::min(k, n);
    std::vector<int> idx(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) idx[static_cast<std::size_t>(i)] = i;
    std::partial_sort(idx.begin(), idx.begin() + want, idx.end(),
                      [&](int a, int b) { return v[a] > v[b]; });
    const float top = v[static_cast<std::size_t>(idx.front())];
    const float lo = *std::min_element(v.begin(), v.end());
    const float span = top - lo;
    out.top.reserve(static_cast<std::size_t>(want));
    for (int i = 0; i < want; ++i) {
        ClassScore cs;
        cs.cls = idx[static_cast<std::size_t>(i)];
        cs.score = span > 0.0f
                       ? (v[static_cast<std::size_t>(cs.cls)] - lo) / span
                       : 0.0f;
        out.top.push_back(cs);
    }
    return out;
}
