// SCRFD face detection: the second decode head in this tree, and deliberately
// a second one rather than a relaxation of the first.
//
// `postprocess_yolo.{h,cpp}` decodes exactly `detect.yolov8`, and Catalog.h
// says why in as many words: "A second decoder means a second value here and
// a test that accepts both; it does NOT mean relaxing this to a prefix match
// on `detect`." SCRFD is as much a detector as YOLOv8 and shares not one line
// of decode with it -- different anchors, different box parameterisation,
// different tensor count -- so it gets its own file and its own task string.
//
// Ported from `envic_ai_python/ai_common/postprocess_scrfd.py`, which is the
// reference this project's SCRFD figures were taken against.
//
// WHAT THE HEAD EMITS: NINE TENSORS, three stride levels x {score, bbox,
// kps}, and the two cards that can run it hand them over in two different
// shapes. Read from the artifacts, not assumed:
//
//   Hailo-8    9 x UINT8 NHWC [H][W][A*k], unpadded (FCR's padding is
//              device-side only -- "Host side: [N,H,W,C]" in hailort.h), with
//              a per-output qp_scale/qp_zp. A = 2 anchors per cell, so the
//              channel counts are 2 / 8 / 20 and the runner must dequantize.
//   DeepX M1   9 x FLOAT32 [1][N][k] with the anchors already flattened into
//              N, so the channel counts are 1 / 4 / 10 and nothing needs
//              dequantizing. Named score_8/bbox_8/kps_8 ... but the names are
//              NOT what this reads; see scrfd_branches().
//
// Both reduce to the SAME per-anchor layout once `rows * A` is folded, which
// is why one decoder serves both and why the two runners differ only in
// whether they dequantize first.
//
// THE SAKURA-II IS NOT HERE, AND THAT IS NOT AN OVERSIGHT. Its SCRFD
// deployments are `*_bf16` and take FLOAT32 NCHW, so `image_input()` in
// bench_sakura.cpp already refuses them from End-to-End -- the 8-bit test
// that stops a float artifact being fed RGB bytes read as floats. The outputs
// are the same nine float32 tensors DeepX produces, so the decode below would
// serve that card unchanged the day its INPUT side is taught float32; the
// missing piece is pre-processing, not post-processing.
#pragma once

#include <vector>

#include "postprocess_yolo.h"   // Detection, Detections, nms(), unletterbox()

// THE TWO THRESHOLDS, SEPARATE FROM YOLO'S AND NOT AN OVERSIGHT EITHER.
// `conf_threshold()` / `iou_threshold()` are shared across every CARD so a
// cross-card detection count is a comparison; they are not shared across
// HEADS, because 0.70 is Ultralytics' NMS default and 0.60 is what the
// reference Python uses for SCRFD. Faces barely overlap, so YOLO's looser
// threshold leaves visible near-duplicates on one face.
//
// Defaults 0.30 / 0.60, matching `ai_common/ai_base.py`, overridable with
// `MB_SCRFD_CONF` / `MB_SCRFD_IOU` and read once -- same rule as the YOLO
// pair, including that an out-of-range value is IGNORED rather than clamped.
float scrfd_conf_threshold();
float scrfd_iou_threshold();

// One raw output tensor, as a runner hands it over: already float, already
// anchor-major within a cell.
//
// `rows` x `cols` is deliberately not (H, W, C): a Hailo output is
// [H][W][A*k] and a DeepX one is [N][k], and the only thing the grouping
// below needs is that the product `rows * A` is the anchor count and that the
// three tensors of one stride share `rows`. Giving it H and W would make the
// flat case unrepresentable.
struct ScrfdTensor {
    int rows = 0;            // H*W (Hailo) or N (DeepX)
    int cols = 0;            // A*k, k in {1, 4, 10}
    const float* data = nullptr;
};

// One stride level, resolved.
struct ScrfdBranch {
    int stride = 0;
    int anchors = 0;              // rows * A
    const float* score = nullptr; // [anchors][1]
    const float* bbox = nullptr;  // [anchors][4]   distances, in stride units
    const float* kps = nullptr;   // [anchors][10]  may be null
};

// Sort nine (or six) tensors into stride branches, BY SHAPE AND NEVER BY NAME.
//
// The DeepX tensors carry usable names and the Hailo ones are `conv41` /
// `conv42` / `conv43` -- the HEF names the layer, not its job, and the
// ordering is whatever the compiler landed on. So the grouping is structural:
// tensors sharing `rows` are one stride level; within a level the three
// column counts are A, 4A and 10A, so the smallest gives A and the other two
// must be exactly 4A and 10A; levels sort by anchor count descending, which
// is smallest stride first.
//
// EVERY STEP IS VALIDATED AND A FAILURE RETURNS FALSE rather than decoding
// something. A head that is not SCRFD, or an artifact whose FPN is not the
// three 8/16/32 levels every SCRFD-{500M,2.5G,10G} uses, produces no boxes
// and says `no decode` -- which is the existing contract for an undecodable
// head, and is strictly better than the plausible-looking garbage that reading
// one head as another gives. (CLAUDE.md: "shape is not a head" -- the catalog
// has already said this IS SCRFD; this only confirms the artifact agrees.)
bool scrfd_branches(const std::vector<ScrfdTensor>& tensors, int net_w,
                    int net_h, std::vector<ScrfdBranch>& out);

// Anchor-decode to candidate boxes in LETTERBOXED network pixels, before NMS.
//
// SCRFD's box is four distances from the anchor centre, in stride units:
//   x1 = cx - d0*stride   y1 = cy - d1*stride
//   x2 = cx + d2*stride   y2 = cy + d3*stride
// and a landmark is `centre + offset*stride`. The reference Python normalises
// the centres by the image size and multiplies back at the end; the two
// cancel exactly, so this works in pixels and the arithmetic is the same.
//
// The score is already a probability: these artifacts end in a sigmoid (the
// Hailo cls outputs come back with qp_scale 1/255 and zero point 0, which is
// what a 0..1 output quantizes to). Do NOT apply another one -- the same trap
// as double-softmaxing a classifier, and just as invisible, since sigmoid is
// monotonic and only the VALUE would be wrong.
Detections decode_scrfd(const std::vector<ScrfdBranch>& branches, int net_w,
                        int net_h, float conf_threshold);
