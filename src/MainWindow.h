// Top-level window: benchmark controls on the left, a stack of scrolling
// time-series graphs on the right.
//
// The three benchmark graphs (frame rate, efficiency, energy) carry one series
// per accelerator, always — the same series in the same colors as the Power and
// Temperature graphs below them. A card that isn't running contributes 0, which
// is both true and what keeps a trace's color meaning one card for the whole
// session.
#pragma once

#include <gdkmm/rgba.h>
#include <gtkmm/aboutdialog.h>
#include <gtkmm/applicationwindow.h>
#include <gtkmm/expander.h>
#include <gtkmm/label.h>
#include <gtkmm/widget.h>

#include <cstdint>
#include <array>
#include <functional>
#include <string>
#include <vector>

#include <memory>

#include "Bench.h"
#include "StreamWindow.h"
#include "Automation.h"
#include "Logger.h"
#include "Catalog.h"
#include "ControlPanel.h"
#include "Fetcher.h"
#include <gtkmm/togglebutton.h>

#include "GraphArea.h"
#include "Probes.h"

class MainWindow : public Gtk::ApplicationWindow {
public:
    // `plan` is disabled unless --automation named a file.
    explicit MainWindow(AutomationPlan plan = {});
    ~MainWindow() override;

private:
    bool on_tick();
    // Poll the downloader and refresh the lists as artifacts land.
    void poll_downloads();
    void on_start_stop();

    // One state-machine step for unattended automation, called once per tick.
    // Deliberately driven from the existing 1 Hz tick rather than its own
    // timer: it has to observe exactly the engine state the UI is showing, and
    // a second timer could fire in the window between stop() and the workers
    // actually being joined.
    void tick_automation();
    void advance_automation_step();
    void tick_automation_end();
    // Set the fan to whatever the current step wants `t` seconds into its run.
    // Called at the start of a run and once per tick inside it, so a ramp is
    // driven by the same clock as everything else automation does.
    void apply_automation_fan(double t);
    void apply_automation_idle_fan();
    void on_about();

    // --- telemetry sections (one row per device, as in mb-powermon-gui) ---

    // A per-device aggregate label spanning metrics [start, start+count) in the
    // aligned value vector: mean for temperature, max for power.
    // One device's legend row on a telemetry graph: its name label, its
    // aggregate label and its per-metric cells, so the Graphs filter can hide
    // the whole row. Keyed by device_name because that is what a metric carries
    // and what a folded INA228 inherits.
    struct LegendRow {
        std::string device;
        // The device name label and its aggregate label. Shown whenever any of
        // the row's cells is, hidden with the last of them — a name and a
        // "max —" floating with no entries beside them reads as a fault.
        std::vector<Gtk::Widget*> head;
        // One per metric cell, carrying the index of the metric it draws, so a
        // cell can be hidden on its own. Needed because the Telemetry switches
        // hide PART of a row: turning INA228 off takes the shunt cell off a
        // card that keeps its own sensors. The whole-row case (the accelerator filter)
        // still works — every cell simply resolves to hidden.
        struct Cell {
            Gtk::Widget* widget;
            int metric;
        };
        std::vector<Cell> cells;
    };

    struct AggEntry {
        Gtk::Label* label;
        int start;
        int count;
    };

    Gtk::Widget& build_metric_section(const std::vector<MetricInfo>& metrics,
                                      const std::vector<Gdk::RGBA>& colors,
                                      bool fixed_temp_axis,
                                      std::function<std::string(double)> value_fmt,
                                      GraphArea*& graph_out,
                                      std::vector<Gtk::Label*>& value_labels_out,
                                      const char* empty_note,
                                      std::vector<AggEntry>* agg_out = nullptr,
                                      std::vector<LegendRow>* rows_out = nullptr,
                                      double min_axis_max = 10.0);

    // --- benchmark sections (one series per accelerator) ---

