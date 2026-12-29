// The left-hand benchmark controls: what to run, how fast, and on which cards.
//
// Two tabs — individual models and multi-inference pipelines — each a
// single-selection list. One subject is benchmarked at a time, on every enabled
// accelerator that supports it, which is what keeps the per-card numbers
// meaningful: two models sharing a card would split its throughput and its
// watts, and neither FPS/W nor frames/joule would mean anything per model.
#pragma once

#include <gtkmm/box.h>
#include <gtkmm/button.h>
#include <gtkmm/checkbutton.h>
#include <gtkmm/comboboxtext.h>
#include <gtkmm/entry.h>
#include <gtkmm/grid.h>
#include <gtkmm/label.h>
#include <gtkmm/listbox.h>
#include <gtkmm/notebook.h>
#include <gtkmm/spinbutton.h>

#include <string>

#include "Probes.h"   // FanMode / FanSrc / FanControlStatus
#include <map>
#include <vector>

#include "Automation.h"
#include "Bench.h"
#include "Catalog.h"
#include "GraphArea.h"

class ControlPanel : public Gtk::Box {
public:
    explicit ControlPanel(const Catalog& catalog);
    ~ControlPanel() override;

    // Fired when the Start / Stop button is pressed.
    sigc::signal<void()>& signal_start_stop() { return sig_start_stop_; }

    // The currently selected subject resolved into one item per enabled,
    // supported accelerator. Empty when nothing runnable is selected.
    std::vector<BenchItem> selection() const;

    // How much work is in the timed loop. Per run, not per card -- there is
    // one input source, so every item in a run carries the same value.
    BenchMode bench_mode() const;
    // Where the bytes come from, resolved from the Source radios. A camera is
    // identified by bus_info, never by /dev/videoN.
    SourceSpec bench_source() const;

    // One Stream window per card, instead of every card's boxes overlaid on
    // one. Only meaningful in End-to-End, which is the only mode that draws
    // anything; the checkbox greys in Model-only.
    bool stream_per_card() const;

    // Why the current selection cannot be run End-to-End, as a ready-to-show
    // status line (Pango markup), or "" when it can -- including whenever the
    // mode is Model-only, which imposes no such requirement.
    //
    // Exposed because the idle status line lives in MainWindow and is rewritten
    // every tick: the panel sets this the instant the mode or the model
    // changes, and MainWindow re-asserts THE SAME STRING afterwards instead of
    // overwriting it with "Idle - select a model and press Start."
    std::string e2e_block_status() const;

    // Which class-name list the selected subject's indices mean (`labels =`),
    // for the Stream overlay. Empty when it has none. A one-line accessor
    // rather than exposing current_subject(), which is private because every
    // other consumer wants a BenchItem and not a catalog row.
    std::string label_set() const;
    // Re-enumerate USB cameras and repopulate the combo, keeping the current
    // choice when that camera is still present. Called at construction and
    // from the Refresh button -- a camera plugged in after launch is the
    // normal case, and nothing else here would notice it.
    void refresh_cameras();

    // Target frame rate, or <= 0 for "max speed".
    double target_fps() const;
    // Seconds between successive cards' starts; 0 when Stagger is off.
    double stagger_seconds() const;

    // Which inference API a given card should drive. Per card: the SDKs are not
    // symmetric, so a single global choice offered modes that do not exist.
    // Cards without both modes always report the one they have.
    ApiMode api_mode(Accel a) const;

    // How many frames a given card keeps in flight. Per card: the mechanism
    // differs per vendor and so does the useful range (Axelera's only knob is a
    // boolean, so it tops out at 2).
    int depth(Accel a) const;

    // Push an automation step's settings into the controls, so `selection()`
    // then builds exactly the run the plan asked for. Deliberately drives the
    // *widgets* rather than a parallel state: the panel keeps showing what is
    // actually running, and there is still only one source of truth.
    void apply_automation_settings(const AutomationSettings& s);

    // Select a subject by its catalog id, for --automation. Returns false if
    // no row has that id or no card can run it. Ids rather than display names:
    // ids are what a config file can carry without quoting.
    bool select_subject_by_id(const std::string& id, bool is_pipeline);

