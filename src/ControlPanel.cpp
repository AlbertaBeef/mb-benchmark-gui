#include "ControlPanel.h"

// See bench_memryx.cpp: -DMB_MEMRYX_CLOCK_SET=0 removes the Core frequency
// combo from the MemryX row and makes memryx_freq_mhz() always report
// "leave the clock alone".
#ifndef MB_MEMRYX_CLOCK_SET
#define MB_MEMRYX_CLOCK_SET 1
#endif

#include <gtkmm/adjustment.h>
#include <gtkmm/flowbox.h>
#include <gtkmm/frame.h>
#include <gtkmm/grid.h>
#include <gtkmm/scrolledwindow.h>

#include <glibmm/markup.h>
#include <pangomm/layout.h>
#include <cmath>

namespace {
constexpr int kDefaultFps = 30;
constexpr int kMaxFps = 1000;
}  // namespace

// A list row that remembers which subject it stands for. The third line lists
// the cards this subject can run on; one still downloading is shown in
// parentheses so a half-populated models tree reads as "not yet" rather than
// "not supported".
namespace {

// Depth means something different on every card — say which, at the control.
const char* depth_tooltip(Accel a) {
    switch (a) {
        case Accel::Hailo:
            return "Frames in flight: the requested async queue depth. HailoRT's "
                   "own reported queue size is a hard ceiling, so asking for "
                   "more than it will queue is clamped, not an error.\n\n"
                   "Greyed out in Sync, where the depth is 1 by definition.";
        case Accel::DeepX:
            return "Frames in flight: outstanding RunAsync jobs. Measured on "
                   "ResNet-50: 1 -> 401 fps, 4 -> 1078, 8 -> 1051 — depth pays "
                   "until the device saturates and nothing after.\n\n"
                   "Greyed out in Sync, where the depth is 1 by definition.";
        case Accel::MemryX:
            return "Frames in flight on the connect_stream pipeline, applied as "
                   "a permit count in the input callback.\n\n"
                   "Greyed out in Sync, which uses the blocking MxAcclMT::run() "
                   "instead — one frame by definition.";
        case Accel::Axelera:
            return "The runtime's boolean double_buffer property, which "
                   "overlaps the next frame's DMA with the current run. It is "
                   "shown as On/Off rather than a depth because that is all it "
                   "is: `depth` is not one of the runtime's instance properties "
                   "and the library clamps internally (\"overriding to depth=2 "
                   "for double buffering\").\n\n"
                   "Measured at one AIPU core: off 362.2 fps, on 379.6. On the "
                   "fixed-batch path it is worth almost nothing (2441 vs 2457 "
                   "us at batch 4) — one blocking call keeps exactly one batch "
                   "in flight, so there is nothing to overlap against.\n\n"
                   "Always live: libaxruntime has no async API, so this is the "
                   "card's only concurrency control besides AIPU cores.";
        case Accel::Qualcomm:
            return "Engines in flight per NSP, each on its own host thread. "
                   "Measured on OSNet: 1.43x at depth 4, saturating by 8.\n\n"
                   "Always live: QNN has no async graph-execute, so this is "
                   "host-side pipelining and the card's concurrency knob.";
        case Accel::Sakura:
            return "Not used. MERA exposes one blocking Run() and no queue, so "
                   "there is nothing for a depth to govern.\n\n"
                   "Greyed out always \u2014 the card's knob is its core clock "
                   "(50-900 MHz), set through the BMC, not frames in flight.";
        case Accel::Akida:
            return "Frames per forward() call: the batch handed to "
                   "Model::forward(). Akida pipelines the frames of one batch "
                   "through its NPs, so a batch of N retires N frames per call "
                   "and the rate is counted that way.\n\n"
                   "Always live: forward() is the only inference API, so the "
                   "batch is this card's concurrency knob.";
    }
    return "";
}

}  // namespace

class ControlPanel::SubjectRow : public Gtk::ListBoxRow {
public:
    explicit SubjectRow(const BenchSubject& s) : subject(&s) {
        // One line per entry: name, what it is, which cards can run it. Fixed
        // character widths on the first two keep the columns aligned down the
        // list rather than ragged.
        auto* box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 10);
        box->set_margin_top(3);
        box->set_margin_bottom(3);
        box->set_margin_start(6);
        box->set_margin_end(6);

        auto* name = Gtk::make_managed<Gtk::Label>();
        name->set_markup("<b>" + Glib::Markup::escape_text(s.name) + "</b>");
        name->set_xalign(0.0);
        name->set_width_chars(24);
        name->set_ellipsize(Pango::EllipsizeMode::END);
        box->append(*name);

        auto* detail = Gtk::make_managed<Gtk::Label>();
        detail->set_markup("<small>" + Glib::Markup::escape_text(s.detail) +
                           "</small>");
        detail->set_xalign(0.0);
        detail->set_width_chars(30);
        detail->set_ellipsize(Pango::EllipsizeMode::END);
        detail->add_css_class("dim-label");
        box->append(*detail);

        cards_ = Gtk::make_managed<Gtk::Label>();
        cards_->set_xalign(0.0);
        cards_->set_hexpand(true);
        cards_->set_ellipsize(Pango::EllipsizeMode::END);
        cards_->add_css_class("dim-label");
        box->append(*cards_);

        set_child(*box);
        refresh();
    }

    // Repaint the card line from the subject's current readiness. Cards this
    // build has no backend for are left out entirely — naming a model's DeepX
    // artifact on a host that cannot drive a DeepX is noise, and it made every
    // row look far better supported than it is.
    void refresh() {
        std::string on;
        for (int i = 0; i < kAccelCount; ++i) {
            const Accel a = accel_at(i);
            if (!accel_present(a) || !subject->configured(a)) continue;
            if (!on.empty()) on += " · ";
            const std::string nm = accel_name(a);
            on += subject->ready[i] ? nm : "(" + nm + ")";
        }
        if (on.empty()) on = "no build for this host";
        cards_->set_markup("<small>" + Glib::Markup::escape_text(on) + "</small>");
        // Selectable only once a card that is actually here can run it —
        // `runnable()` alone would light up a row whose only artifact belongs to
        // an absent card, and pressing Start would then do nothing.
        bool any = false;
        for (int i = 0; i < kAccelCount; ++i) {
            const Accel a = accel_at(i);
            if (accel_present(a) && subject->runnable(a)) any = true;
        }
        set_sensitive(any);
    }

    const BenchSubject* subject;

private:
    Gtk::Label* cards_ = nullptr;
};

// Wrap a built section body in a collapsible frame and append it. See the
// declaration in ControlPanel.h for why the header is a row inside the frame
// rather than the frame's own label widget.
void ControlPanel::append_section(const char* title, Gtk::Widget& body,
                                  bool expanded) {
    auto* frame = Gtk::make_managed<Gtk::Frame>();
    auto* outer = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 0);

    auto* header = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 6);
    header->set_margin_start(8);
    header->set_margin_end(4);
    header->set_margin_top(4);
    header->set_margin_bottom(4);

    // Bold, because that is what GtkFrame's own label is in Adwaita and the
    // sections must not change weight just because the title moved inside the
    // border.
    auto* label = Gtk::make_managed<Gtk::Label>();
    label->set_markup(std::string("<b>") + title + "</b>");
    label->set_xalign(0.0);
    label->set_hexpand(true);
    header->append(*label);

    // A flat Button, not a ToggleButton: the arrow direction already says
    // which way it goes, so a checked background behind it would be a second
    // statement of the same thing. Both icons are in Adwaita *and* Yaru --
    // checked, because the header bar's panel toggle is one icon rather than
    // two precisely because `sidebar-hide-symbolic` is Yaru-only and renders
    // blank on stock Adwaita.
    auto* disclose = Gtk::make_managed<Gtk::Button>();
    disclose->add_css_class("flat");
    disclose->set_valign(Gtk::Align::CENTER);
    header->append(*disclose);

    outer->append(*header);
    outer->append(body);
    frame->set_child(*outer);
    append(*frame);

    // The body's own visibility IS the state -- nothing is mirrored, so the
    // button cannot disagree with what is on screen. In conns_: the handler
    // reads and writes another widget (see ~ControlPanel).
    const std::string name = title;
    auto show_body = [&body, disclose, name](bool show) {
        body.set_visible(show);
        disclose->set_icon_name(show ? "pan-down-symbolic" : "pan-end-symbolic");
        disclose->set_tooltip_text((show ? "Collapse " : "Expand ") + name);
    };
    show_body(expanded);
    conns_.push_back(disclose->signal_clicked().connect(
        [&body, show_body] { show_body(!body.get_visible()); }));
}

