// A PicoScope 5000-series USB oscilloscope, as much of it as the rest of the
// app may see.
//
// THIS HEADER EXISTS BECAUSE ps5000Api.h AND libftdi1/ftdi.h CANNOT SHARE A
// TRANSLATION UNIT. Both declare an unscoped `NONE` at global scope —
// `enum ftdi_parity_type { NONE=0, ... }` against the scope's threshold
// direction `NONE = RISING` — so whichever is included second fails to compile.
// Probes.cpp needs libftdi1 for the INA228 bridges, so every ps5000 type is
// confined to scope_pico.cpp behind the pimpl below. Do not include
// ps5000Api.h from here, or from anything Probes.cpp includes.
//
// Why a scope is a telemetry source at all, why its channels are AC-coupled,
// and why the values are excursions rather than volts: see PicoScopeProbe in
// Probes.cpp and config/picoscope.conf.
#pragma once

#include <limits>
#include <memory>
#include <string>

namespace scope {

// One input, as config/picoscope.conf describes it. Built by the config loader
// in Probes.cpp, which deliberately needs no ps5000 header — so the file parses
// and can be tested on a host with no Pico SDK at all.
struct ChannelSpec {
    bool set = false;             // false = this input is not mapped
    std::string label;            // the rail, e.g. "AXCARD"; no spaces
    bool dc = false;              // false = AC coupling, the default
    std::string range_name = "200mV";
    double range_v = 0.2;         // full scale, volts
};

struct Spec {
    std::string serial;           // which instrument this describes
    ChannelSpec ch[2];            // [0] = A, [1] = B
    // Samples in one block capture (see request_block). The trade is window
    // against file size and nothing else: at 500 MS/s -- the ceiling with two
    // channels enabled -- 250 000 samples is 0.5 ms and about 8 MB of CSV.
    // `block_samples` in picoscope.conf overrides it, so widening the window
    // is a config edit and not a rebuild.
    unsigned block_samples = 250000;
    // Target sample interval in ns for a block capture. 0 = the fastest the
    // enabled channels allow (2 ns with both, 1 ns with one). Set it to trade
    // resolution for WINDOW: this part holds 67 108 864 samples whatever the
    // timebase, so the capture length is simply samples x interval --
    // 250 000 x 2 ns is 0.5 ms, 62 500 000 x 80 ns is 5 s. `block_ns` in
    // picoscope.conf sets it.
    unsigned block_ns = 0;
    // TRIGGER for a block capture. Untriggered (the default, trigger_v = 0)
    // means the window opens when it is asked to and the interesting moment
    // has to be guessed at; a trigger makes the scope wait for the event
    // itself, which is the whole reason the instrument has one.
    //   trigger_ch    0 = A, 1 = B
    //   trigger_v     absolute volts; 0 disables the trigger entirely
    //   trigger_rise  true = rising through the threshold, false = falling
    //   trigger_pre   percent of the capture spent BEFORE the trigger, so the
    //                 lead-in is recorded and not just the aftermath
    //   trigger_wait_s  how long to wait for it before giving up; 0 = forever,
    //                 which would strand the probe thread, so it is bounded
    int      trigger_ch = 0;
    double   trigger_v = 0.0;
    bool     trigger_rise = true;
    // DWELL, in microseconds, and the reason the trigger needs one.
    //
    // The 2026-12-06 event is a FALL, not a rise -- which is why the 3.45 V
    // rising trigger never fired. But a plain falling edge does not separate
    // it either: this front end is 8 bit at 39.37 mV per code, and isolated
    // single-sample excursions reach 2.9528 V in otherwise quiet rail. What
    // distinguishes the event is not depth, it is DURATION -- measured over
    // 4.59 s of hand-driven capture, CHB stays under 3.16 V for 300 us inside
    // the event and for 0.21 us (one sample) anywhere else, a 1429x
    // separation. So `below X held longer than T` is the trigger, and T is
    // this field.
    //
    // 0 means a plain edge with no qualifier, which is what `rising` and
    // `falling` select; any value above 0 arms the pulse-width qualifier and
    // means `above`/`below` instead.
    double   trigger_us = 0.0;
    unsigned trigger_pre = 25;
    double   trigger_wait_s = 30.0;
};

// Signed MIN/MAX excursion observed within one tick, per channel. NaN means no
// samples arrived — capture off, or the instrument gone.
struct Extremes {
    double vmin = std::numeric_limits<double>::quiet_NaN();
    double vmax = std::numeric_limits<double>::quiet_NaN();
    bool overflow = false;        // the channel clipped: values are a LOWER BOUND
};

// Owns the instrument and one thread. Every ps5000 call happens on that thread,
// never on the caller's: ps5000OpenUnit() can take seconds, and this app's
// freeze history is blocking calls on the GTK main loop.
class Scope {
public:
    explicit Scope(Spec s);
    ~Scope();
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

    void start();                 // launch the thread; it idles until asked
    void shutdown();              // stop and join; also run by the destructor

    // Record the wish. The thread performs the open or close, so this is safe
    // to call from a widget signal handler.
    void set_capture(bool on);
    bool capturing() const;       // the claim is actually held right now

    // ONE BLOCK CAPTURE, at the instrument's fastest timebase, written to
    // `path` in the same CSV layout PicoScope's own export uses.
    //
    // This is a different acquisition from the streaming one above and answers
    // a different question. Streaming gives min/max over a whole 1 Hz tick --
    // "how far did the rail move inside that second" -- and cannot show the
    // SHAPE of anything. Block gives consecutive samples at up to 1 ns, which
    // is a waveform, but covers only milliseconds. The two cannot run at once,
    // so the thread pauses streaming, takes the block, and resumes.
    //
    // It is untriggered on purpose: the caller fires it at the instant the
    // benchmark starts, so the capture window IS the start. A trigger would
    // mean arming for an event we cannot yet describe.
    //
    // NOTE this writes a file from somewhere other than Logger, which is a
    // deliberate exception to "Logger is the only file-writing code in the
    // app" -- a waveform is a million numbers a second and cannot go in a
    // 1 Hz CSV row. It is one file per request, named by the caller.
    void request_block(const std::string& path, uint32_t samples);
    bool block_pending() const;
    // Increments once per arming attempt, the moment RunBlock returns -- i.e.
    // when the capture WINDOW HAS OPENED (or has provably failed to). Callers
    // sample it before requesting and wait for it to change, which is the only
    // way to order anything against the window: `block_pending` clears at the
    // START of the attempt, before a 268 MB buffer registration that is not
    // instant, so it answers a different question.
    uint32_t block_generation() const;

    // Change the trigger between captures, from the GUI. Takes effect on the
    // next block; a capture already armed is not disturbed.
    void set_trigger(int ch, double volts, bool below, double us);
    // What is armed now, so the GUI can SHOW the config rather than impose
    // a widget default over it. False when no trigger is configured.
    bool trigger(int& ch, double& volts, bool& below, double& us) const;

    // Read the accumulators and reset them, so each tick reports its own
    // extremes rather than the session's.
    void take(Extremes out[2]);
    std::string note() const;

private:
    struct Impl;
    std::unique_ptr<Impl> p_;
};

}  // namespace scope