    // How every graph's axis top should respond to its data.
    GraphArea::RangeMode range_mode() const;

    // Which cards' traces to draw — any subset, all ticked by default. Bit i
    // (in Accel order) set means that card is shown. This is the SAME switch
    // that decides what a run targets: the Accelerators section's Enabled, one
    // control for both. There used to be a second row of checkboxes under
    // Graphs; it was removed 2026-09-18 because two per-card checkbox sets, both
    // under a heading reading "Accelerators", could not be told apart.
    unsigned graph_accel_mask() const;
    // Fired when the Values Range radios change, so the graphs re-scale
    // immediately rather than at the next tick.
    sigc::signal<void()>& signal_range_mode_changed() { return sig_range_mode_; }
    // How much wall-clock time the graphs show. Auto means "whatever has been
    // collected", which is what makes a young session visible at all: a fixed
    // window anchors the newest sample at the right edge, so a minute of data
    // in a ten-minute window is a stub in the last tenth of the plot.
    bool time_range_auto() const { return time_auto_.get_active(); }
    int time_range_minutes() const { return time_minutes_.get_value_as_int(); }
    sigc::signal<void()>& signal_time_range_changed() { return sig_time_range_; }
    // Fired when the graph accelerator filter changes.
    sigc::signal<void()>& signal_graph_filter_changed() { return sig_graph_filter_; }
    // Legends ("palettes") shown under each graph. Purely a display toggle:
    // values keep updating and nothing is dropped from the axis.
    bool legends_shown() const { return show_legends_.get_active(); }
    sigc::signal<void()>& signal_legends_changed() { return sig_legends_; }
    // PMD2 per-measurement filter. The names come from Probes after
    // discover() — ControlPanel has no way to know them itself, and a host
    // with no PMD2 gets no row at all.
    //
    // Three tiers, laid out one per line so the row reads as the hierarchy it
    // is: `Enable` and the board total, then the group subtotals, then the
    // individual rails wrapped at kMaxPmd2PerRow. MainWindow derives the split
    // from the metrics; see its comment for how.
    void set_pmd2_measurements(const std::vector<std::string>& total,
                               const std::vector<std::string>& groups,
                               const std::vector<std::string>& rails);
    bool pmd2_shown(const std::string& measurement) const;

    // The other two instruments in the Telemetry section. Each is a master
    // switch only — they publish a handful of series apiece, where the PMD2
    // publishes 34 and earns per-measurement boxes. A row appears only where
    // the instrument was actually found, so no control sits dead.
    void set_ina228_present(bool present);
    void set_powerz_present(bool present);
    bool ina228_shown() const { return ina228_enabled_.get_active(); }
    bool powerz_shown() const { return powerz_enabled_.get_active(); }

    // The PicoScope row. It is spelled `Capture`, NOT `Enabled`, and that is
    // deliberate: in this section `Enabled` means a pure view filter that hides
    // traces and drops nothing, and a fourth switch using the same word for a
    // hardware action would be the same confusion as the two rival
    // "Accelerators" checkbox sets that had to be merged in 2026-09-18. This
    // one ACTS, like the Fan rows below it — ps5000OpenUnit() claims the scope
    // for this process alone, so while it is on, Pico's own GUI cannot see the
    // instrument at all.
    //
    // Default OFF, so launching the app never quietly takes the scope away.
    // Nothing is seeded from hardware, unlike the fan duty: seeding would mean
    // opening the device to ask, which is the very thing the switch gates.
    void set_scope_present(bool present);
    void set_scope_status(const std::string& text);
    bool scope_capture() const { return scope_capture_.get_active(); }
    sigc::signal<void(bool)>& signal_scope_capture_changed() {
        return sig_scope_capture_;
    }