    struct AccelSection {
        Gtk::Widget* root = nullptr;  // graph + legend, to hand to make_section
        GraphArea* graph = nullptr;
        Gtk::Label* value[kAccelCount] = {};
        // The legend cell (swatch + name + value) for each card, so the Graphs
        // filter can hide the entry along with the trace.
        Gtk::Widget* cell[kAccelCount] = {};
    };

    // Every graph in the window, in the order the sections appear. Two
    // controls drive all of them at once and neither may miss one, which a
    // hand-written list in each has already managed.
    std::vector<GraphArea*> all_graphs();
    // Push the control panel's Values Range choice onto every graph.
    void apply_range_mode();
    // Push the Time Range choice — Auto, or a fixed window in minutes — onto
    // every graph. The sample buffers are sized for the top of that range, so
    // this only changes what is drawn.
    void apply_time_range();
    // Show the cards ticked in Graphs / Accelerators by hiding the rest on
    // every graph. Retroactive, and it re-scales the axes.
    void apply_graph_filter();

    AccelSection build_accel_section(std::function<std::string(double)> value_fmt,
                                     double min_axis_max);

    std::vector<Gdk::RGBA> colors_for(const std::vector<MetricInfo>& metrics) const;
    Gtk::Expander& make_section(const char* title, Gtk::Widget& content,
                                bool expanded = true);

    Probes probes_;
    Catalog catalog_;
    Fetcher fetcher_;
    BenchEngine engine_;
    ControlPanel* controls_ = nullptr;
    // Header-bar toggle for the control pane, and the one place the pane is
    // hidden. Purely chrome: nothing in the panel is rebuilt or reset, so every
    // control keeps its state and the graphs keep their history across a
    // hide/show. Per session only — see the note in CLAUDE.md.
    Gtk::ToggleButton* panel_toggle_ = nullptr;
    void set_panel_visible(bool on);

    std::vector<Gdk::RGBA> device_palette_;
    Gdk::RGBA accel_color_[kAccelCount];

    sigc::connection tick_conn_;  // disconnected before teardown

    // ---- the Stream view --------------------------------------------------
    //
    // A WINDOW OF ITS OWN (see StreamWindow.h), fed by its own ~30 Hz timer
    // rather than by the 1 Hz tick -- an overlay sampled once a second is a
    // slideshow, and the 1 Hz tick is where the CSV row is written, which must
    // not be coupled to a display rate. The poll is cheap when idle:
    // take_display() returns false without copying anything.
    //
    // Created lazily, on the first End-to-End run, so a model-only session
    // never opens a second window. Destroyed with this one.
    std::unique_ptr<StreamWindow> stream_win_;
    // ONE WINDOW PER CARD, when Inference -> Mode -> "Separate window per
    // card" is ticked. Indexed in Accel order like everything else, and also
    // created lazily: a card that has never run End-to-End has no window.
    // The two arrangements are exclusive per run -- start_stream_views()
    // opens one or the other -- but a window from an earlier run is kept,
    // hidden, so the header toggle can bring exactly it back.
    std::array<std::unique_ptr<StreamWindow>, kAccelCount> card_wins_;
    Gtk::ToggleButton stream_button_;
    bool stream_button_sync_ = false;   // true while the toggle is being driven
    sigc::connection stream_conn_;
    bool poll_stream();
    StreamWindow& stream_window();      // creates it on first use
    StreamWindow& card_window(Accel a);  // ditto, for one card
    // Every stream window that exists, combined and per-card. The one place
    // that knows there is more than one: show, hide, clear and feed all walk
    // this, so a new arrangement cannot be half-wired.
    void for_each_stream(const std::function<void(StreamWindow&)>& fn);
    // True when at least one of them is on screen -- what the header toggle
    // reflects, since it is one button for however many windows there are.
    bool any_stream_visible();
    // Point the header toggle at whether any of them is on screen.
    void sync_stream_button();
    // Destroy every Stream window. Called when a run stops -- see the comment
    // in MainWindow.cpp for why they are destroyed and not hidden.
    void close_stream_views();
    // Open the views this run wants and present them.
    void start_stream_views(const std::vector<BenchItem>& items);
    // Base text of the running-benchmark status line; per-tick failures are
    // appended to it, since the frame-rate legend no longer carries them.
    std::string run_status_;
    // CSV log, always on. Opened after probes_.discover() (the header needs the
    // metric lists) and closed in the destructor.
    Logger log_;
    // The items the current run actually started with. BenchEngine does not
    // expose BenchItem after start() — Worker is private and incomplete, and
    // Series carries no config — so the configuration has to be stashed here to
    // be loggable. Cleared on stop.
    std::vector<BenchItem> run_items_;

