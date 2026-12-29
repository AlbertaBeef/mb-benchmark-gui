#include "MainWindow.h"

#include <ctime>

#include <glib.h>
#include <glibmm/main.h>
#include <glibmm/markup.h>
#include <gdkmm/display.h>
#include <gdkmm/texture.h>
#include <gtkmm/aboutdialog.h>
#include <gtkmm/box.h>
#include <gtkmm/button.h>
#include <gtkmm/cssprovider.h>
#include <gtkmm/drawingarea.h>
#include <gtkmm/grid.h>
#include <gtkmm/headerbar.h>
#include <gtkmm/label.h>
#include <gtkmm/paned.h>
#include <pangomm/layout.h>
#include <gtkmm/scrolledwindow.h>
#include <gtkmm/shortcut.h>
#include <gtkmm/shortcutaction.h>   // Gtk::CallbackAction lives here
#include <gtkmm/shortcutcontroller.h>
#include <gtkmm/shortcuttrigger.h>
#include <gtkmm/stylecontext.h>
#include <gtkmm/togglebutton.h>

#include <gdk/gdkkeysyms.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <cstdio>

#include "util.h"

namespace {

// "Let the board choose its own setpoint" travels as NaN, so the host never
// asserts a temperature for a card it cannot identify. See Control.h.
// One spelling of the three source values, so the live note and the automation
// note cannot drift apart. The board's own `ctl.tc` uses these same words.
const char* fan_tc_name(FanTc t) {
    return t == FanTc::Model ? "model" : t == FanTc::Off ? "off" : "real";
}
constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

// Legend cells drop the family suffix: on the Power graph every cell is watts,
// so "ATX12V POWER" says it twice and costs ~45 px of row width doing it.
// Each family has its own graph, so the suffix is redundant *by construction*
// and cannot make two cells ambiguous — within one graph the remaining names
// stay distinct (PMD2's syspower row trims to TOTAL · EPS · MB · ATX12V …).
//
// DISPLAY ONLY. The CSV keeps the full label: its columns share one namespace
// across all families, so `<bdf>_ATX12V` would be the same column for the
// watts, the volts and the amps. That collision is exactly what the suffixes
// were added to prevent, and the Logger's column builder is a separate path
// that still uses MetricInfo::label whole.
static std::string legend_short(std::string lbl) {
    for (const char* fam : {" POWER", " VBUS", " CURRENT", " ENERGY",
                            " CHARGE", " TEMP"}) {
        const size_t n = std::strlen(fam);
        if (lbl.size() > n && lbl.compare(lbl.size() - n, n, fam) == 0)
            return lbl.substr(0, lbl.size() - n);
    }
    return lbl;
}
constexpr int kIntervalMs = 1000;
// The graphs *keep* 30 minutes — the top of the Time Range control — and draw
// whichever window that control asks for, 5 minutes by default. Buffering the
// maximum is what lets the window be widened again without a gap: narrowing it
// then discards nothing.
constexpr int kSpanSeconds = 300;       // default window drawn, 5 min
constexpr int kMaxSpanSeconds = 1800;   // Time Range maximum, 30 min
constexpr int kHistory = kMaxSpanSeconds + 1;
constexpr double kTempAxisMax = 100.0;  // °C

const char* kTitle = "NPU Benchmarking GUI";

std::string fmt_temp(double v) {
    if (std::isnan(v)) return "—";
    char b[24];
    std::snprintf(b, sizeof(b), "%.0f°C", v);
    return b;
}
std::string fmt_power(double v) {
    if (std::isnan(v)) return "—";
    char b[24];
    std::snprintf(b, sizeof(b), "%.2f W", v);
    return b;
}
std::string fmt_temp_axis(double v) {
    char b[16];
    std::snprintf(b, sizeof(b), "%.0f°C", v);
    return b;
}
// Joules. Accumulates without bound over a session, so no fixed width.
std::string fmt_joules(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.1f", v);
    return b;
}
// Volts. Three decimals on purpose: the question this graph answers is a
// ~200 mV sag on a 3.3 V rail, and %.1f would quantise that away entirely.
// Amps, signed. Three decimals: the interesting range here is 0.5-4 A and the
// question is a few hundred mA of delta.
std::string fmt_amps(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%+.3f", v);
    return b;
}
std::string fmt_volts(double v) {
    char b[32];
    std::snprintf(b, sizeof b, "%.3f", v);
    return b;
}
std::string fmt_freq(double v) {
    if (std::isnan(v)) return "—";
    char b[24];
    std::snprintf(b, sizeof(b), "%.0f MHz", v);
    return b;
}
// Air velocity. Two decimals: the FS3000-1005 spans 0-7.23 m/s and a fan
// stepping up is a few tenths.
std::string fmt_mps(double v) {
    if (std::isnan(v)) return "—";
    char b[24];
    std::snprintf(b, sizeof(b), "%.2f m/s", v);
    return b;
}
std::string fmt_fps(double v) {
    char b[24];
    std::snprintf(b, sizeof(b), "%.1f", v);
    return b;
}
std::string fmt_eff(double v) {
    char b[24];
    std::snprintf(b, sizeof(b), "%.2f", v);
    return b;
}
// Countdown for the automation status line. Minutes:seconds rather than a bare
// second count, because the interesting values are tens of minutes.
// How long a stop may take before automation reports it as stalled. Generous:
// a legitimate teardown of a slow model takes seconds, not minutes.
constexpr double kAutoStallSeconds = 60.0;

std::string fmt_mmss(int seconds) {
    if (seconds < 0) seconds = 0;
    char b[24];
    std::snprintf(b, sizeof(b), "%d:%02d", seconds / 60, seconds % 60);
    return b;
}
}  // namespace

