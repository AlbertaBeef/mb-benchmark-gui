#include "StreamWindow.h"

#include <gtkmm/drawingarea.h>
#include <pangomm/layout.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "postprocess_yolo.h"
#include "util.h"

namespace {

// One card's colour, from the single table that fixes it everywhere.
Gdk::RGBA accent_for(Accel a) {
    Gdk::RGBA c("#E8663D");
    util::device_accent(accel_name(a), c);
    return c;
}

}  // namespace

StreamWindow::StreamWindow() {
    set_title("Stream — NPU Benchmarking GUI");
    set_default_size(900, 620);
    // Closing this must never stop a run: the benchmark is the thing being
    // measured and the view is an observer of it. Hidden, not destroyed, so
    // the header-bar button can bring exactly this window back.
    set_hide_on_close(true);

    root_.set_margin(8);
    area_.set_hexpand(true);
    area_.set_vexpand(true);
    area_.set_content_height(360);
    area_.set_draw_func(sigc::mem_fun(*this, &StreamWindow::on_draw));
    root_.append(area_);

    legend_.set_halign(Gtk::Align::START);
    root_.append(legend_);

    status_.set_xalign(0.0);
    status_.add_css_class("dim-label");
    status_.set_text("Waiting for a run in End-to-End mode.");
    root_.append(status_);

    set_child(root_);
}

void StreamWindow::set_card(Accel a) {
    one_card_ = true;
    card_ = a;
    // The card's name FIRST, because these windows are read as a row of
    // thumbnails and only the first few characters of a title survive that.
    set_title(std::string(accel_name(a)) + " — Stream · NPU Benchmarking GUI");
    // Smaller than the combined view by default: there are now several of
    // them and the window manager places them, so each has to be something a
    // screen can hold more than one of. Nothing stops the user resizing it.
    set_default_size(640, 500);
    status_.set_text(std::string("Waiting for a run on ") + accel_name(a) + ".");
}

void StreamWindow::set_status(const std::string& text) { status_.set_text(text); }

void StreamWindow::set_labels(const std::string& set) { label_set_ = set; }
void StreamWindow::set_head(const std::string& task) { head_ = task; }

// SCRFD has ONE class and it is not COCO's class 0. Before this, an SCRFD box
// was labelled `person` -- the YOLOv8 vocabulary applied to a head that does
// not use it, which reads as a detector that is working and is not.
const char* StreamWindow::det_class_name(int cls) const {
    if (head_ == BenchSubject::kScrfdHead) return "face";
    return coco_name(cls);
}

void StreamWindow::clear() {
    have_ = false;
    surface_.reset();
    frame_ = BenchEngine::DisplayFrame{};
    shown_.reset();
    shown_index_ = 0;
    rebuild_legend();
    area_.queue_draw();
}

