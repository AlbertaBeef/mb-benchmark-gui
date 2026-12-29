// Run ONE image through every End-to-End-capable card and print what each
// found, so "this card detects less" becomes a number instead of an
// impression.
//
// WHY A FILE AND NOT THE CAMERA. A live stream gives every card a different
// frame, so any difference between them is confounded with what moved in the
// room. One image, decoded once, handed to every card, is the only way to
// attribute a difference to the card.
//
// WHY IT CALLS Glib::init(). A headless driver is a different process from
// the GUI, and the one thing the GUI does before any of our code runs is move
// the C++ global locale off "C" -- which is what hid the SAKURA-II SCRFD load
// failure for eleven days behind nine green headless reproductions. One line
// here makes this driver's environment the GUI's.
//
// Build: see tools/README or the mb-benchmark-e2e-compare CMake target.
//
//   e2e-compare <image|dir> [--model <id>] [--conf <f>] [--iou <f>]
//                           [--reps <n>] [--top <n>] [--cards a,b,c] [--limit n]
//
// Given a DIRECTORY it loads each card ONCE and walks every image in it,
// printing a per-card summary instead of per-image lists. That is the mode
// that answers an accuracy question: one image is an anecdote, and a model
// load is seconds while a frame is milliseconds.

#include <glibmm/init.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

#include "Bench.h"
#include "Catalog.h"
#include "frame_source.h"
#include "postprocess_scrfd.h"
#include "postprocess_yolo.h"

namespace {

// The run's head, so `cls` is printed in the vocabulary it belongs to. SCRFD
// has one class and it is not COCO's class 0 -- without this every face was
// labelled `person`, which is the GUI's own bug reproduced in the driver.
std::string g_head;
const char* det_class_name(int cls) {
    if (g_head == BenchSubject::kScrfdHead) return "face";
    return coco_name(cls);
}

struct Options {
    std::string image;
    std::string model = "yolov8s";
    std::string cards;      // empty = every card that can
    int reps = 3;           // the LAST rep is reported; the rest warm the card
    int top = 50;
    int limit = 0;          // directory mode: stop after this many images
};

// What a sweep over many images reduces to. Deliberately NOT a mean score:
// cards disagree about how many boxes there are, so a mean over each card's
// own detections compares different populations. `matched` pairs a card's
// boxes against the reference card's by IoU, which is the only way a score
// ratio means anything.
struct Stats {
    int images = 0;
    long boxes = 0;
    double score_sum = 0;
    float score_max = 0;
    Detections last;
};

const char* state_of(const Detections& d) { return d.empty() ? "none" : ""; }

// Reference-score bands for the miss breakdown. Chosen so the first band is
// "only just above the 0.25 threshold" -- that is the band a pure calibration
// difference fills, and the top band is the one it cannot.
constexpr float kBandEdge[] = {0.25f, 0.35f, 0.50f, 0.70f, 1.01f};
constexpr std::size_t kBands = sizeof(kBandEdge) / sizeof(kBandEdge[0]) - 1;

// Box area as a fraction of the image. The first edge is COCO's own "small"
// boundary (32x32 in a 640x640 letterbox = 0.25 %), so these bands line up
// with the convention the model was evaluated against.
constexpr double kAreaEdge[] = {0.0, 0.0025, 0.01, 0.05, 1.01};
constexpr const char* kAreaName[] = {"<0.25%", "0.25-1%", "1-5%", ">5%"};
constexpr std::size_t kAreaBands = 4;

// Sorted high to low, because the question is always "what did it find
// confidently" and a stable order makes two cards' lists diffable.
void dump(const char* card, const Detections& d, int top) {
    std::printf("\n== %s == %zu detection%s %s\n", card, d.size(),
                d.size() == 1 ? "" : "s", state_of(d));
    Detections s = d;
    std::sort(s.begin(), s.end(),
              [](const Detection& a, const Detection& b) { return a.score > b.score; });
    int n = 0;
    for (const Detection& x : s) {
        if (n++ >= top) break;
        std::printf("   %-16s %5.1f%%   %6.1f %6.1f %6.1f %6.1f\n",
                    det_class_name(x.cls), x.score * 100.0, x.x1, x.y1, x.x2, x.y2);
        // FACE LANDMARKS, where the head emits them, with a flag for whether
        // every point fell inside its own box. That is the cheap structural
        // check on the anchor decode: a box can be plausibly placed from the
        // wrong stride, but five points cannot then land inside it.
        if (x.nlm > 0) {
            bool inside = true;
            std::printf("     lm");
            for (int l = 0; l < x.nlm; ++l) {
                const float px = x.lm[l * 2], py = x.lm[l * 2 + 1];
                inside = inside && px >= x.x1 && px <= x.x2 &&
                         py >= x.y1 && py <= x.y2;
                std::printf(" (%.0f,%.0f)", px, py);
            }
            std::printf("  %s\n", inside ? "all inside box" : "OUTSIDE BOX");
        }
    }
}

bool wanted(const Options& o, Accel a) {
    if (o.cards.empty()) return true;
    const std::string name = accel_name(a);
    std::string hay = o.cards, needle;
    for (auto& c : hay) c = static_cast<char>(std::tolower(c));
    needle = name;
    for (auto& c : needle) c = static_cast<char>(std::tolower(c));
    return hay.find(needle) != std::string::npos;
}

}  // namespace