MainWindow::MainWindow(AutomationPlan plan)
    : auto_plan_(std::move(plan)) {
    set_title(kTitle);
    // Width tracks the Paned position: the controls take 680 (was 340), so the
    // window grows by the same 340 to leave the graph column the ~1060 it had
    // before. Height is unchanged — the graph column scrolls, and two of the six
    // sections ship collapsed.
    set_default_size(1740, 960);

    // Teal title bar (brand Primary), white title text — same chrome as the
    // sibling power monitor, so the two read as one family of tools.
    auto* header = Gtk::make_managed<Gtk::HeaderBar>();
    auto* title = Gtk::make_managed<Gtk::Label>(kTitle);
    title->add_css_class("title");
    header->set_title_widget(*title);

    // Collapse the control pane and give its width to the graphs. The panel is
    // set-and-forget, so it is ~40 % of the window spent on controls nobody is
    // touching once a run is configured.
    //
    // ONE icon, on a ToggleButton, rather than swapping show/hide icons:
    // `sidebar-show-symbolic` is in both Yaru (the active theme) and Adwaita
    // (the fallback), while `sidebar-hide-symbolic` is **Yaru-only** and would
    // render blank for anyone on stock Adwaita. A ToggleButton draws its own
    // checked state, so there is nothing to swap.
    panel_toggle_ = Gtk::make_managed<Gtk::ToggleButton>();
    panel_toggle_->set_icon_name("sidebar-show-symbolic");
    panel_toggle_->set_tooltip_text("Show the control panel (Ctrl+B)");
    panel_toggle_->add_css_class("flat");
    panel_toggle_->set_active(true);   // the panel starts visible
    panel_toggle_->signal_toggled().connect(
        [this] { set_panel_visible(panel_toggle_->get_active()); });
    header->pack_start(*panel_toggle_);

    // The Stream window's own switch, beside the panel toggle because both
    // answer "which surfaces are on screen". It exists so a window the user
    // closed mid-run can be brought back -- without it, closing the stream
    // would mean restarting the run to see it again.
    stream_button_.set_icon_name("camera-video-symbolic");
    stream_button_.set_tooltip_text(
        "Show the Stream window (End-to-End mode draws every card's "
        "detections on one frame)");
    stream_button_.add_css_class("flat");
    stream_button_.signal_toggled().connect([this] {
        if (stream_button_sync_) return;   // following the window, not driving it
        if (!stream_button_.get_active()) {
            for_each_stream([](StreamWindow& w) { w.set_visible(false); });
            return;
        }
        // Bring back whatever exists. Nothing does on a fresh session, so the
        // button opens the combined view -- the arrangement a run has not yet
        // chosen between, and the one that needs no card to be named.
        bool any = false;
        for_each_stream([&](StreamWindow& w) { w.present(); any = true; });
        if (!any) stream_window().present();
    });
    header->pack_start(stream_button_);

    auto* about_btn = Gtk::make_managed<Gtk::Button>();
    about_btn->set_icon_name("help-about-symbolic");
    about_btn->set_tooltip_text("About");
    about_btn->add_css_class("flat");
    about_btn->signal_clicked().connect(sigc::mem_fun(*this, &MainWindow::on_about));
    header->pack_end(*about_btn);
    set_titlebar(*header);

    auto css = Gtk::CssProvider::create();
    css->load_from_data(
        "headerbar { background: #64A19D; box-shadow: none; }"
        "headerbar label.title { color: #FFFFFF; font-weight: bold; }"
        // Round the bottom corners the way GNOME's own windows do (System
        // Monitor, and anything libadwaita-based). Plain GTK4's Adwaita rounds
        // only the top two on a client-side-decorated window. The radius has to
        // go on the `decoration` node — that is what actually shapes a CSD
        // window and its shadow — and on the window itself, so the background
        // it paints is clipped to the same curve.
        "window.csd decoration {"
        "  border-bottom-left-radius: 12px;"
        "  border-bottom-right-radius: 12px;"
        "}"
        "window.csd {"
        "  border-bottom-left-radius: 12px;"
        "  border-bottom-right-radius: 12px;"
        "}"
        // The paned and its scroller reach the window edge; if either paints an
        // opaque background it squares the corner off again.
        "window.csd paned,"
        "window.csd scrolledwindow { background: transparent; }"
        ".mb-about selection { background-color: transparent; color: inherit; }");
    Gtk::StyleContext::add_provider_for_display(
        Gdk::Display::get_default(), css, GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

    // Before any worker thread exists: setenv() must not race with getenv().
    prepare_backend_environment();

    std::vector<std::string> notes;
    probes_.discover(&notes);
    catalog_.discover(&notes);
    // Which cards the UI offers, and why the rest are hidden. One note, led by
    // a word that is not a card name and free of ';': the plotter splits the
    // startup note on ';' and reads any "<Card>: …" part as that card's sensor
    // line, so per-card entries here would be mistaken for probe results.
    {
        std::string shown, hidden;
        for (int i = 0; i < kAccelCount; ++i) {
            const Accel a = accel_at(i);
            const char* why = accel_hidden_reason(a);
            std::string& out = *why ? hidden : shown;
            if (!out.empty()) out += ", ";
            out += accel_name(a);
            if (*why) out += std::string(" (") + why + ")";
        }
        notes.push_back("accelerators shown: " + (shown.empty() ? "none" : shown) +
                        (hidden.empty() ? "" : " · hidden: " + hidden));
    }

    // Open the CSV now: the header needs the metric lists, which are fixed for
    // the process lifetime once discover() has run. Column names mirror
    // mb-powermon's `<bdf>_<LABEL>` so its csv-to-html-plot.py plots our files.
    // Keyed on `label`, not `device_name`: a mapped INA228 is folded onto its
    // accelerator and would otherwise collide with that card's own power metric.
    {
        std::vector<std::string> cols;
        auto add = [&cols](const std::vector<MetricInfo>& ms) {
            for (const auto& m : ms) {
                // MetricInfo::label is device-qualified ("MemryX T0"); strip the
                // prefix so the column is `<bdf>_<LABEL>` exactly as mb-powermon
                // writes it, rather than `<bdf>_MemryX_T0`. Same strip the
                // legend does when it builds its per-metric cells.
                std::string label = m.label;
                if (label.rfind(m.device_name + " ", 0) == 0)
                    label = label.substr(m.device_name.size() + 1);
                for (auto& c : label)
                    if (c == ' ') c = '_';
                cols.push_back((m.bdf.empty() ? m.device_name : m.bdf) + "_" + label);
            }
        };
        add(probes_.temp_metrics());
        add(probes_.power_metrics());
        add(probes_.freq_metrics());
        add(probes_.energy_metrics());
        add(probes_.charge_metrics());
        add(probes_.voltage_metrics());
        add(probes_.sysvoltage_metrics());
        add(probes_.syscurrent_metrics());
        add(probes_.syspower_metrics());
        add(probes_.current_metrics());
        // Appended last so every column before it keeps its position — and it
        // must stay last in the telem insert below, which mirrors this order.
        add(probes_.airflow_metrics());
        add(probes_.fan_metrics());   // after airflow, for the same reason
        // The RA6M5's control loop. CSV-only: it has no graph section, like
        // charge. Appended last for the same positional reason as the two
        // above, and mirrored at the end of the telem insert in on_tick().
        add(probes_.ctl_metrics());
        // Scope ripple, appended after ctl for the same positional reason, and
        // mirrored at the end of the telem insert in on_tick(). Volts, like
        // every other voltage column here — the graph scales to mV for display
        // only, exactly as the Airflow graph scales rpm and duty.
        add(probes_.ripple_metrics());
        const std::string path = Logger::default_path();
        if (!path.empty() && log_.open(path, cols))
            notes.push_back("logging to " + path);
        else if (!path.empty())
            notes.push_back("could not open log file " + path);
    }

    for (const auto& n : notes) {
        g_message("%s", n.c_str());
        log_.note(n);
    }
    // Probes emits notes of its own after discovery (e.g. enabling the Axelera
    // temperature collector). It must stay GTK-free, so it gets a plain sink
    // rather than a Logger dependency.
    probes_.set_note_sink([this](const std::string& m) {
        g_message("%s", m.c_str());
        log_.note(m);
    });

    device_palette_ = util::make_palette(std::max(1, probes_.device_count()));

    // A device with a color_alias (a mapped INA228) reuses the swatch of the
    // accelerator it names, so the external shunt trace matches its card.
    {
        const int nd = probes_.device_count();
        std::vector<std::string> dname(nd), dalias(nd);
        auto index_devs = [&](const std::vector<MetricInfo>& ms) {
            for (const auto& m : ms)
                if (m.device >= 0 && m.device < nd) {
                    dname[m.device] = m.device_name;
                    if (!m.color_alias.empty()) dalias[m.device] = m.color_alias;
                }
        };
        index_devs(probes_.temp_metrics());
        index_devs(probes_.power_metrics());
        index_devs(probes_.freq_metrics());

        // Fixed colour per accelerator, before the alias pass — a mapped
        // INA228 then inherits its card's colour rather than a palette slot.
        for (int i = 0; i < nd; ++i) {
            Gdk::RGBA c;
            if (util::device_accent(dname[i], c)) device_palette_[i] = c;
        }
        for (int i = 0; i < nd; ++i) {
            if (dalias[i].empty()) continue;
            for (int j = 0; j < nd; ++j)
                if (j != i && dname[j] == dalias[i]) {
                    device_palette_[i] = device_palette_[j];
                    break;
                }
        }
        // Same fixed colours for the benchmark graphs, so a card's frame-rate
        // trace matches its power trace — and still draws correctly even if
        // Probes never discovered that card.
        for (int a = 0; a < kAccelCount; ++a) {
            if (!util::device_accent(accel_name(accel_at(a)), accel_color_[a])) {
                accel_color_[a] = util::make_palette(kAccelCount)[a];
            }
        }
    }
    last_time_us_ = g_get_monotonic_time();

    // ---- layout: controls | graphs ----
    auto* paned = Gtk::make_managed<Gtk::Paned>(Gtk::Orientation::HORIZONTAL);
    paned->set_position(680);
    set_child(*paned);

    controls_ = Gtk::make_managed<ControlPanel>(catalog_);
    controls_->signal_start_stop().connect(
        sigc::mem_fun(*this, &MainWindow::on_start_stop));
    controls_->signal_range_mode_changed().connect(
        sigc::mem_fun(*this, &MainWindow::apply_range_mode));
    controls_->signal_time_range_changed().connect(
        sigc::mem_fun(*this, &MainWindow::apply_time_range));
    controls_->signal_graph_filter_changed().connect(
        sigc::mem_fun(*this, &MainWindow::apply_graph_filter));
    // Ticking `with benchmark` powers the instrument up now rather than at
    // Start: ps5000OpenUnit() is 4.0 s on this part and every later call is
    // milliseconds, so paying it here is the difference between a capture that
    // begins ~50 ms after the button and one that begins four seconds after.
    // Unticking does NOT release the scope -- that is what `Capture` is for,
    // and taking the instrument away from someone who only changed their mind
    // about automation would be the surprising half of the pair.
    // The trigger row acts: each change reaches the scope immediately and
    // applies to the NEXT block, so a capture already waiting is not
    // disturbed. Logged as a note, because the trigger appears in no column
    // and a CSV would otherwise not say what the capture was armed with.
    controls_->signal_scope_trigger_changed().connect(
        [this](int ch, double v, bool below, double us) {
            probes_.set_scope_trigger(ch, v, below, us);
            char b[160];
            std::snprintf(b, sizeof b,
                          "scope trigger: %s %s %.4g V%s",
                          ch == 1 ? "CHB" : "CHA",
                          us > 0.0 ? (below ? "below" : "above")
                                   : (below ? "falling" : "rising"),
                          v, us > 0.0 ? "" : " (plain edge)");
            std::string note(b);
            if (us > 0.0) {
                char d[48];
                std::snprintf(d, sizeof d, " held > %.4g us", us);
                note += d;
            }
            if (v <= 0.0) note = "scope trigger: off \u2014 the window opens when asked";
            log_.note(note);
        });

    controls_->signal_scope_capture_changed().connect([this](bool on) {
        // Claiming or releasing the instrument changes what a whole family of
        // columns means — gaps before, readings after — and the switch appears
        // nowhere else in the CSV, so the transition is logged for the same
        // reason every automation transition is: otherwise a gap in the ripple
        // columns cannot be told from the scope having failed.
        probes_.set_scope_capture(on);
        log_.note(on ? "scope capture on — the instrument is claimed by this app"
                     : "scope capture off — the instrument is free again");
    });

    // ARM TRIGGER — takes effect immediately, and is not tied to a run.
    // It replaced a `with benchmark` box that armed the block from Start.
    // That was wrong for this investigation: the event can happen during the
    // card's own bring-up, before Start is ever pressed, so a window that
    // only opens at Start can miss it entirely. Arming is now the user's own
    // act, at the moment they choose.
    //
    // It costs the streaming columns while it waits — block and streaming are
    // mutually exclusive on ps5000 — so the per-second MIN/MAX read as gaps
    // until the trigger fires. That gap is itself the marker for when the
    // window was open.
    controls_->signal_scope_follow_changed().connect([this](bool on) {
        if (!on) return;                    // unticking cannot recall a block
        if (!probes_.scope_capturing()) {
            log_.note("Arm Trigger: the scope is not captured — tick Capture first");
            controls_->set_scope_status("not armed: Capture is off");
            return;
        }
        int tch = 0; double tv = 0.0, tus = 0.0; bool tbelow = true;
        if (!probes_.scope_trigger(tch, tv, tbelow, tus) || tv <= 0.0) {
            log_.note("Arm Trigger: no trigger configured — it would fire at once");
            controls_->set_scope_status("not armed: no trigger set");
            return;
        }
        std::string base = log_.path();
        const std::size_t dot = base.rfind('.');
        if (dot != std::string::npos) base.erase(dot);
        char stamp[32];
        const std::time_t now = std::time(nullptr);
        std::tm tm{};
        localtime_r(&now, &tm);
        std::strftime(stamp, sizeof stamp, "%H%M%S", &tm);
        const std::string path = base.empty()
            ? std::string("scope-armed-") + stamp + ".csv"
            : base + "-armed-" + stamp + ".csv";
        probes_.request_scope_block(path, 0);
        char b[220];
        std::snprintf(b, sizeof b,
                      "scope armed: %s %s %.4g V held > %.4g us — waiting "
                      "(streaming suspended) -> %s",
                      tch == 1 ? "CHB" : "CHA", tbelow ? "below" : "above",
                      tv, tus, path.c_str());
        log_.note(b);
    });

    controls_->signal_fan_duty_changed().connect([this](double pct) {
        // A setting that changes what the airflow and temperature columns
        // measure, so it goes in the log; the readback in FAN_DUTY confirms it.
        char b[64];
        // ONE DECIMAL, matching exactly what Probes::set_fan_duty() puts on the
        // wire (`fan %.1f`). The EMC2101's 64 levels are 1.5873 % apart, so a
        // plan that steps one level at a time asks for 9.5238 / 11.1111 /
        // 12.6984 — which %.0f logged as 10 / 11 / 13, with repeats, making the
        // ladder unreadable in the message column. Don't round this back.
        std::snprintf(b, sizeof b, "fan duty set to %.1f %%", pct);
        if (!probes_.set_fan_duty(pct)) std::strcat(b, " — no board accepted it");
        log_.note(b);
    });
    controls_->signal_fan_control_changed().connect(
        [this](FanMode m, FanTc tc, double target) {
            // Logged for the same reason the duty is: it changes what the
            // temperature columns are measuring, and the ctl.* columns are the
            // confirmation. The board's own readback is what the panel shows.
            char b[224];
            if (m == FanMode::Off) {
                std::snprintf(b, sizeof b, "fan control loop off");
            } else {
                char tgt[32];
                if (std::isnan(target)) std::snprintf(tgt, sizeof tgt, "auto");
                else std::snprintf(tgt, sizeof tgt, "%.1f °C", target);
                std::snprintf(b, sizeof b,
                              "fan control loop on, estimated die target %s "
                              "(source %s)",
                              tgt, fan_tc_name(tc));
            }
            if (!probes_.set_fan_control(m, tc, target))
                std::strcat(b, " — no board accepted it");
            log_.note(b);
        });
    controls_->signal_legends_changed().connect([this] {
        const bool vis = controls_->legends_shown();
        for (Gtk::Widget* g : legend_grids_)
            if (g) g->set_visible(vis);
    });
    paned->set_start_child(*controls_);
    paned->set_resize_start_child(false);
    // Never allocate the controls less than their minimum: GTK4's default
    // shrink-start-child lets the handle squeeze a child below its size
    // request, and a widget rendered under its minimum anchors its contents
    // unpredictably instead of staying flush left.
    paned->set_shrink_start_child(false);

    // Ctrl+B, the keyboard equivalent of the header toggle. This is the FIRST
    // and only keyboard shortcut in either app, and it is a ShortcutController
    // on the window rather than an action + set_accels_for_action() because
    // nothing here holds the Gtk::Application — main() uses
    // make_window_and_run(), which keeps it to itself.
    //
    // It flips the BUTTON rather than calling set_panel_visible() directly, so
    // there is one code path and the button can never disagree with the pane.
    {
        auto sc = Gtk::ShortcutController::create();
        // MANAGED, not LOCAL: the shortcut must fire wherever focus happens to
        // sit — a spin button in the panel, a graph, the window background.
        sc->set_scope(Gtk::ShortcutScope::MANAGED);
        sc->add_shortcut(Gtk::Shortcut::create(
            Gtk::KeyvalTrigger::create(GDK_KEY_b, Gdk::ModifierType::CONTROL_MASK),
            Gtk::CallbackAction::create(
                [this](Gtk::Widget&, const Glib::VariantBase&) {
                    panel_toggle_->set_active(!panel_toggle_->get_active());
                    return true;
                })));
        add_controller(sc);
    }

    auto* graphs = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 6);
    graphs->set_margin(12);
    auto* scroller = Gtk::make_managed<Gtk::ScrolledWindow>();
    scroller->set_policy(Gtk::PolicyType::NEVER, Gtk::PolicyType::AUTOMATIC);
    scroller->set_child(*graphs);
    paned->set_end_child(*scroller);
    paned->set_resize_end_child(true);

    // Order is deliberate. Voltage and Current come FIRST because they are the
    // independent measurements — the INA228 measures VBUS and the shunt drop,
    // and derives POWER as their product. When a rail sags under load, the
    // cause reads top-to-bottom: current rises, voltage falls, power is what
    // results. Putting Power first inverted that. Then Accumulated Energy (its
    // integral), the remaining live telemetry, and finally what a run produces.
    // Collapsed by default: on a healthy supply this is a flat line, and it is
    // only interesting when it is not.
    // The System triplet leads, and reads voltage -> current -> power like the
    // Accelerator one below it: the meter measures V and I and derives W, so a
    // sagging supply reads top-to-bottom. Board total first, then the per-card
    // breakdown inside it.
    //
    // These are deliberately NOT series on the Accelerator graphs. Same units,
    // different subject: 19.9 V of board input against a 3.3 V card rail, and
    // 22 W of board draw against a Hailo's 0.85 W, would each flatten the card
    // trace the graph exists to show.
    if (!probes_.sysvoltage_metrics().empty()) {
        graphs->append(make_section(
            "System Voltage (V)",
            build_metric_section(probes_.sysvoltage_metrics(),
                                 colors_for(probes_.sysvoltage_metrics()),
                                 /*fixed_temp_axis=*/false, fmt_volts,
                                 sysvbus_graph_, sysvbus_values_,
                                 "No inline supply meter found.",
                                 &sysvbus_min_labels_, &sysvbus_rows_,
                                 // 20 V nominal on USB-C PD; Max mode grows it.
                                 /*min_axis_max=*/20.0),
            /*expanded=*/false));
    }

    if (!probes_.syscurrent_metrics().empty()) {
        graphs->append(make_section(
            "System Current (A)",
            build_metric_section(probes_.syscurrent_metrics(),
                                 colors_for(probes_.syscurrent_metrics()),
                                 /*fixed_temp_axis=*/false, fmt_amps,
                                 syscurr_graph_, syscurr_values_,
                                 "No inline supply meter found.",
                                 &syscurr_absmax_labels_, &syscurr_rows_,
                                 /*min_axis_max=*/2.0),
            /*expanded=*/false));
    }

    if (!probes_.syspower_metrics().empty()) {
        graphs->append(make_section(
            "System Power (W)",
            build_metric_section(probes_.syspower_metrics(),
                                 colors_for(probes_.syspower_metrics()),
                                 /*fixed_temp_axis=*/false, fmt_power,
                                 syspower_graph_, syspower_values_,
                                 "No inline supply meter found.",
                                 &syspower_max_labels_, &syspower_rows_,
                                 /*min_axis_max=*/10.0),
            /*expanded=*/true));
    }

    if (!probes_.voltage_metrics().empty()) {
        graphs->append(make_section(
            "Accelerator Voltage (V)",
            build_metric_section(probes_.voltage_metrics(),
                                 colors_for(probes_.voltage_metrics()),
                                 /*fixed_temp_axis=*/false, fmt_volts,
                                 vbus_graph_, vbus_values_,
                                 "No INA228 shunts, so no rail voltage.",
                                 &vbus_min_labels_, &vbus_rows_,
                                 // 3.4 floor keeps a nominal 3.3 V rail off the
                                 // top edge without flattening the sag; Max mode
                                 // grows it if a rail ever runs higher.
                                 /*min_axis_max=*/3.4),
            /*expanded=*/false));
    }

    // Rail ripple, immediately under the rail voltage it belongs to: the
    // voltage graph says where the rail sits, this one says how far it moved
    // inside the second — which at 1 Hz the voltage graph structurally cannot.
    //
    // DRAWN AND LOGGED IN VOLTS. This used to scale x1000 at push() because the
    // channels were AC-coupled and a row of signed excursions reads better in
    // millivolts. They are DC-coupled now (config/picoscope.conf), so MIN and
    // MAX carry the rail's ABSOLUTE volts at 1 us and belong on the same unit
    // as the Accelerator Voltage graph directly above -- 3.21 V, not 3210 mV.
    // The CSV was always volts and is unchanged, so no column changes meaning.
    //
    // Consequence worth knowing: PP is a DIFFERENCE (~0.1 V) sharing an axis
    // with two absolutes (~3.2 V), so it sits near the floor. Under AC all
    // three were the same magnitude. Don't "fix" that by scaling PP -- it
    // would be the only series on the plot in a different unit.
    if (!probes_.ripple_metrics().empty()) {
        graphs->append(make_section(
            "PicoScope (V)",
            build_metric_section(probes_.ripple_metrics(),
                                 colors_for(probes_.ripple_metrics()),
                                 /*fixed_temp_axis=*/false,
                                 [](double v) {
                                     char b[24];
                                     std::snprintf(b, sizeof b, "%.3f V", v);
                                     return std::string(b);
                                 },
                                 ripple_graph_, ripple_values_,
                                 "No oscilloscope found.",
                                 &ripple_min_labels_, &ripple_rows_,
                                 // One 8-bit LSB on the +-5 V range this rail
                                 // has to sit on (no analogue offset on this
                                 // family) is 39.37 mV, so a floor of 0.2 V is
                                 // ~5 LSB -- enough that quantisation noise
                                 // cannot fill the plot, while Max mode grows
                                 // it to the rail for a real reading.
                                 /*min_axis_max=*/0.2),
            /*expanded=*/false));
    }

    // Current, paired with the voltage above it. Reads NEGATIVE on this rig —
    // IN+/IN- are wired the other way round — and is shown as measured rather
    // than abs()'d, so a later rewire is visible rather than silently absorbed.
    if (!probes_.current_metrics().empty()) {
        graphs->append(make_section(
            "Accelerator Current (A)",
            build_metric_section(probes_.current_metrics(),
                                 colors_for(probes_.current_metrics()),
                                 /*fixed_temp_axis=*/false, fmt_amps,
                                 curr_graph_, curr_values_,
                                 "No INA228 shunts, so no rail current.",
                                 &curr_absmax_labels_, &curr_rows_,
                                 /*min_axis_max=*/1.0),
            /*expanded=*/false));
    }

    graphs->append(make_section(
        "Accelerator Power (W)",
        build_metric_section(probes_.power_metrics(),
                             colors_for(probes_.power_metrics()),
                             /*fixed_temp_axis=*/false, fmt_power, power_graph_,
                             power_values_,
                             "No power source available. On the M.2 cards power "
                             "comes only from the Hailo firmware session or the "
                             "MemryX SDK; otherwise it takes an external meter "
                             "(INA228). Without watts, the efficiency graphs "
                             "below stay at zero.",
                             &power_max_labels_, &power_rows_)));

    // Accumulated energy sits with Power because it is its integral. Built only
    // when there are shunts: on a host with no libftdi the family is empty, and
    // this would otherwise be the app's first zero-series graph.
    //
    // Collapsed by default. Over a 10-minute window a monotonic accumulator is
    // a near-straight line whose slope is the average power — which the graph
    // directly above already shows. Its value is the CSV column, where
    // differencing two rows gives exact interval energy at ADC-rate accuracy
    // instead of 1 Hz sampling.
    if (!probes_.energy_metrics().empty()) {
        graphs->append(make_section(
            "Accumulated Energy (J)",
            build_metric_section(probes_.energy_metrics(),
                                 colors_for(probes_.energy_metrics()),
                                 /*fixed_temp_axis=*/false, fmt_joules,
                                 accum_graph_, accum_values_,
                                 "No INA228 shunts, so nothing accumulates.",
                                 // Low floor on purpose: the accumulator starts
                                 // at zero, and a 100 J axis would pin the trace
                                 // to the bottom edge and read as an empty
                                 // graph for the first minute. Max mode grows it.
                                 &accum_sum_labels_, &accum_rows_,
                                 /*min_axis_max=*/10.0),
            /*expanded=*/false));
    }

    graphs->append(make_section(
        "Temperature (°C)",
        build_metric_section(probes_.temp_metrics(),
                             colors_for(probes_.temp_metrics()),
                             /*fixed_temp_axis=*/true, fmt_temp, temp_graph_,
                             temp_values_, "No temperature sensors detected.",
                             &temp_agg_labels_, &temp_rows_)));

    // Clock, right after temperature because the two are read together: a
    // frequency that sags while a die heats is thermal throttling, and seeing
    // them adjacent is the whole point. Collapsed by default — it is diagnostic
    // rather than something to watch every run.
    graphs->append(make_section(
        "Frequency (MHz)",
        build_metric_section(probes_.freq_metrics(),
                             colors_for(probes_.freq_metrics()),
                             /*fixed_temp_axis=*/false, fmt_freq, freq_graph_,
                             freq_values_,
                             "No accelerator here reports a core clock. All "
                             "four M.2 cards can: Hailo via the extended device "
                             "information, DeepX per NPU via dxrt-cli, MemryX "
                             "per chip via the SDK, and Axelera per AI core via "
                             "axcmd --clock-all-actual. The Qualcomm NSP does "
                             "not — its probe is passive thermal only.",
                             &freq_avg_labels_, &freq_rows_, /*min_axis_max=*/1000.0),
        /*expanded=*/false));

    // Airflow, after Temperature and Frequency: the three are read together —
    // a die heating, its clock sagging, and the air that is (or is not) taking
    // the heat away. Built only when an RA6M5 board carries an FS3000, like
    // Accumulated Energy without shunts; collapsed by default.
    //
    // The fan's rpm and duty join it for now (2026-11-18), scaled onto the
    // same axis: rpm / 1000 and duty / 10, so a 4300 rpm fan at 100 % draws at
    // 4.3 and 10 beside air at 0-7 m/s. The legend and the CSV carry the real
    // values; only the trace is scaled. When the fan earns a graph of its
    // own, this merge and the scaling go, and nothing else changes.
    {
        struct E { MetricInfo m; bool fan; int k; };
        std::vector<E> es;
        const auto& am = probes_.airflow_metrics();
        const auto& fm = probes_.fan_metrics();
        for (size_t k = 0; k < am.size(); ++k) es.push_back({am[k], false, (int)k});
        for (size_t k = 0; k < fm.size(); ++k) es.push_back({fm[k], true, (int)k});
        // The legend groups by contiguous runs of device, so one board's
        // airflow and fan must sit together.
        std::stable_sort(es.begin(), es.end(),
                         [](const E& a, const E& b) { return a.m.device < b.m.device; });
        for (auto& e : es) {
            af_metrics_.push_back(e.m);
            af_src_.push_back({e.fan, e.k});
        }
    }
    if (!af_metrics_.empty()) {
        graphs->append(make_section(
            probes_.fan_metrics().empty() ? "Airflow (m/s)"
                                          : "Airflow (m/s) · Fan (krpm, duty % ÷ 10)",
            build_metric_section(af_metrics_, colors_for(af_metrics_),
                                 /*fixed_temp_axis=*/false,
                                 probes_.fan_metrics().empty()
                                     ? std::function<std::string(double)>(fmt_mps)
                                     : [](double v) {
                                           char b[16];
                                           std::snprintf(b, sizeof b, "%.1f", v);
                                           return std::string(b);
                                       },
                                 airflow_graph_,
                                 airflow_values_, "No airflow sensor found.",
                                 &airflow_max_labels_, &airflow_rows_,
                                 // Low floor: still air reads ~0.1-0.2 m/s and
                                 // should not pin to the bottom edge. Max mode
                                 // grows it toward the part's 7.23 m/s.
                                 /*min_axis_max=*/1.0),
            /*expanded=*/false));
    }

    fps_ = build_accel_section(fmt_fps, /*min_axis_max=*/30.0);
    graphs->append(make_section("Frame Rate (fps)", *fps_.root));

    eff_ = build_accel_section(fmt_eff, /*min_axis_max=*/5.0);
    graphs->append(make_section("Efficiency (fps/W)", *eff_.root));

    energy_ = build_accel_section(fmt_eff, /*min_axis_max=*/5.0);
    graphs->append(make_section("Energy (mJ/frame — lower is better)",
                                *energy_.root, /*expanded=*/false));

    // Seed every graph from the Range radios. They agree with GraphArea's own
    // default today, but binding it here means the two cannot drift apart.
    // Tell the panel which PMD2 measurement points exist, so it can build one
    // checkbox each, in three tiers — the board total, the group subtotals,
    // the individual rails.
    //
    // The tiers are DERIVED from the metrics, not listed here, so a firmware
    // that renames or adds a rail needs no change at this end. Two structural
    // facts do the work, both visible in PMD2Probe::discover():
    //   - the TOTAL is the one power metric with no family suffix, so
    //     legend_short() leaves it untouched where it trims every other;
    //   - a RAIL is a point that also carries a voltage and a current, because
    //     only the rails are measured; a group is a POWER-only subtotal.
    // Order follows discovery within each tier, and duplicates are dropped
    // since each point appears once per family.
    {
        auto key = [](const MetricInfo& m) {
            std::string k = m.label;
            if (k.rfind(m.device_name + " ", 0) == 0)
                k = k.substr(m.device_name.size() + 1);
            return k;
        };
        std::vector<std::string> measured;   // points with a V reading = rails
        for (const auto& m : probes_.sysvoltage_metrics())
            if (m.device_name == "PMD2") measured.push_back(legend_short(key(m)));

        std::vector<std::string> total, groups, rails;
        for (const auto& m : probes_.syspower_metrics()) {
            if (m.device_name != "PMD2") continue;
            const std::string raw = key(m);
            const std::string k = legend_short(raw);
            std::vector<std::string>& bucket =
                (k == raw) ? total
                : (std::find(measured.begin(), measured.end(), k) != measured.end())
                      ? rails
                      : groups;
            if (std::find(bucket.begin(), bucket.end(), k) == bucket.end())
                bucket.push_back(k);
        }
        controls_->set_pmd2_measurements(total, groups, rails);

        // The other two instruments get a switch each, and only if they are
        // here. INA228 is recognised by LABEL, not by device name: a mapped
        // shunt is folded onto its card, so its device_name is "Hailo" and only
        // the label still says INA228 (`<Card> INA228 POWER`). An unmapped one
        // keeps `INA228#<n>`, which the same test catches.
        bool ina228 = false, powerz = false;
        auto scan = [&](const std::vector<MetricInfo>& ms) {
            for (const auto& m : ms) {
                if (m.label.find("INA228") != std::string::npos) ina228 = true;
                if (m.device_name == "POWER-Z") powerz = true;
            }
        };
        scan(probes_.power_metrics());
        scan(probes_.voltage_metrics());
        scan(probes_.current_metrics());
        scan(probes_.energy_metrics());
        scan(probes_.temp_metrics());
        scan(probes_.syspower_metrics());
        scan(probes_.sysvoltage_metrics());
        scan(probes_.syscurrent_metrics());
        controls_->set_ina228_present(ina228);
        controls_->set_powerz_present(powerz);
        controls_->set_fan_present(probes_.has_fan_control());
        controls_->set_fan_loop_present(probes_.has_fan_loop());
        controls_->set_scope_present(probes_.has_scope());
        // SEED THE TRIGGER ROW FROM THE CONFIG, not the other way round. The
        // probe is already configured by the time we get here, so the widgets
        // must show what it holds; set_scope_trigger() does not emit, so this
        // cannot send a widget default back and overwrite it.
        {
            int tch = 0; double tv = 0.0, tus = 0.0; bool tbelow = true;
            if (probes_.scope_trigger(tch, tv, tbelow, tus))
                controls_->set_scope_trigger(tch, tv, tbelow, tus);
        }
    }

    apply_range_mode();
    apply_time_range();
    apply_graph_filter();

    // Pull anything the catalog knows a source for but that isn't on disk yet.
    // Runs on its own thread; rows light up as artifacts land.
    fetcher_.start(catalog_);
    poll_downloads();

    tick_conn_ = Glib::signal_timeout().connect(
        sigc::mem_fun(*this, &MainWindow::on_tick), kIntervalMs);
    // ~30 Hz, deliberately separate from the 1 Hz tick: an overlay refreshed
    // once a second is a slideshow, and the 1 Hz tick is where the CSV row is
    // written, which must not be coupled to a display rate.
    stream_conn_ = Glib::signal_timeout().connect(
        sigc::mem_fun(*this, &MainWindow::poll_stream), 33);
}