void StreamWindow::set_frame(const BenchEngine::DisplayFrame& df) {
    frame_ = df;
    // FILTERED ONCE, HERE, so the legend, the label lanes and the drawing all
    // see the same list and none of them needs to know about the mode. A card
    // that is not in the frame at all leaves the list empty: the picture still
    // draws, with no boxes, which is what "this card published nothing yet"
    // honestly looks like.
    if (one_card_) {
        const Accel want = card_;
        auto& v = frame_.cards;
        v.erase(std::remove_if(v.begin(), v.end(),
                               [want](const BenchEngine::CardDets& c) {
                                   return c.accel != want;
                               }),
                v.end());
    }
    // A SINGLE-CARD WINDOW SHOWS THAT CARD'S OWN LATEST FRAME, so it is never
    // stale and never says anything about another card's pace. The combined
    // window takes the newest frame any card finished as its backdrop.
    std::shared_ptr<const Frame> show = frame_.frame;
    if (one_card_ && !frame_.cards.empty() && frame_.cards.front().frame)
        show = frame_.cards.front().frame;
    have_ = show && show->valid();
    if (!have_) { area_.queue_draw(); return; }

    const Frame& f = *show;
    shown_ = show;
    // The same frame arrives again whenever another card reports against it,
    // so re-converting it would be up to kAccelCount pointless RGB->BGRX
    // passes over 900 kB per frame. The boxes still redraw.
    if (surface_ && shown_index_ == f.index &&
        surface_->get_width() == f.width && surface_->get_height() == f.height) {
        rebuild_legend();
        char same[160];
        std::snprintf(same, sizeof same, "%d\u00d7%d \u00b7 frame %llu", f.width,
                      f.height, static_cast<unsigned long long>(f.index));
        status_.set_text(same);
        area_.queue_draw();
        return;
    }

    // A FRESH SURFACE EVERY FRAME, never a reused one. Once Cairo has painted
    // from a surface it holds a snapshot of it, and writing to that surface's
    // pixels then aborts the process:
    //   cairo-surface.c:1738: cairo_surface_mark_dirty_rectangle:
    //   Assertion `! _cairo_surface_has_snapshots (surface)' failed.
    // Reproduced on the first End-to-End run that reached a second frame. The
    // allocation is ~1.2 MB at VGA and is not worth avoiding.
    auto surf = Cairo::ImageSurface::create(
        Cairo::Surface::Format::RGB24, f.width, f.height);

    // Cairo's RGB24 is a 32-bit word per pixel, so its bytes are B,G,R,X on a
    // little-endian host -- NOT the frame's packed RGB.
    unsigned char* dst = surf->get_data();
    const int stride = surf->get_stride();
    const std::uint8_t* src = f.rgb.data();
    for (int y = 0; y < f.height; ++y) {
        unsigned char* row = dst + static_cast<std::size_t>(y) * stride;
        for (int x = 0; x < f.width; ++x) {
            row[x * 4 + 0] = src[2];
            row[x * 4 + 1] = src[1];
            row[x * 4 + 2] = src[0];
            row[x * 4 + 3] = 0xFF;
            src += 3;
        }
    }
    surf->mark_dirty();
    surface_ = surf;
    shown_index_ = f.index;

    rebuild_legend();

    char buf[160];
    std::snprintf(buf, sizeof buf, "%d×%d · frame %llu", f.width, f.height,
                  static_cast<unsigned long long>(f.index));
    status_.set_text(buf);
    area_.queue_draw();
}

// One chip per card: a swatch in its own colour, its name, and how many boxes
// it found in ITS OWN latest frame.
//
// NO CARD IS EVER BLANKED AND NOTHING SAYS "catching up". That text was the
// visible end of a display paced by the slowest card: every faster card was
// reported as behind while running flat out. A card whose frame is older than
// the combined backdrop now says how many frames back it is, dimmed -- a fact
// rather than a verdict -- and in a per-card window `behind` is always 0.
//
// A CLASSIFIER PUTS ITS TOP-1 HERE RATHER THAN OVER THE IMAGE. It has no boxes,
// so without it an End-to-End run on one drew a bare picture and the mode
// looked like it had done nothing. It sits beside the swatch, where the box
// count would be: a block floating over the frame covered the part of the
// picture the model was looking at.
//
// THE NAME IS THE FULL COMMA-SEPARATED SYNONYM LIST, as config/labels-*.txt
// writes it ("tench, Tinca tinca"). Truncating at the first comma loses the
// synonym that often IS the recognisable one, and the legend is a text row
// with room for it where an overlay plate was not.
//
// AN UNCALIBRATED SCORE IS MARKED, NOT ROUNDED OFF. Where the output is
// quantized with no scale to be had (the SAKURA-II -- see postprocess_yolo.h)
// the rank is exact and the percentage is not the model's, so the chip says
// `rank 1` instead of a figure. A confident 94% the model never produced would
// be worse than no number.
void StreamWindow::rebuild_legend() {
    while (Gtk::Widget* c = legend_.get_first_child()) legend_.remove(*c);
    for (const auto& cd : frame_.cards) {
        auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 6);
        auto* sw = Gtk::make_managed<Gtk::DrawingArea>();
        sw->set_content_width(14);
        sw->set_content_height(14);
        sw->set_valign(Gtk::Align::CENTER);
        const Gdk::RGBA c = accent_for(cd.accel);
        sw->set_draw_func([c](const Cairo::RefPtr<Cairo::Context>& cr, int w, int h) {
            cr->set_source_rgb(c.get_red(), c.get_green(), c.get_blue());
            cr->rectangle(0, 0, w, h);
            cr->fill();
        });
        row->append(*sw);
        const bool stale = !one_card_ && cd.behind > 0;
        std::string txt = accel_name(cd.accel);
        txt += "  ";
        if (!cd.top.top.empty()) {
            const ClassScore& t1 = cd.top.top.front();
            txt += class_label_name(class_labels(label_set_), t1.cls,
                                    cd.top.classes);
            if (cd.top.calibrated) {
                char pct[24];
                std::snprintf(pct, sizeof pct, "  %.1f%%", t1.score * 100.0);
                txt += pct;
            } else {
                txt += "  rank 1";
            }
        } else {
            txt += std::to_string(cd.dets.size());
        }
        if (stale) txt += "  \u00b7 " + std::to_string(cd.behind) + " back";
        auto* lbl = Gtk::make_managed<Gtk::Label>(txt);
        if (stale) lbl->add_css_class("dim-label");
        row->append(*lbl);
        legend_.append(*row);
    }
}

