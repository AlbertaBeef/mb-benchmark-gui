#include "scope_pico.h"

#include <libps5000/ps5000Api.h>

#include <atomic>
#include <chrono>
#include <ctime>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unistd.h>
#include <thread>
#include <vector>

namespace scope {
namespace {

// One real 8-bit code, in the counts the driver scales samples onto.
static constexpr uint16_t COUNTS_PER_CODE = 256;

// Streaming parameters. 1 us per sample is the whole point: it is the
// resolution the INA228 cannot reach, since that part averages 64 conversions
// (~67 ms) before its comparator sees anything. The driver aggregates every
// kRatio samples into one min/max pair, so ~1000 pairs a second cross USB while
// the extremes still come from every microsecond.
constexpr uint32_t kIntervalUs = 1;
constexpr uint32_t kRatio = 1000;
constexpr int32_t kBufLen = 8192;   // ~8 s of aggregated pairs; drained far sooner
constexpr int kPollMs = 20;         // how often the thread drains the driver

const double kNaN = std::numeric_limits<double>::quiet_NaN();

// Full-scale volts -> driver range enum, matched loosely because the value came
// from a text table. Falls back to the default rather than refusing, so a
// config written for a newer binary still runs.
PS5000_RANGE range_for(double volts) {
    static const struct { double v; PS5000_RANGE r; } k[] = {
        {0.010, PS5000_10MV},  {0.020, PS5000_20MV},  {0.050, PS5000_50MV},
        {0.100, PS5000_100MV}, {0.200, PS5000_200MV}, {0.500, PS5000_500MV},
        {1.0, PS5000_1V},      {2.0, PS5000_2V},      {5.0, PS5000_5V},
        {10.0, PS5000_10V},    {20.0, PS5000_20V},    {50.0, PS5000_50V},
    };
    for (const auto& e : k)
        if (volts > e.v * 0.999 && volts < e.v * 1.001) return e.r;
    return PS5000_200MV;
}

std::string hex(PICO_STATUS s) {
    char b[16];
    std::snprintf(b, sizeof b, "%lX", (unsigned long)s);
    return b;
}

}  // namespace

struct Scope::Impl {
    explicit Impl(Spec s) : spec(std::move(s)) {}

    Spec spec;
    std::thread th;
    std::atomic<bool> want{false}, quit{false}, live{false}, retry{false};
    std::atomic<bool> blk_want{false};
    std::atomic<uint32_t> blk_gen{0};
    std::string blk_path;
    uint32_t blk_n = 0;
    int16_t h = 0;
    bool live_noted = false;   // so resuming after a block does not re-announce
    std::vector<int16_t> bmax[2], bmin[2];
    mutable std::mutex m;
    Extremes acc[2];