MainWindow::~MainWindow() {
    // Stop the tick first: it reads widgets and the engine, and must not fire
    // into a window that is already coming apart.
    tick_conn_.disconnect();
    stream_conn_.disconnect();
    // Before the engine goes: the views read frames out of it.
    stream_win_.reset();
    for (auto& w : card_wins_) w.reset();
    // Then join every worker before the widgets they report into go away.
    fetcher_.stop();
    engine_.stop();
    log_.close();
}

// Reflect download progress in the status line, and re-scan the models tree
// whenever an artifact lands so its row becomes selectable straight away.
void MainWindow::poll_downloads() {
    // snapshot() consumes the finished_since_last edge, so it must be called
    // once per tick and the result shared — not called again for logging.
    const auto st = fetcher_.snapshot();
    if (st.finished_since_last) {
        catalog_.refresh_presence();
        controls_->refresh_availability();
    }
    // The status line has always said "see the log" for a failed download. Until
    // now there was no log; these are the per-artifact reasons it meant.
    for (std::size_t i = logged_fetch_errors_; i < st.errors.size(); ++i)
        log_.note("download failed — " + st.errors[i]);
    logged_fetch_errors_ = st.errors.size();
    // A running benchmark, or one still shutting down, owns the status line.
    if (engine_.active() || engine_.stopping()) return;

    if (st.running) {
        controls_->set_status(
            "Downloading models — " + std::to_string(st.done) + " of " +
            std::to_string(st.total) + "\n<small>" +
            Glib::Markup::escape_text(st.current) + "</small>");
    } else if (!st.errors.empty()) {
        controls_->set_status(
            "Idle — " + std::to_string(st.errors.size()) +
            " model(s) could not be downloaded; see the log.");
    } else if (const std::string blocked = controls_->e2e_block_status();
               !blocked.empty()) {
        // The panel already said this when the mode or the model changed; say
        // it again rather than replacing it with "Idle", which would wipe the
        // one explanation on screen within a second of it appearing.
        controls_->set_status(blocked);
    } else {
        controls_->set_status("Idle — select a model and press Start.");
    }
}