    // `With benchmark` arms the capture from Start and releases it on Stop.
    // It is an OPT-IN rather than the new behaviour of Start, because the
    // reason Capture defaults off is that this process claims the instrument
    // and Pico's own software then cannot see it at all -- making every run
    // take the scope would break driving the two side by side, which is how
    // the waveform captures were taken in the first place.
    bool scope_follow_run() const { return scope_follow_run_.get_active(); }
    // Ticking it POWERS THE INSTRUMENT UP THERE AND THEN. ps5000OpenUnit()
    // measures 4.0 s on this part -- it is the whole of the delay, and every
    // call after it is milliseconds -- so leaving it until Start would put
    // four seconds between the button and the capture. Ticking this is the
    // user saying "I am about to run", which is the right moment to pay it.
    sigc::signal<void(bool)>& signal_scope_follow_changed() {
        return sig_scope_follow_;
    }
    // Drives the WIDGET, so the toggle handler runs and the single path to
    // probes_ is the same one a click takes. Setting probes_ directly here
    // would leave the switch showing the opposite of what the hardware does.
    void set_scope_capture(bool on) { scope_capture_.set_active(on); }

    // Seed the trigger row from whatever the config supplied, WITHOUT
    // emitting: the row must show what the probe was configured with rather
    // than overwrite it with a widget default at startup. Same rule the Fan
    // row follows for the board's own duty.
    void set_scope_trigger(int ch, double volts, bool below, double us);
    sigc::signal<void(int, double, bool, double)>& signal_scope_trigger_changed() {
        return sig_scope_trigger_;
    }

    // Fan duty for an RA6M5 board's EMC2101. Unlike the switches above this
    // one ACTS: each change sends `fan <percent>` to the board. The row is
    // hidden until MainWindow finds a board with a fan.
    //
    // The spin starts at whatever the board reports, not at a default: the
    // firmware keeps its duty across host disconnects, so a fan already
    // running from the last session must not be stopped by opening the app.
    // set_fan_duty_readback() takes the first valid reading and then stops
    // listening — after that the control is the user's, and the readback is
    // what the graph shows.
    void set_fan_present(bool present);
    void set_fan_duty_readback(double pct);
    // Set the duty as if the user had typed it: the spin moves and the normal
    // handler sends `fan <percent>`, so there is one path to the hardware and
    // the panel always shows what the board was last told. Automation uses it.
    // It also ends the readback sync, for the reason a user change does — from
    // here on the plan owns the duty, not the board's own idea of it.
    void set_fan_duty(double pct);
    sigc::signal<void(double)>& signal_fan_duty_changed() { return sig_fan_duty_; }

    // The RA6M5's on-board thermal control loop. Shown only when the board's
    // firmware has one (>= 0.5.0); `set_fan_loop_present()` reveals the row.
    //
    // While a mode is active the DUTY SPIN IS GREYED, because the firmware
    // refuses `fan <pct>` then — one writer at a time. The status label shows
    // what the loop is doing, refreshed from the board's own readback.
    void set_fan_loop_present(bool present);
    void set_fan_loop_status(const FanControlStatus& s);
    // Apply a configuration as if the user had chosen it, so the widgets keep
    // showing what is actually in force and there stays one path to the board.
    // Automation uses it.
    void set_fan_control(FanMode m, FanTc tc, double target);
    sigc::signal<void(FanMode, FanTc, double)>& signal_fan_control_changed() {
        return sig_fan_ctl_;
    }

private:
    // Reads the three widgets, greys whatever the chosen mode makes
    // meaningless, and emits once. One place so the widgets and the board can
    // never disagree about what was asked for.
    void emit_fan_control();
    // Greys whatever the current selection makes meaningless, and EMITS
    // NOTHING. Split out of emit_fan_control() 2026-11-23: the constructor has
    // to run this so the row does not start fully live, and calling the
    // emitting version there would send a fan command at startup and stomp a
    // loop the board is already running -- which launching this app must never
    // do (CLAUDE.md: "launching the app never stops a running fan").
    void refresh_fan_ctl_sensitivity();
    // `apply_fan_mode_defaults()` was here and is deliberately gone — see the
    // comment above emit_fan_control() in the .cpp for what it was for and why
    // one mode removes the need for it.

public:

    // Per-accelerator settings from the Accelerators section's rows.
    int memryx_freq_mhz() const;   // MPU clock to request before a run
    bool axelera_double_buffer() const;  // Axelera: the double_buffer property
    int axelera_cores() const;     // AIPU cores to claim on the Metis
    int qualcomm_nsps() const;     // Hexagon NSPs to claim on the SoC
    std::string qualcomm_perf_mode() const;  // HTP DCVS mode
    std::string qualcomm_backend() const;    // QNN backend library to dlopen

    // Flip the button between Start and Stop and lock the selection while a
    // run is in flight (changing models mid-run would mix two measurements).
    void set_running(bool running);

    void set_status(const std::string& text);

    // Keeps Start disabled while a previous run's workers are still being
    // joined — starting again then would fight the old run for the device.
    void set_busy(bool busy);

    // Re-read which artifacts are on disk and repaint the rows. Called as
    // downloads land, so a model becomes selectable the moment it arrives.
    void refresh_availability();

private:
    class SubjectRow;

    void populate(Gtk::ListBox& list, const std::vector<BenchSubject>& subjects);
    // Wrap one built section body in a collapsible frame and append it: the
    // title on the left of a header row, a disclosure button hard right, the
    // body below. The panel carries a lot of controls and most of them are
    // set once a session, so any section can be folded away to give its height
    // back to the model list.
    //
    // The header is a row INSIDE the frame rather than the frame's own label
    // widget: GtkFrame allocates a label widget its *natural* width at
    // label_xalign and never stretches it, so a right-aligned button in there
    // would sit beside the title instead of at the panel's right edge.
    //
    // Per-session, like the header bar's panel toggle — neither app has a
    // preference store, and adding one for this would be the first. The
    // starting state is per section: Graphs and Telemetry are display filters
    // that are set once and then left, so they start folded.
    void append_section(const char* title, Gtk::Widget& body,
                        bool expanded = true);
    const BenchSubject* current_subject() const;
    // Grey out accelerators the selected subject has no compiled model for.
    void refresh_accel_sensitivity();
    // Why End-to-End is unavailable for this subject, or "" when it is not.
    // Static: it is a property of the catalog row, not of the panel's state.
    static std::string e2e_model_reason(const BenchSubject* s);
    void select_first_runnable();
    // Depth means nothing on a card running Sync (one frame by definition), so
    // grey that card's spin button when its own API radio says Sync.
    void refresh_depth_sensitivity();

    const Catalog& catalog_;

    Gtk::Notebook notebook_;
    Gtk::ListBox model_list_, pipeline_list_;
    std::vector<SubjectRow*> rows_;  // every row, both tabs, for repainting

    Gtk::CheckButton max_speed_{"Max"};
    Gtk::SpinButton fps_spin_;
    // Inference -> Stagger: start cards one after another, `stagger_spin_`
    // seconds apart, instead of all in the same second.
    Gtk::CheckButton stagger_enabled_{"Enabled"};
    Gtk::SpinButton stagger_spin_;
    Gtk::SpinButton* depth_spin_[kAccelCount] = {};  // one per card row

    // Graphs / Values Range. Max is the default: it is the behaviour the graphs
    // have had since the headroom rule landed, and the one that never clips.
    Gtk::CheckButton range_fixed_{"Fixed"};
    Gtk::CheckButton range_max_{"Max"};
    Gtk::CheckButton range_dynamic_{"Dynamic"};

    // Graphs / Time Range: Auto, or a fixed 1-30 minute window. The spin is
    // insensitive while Auto is ticked rather than hidden, so the value it
    // would take is visible before switching to it.
    Gtk::CheckButton time_auto_{"Auto"};
    Gtk::SpinButton time_minutes_;

    // Per-card API radios, in Accel order. Only populated for cards where the
    // vendor ships both a blocking and an async inference API
    // (accel_has_both_api_modes()); the rest get a static label instead, so the
    // UI never offers a mode the runtime does not have.
    Gtk::CheckButton* api_sync_[kAccelCount] = {};
    Gtk::CheckButton* api_async_[kAccelCount] = {};