ControlPanel::ControlPanel(const Catalog& catalog)
    : Gtk::Box(Gtk::Orientation::VERTICAL, 8), catalog_(catalog) {
    set_margin(4);
    // 640 is the *minimum*; the panel fills whatever the divider gives it and
    // its contents stay flush left. Spelled out rather than left to defaults.
    set_size_request(640, -1);
    set_halign(Gtk::Align::FILL);
    set_valign(Gtk::Align::FILL);

    // ---- what to run ----
    populate(model_list_, catalog_.models());
    populate(pipeline_list_, catalog_.pipelines());

    auto wrap = [](Gtk::ListBox& list) -> Gtk::Widget& {
        auto* sw = Gtk::make_managed<Gtk::ScrolledWindow>();
        sw->set_policy(Gtk::PolicyType::NEVER, Gtk::PolicyType::AUTOMATIC);
        sw->set_child(list);
        sw->set_vexpand(true);
        return *sw;
    };
    notebook_.append_page(wrap(model_list_), "Models");
    notebook_.append_page(wrap(pipeline_list_), "Pipelines");
    notebook_.set_vexpand(true);
    append(notebook_);

    auto on_selection_changed = [this](Gtk::ListBoxRow*) {
        refresh_accel_sensitivity();
    };
    conns_.push_back(model_list_.signal_row_selected().connect(on_selection_changed));
    conns_.push_back(pipeline_list_.signal_row_selected().connect(on_selection_changed));
    conns_.push_back(notebook_.signal_switch_page().connect(
        [this](Gtk::Widget*, guint) { refresh_accel_sensitivity(); }));

    // ---- inference: how to drive it, and how fast ----
    {
        auto* box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 6);
        box->set_margin(8);

        // Same label width the other sections use, so every row lines up.
        constexpr int kLabelChars = 12;
        auto row_label = [](const char* text) {
            auto* l = Gtk::make_managed<Gtk::Label>(text);
            l->set_xalign(0.0);
            l->set_width_chars(kLabelChars);
            return l;
        };

        // --- frame rate ---
        auto* rate_row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 12);
        rate_row->append(*row_label("Frame Rate"));
        max_speed_.set_active(true);
        max_speed_.set_tooltip_text(
            "Run the inference loop flat out — the frame rate reported is the "
            "card's ceiling for this model.");
        rate_row->append(max_speed_);

        auto* target = Gtk::make_managed<Gtk::Label>("Fixed");
        target->set_xalign(0.0);
        rate_row->append(*target);
        fps_spin_.set_adjustment(
            Gtk::Adjustment::create(kDefaultFps, 1, kMaxFps, 1, 10));
        fps_spin_.set_numeric(true);
        fps_spin_.set_sensitive(false);
        fps_spin_.set_tooltip_text(
            "Pace the loop to this rate. A card that cannot reach it simply "
            "runs as fast as it can.");
        rate_row->append(fps_spin_);
        rate_row->append(*Gtk::make_managed<Gtk::Label>("fps"));
        max_speed_.signal_toggled().connect(
            [this] { fps_spin_.set_sensitive(!max_speed_.get_active()); });
        box->append(*rate_row);

        // --- mode: how much work is in the timed loop ---
        // Radios rather than a check box: "Model-only" is not the absence of
        // End-to-End, it is a different measurement, and a run must say which
        // it took. Model-only is the default and is bit-identical to every
        // figure taken before this control existed.
        auto* mode_row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 12);
        mode_row->append(*row_label("Mode"));
        mode_e2e_.set_group(mode_model_);
        mode_model_.set_active(true);
        mode_model_.set_tooltip_text(
            "Time the vendor inference call only, on a buffer filled once at "
            "load. This is what every figure in the reports was measured with.");
        mode_e2e_.set_tooltip_text(
            "Time the whole pipeline per frame: capture, pre-process, inference "
            "and post-process, with the detections decoded and NMS'd. The rate "
            "is NOT comparable with a Model-only one.");
        mode_row->append(mode_model_);
        mode_row->append(mode_e2e_);
        stream_split_.set_tooltip_text(
            "Open one Stream window per enabled card, each showing only that "
            "card's own detections. Every window draws THE SAME FRAME - the "
            "cards share one source - so this un-overlays the comparison "
            "rather than losing it. Off: all cards on one image, each in its "
            "own accent colour.");
        mode_row->append(stream_split_);
        conns_.push_back(mode_e2e_.signal_toggled().connect([this] {
            refresh_source_sensitivity();
            refresh_depth_sensitivity();   // End-to-End is Sync on every card
            refresh_accel_sensitivity();   // cards with no End-to-End path grey
        }));
        box->append(*mode_row);

        // --- source: where the bytes come from ---
        // A GRID, one row per source, with that source's own control beside
        // its radio. Three separate labelled rows put the camera combo two
        // lines below the radio that selects it, so which control belonged to
        // which choice had to be inferred from the label. Here the grid's
        // second column sizes to the widest radio, so the controls line up
        // without any of them being given a fixed width.
        auto* src_grid = Gtk::make_managed<Gtk::Grid>();
        src_grid->set_column_spacing(12);
        src_grid->set_row_spacing(4);
        src_file_.set_group(src_synth_);
        src_cam_.set_group(src_synth_);
        src_synth_.set_active(true);
        src_synth_.set_tooltip_text(
            "The fixed xorshift pattern every previous run used - identical "
            "bytes on every card and every run, which is what makes two runs "
            "comparable. Needs no camera and no file.");
        src_file_.set_tooltip_text(
            "An image, or a video when built with OpenCV. Loops forever. This "
            "is the source to use for comparing cards End-to-End: a webcam "
            "caps the whole pipeline at its own frame rate.");

        src_grid->attach(*row_label("Source"), 0, 0);
        src_grid->attach(src_synth_, 1, 0);
        // Says what the default IS rather than leaving its row looking empty
        // beside two rows that carry a control.
        auto* synth_note = Gtk::make_managed<Gtk::Label>("fixed pattern, no device");
        synth_note->set_xalign(0.0);
        synth_note->add_css_class("dim-label");
        src_grid->attach(*synth_note, 2, 0, 2, 1);

        src_grid->attach(src_file_, 1, 1);
        file_entry_.set_hexpand(true);
        file_entry_.set_placeholder_text("path to an image or video");
        file_entry_.set_tooltip_text(
            "Absolute or relative to the working directory. A video needs the "
            "OpenCV build; without it a still image still works.");
        src_grid->attach(file_entry_, 2, 1, 2, 1);

        src_grid->attach(src_cam_, 1, 2);
        camera_combo_.set_hexpand(true);
        src_grid->attach(camera_combo_, 2, 2);
        camera_refresh_.set_tooltip_text(
            "Re-scan for USB cameras. Nothing else notices one plugged in "
            "after launch.");
        conns_.push_back(camera_refresh_.signal_clicked().connect(
            [this] { refresh_cameras(); refresh_source_sensitivity(); }));
        src_grid->attach(camera_refresh_, 3, 2);

        auto on_src = [this] { refresh_source_sensitivity(); };
        conns_.push_back(src_synth_.signal_toggled().connect(on_src));
        conns_.push_back(src_file_.signal_toggled().connect(on_src));
        conns_.push_back(src_cam_.signal_toggled().connect(on_src));
        box->append(*src_grid);

        refresh_cameras();
        refresh_source_sensitivity();

        // --- stagger ---
        // Off by default: every card starting in the same second is the
        // normal, comparable arrangement. On, the k-th enabled card (in the
        // Accelerators order) waits k x the delay before it touches its
        // device at all — so each model load, and its inrush on the shared
        // 3.3 V supply, happens alone.
        auto* stagger_row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 12);
        stagger_row->append(*row_label("Stagger"));
        stagger_enabled_.set_active(false);
        const char* stagger_tip =
            "Start the enabled cards one after another instead of together. "
            "Order is the Accelerators list, top to bottom; each card waits "
            "this many seconds after the previous one before loading its model.";
        stagger_enabled_.set_tooltip_text(stagger_tip);
        stagger_row->append(stagger_enabled_);
        stagger_spin_.set_adjustment(Gtk::Adjustment::create(5, 1, 60, 1, 5));
        stagger_spin_.set_numeric(true);
        stagger_spin_.set_sensitive(false);
        stagger_spin_.set_tooltip_text(stagger_tip);
        stagger_row->append(stagger_spin_);
        stagger_row->append(*Gtk::make_managed<Gtk::Label>("s"));
        // In conns_: the handler reads another widget (see ~ControlPanel).
        conns_.push_back(stagger_enabled_.signal_toggled().connect([this] {
            stagger_spin_.set_sensitive(!running_ && stagger_enabled_.get_active());
        }));
        box->append(*stagger_row);

        append_section("Inference", *box);
    }

    // ---- Accelerators ----
    // One row per card: its name, an Enabled switch, then that card's own
    // controls. This replaced a Gtk::Notebook of one tab per card, where a
    // card's settings were only visible while its tab was selected — so two
    // cards' configurations could never be read against each other, and a run
    // could be started with a card set up in a way nobody had looked at.
    //
    // Enabled is the RUN target — it moved here from the Inference frame, and
    // it is what `selection()` reads. It is NOT the graph filter: Graphs ->
    // Accelerators still decides which traces are drawn, deliberately
    // independently, so a card can be benchmarked while its traces are off
    // screen, or watched while it sits idle.
    {
        auto* box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 6);
        box->set_margin(8);
        auto* grid = Gtk::make_managed<Gtk::Grid>();
        grid->set_row_spacing(6);
        grid->set_column_spacing(12);

        int grid_row = 0;
        for (int i = 0; i < kAccelCount; ++i) {
            const Accel a = accel_at(i);
            // No row at all for a card this build has no backend for — the same
            // rule every other UI site follows (see accel_present()).
            if (!accel_present(a)) {
                depth_spin_[i] = nullptr;
                accel_check_[i] = nullptr;
                accel_wanted_[i] = false;
                continue;
            }

            // Name and Enabled keep their own grid columns so they line up down
            // the section; both align to the TOP, so they stay put when a wide
            // card's controls wrap onto a second line.
            auto* name = Gtk::make_managed<Gtk::Label>(accel_name(a));
            name->set_xalign(0.0);
            name->set_width_chars(12);   // the width every other row's label uses
            name->set_valign(Gtk::Align::START);
            grid->attach(*name, 0, grid_row, 1, 1);

            auto* cb = Gtk::make_managed<Gtk::CheckButton>("Enabled");
            accel_wanted_[i] = true;
            cb->set_active(true);
            cb->set_valign(Gtk::Align::START);
            cb->set_tooltip_text(
                "Include this card in a run, and draw it on the graphs — one "
                "switch for both. Unticking takes its traces off every plot, "
                "including the history already on screen, and drops it from the "
                "axis so the remaining cards fill it. Its telemetry is still "
                "read; the legend value keeps updating.");
            cb->signal_toggled().connect([this, cb, i] {
                // Only a click changes intent. refresh_accel_sensitivity()
                // also drives this widget (see accel_wanted_), and that must
                // not be mistaken for the user hiding a card.
                if (syncing_accels_) return;
                accel_wanted_[i] = cb->get_active();
                sig_graph_filter_.emit();
            });
            accel_check_[i] = cb;
            grid->attach(*cb, 1, grid_row, 1, 1);

            // The card's controls. A FlowBox, not a Box: Qualcomm carries six
            // controls including two combos and does not fit the panel on one
            // line, and hard-coding which of them wrap would break the moment a
            // knob is added. The FlowBox reflows to whatever width the pane has.
            auto* page = Gtk::make_managed<Gtk::FlowBox>();
            page->set_selection_mode(Gtk::SelectionMode::NONE);
            page->set_row_spacing(2);
            page->set_column_spacing(16);
            page->set_max_children_per_line(6);
            page->set_hexpand(true);
            // API mode, first control on every card's row. Radios where the vendor ships
            // both a blocking and an async inference API; a plain label where it
            // ships only one, so the UI never offers a mode that does not exist.
            {
                auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
                auto* lbl = Gtk::make_managed<Gtk::Label>("API");
                lbl->set_xalign(0.0);
                row->append(*lbl);
                if (accel_has_both_api_modes(a)) {
                    auto* sy = Gtk::make_managed<Gtk::CheckButton>("Sync");
                    auto* as = Gtk::make_managed<Gtk::CheckButton>("Async");
                    as->set_group(*sy);
                    // Per card: async on the four where it is the faster path,
                    // Sync on Axelera, where it is not. set_active() AFTER
                    // set_group(), or joining the group clears the selection.
                    (accel_default_api_mode(a) == ApiMode::Sync ? sy : as)
                        ->set_active(true);
                    sy->set_tooltip_text(
                        "One frame at a time, waiting for each — what a "
                        "latency-bound real-time pipeline does.");
                    as->set_tooltip_text(
                        "Several frames in flight — peak throughput. Depth is "
                        "the Depth control just below.");
                    row->append(*sy);
                    row->append(*as);
                    api_sync_[i] = sy;
                    api_async_[i] = as;
                    for (auto* b : {sy, as}) {
                        conns_.push_back(b->signal_toggled().connect(
                            [this] { refresh_depth_sensitivity(); }));
                    }
                } else {
                    auto* only = Gtk::make_managed<Gtk::Label>(
                        accel_sole_api_mode_note(a));
                    only->set_xalign(0.0);
                    only->set_wrap(true);
                    only->add_css_class("dim-label");
                    row->append(*only);
                }
                page->append(*row);
            }

            // Depth — every backend has some form of it, but the mechanism and
            // the useful range differ, so the range is per card rather than one
            // shared 1-8. On a card with both API modes it is greyed out in
            // Sync, where the depth is 1 by definition; on a card with only a
            // blocking API it is that card's *only* concurrency knob and stays
            // live (Axelera's double_buffer, Qualcomm's engines per NSP).
            if (a == Accel::Axelera) {
                // Depth first, so this card's row reads API -> Depth -> extras
                // like every other card's, even though only one of its two
                // buffering controls is live at a time.
                //
                // Frames in flight, for ASYNC. It and the Double buffering
                // radios below are ALTERNATIVES, not layers: double buffering
                // is the Lockstep executor's one boolean, while async
                // submission keeps N frames outstanding through a completion
                // callback. Only one can mean anything at a time, so
                // refresh_depth_sensitivity() greys whichever the current API
                // mode does not use. Both are shown rather than swapped, so a
                // glance says what the card can do in either mode.
                auto* arow = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
                auto* albl = Gtk::make_managed<Gtk::Label>("Depth");
                albl->set_xalign(0.0);
                arow->append(*albl);
                auto* asp = Gtk::make_managed<Gtk::SpinButton>();
                asp->set_adjustment(Gtk::Adjustment::create(4, 1, 8, 1, 1));
                asp->set_numeric(true);
                asp->set_tooltip_text(
                    "Frames the async path keeps in flight, through "
                    "axr_run_async_model_instance(). Only meaningful in Async, "
                    "so it greys out in Sync — where the Metis's one buffering "
                    "knob is the Double buffering radio beside it.\n\n"
                    "Voyager 1.8.0 returns AXR_ERROR_NOT_IMPLEMENTED from that "
                    "call, so an Async run fails immediately and says so. The "
                    "control is offered because the entry point is real and the "
                    "failure is loud.");
                arow->append(*asp);
                depth_spin_[i] = asp;
                page->append(*arow);

                // The SYNC path's buffering knob. It is a boolean, not a
                // count: `depth` is
                // not among the runtime's eight documented instance properties,
                // and the library clamps internally — its own log string is
                // ", overriding to depth=2 for double buffering." next to
                // LockstepExecutor::get_pipeline_depth(). The only thing we can
                // actually send is the boolean double_buffer, so the control
                // says that rather than dressing a boolean up as a 1-2 range
                // where a user could reasonably expect 3 to mean something.
                auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
                auto* lbl = Gtk::make_managed<Gtk::Label>("Double buffering");
                lbl->set_xalign(0.0);
                row->append(*lbl);
                axelera_dbuf_off_.set_group(axelera_dbuf_on_);
                // Off is shown first so the row reads off -> on, matching the
                // Range and API rows. set_active comes AFTER set_group: joining
                // a group can clear the flag, so ordering it the other way
                // would leave neither button selected.
                // DEFAULT OFF, deliberately, since 2026-09-20. This is the
                // measured-safe configuration: every 4-core run this host has
                // ever survived was made with double buffering *not reaching
                // the runtime at all* (the ';' property bug), so "4 cores runs
                // clean here" is evidence about the Off path only. The first
                // GUI launch with it genuinely on took the whole machine down.
                // On is a deliberate opt-in worth ~23%, to be soaked before it
                // becomes a default again.
                axelera_dbuf_off_.set_active(true);
                const char* tip = depth_tooltip(a);
                axelera_dbuf_on_.set_tooltip_text(tip);
                axelera_dbuf_off_.set_tooltip_text(tip);
                row->append(axelera_dbuf_off_);
                row->append(axelera_dbuf_on_);
                page->append(*row);
            } else {
                auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
                auto* lbl = Gtk::make_managed<Gtk::Label>("Depth");
                lbl->set_xalign(0.0);
                row->append(*lbl);
                auto* sp = Gtk::make_managed<Gtk::SpinButton>();
                const int max_depth = 8;
                // 4 for every card but Axelera, whose ceiling is 2.
                //
                // MemryX briefly defaulted to 8, which is where it saturates
                // (1797 fps against 1077 at 4). It was reverted the same day:
                // depth 8 wedged the card three times, each needing a power
                // cycle. See the kAsyncDepth comment in bench_memryx.cpp for
                // the evidence. The spin button still reaches 8, so the speed
                // is available to anyone who accepts the risk deliberately —
                // it is just not the default.
                const int def_depth = 4;
                sp->set_adjustment(
                    Gtk::Adjustment::create(def_depth, 1, max_depth, 1, 1));
                sp->set_numeric(true);
                sp->set_tooltip_text(depth_tooltip(a));
                row->append(*sp);
                depth_spin_[i] = sp;
                page->append(*row);
            }

            // Controls beyond the API and Depth ones every card's row carries.
            if (a == Accel::MemryX && MB_MEMRYX_CLOCK_SET) {
                auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
                auto* lbl = Gtk::make_managed<Gtk::Label>("Core frequency");
                lbl->set_xalign(0.0);
                row->append(*lbl);
                for (int mhz : {200, 300, 400, 450, 500, 600, 700, 750, 800, 850})
                    memryx_freq_.append(std::to_string(mhz));
                memryx_freq_.set_active_text("600");  // 14 TOPS default
                memryx_freq_.set_tooltip_text(
                    "MPU clock requested before the run starts. 600 is the "
                    "14 TOPS default, 850 the 20 TOPS mode — which the part "
                    "cannot hold thermally for long.");
                row->append(memryx_freq_);
                row->append(*Gtk::make_managed<Gtk::Label>("MHz"));
                page->append(*row);
            } else if (a == Accel::Axelera) {
                auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
                auto* lbl = Gtk::make_managed<Gtk::Label>("AIPU cores");
                lbl->set_xalign(0.0);
                row->append(*lbl);
                // Default 4: this now selects the model's <dir>-4core build,
                // a fixed-batch-4 artifact run on ONE connection with ONE
                // instance. Measured 2026-09-03 on ResNet-50: 359 / 632 / 1154 /
                // 1602 fps at 1 / 2 / 3 / 4 cores, so the top of the range is
                // where the card actually performs.
                //
                // The old default was 2, because 4 wedged the card. That was
                // the *multi-connection* implementation — four separate
                // axr_device_connect() calls, each reloading firmware, and four
                // instances contending on the command queue. The batched path
                // makes one connection and one instance, so that mechanism is
                // gone. The experimental multi-instance mode reinstates it.
                axelera_cores_.set_adjustment(Gtk::Adjustment::create(4, 1, 4, 1, 1));
                axelera_cores_.set_numeric(true);
                axelera_cores_.set_tooltip_text(
                    "Which compiled build of the model to run. Voyager deploys "
                    "one artifact per core count, and the N-core build is a "
                    "fixed-batch-N model: it reserves N of the Metis's four "
                    "AIPU cores and one invocation retires N frames.\n\n"
                    "A model with no matching <dir>-Ncore build falls back to "
                    "batch 1 on one core, and the status line says so — it is "
                    "never silently benchmarked as though it had N.");
                row->append(axelera_cores_);
                page->append(*row);
            } else if (a == Accel::Qualcomm) {
                // NSPs. Unlike Axelera's cores there is no cliff here — nothing
                // wedges — so the default is the maximum. Measured on OSNet:
                // 1556 fps on one NSP, 3571 on two (2.30x).
                auto* nrow = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
                auto* nlbl = Gtk::make_managed<Gtk::Label>("NSPs");
                nlbl->set_xalign(0.0);
                nrow->append(*nlbl);
                qualcomm_nsps_.set_adjustment(Gtk::Adjustment::create(2, 1, 2, 1, 1));
                qualcomm_nsps_.set_numeric(true);
                qualcomm_nsps_.set_tooltip_text(
                    "Hexagon NSPs this model claims. QCS9075 has two, each with "
                    "its own 8 MB VTCM, addressed as QNN device ids 0 and 1 — "
                    "this SoC's real concurrency primitive.\n\n"
                    "Measured on OSNet x1.0 in burst: 1556 fps on one NSP, "
                    "3571 on two. The runner clamps this to however many the "
                    "backend actually reports.");
                nrow->append(qualcomm_nsps_);
                page->append(*nrow);

                // Performance mode. Not a cosmetic knob: the spread across
                // modes is ~1.8x, so a Qualcomm frame rate without a stated
                // mode is not comparable to anything.
                auto* prow = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
                auto* plbl = Gtk::make_managed<Gtk::Label>("Performance");
                plbl->set_xalign(0.0);
                prow->append(*plbl);
                for (const char* m : {"burst", "sustained_high_performance",
                                      "high_performance", "balanced", "power_saver"})
                    qualcomm_perf_.append(m);
                qualcomm_perf_.set_active_text("burst");
                qualcomm_perf_.set_tooltip_text(
                    "HTP DCVS mode, applied at load. The NPU runs under a "
                    "governor, and left alone a short inference can finish "
                    "before it ramps.\n\n"
                    "Measured on OSNet across two NSPs: burst 3381, "
                    "sustained_high_performance 2818, balanced 2384, "
                    "power_saver 1886 fps. Use burst for peak figures and "
                    "sustained_high_performance for steady-state — burst "
                    "thermally throttles on a passively-cooled board.");
                prow->append(qualcomm_perf_);
                page->append(*prow);

                // Backend. The SoC has three compute units and the shim can
                // dlopen all of them, but a context binary is built for one:
                // measured here, libQnnGpu.so rejects an HTP .bin with
                // GPU_ERROR_INVALID_VERSION and libQnnCpu.so reports no devices
                // at all. Offered anyway so a GPU/CPU-compiled artifact would
                // just work — the failure is loud and names the real cause.
                auto* brow = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
                auto* blbl = Gtk::make_managed<Gtk::Label>("Backend");
                blbl->set_xalign(0.0);
                brow->append(*blbl);
                qualcomm_backend_.append("HTP (Hexagon NPU)");
                qualcomm_backend_.append("GPU (Adreno)");
                qualcomm_backend_.append("CPU (reference)");
                qualcomm_backend_.set_active(0);
                qualcomm_backend_.set_tooltip_text(
                    "Which QNN backend library to load the model onto.\n\n"
                    "The catalog ships HTP context binaries, and a context "
                    "binary is compiled for one backend: selecting GPU or CPU "
                    "with these artifacts fails at load (the GPU reports "
                    "\"Context deserialization verification failure\", the CPU "
                    "backend reports no devices). They are offered so a GPU- or "
                    "CPU-compiled artifact dropped into the models tree runs "
                    "without a code change.");
                brow->append(qualcomm_backend_);
                page->append(*brow);
            }

            grid->attach(*page, 2, grid_row, 1, 1);
            ++grid_row;
        }
        box->append(*grid);
        append_section("Accelerators", *box);
    }

    // ---- Graphs ----
    {
        auto* box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 6);
        box->set_margin(8);

        // --- legends on/off ---
        // Display only: the traces, the axis and the CSV are untouched. Worth
        // having because a device with many metrics (the PMD2 publishes 34)
        // makes the legend taller than the plot it describes.
        auto* legrow = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 12);
        auto* leglbl = Gtk::make_managed<Gtk::Label>("Legends");
        leglbl->set_xalign(0.0);
        leglbl->set_width_chars(12);
        legrow->append(*leglbl);
        show_legends_.set_active(true);
        show_legends_.set_tooltip_text(
            "Show the per-device legend under each graph. Hiding it frees the "
            "vertical space for the plots; the traces, the axis and the CSV "
            "are unaffected.");
        legrow->append(show_legends_);
        conns_.push_back(show_legends_.signal_toggled().connect(
            [this] { sig_legends_.emit(); }));
        box->append(*legrow);

        auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 12);
        auto* lbl = Gtk::make_managed<Gtk::Label>("Values Range");
        lbl->set_xalign(0.0);
        lbl->set_width_chars(12);   // same as the Inference rows, so they align
        row->append(*lbl);

        range_max_.set_group(range_fixed_);
        range_dynamic_.set_group(range_fixed_);
        range_max_.set_active(true);   // current behaviour is the default

        range_fixed_.set_tooltip_text(
            "Leave every axis at its resting top — 100 °C for temperature, the "
            "per-graph floor elsewhere. Readings above it are clipped and draw "
            "flat along the top edge. This is what the graphs did originally.");
        range_max_.set_tooltip_text(
            "Start at the resting top and grow to 10 % above the highest "
            "reading once the data reaches it. The axis never shrinks back, so "
            "successive runs stay comparable on one scale.");
        range_dynamic_.set_tooltip_text(
            "Scale to the data in both directions — always 10 % above the "
            "highest reading in the window, however small. Fills the plot, but "
            "the scale moves as the data does, so two runs are not directly "
            "comparable by eye.");

        row->append(range_fixed_);
        row->append(range_max_);
        row->append(range_dynamic_);
        box->append(*row);

        for (auto* b : {&range_fixed_, &range_max_, &range_dynamic_}) {
            conns_.push_back(b->signal_toggled().connect([this, b] {
                if (b->get_active()) sig_range_mode_.emit();
            }));
        }

        // --- how much wall-clock time is on screen ---
        auto* trow = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 12);
        auto* tlbl = Gtk::make_managed<Gtk::Label>("Time Range");
        tlbl->set_xalign(0.0);
        tlbl->set_width_chars(12);
        trow->append(*tlbl);

        // Off by default: a fixed window is what makes two runs comparable,
        // and Auto's axis moves under you while you read it.
        time_auto_.set_active(false);
        time_auto_.set_tooltip_text(
            "Show exactly the time that has been collected: the traces fill the "
            "plot from the first sample and the axis widens as the session runs, "
            "up to the 30 minutes the graphs keep.");
        // 1..30 min. The buffer is sized for the top of this range, so moving
        // the window never throws samples away.
        time_minutes_.set_adjustment(Gtk::Adjustment::create(5, 1, 30, 1, 5));
        time_minutes_.set_numeric(true);
        time_minutes_.set_width_chars(3);
        time_minutes_.set_sensitive(true);    // Auto is off, so this is live
        time_minutes_.set_tooltip_text(
            "A fixed window, in minutes. The newest sample stays at the right "
            "edge, so successive runs line up on the same time scale.");
        auto* tunit = Gtk::make_managed<Gtk::Label>("min");
        tunit->set_xalign(0.0);

        trow->append(time_auto_);
        trow->append(time_minutes_);
        trow->append(*tunit);
        box->append(*trow);

        conns_.push_back(time_auto_.signal_toggled().connect([this] {
            time_minutes_.set_sensitive(!time_auto_.get_active());
            sig_time_range_.emit();
        }));
        conns_.push_back(time_minutes_.signal_value_changed().connect([this] {
            if (!time_auto_.get_active()) sig_time_range_.emit();
        }));

        append_section("Graphs", *box, /*expanded=*/false);
    }

    // ---- Telemetry ----
    // Which *instruments* to draw, as opposed to Graphs, which is about which
    // cards and how the axes behave. One row per meter, in discover() order —
    // the board-level meters first, then the per-rail shunts — which is also
    // the order their graphs appear in. A row is built only where the
    // instrument was found, so no control sits dead on a host without it.
    {
        auto* box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 6);
        box->set_margin(8);

        auto instrument_row = [&](const char* title, Gtk::CheckButton& sw,
                                  const char* tip) {
            auto* row = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 12);
            auto* lbl = Gtk::make_managed<Gtk::Label>(title);
            lbl->set_xalign(0.0);
            lbl->set_width_chars(12);
            row->append(*lbl);
            sw.set_active(true);
            sw.set_tooltip_text(tip);
            row->append(sw);
            row->set_visible(false);   // until MainWindow finds the instrument
            conns_.push_back(sw.signal_toggled().connect(
                [this] { sig_graph_filter_.emit(); }));
            box->append(*row);
            return row;
        };

        powerz_row_ = instrument_row(
            "POWER-Z", powerz_enabled_,
            "Draw the POWER-Z KM003C on the System graphs. Unticking hides its "
            "traces, including the history already on screen, and drops them "
            "from the axis. The meter is read and logged either way.");

        // --- PMD2 per-measurement filter ---
        // Populated from Probes after discover(); stays hidden on a host with
        // no PMD2. One checkbox per measurement POINT, not per series: ticking
        // ATX12V governs its watts, volts and amps together, since they are
        // three views of one rail.
        pmd2_row_ = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 12);
        auto* plbl = Gtk::make_managed<Gtk::Label>("PMD2");
        plbl->set_xalign(0.0);
        plbl->set_width_chars(12);
        plbl->set_valign(Gtk::Align::START);
        pmd2_row_->append(*plbl);
        pmd2_grid_ = Gtk::make_managed<Gtk::Grid>();
        pmd2_grid_->set_column_spacing(12);
        pmd2_grid_->set_row_spacing(2);
        pmd2_row_->append(*pmd2_grid_);
        pmd2_row_->set_visible(false);
        box->append(*pmd2_row_);


        ina228_row_ = instrument_row(
            "INA228", ina228_enabled_,
            "Draw the INA228 shunts on the Accelerator graphs. Unticking hides "
            "every shunt trace — power, voltage, current, energy and the "
            "monitor's own die temperature — including the history already on "
            "screen, and drops them from the axis. They are read and logged "
            "either way.");

        // PicoScope: like the Fan below, a control that ACTS rather than a
        // display switch — hence `Capture` and not `Enabled`. Its row sits here
        // because the instruments are listed in discover() order and the scope
        // probe is registered last.
        {
            scope_row_ = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 12);
            auto* lbl = Gtk::make_managed<Gtk::Label>("PicoScope");
            lbl->set_xalign(0.0);
            lbl->set_width_chars(12);
            lbl->set_valign(Gtk::Align::START);
            scope_row_->append(*lbl);
            scope_capture_.set_label("Capture");
            scope_capture_.set_active(false);
            scope_capture_.set_tooltip_text(
                "Claim the oscilloscope and stream rail ripple into the "
                "PicoScope graph and the CSV. WHILE THIS IS ON NO OTHER PROGRAM "
                "CAN USE THE SCOPE — the driver grants it to one process at a "
                "time — so PicoScope's own software will report no device until "
                "it is switched off again. The columns exist either way and "
                "read as gaps while it is off. Which rail each input is on "
                "comes from config/picoscope.conf.");
            scope_row_->append(scope_capture_);
            scope_follow_run_.set_label("Arm Trigger");
            scope_follow_run_.set_active(false);
            scope_follow_run_.set_tooltip_text(
                "Arm the block trigger NOW and wait for it. Takes effect the "
                "moment it is ticked — it is not tied to a benchmark, because "
                "the event this exists to catch can happen during the card's "
                "own bring-up, before Start is ever pressed.\n\n"
                "WHILE IT WAITS THE STREAMING COLUMNS STOP. Block and "
                "streaming are mutually exclusive on this instrument, so the "
                "per-second MIN/MAX read as gaps until the trigger fires — "
                "which is itself a usable marker for when the window was "
                "open. The capture lands beside the session log with a .meta "
                "sidecar giving the derived trigger time.\n\n"
                "Needs Capture on and a trigger configured on the row below; "
                "untriggered it would fire the instant it was armed.");
            conns_.push_back(scope_follow_run_.signal_toggled().connect([this] {
                sig_scope_follow_.emit(scope_follow_run_.get_active());
            }));
            scope_row_->append(scope_follow_run_);
            scope_status_.set_xalign(0.0);
            scope_status_.add_css_class("dim-label");
            scope_row_->append(scope_status_);
            scope_row_->set_visible(false);
            conns_.push_back(scope_capture_.signal_toggled().connect([this] {
                sig_scope_capture_.emit(scope_capture_.get_active());
            }));
            box->append(*scope_row_);

            // THE TRIGGER, on its own line. Three controls, and they are
            // three because that is what distinguishes one trigger from
            // another on this rail: WHICH side of the shunt, HOW far it has
            // to move, and HOW LONG it has to stay there. The third is the
            // one that matters and the one a scope's simple trigger cannot
            // express -- measured 2026-12-06, the event holds CHB under
            // 3.16 V for 300 us while the rail's own single-sample noise
            // reaches lower for 0.21 us, so depth alone cannot separate them
            // and duration can.
            //
            // The DIRECTION is shown and not editable. It comes from
            // config/picoscope.conf and it chooses the SHAPE of the trigger,
            // not merely its sense: `below`/`above` arm the pulse-width
            // qualifier and `falling`/`rising` arm a plain edge. A combo
            // offering all four would let the duration spin go dead without
            // saying so. Better to show which shape is armed than to offer a
            // choice the row then has to explain away.
            scope_trig_row_ = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
            {
                auto* tl = Gtk::make_managed<Gtk::Label>("Trigger");
                tl->set_xalign(0.0);
                tl->set_width_chars(12);
                tl->set_valign(Gtk::Align::START);
                scope_trig_row_->append(*tl);

                scope_trig_ch_.append("CHA");
                scope_trig_ch_.append("CHB");
                scope_trig_ch_.set_active(0);
                scope_trig_ch_.set_tooltip_text(
                    "Which scope input the trigger watches. CHA is the supply "
                    "side of the shunt and CHB the card side; which rail each "
                    "is clipped to comes from config/picoscope.conf. The card "
                    "side is the one that moves furthest.");
                scope_trig_row_->append(scope_trig_ch_);

                scope_trig_dir_.set_text("below");
                scope_trig_dir_.add_css_class("dim-label");
                scope_trig_dir_.set_tooltip_text(
                    "From config/picoscope.conf. `below`/`above` arm a "
                    "pulse-width-qualified trigger and use the duration; "
                    "`falling`/`rising` arm a plain edge and ignore it.");
                scope_trig_row_->append(scope_trig_dir_);

                scope_trig_v_.set_adjustment(Gtk::Adjustment::create(3.16, 0.0, 5.0, 0.01, 0.1));
                scope_trig_v_.set_digits(2);
                scope_trig_v_.set_width_chars(5);
                scope_trig_v_.set_tooltip_text(
                    "Threshold in volts, absolute. 0 disarms the trigger and "
                    "the capture opens its window as soon as it is asked to. "
                    "The usable range is the channel's own: these inputs sit "
                    "on \u00b15 V DC, one 8-bit code being 39.37 mV, so a "
                    "threshold inside the rail's own dither is crossed "
                    "constantly and leaves the duration doing all the work.");
                scope_trig_row_->append(scope_trig_v_);
                auto* vu = Gtk::make_managed<Gtk::Label>("V");
                vu->add_css_class("dim-label");
                scope_trig_row_->append(*vu);

                auto* fl = Gtk::make_managed<Gtk::Label>("for >");
                fl->add_css_class("dim-label");
                scope_trig_row_->append(*fl);

                scope_trig_us_.set_adjustment(Gtk::Adjustment::create(10, 0, 100000, 1, 10));
                scope_trig_us_.set_digits(0);
                scope_trig_us_.set_width_chars(6);
                scope_trig_us_.set_tooltip_text(
                    "How long the signal must stay past the threshold, in "
                    "microseconds, before the scope triggers. 0 means a plain "
                    "edge with no qualifier. The instrument counts SAMPLES, so "
                    "what it is actually given depends on the timebase; the "
                    "completion note in the log reports both.");
                scope_trig_row_->append(scope_trig_us_);
                auto* uu = Gtk::make_managed<Gtk::Label>("\u00b5s");
                uu->add_css_class("dim-label");
                scope_trig_row_->append(*uu);

                // One handler for all three. `scope_trig_sync_` is what keeps
                // seeding from emitting: set_scope_trigger() drives the
                // widgets, and without the guard that would send the config's
                // own values straight back at the probe as if the user had
                // typed them.
                auto emit = [this] {
                    if (scope_trig_sync_) return;
                    sig_scope_trigger_.emit(
                        scope_trig_ch_.get_active_row_number() == 1 ? 1 : 0,
                        scope_trig_v_.get_value(), scope_trig_below_,
                        scope_trig_us_.get_value());
                };
                conns_.push_back(scope_trig_ch_.signal_changed().connect(emit));
                conns_.push_back(scope_trig_v_.signal_value_changed().connect(emit));
                conns_.push_back(scope_trig_us_.signal_value_changed().connect(emit));
                scope_trig_row_->set_visible(false);
                box->append(*scope_trig_row_);
            }
        }

        // Fan: a duty control rather than a display switch. Its traces sit on
        // the Airflow graph and are always drawn.
        {
            fan_row_ = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 12);
            auto* lbl = Gtk::make_managed<Gtk::Label>("Fan");
            lbl->set_xalign(0.0);
            lbl->set_width_chars(12);
            fan_row_->append(*lbl);
            fan_duty_.set_adjustment(Gtk::Adjustment::create(0, 0, 100, 5, 10));
            fan_duty_.set_numeric(true);
            fan_duty_.set_tooltip_text(
                "PWM duty of the fan on the RA6M5 probe board (EMC2101), in "
                "percent. Applied as soon as it changes, and logged. The board "
                "keeps it after the app exits — set 0 to stop the fan.");
            fan_row_->append(fan_duty_);
            auto* unit = Gtk::make_managed<Gtk::Label>("% duty");
            unit->add_css_class("dim-label");
            fan_row_->append(*unit);
            fan_row_->set_visible(false);
            conns_.push_back(fan_duty_.signal_value_changed().connect([this] {
                if (fan_syncing_) return;
                fan_synced_ = true;   // a user change ends the readback sync
                sig_fan_duty_.emit(fan_duty_.get_value());
            }));
            box->append(*fan_row_);
        }

        // The board's own thermal control loop (firmware >= 0.5.0). A second
        // row rather than more widgets on the first, because this is a
        // different kind of thing: the duty spin says what the fan does, these
        // say what decides it.
        {
            fan_ctl_row_ = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 12);
            auto* lbl = Gtk::make_managed<Gtk::Label>("Fan control");
            lbl->set_xalign(0.0);
            lbl->set_width_chars(12);
            lbl->set_valign(Gtk::Align::START);
            fan_ctl_row_->append(*lbl);

            auto* stack = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 6);
            auto* top = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 8);
            fan_ctl_mode_.set_label("Enabled");
            fan_ctl_mode_.set_active(false);
            fan_ctl_mode_.set_tooltip_text(
                "Closed-loop fan control running ON THE RA6M5, not here — so it "
                "keeps cooling the card if this app exits or the USB link "
                "drops.\n\n"
                "It always regulates the ESTIMATED ON-DIE temperature: the real "
                "one is only visible over PCIe, so the board forms it as the "
                "heatsink thermocouple plus R_int × card watts (1.709 °C/W "
                "measured for the Hailo-8).\n\n"
                "Unticked: the duty above is yours.");
            top->append(fan_ctl_mode_);

            // Each group gets a leading label. Without one the row was four
            // bare widgets whose meaning had to be inferred from their values
            // ("Real" of what? 95 of what?), which is exactly the thing the
            // rest of this panel labels its way out of.
            auto* tcl = Gtk::make_managed<Gtk::Label>("Thermocouple");
            tcl->set_valign(Gtk::Align::CENTER);
            top->append(*tcl);

            // ONE selector for the one signal the loop needs. This was two
            // check buttons until 0.7.0, which offered four combinations for
            // three meanings; the fourth was "use the probe and refuse to fall
            // back", which nobody would ask for. The board now degrades `real`
            // to the model and then to open loop on its own.
            fan_ctl_tc_.append("off", "Off");
            fan_ctl_tc_.append("real", "Real");
            fan_ctl_tc_.append("model", "Model");
            fan_ctl_tc_.set_active_id("real");
            fan_ctl_tc_.set_tooltip_text(
                "Where the loop's one temperature comes from.\n\n"
                "Real — the physical heatsink thermocouple. The loop is closed "
                "and a PI trims the feedforward. Falls back to the model, and "
                "then to open loop, if the probe is lost.\n\n"
                "Model — a fitted estimate of that same reading, used "
                "deliberately even with a probe fitted. Refused when the "
                "board's firmware carries no model.\n\n"
                "Off — no temperature at all. The loop runs OPEN: duty comes "
                "from inverting the measured fan curve for the load, with no "
                "feedback, so model error goes straight into the die.");
            top->append(fan_ctl_tc_);

            auto* tgl = Gtk::make_managed<Gtk::Label>("Set temp");
            tgl->set_valign(Gtk::Align::CENTER);
            top->append(*tgl);

            fan_ctl_auto_.set_label("Auto");
            fan_ctl_auto_.set_active(true);
            fan_ctl_auto_.set_tooltip_text(
                "Let the board use its own measured setpoint — 95 °C die for "
                "the Hailo-8, the temperature that gave 0.00 % throttling over "
                "13 247 samples.\n\n"
                "Untick to name a number instead. The distinction is recorded, "
                "because \"the card's bound\" and \"95 degrees\" stop being the "
                "same thing the moment another card is in the slot.");
            top->append(fan_ctl_auto_);

            fan_ctl_target_.set_adjustment(Gtk::Adjustment::create(95, 20, 120, 1, 5));
            fan_ctl_target_.set_numeric(true);
            fan_ctl_target_.set_tooltip_text(
                "Setpoint in °C, as an estimated on-die temperature.");
            top->append(fan_ctl_target_);
            auto* unit = Gtk::make_managed<Gtk::Label>("°C");
            unit->add_css_class("dim-label");
            top->append(*unit);
            stack->append(*top);

            fan_ctl_status_.set_xalign(0.0);
            fan_ctl_status_.add_css_class("dim-label");
            fan_ctl_status_.set_wrap(true);
            stack->append(fan_ctl_status_);
            fan_ctl_row_->append(*stack);
            fan_ctl_row_->set_visible(false);

            // The board takes the whole configuration in one go, so every widget
            // leads to one emission. There is no per-mode default to install
            // any more — with one mode there is nothing to switch between, and
            // the setpoint's own default moved into the Auto box.
            auto push = [this] {
                if (fan_ctl_syncing_) return;
                emit_fan_control();
            };
            conns_.push_back(fan_ctl_mode_.signal_toggled().connect(push));

            conns_.push_back(fan_ctl_tc_.signal_changed().connect(push));
            conns_.push_back(fan_ctl_auto_.signal_toggled().connect(push));
            conns_.push_back(fan_ctl_target_.signal_value_changed().connect(push));
            box->append(*fan_ctl_row_);
        }

        append_section("Telemetry", *box, /*expanded=*/false);
    }

    // ---- run ----
    run_button_.add_css_class("suggested-action");
    run_button_.signal_clicked().connect([this] { sig_start_stop_.emit(); });
    append(run_button_);

    status_.set_xalign(0.0);
    status_.set_wrap(true);
    status_.add_css_class("dim-label");
    append(status_);

    select_first_runnable();
    refresh_accel_sensitivity();
    // Axelera starts in Sync, so its depth spin must start greyed and its
    // double-buffering radios live. Nothing else has toggled yet.
    refresh_depth_sensitivity();
    // Same rule for the fan row, and it was missing until 2026-11-23: the
    // sensitivity pass lived inside emit_fan_control(), which only ever runs
    // from a widget signal or from automation, so the row started FULLY LIVE
    // and corrected itself only once something was touched. A screenshot caught
    // it -- the target spin was editable with the mode Off and Auto ticked, and
    // the NN box was tickable with no model on the board.
    refresh_fan_ctl_sensitivity();
}