// Created on first use so a model-only session never opens a second window.
StreamWindow& MainWindow::stream_window() {
    if (!stream_win_) {
        stream_win_ = std::make_unique<StreamWindow>();
        stream_win_->set_transient_for(*this);
        // It hides rather than closes, so the toggle has to follow that or the
        // button would claim the window is still up.
        stream_win_->signal_hide().connect([this] { sync_stream_button(); });
    }
    return *stream_win_;
}

StreamWindow& MainWindow::card_window(Accel a) {
    auto& w = card_wins_[accel_index(a)];
    if (!w) {
        w = std::make_unique<StreamWindow>();
        w->set_card(a);
        w->set_transient_for(*this);
        // Closing ONE of several must not untick a button that still has
        // windows behind it -- hence the shared handler, which asks whether
        // ANY of them is left rather than assuming this was the last.
        w->signal_hide().connect([this] { sync_stream_button(); });
    }
    return *w;
}

void MainWindow::for_each_stream(const std::function<void(StreamWindow&)>& fn) {
    if (stream_win_) fn(*stream_win_);
    for (auto& w : card_wins_)
        if (w) fn(*w);
}

bool MainWindow::any_stream_visible() {
    bool vis = false;
    for_each_stream([&](StreamWindow& w) { vis = vis || w.get_visible(); });
    return vis;
}

// Open the arrangement this run asked for. The two are exclusive: showing
// both would draw every detection twice and make the per-card windows read
// as a supplement rather than as the view.
void MainWindow::start_stream_views(const std::vector<BenchItem>& items) {
    const bool split = controls_->stream_per_card();
    // Which class names this run's indices mean, from the catalog. Per RUN,
    // like the mode and the source: one subject per run, so one label set.
    const std::string labels = controls_->label_set();
    // And which head produced the boxes, for the same reason and from the
    // same place: one subject per run, so every item carries the same task.
    const std::string head = items.empty() ? std::string() : items.front().task;
    if (split) {
        if (stream_win_) stream_win_->set_visible(false);
        for (const auto& it : items) {
            StreamWindow& w = card_window(it.accel);
            w.clear();
            w.set_labels(labels);
            w.set_head(head);
            w.set_status("Waiting for the first frame…");
            w.present();
        }
    } else {
        for (auto& w : card_wins_)
            if (w) w->set_visible(false);
        StreamWindow& w = stream_window();
        w.clear();
        w.set_labels(labels);
        w.set_head(head);
        w.set_status("Waiting for the first frame…");
        w.present();
    }
    stream_button_sync_ = true;
    stream_button_.set_active(true);
    stream_button_sync_ = false;
}

// Take every Stream window off the screen and destroy it.
//
// DESTROYED RATHER THAN HIDDEN, so the next run cannot inherit a window still
// holding the previous run's card filter, label set or cached frame -- the
// per-card windows are built from the run's own item list, and a hidden one
// from a four-card run would reappear on a one-card run. `set_visible(false)`
// first because destroying a mapped transient window leaves the parent
// momentarily without focus on this compositor.
//
// The button is resynced AFTER the set is empty, or it would read the windows
// it is about to lose.
void MainWindow::close_stream_views() {
    stream_button_sync_ = true;
    for_each_stream([](StreamWindow& w) { w.set_visible(false); });
    stream_win_.reset();
    for (auto& w : card_wins_) w.reset();
    stream_button_.set_active(false);
    stream_button_sync_ = false;
}

// The header toggle is one button for however many windows exist, so it
// follows the set rather than any one of them.
void MainWindow::sync_stream_button() {
    if (stream_button_sync_) return;
    stream_button_sync_ = true;
    stream_button_.set_active(any_stream_visible());
    stream_button_sync_ = false;
}

// ~30 Hz. Repeating timer, so it always returns true.
bool MainWindow::poll_stream() {
    if (!any_stream_visible()) return true;
    // ONE take_display() FOR ALL OF THEM. It consumes the ring's edge, so a
    // second call in the same poll returns false and every window after the
    // first would freeze -- the per-card arrangement would have looked like
    // three stalled cards and one live one.
    BenchEngine::DisplayFrame df;
    if (!engine_.take_display(df)) return true;
    for_each_stream([&](StreamWindow& w) {
        if (w.get_visible()) w.set_frame(df);   // each filters to its own card
    });
    return true;
}

Gtk::Expander& MainWindow::make_section(const char* title, Gtk::Widget& content,
                                        bool expanded) {
    auto* exp = Gtk::make_managed<Gtk::Expander>();
    auto* lbl = Gtk::make_managed<Gtk::Label>();
    lbl->set_markup(std::string("<b>") + title + "</b>");
    exp->set_label_widget(*lbl);
    exp->set_expanded(expanded);
    exp->set_margin_top(4);
    // vexpand has to *track* the expanded state, not merely be sampled once: an
    // expanded section shares the column's vertical space, a collapsed one must
    // claim none. Seeding it here and binding below keeps a section that starts
    // collapsed able to grow when the user opens it — the bug this replaced.
    exp->set_vexpand(expanded);
    exp->property_expanded().signal_changed().connect(
        [exp] { exp->set_vexpand(exp->get_expanded()); });
    auto* pad = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL);
    pad->set_margin_top(6);
    pad->set_margin_start(4);
    pad->set_vexpand(true);
    pad->append(content);
    exp->set_child(*pad);
    return *exp;
}

std::vector<Gdk::RGBA> MainWindow::colors_for(
    const std::vector<MetricInfo>& metrics) const {
    std::vector<Gdk::RGBA> out;
    out.reserve(metrics.size());
    for (const auto& m : metrics) {
        int d = (m.device >= 0 &&
                 m.device < static_cast<int>(device_palette_.size()))
                    ? m.device
                    : 0;
        out.push_back(device_palette_.empty() ? util::rgb(0.5, 0.5, 0.5)
                                              : device_palette_[d]);
    }
    return out;
}

MainWindow::AccelSection MainWindow::build_accel_section(
    std::function<std::string(double)> value_fmt, double min_axis_max) {
    AccelSection sec;

    auto* box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 8);
    box->set_vexpand(true);

    auto* graph = Gtk::make_managed<GraphArea>(kHistory, kSpanSeconds);
    graph->set_percent_mode(false);
    graph->set_min_axis_max(min_axis_max);
    graph->set_value_formatter(value_fmt);
    std::vector<Gdk::RGBA> colors(accel_color_, accel_color_ + kAccelCount);
    graph->set_series(colors);
    box->append(*graph);
    sec.graph = graph;

    auto* grid = Gtk::make_managed<Gtk::Grid>();
    grid->set_row_spacing(3);
    grid->set_column_spacing(20);
    grid->set_halign(Gtk::Align::START);

    // The series vector stays kAccelCount long — the engine folds onto fixed
    // slots in Accel order and GraphArea::push() no-ops on a size mismatch — so
    // a hidden card keeps its slot and is simply never drawn. `col` tracks the
    // visible cards so the legend has no gaps.
    int col = 0;
    for (int i = 0; i < kAccelCount; ++i) {
        if (!accel_present(accel_at(i))) {
            graph->set_series_visible(i, false);
            continue;
        }
        auto* cell = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 6);

        const Gdk::RGBA c = accel_color_[i];
        auto* swatch = Gtk::make_managed<Gtk::DrawingArea>();
        swatch->set_content_width(16);
        swatch->set_content_height(12);
        swatch->set_valign(Gtk::Align::CENTER);
        swatch->set_draw_func([c](const Cairo::RefPtr<Cairo::Context>& cr, int w, int h) {
            cr->rectangle(0.5, 0.5, w - 1, h - 1);
            cr->set_source_rgb(c.get_red(), c.get_green(), c.get_blue());
            cr->fill_preserve();
            Gdk::RGBA ink = util::neutral::ink();
            cr->set_source_rgba(ink.get_red(), ink.get_green(), ink.get_blue(), 0.3);
            cr->set_line_width(1.0);
            cr->stroke();
        });
        cell->append(*swatch);

        auto* name = Gtk::make_managed<Gtk::Label>(accel_name(accel_at(i)));
        name->set_xalign(0.0);
        name->set_width_chars(8);
        cell->append(*name);

        auto* val = Gtk::make_managed<Gtk::Label>("0");
        val->set_xalign(1.0);
        val->set_width_chars(7);
        sec.value[i] = val;
        cell->append(*val);
        sec.cell[i] = cell;

        // All the cards on one row (wrapping past kAccelCount), so the legend is
        // a single compact strip under each graph rather than a tall block.
        grid->attach(*cell, col % kAccelCount, col / kAccelCount, 1, 1);
        ++col;
    }
    box->append(*grid);
    sec.root = box;
    return sec;
}

// Most legend cells on one line before wrapping to the next.
//
// 5, measured rather than estimated. A cell is a 16 px swatch plus a 4-char
// name and a 6-char value -- ~125 px with spacing -- and the device-name
// column carries its BDF too ("usb 1-1.4.4  PMD2"), another ~150 px. The
// graphs column is the window minus the control panel, so ~850 px of a 1200 px
// window: 8 cells needed ~1150 px and still overflowed, 5 needs ~775 px and
// fits. It matches what the benchmark legends already use (kAccelCount).
//
// Why overflow hides the traces rather than just scrolling: the grid sets the
// section's natural width, the GraphArea inherits it, and GraphArea anchors
// the trace NEWEST-AT-THE-RIGHT-EDGE. A plot wider than the viewport therefore
// draws its newest samples off to the right, and a young history is *entirely*
// off-screen -- the graph reads as empty rather than as clipped.
static constexpr int kMaxLegendCellsPerRow = 5;