    // Per-accelerator controls, one ROW each in the Accelerators section,
    // following that card's Enabled checkbox. They used to be a Gtk::Notebook of
    // one tab per card, which showed only the selected card's settings — two
    // cards' configurations could never be compared, and a run could start with
    // a card set up in a way nobody had looked at.
    Gtk::ComboBoxText memryx_freq_;   // MemryX row: MPU clock
    Gtk::SpinButton axelera_cores_;   // Axelera row: AIPU cores (1-4)
    // Axelera row: double buffering, as radios rather than a Depth spin.
    // The Metis has no depth to set — `depth` is not one of the runtime's eight
    // instance properties, and the library clamps internally ("overriding to
    // depth=2 for double buffering"). All we can send is the boolean
    // double_buffer, so the control says so instead of dressing it as 1-2.
    // BenchItem::depth is still the transport (1 = off, 2 = on) so nothing
    // downstream of ControlPanel changes.
    // ---- Stream mode (Inference frame) ------------------------------------
    //
    // Two independent axes, deliberately two controls: Mode says how much work
    // is timed, Source says where the bytes come from. All six combinations
    // mean something -- End-to-End + Synthetic in particular measures the
    // host's pre/post cost with no camera attached, reproducibly.
    Gtk::CheckButton mode_model_{"Model-only"}, mode_e2e_{"End-to-End"};
    // A CheckButton with no group -- a real check box, not a third radio in
    // that row: it is orthogonal to the mode rather than another value of it.
    Gtk::CheckButton stream_split_{"Separate window per card"};
    Gtk::CheckButton src_synth_{"Synthetic"}, src_file_{"File"}, src_cam_{"Camera"};
    Gtk::ComboBoxText camera_combo_;
    Gtk::Button camera_refresh_{"Refresh"};
    Gtk::Entry file_entry_;
    // Enumerated cameras, in the combo's order. The combo's active row indexes
    // this, and `bus_info` is what reaches BenchItem -- so a camera that moved
    // from /dev/video0 to /dev/video2 is still the same choice.
    std::vector<CameraInfo> cameras_;
    void refresh_source_sensitivity();

    Gtk::CheckButton axelera_dbuf_on_{"On"}, axelera_dbuf_off_{"Off"};
    Gtk::SpinButton qualcomm_nsps_;      // Qualcomm row: Hexagon NSPs (1-2)
    Gtk::ComboBoxText qualcomm_perf_;    // Qualcomm row: HTP DCVS mode
    Gtk::ComboBoxText qualcomm_backend_; // Qualcomm row: HTP / GPU / CPU

    Gtk::CheckButton* accel_check_[kAccelCount] = {nullptr, nullptr, nullptr,
                                                   nullptr, nullptr, nullptr,
                                                   nullptr};
    // What the user last asked for, per card, independent of whether the
    // current subject happens to support it. A checkbox forced off because a
    // model has no build for that card comes back on when one does, instead of
    // silently staying off.
    // NB every entry must be spelled out: a short initializer leaves the tail
    // value-initialized to *false*, which would silently disable a new card
    // everywhere without any other symptom.
    bool accel_wanted_[kAccelCount] = {true, true, true, true, true, true, true};

    // The control state as it was before automation first touched it. Every
    // step is applied as baseline + [automation] defaults + that step's
    // overrides, so a setting one step states cannot leak into the next.
    AutomationSettings auto_baseline_;
    bool auto_baseline_valid_ = false;
    bool syncing_accels_ = false;  // guards the programmatic set_active()

    Gtk::Button run_button_{"Start benchmark"};
    Gtk::Label status_;

    sigc::signal<void()> sig_start_stop_;
    sigc::signal<void()> sig_range_mode_;
    sigc::signal<void()> sig_time_range_;
    sigc::signal<void()> sig_graph_filter_;
    sigc::signal<void()> sig_legends_;
    Gtk::CheckButton show_legends_{"Enabled"};
    Gtk::Box* pmd2_row_ = nullptr;          // the whole labelled row, hidden when absent
    Gtk::Grid* pmd2_grid_ = nullptr;
    // Master switch for the whole meter. Unticking greys the per-measurement
    // boxes rather than clearing them, so a chosen subset survives being
    // switched off and back on.
    Gtk::CheckButton pmd2_enable_{"Enabled"};