// Sever every widget-signal connection while all the widgets are still alive.
// The destructor body runs before any member is destroyed, which is the only
// window in which this is safe.
ControlPanel::~ControlPanel() {
    for (auto& c : conns_) c.disconnect();
    conns_.clear();
}

void ControlPanel::populate(Gtk::ListBox& list,
                            const std::vector<BenchSubject>& subjects) {
    list.set_selection_mode(Gtk::SelectionMode::SINGLE);
    for (const auto& s : subjects) {
        auto* row = Gtk::make_managed<SubjectRow>(s);
        rows_.push_back(row);
        list.append(*row);
    }
    if (subjects.empty()) {
        auto* note = Gtk::make_managed<Gtk::Label>(
            "Nothing in the catalog.\nCheck config/models.conf — it is what "
            "populates these lists.");
        note->set_wrap(true);
        note->set_margin(12);
        note->add_css_class("dim-label");
        auto* row = Gtk::make_managed<Gtk::ListBoxRow>();
        row->set_child(*note);
        row->set_selectable(false);
        list.append(*row);
    }
}

void ControlPanel::apply_automation_settings(const AutomationSettings& in) {
    // Snapshot the panel once, the first time automation touches it, and apply
    // every step as baseline + plan rather than as a delta on whatever the
    // previous step left behind.
    //
    // Without this, per-step settings leak forward: a step saying
    // `accelerators = hailo deepx` unticked the other two, and the *next* step
    // — which said nothing about accelerators, so nothing re-ticked them — ran
    // on those two as well. Observed 2026-08-08: step 3 asked for
    // `axelera.cores=1` and Axelera never ran at all, because step 2 had
    // switched it off. A knob a step does not mention must mean "the value it
    // had before automation started", not "whatever the last step set".
    if (!auto_baseline_valid_) {
        for (int i = 0; i < kAccelCount; ++i) {
            const Accel a = accel_at(i);
            AccelSettings& b = auto_baseline_.accel[i];
            b.enabled = accel_wanted_[i] ? 1 : 0;
            if (accel_has_both_api_modes(a) && api_sync_[i])
                b.api = api_sync_[i]->get_active() ? 0 : 1;
            if (depth_spin_[i])          // raw, not depth(a): that reports 1 in Sync
                b.depth = static_cast<int>(depth_spin_[i]->get_value());
            if (a == Accel::Axelera) {
                // The radio still travels as BenchItem::depth, so the engine and
                // the runner are unchanged: bench_axelera.cpp already clamps to
                // 1-2 and turns depth > 1 into ";double_buffer=1".
                b.depth = axelera_double_buffer() ? 2 : 1;
                b.cores = static_cast<int>(axelera_cores_.get_value());
            }
            if (a == Accel::MemryX && memryx_freq_mhz() > 0)
                b.freq_mhz = memryx_freq_mhz();
            if (a == Accel::Qualcomm) {
                b.nsps = static_cast<int>(qualcomm_nsps_.get_value());
                b.perf = qualcomm_perf_mode();
                const int row = qualcomm_backend_.get_active_row_number();
                b.backend = row == 1 ? "gpu" : row == 2 ? "cpu" : "htp";
            }
        }
        // The cap is panel-wide, not per card, so it is snapshotted here
        // rather than in the loop above. 0 is "max speed", which is what the
        // Max check being ticked means.
        auto_baseline_.fps = target_fps();
        auto_baseline_valid_ = true;
    }

    AutomationSettings s = auto_baseline_;
    s.overlay(in);

    // Drives the WIDGETS like every other setting, so the panel keeps showing
    // what is actually running and target_fps() stays the single place the cap
    // is read from.
    if (s.fps != AutomationSettings::kFpsUnset) {
        if (s.fps <= 0.0) {
            max_speed_.set_active(true);
        } else {
            max_speed_.set_active(false);
            fps_spin_.set_value(s.fps);   // clamps to the adjustment
        }
    }

    for (int i = 0; i < kAccelCount; ++i) {
        const Accel a = accel_at(i);
        const AccelSettings& cfg = s.accel[i];

        // Enable/disable goes through accel_wanted_, the same intent store the
        // checkboxes use, so a card the plan enables comes back on by itself
        // when a later step actually has a build for it.
        if (cfg.enabled != AccelSettings::kUnset)
            accel_wanted_[i] = (cfg.enabled != 0);

        if (cfg.api != AccelSettings::kUnset && accel_has_both_api_modes(a) &&
            api_sync_[i] && api_async_[i]) {
            (cfg.api == 0 ? api_sync_[i] : api_async_[i])->set_active(true);
        }
        if (cfg.depth != AccelSettings::kUnset && depth_spin_[i]) {
            // set_value clamps to the adjustment, so an over-large request lands
            // on that card's real ceiling rather than being refused.
            depth_spin_[i]->set_value(cfg.depth);
        }
        if (cfg.depth != AccelSettings::kUnset && a == Accel::Axelera) {
            // `axelera.depth` keeps working for plans already written against
            // it: anything > 1 is double buffering on, 1 is off. `axelera.dbuf`
            // says the same thing in the control's own words.
            (cfg.depth > 1 ? axelera_dbuf_on_ : axelera_dbuf_off_).set_active(true);
        }
        if (cfg.cores != AccelSettings::kUnset && a == Accel::Axelera)
            axelera_cores_.set_value(cfg.cores);
        if (cfg.freq_mhz != AccelSettings::kUnset && a == Accel::MemryX)
            memryx_freq_.set_active_text(std::to_string(cfg.freq_mhz));
        if (cfg.nsps != AccelSettings::kUnset && a == Accel::Qualcomm)
            qualcomm_nsps_.set_value(cfg.nsps);
        if (!cfg.perf.empty() && a == Accel::Qualcomm)
            qualcomm_perf_.set_active_text(cfg.perf);
        if (!cfg.backend.empty() && a == Accel::Qualcomm) {
            qualcomm_backend_.set_active(cfg.backend == "gpu" ? 1
                                       : cfg.backend == "cpu" ? 2
                                                              : 0);
        }
    }
    // Re-derive the checkboxes from the new intent, which also re-applies the
    // "no build for this card" greying.
    refresh_accel_sensitivity();
    refresh_depth_sensitivity();
}