    // ---- block capture: a real waveform, as opposed to the streaming
    // min/max above. Runs on this same thread, between streaming drains.
    void do_block() {
        std::string path;
        uint32_t want_n;
        int   tg_ch;  double tg_v, tg_us;  bool tg_rise;
        {
            std::lock_guard<std::mutex> g(m);
            path = blk_path;
            want_n = blk_n;
            // SNAPSHOT THE TRIGGER under the same lock set_trigger() takes.
            // Reading spec.trigger_* straight through the arming sequence
            // would let a GUI change land between the threshold and the
            // qualifier and arm a configuration nobody asked for.
            tg_ch = spec.trigger_ch; tg_v = spec.trigger_v;
            tg_us = spec.trigger_us; tg_rise = spec.trigger_rise;
        }
        blk_want.store(false, std::memory_order_relaxed);
        if (!want_n) want_n = spec.block_samples;   // 0 = "whatever config says"
        if (!h || path.empty() || !want_n) return;

        // Streaming and block are mutually exclusive on this API.
        ps5000Stop(h);

        // Fastest timebase the enabled channels allow. 0 is 1 ns (1 GS/s) and
        // is only offered with ONE channel enabled; with two the floor is 1,
        // i.e. 2 ns. Ask the driver rather than assume -- GetTimebase2 refuses
        // a timebase the current channel set cannot sustain, which is exactly
        // the question being asked.
        // Fastest usable timebase, or the first one at least as slow as the
        // configured target. Asking the driver rather than computing the
        // interval ourselves is the point: it refuses a timebase the current
        // channel set cannot sustain, which is how 1 ns turns into 2 ns the
        // moment a second channel is on.
        uint32_t tb = 0;
        float interval_ns = 0.0f;
        int32_t max_samples = 0;
        PICO_STATUS s = PICO_INVALID_TIMEBASE;
        for (; tb < 40; ++tb) {
            s = ps5000GetTimebase2(h, tb, (int32_t)want_n, &interval_ns,
                                   0 /*oversample*/, &max_samples, 0);
            if (s != PICO_OK) continue;
            if (!spec.block_ns || interval_ns >= (float)spec.block_ns) break;
        }
        if (s != PICO_OK) {
            set_note("block capture: no usable timebase (0x" + hex(s) + ")");
            blk_gen.fetch_add(1, std::memory_order_release);
            open_stream();
            return;
        }
        const uint32_t n = max_samples > 0 && (uint32_t)max_samples < want_n
                               ? (uint32_t)max_samples : want_n;

        std::vector<int16_t> buf[2];
        for (int c = 0; c < 2; ++c) {
            if (!spec.ch[c].set) continue;
            buf[c].assign(n, 0);
            s = ps5000SetDataBuffer(h, c == 0 ? PS5000_CHANNEL_A : PS5000_CHANNEL_B,
                                    buf[c].data(), (int32_t)n);
            if (s != PICO_OK) {
                set_note("block capture: SetDataBuffer failed (0x" + hex(s) + ")");
                blk_gen.fetch_add(1, std::memory_order_release);
                open_stream();
                return;
            }
        }
        // THE TRIGGER. Without one the window opens when it is asked to and
        // the moment of interest has to be guessed; with one the scope waits
        // for the event. The threshold is absolute volts, converted here to
        // the driver's full-scale counts -- NOT to 8-bit codes: the front end
        // is 8-bit but the API scales every sample onto +/-PS5000_MAX_VALUE,
        // so one real code is 256 counts and a threshold expressed in codes
        // would be 256x too small.
        //
        // TWO SHAPES, and `trigger_us` picks which. With no dwell this is the
        // plain edge ps5000SetSimpleTrigger gives. With a dwell it is the
        // long-form path -- properties + conditions + directions + a pulse
        // width qualifier -- because SetSimpleTrigger cannot express "below X
        // for longer than T" and that is the only form that separates the
        // event from the rail's own single-sample noise. See scope_pico.h.
        uint32_t pre = 0, post = n;
        bool armed = false;
        uint32_t dwell_samples = 0;
        if (tg_v > 0.0) {
            const int tc = (tg_ch == 1 && spec.ch[1].set) ? 1 : 0;
            if (spec.ch[tc].set) {
                double frac = tg_v / spec.ch[tc].range_v;
                if (frac > 1.0) frac = 1.0;
                const int16_t th = (int16_t)(frac * PS5000_MAX_VALUE);
                unsigned pct = spec.trigger_pre > 90 ? 90 : spec.trigger_pre;
                pre = (uint32_t)((uint64_t)n * pct / 100);
                post = n - pre;
                const PS5000_CHANNEL pch =
                    tc == 0 ? PS5000_CHANNEL_A : PS5000_CHANNEL_B;
                // The qualifier counts SAMPLES, so the dwell can only be
                // converted once the timebase is known -- which is why this
                // block sits after the timebase search and not before it.
                if (tg_us > 0.0 && interval_ns > 0.0f)
                    dwell_samples = (uint32_t)(tg_us * 1000.0 / interval_ns);

                // PULSE-WIDTH TRIGGER. Three things here are each worth one
                // failed session, all measured on the 5204 2026-12-06:
                //
                //  1. The CHANNEL direction must be an EDGE (FALLING), not a
                //     level. Passing BELOW -- which is what "below X for > T"
                //     reads as -- returns PICO_PULSE_WIDTH_QUALIFIER (0x1F).
                //  2. The channel CONDITION must stay DONT_CARE. With it set
                //     TRUE alongside BELOW the qualifier arms and then ignores
                //     the width entirely.
                //  3. The width is genuinely enforced once 1 and 2 are right:
                //     at 3.30 V a 1 us dwell fires and a 20 ms dwell holds.
                if (dwell_samples) {
                    TRIGGER_CHANNEL_PROPERTIES prop{};
                    prop.thresholdMajor = th;
                    prop.thresholdMinor = th;
                    prop.hysteresis = COUNTS_PER_CODE;
                    prop.channel = pch;
                    prop.thresholdMode = LEVEL;
                    s = ps5000SetTriggerChannelProperties(h, &prop, 1, 0, 0);

                    TRIGGER_CONDITIONS cond{};
                    cond.channelA = cond.channelB = cond.channelC = cond.channelD =
                        cond.external = cond.aux = CONDITION_DONT_CARE;
                    cond.pulseWidthQualifier = CONDITION_TRUE;
                    if (s == PICO_OK) s = ps5000SetTriggerChannelConditions(h, &cond, 1);

                    const THRESHOLD_DIRECTION edge = tg_rise ? RISING : FALLING;
                    if (s == PICO_OK)
                        s = ps5000SetTriggerChannelDirections(
                                h, tc == 0 ? edge : NONE, tc == 1 ? edge : NONE,
                                NONE, NONE, NONE, NONE);

                    PWQ_CONDITIONS pw{};
                    pw.channelA = pw.channelB = pw.channelC = pw.channelD =
                        pw.external = pw.aux = CONDITION_DONT_CARE;
                    (tc == 0 ? pw.channelA : pw.channelB) = CONDITION_TRUE;
                    if (s == PICO_OK)
                        s = ps5000SetPulseWidthQualifier(h, &pw, 1, edge,
                                                         dwell_samples, 0,
                                                         PW_TYPE_GREATER_THAN);
                    if (s != PICO_OK) {
                        set_note("block capture: pulse-width trigger failed (0x"
                                 + hex(s) + ") — properties/conditions/"
                                 "directions/qualifier, in that order");
                        blk_gen.fetch_add(1, std::memory_order_release);
                        open_stream();
                        return;
                    }
                    armed = true;
                } else {
                    s = ps5000SetSimpleTrigger(
                            h, 1, pch, th, tg_rise ? RISING : FALLING,
                            0, 0);
                    if (s != PICO_OK) {
                        set_note("block capture: SetSimpleTrigger failed (0x"
                                 + hex(s) + ")");
                        blk_gen.fetch_add(1, std::memory_order_release);
                        open_stream();
                        return;
                    }
                    armed = true;
                }
            }
        }
        if (!armed) {
            ps5000SetSimpleTrigger(h, 0, PS5000_CHANNEL_A, 0, RISING, 0, 0);
            // SetSimpleTrigger(enable = 0) does NOT clear a qualifier left over
            // from an earlier armed capture, and a stale one would hold the
            // next block off forever.
            PWQ_CONDITIONS none{};
            ps5000SetPulseWidthQualifier(h, &none, 0, NONE, 0, 0, PW_TYPE_NONE);
        }

        int32_t indisposed = 0;
        // STAMP THE WALL CLOCK EITHER SIDE OF RunBlock, because without it a
        // capture cannot be placed against the kernel log. Measured 2026-12-05:
        // the window opened somewhere inside the second the card's `Link down`
        // fell in, and nothing recorded anywhere said which half -- so a 4.295 s
        // capture could not be shown to contain the 0.4 s mark it was aimed at.
        // The note below carries both ends; the gap between them is the only
        // uncertainty left, and it is the cost of RunBlock's own latency.
        const auto t_arm = std::chrono::system_clock::now();
        // Untriggered, this begins the capture on this call; triggered, it
        // begins collecting the pre-trigger samples and then waits.
        s = ps5000RunBlock(h, (int32_t)pre, (int32_t)post, tb, 0, &indisposed,
                           0, nullptr, nullptr);
        const auto t_run = std::chrono::system_clock::now();
        // The window is open (or this attempt has failed). Either way, release
        // anyone waiting to be ordered after it.
        blk_gen.fetch_add(1, std::memory_order_release);
        if (s != PICO_OK) {
            set_note("block capture: RunBlock failed (0x" + hex(s) + ")");
            open_stream();
            return;
        }
        int16_t ready = 0;
        // SAY THAT IT IS ARMED, because until this landed there was no live
        // indication of anything. The completion note only arrives once the
        // acquisition AND the ~24 s write are finished, so a scope waiting
        // for a trigger looked identical to one streaming -- the status line
        // still read "capturing", which it was not. The only honest signal
        // was the ripple columns going to gaps.
        if (armed) {
            char w[200];
            std::snprintf(w, sizeof w,
                          "armed: %s %s %.4g V%s — waiting for the trigger "
                          "(streaming is suspended until it fires)",
                          tg_ch == 1 ? "CHB" : "CHA",
                          dwell_samples ? (tg_rise ? "above" : "below")
                                        : (tg_rise ? "rising" : "falling"),
                          tg_v, dwell_samples ? "" : " edge");
            set_note(w);
        }
        // indisposed is the driver's own estimate in ms; allow generous slack
        // but never wait forever -- a wedged scope must not strand this thread.
        // A triggered capture may legitimately sit idle for a long time, so
        // the wait is the configured one plus the capture's own length. An
        // untriggered one keeps the old budget.
        const int budget = armed
            ? (int)(spec.trigger_wait_s * 1000.0) + indisposed * 4 + 2000
            : 2000 + indisposed * 4;
        // THE WAIT IS ABORTABLE. It can legitimately run for ten minutes, and
        // it owns the probe thread for all of it, so without this test
        // switching Capture off does nothing until the trigger fires -- the
        // UI simply appears wedged. `want` is the user's switch; `quit` is
        // shutdown. Checked on the same 2 ms tick as IsReady.
        bool aborted = false;
        for (int waited = 0; !ready && waited < budget; waited += 2) {
            ps5000IsReady(h, &ready);
            if (ready) break;
            if (!want.load(std::memory_order_relaxed) ||
                quit.load(std::memory_order_relaxed)) { aborted = true; break; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (aborted) {
            set_note("block capture abandoned — Capture switched off while the "
                     "trigger was still waiting; nothing was written");
            ps5000Stop(h);
            return;        // no open_stream(): the loop is about to close()
        }
        // THE DRIVER NEVER REPORTS WHEN THE TRIGGER FIRED, and that is the one
        // timestamp this capture exists to supply. IsReady goes true when the
        // acquisition is complete -- trigger plus the post-trigger samples --
        // so the edge is `t_ready - post x interval`, derived below. The
        // uncertainty is the 2 ms poll plus one IsReady round trip, which is
        // four orders of magnitude tighter than the +/- 1 s bracket the
        // streaming gap gave us on 2026-12-05.
        const auto t_ready = std::chrono::system_clock::now();
        if (!ready) {
            set_note(armed
                ? "block capture: no trigger within the wait — nothing captured"
                : "block capture: timed out waiting for the scope");
            ps5000Stop(h);
            open_stream();
            return;
        }
        // IT HAS FIRED. Say so before the write, which is the long part:
        // 2.4 GB at ~100 MB/s is ~24 s during which the app would otherwise
        // look like it was still waiting. This is also the answer to "when is
        // it safe to stop the benchmark" -- the acquisition is already over
        // by the time this note appears.
        if (armed) {
            const double mb = (double)n * 36.0 / (1024.0 * 1024.0);
            char w[200];
            std::snprintf(w, sizeof w,
                          "TRIGGERED — acquisition complete, writing ~%.0f MB "
                          "(~%.0f s); the benchmark is free to stop now",
                          mb, mb / 100.0);
            set_note(w);
        }
        uint32_t got = n;
        int16_t overflow = 0;
        s = ps5000GetValues(h, 0, &got, 1, RATIO_MODE_NONE, 0, &overflow);
        ps5000Stop(h);
        if (s != PICO_OK || !got) {
            set_note("block capture: GetValues failed (0x" + hex(s) + ")");
            open_stream();
            return;
        }

        // PicoScope's own export layout, plain.
        //
        // IT WAS GZIPPED BRIEFLY AND IS NOT ANY MORE (2026-12-05): three of
        // four captures taken from inside the app ended with the whole host
        // frozen, and while zlib is an unlikely culprit, a crash hunt is the
        // wrong time to carry a change that is not load-bearing. Compress the
        // file afterwards if it is large; the readers take .csv.gz either way.
        //
        // printf PER SAMPLE IS THE BOTTLENECK AT THIS SIZE, not the disk or
        // zlib: 62.5 M rows x three conversions is minutes. The front end is
        // 8-bit, so every sample is one of at most 256 values -- pre-render
        // them once per channel and the inner loop is memcpy. Time is stepped
        // in integer picoseconds for the same reason, and because accumulating
        // a double would drift over 62 million steps.
        FILE* z = std::fopen(path.c_str(), "wb");
        if (!z) {
            set_note("block capture: cannot write " + path);
            open_stream();
            return;
        }
        {
            std::string hdr = "Time";
            for (int c = 0; c < 2; ++c)
                if (spec.ch[c].set) hdr += (c == 0) ? ",Channel A" : ",Channel B";
            hdr += "\n(ms)";
            for (int c = 0; c < 2; ++c)
                if (spec.ch[c].set) hdr += ",(V)";
            hdr += "\n\n";
            std::fwrite(hdr.data(), 1, hdr.size(), z);
        }
        // code -> rendered volts, per channel
        std::vector<std::string> lut[2];
        for (int c = 0; c < 2; ++c) {
            if (!spec.ch[c].set) continue;
            lut[c].resize(256);
            for (int k = 0; k < 256; ++k) {
                const int code = (k - 128) * 256;
                char b[32];
                std::snprintf(b, sizeof b, ",%.8f",
                              code * spec.ch[c].range_v / (double)PS5000_MAX_VALUE);
                lut[c][k] = b;
            }
        }
        const uint64_t dt_ps = (uint64_t)(interval_ns * 1000.0 + 0.5);
        std::string out;
        out.reserve(1 << 20);
        char num[48];
        // FLUSH AND FSYNC AS WE GO, every 64 MB. At the full 67 108 864
        // samples this file is ~2.3 GB and takes tens of seconds to format,
        // and this host has frozen outright during a capture of that size --
        // twice out of two attempts, mechanism still unknown. One fsync at
        // the end means such a freeze destroys the whole capture; fsyncing
        // in steps means it destroys only the last 64 MB. The cost is a few
        // dozen fsyncs on a write that is already seconds long.
        uint64_t since_sync = 0;
        const uint64_t kSyncEvery = 64ull << 20;
        for (uint32_t i = 0; i < got; ++i) {
            // t = 0 IS THE TRIGGER, and the pre-trigger samples are negative,
            // which is what PicoScope's own export does and what every reader
            // of these files expects. Untriggered, pre is 0 and this reduces
            // to time since the capture started. Stepped in integer
            // picoseconds because accumulating a double drifts over 67 million
            // steps.
            const int64_t ps = ((int64_t)i - (int64_t)pre) * (int64_t)dt_ps;
            const int64_t ap = ps < 0 ? -ps : ps;
            const int64_t ms = ap / 1000000000ll;
            const int64_t fr = (ap % 1000000000ll) / 10ll;   // 8 decimals of ms
            int len = std::snprintf(num, sizeof num, "%s%lld.%08lld",
                                    ps < 0 ? "-" : "",
                                    (long long)ms, (long long)fr);
            out.append(num, len);
            for (int c = 0; c < 2; ++c) {
                if (!spec.ch[c].set) continue;
                const int16_t raw = buf[c][i];
                const int k = (raw >> 8) + 128;      // 8-bit front end
                if (k >= 0 && k < 256 && (int16_t)((k - 128) * 256) == raw) {
                    out += lut[c][k];
                } else {
                    len = std::snprintf(num, sizeof num, ",%.8f",
                                        raw * spec.ch[c].range_v / (double)PS5000_MAX_VALUE);
                    out.append(num, len);
                }
            }
            out += '\n';
            if (out.size() >= (1u << 20)) {
                std::fwrite(out.data(), 1, out.size(), z);
                since_sync += out.size();
                out.clear();
                if (since_sync >= kSyncEvery) {
                    std::fflush(z);
                    ::fsync(fileno(z));
                    since_sync = 0;
                }
            }
        }
        if (!out.empty()) std::fwrite(out.data(), 1, out.size(), z);
        // fsync, for the same reason Logger does it every row: the host has
        // frozen three times within seconds of a capture, and a capture that
        // completed but never reached the platter is the one piece of evidence
        // the next freeze would otherwise destroy. One capture, one fsync.
        std::fflush(z);
        ::fsync(fileno(z));
        std::fclose(z);
        // The window, in wall clock, so it can be laid against dmesg.
        auto hhmmss = [](std::chrono::system_clock::time_point tp) {
            const auto tt = std::chrono::system_clock::to_time_t(tp);
            const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                                tp.time_since_epoch()).count() % 1000000;
            std::tm tmv{};
            localtime_r(&tt, &tmv);
            char b[32];
            std::snprintf(b, sizeof b, "%02d:%02d:%02d.%06d",
                          tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (int)us);
            return std::string(b);
        };
        const double span_s = got * interval_ns / 1e9;
        const double pre_s  = pre * interval_ns / 1e9;
        const double post_s = post * interval_ns / 1e9;
        const double arm_ms = std::chrono::duration<double, std::milli>(t_run - t_arm).count();
        // Untriggered the window simply began at RunBlock; triggered, it is
        // centred on the derived edge, which is what a kernel log has to be
        // read against.
        const auto t_fire = t_ready - std::chrono::microseconds(
                                (long long)(post_s * 1e6 + 0.5));
        const std::string t0 = hhmmss(armed ? t_fire - std::chrono::microseconds(
                                                  (long long)(pre_s * 1e6 + 0.5))
                                            : t_run);
        const std::string t1 = hhmmss((armed ? t_fire : t_run)
                                      + std::chrono::microseconds(
                                            (long long)((armed ? post_s : span_s) * 1e6 + 0.5)));
        // THE NOTE REPORTS WHAT WAS ARMED, including the dwell in BOTH units:
        // microseconds is what the user set, samples is what the instrument
        // was actually given, and the two diverge whenever the timebase moves.
        char dw[64] = "";
        if (dwell_samples)
            std::snprintf(dw, sizeof dw, " held > %.4g us (%u samples)",
                          tg_us, dwell_samples);
        char tb_[380];
        std::snprintf(tb_, sizeof tb_,
                      "trigger %s %s %.4g V%s fired %s (derived, 0..3 ms late), %u%% pre "
                      "(t=0 is the trigger, %.4g s before it, %.4g s after), "
                      "window %s..%s",
                      tg_ch == 1 ? "CHB" : "CHA",
                      dwell_samples ? (tg_rise ? "above" : "below")
                                    : (tg_rise ? "rising" : "falling"),
                      tg_v, dw,
                      hhmmss(t_fire).c_str(),
                      (unsigned)(100ull * pre / (n ? n : 1)),
                      pre_s, post_s, t0.c_str(), t1.c_str());
        const std::string trig(tb_);
        char msg[720];
        std::snprintf(msg, sizeof msg,
                      "block capture: %u samples at %.4g ns (%.0f MS/s), %.4g s, "
                      "timebase %u%s, %s, armed %s (RunBlock took %.0f ms) -> %s",
                      got, (double)interval_ns, 1000.0 / interval_ns,
                      span_s, tb,
                      overflow ? ", A CHANNEL CLIPPED" : "",
                      armed ? trig.c_str()
                            : (std::string("untriggered, window ") + t0 + ".." + t1).c_str(),
                      hhmmss(t_arm).c_str(), arm_ms, path.c_str());
        set_note(msg);

        // AND BESIDE THE CAPTURE, because the note is not a durable record.
        // On 2026-12-05 the 20:19 window note never reached the CSV at all:
        // Capture was switched off while the block was still writing and
        // close()'s own note overwrote it before the 1 Hz tick sampled it, so
        // the capture's placement had to be reconstructed from a gap in the
        // streaming columns. The trigger time is the whole point of a triggered
        // capture; it travels with the file.
        if (FILE* mf = std::fopen((path + ".meta").c_str(), "wb")) {
            std::fwrite(msg, 1, std::strlen(msg), mf);
            std::fputc('\n', mf);
            std::fflush(mf);
            ::fsync(fileno(mf));
            std::fclose(mf);
        }
        open_stream();
    }
    std::string note;

    void set_note(const std::string& t) {
        std::lock_guard<std::mutex> g(m);
        note = t;
    }

    static void on_stream(int16_t, int32_t n, uint32_t start, int16_t overflow,
                          uint32_t, int16_t, int16_t, void* param) {
        static_cast<Impl*>(param)->accumulate(n, start, overflow);
    }

    void accumulate(int32_t n, uint32_t start, int16_t overflow) {
        if (n <= 0) return;
        std::lock_guard<std::mutex> g(m);
        for (int c = 0; c < 2; ++c) {
            if (!spec.ch[c].set) continue;
            const double scale = spec.ch[c].range_v / (double)PS5000_MAX_VALUE;
            double lo = acc[c].vmin, hi = acc[c].vmax;
            for (int32_t i = 0; i < n; ++i) {
                const size_t k = start + (size_t)i;
                if (k >= bmin[c].size() || k >= bmax[c].size()) break;
                const double a = bmin[c][k] * scale;
                const double b = bmax[c][k] * scale;
                if (std::isnan(lo) || a < lo) lo = a;
                if (std::isnan(hi) || b > hi) hi = b;
            }
            acc[c].vmin = lo;
            acc[c].vmax = hi;
            // A clipped reading is a real LOWER BOUND on the excursion, so it is
            // kept rather than dropped: a gap would hide that something large
            // happened, which is the opposite of useful here. The flag is what
            // tells the reader the range needs widening.
            if (overflow & (1 << c)) acc[c].overflow = true;
        }
    }

    void open_run() {
        PICO_STATUS s = ps5000OpenUnit(&h);
        if (s != PICO_OK) {
            // Much the likeliest cause is that Pico's own software holds the
            // instrument — a legitimate state, not an error to retry in a loop.
            // The switch is the retry.
            set_note("cannot open the scope (0x" + hex(s) +
                     ") — another program probably has it; capture stays off");
            h = 0;
            want.store(false, std::memory_order_relaxed);
            return;
        }
        // The serial is a cross-check and never a selector: ps5000 has no
        // open-by-serial call, so this is the only place a swapped instrument
        // can be caught before its inputs are logged under another scope's rail
        // names.
        int8_t sn[64] = {0};
        int16_t need = 0;
        std::string serial;
        if (ps5000GetUnitInfo(h, sn, sizeof sn, &need, PICO_BATCH_AND_SERIAL) == PICO_OK)
            serial = (const char*)sn;
        std::string warn;
        if (!serial.empty() && !spec.serial.empty() && serial != spec.serial)
            warn = "; CONFIG IS FOR " + spec.serial + " BUT THIS SCOPE IS " + serial +
                   " — the rail labels may name the wrong rails";

        open_stream(warn);
    }

    // Channel setup plus RunStreaming, on an ALREADY-OPEN handle. Split out of
    // open_run() so a block capture can stop streaming, take its waveform and
    // put streaming back without closing and reopening the instrument --
    // reopening takes seconds and would drop the claim, letting another
    // program take the scope in the gap.
    void open_stream(const std::string& warn = std::string()) {
        if (!h) return;
        PICO_STATUS s;
        for (int c = 0; c < 2; ++c) {
            const ChannelSpec& ch = spec.ch[c];
            const PS5000_CHANNEL k = c == 0 ? PS5000_CHANNEL_A : PS5000_CHANNEL_B;
            s = ps5000SetChannel(h, k, ch.set ? 1 : 0, ch.dc ? 1 : 0,
                                 range_for(ch.range_v));
            if (s != PICO_OK) return fail("SetChannel", s);
            if (!ch.set) continue;
            bmax[c].assign(kBufLen, 0);
            bmin[c].assign(kBufLen, 0);
            // BOTH buffers, which is what selects aggregate (min/max) mode on
            // this API. With a single buffer the downsample ratio DECIMATES
            // instead — and a decimated stream cannot see a transient at all,
            // which would quietly defeat the entire purpose of this probe.
            s = ps5000SetDataBuffers(h, k, bmax[c].data(), bmin[c].data(), kBufLen);
            if (s != PICO_OK) return fail("SetDataBuffers", s);
        }
        uint32_t interval = kIntervalUs;
        s = ps5000RunStreaming(h, &interval, PS5000_US, 0, 1000000000u,
                               0 /*autoStop*/, kRatio, (uint32_t)kBufLen);
        if (s != PICO_OK) return fail("RunStreaming", s);

        live.store(true, std::memory_order_relaxed);
        if (!warn.empty() || !live_noted) {
            char m2[320];
            std::snprintf(m2, sizeof m2,
                          "capturing: %u us/sample, min/max over %u-sample buckets%s",
                          interval, kRatio, warn.c_str());
            set_note(m2);
            live_noted = true;
        }
    }

    void fail(const char* what, PICO_STATUS s) {
        set_note(std::string(what) + " failed (0x" + hex(s) + ")");
        close();
        want.store(false, std::memory_order_relaxed);
    }

    void close() {
        if (h) {
            ps5000Stop(h);
            ps5000CloseUnit(h);
            h = 0;
        }
        live_noted = false;
        if (live.exchange(false, std::memory_order_relaxed))
            set_note("capture off — the scope is free for other software");
        std::lock_guard<std::mutex> g(m);
        acc[0] = Extremes{};
        acc[1] = Extremes{};
    }

    void loop() {
        while (!quit.load(std::memory_order_relaxed)) {
            const bool w = want.load(std::memory_order_relaxed);
            const bool l = live.load(std::memory_order_relaxed);
            if (w && !l) {
                // One attempt per request, so a refused claim does not spin.
                if (retry.exchange(false, std::memory_order_relaxed)) open_run();
            } else if (!w && l) {
                close();
            } else if (l && blk_want.load(std::memory_order_relaxed)) {
                do_block();
            } else if (l) {
                // Drives on_stream(). A failure means the scope went away
                // mid-capture: drop the claim and say so once.
                const PICO_STATUS s = ps5000GetStreamingLatestValues(h, &Impl::on_stream, this);
                if (s != PICO_OK && s != PICO_BUSY) {
                    set_note("streaming stopped (0x" + hex(s) + ") — releasing the scope");
                    close();
                    want.store(false, std::memory_order_relaxed);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(kPollMs));
        }
        if (live.load(std::memory_order_relaxed)) close();
    }
};

Scope::Scope(Spec s) : p_(new Impl(std::move(s))) {}
Scope::~Scope() { shutdown(); }

void Scope::start() {
    if (p_->th.joinable()) return;
    p_->th = std::thread([this] { p_->loop(); });
}

void Scope::shutdown() {
    if (!p_ || !p_->th.joinable()) return;
    p_->quit.store(true, std::memory_order_relaxed);
    p_->th.join();
}

void Scope::set_capture(bool on) {
    p_->want.store(on, std::memory_order_relaxed);
    // A fresh request re-arms the single attempt, so flicking the switch off and
    // on is a deliberate retry. Without this one refused claim — the GUI held
    // the scope at that moment — would be permanent for the session.
    if (on) p_->retry.store(true, std::memory_order_relaxed);
}

bool Scope::capturing() const { return p_->live.load(std::memory_order_relaxed); }

bool Scope::trigger(int& ch, double& volts, bool& below, double& us) const {
    std::lock_guard<std::mutex> g(p_->m);
    ch = p_->spec.trigger_ch; volts = p_->spec.trigger_v;
    below = !p_->spec.trigger_rise; us = p_->spec.trigger_us;
    return volts > 0.0;
}

void Scope::set_trigger(int ch, double volts, bool below, double us) {
    // Guarded by the same mutex the block path reads the spec under, so a
    // change cannot land halfway through an arming sequence. It takes effect
    // on the NEXT block; a capture already waiting is left alone, because
    // re-arming mid-wait would silently discard a window the user is waiting on.
    std::lock_guard<std::mutex> g(p_->m);
    p_->spec.trigger_ch = ch;
    p_->spec.trigger_v = volts;
    p_->spec.trigger_rise = !below;
    p_->spec.trigger_us = us;
}

void Scope::request_block(const std::string& path, uint32_t samples) {
    {
        std::lock_guard<std::mutex> g(p_->m);
        p_->blk_path = path;
        p_->blk_n = samples;
    }
    p_->blk_want.store(true, std::memory_order_relaxed);
}

bool Scope::block_pending() const {
    return p_->blk_want.load(std::memory_order_relaxed);
}

uint32_t Scope::block_generation() const {
    return p_->blk_gen.load(std::memory_order_acquire);
}

void Scope::take(Extremes out[2]) {
    std::lock_guard<std::mutex> g(p_->m);
    out[0] = p_->acc[0];
    out[1] = p_->acc[1];
    p_->acc[0] = Extremes{};
    p_->acc[1] = Extremes{};
}

std::string Scope::note() const {
    std::lock_guard<std::mutex> g(p_->m);
    return p_->note;
}

}  // namespace scope
