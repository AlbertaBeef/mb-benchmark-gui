// Turning a card's raw output into boxes, and the host-side pre-processing
// that feeds it. Shared by every backend's End-to-End path; no GTK, no SDK.
//
// WHY THIS IS NOT ONE FUNCTION: THE FOUR CARDS HAND BACK FOUR DIFFERENT
// THINGS. Established 2026-12-20 by reading each artifact rather than assuming
// (see CLAUDE.md, "How much of that runs on the accelerator"):
//
//   Hailo-8     finished detections. The HEF declares a YOLOV8-Post-Process
//               net_flow op and HailoRT runs it ON THE HOST, so the NMS has
//               already happened by the time we see the buffer: parse only.
//   DeepX M1    [1,84,8400] — decoded but NOT NMS'd. The M1 has an on-chip PPU
//               (PPU_YOLO) and our artifacts do not enable it. NMS only.
//   SAKURA-II   [1,84,8400] — the same tensor, but the DFL decode ran on the
//               host as a `mera_block` subgraph costing ~9% of frame time.
//               NMS only.
//   MemryX MX3  raw branch outputs: its compiler crops a `_post` head off and
//               the fetcher deliberately never extracts it. Needs the FULL
//               DFL decode and then NMS. Phase 2.
//   Axelera     raw padded device layout — unpad + dequant first. Phase 2.
//
// So `decode_yolov8_head()` + `nms()` are the two halves, and a backend calls
// whichever it actually needs. A single "postprocess()" would have to guess,
// and guessing wrong is silent: you get boxes either way, just wrong ones.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct Frame;   // frame_source.h

struct Detection {
    float x1 = 0, y1 = 0, x2 = 0, y2 = 0;   // pixels, in the SOURCE frame
    float score = 0;
    int cls = 0;
    // FACE LANDMARKS, and the one field here a YOLOv8 box never fills.
    // SCRFD emits five points per face (both eyes, nose, both mouth corners)
    // from the same anchor as the box, so they cost nothing to decode and are
    // the cheapest confirmation that the decode is RIGHT: a box can be
    // plausibly placed and wrong, where five points landing on eyes and a
    // mouth cannot be. x,y interleaved, SOURCE pixels like the box, mapped by
    // the same unletterbox(). `nlm` is the POINT count, so 5, not 10.
    float lm[10] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    int nlm = 0;
};

using Detections = std::vector<Detection>;

// Host-side cost of one End-to-End frame, microseconds. Reported separately
// from the device time because that split is the whole point of the mode: on
// a fast card the host can dominate, and an aggregate number hides it.
struct StageTimes {
    double pre_us = 0;    // resize + colour convert + quantize into the buffer
    double post_us = 0;   // decode + NMS + scaling back to source pixels
};

// THE TWO THRESHOLDS, IN ONE PLACE FOR EVERY CARD. They were a `constexpr` in
// each runner -- three identical copies, which is three chances to drift, and
// a cross-card detection count is only a comparison if every card used the
// same numbers.
//
// Overridable from the environment (`MB_YOLO_CONF`, `MB_YOLO_IOU`), read once,
// because the question "does this card find fewer objects or only
// lower-confidence ones?" is answered by sweeping the threshold and cannot be
// asked at all with the value compiled in. An out-of-range or unparseable
// value is IGNORED rather than clamped: silently running a sweep at a value
// the caller did not ask for is worse than running it at the default.
float conf_threshold();
float iou_threshold();

// Letterbox `in` into a WxH RGB buffer, preserving aspect ratio with grey
// padding, exactly as YOLOv8 training does. Returns the scale and offsets so
// boxes can be mapped back to source pixels — get this wrong and detections
// are plausibly placed and consistently wrong, which is the hardest kind of
// bug to see in a demo.
struct Letterbox {
    float scale = 1.0f;
    int dx = 0, dy = 0;
};
Letterbox letterbox(const Frame& in, int w, int h, std::uint8_t* dst_rgb);

// Map boxes from letterboxed network coordinates back to source pixels.
void unletterbox(Detections& dets, const Letterbox& lb);

// ---------------------------------------------------------------------------
// [1, 84, 8400] -> candidate boxes, before NMS.
//
// 84 = 4 box (cx, cy, w, h, already DFL-decoded) + 80 class scores. This is
// what DeepX and the SAKURA-II both produce; the layout is CHANNEL-MAJOR
// (`[c][a]`, stride 8400), NOT per-anchor-contiguous. Reading it as
// `[a][84]` gives boxes that look almost right at low confidence and is the
// classic way to get this wrong.
Detections decode_yolov8_output(const float* data, int channels, int anchors,
                                float conf_threshold);

// Raw per-branch outputs -> candidates, doing the DFL decode this card's
// artifact left out. Phase 2 (MemryX); declared here so the split in this
// header is the complete statement of what each backend needs.
Detections decode_yolov8_head(const std::vector<const float*>& branches,
                              const std::vector<int>& strides,
                              int net_w, int net_h, float conf_threshold);

// Greedy per-class NMS. Operates in place and returns the survivors.
Detections nms(Detections dets, float iou_threshold);

// COCO class name, or a number when out of range. Used only for the overlay.
const char* coco_name(int cls);

// ---------------------------------------------------------------------------
// CLASSIFIERS: the top-k of a class vector.
//
// A classifier has no boxes, so End-to-End on one drew an unannotated picture
// and the mode looked like it had done nothing. The top-5 is what that model
// actually produced, and it is the only output in this file that is read for
// its VALUE rather than its geometry -- which is why `calibrated` exists.
//
// THE SCORE IS NOT ALWAYS A PROBABILITY, AND THE FLAG IS NOT DECORATION.
// Softmax needs real logits:
//   Hailo     AUTO gives the device's uint8 with `quant_info` beside it, so
//             dequantizing is exact -> calibrated.
//   DeepX     hands back float32 -> calibrated.
//   SAKURA-II `io_desc.json` says the ResNet-50 output is Int8 and the MERA
//             runtime API exposes NO scale or zero point for it (checked in
//             mera_runtime.h / rt.h). The RANKING is exact -- quantization is
//             monotonic -- but the probabilities are not recoverable, because
//             an unknown scale is exactly the softmax temperature. So that
//             card reports the ranking and says the scores are uncalibrated,
//             rather than printing a confident 94% that means nothing.
struct ClassScore {
    int cls = 0;
    float score = 0;      // probability when calibrated; a share of the top
                          // otherwise, monotonic in the real score either way
};
struct ClassResult {
    std::vector<ClassScore> top;
    int classes = 0;       // the vector's length: 1001 means a leading
                           // background class, which shifts every label by one
    bool calibrated = false;
};

// Top-k of a float logit vector, softmaxed. `calibrated` comes out true.
ClassResult topk_logits(const float* logits, int n, int k);

// Top-k of a quantized vector. `scale > 0` dequantizes (`(q - zero) * scale`)
// and softmaxes, giving a calibrated result; `scale <= 0` means the scale is
// unknown, and the result is the ranking with scores normalised against the
// top one and `calibrated = false`.
ClassResult topk_quantized(const void* data, int n, int k, bool is_signed,
                           float scale, float zero);

// The NAMES for those indices live in Catalog.{h,cpp}, not here: they are read
// from config/labels-<set>.txt beside the binary, and this file deliberately
// knows nothing about where config lives (it is the decode layer, shared by
// every backend). See Catalog's class_labels().