// Select the row whose subject has this catalog id.
//
// Insensitive rows are refused rather than selected: those are subjects no
// compiled-in card has an artifact for, and starting one would run nothing for
// a whole benchmark duration. The caller reports the skip.
bool ControlPanel::select_subject_by_id(const std::string& id, bool is_pipeline) {
    Gtk::ListBox& list = is_pipeline ? pipeline_list_ : model_list_;
    for (int i = 0;; ++i) {
        auto* row = dynamic_cast<SubjectRow*>(list.get_row_at_index(i));
        if (!row) break;
        if (!row->subject || row->subject->id != id) continue;
        if (!row->get_sensitive()) return false;
        notebook_.set_current_page(is_pipeline ? 1 : 0);
        list.select_row(*row);
        return true;
    }
    return false;
}

const BenchSubject* ControlPanel::current_subject() const {
    const Gtk::ListBox& list =
        notebook_.get_current_page() == 1 ? pipeline_list_ : model_list_;
    const auto* row =
        dynamic_cast<const SubjectRow*>(list.get_selected_row());
    return row ? row->subject : nullptr;
}

void ControlPanel::refresh_availability() {
    for (auto* r : rows_) r->refresh();
    if (!current_subject()) select_first_runnable();
    refresh_accel_sensitivity();
}