Gtk::Widget& MainWindow::build_metric_section(
    const std::vector<MetricInfo>& metrics, const std::vector<Gdk::RGBA>& colors,
    bool temp_axis, std::function<std::string(double)> value_fmt,
    GraphArea*& graph_out, std::vector<Gtk::Label*>& value_labels_out,
    const char* empty_note, std::vector<AggEntry>* agg_out,
    std::vector<LegendRow>* rows_out, double min_axis_max) {
    auto* box = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::VERTICAL, 8);
    box->set_vexpand(true);

    const int n = static_cast<int>(metrics.size());

    auto* graph = Gtk::make_managed<GraphArea>(kHistory, kSpanSeconds);
    graph->set_percent_mode(false);
    if (temp_axis) {
        graph->set_fixed_max(kTempAxisMax);
        graph->set_value_formatter(fmt_temp_axis);
    } else {
        // Auto-scaling with a floor. The formatter passed in decides the unit,
        // so this same branch serves both the power and the frequency graphs.
        graph->set_min_axis_max(min_axis_max);
        graph->set_value_formatter(value_fmt);
    }
    graph->set_series(std::vector<Gdk::RGBA>(colors.begin(), colors.begin() + n));
    box->append(*graph);
    graph_out = graph;

    if (n == 0) {
        auto* note = Gtk::make_managed<Gtk::Label>(empty_note);
        note->set_xalign(0.0);
        note->set_wrap(true);
        note->add_css_class("dim-label");
        note->set_margin_top(4);
        box->append(*note);
        return *box;
    }

    auto* grid = Gtk::make_managed<Gtk::Grid>();
    grid->set_row_spacing(3);
    grid->set_column_spacing(20);
    grid->set_halign(Gtk::Align::START);

    value_labels_out.assign(n, nullptr);
    if (rows_out) rows_out->clear();
    int i = 0, row = 0;
    while (i < n) {
        const int dev = metrics[i].device;
        const std::string& dname = metrics[i].device_name;
        const std::string& bdf = metrics[i].bdf;

        auto* dn = Gtk::make_managed<Gtk::Label>();
        std::string prefix = bdf.empty() ? "" : bdf + "  ";
        dn->set_markup(prefix + "<b>" + Glib::Markup::escape_text(dname) + "</b>");
        dn->set_xalign(0.0);
        dn->set_margin_end(6);
        grid->attach(*dn, 0, row, 1, 1);
        LegendRow lr;
        lr.device = dname;
        lr.head.push_back(dn);

        int col = 1;
        const int agg_start = i;
        Gtk::Label* agg_label = nullptr;
        if (agg_out) {
            agg_label = Gtk::make_managed<Gtk::Label>("—");
            agg_label->set_xalign(0.0);
            agg_label->set_margin_end(6);
            agg_label->add_css_class("dim-label");
            grid->attach(*agg_label, col, row, 1, 1);
            lr.head.push_back(agg_label);
            ++col;
        }

        // Wrap a device's cells rather than letting one row grow without
        // limit. A device with many metrics -- the PMD2 publishes 14 power
        // readings alone -- otherwise makes the grid ~1700 px wide, which
        // widens the whole section past the window. The graph inherits that
        // width and GraphArea anchors its trace NEWEST-AT-THE-RIGHT-EDGE
        // (px + pw - (m-1-j)*step), so early in a run the line sits in the
        // last few pixels of a plot that is mostly off-screen and the graph
        // reads as empty. The benchmark legends already wrap, at kAccelCount.
        const int first_cell_col = col;
        int cells_in_row = 0;

        while (i < n && metrics[i].device == dev) {
            if (cells_in_row == kMaxLegendCellsPerRow) {
                ++row;                     // continuation line for this device
                col = first_cell_col;      // aligned under the first row's cells
                cells_in_row = 0;          // column 0 stays empty: one name per device
            }
            auto* cell = Gtk::make_managed<Gtk::Box>(Gtk::Orientation::HORIZONTAL, 6);

            Gdk::RGBA c = colors[i];
            auto* swatch = Gtk::make_managed<Gtk::DrawingArea>();
            swatch->set_content_width(16);
            swatch->set_content_height(12);
            swatch->set_valign(Gtk::Align::CENTER);
            swatch->set_draw_func(
                [c](const Cairo::RefPtr<Cairo::Context>& cr, int w, int h) {
                    cr->rectangle(0.5, 0.5, w - 1, h - 1);
                    cr->set_source_rgb(c.get_red(), c.get_green(), c.get_blue());
                    cr->fill_preserve();
                    Gdk::RGBA ink = util::neutral::ink();
                    cr->set_source_rgba(ink.get_red(), ink.get_green(),
                                        ink.get_blue(), 0.3);
                    cr->set_line_width(1.0);
                    cr->stroke();
                });
            cell->append(*swatch);

            std::string lbl = metrics[i].label;
            if (lbl.rfind(dname + " ", 0) == 0) lbl = lbl.substr(dname.size() + 1);
            auto* name = Gtk::make_managed<Gtk::Label>(legend_short(lbl));
            name->set_xalign(0.0);
            name->set_width_chars(4);
            cell->append(*name);

            auto* val = Gtk::make_managed<Gtk::Label>("—");
            val->set_xalign(1.0);
            val->set_width_chars(6);
            value_labels_out[i] = val;
            cell->append(*val);

            grid->attach(*cell, col, row, 1, 1);
            // Every wrapped cell joins the SAME LegendRow, and carries the
            // index of the metric it draws so it can be hidden on its own —
            // which is what a Telemetry switch needs, since that hides part of
            // a row rather than all of it.
            lr.cells.push_back({cell, i});
            ++col;
            ++cells_in_row;
            ++i;
        }
        if (agg_out) agg_out->push_back({agg_label, agg_start, i - agg_start});
        if (rows_out) rows_out->push_back(std::move(lr));
        ++row;
    }
    legend_grids_.push_back(grid);
    box->append(*grid);
    return *box;
}

// Unattended cycling, driven by the file named with --automation. Runs step N
// for its benchmark duration, stops, idles, moves to step N+1, wrapping if the
// plan loops.
//
// Everything goes through on_start_stop(), so an automated run is
// indistinguishable downstream: same status line, same CSV rows, same teardown.
// One step per existing 1 Hz tick and **not its own timer**, because it must
// observe exactly the engine state the UI is showing, and a separate timer
// could fire in the window between stop() and the workers being joined.
void MainWindow::tick_automation() {
    if (!auto_plan_.enabled) return;
    if (auto_done_) { tick_automation_end(); return; }

    // Never act while the previous run's workers are still being joined. The
    // device is not free yet, and starting here would fight the old run for it
    // — the same reason Start is greyed out during stopping().
    //
    // This can last forever: stop_flag is only tested *between* frames, so a
    // card wedged inside a vendor SDK call never reaches the check and its
    // worker never returns. Seen 2026-08-08 — a MemryX inference timeout left
    // the engine stopping for 3m38s until the app was killed, with automation
    // sitting here silently the whole time looking like it was still working.
    // There is nothing safe to *do* (starting anyway would fight a card that
    // still holds the device), so the fix is to say so.
    if (engine_.stopping()) {
        auto_stopping_s_ += 1.0;
        if (!auto_stalled_ && auto_stopping_s_ >= kAutoStallSeconds) {
            auto_stalled_ = true;
            log_.note("automation stalled — a card has not released the device "
                      "after " + fmt_mmss(static_cast<int>(auto_stopping_s_)));
        }
        return;
    }
    auto_stopping_s_ = 0.0;
    auto_stalled_ = false;

    const bool active = engine_.active();

    // A run just ended — ours finishing, or the user pressing Stop mid-run.
    // Either way the idle period starts now, from zero.
    if (auto_owns_run_ && !active) {
        auto_owns_run_ = false;
        auto_phase_s_ = 0.0;
        return;
    }

    if (active) {
        // A run the user started by hand belongs to them; automation does not
        // cut it short. Its idle period begins when they stop it.
        if (!auto_owns_run_) {
            auto_phase_s_ = 0.0;
            return;
        }
        auto_phase_s_ += 1.0;
        apply_automation_fan(auto_phase_s_);
        if (auto_phase_s_ >= auto_plan_.bench_for(auto_step_)) {
            log_.note("automation: step " + std::to_string(auto_step_ + 1) +
                      " reached its benchmark duration — stopping");
            on_start_stop();
            advance_automation_step();
        }
        return;
    }

    auto_phase_s_ += 1.0;
    // The very first wait is its own setting: the cards have just been powered
    // or the app has just launched, and a session usually wants a longer settle
    // there than it wants between every later run.
    const double idle = auto_first_ ? auto_plan_.start_seconds
                                    : auto_plan_.idle_for(auto_step_);
    // Nothing is loaded and no loop is driving, so `fan.idle` is what holds the
    // fan here. This is the only place the start pause gets a fan setting.
    apply_automation_idle_fan();
    if (auto_phase_s_ < idle) {
        const int left = static_cast<int>(idle - auto_phase_s_ + 0.5);
        controls_->set_status(
            "<b>Automation</b> — next run in " + fmt_mmss(left) +
            "\n<small>Step " + std::to_string(auto_step_ + 1) + " of " +
            std::to_string(auto_plan_.steps.size()) + " · " +
            (auto_first_ ? "initial settle" : "idling") +
            " with nothing loaded.</small>");
        return;
    }

    // Find the next step that can actually run. A subject no compiled-in card
    // has an artifact for is skipped and *named*, rather than started and left
    // producing nothing for a whole benchmark duration.
    for (std::size_t tried = 0; tried < auto_plan_.steps.size(); ++tried) {
        const AutomationStep& st = auto_plan_.steps[auto_step_];
        if (controls_->select_subject_by_id(st.id, st.is_pipeline)) {
            // Settings before selection() is read, so the run is built from
            // this step's configuration rather than the previous step's.
            controls_->apply_automation_settings(
                auto_plan_.settings_for(auto_step_));
            on_start_stop();
            // A run deferred while the scope arms is still a run this plan
            // owns -- reading engine_.active() alone would see `false` for a
            // few ticks and skip the step as unrunnable.
            auto_owns_run_ = engine_.active() || !pending_items_.empty();
            auto_first_ = false;
            auto_phase_s_ = 0.0;
            auto_fan_last_ = -1.0;   // re-assert for this step, even if unchanged
            auto_fan_mode_ = -1;
            auto_fan_idle_ = -1.0;   // so the next idle re-applies fan.idle
            if (auto_owns_run_) {
                apply_automation_fan(0.0);
                log_.note("automation: step " + std::to_string(auto_step_ + 1) +
                          "/" + std::to_string(auto_plan_.steps.size()) + " " +
                          st.id + " for " +
                          fmt_mmss(static_cast<int>(auto_plan_.bench_for(auto_step_))) +
                          ", then idle " +
                          fmt_mmss(static_cast<int>(auto_plan_.idle_for(auto_step_))));
            } else {
                // Selected but nothing to run: every card that has this subject
                // is unticked. Move on rather than retry the same step forever.
                log_.note("automation: " + st.id +
                          " selected but no accelerator enabled — skipping");
                advance_automation_step();
            }
            return;
        }
        log_.note("automation: " + st.id +
                  " is not runnable on this build — skipping");
        advance_automation_step();
        if (auto_done_) return;
    }

    // Every step in the plan was unrunnable.
    auto_done_ = true;
    controls_->set_status(
        "<b>Automation</b> — nothing in the plan can run on this build.\n"
        "<small>" + Glib::Markup::escape_text(auto_plan_.path) +
        "</small>");
    log_.note("automation: no step in the plan is runnable — stopping");
}

// Drive the fan from the plan. `t` is seconds into the current run.
//
// Goes through the control panel rather than straight to Probes, for the reason
// every other automation setting does: the panel keeps showing what is actually
// in force, and there stays exactly one path from a duty to the board.
//
// A plan that says nothing about the fan must not touch it — the firmware keeps
// its duty across host disconnects, so silently zeroing it would stop a fan the
// user had running.
// The duty to hold while NO loop is driving — the start pause, the idles
// between steps, and the `end` hold. `fan.idle` is the only fan key allowed
// beside `fan.mode`, because it is the complement of the loop rather than a
// rival to it. Without it, "turn the fan off, wait half an hour, then hand it to
// the board" cannot be written at all: a bare `fan` is refused alongside
// `fan.mode` (correctly — the loop would override it), and `apply_automation_fan`
// only ever runs while a benchmark is active, so the start pause is never
// reached by any existing key.
void MainWindow::apply_automation_idle_fan() {
    if (!auto_plan_.enabled) return;
    const FanPlan& f = auto_plan_.settings_for(auto_step_).fan;
    if (f.idle == FanPlan::kUnset) return;
    // The "no board" case is already warned about once by apply_automation_fan.
    if (!probes_.has_fan_control()) return;
    if (auto_fan_idle_ >= 0.0 && std::fabs(f.idle - auto_fan_idle_) < 1e-9) return;

    // The loop owns the register while it is on and the firmware refuses a
    // manual duty then, so hand it back before asking for one.
    //
    // Conditioned on what the BOARD says, not just on what automation set.
    // `auto_fan_mode_` starts at -1, so keying off it alone meant a session
    // that found the loop already running — the firmware keeps its mode across
    // host disconnects, by design — never sent the handover, and `fan 0` was
    // then refused with nothing but a note to show for it. The opening
    // fan-off baseline would silently not have happened.
    if (probes_.has_fan_loop() &&
        (auto_fan_mode_ > 0 ||
         probes_.fan_control_status().mode != FanMode::Off)) {
        controls_->set_fan_control(FanMode::Off, FanTc::Real, kNaN);
        auto_fan_mode_ = 0;
    }
    auto_fan_idle_ = f.idle;
    auto_fan_last_ = -1.0;      // the loop has moved the duty since we last set it
    controls_->set_fan_duty(f.idle);
    char b[128];
    std::snprintf(b, sizeof b,
                  "automation: fan -> %.1f %% with nothing loaded", f.idle);
    log_.note(b);
}

void MainWindow::apply_automation_fan(double t) {
    if (!auto_plan_.enabled) return;
    const FanPlan& f = auto_plan_.settings_for(auto_step_).fan;
    if (!f.states_anything()) return;

    if (!probes_.has_fan_control()) {
        if (!auto_fan_warned_) {
            auto_fan_warned_ = true;
            log_.note("automation: the plan sets the fan, but no probe board "
                      "with a fan was found — fan settings ignored");
        }
        return;
    }

    // A plan asking for the on-board loop hands the fan over once per step and
    // then leaves it alone: the board owns the duty from there, which is the
    // whole point of it running there. No per-tick write, and no ramp — the
    // loader refuses a plan that asks for both.
    if (f.mode != FanPlan::kModeUnset && f.mode != FanPlan::kModeOff) {
        if (!probes_.has_fan_loop()) {
            if (!auto_fan_warned_) {
                auto_fan_warned_ = true;
                log_.note("automation: the plan sets fan.mode, but the board's "
                          "firmware has no control loop (needs 0.7.0) — ignored");
            }
            return;
        }
        // The source is part of the handover, so a step that changes only
        // fan.thermocouple has to re-send even though the mode did not move.
        const int tcw = (f.tc == FanPlan::kTcUnset) ? FanPlan::kTcReal : f.tc;
        const int sig = f.mode * 100 + tcw * 10;
        if (auto_fan_mode_ == sig) return;      // already handed over
        auto_fan_mode_ = sig;
        // Unstated means the board's own default: the real thermocouple, with
        // the measured per-card bound as the setpoint. NaN is how "auto"
        // reaches set_fan_control().
        const FanTc tc = static_cast<FanTc>(tcw);
        const double target = (f.target_auto == FanPlan::kFlagOn) ? kNaN : f.target;
        controls_->set_fan_control(FanMode::On, tc, target);
        char b[224];
        char tgt[32];
        if (std::isnan(target)) std::snprintf(tgt, sizeof tgt, "auto");
        else std::snprintf(tgt, sizeof tgt, "%.1f °C", target);
        std::snprintf(b, sizeof b,
                      "automation: fan control loop on, regulating the estimated "
                      "die at %s (source %s)",
                      tgt, fan_tc_name(tc));
        log_.note(b);
        return;
    }

    // An explicit `fan.mode = off` hands the fan back before anything else
    // touches it, so a step that turns the loop off does not leave the board
    // holding the last duty the loop commanded.
    if (f.mode == FanPlan::kModeOff && auto_fan_mode_ != 0) {
        auto_fan_mode_ = 0;
        if (probes_.has_fan_loop()) {
            controls_->set_fan_control(FanMode::Off, FanTc::Real, kNaN);
            log_.note("automation: fan control loop off");
        }
    }

    const double want = f.at(t);
    if (want == FanPlan::kUnset) return;
    // Only on change: one I2C write per step, not one per tick.
    if (auto_fan_last_ >= 0.0 && std::fabs(want - auto_fan_last_) < 1e-9) return;
    auto_fan_last_ = want;
    // The panel's handler is what sends `fan <percent>` and logs the applied
    // duty, so nothing is logged twice here beyond why it moved.
    controls_->set_fan_duty(want);
    char b[128];
    // One decimal — see the fan-duty handler: a one-level ramp asks for
    // fractional percentages and %.0f collapses them onto each other.
    std::snprintf(b, sizeof b, "automation: fan -> %.1f %% at %s into the run",
                  want, fmt_mmss(static_cast<int>(t + 0.5)).c_str());
    log_.note(b);
}