    // Telemetry -> PicoScope -> `with benchmark`: Start arms the scope and then
    // DEFERS the run until the instrument reports capturing. ps5000OpenUnit()
    // takes ~3 s and happens on the probe's own thread, so starting both at
    // once would leave the first seconds of the run -- the interesting ones --
    // uncovered. The wait is driven from on_tick rather than by blocking,
    // because blocking the GUI thread is this app's whole freeze history.
    std::vector<BenchItem> pending_items_;
    int pending_ticks_ = 0;
    // Did THIS run claim the scope? A Capture the user switched on by hand is
    // theirs and must survive the run's end, so the release on Stop is gated
    // on having armed it here rather than on the checkbox alone.
    bool scope_armed_by_run_ = false;
    static constexpr int kScopeArmTicks = 10;   // then start anyway, with a note
    void begin_run(const std::vector<BenchItem>& items);
    void begin_run_now(const std::vector<BenchItem>& items);
    // The run waits for the block capture's window to open before starting the
    // engine; see begin_run(). kScopeOpenTicks bounds that wait.
    std::vector<BenchItem> opening_items_;
    int opening_ticks_ = 0;
    unsigned scope_block_gen_ = 0;
    static constexpr int kScopeOpenTicks = 5;

    // Automation state. `auto_phase_s_` counts seconds inside the current phase
    // (running or idling); `auto_owns_run_` distinguishes a run automation
    // started from one the user started by hand, which it must never cut short.
    AutomationPlan auto_plan_;
    std::size_t auto_step_ = 0;      // index into auto_plan_.steps
    bool auto_first_ = true;         // nothing has been started yet
    bool auto_done_ = false;         // a non-looping plan finished
    double auto_phase_s_ = 0.0;
    bool auto_owns_run_ = false;
    // Seconds spent waiting for a stop to complete. A worker wedged inside a
    // vendor SDK call may never return, and automation cannot start anything
    // while it still holds the device — so this exists purely to notice and
    // *say so* rather than idle forever looking like it is still working.
    double auto_stopping_s_ = 0.0;
    bool auto_stalled_ = false;
    // Seconds counted since the plan finished, for the `end` delay before the
    // app closes itself.
    double auto_end_s_ = 0.0;
    // Last duty automation asked for, so a held or ramped value is sent on
    // transition rather than every second — the same 'log on change, not on
    // repeat' rule the notes follow, and it keeps one I2C write per step
    // instead of one per tick.
    double auto_fan_last_ = -1.0;
    // `fan.idle`, last applied. Separate from auto_fan_last_ because the two
    // alternate: the loop owns the duty during a step, this owns it between.
    double auto_fan_idle_ = -1.0;
    // Last control-loop mode handed to the board. The loop is configured
    // once per step, not per tick: once it is running the board owns the
    // duty, so there is nothing to re-send.
    int auto_fan_mode_ = -1;   // FanPlan::kModeUnset
    // Warned once that the plan wants the fan but no board has one.
    bool auto_fan_warned_ = false;
    // Set when automation has asked to close. on_tick() bails out immediately
    // on seeing it — see tick_automation_end() for why the close cannot happen
    // inline.
    bool closing_ = false;
    // Last error string seen per card, so a persistent failure is logged once
    // rather than every tick.
    std::string last_error_[kAccelCount];
    std::string last_bench_state_;
    // How many Fetcher errors have been logged, so each is written once.
    std::size_t logged_fetch_errors_ = 0;
    std::int64_t last_time_us_ = 0;
    Gtk::AboutDialog about_dialog_;
    bool about_ready_ = false;