// Pick the first row that at least one card can actually run, so a partly
// downloaded models tree still opens on something usable.
void ControlPanel::select_first_runnable() {
    for (Gtk::ListBox* list : {&model_list_, &pipeline_list_}) {
        for (int i = 0;; ++i) {
            auto* row = dynamic_cast<SubjectRow*>(list->get_row_at_index(i));
            if (!row) break;
            if (!row->get_sensitive()) continue;
            list->select_row(*row);
            notebook_.set_current_page(list == &pipeline_list_ ? 1 : 0);
            return;
        }
    }
}

// Why End-to-End is not on offer for this subject. Returns "" when it is.
// One place, because the tooltip, the status line and MainWindow's refusal
// message must not be able to disagree about the reason.
std::string ControlPanel::e2e_model_reason(const BenchSubject* s) {
    if (!s || s->has_image_input()) return {};
    const std::string in = s->stage_input();
    const char* what = s->is_pipeline ? "pipeline's first stage" : "model";
    if (in.empty())
        return std::string("The catalog does not say what this ") + what +
               " takes as input - add `input = " +
               BenchSubject::kImageInput +
               "` to its section in config/models.conf if it takes an image";
    return std::string("This ") + what + " does not take an image (input = " +
           in + "). End-to-End captures a frame, letterboxes it and pushes it "
           "through the card, so there is nothing for it to do here";
}