int main(int argc, char** argv) {
    // The GUI's locale, deliberately -- see the header comment.
    Glib::init();

    Options o;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> const char* { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--model") o.model = next();
        else if (a == "--cards") o.cards = next();
        else if (a == "--reps") o.reps = std::atoi(next());
        else if (a == "--top") o.top = std::atoi(next());
        else if (a == "--limit") o.limit = std::atoi(next());
        // SET BOTH HEADS' VARIABLES. The thresholds are per head, not per
        // card (postprocess_scrfd.h), so a driver flag that moved only the
        // YOLO pair would silently sweep nothing on an SCRFD model -- and
        // print the value it had not applied.
        else if (a == "--conf") { const char* v = next();
                                  setenv("MB_YOLO_CONF", v, 1);
                                  setenv("MB_SCRFD_CONF", v, 1); }
        else if (a == "--iou") { const char* v = next();
                                 setenv("MB_YOLO_IOU", v, 1);
                                 setenv("MB_SCRFD_IOU", v, 1); }
        else if (!a.empty() && a[0] != '-') o.image = a;
    }
    if (o.image.empty()) {
        std::fprintf(stderr,
                     "usage: e2e-compare <image> [--model id] [--conf f] "
                     "[--iou f] [--reps n] [--top n] [--cards a,b]\n");
        return 2;
    }

    prepare_backend_environment();

    Catalog cat;
    cat.discover();

    const BenchSubject* subject = nullptr;
    for (const auto& s : cat.models())
        if (s.id == o.model) { subject = &s; break; }
    if (!subject) {
        std::fprintf(stderr, "no model with id '%s'\n", o.model.c_str());
        return 2;
    }

    // Collect the images ONCE. Every card sees the same list in the same
    // order, so a per-card summary is over the same population.
    std::vector<std::string> images;
    namespace fs = std::filesystem;
    std::error_code ec;
    if (fs::is_directory(o.image, ec)) {
        for (const auto& e : fs::directory_iterator(o.image, ec)) {
            if (!e.is_regular_file(ec)) continue;
            std::string ext = e.path().extension().string();
            for (auto& c : ext) c = static_cast<char>(std::tolower(c));
            if (ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".ppm")
                images.push_back(e.path().string());
        }
        std::sort(images.begin(), images.end());
        if (o.limit > 0 && static_cast<int>(images.size()) > o.limit)
            images.resize(static_cast<std::size_t>(o.limit));
    } else {
        images.push_back(o.image);
    }
    if (images.empty()) {
        std::fprintf(stderr, "no images in '%s'\n", o.image.c_str());
        return 1;
    }

    // Decoded ONCE each, outside the per-card loop: every card must see the
    // same pixels, and decoding per card would make any difference between
    // them partly a difference between two JPEG decodes.
    std::vector<Frame> frames;
    frames.reserve(images.size());
    for (const auto& path : images) {
        auto src = make_file_source(path);
        Frame f;
        if (src && src->next(f) && f.valid()) frames.push_back(std::move(f));
        else std::fprintf(stderr, "skipped (unreadable): %s\n", path.c_str());
    }
    if (frames.empty()) {
        std::fprintf(stderr, "nothing decoded\n");
        return 1;
    }

    const bool sweep = frames.size() > 1;
    std::printf("images  : %zu from %s  (first %dx%d)\n", frames.size(),
                o.image.c_str(), frames.front().width, frames.front().height);
    std::printf("model   : %s\n", subject->name.c_str());
    // The thresholds ACTUALLY IN FORCE for this model's head, not YOLO's.
    const bool scrfd = subject->stage_task() == BenchSubject::kScrfdHead;
    std::printf("conf    : %.3f    iou: %.3f    reps: %d\n",
                scrfd ? scrfd_conf_threshold() : conf_threshold(),
                scrfd ? scrfd_iou_threshold() : iou_threshold(), o.reps);

    std::map<int, Stats> stats;          // keyed by accel_index
    std::map<int, std::vector<Detections>> all;

    for (int i = 0; i < kAccelCount; ++i) {
        const Accel a = accel_at(i);
        if (!accel_present(a) || !subject->runnable(a) || !wanted(o, a)) continue;

        BenchItem item;
        item.label = subject->name;
        item.accel = a;
        item.members = subject->members[i];
        // WHICH HEAD, so a runner decodes only what it was told to. Missing
        // here until 2026-12-28, which made this driver report `no decode`
        // for EVERY model -- including YOLOv8 -- while the GUI decoded them
        // fine, because ControlPanel::selection() does set it. A driver that
        // silently differs from the app in a field the app relies on is worse
        // than no driver.
        item.task = subject->stage_task();
        g_head = item.task;
        item.mode = BenchMode::EndToEnd;
        item.source.kind = SourceKind::File;
        item.source.file = o.image;
        // End-to-End is synchronous on every card, exactly as the GUI runs it.
        item.api_mode = ApiMode::Sync;

        std::string err;
        auto runner = make_runner(a, ApiMode::Sync, &err);
        if (!runner) {
            std::printf("\n== %s == skipped: %s\n", accel_name(a), err.c_str());
            continue;
        }
        try {
            runner->configure(item);
            runner->load(item.members);
        } catch (const std::exception& e) {
            std::printf("\n== %s == load failed: %s\n", accel_name(a), e.what());
            continue;
        }
        if (!runner->supports_e2e()) {
            std::printf("\n== %s == no End-to-End path for this model\n",
                        accel_name(a));
            continue;
        }

        Stats& S = stats[i];
        auto& mine = all[i];
        mine.reserve(frames.size());
        bool failed = false;
        for (const Frame& f : frames) {
            Detections dets;
            StageTimes st;
            try {
                // The first rep on a frame warms whatever the SDK caches; the
                // last is the one kept. Detections are deterministic, so this
                // only matters for the timings.
                // The top-k out-parameter arrived with the classifier
                // overlay; this driver reports boxes, so it is accepted and
                // dropped rather than threaded through.
                ClassResult top;
                for (int r = 0; r < std::max(1, o.reps); ++r) {
                    dets.clear();
                    st = StageTimes{};
                    top = ClassResult{};
                    runner->run_frame_e2e(f, dets, top, st);
                }
            } catch (const std::exception& e) {
                std::printf("\n== %s == run failed: %s\n", accel_name(a), e.what());
                failed = true;
                break;
            }
            ++S.images;
            S.boxes += static_cast<long>(dets.size());
            for (const Detection& d : dets) {
                S.score_sum += d.score;
                S.score_max = std::max(S.score_max, d.score);
            }
            S.last = dets;
            mine.push_back(std::move(dets));
        }
        if (failed) continue;
        if (!sweep) {
            dump(accel_name(a), S.last, o.top);
            std::printf("   [%s]\n", runner->describe().c_str());
        }
    }

    if (!sweep) return 0;

    std::printf("\n%-10s %7s %8s %9s %9s\n", "card", "images", "boxes",
                "boxes/img", "max score");
    for (const auto& kv : stats) {
        const Stats& S = kv.second;
        std::printf("%-10s %7d %8ld %9.2f %8.1f%%\n", accel_name(accel_at(kv.first)),
                    S.images, S.boxes,
                    S.images ? static_cast<double>(S.boxes) / S.images : 0.0,
                    S.score_max * 100.0);
    }

    // PAIRED AGAINST A REFERENCE, box by box. Comparing each card's own mean
    // score would compare different populations -- a card that drops its
    // weakest boxes would look MORE confident. Here every reference box is
    // matched to the best-overlapping box on the other card, and only matched
    // pairs are averaged, so the ratio is per object.
    if (stats.size() > 1) {
        const int ref = stats.begin()->first;
        std::printf("\npaired against %s, IoU > 0.5, per matched box:\n",
                    accel_name(accel_at(ref)));
        std::printf("%-10s %8s %9s %9s %9s\n", "card", "matched", "missed",
                    "score x", "median x");
        for (const auto& kv : stats) {
            if (kv.first == ref) continue;
            int matched = 0, missed = 0;
            double ratio_sum = 0;
            std::vector<double> ratios;
            int miss_band[kBands] = {0};
            std::map<int, int> cls_ref, cls_miss;
            int area_ref[kAreaBands] = {0}, area_miss[kAreaBands] = {0};
            auto area_band = [](const Detection& d, const Frame& f) {
                const double a = double(d.x2 - d.x1) * double(d.y2 - d.y1);
                const double frac = a / (double(f.width) * f.height);
                for (std::size_t b = 0; b < kAreaBands; ++b)
                    if (frac < kAreaEdge[b + 1]) return b;
                return kAreaBands - 1;
            };
            for (std::size_t k = 0; k < all[ref].size() && k < all[kv.first].size(); ++k) {
                for (const Detection& r : all[ref][k]) {
                    ++cls_ref[r.cls];
                    const std::size_t ab = area_band(r, frames[k]);
                    ++area_ref[ab];
                    const Detection* best = nullptr;
                    double best_iou = 0.5;
                    for (const Detection& c : all[kv.first][k]) {
                        if (c.cls != r.cls) continue;
                        const double ix = std::max(0.0f, std::min(r.x2, c.x2) - std::max(r.x1, c.x1));
                        const double iy = std::max(0.0f, std::min(r.y2, c.y2) - std::max(r.y1, c.y1));
                        const double inter = ix * iy;
                        const double ar = (r.x2 - r.x1) * (r.y2 - r.y1);
                        const double ac = (c.x2 - c.x1) * (c.y2 - c.y1);
                        const double u = ar + ac - inter;
                        const double iou = u > 0 ? inter / u : 0.0;
                        if (iou > best_iou) { best_iou = iou; best = &c; }
                    }
                    if (best && r.score > 0) {
                        ++matched;
                        const double q = best->score / r.score;
                        ratio_sum += q;
                        ratios.push_back(q);
                    } else {
                        ++missed;
                        ++cls_miss[r.cls];
                        ++area_miss[ab];
                        for (std::size_t b = 0; b < kBands; ++b)
                            if (r.score >= kBandEdge[b] && r.score < kBandEdge[b + 1]) {
                                ++miss_band[b];
                                break;
                            }
                    }
                }
            }
            std::sort(ratios.begin(), ratios.end());
            const double med = ratios.empty() ? 0.0 : ratios[ratios.size() / 2];
            std::printf("%-10s %8d %9d %8.3f %8.3f  | missed by reference score: ",
                        accel_name(accel_at(kv.first)), matched, missed,
                        matched ? ratio_sum / matched : 0.0, med);
            // WHERE the misses sit is the whole diagnosis. If they are
            // concentrated just above the threshold, the card found the
            // objects and scored them lower -- a calibration difference. If
            // they are spread across strong detections too, it genuinely did
            // not see them, which is a different problem with a different fix.
            for (std::size_t b = 0; b < kBands; ++b)
                std::printf("%s%.2f-%.2f:%d", b ? " " : "", kBandEdge[b],
                            kBandEdge[b + 1], miss_band[b]);
            std::printf("\n");

            // PER CLASS, worst first. A quantization problem from a thin
            // calibration set is class-correlated -- the classes whose
            // activations the calibration images never exercised are the ones
            // that collapse. A uniform loss across classes would mean
            // something else entirely, so this is the discriminator.
            std::vector<std::pair<int, int>> by_class;   // {cls, missed}
            for (const auto& c : cls_miss) {
                const int seen = cls_ref.count(c.first) ? cls_ref.at(c.first) : 0;
                if (seen >= 5) by_class.push_back({c.first, c.second});
            }
            std::sort(by_class.begin(), by_class.end(),
                      [&](const std::pair<int, int>& a2, const std::pair<int, int>& b2) {
                          const double fa = double(a2.second) / cls_ref.at(a2.first);
                          const double fb = double(b2.second) / cls_ref.at(b2.first);
                          return fa > fb;
                      });
            std::printf("   worst classes (>=5 reference boxes): ");
            for (std::size_t n = 0; n < by_class.size() && n < 8; ++n) {
                const int c = by_class[n].first;
                std::printf("%s%s %d/%d", n ? ", " : "", det_class_name(c),
                            by_class[n].second, cls_ref.at(c));
            }
            // BY OBJECT SIZE. The failing classes above -- books, donuts,
            // carrots, kites -- have nothing in common as categories; what
            // they share is appearing small and in numbers. Banding the
            // misses by box area tests that directly, and area as a FRACTION
            // of the image is the only comparable measure when the images are
            // different sizes.
            std::printf("\n   missed by box area (fraction of image): ");
            for (std::size_t b = 0; b < kAreaBands; ++b) {
                const int seen = area_ref[b];
                std::printf("%s%s:%d/%d", b ? "  " : "", kAreaName[b],
                            area_miss[b], seen);
            }
            std::printf("\n   best classes:  ");
            for (std::size_t n = 0; n < by_class.size() && n < 8; ++n) {
                const int c = by_class[by_class.size() - 1 - n].first;
                std::printf("%s%s %d/%d", n ? ", " : "", det_class_name(c),
                            by_class[by_class.size() - 1 - n].second, cls_ref.at(c));
            }
            std::printf("\n");
        }
    }

    return 0;
}
