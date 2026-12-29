// The live overlay, in a window of its own.
//
// SEPARATE FROM THE MAIN WINDOW ON PURPOSE. The benchmark window is a dense
// column of graphs and a 680 px control panel; a video pane inside it is
// either too small to see detections in or it squeezes out the graphs that
// are the rest of the measurement. On its own it can be resized, moved to a
// second screen, or closed without touching a run.
//
// EVERY CARD DRAWS ON ONE IMAGE, each in its own accent colour -- the same
// colour it has on every graph and in the sibling app, so a box needs no
// legend to be attributed. That is what makes the stream a comparison rather
// than a demo: four cards' opinions of the same frame, side by side in the
// literal sense.
//
// ONE WINDOW PER CARD IS THE OTHER ARRANGEMENT, and the same class does both
// (Inference -> Mode -> "Separate window per card"). set_card() filters this
// view down to a single accelerator; MainWindow then opens one window per
// card in the run. The comparison is not lost, it is un-overlaid: four boxes
// around one object in four colours is the case the combined view reads
// worst, and four small windows is the case a projector or a second screen
// reads best. Neither is "the" view; the checkbox is.
//
// A PER-CARD WINDOW DRAWS THAT CARD'S OWN LATEST FRAME, not a shared one.
// Every card is fed identical pixels by the engine's FrameBus, but they
// FINISH different frames, and a window pinned to a shared index could only
// ever show the slowest card's pace. Each window is therefore as live as its
// own card, which is what "show the latest frame" has to mean when the cards
// run at different rates. Only the combined window has a frame to reconcile,
// and it takes the newest and marks anything older by how many frames.
//
// Passive: it owns no engine and no timer. MainWindow's 30 Hz poll pushes a
// frame in with set_frame(), which is also what decides when it redraws.
#pragma once

#include <gtkmm/box.h>
#include <gtkmm/drawingarea.h>
#include <gtkmm/label.h>
#include <gtkmm/window.h>

#include <cstdint>
#include <memory>
#include <string>

#include "Bench.h"

class StreamWindow : public Gtk::Window {
public:
    StreamWindow();

    // Restrict this window to ONE card: only its boxes are drawn, the legend
    // holds only its chip, and the title names it. Called once, right after
    // construction; there is no way back to the combined view, because the
    // window would then have to re-title itself under the user.
    void set_card(Accel a);
    // Which card this window is for, when it has one.
    bool single_card() const { return one_card_; }

    // Show the newest composited frame. Cheap to call at 30 Hz; it converts
    // the frame to a Cairo surface and queues one redraw.
    void set_frame(const BenchEngine::DisplayFrame& df);

    // Which class-name list this run's model indexes, from the catalog's
    // `labels =`. Empty means the overlay prints indices instead of names,
    // which is what an unlabelled model honestly produces. Set per run.
    void set_labels(const std::string& set);

    // WHICH HEAD THIS RUN'S DETECTIONS CAME FROM, i.e. the catalog's `task`.
    // The overlay has to know, because `cls` means a different vocabulary per
    // head: 0 is `person` to YOLOv8 and `face` to SCRFD, and printing one
    // model's class names over another's boxes is exactly the kind of
    // plausible-and-wrong this project keeps paying for. Empty means the
    // COCO names, which is what every detector here was until 2026-12-28.
    void set_head(const std::string& task);

    // What the view says when there is nothing to draw -- "waiting for the
    // first frame", the reason a run ended, and so on.
    void set_status(const std::string& text);

    // Forget the last frame, so a stopped run does not leave a still image
    // sitting there looking live.
    void clear();

private:
    // The class-name vocabulary this run's `cls` indices belong to.
    const char* det_class_name(int cls) const;
    void on_draw(const Cairo::RefPtr<Cairo::Context>& cr, int w, int h);
    void rebuild_legend();

    Gtk::Box root_{Gtk::Orientation::VERTICAL, 6};
    Gtk::DrawingArea area_;
    Gtk::Box legend_{Gtk::Orientation::HORIZONTAL, 16};
    Gtk::Label status_;

    BenchEngine::DisplayFrame frame_;
    std::shared_ptr<const Frame> shown_;   // the frame `surface_` was built from
    std::uint64_t shown_index_ = 0;
    std::string label_set_;
    std::string head_;
    bool one_card_ = false;
    Accel card_ = Accel::Hailo;   // meaningful only while one_card_
    bool have_ = false;
    Cairo::RefPtr<Cairo::ImageSurface> surface_;
};