    // INA228 shunts and the POWER-Z meter: one switch each, rows hidden until
    // MainWindow says the instrument is present.
    Gtk::Box* ina228_row_ = nullptr;
    Gtk::CheckButton ina228_enabled_{"Enabled"};
    Gtk::Box* powerz_row_ = nullptr;
    Gtk::CheckButton powerz_enabled_{"Enabled"};
    // The PicoScope row: a hardware claim, not a display filter — see
    // set_scope_present() for why it is not called `Enabled`.
    Gtk::Box* scope_row_ = nullptr;
    Gtk::CheckButton scope_capture_;
    Gtk::CheckButton scope_follow_run_;
    Gtk::Label scope_status_;
    sigc::signal<void(bool)> sig_scope_capture_;
    sigc::signal<void(bool)> sig_scope_follow_;

    // The block trigger. Three controls, because three are what distinguish
    // one trigger from another here: WHICH rail, HOW far it has to move, and
    // HOW LONG it has to stay there. The direction is shown but not editable
    // -- it comes from config/picoscope.conf, so the row cannot claim a shape
    // the instrument was not given.
    Gtk::Box* scope_trig_row_ = nullptr;
    Gtk::ComboBoxText scope_trig_ch_;
    Gtk::Label scope_trig_dir_;
    Gtk::SpinButton scope_trig_v_;
    Gtk::SpinButton scope_trig_us_;
    bool scope_trig_below_ = true;
    bool scope_trig_sync_ = false;      // true while seeding, to not emit
    sigc::signal<void(int, double, bool, double)> sig_scope_trigger_;
    Gtk::Box* fan_row_ = nullptr;
    Gtk::SpinButton fan_duty_;
    bool fan_synced_ = false;    // first readback taken; the spin is the user's
    bool fan_syncing_ = false;   // a readback is being applied: don't send it back
    sigc::signal<void(double)> sig_fan_duty_;
    // The on-board control loop's row. `fan_ctl_syncing_` is the same guard as
    // fan_syncing_ and exists for the same reason: a status readback drives
    // these widgets, and without it that would echo straight back to the board.
    Gtk::Box* fan_ctl_row_ = nullptr;
    // A CHECK BUTTON, not a two-item combo: the loop is on or it is not, and
    // this section already spells every instrument switch `Enabled` so it reads
    // as one kind of control (POWER-Z, PMD2, INA228 all do).
    Gtk::CheckButton fan_ctl_mode_;
    // The two sources for the one signal the loop regulates on, plus whether
    // the setpoint is the board's own measured bound. Check buttons, not a
    // ONE combo since 0.7.0: off | real | model. Two check buttons made four
    // combinations for three meanings, and the board now degrades `real` to the
    // real sensor and keeps the estimate as its fallback.
    Gtk::ComboBoxText fan_ctl_tc_;
    Gtk::CheckButton fan_ctl_auto_;
    Gtk::SpinButton fan_ctl_target_;
    Gtk::Label fan_ctl_status_;
    bool fan_ctl_syncing_ = false;
    // Whether the BOARD says it carries a model. Not a compile-time guess:
    // the firmware publishes `ctl.model_ready`, so this follows the readback
    // and the Model entry is refused when there is nothing behind it.
    bool fan_ctl_model_available_ = false;
    sigc::signal<void(FanMode, FanTc, double)> sig_fan_ctl_;
    std::map<std::string, Gtk::CheckButton*> pmd2_boxes_;
    bool running_ = false;
    bool busy_ = false;   // workers from a previous run still shutting down

    // Widget-signal connections, severed in the destructor. Members are
    // destroyed in reverse declaration order, so the list boxes die *before*
    // notebook_; tearing the notebook down then emits switch_page, whose
    // handler reads the already-dead list box — `assertion 'GTK_IS_LIST_BOX
    // (box)' failed`, then a segfault on exit.
    std::vector<sigc::connection> conns_;
};