// The plan has finished. Optionally hold for `end`, then close the app.
//
// Closing is the point of an unattended session — it releases the devices and
// finalises the CSV — but it must not happen while a worker is still inside a
// vendor SDK call. Killing the app with a card still held is exactly what
// leaves an MX3 session unreclaimed and makes every later launch block in
// memx_fops_open before main(). So this waits for stopping() to clear, and if
// it never does, it says so and stays open rather than closing anyway.
void MainWindow::tick_automation_end() {
    if (auto_plan_.end_seconds < 0.0) return;   // no `end` — stay open

    // The user started something after the plan finished; the app is theirs
    // again and must not close under them.
    if (engine_.active()) {
        auto_end_s_ = 0.0;
        return;
    }
    // The `end` hold is spent still logging, and a plan may want it spent with
    // the fan in a known state — for a thermal study it is the closing half of
    // a bracket whose opening half was the start pause, so the two are only
    // comparable if the fan is doing the same thing in both.
    apply_automation_idle_fan();
    if (engine_.stopping()) {
        auto_stopping_s_ += 1.0;
        if (!auto_stalled_ && auto_stopping_s_ >= kAutoStallSeconds) {
            auto_stalled_ = true;
            log_.note("automation: plan complete but a card has not released "
                      "the device — not closing");
        }
        return;
    }

    auto_end_s_ += 1.0;
    if (auto_end_s_ < auto_plan_.end_seconds) {
        const int left =
            static_cast<int>(auto_plan_.end_seconds - auto_end_s_ + 0.5);
        controls_->set_status(
            "<b>Automation</b> — plan complete. Closing in " + fmt_mmss(left) +
            "\n<small>" + Glib::Markup::escape_text(auto_plan_.path) +
            " · still logging while the cards cool.</small>");
        return;
    }

    log_.note("automation: end delay elapsed — closing");
    auto_done_ = false;          // don't re-enter while the close is in flight
    auto_plan_.enabled = false;

    // Close from an idle callback, NOT from here.
    //
    // close() tears the window down synchronously, so calling it inline left
    // on_tick() running on with destroyed widgets — `gtk_label_set_markup:
    // assertion 'GTK_IS_LABEL (self)' failed` from the status label, then a
    // segfault. Same shape as the exit crash under Known issues: a handler
    // touching a widget that has already died.
    //
    // `closing_` stops the rest of this tick; the idle handler then runs with
    // no tick in flight. Logger is line-buffered, so every row written so far
    // is already on disk regardless of how the process ends.
    closing_ = true;
    Glib::signal_idle().connect_once([this] { close(); });
}

// Step forward, wrapping or finishing according to the plan.
void MainWindow::advance_automation_step() {
    if (auto_step_ + 1 < auto_plan_.steps.size()) {
        ++auto_step_;
        return;
    }
    if (auto_plan_.loop) {
        auto_step_ = 0;
        return;
    }
    auto_done_ = true;
    auto_end_s_ = 0.0;
    log_.note(auto_plan_.end_seconds >= 0.0
                  ? "automation: plan complete — closing after the end delay"
                  : "automation: plan complete");
    controls_->set_status(
        "<b>Automation</b> — plan complete.\n<small>" +
        Glib::Markup::escape_text(auto_plan_.path) + " · " +
        std::to_string(auto_plan_.steps.size()) + " step(s), no loop.</small>");
}

void MainWindow::on_start_stop() {
    // A press while the scope is still coming up cancels the pending run
    // rather than queueing a second one, and hands the instrument back.
    if (!pending_items_.empty()) {
        pending_items_.clear();
        pending_ticks_ = 0;
        if (scope_armed_by_run_) { controls_->set_scope_capture(false);
                                   scope_armed_by_run_ = false; }
        controls_->set_running(false);
        controls_->set_status("Start cancelled while the scope was arming.");
        log_.note("scope arm cancelled before the run started");
        return;
    }
    if (engine_.active()) {
        engine_.stop();          // returns at once; workers are joined off-thread
        controls_->set_running(false);
        run_status_.clear();
        run_items_.clear();
        // Release the instrument so Pico's own software can have it back --
        // but only if this run is what claimed it. A Capture switched on by
        // hand is the user's and is left alone.
        if (scope_armed_by_run_) { controls_->set_scope_capture(false);
                                   scope_armed_by_run_ = false; }
        // CLOSE THE WINDOWS, do not merely blank them. A stopped run leaving
        // four empty black panes on screen is clutter the user then has to
        // dismiss by hand, one per card -- and a blanked window with "Run
        // stopped." in it is indistinguishable at a glance from a live one
        // that has stalled. Start opens whatever the mode and the checkbox
        // call for, so there is nothing here worth keeping open.
        close_stream_views();
        return;                  // on_tick reports "stopping" / "stopped"
    }

    const auto items = controls_->selection();
    if (items.empty()) {
        // Name the End-to-End reason when that is what emptied the selection:
        // "enable at least one accelerator" is advice the user cannot act on
        // when every card is greyed because of the MODEL.
        const std::string blocked = controls_->e2e_block_status();
        controls_->set_status(
            !blocked.empty()
                ? blocked
                : std::string("Nothing to run — select a model and enable at "
                              "least one accelerator that has it compiled."));
        return;
    }

    // Open the Stream view for the mode that fills it -- one window, or one
    // per card, as the checkbox says.
    if (items.front().mode == BenchMode::EndToEnd) start_stream_views(items);

    begin_run(items);
}

void MainWindow::begin_run(const std::vector<BenchItem>& items) {
    // Deliberately no graph reset: the traces are a continuous record across
    // start/stop, so successive runs can be compared against each other on the
    // same axis instead of each one wiping the last.

    // NOTHING IS ARMED FROM HERE ANY MORE. A block used to be requested at
    // Start, with the run deferred until the window opened. `Arm Trigger`
    // replaced that: the event can precede the benchmark, so the window has
    // to be the user's to open, not Start's. See the Arm Trigger handler.
    begin_run_now(items);
}

// The second half of begin_run(), reached either directly (no scope capture
// wanted) or from on_tick() once the capture window is open.
void MainWindow::begin_run_now(const std::vector<BenchItem>& items) {
    engine_.start(items, controls_->target_fps());
    run_items_ = items;   // the engine does not expose these afterwards

    // A staggered start changes what the first seconds of the run measure, and
    // it appears in no <vendor>_cfg column, so it has to be stated here or a
    // finished CSV could not say whether the cards started together.
    if (items.size() > 1 && items.back().start_delay_s > 0.0) {
        std::string order;
        for (const auto& it : items) {
            if (!order.empty()) order += " -> ";
            order += accel_name(it.accel);
        }
        char m[64];
        std::snprintf(m, sizeof m, "stagger start: %.0f s apart, ",
                      items[1].start_delay_s);
        log_.note(std::string(m) + order);
    }
    controls_->set_running(true);

    // Each card carries its own API mode now, so name them individually. A run
    // that mixes modes is legitimate but is NOT a like-for-like comparison, and
    // the status line has to say so rather than let the graphs imply one.
    std::string on;
    bool mixed = false;
    for (const auto& it : items) {
        if (!on.empty()) on += ", ";
        on += std::string(accel_name(it.accel)) + " " + api_mode_name(it.api_mode);
        if (it.api_mode != items.front().api_mode) mixed = true;
    }
    const double t = controls_->target_fps();
    run_status_ = "Running <b>" + Glib::Markup::escape_text(items[0].label) +
                  "</b> on " + Glib::Markup::escape_text(on) + " · " +
                  (t > 0 ? fmt_fps(t) + " fps target" : "max speed");
    if (mixed) {
        run_status_ +=
            "\n<small><b>Mixed API modes</b> — these cards are not directly "
            "comparable with each other.</small>";
    }

    // A card whose SDK has no native call for its mode must still say so —
    // this used to ride in the frame-rate legend, which no longer carries text.
    // Without it the chart would silently imply a parity the APIs don't offer.
    for (const auto& it : items) {
        const char* emu = api_mode_note(it.accel, it.api_mode);
        if (!*emu) continue;
        run_status_ += "\n<small>" + Glib::Markup::escape_text(accel_name(it.accel)) +
                       ": " + Glib::Markup::escape_text(emu) + "</small>";
    }
    controls_->set_status(run_status_);
}

// Apply the Graphs / Accelerators filter by hiding series rather than by
// dropping samples. Hiding is retroactive — the ten minutes already on screen
// disappear too — and a hidden series is left out of the axis calculation, so
// the remaining card gets the whole plot. Masking at push() would have done
// neither.
void MainWindow::apply_graph_filter() {
    const unsigned mask = controls_->graph_accel_mask();
    auto shown = [&](int accel_idx) { return (mask >> accel_idx) & 1u; };

    // Is this device name one of the cards, and is that card shown? A metric
    // belonging to no card at all — an unmapped INA228, the board ambient
    // sensor — has no bit to consult and always stays visible.
    auto device_shown = [&](const std::string& dev) {
        for (int a = 0; a < kAccelCount; ++a)
            if (dev == accel_name(accel_at(a))) return static_cast<bool>(shown(a));
        return true;
    };

    // A PMD2 metric carries its measurement point in the label
    // ("PMD2 ATX12V POWER"); strip the device prefix and the family suffix and
    // what is left is the key the checkboxes are built from. Anything that is
    // not the PMD2 has no checkbox and stays visible.
    auto metric_shown = [&](const MetricInfo& mi) {
        if (!device_shown(mi.device_name)) return false;
        // Instrument switches, from the Telemetry section. INA228 is matched on
        // the label because a mapped shunt carries its CARD's device name; the
        // card filter above has already had its say, so this is an additional
        // gate rather than an alternative one.
        if (mi.label.find("INA228") != std::string::npos)
            return controls_->ina228_shown();
        if (mi.device_name == "POWER-Z") return controls_->powerz_shown();
        if (mi.device_name != "PMD2") return true;
        std::string k = mi.label;
        if (k.rfind(mi.device_name + " ", 0) == 0)
            k = k.substr(mi.device_name.size() + 1);
        return controls_->pmd2_shown(legend_short(k));
    };

    // Telemetry graphs: one series per metric, matched on the owning device,
    // and the legend row for that device hidden with it.
    auto by_device = [&](GraphArea* g, const std::vector<MetricInfo>& m,
                         const std::vector<LegendRow>& rows) {
        if (g) {
            for (size_t i = 0; i < m.size(); ++i)
                g->set_series_visible(static_cast<int>(i), metric_shown(m[i]));
        }
        // The legend follows the traces cell by cell, not row by row. A
        // Telemetry switch hides PART of a row — turning INA228 off takes the
        // shunt cell off a card that keeps its own sensors — so hiding whole
        // rows would either leave a cell describing a trace that is gone, or
        // take away sensors that are still drawn. The head (device name +
        // aggregate) follows the last surviving cell: a name and a "max —"
        // with no entries beside them reads as a fault rather than a filter.
        for (const auto& r : rows) {
            bool any = false;
            for (const auto& c : r.cells) {
                const bool vis =
                    c.metric < static_cast<int>(m.size()) && metric_shown(m[c.metric]);
                if (c.widget) c.widget->set_visible(vis);
                any = any || vis;
            }
            for (Gtk::Widget* w : r.head)
                if (w) w->set_visible(any);
        }
    };
    by_device(power_graph_, probes_.power_metrics(), power_rows_);
    by_device(accum_graph_, probes_.energy_metrics(), accum_rows_);
    by_device(ripple_graph_, probes_.ripple_metrics(), ripple_rows_);
    by_device(vbus_graph_, probes_.voltage_metrics(), vbus_rows_);
    by_device(syspower_graph_, probes_.syspower_metrics(), syspower_rows_);
    by_device(sysvbus_graph_, probes_.sysvoltage_metrics(), sysvbus_rows_);
    by_device(syscurr_graph_, probes_.syscurrent_metrics(), syscurr_rows_);
    by_device(curr_graph_, probes_.current_metrics(), curr_rows_);
    by_device(temp_graph_, probes_.temp_metrics(), temp_rows_);
    by_device(freq_graph_, probes_.freq_metrics(), freq_rows_);
    by_device(airflow_graph_, af_metrics_, airflow_rows_);

    // Benchmark graphs: exactly one series per card, in Accel order, with the
    // legend cell beside it.
    for (AccelSection* sec : {&fps_, &eff_, &energy_}) {
        for (int i = 0; i < kAccelCount; ++i) {
            // graph_accel_mask() already clears the bit for a card absent from
            // the build, so shown(i) is false for one. The explicit check is
            // belt-and-braces: build_accel_section() hid that series once, and
            // a future change to the mask must not silently re-show it here.
            const bool vis = accel_present(accel_at(i)) && shown(i);
            if (sec->graph) sec->graph->set_series_visible(i, vis);
            if (sec->cell[i]) sec->cell[i]->set_visible(vis);
        }
    }
}