void ControlPanel::refresh_accel_sensitivity() {
    const BenchSubject* s = current_subject();
    const bool e2e = mode_e2e_.get_active();
    const std::string model_reason = e2e ? e2e_model_reason(s) : std::string();
    const bool subject_e2e = model_reason.empty();
    syncing_accels_ = true;
    for (int i = 0; i < kAccelCount; ++i) {
        const Accel a = accel_at(i);
        // A hidden card has no widget, so every checkbox reaching here belongs
        // to a card this build can drive — the old "SDK not found" tooltip case
        // is gone with it, and greying now means only "no artifact".
        if (!accel_check_[i]) continue;
        const bool has_model = s && s->runnable(a);
        // End-to-End greys the cards that have no such path, for the same
        // reason accel_present() hides a card that is not fitted: offering a
        // configuration that is certain to fail is worse than not offering it.
        // It is a SECOND meaning for greying -- the tooltip says which, and the
        // alternative was a run that failed one card after loading the others.
        //
        // TWO TESTS, AND THE MODEL'S IS THE ONE THAT WAS MISSING. Until
        // 2026-12-24 this asked about the CARD only, so a classifier left
        // every capable card ticked: the run started, each runner's own
        // supports_e2e() refused at load, and all of them sat at 0 fps for
        // the whole run. The card test cannot catch that -- it knows nothing
        // about the model -- which is what `input =` in models.conf is for.
        //
        // AND THE MODEL TEST WAS THEN TOO STRICT FOR A DAY: it asked for a
        // decodable HEAD, which refused eleven of the twelve rows and all five
        // pipelines, including the two that had been running and drawing boxes
        // the day before. It asks about the INPUT now; the head only decides
        // whether boxes appear.
        const bool card_e2e = accel_has_e2e(a);
        // One test for the MODE, one for the CARD. Neither asks about boxes
        // any more -- see BenchSubject::has_image_input().
        const bool ok = has_model && (!e2e || (card_e2e && subject_e2e));
        accel_check_[i]->set_sensitive(ok && !running_);
        accel_check_[i]->set_active(ok && accel_wanted_[i]);
        if (e2e && !subject_e2e) {
            // The model's reason, not the card's: it is the same on every
            // card, so naming the card here would read as a card fault.
            accel_check_[i]->set_tooltip_text(model_reason);
        } else if (e2e && !card_e2e) {
            accel_check_[i]->set_tooltip_text(
                "No End-to-End path on this card yet - nothing letterboxes a "
                "frame into its input buffer (see accel_has_e2e() in "
                "bench_runners.cpp)");
        } else if (!has_model) {
            const bool pending = s && s->configured(a);
            accel_check_[i]->set_tooltip_text(
                !s ? "Select a model first"
                   : pending ? "Model not downloaded yet"
                             : "No build configured for this card");
        } else {
            accel_check_[i]->set_tooltip_text("");
        }
    }
    syncing_accels_ = false;

    // SAY IT WITHOUT A HOVER. A greyed checkbox with its reason hidden in a
    // tooltip is how the 2026-12-22 session came to press Start three times.
    // MainWindow's idle branch re-asserts the same string every tick, from
    // the same function, so the two cannot drift apart.
    if (const std::string st = e2e_block_status(); !st.empty()) set_status(st);
}

std::string ControlPanel::label_set() const {
    const BenchSubject* s = current_subject();
    return s ? s->labels : std::string();
}

std::string ControlPanel::e2e_block_status() const {
    if (!mode_e2e_.get_active()) return {};
    const BenchSubject* s = current_subject();
    const std::string why = e2e_model_reason(s);
    if (!s || why.empty()) return {};
    return "<b>" + Glib::Markup::escape_text(s->name) +
           "</b> cannot run End-to-End. " + Glib::Markup::escape_text(why) + ".";
}

std::vector<BenchItem> ControlPanel::selection() const {
    std::vector<BenchItem> out;
    const BenchSubject* s = current_subject();
    if (!s) return out;
    for (int i = 0; i < kAccelCount; ++i) {
        const Accel a = accel_at(i);
        if (!accel_check_[i] || !accel_check_[i]->get_active()) continue;
        if (!accel_present(a) || !s->runnable(a)) continue;
        BenchItem it;
        it.label = s->name;
        it.accel = a;
        it.members = s->members[i];
        // Per run, not per card: there is one input source, so every item gets
        // the same pair and the log can report them as run-wide columns.
        it.mode = bench_mode();
        // A cascade in End-to-End runs stage 0 and nothing else, so say so in
        // the CSV rather than letting the row's name imply the whole chain.
        it.e2e_stage0 = it.mode == BenchMode::EndToEnd && s->is_pipeline;
        it.task = s->stage_task();
        it.source = bench_source();
        if (a == Accel::MemryX) it.freq_mhz = memryx_freq_mhz();
        it.depth = depth(a);
        // END-TO-END IS SYNCHRONOUS BY DEFINITION, on every card. The
        // detections drawn over a frame have to be that frame's -- an async
        // queue decouples the result from the input, and an overlay on the
        // wrong frame is worse than a slower one. Forced here, at the one
        // place a BenchItem is built, so the status line, the CSV and the
        // runner all agree about what ran; the API radios grey to show why.
        it.api_mode = it.mode == BenchMode::EndToEnd ? ApiMode::Sync : api_mode(a);
        if (a == Accel::Axelera) it.cores = axelera_cores();
        if (a == Accel::Qualcomm) {
            it.nsps = qualcomm_nsps();
            it.perf_mode = qualcomm_perf_mode();
            it.qnn_backend = qualcomm_backend();
        }
        out.push_back(std::move(it));
    }
    // Stagger: the k-th card in `out` (already in Accel order, enabled cards
    // only) waits k x the delay, so the first still starts at once.
    if (const double d = stagger_seconds(); d > 0.0) {
        for (size_t k = 0; k < out.size(); ++k)
            out[k].start_delay_s = static_cast<double>(k) * d;
    }
    return out;
}