void StreamWindow::on_draw(const Cairo::RefPtr<Cairo::Context>& cr, int w, int h) {
    cr->set_source_rgb(0.10, 0.11, 0.12);
    cr->paint();
    if (!have_ || !surface_) return;

    const int fw = surface_->get_width();
    const int fh = surface_->get_height();
    if (fw <= 0 || fh <= 0) return;

    // Fit, never fill. The detections were decoded from a letterboxed tensor
    // and mapped back to source pixels, so stretching the picture here would
    // put the boxes off the things they are around.
    const double sc = std::min(static_cast<double>(w) / fw,
                               static_cast<double>(h) / fh);
    const double ox = (w - fw * sc) * 0.5;
    const double oy = (h - fh * sc) * 0.5;

    cr->save();
    cr->translate(ox, oy);
    cr->scale(sc, sc);
    cr->set_source(surface_, 0, 0);
    cr->paint();
    cr->restore();

    cr->save();
    cr->translate(ox, oy);
    cr->set_line_width(2.0);

    // Per card, so overlapping boxes from different cards stay distinguishable
    // by colour alone -- which is the point of drawing them together.
    for (std::size_t k = 0; k < frame_.cards.size(); ++k) {
        const auto& cd = frame_.cards[k];
        const Gdk::RGBA c = accent_for(cd.accel);
        // Boxes from an older frame than the backdrop are DASHED rather than
        // dropped. The object has moved since, so a solid box would claim an
        // accuracy it has not got -- but hiding the card entirely is what made
        // a fast three-card run look like a broken one.
        if (!one_card_ && cd.behind > 0) {
            const std::vector<double> dash{6.0, 4.0};
            cr->set_dash(dash, 0.0);
        } else {
            cr->unset_dash();
        }
        // Each card's labels sit on their own line, so two cards agreeing
        // about an object do not print their text on top of each other.
        const double lane = static_cast<double>(k);
        for (const Detection& d : cd.dets) {
            const double x = d.x1 * sc, y = d.y1 * sc;
            const double bw = (d.x2 - d.x1) * sc, bh = (d.y2 - d.y1) * sc;
            if (bw <= 0.0 || bh <= 0.0) continue;
            cr->set_source_rgb(c.get_red(), c.get_green(), c.get_blue());
            cr->rectangle(x, y, bw, bh);
            cr->stroke();

            // FIVE LANDMARKS, where the head gives them. They are the
            // cheapest check that the decode is right rather than merely
            // plausible: a box can sit convincingly on a face from a wrong
            // anchor stride, where two eyes, a nose and two mouth corners
            // cannot. Drawn as filled dots in the card's own colour, so they
            // are attributable like the box.
            for (int l = 0; l < d.nlm; ++l) {
                const double px = d.lm[l * 2] * sc, py = d.lm[l * 2 + 1] * sc;
                cr->arc(px, py, 2.5, 0.0, 2 * M_PI);
                cr->fill();
            }

            char lbl[96];
            std::snprintf(lbl, sizeof lbl, "%s %.0f%%", det_class_name(d.cls),
                          d.score * 100.0);
            auto layout = create_pango_layout(lbl);
            int tw = 0, th = 0;
            layout->get_pixel_size(tw, th);
            const double ty = std::max(0.0, y - (lane + 1) * (th + 4));
            // A filled plate behind the text: thin glyphs over a busy frame
            // are unreadable, and a label that cannot be read is worse than
            // no label at all.
            cr->rectangle(x, ty, tw + 8, th + 2);
            cr->fill();
            cr->set_source_rgb(1.0, 1.0, 1.0);
            cr->move_to(x + 4, ty);
            layout->show_in_cairo_context(cr);
        }
    }
    cr->unset_dash();
    cr->restore();
}