// In section order. A graph absent from this list silently keeps whatever the
// controls last left it at, which is how the three System plots went on
// ignoring the Range radios after the POWER-Z and PMD2 sections were added.
std::vector<GraphArea*> MainWindow::all_graphs() {
    std::vector<GraphArea*> v;
    for (GraphArea* g : {sysvbus_graph_, syscurr_graph_, syspower_graph_,
                         vbus_graph_, curr_graph_, power_graph_, accum_graph_,
                         ripple_graph_, temp_graph_, freq_graph_, airflow_graph_,
                         fps_.graph, eff_.graph, energy_.graph}) {
        if (g) v.push_back(g);
    }
    return v;
}

// Hiding the Paned's start child is enough: GtkPaned gives the whole area to
// the remaining child and drops the handle. Detaching the child instead would
// re-parent live widgets and reset set_position(). Here the start child IS the
// panel; the sibling wraps it in a Box and hides that (see its side_).
void MainWindow::set_panel_visible(bool on) {
    if (controls_) controls_->set_visible(on);
}

// Every graph shares one Values Range setting: mixing modes between graphs
// would make the plots answer different questions at the same moment.
void MainWindow::apply_range_mode() {
    const auto m = controls_->range_mode();
    for (GraphArea* g : all_graphs()) g->set_range_mode(m);
}

// Likewise one Time Range for all of them — two plots on different time scales
// cannot be read against each other, which is the whole point of stacking them.
void MainWindow::apply_time_range() {
    const bool automatic = controls_->time_range_auto();
    const int span = std::min(controls_->time_range_minutes() * 60, kMaxSpanSeconds);
    for (GraphArea* g : all_graphs()) {
        if (automatic) g->set_auto_time_span(true);
        else           g->set_time_span(span);
    }
}