BenchMode ControlPanel::bench_mode() const {
    return mode_e2e_.get_active() ? BenchMode::EndToEnd : BenchMode::ModelOnly;
}

SourceSpec ControlPanel::bench_source() const {
    SourceSpec spec;
    if (src_cam_.get_active()) {
        spec.kind = SourceKind::Camera;
        const int row = camera_combo_.get_active_row_number();
        if (row >= 0 && static_cast<size_t>(row) < cameras_.size())
            spec.camera_bus = cameras_[row].bus_info;
    } else if (src_file_.get_active()) {
        spec.kind = SourceKind::File;
        spec.file = file_entry_.get_text();
    } else {
        spec.kind = SourceKind::Synthetic;
    }
    return spec;
}

void ControlPanel::refresh_cameras() {
    // Keep the current choice across a re-scan by bus_info, not by row index:
    // unplugging one camera renumbers every row below it.
    std::string want;
    const int row = camera_combo_.get_active_row_number();
    if (row >= 0 && static_cast<size_t>(row) < cameras_.size())
        want = cameras_[row].bus_info;

    cameras_ = enumerate_cameras();
    camera_combo_.remove_all();
    int pick = -1;
    for (size_t i = 0; i < cameras_.size(); ++i) {
        // card (bus_info) -- the bus path is shown because two identical
        // cameras are indistinguishable by name, and it is the id that is
        // actually stored.
        camera_combo_.append(cameras_[i].label());
        if (!want.empty() && cameras_[i].bus_info == want) pick = static_cast<int>(i);
    }
    if (!cameras_.empty()) camera_combo_.set_active(pick >= 0 ? pick : 0);
}

bool ControlPanel::stream_per_card() const { return stream_split_.get_active(); }

void ControlPanel::refresh_source_sensitivity() {
    // Model-only draws nothing, so the choice between one window and several
    // has no meaning there -- greyed rather than hidden, so the control does
    // not appear and disappear as the mode is toggled. Locked during a run
    // for the same reason the mode radios are: the windows are opened at
    // Start and changing this mid-run would leave the run's own view behind.
    stream_split_.set_sensitive(!running_ && mode_e2e_.get_active());

    const bool cam = src_cam_.get_active();
    const bool file = src_file_.get_active();
    const bool have_cam = !cameras_.empty();

    camera_combo_.set_sensitive(!running_ && cam && have_cam);
    camera_refresh_.set_sensitive(!running_);
    file_entry_.set_sensitive(!running_ && file);

    // Greyed WITH ITS REASON, the rule the Accelerators rows follow: an empty
    // combo that merely does not respond is indistinguishable from a broken
    // one. The Camera radio itself stays live so the reason is reachable.
    if (!have_cam) {
        camera_combo_.set_tooltip_text(
            "No USB camera found. Plug one in and press Refresh.");
        src_cam_.set_tooltip_text(
            "No USB camera found - press Refresh after plugging one in.");
    } else {
        camera_combo_.set_tooltip_text("Shared by every card in the run.");
        src_cam_.set_tooltip_text(
            "A USB camera, shared by every card in the run. Frames are dropped "
            "rather than queued, so a card slower than the camera skips.");
    }
}

double ControlPanel::target_fps() const {
    return max_speed_.get_active() ? 0.0 : fps_spin_.get_value();
}

double ControlPanel::stagger_seconds() const {
    return stagger_enabled_.get_active() ? stagger_spin_.get_value() : 0.0;
}

ApiMode ControlPanel::api_mode(Accel a) const {
    const int i = accel_index(a);
    // A card with only one mode always reports it, whatever the caller asked.
    if (!accel_has_both_api_modes(a))
        return api_mode_is_native(a, ApiMode::Sync) ? ApiMode::Sync : ApiMode::Async;
    if (i >= 0 && i < kAccelCount && api_sync_[i] && api_sync_[i]->get_active())
        return ApiMode::Sync;
    return ApiMode::Async;
}

// Depth is meaningless on a card running Sync (one frame by definition), so
// each card's spin button follows its own API radio.
void ControlPanel::refresh_depth_sensitivity() {
    // The API radios go dead in End-to-End: it runs Sync on every card (see
    // selection()), so leaving them live would let the panel claim a mode the
    // run will not use.
    const bool e2e = mode_e2e_.get_active();
    for (int i = 0; i < kAccelCount; ++i) {
        const char* why = e2e
            ? "End-to-End runs synchronously on every card - the detections "
              "drawn on a frame have to be that frame's."
            : "";
        if (api_sync_[i]) {
            api_sync_[i]->set_sensitive(!running_ && !e2e);
            api_sync_[i]->set_tooltip_text(why);
        }
        if (api_async_[i]) {
            api_async_[i]->set_sensitive(!running_ && !e2e);
            api_async_[i]->set_tooltip_text(why);
        }
    }

    // Axelera's control is a radio pair, not a spin, and it has no API-mode
    // radios to follow -- libaxruntime has no async path -- so it is live
    // whenever a run is not in progress.
    if (accel_present(Accel::Axelera)) {
        // Double buffering belongs to the Sync path only — async submission
        // replaces it rather than stacking on it.
        const bool sync = api_mode(Accel::Axelera) == ApiMode::Sync;
        axelera_dbuf_on_.set_sensitive(!running_ && sync);
        axelera_dbuf_off_.set_sensitive(!running_ && sync);
    }
    for (int i = 0; i < kAccelCount; ++i) {
        if (!depth_spin_[i]) continue;
        const Accel a = accel_at(i);
        // Live unless this card is running Sync with a real choice of modes.
        const bool meaningful =
            !accel_has_both_api_modes(a) || api_mode(a) == ApiMode::Async;
        depth_spin_[i]->set_sensitive(!running_ && meaningful);
    }
}

void ControlPanel::set_pmd2_measurements(const std::vector<std::string>& total,
                                         const std::vector<std::string>& groups,
                                         const std::vector<std::string>& rails) {
    if (!pmd2_grid_) return;
    if (total.empty() && groups.empty() && rails.empty()) return;
    // Same wrap rule as the graph legends: past ~5 the row runs wider than the
    // panel. kMaxPmd2PerRow is local because ControlPanel has no business
    // knowing MainWindow's legend constant, but the number is chosen to match.
    constexpr int kMaxPmd2PerRow = 5;

    auto add = [&](const std::string& n, int col, int row) {
        auto* b = Gtk::make_managed<Gtk::CheckButton>(n);
        b->set_active(true);
        b->set_tooltip_text(
            "Draw the PMD2's " + n + " on the System graphs — its watts, volts "
            "and amps together. Unticking hides those traces, including the "
            "history already on screen, and drops them from the axis. It is "
            "always measured and always logged either way.");
        pmd2_grid_->attach(*b, col, row, 1, 1);
        pmd2_boxes_[n] = b;
        conns_.push_back(
            b->signal_toggled().connect([this] { sig_graph_filter_.emit(); }));
    };

    // Row 0: the master switch, alone — it governs everything below it, and a
    // reading on the same line would look like one more peer of the rails.
    int row = 0, col = 0;
    pmd2_enable_.set_active(true);
    pmd2_enable_.set_tooltip_text(
        "Draw the PMD2 at all. Unticking takes every one of its traces off the "
        "System graphs in one go and greys the boxes below — which keep their "
        "state, so a chosen subset comes back when you tick this again. The "
        "meter is read and logged regardless.");
    pmd2_grid_->attach(pmd2_enable_, col, row, 1, 1);
    conns_.push_back(pmd2_enable_.signal_toggled().connect([this] {
        const bool on = pmd2_enable_.get_active();
        for (auto& kv : pmd2_boxes_) kv.second->set_sensitive(on);
        sig_graph_filter_.emit();
    }));
    // Row 1: the board total and the group subtotals — the summary tier, read
    // as TOTAL and the three groups it splits into.
    if (!total.empty() || !groups.empty()) {
        ++row;
        col = 0;
        for (const auto& n : total) add(n, col++, row);
        for (const auto& n : groups) add(n, col++, row);
    }

    // Rows 2+: the individual rails, wrapped.
    if (!rails.empty()) {
        ++row;
        col = 0;
        for (const auto& n : rails) {
            if (col == kMaxPmd2PerRow) { col = 0; ++row; }
            add(n, col++, row);
        }
    }
    pmd2_row_->set_visible(true);
}
void ControlPanel::set_ina228_present(bool present) {
    if (ina228_row_) ina228_row_->set_visible(present);
}
void ControlPanel::set_powerz_present(bool present) {
    if (powerz_row_) powerz_row_->set_visible(present);
}
void ControlPanel::set_scope_present(bool present) {
    if (scope_row_) scope_row_->set_visible(present);
    if (scope_trig_row_) scope_trig_row_->set_visible(present);
}

// Seeded from the config at startup, and NOT emitting while it does -- see
// the `scope_trig_sync_` note on the handler. The same rule the Fan row
// follows for the board's reported duty: a control that overwrote the
// hardware with its own default the moment the app opened would be worse
// than no control.
void ControlPanel::set_scope_trigger(int ch, double volts, bool below, double us) {
    scope_trig_sync_ = true;
    scope_trig_below_ = below;
    scope_trig_ch_.set_active(ch == 1 ? 1 : 0);
    scope_trig_v_.set_value(volts);
    scope_trig_us_.set_value(us);
    // The word says which SHAPE is armed, not just which sense: with no
    // dwell there is no qualifier and the trigger is a plain edge, so
    // calling it `below` would claim a trigger the instrument did not get.
    scope_trig_dir_.set_text(us > 0.0 ? (below ? "below" : "above")
                                      : (below ? "falling" : "rising"));
    scope_trig_sync_ = false;
}

void ControlPanel::set_scope_status(const std::string& text) {
    scope_status_.set_text(text);
}

void ControlPanel::set_fan_present(bool present) {
    if (fan_row_) fan_row_->set_visible(present);
}
void ControlPanel::set_fan_duty(double pct) {
    if (std::isnan(pct)) return;
    fan_synced_ = true;          // the plan owns it now; stop taking readbacks
    // SUPPRESS the widget's handler and emit once, explicitly, so the send does
    // not depend on the VALUE having changed.
    //
    // This used to rely on signal_value_changed, on the argument that
    // set_value() is idempotent so an unchanged duty "costs nothing and sends
    // nothing". That is true of the widget and false of the hardware: the two
    // disagree whenever something else moved the board's duty — the control
    // loop does exactly that, and the firmware keeps its duty across host
    // disconnects. The spin's adjustment starts at 0, so `fan.idle = 0` set the
    // widget to a value it already held, fired nothing, and left the board at
    // whatever the loop had last commanded. Observed 2026-11-23: the opening
    // fan-off baseline silently did not happen, with "fan -> 0.0 %" in the log
    // to say it had. An automation path must ASSERT the duty, not diff it.
    fan_syncing_ = true;
    fan_duty_.set_value(pct);
    fan_syncing_ = false;
    // The adjustment clamps to 0..100, so emit what the widget settled on
    // rather than what was asked for — same value the handler path sends.
    sig_fan_duty_.emit(fan_duty_.get_value());
}