    AccelSection fps_, eff_, energy_;

    GraphArea* power_graph_ = nullptr;
    std::vector<Gtk::Label*> power_values_;
    std::vector<AggEntry> power_max_labels_;
    std::vector<LegendRow> power_rows_;

    GraphArea* temp_graph_ = nullptr;
    std::vector<Gtk::Label*> temp_values_;
    std::vector<AggEntry> temp_agg_labels_;
    // Every telemetry legend grid, so the Graphs -> Legends toggle can hide
    // them all at once. Collected in build_metric_section().
    std::vector<Gtk::Widget*> legend_grids_;
    std::vector<LegendRow> temp_rows_;

    GraphArea* freq_graph_ = nullptr;
    std::vector<Gtk::Label*> freq_values_;
    std::vector<AggEntry> freq_avg_labels_;
    std::vector<LegendRow> freq_rows_;

    // Air velocity from an RA6M5 board's FS3000. Null when there is none.
    GraphArea* airflow_graph_ = nullptr;
    std::vector<Gtk::Label*> airflow_values_;
    std::vector<AggEntry> airflow_max_labels_;
    std::vector<LegendRow> airflow_rows_;
    // The fan's rpm and duty share that graph for now, on its one axis, so
    // the section draws a merged list: airflow metrics and fan metrics, kept
    // contiguous per device for the legend. af_src_[i] says where series i
    // comes from — {false, k}: airflow_values()[k]; {true, k}: fan_values()[k].
    // Values are scaled only at push(): rpm in thousands, duty in tens of %.
    std::vector<MetricInfo> af_metrics_;
    std::vector<std::pair<bool, int>> af_src_;

    // Accumulated energy from the INA228 hardware accumulators. Named `accum_`
    // rather than `energy_` because that member is already the *benchmark*
    // Energy section (mJ/frame, one series per card) — a different quantity from
    // a different source. The section is only built when there are shunts, so
    // this stays null on a host with no libftdi.
    GraphArea* accum_graph_ = nullptr;
    std::vector<Gtk::Label*> accum_values_;
    std::vector<AggEntry> accum_sum_labels_;
    std::vector<LegendRow> accum_rows_;
    // Rail ripple from the scope. The row aggregate is the MINIMUM, like the
    // voltage graph's and for the same reason: a supply problem is the deepest
    // excursion, and a mean or a max hides exactly the sample that matters.
    // Over a channel's MIN/MAX/PP triplet the min is the MIN series, which is
    // the dip.
    GraphArea* ripple_graph_ = nullptr;
    std::vector<Gtk::Label*> ripple_values_;
    std::vector<AggEntry> ripple_min_labels_;
    std::vector<LegendRow> ripple_rows_;
    GraphArea* vbus_graph_ = nullptr;
    std::vector<Gtk::Label*> vbus_values_;
    std::vector<AggEntry> vbus_min_labels_;
    std::vector<LegendRow> vbus_rows_;
    GraphArea* curr_graph_ = nullptr;
    std::vector<Gtk::Label*> curr_values_;
    std::vector<AggEntry> curr_absmax_labels_;
    std::vector<LegendRow> curr_rows_;
    // Whole-system power from an inline supply meter (POWER-Z). Its own graph,
    // not a series on power_graph_: board watts are ~10x a card's, and one axis
    // would flatten every card trace.
    GraphArea* syspower_graph_ = nullptr;
    std::vector<Gtk::Label*> syspower_values_;
    std::vector<AggEntry> syspower_max_labels_;
    std::vector<LegendRow> syspower_rows_;
    GraphArea* sysvbus_graph_ = nullptr;
    std::vector<Gtk::Label*> sysvbus_values_;
    std::vector<AggEntry> sysvbus_min_labels_;
    std::vector<LegendRow> sysvbus_rows_;
    GraphArea* syscurr_graph_ = nullptr;
    std::vector<Gtk::Label*> syscurr_values_;
    std::vector<AggEntry> syscurr_absmax_labels_;
    std::vector<LegendRow> syscurr_rows_;
};