bool MainWindow::on_tick() {
    const std::int64_t now = g_get_monotonic_time();
    const double dt = std::max(1e-3, (now - last_time_us_) / 1e6);
    last_time_us_ = now;

    poll_downloads();
    probes_.poll();

    // Telemetry -> PicoScope -> `with benchmark`: the run was deferred at Start
    // so the scope could claim the instrument first. Begin it the moment the
    // probe reports capturing -- or give up waiting and run anyway, because a
    // refused claim (Pico's own software holding the scope) must not silently
    // swallow the run the user asked for. Either way the CSV says which it was.
    // Stage two: the block was requested; start the run once its window is
    // open. See begin_run() for why the request alone is not enough.
    if (!opening_items_.empty()) {
        const bool open = probes_.scope_block_generation() != scope_block_gen_;
        if (open || ++opening_ticks_ >= kScopeOpenTicks) {
            const auto items = opening_items_;
            opening_items_.clear();
            opening_ticks_ = 0;
            if (!open) log_.note("scope block window never opened — starting anyway");
            begin_run_now(items);
        }
    }
    if (!pending_items_.empty()) {
        const bool live = probes_.scope_capturing();
        if (live || ++pending_ticks_ >= kScopeArmTicks) {
            const auto items = pending_items_;
            pending_items_.clear();
            log_.note(live ? "scope armed; starting the benchmark"
                           : "scope did not come up in time — starting the "
                             "benchmark without it");
            pending_ticks_ = 0;
            begin_run(items);
        }
    }

    // A hidden trace must not reach a legend aggregate. The Graphs and
    // Telemetry filters both hide series, so without this a row could report
    // "max 3.5 W" from a shunt whose cell and trace are both off screen. The
    // graph's own visibility is the single source of truth, so this answers for
    // every filter at once; a null graph (a section not built on this host)
    // counts everything.
    auto counted = [](GraphArea* g, int k) {
        return !g || g->series_visible(k);
    };

    // Watts per accelerator, for the efficiency figures. NaN = no sensor.
    double watts[kAccelCount];
    for (int i = 0; i < kAccelCount; ++i) {
        watts[i] = probes_.power_for_device(accel_name(accel_at(i)));
    }

    engine_.sample(dt, watts);

    // Fold the engine's per-run series onto the fixed per-accelerator series.
    // An accelerator with no active run stays at 0 — an idle card really is
    // doing zero frames per second.
    std::vector<double> fps(kAccelCount, 0.0);
    std::vector<double> eff(kAccelCount, 0.0);
    std::vector<double> jpf(kAccelCount, 0.0);  // millijoules per frame
    // Failures used to live in the frame-rate legend; that text is gone, so
    // collect them for the status line instead. A card silently sitting at 0
    // with no explanation is how a broken model looks exactly like a slow one.
    std::vector<std::string> problems;

    for (const auto& s : engine_.series()) {
        const int a = accel_index(s.accel);
        fps[a] = s.fps;
        eff[a] = s.fps_per_w;
        jpf[a] = s.joules_per_frame * 1000.0;  // SI joules -> mJ for display
        if (s.state == BenchEngine::State::Failed) {
            problems.push_back(std::string(accel_name(s.accel)) + ": " + s.error);
        } else if (s.state == BenchEngine::State::Loading) {
            problems.push_back(std::string(accel_name(s.accel)) + ": loading…");
        } else if (s.state == BenchEngine::State::Waiting) {
            problems.push_back(std::string(accel_name(s.accel)) +
                               ": waiting for its turn (stagger)…");
        }
    }

    // Start stays disabled until the previous run's workers are actually gone.
    controls_->set_busy(engine_.stopping());

    tick_automation();
    // Automation has asked to close: stop the tick here and touch nothing
    // further. Everything below this point drives widgets, and the window is
    // about to be torn down.
    if (closing_) return false;

    if (engine_.active()) {
        std::string text = run_status_;
        for (const auto& p : problems) {
            text += "\n<small>" + Glib::Markup::escape_text(p) + "</small>";
        }
        controls_->set_status(text);
    } else if (engine_.stopping()) {
        // A card wedged inside a vendor SDK call can sit here indefinitely —
        // but the window stays live, which is the whole point of the change.
        std::string text =
            "Stopping — waiting for the device to release…\n"
            "<small>The window stays responsive; a card that never returns "
            "leaves its worker behind rather than freezing the app.</small>";
        if (auto_stalled_) {
            text += "\n<small><b>Automation stalled</b> — no further run can "
                    "start until this card releases the device (" +
                    fmt_mmss(static_cast<int>(auto_stopping_s_)) +
                    " so far). Restarting the app will need "
                    "<tt>systemctl restart mxa-manager</tt> if it was "
                    "MemryX.</small>";
        }
        controls_->set_status(text);
    }

    fps_.graph->push(fps);
    eff_.graph->push(eff);
    energy_.graph->push(jpf);
    // A hidden card has no legend labels; its slot in the pushed vectors still
    // exists (and stays 0) so the series count never changes.
    for (int i = 0; i < kAccelCount; ++i) {
        if (fps_.value[i]) fps_.value[i]->set_text(fmt_fps(fps[i]));
        if (eff_.value[i]) eff_.value[i]->set_text(fmt_eff(eff[i]));
        if (energy_.value[i]) energy_.value[i]->set_text(fmt_eff(jpf[i]));
    }

    const auto& tv = probes_.temp_values();
    if (!tv.empty() && static_cast<int>(tv.size()) == temp_graph_->series_count()) {
        temp_graph_->push(tv);
        for (size_t i = 0; i < temp_values_.size() && i < tv.size(); ++i)
            temp_values_[i]->set_text(fmt_temp(tv[i]));
        for (const auto& a : temp_agg_labels_) {
            // MAX, not mean: a card's sensors sit on different dies and the
            // hottest one is what throttles or trips. Averaging four sensors
            // buries a single die running 20 C above its neighbours, which is
            // exactly the case the row exists to surface. Power's row already
            // uses max for the same reason.
            double hottest = 0.0;
            int cnt = 0;
            for (int k = a.start;
                 k < a.start + a.count && k < static_cast<int>(tv.size()); ++k) {
                if (!counted(temp_graph_, k)) continue;
                if (!std::isnan(tv[k])) {
                    if (!cnt || tv[k] > hottest) hottest = tv[k];
                    ++cnt;
                }
            }
            a.label->set_text(cnt ? "max " + fmt_temp(hottest) : "max —");
        }
    }

    const auto& fv = probes_.freq_values();
    if (!fv.empty() && static_cast<int>(fv.size()) == freq_graph_->series_count()) {
        freq_graph_->push(fv);
        for (size_t i = 0; i < freq_values_.size() && i < fv.size(); ++i)
            freq_values_[i]->set_text(fmt_freq(fv[i]));
        for (const auto& a : freq_avg_labels_) {
            double sum = 0.0;
            int cnt = 0;
            for (int k = a.start;
                 k < a.start + a.count && k < static_cast<int>(fv.size()); ++k) {
                if (!counted(freq_graph_, k)) continue;
                if (!std::isnan(fv[k])) { sum += fv[k]; ++cnt; }
            }
            a.label->set_text(cnt ? "avg " + fmt_freq(sum / cnt) : "avg —");
        }
    }

    // Airflow. Max aggregate: with several sensors the question is whether ANY
    // air is moving past a part, and a mean would dilute one live duct.
    // The aggregate is over airflow only — a max across m/s, rpm and % would
    // be meaningless.
    const auto& afv = probes_.airflow_values();
    {
        const auto& fnv = probes_.fan_values();
        const int n = static_cast<int>(af_src_.size());
        std::vector<double> raw(n), plot(n);
        std::vector<bool> is_air(n);
        for (int i = 0; i < n; ++i) {
            const auto [fan, k] = af_src_[i];
            const auto& src = fan ? fnv : afv;
            raw[i] = k < static_cast<int>(src.size()) ? src[k] : std::nan("");
            const std::string& unit = af_metrics_[i].unit;
            is_air[i] = !fan;
            plot[i] = !fan ? raw[i] : unit == "rpm" ? raw[i] / 1000.0 : raw[i] / 10.0;
        }
        if (airflow_graph_ && n > 0 && n == airflow_graph_->series_count()) {
            airflow_graph_->push(plot);
            for (int i = 0; i < n && i < static_cast<int>(airflow_values_.size()); ++i) {
                std::string t = "—";
                if (is_air[i]) {
                    t = fmt_mps(raw[i]);
                } else if (!std::isnan(raw[i])) {
                    char b[24];
                    std::snprintf(b, sizeof b, af_metrics_[i].unit == "rpm"
                                                   ? "%.0f rpm" : "%.0f %%", raw[i]);
                    t = b;
                }
                airflow_values_[i]->set_text(t);
            }
            for (const auto& a : airflow_max_labels_) {
                double hi = -std::numeric_limits<double>::infinity();
                for (int k = a.start; k < a.start + a.count && k < n; ++k) {
                    if (!is_air[k] || !counted(airflow_graph_, k)) continue;
                    if (!std::isnan(raw[k]) && raw[k] > hi) hi = raw[k];
                }
                a.label->set_text(std::isinf(hi) ? (a.count && !is_air[a.start] ? "" : "max —")
                                                 : "max " + fmt_mps(hi));
            }
        }
        // Seed the panel's duty control from the board, once.
        for (int i = 0; i < n; ++i)
            if (!is_air[i] && af_metrics_[i].unit == "%" && !std::isnan(raw[i])) {
                controls_->set_fan_duty_readback(raw[i]);
                break;
            }
    }

    // What the board's control loop is doing. Read-only and every tick: the
    // panel shows the loop's own state rather than what it was last told, so a
    // loop that saturates or faults says so without anyone asking.
    if (probes_.has_fan_loop())
        controls_->set_fan_loop_status(probes_.fan_control_status());
    if (probes_.has_scope()) {
        // Reports whether the claim is actually HELD, not what was asked for:
        // a refused open leaves the box ticked while the scope belongs to
        // another program, and the box alone would then be a lie. The probe's
        // own note carries the reason and reaches the log through the sink.
        // THE PROBE'S OWN NOTE WINS. This line used to be a hard-coded
        // "streaming at 1 MS/s" keyed only on scope_capturing(), which meant
        // it overwrote `armed: …`, `TRIGGERED …` and every refusal within one
        // tick — so a scope sitting armed and waiting looked exactly like one
        // streaming, which is precisely the indication this row exists to
        // give. Seen 2026-12-06 13:15: the CSV recorded the arming, the
        // status line never showed it.
        const std::string sn = probes_.scope_note();
        controls_->set_scope_status(
            !sn.empty() ? sn
                        : (probes_.scope_capturing()
                               ? "streaming at 1 MS/s"
                               : "idle — scope free for other software"));
    }

    const auto& pv = probes_.power_values();
    if (!pv.empty() && static_cast<int>(pv.size()) == power_graph_->series_count()) {
        power_graph_->push(pv);
        for (size_t i = 0; i < power_values_.size() && i < pv.size(); ++i)
            power_values_[i]->set_text(fmt_power(pv[i]));
        for (const auto& a : power_max_labels_) {
            double best = std::nan("");
            for (int k = a.start;
                 k < a.start + a.count && k < static_cast<int>(pv.size()); ++k) {
                if (!counted(power_graph_, k)) continue;
                if (!std::isnan(pv[k]) && (std::isnan(best) || pv[k] > best))
                    best = pv[k];
            }
            a.label->set_text(std::isnan(best) ? "max —" : "max " + fmt_power(best));
        }
    }

    // Accumulated energy. The row aggregate is a SUM, not the max power uses or
    // the mean temperature uses: these are additive quantities, so a card whose
    // rail is split across two shunts should report the total it drew.
    const auto& jvv = probes_.energy_values();
    if (accum_graph_ && !jvv.empty() &&
        static_cast<int>(jvv.size()) == accum_graph_->series_count()) {
        accum_graph_->push(jvv);
        for (size_t i = 0; i < accum_values_.size() && i < jvv.size(); ++i)
            accum_values_[i]->set_text(fmt_joules(jvv[i]));
        for (const auto& a : accum_sum_labels_) {
            double sum = 0.0;
            int cnt = 0;
            for (int k = a.start;
                 k < a.start + a.count && k < static_cast<int>(jvv.size()); ++k) {
                if (!counted(accum_graph_, k)) continue;
                if (!std::isnan(jvv[k])) { sum += jvv[k]; ++cnt; }
            }
            a.label->set_text(cnt ? "total " + fmt_joules(sum) : "total —");
        }
    }

    // System voltage. Min aggregate, like the accelerator rail: a supply
    // problem shows up as the lowest excursion, and a mean hides a brown-out.
    const auto& svv = probes_.sysvoltage_values();
    if (sysvbus_graph_ && !svv.empty() &&
        static_cast<int>(svv.size()) == sysvbus_graph_->series_count()) {
        sysvbus_graph_->push(svv);
        for (size_t i = 0; i < sysvbus_values_.size() && i < svv.size(); ++i)
            sysvbus_values_[i]->set_text(fmt_volts(svv[i]));
        for (const auto& a : sysvbus_min_labels_) {
            double lo = std::numeric_limits<double>::infinity();
            for (int k = a.start;
                 k < a.start + a.count && k < static_cast<int>(svv.size()); ++k)
                if (!std::isnan(svv[k]) && svv[k] < lo) lo = svv[k];
            a.label->set_text(std::isinf(lo) ? "min —" : "min " + fmt_volts(lo));
        }
    }

    // System current. Max by magnitude, matching the accelerator current.
    const auto& scv = probes_.syscurrent_values();
    if (syscurr_graph_ && !scv.empty() &&
        static_cast<int>(scv.size()) == syscurr_graph_->series_count()) {
        syscurr_graph_->push(scv);
        for (size_t i = 0; i < syscurr_values_.size() && i < scv.size(); ++i)
            syscurr_values_[i]->set_text(fmt_amps(scv[i]));
        for (const auto& a : syscurr_absmax_labels_) {
            double hi = 0.0;
            bool any = false;
            for (int k = a.start;
                 k < a.start + a.count && k < static_cast<int>(scv.size()); ++k)
                if (!std::isnan(scv[k]) && std::fabs(scv[k]) > std::fabs(hi)) {
                    hi = scv[k]; any = true;
                }
            a.label->set_text(any ? "max " + fmt_amps(hi) : "max —");
        }
    }

    // System power. Max aggregate, like Power — the question is peak board
    // draw, and a mean would hide the excursion that matters.
    const auto& spv = probes_.syspower_values();
    if (syspower_graph_ && !spv.empty() &&
        static_cast<int>(spv.size()) == syspower_graph_->series_count()) {
        syspower_graph_->push(spv);
        for (size_t i = 0; i < syspower_values_.size() && i < spv.size(); ++i)
            syspower_values_[i]->set_text(fmt_power(spv[i]));
        for (const auto& a : syspower_max_labels_) {
            double hi = -std::numeric_limits<double>::infinity();
            for (int k = a.start;
                 k < a.start + a.count && k < static_cast<int>(spv.size()); ++k) {
                if (!counted(syspower_graph_, k)) continue;
                if (!counted(syscurr_graph_, k)) continue;
                if (!counted(sysvbus_graph_, k)) continue;
                if (!std::isnan(spv[k]) && spv[k] > hi) hi = spv[k];
            }
            a.label->set_text(std::isinf(hi) ? "max —" : "max " + fmt_power(hi));
        }
    }

    // Scope channels, in volts -- the unit the probe publishes and the CSV
    // already carries, so nothing is scaled here. A NaN stays NaN so
    // capture-off reads as a gap.
    {
        const auto& rv = probes_.ripple_values();
        if (ripple_graph_ && !rv.empty() &&
            static_cast<int>(rv.size()) == ripple_graph_->series_count()) {
            std::vector<double> mv(rv.begin(), rv.end());
            ripple_graph_->push(mv);
            for (size_t i = 0; i < ripple_values_.size() && i < mv.size(); ++i) {
                char b[24];
                if (std::isnan(mv[i])) std::snprintf(b, sizeof b, "—");
                else std::snprintf(b, sizeof b, "%.3f V", mv[i]);
                ripple_values_[i]->set_text(b);
            }
            for (const auto& a : ripple_min_labels_) {
                double lo = std::numeric_limits<double>::infinity();
                for (int k = a.start;
                     k < a.start + a.count && k < static_cast<int>(mv.size()); ++k) {
                    if (!counted(ripple_graph_, k)) continue;
                    if (!std::isnan(mv[k]) && mv[k] < lo) lo = mv[k];
                }
                char b[24];
                if (std::isinf(lo)) std::snprintf(b, sizeof b, "min —");
                else std::snprintf(b, sizeof b, "min %.3f V", lo);
                a.label->set_text(b);
            }
        }
    }

    // Bus voltage. The row aggregate is the MINIMUM, not power's max or
    // temperature's mean: a supply problem shows up as the lowest excursion,
    // and averaging it away is exactly how a brown-out stays invisible.
    const auto& uvv = probes_.voltage_values();
    if (vbus_graph_ && !uvv.empty() &&
        static_cast<int>(uvv.size()) == vbus_graph_->series_count()) {
        vbus_graph_->push(uvv);
        for (size_t i = 0; i < vbus_values_.size() && i < uvv.size(); ++i)
            vbus_values_[i]->set_text(fmt_volts(uvv[i]));
        for (const auto& a : vbus_min_labels_) {
            double lo = std::numeric_limits<double>::infinity();
            for (int k = a.start;
                 k < a.start + a.count && k < static_cast<int>(uvv.size()); ++k) {
                if (!counted(vbus_graph_, k)) continue;
                if (!std::isnan(uvv[k]) && uvv[k] < lo) lo = uvv[k];
            }
            a.label->set_text(std::isinf(lo) ? "min —" : "min " + fmt_volts(lo));
        }
    }

    // Current. The row aggregate is the PEAK BY MAGNITUDE, shown with its sign:
    // draw reads negative on this rig, so a plain max would report the quietest
    // moment and a plain min would be right only by accident of the wiring.
    const auto& avv = probes_.current_values();
    if (curr_graph_ && !avv.empty() &&
        static_cast<int>(avv.size()) == curr_graph_->series_count()) {
        curr_graph_->push(avv);
        for (size_t i = 0; i < curr_values_.size() && i < avv.size(); ++i)
            curr_values_[i]->set_text(fmt_amps(avv[i]));
        for (const auto& a : curr_absmax_labels_) {
            double peak = 0.0;
            bool any = false;
            for (int k = a.start;
                 k < a.start + a.count && k < static_cast<int>(avv.size()); ++k) {
                if (!counted(curr_graph_, k)) continue;
                if (std::isnan(avv[k])) continue;
                if (!any || std::fabs(avv[k]) > std::fabs(peak)) peak = avv[k];
                any = true;
            }
            a.label->set_text(any ? "peak " + fmt_amps(peak) : "peak —");
        }
    }

    // --- CSV row, last thing in the tick -------------------------------------
    // Deliberately outside the three `size() == series_count()` guards above:
    // those silently skip a graph push on a size mismatch, and the log must not
    // inherit that skip.
    if (log_.enabled()) {
        // bench_state: `starting` while a run is active but a card is still
        // loading its model, `stopping` while a wedged worker is being reaped.
        std::string state = "idle";
        if (engine_.active()) {
            state = "running";
            for (const auto& s2 : engine_.series())
                if (s2.state == BenchEngine::State::Loading ||
                    s2.state == BenchEngine::State::Waiting) { state = "starting"; break; }
        } else if (engine_.stopping()) {
            state = "stopping";
        } else if (!engine_.series().empty()) {
            state = "stopped";
        }
        if (state != last_bench_state_) {
            if (!last_bench_state_.empty())
                log_.note("benchmark " + last_bench_state_ + " -> " + state);
            last_bench_state_ = state;
        }

        // Per-card config: Series::detail is the runner's own describe(), the
        // authoritative record of what actually ran. Nothing else in the app
        // reads it — the log is its first consumer.
        std::vector<std::string> cfg(kAccelCount);
        for (const auto& it : run_items_) {
            const int i = accel_index(it.accel);
            if (i >= 0 && i < kAccelCount)
                cfg[i] = std::string(api_mode_name(it.api_mode)) + " · depth " +
                         std::to_string(it.depth);
        }
        for (const auto& s2 : engine_.series()) {
            const int i = accel_index(s2.accel);
            if (i >= 0 && i < kAccelCount && !s2.detail.empty()) cfg[i] = s2.detail;
        }

        // A failure repeats in Series::error every tick; log the transition only.
        for (const auto& s2 : engine_.series()) {
            const int i = accel_index(s2.accel);
            if (i < 0 || i >= kAccelCount) continue;
            if (s2.error != last_error_[i]) {
                last_error_[i] = s2.error;
                if (!s2.error.empty())
                    log_.note(std::string(accel_name(s2.accel)) + ": " + s2.error);
            }
        }

        std::vector<double> telem;
        telem.reserve(tv.size() + pv.size() + fv.size());
        telem.insert(telem.end(), tv.begin(), tv.end());
        telem.insert(telem.end(), pv.begin(), pv.end());
        telem.insert(telem.end(), fv.begin(), fv.end());
        // Must stay in step with the `add()` order where the columns were
        // declared — Logger fixes its width at open and silently drops extras.
        const auto& jv = probes_.energy_values();
        const auto& qv = probes_.charge_values();
        const auto& uv = probes_.voltage_values();
        const auto& sv = probes_.sysvoltage_values();
        const auto& sc = probes_.syscurrent_values();
        const auto& sp = probes_.syspower_values();
        telem.insert(telem.end(), jv.begin(), jv.end());
        telem.insert(telem.end(), qv.begin(), qv.end());
        telem.insert(telem.end(), uv.begin(), uv.end());
        telem.insert(telem.end(), sv.begin(), sv.end());
        telem.insert(telem.end(), sc.begin(), sc.end());
        telem.insert(telem.end(), sp.begin(), sp.end());
        const auto& av = probes_.current_values();
        telem.insert(telem.end(), av.begin(), av.end());
        telem.insert(telem.end(), afv.begin(), afv.end());
        const auto& fnv = probes_.fan_values();
        telem.insert(telem.end(), fnv.begin(), fnv.end());
        const auto& ctv = probes_.ctl_values();
        telem.insert(telem.end(), ctv.begin(), ctv.end());
        const auto& rpv = probes_.ripple_values();
        telem.insert(telem.end(), rpv.begin(), rpv.end());

        Logger::Row row;
        row.telemetry = &telem;
        row.bench_state = state;
        row.bench_model = run_items_.empty() ? std::string() : run_items_.front().label;
        // How the run was measured, and from what. Both are per RUN -- every
        // item carries the same pair -- so the first item answers for all of
        // them. WITHOUT THESE TWO COLUMNS A FINISHED CSV CANNOT SAY WHICH MODE
        // IT WAS, and a Model-only rate and an End-to-End rate are not the
        // same measurement: they were being compared by eye from the input
        // shape in <vendor>_cfg, which is an inference and not a reading.
        // Empty between runs, exactly like bench_model.
        if (!run_items_.empty()) {
            row.bench_mode = bench_mode_name(run_items_.front().mode);
            // A cascade in End-to-End runs stages_.front() on every runner and
            // nothing else, so the row is the detector's rate, not the chain's.
            // Said in the column rather than left to the reader: `bench_model`
            // carries the pipeline's name either way.
            if (run_items_.front().e2e_stage0) row.bench_mode += " (stage 0)";
            row.bench_source = source_label(run_items_.front().source);
        }
        row.target_fps = engine_.target_fps();
        row.cfg = &cfg;
        row.fps = &fps;
        row.fps_per_w = &eff;
        row.mj_per_frame = &jpf;
        log_.write_row(row);
    }

    return true;
}

void MainWindow::on_about() {
    if (!about_ready_) {
        about_ready_ = true;
        about_dialog_.add_css_class("mb-about");
        about_dialog_.set_transient_for(*this);
        about_dialog_.set_modal(true);
        about_dialog_.set_hide_on_close(true);
        about_dialog_.set_program_name(kTitle);
        about_dialog_.set_version("0.01");
        about_dialog_.set_comments(
            "Benchmarks edge-AI NPUs and charts the frame rate, power and "
            "energy efficiency they achieve.");
        about_dialog_.set_copyright("© 2026 Mario Bergeron");
        about_dialog_.set_license_type(Gtk::License::APACHE_2_0);
        about_dialog_.set_website("https://mariobergeron.com");
        about_dialog_.set_website_label("mariobergeron.com");
        try {
            about_dialog_.set_logo(Gdk::Texture::create_from_resource(
                "/com/mariobergeron/mbbenchmark/M_benchmarking.png"));
        } catch (const Glib::Error& e) {
            g_warning("about logo: %s", e.what());
        }
    }
    about_dialog_.set_visible(true);
}