void ControlPanel::set_fan_duty_readback(double pct) {
    if (fan_synced_ || std::isnan(pct)) return;
    fan_synced_ = true;
    fan_syncing_ = true;
    fan_duty_.set_value(pct);
    fan_syncing_ = false;
}

void ControlPanel::set_fan_loop_present(bool present) {
    if (fan_ctl_row_) fan_ctl_row_->set_visible(present);
}

// `apply_fan_mode_defaults()` is GONE, and the bug it fixed cannot recur.
// Smart mode carried its own 95 °C setpoint, and selecting it did not put that
// in the widgets: emit_fan_control() then read the target spin and the greyed
// but still-populated input combo and sent those instead, so a real session ran
// "Smart" on the heatsink at 65 °C with nothing on screen to say so. Greying a
// widget stops the user changing it; it does not stop the code reading it.
//
// With one mode there is no per-mode default to install, and the setpoint's own
// default moved into the Auto box — which is a widget the user can see, rather
// than a value the code substitutes behind one.

// Widget state only. No emission -- see the header for why that separation
// has to exist.
void ControlPanel::refresh_fan_ctl_sensitivity() {
    if (!fan_ctl_row_) return;
    const bool on = fan_ctl_mode_.get_active();
    const bool use_auto = fan_ctl_auto_.get_active();
    // The duty spin is the user's only while nothing else is driving the fan.
    // The firmware refuses `fan <pct>` with the loop on, so a live spin would
    // be a control that silently does nothing.
    fan_duty_.set_sensitive(!on);
    fan_ctl_tc_.set_sensitive(on);
    fan_ctl_auto_.set_sensitive(on);
    fan_ctl_target_.set_sensitive(on && !use_auto);
}

void ControlPanel::emit_fan_control() {
    refresh_fan_ctl_sensitivity();
    const bool on = fan_ctl_mode_.get_active();
    const auto mode = on ? FanMode::On : FanMode::Off;
    const bool use_auto = fan_ctl_auto_.get_active();
    // NaN is how "auto" reaches the board: it names its own measured bound
    // rather than this host asserting a number for a card it cannot identify.
    const double target = use_auto ? std::numeric_limits<double>::quiet_NaN()
                                   : fan_ctl_target_.get_value();
    const std::string id = fan_ctl_tc_.get_active_id();
    const FanTc tc = id == "model" ? FanTc::Model
                     : id == "off" ? FanTc::Off
                                   : FanTc::Real;
    sig_fan_ctl_.emit(mode, tc, target);
}

// Automation's path in. Everything happens under the sync guard so the widget
// changes produce exactly one emission at the end, rather than several partial
// configurations on the wire.
void ControlPanel::set_fan_control(FanMode m, FanTc tc, double target) {
    fan_ctl_syncing_ = true;
    fan_ctl_mode_.set_active(m == FanMode::On);
    fan_ctl_tc_.set_active_id(tc == FanTc::Model   ? "model"
                              : tc == FanTc::Off ? "off"
                                                 : "real");
    fan_ctl_auto_.set_active(std::isnan(target));
    if (!std::isnan(target)) fan_ctl_target_.set_value(target);
    fan_ctl_syncing_ = false;
    emit_fan_control();
}

// What the board says it is doing. Read-only: this must never write back, or
// the panel and the board would chase each other once a tick.
void ControlPanel::set_fan_loop_status(const FanControlStatus& s) {
    if (!fan_ctl_row_) return;
    if (!s.present) {
        fan_ctl_status_.set_text("board not reporting");
        return;
    }
    // Whether the board has a model is the board's to say, not ours. 0.6.0
    // inferred it from `nn || state == 6`, which was exactly backwards: with
    // the estimate requested and no model the firmware reported nn = 0 and
    // state = 6, so that test declared a model present precisely when there was
    // none -- and state 6 never meant "a model exists" anyway, being equally
    // what a lost thermocouple looks like. The board publishes
    // `ctl.model_ready` since 0.7.0 and the host reads it instead of guessing.
    fan_ctl_model_available_ = s.model_ready;

    char b[256];
    if (s.mode == FanMode::Off) {
        std::snprintf(b, sizeof b, "off — the duty above is in force");
    } else if (s.state == 7) {
        std::snprintf(b, sizeof b,
                      "FAULT — sensor lost, fan forced to full (%.0f %%)",
                      std::isnan(s.duty) ? 100.0 : s.duty);
    } else if (s.src == FanSrc::None) {
        // Open loop: there is no measurement, so quoting an error would invent
        // one. The duty and what it was computed from is all there is to say.
        std::snprintf(b, sizeof b,
                      "%s — feedforward only, no temperature · target %.1f °C%s, "
                      "fan %.1f %%",
                      s.state_name(), s.target, s.target_auto ? " (auto)" : "",
                      s.duty);
    } else {
        std::snprintf(b, sizeof b,
                      "%s — die %.1f °C vs %.1f target%s (%s), fan %.1f %%",
                      s.state_name(), s.in, s.target,
                      s.target_auto ? " auto" : "", s.src_name(), s.duty);
    }
    fan_ctl_status_.set_text(b);
}

bool ControlPanel::pmd2_shown(const std::string& measurement) const {
    // Only ever asked about a PMD2 metric, so Enable can answer for all of
    // them. An unknown name stays visible — a measurement with no checkbox has
    // no bit to consult.
    if (!pmd2_enable_.get_active()) return false;
    const auto it = pmd2_boxes_.find(measurement);
    return it == pmd2_boxes_.end() ? true : it->second->get_active();
}

int ControlPanel::memryx_freq_mhz() const {
#if !MB_MEMRYX_CLOCK_SET
    return 0;   // control compiled out: always "leave the clock alone"
#else
    const std::string s = memryx_freq_.get_active_text();
    try { return std::stoi(s); } catch (...) { return 0; }  // 0 = leave alone
#endif
}

int ControlPanel::qualcomm_nsps() const {
    return static_cast<int>(qualcomm_nsps_.get_value());
}

std::string ControlPanel::qualcomm_perf_mode() const {
    const std::string s = qualcomm_perf_.get_active_text();
    // Empty would mean "leave the governor alone", which is never what the
    // combo is trying to say — fall back to the default it displays.
    return s.empty() ? "burst" : s;
}

std::string ControlPanel::qualcomm_backend() const {
    // The combo shows what the unit *is*; the runner needs the library name.
    switch (qualcomm_backend_.get_active_row_number()) {
        case 1: return "libQnnGpu.so";
        case 2: return "libQnnCpu.so";
        default: break;
    }
    return "libQnnHtp.so";
}

GraphArea::RangeMode ControlPanel::range_mode() const {
    if (range_fixed_.get_active()) return GraphArea::RangeMode::Fixed;
    if (range_dynamic_.get_active()) return GraphArea::RangeMode::Dynamic;
    return GraphArea::RangeMode::Max;
}

// The Accelerators section's Enabled switch drives the graphs as well as the
// run — there is no separate trace filter any more.
//
// It reads `accel_wanted_`, the user's INTENT, and deliberately not the
// checkbox's live state. refresh_accel_sensitivity() unticks a card whenever
// the selected model has no artifact for it, so reading the widget would blank
// four cards' temperature and power traces — and the history already on screen,
// since the filter is retroactive — merely because someone picked a
// Hailo-only model. A card with no build for this model is idle, not absent,
// and its telemetry is exactly what you would want to keep watching.
unsigned ControlPanel::graph_accel_mask() const {
    unsigned m = 0;
    for (int i = 0; i < kAccelCount; ++i) {
        // A card absent from the build has no row and must stay out of the
        // plots; accel_wanted_ is false for one, but test presence explicitly
        // so the two reasons cannot be confused.
        if (!accel_present(accel_at(i))) continue;
        if (accel_wanted_[i]) m |= 1u << i;
    }
    return m;
}

int ControlPanel::depth(Accel a) const {
    const int i = accel_index(a);
    // Axelera has no spin button: its control is the double-buffering radio,
    // which still reports as 1 or 2 so callers and the CSV read the same as
    // every other card.
    // Axelera has two buffering controls and the API mode picks which one is
    // the "depth": the async spin in Async, the double-buffer boolean in Sync
    // (still reported as 1 or 2 so the CSV reads like every other card).
    if (a == Accel::Axelera) {
        if (api_mode(a) == ApiMode::Async && depth_spin_[accel_index(a)])
            return static_cast<int>(depth_spin_[accel_index(a)]->get_value());
        return axelera_double_buffer() ? 2 : 1;
    }
    if (i < 0 || i >= kAccelCount || !depth_spin_[i]) return 1;
    // Sync means exactly one frame outstanding — that is what Sync *is* — so a
    // dual-mode card reports 1 regardless of where its spin button sits.
    if (accel_has_both_api_modes(a) && api_mode(a) == ApiMode::Sync) return 1;
    return static_cast<int>(depth_spin_[i]->get_value());
}

// The Metis's only buffering control. Kept separate from depth() because it is
// a boolean, not a count -- see the radios' comment in the header.
bool ControlPanel::axelera_double_buffer() const {
    return axelera_dbuf_on_.get_active();
}

int ControlPanel::axelera_cores() const {
    return static_cast<int>(axelera_cores_.get_value());
}

void ControlPanel::set_running(bool running) {
    running_ = running;
    run_button_.set_label(running ? "Stop benchmark" : "Start benchmark");
    run_button_.remove_css_class(running ? "suggested-action" : "destructive-action");
    run_button_.add_css_class(running ? "destructive-action" : "suggested-action");
    // Both flags gate the selection, and both paths must agree: set_running(false)
    // fires the instant Stop is pressed, while set_busy(true) only arrives on the
    // next 1 Hz tick — and set_busy early-returns when its flag is unchanged, so
    // an unconditional re-enable here would never be undone.
    notebook_.set_sensitive(!running && !busy_);
    // The per-card API radios are locked in refresh_depth_sensitivity(), below:
    // they follow BOTH `running_` and the Mode radios, and setting them here
    // too would mean two places deciding the same thing.
    max_speed_.set_sensitive(!running);
    fps_spin_.set_sensitive(!running && !max_speed_.get_active());
    stagger_enabled_.set_sensitive(!running);
    stagger_spin_.set_sensitive(!running && stagger_enabled_.get_active());
    memryx_freq_.set_sensitive(!running);
    axelera_cores_.set_sensitive(!running);
    qualcomm_nsps_.set_sensitive(!running);
    qualcomm_perf_.set_sensitive(!running);
    qualcomm_backend_.set_sensitive(!running);
    mode_model_.set_sensitive(!running);
    mode_e2e_.set_sensitive(!running);
    src_synth_.set_sensitive(!running);
    src_file_.set_sensitive(!running);
    src_cam_.set_sensitive(!running);
    refresh_source_sensitivity();
    refresh_depth_sensitivity();
    refresh_accel_sensitivity();
}

void ControlPanel::set_busy(bool busy) {
    if (busy_ == busy) return;
    busy_ = busy;
    run_button_.set_sensitive(!busy);
    // Lock the selection too, not just Start. A previous run's workers are still
    // draining, so an edit made now cannot be acted on until they are gone —
    // leaving the lists live invites a change the panel will not honour, and
    // makes a stall look like it was caused by the edit.
    notebook_.set_sensitive(!busy && !running_);
}

void ControlPanel::set_status(const std::string& text) {
    status_.set_markup(text);
}
