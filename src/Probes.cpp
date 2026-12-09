#include "Probes.h"

// Compile-time removal of the MemryX Python telemetry helper. See the note at
// start_power_helper()'s call site.
#ifndef MB_MEMRYX_TELEMETRY
#define MB_MEMRYX_TELEMETRY 1
#endif

#include <fcntl.h>
#include <glob.h>
#include <termios.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#if MB_HAVE_HAILO
#include <hailo/hailort.hpp>
#endif

#if MB_HAVE_FTDI
#include <libftdi1/ftdi.h>
#endif

// NOT ps5000Api.h — it and libftdi1/ftdi.h both declare an unscoped global
// `NONE` and cannot share a translation unit. scope_pico.h is SDK-free by
// design, so it is included unconditionally and the config loader below parses
// picoscope.conf even on a host with no Pico SDK; only scope_pico.cpp and
// PicoScopeProbe are gated on MB_HAVE_PICOSCOPE.
#include "scope_pico.h"

#include <chrono>
#include <mutex>
#include <thread>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>

namespace {

const double kNaN = std::nan("");

// A die temperature outside this band is not a measurement, it is a driver
// sentinel. The MX3 publishes 65262000 (= -274 °C read as unsigned 16-bit,
// just below absolute zero) on every sensor once the chip stops answering
// admin commands — `memryx: admin timeout ... subop 17` in dmesg. Reporting
// that verbatim is worse than reporting nothing: since no graph clips its data
// any more, one bogus sample re-tops the temperature axis at ~72000 °C and
// squashes every real card into the bottom pixel row. NaN draws as a gap and
// leaves the axis alone, which is what "this sensor has no reading" should
// look like.
constexpr double kTempMinPlausible = -40.0;
constexpr double kTempMaxPlausible = 150.0;

inline double plausible_temp(double c) {
    return (c >= kTempMinPlausible && c <= kTempMaxPlausible) ? c : kNaN;
}

// Same idea as plausible_temp, and load-bearing for the same reason: vendor
// SDKs return an in-band sentinel instead of failing when a reading is not
// available. A MemryX MX3 without power telemetry answers get_power() with
// 0xFFFFFFFF mW, which becomes 4294967.295 W.
//
// That number is far more damaging than the temperature sentinel, because
// power_for_device() returns the MAX over a card's power metrics and that value
// becomes the engine's watts. NaN is skipped by that max, so a real folded
// INA228 reading still wins — but 4294967.295 is a finite number, so it wins
// instead and every fps/W and mJ/frame figure for that card is wrong by six
// orders of magnitude.
//
// 0 W is deliberately INSIDE the range: it is a real INA228 overflow signal and
// a genuine idle reading, so it must pass through as a value, not become a gap.
// The ceiling is generous on purpose — the largest thing this app legitimately
// measures is whole-board draw through the POWER-Z, ~25 W — so 1000 W cannot
// reject a real reading while still catching a 32-bit sentinel.
//
// Like plausible_temp: map to NaN, never clamp. A fabricated in-range number
// sitting next to genuine readings is worse than an empty field.
constexpr double kPowerMinPlausible = 0.0;
constexpr double kPowerMaxPlausible = 1000.0;

inline double plausible_power(double w) {
    return (w >= kPowerMinPlausible && w <= kPowerMaxPlausible) ? w : kNaN;
}

std::string read_file(const std::string& path) {
    std::ifstream f(path);
    if (!f) return {};
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool file_exists(const std::string& path) {
    std::ifstream f(path);
    return f.good();
}

std::vector<std::string> glob_paths(const std::string& pattern) {
    std::vector<std::string> out;
    glob_t g{};
    if (glob(pattern.c_str(), 0, nullptr, &g) == 0)
        for (size_t i = 0; i < g.gl_pathc; ++i) out.emplace_back(g.gl_pathv[i]);
    globfree(&g);
    return out;
}

std::string basename_of(const std::string& p) {
    auto s = p.find_last_of('/');
    return s == std::string::npos ? p : p.substr(s + 1);
}

// Strip trailing newline / space / NUL — sysfs strings and device-tree strings
// respectively.
std::string trim_sysfs(std::string s) {
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ' || !s.back()))
        s.pop_back();
    return s;
}

// Short board name for an SoC platform: "Qualcomm Technologies, Inc. Addons IQ
// 9075 EVK" -> "IQ9075". Falls back to the SoC id ("QCS9075"), then to "".
std::string board_name() {
    std::string model = trim_sysfs(read_file("/proc/device-tree/model"));
    std::smatch m;
    static const std::regex re(R"(\b(IQ|QCS|QRB|SA)[- ]?(\d{4}[A-Z]?)\b)");
    if (std::regex_search(model, m, re)) return m[1].str() + m[2].str();
    return trim_sysfs(read_file("/sys/devices/soc0/machine"));
}

// Full PCIe BDF (e.g. "0000:47:00.0") of the first device with this vendor id.
std::string find_pci_bdf_by_vendor(unsigned vendor) {
    for (const auto& d : glob_paths("/sys/bus/pci/devices/*")) {
        std::string v = read_file(d + "/vendor");
        if (static_cast<unsigned>(std::strtoul(v.c_str(), nullptr, 16)) == vendor)
            return basename_of(d);
    }
    return {};
}

// Run a shell command and capture stdout. Commands are built from trusted
// binary paths + device nodes discovered from the filesystem.
std::string run_capture(const std::string& cmd) {
    std::string out;
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) return out;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), p)) > 0) out.append(buf, n);
    pclose(p);
    return out;
}

#if MB_HAVE_HAILO
// ---------------------------------------------------------------------------
// Hailo-8 — TS0/TS1 + firmware-averaged power via the HailoRT C++ runtime API.
// Temperature reads are passive; the power session is *not* — it uses the
// shared firmware averaging buffer (and disables OCP while active), so it can
// interfere with, or be clobbered by, another HailoRT power client. Included
// here at the user's request. Auto-recovers the buffer after repeated misses.
// ---------------------------------------------------------------------------
class HailoProbe : public DeviceProbe {
public:
    const char* name() const override { return "Hailo"; }

    bool discover() {
        auto ids = hailort::Device::scan();
        if (!ids || ids->empty()) return false;
        bdf_ = ids->at(0);  // HailoRT device ids are the PCIe BDF
        auto dev = hailort::Device::create(ids->at(0));
        if (!dev) return false;
        dev_ = dev.release();

        temp_metrics_.push_back({"Hailo TS0", "°C"});
        temp_metrics_.push_back({"Hailo TS1", "°C"});
        temp_values_.assign(2, kNaN);

        if (start_power()) {
            has_power_ = true;
            power_metrics_.push_back({"Hailo POW", "W"});
            power_values_.assign(1, kNaN);
        }

        // The NN core clock lives in the extended device information — not
        // under any name containing "frequency", which is why a naive grep of
        // the headers suggests HailoRT exposes no clock at all. It does.
        if (dev_->get_extended_device_information()) {
            freq_metrics_.push_back({"Hailo CLK", "MHz"});
            freq_values_.assign(1, kNaN);
        }
        return true;
    }

    void poll() override {
        auto t = dev_->get_chip_temperature();
        if (t) {
            temp_values_[0] = t.value().ts0_temperature;
            temp_values_[1] = t.value().ts1_temperature;
        } else {
            temp_values_[0] = temp_values_[1] = kNaN;
        }
        if (!freq_values_.empty()) {
            auto x = dev_->get_extended_device_information();
            freq_values_[0] = x ? x->neural_network_core_clock_rate / 1e6 : kNaN;
        }
        if (has_power_) {
            auto p = dev_->get_power_measurement(HAILO_MEASUREMENT_BUFFER_INDEX_0,
                                                 true);
            if (p) {
                power_values_[0] = plausible_power(p.value().average_value);
                power_fail_ = 0;
            } else {
                power_values_[0] = kNaN;
                if (++power_fail_ >= 3) {  // another client clobbered us
                    start_power();
                    power_fail_ = 0;
                }
            }
        }
    }

    ~HailoProbe() override {
        if (dev_ && has_power_) dev_->stop_power_measurement();
    }

private:
    bool start_power() {
        // The firmware runs its own periodic sampling on the OCP DVM by
        // default; stop it first (ignoring errors) so our session can claim the
        // buffer, then take it over. This also recovers a session another
        // HailoRT client clobbered.
        dev_->stop_power_measurement();
        if (dev_->set_power_measurement(HAILO_MEASUREMENT_BUFFER_INDEX_0,
                                        HAILO_DVM_OPTIONS_AUTO,
                                        HAILO_POWER_MEASUREMENT_TYPES__POWER) !=
            HAILO_SUCCESS)
            return false;
        return dev_->start_power_measurement(HAILO_AVERAGE_FACTOR_256,
                                             HAILO_SAMPLING_PERIOD_1100US) ==
               HAILO_SUCCESS;
    }

    std::unique_ptr<hailort::Device> dev_;
    bool has_power_ = false;
    int power_fail_ = 0;
};
#endif  // MB_HAVE_HAILO

// ---------------------------------------------------------------------------
// DeepX M1 — `dxrt-cli -s`, per-NPU temperature lines (reads the kernel driver;
// works even with the runtime daemon stopped, never claims the device).
// ---------------------------------------------------------------------------
class DeepXProbe : public DeviceProbe {
public:
    const char* name() const override { return "DeepX"; }

    bool discover() {
        for (const char* c : {"/usr/local/bin/dxrt-cli", "dxrt-cli"}) {
            if (std::string(c)[0] != '/' || file_exists(c)) { cli_ = c; break; }
        }
        if (cli_.empty()) cli_ = "dxrt-cli";
        Reading r = read_status();
        if (r.temps.empty()) return false;
        bdf_ = find_pci_bdf_by_vendor(0x1ff4);  // DeepX
        for (size_t i = 0; i < r.temps.size(); ++i) {
            temp_metrics_.push_back({"DeepX T" + std::to_string(i), "°C"});
            temp_values_.push_back(r.temps[i]);
        }
        for (size_t i = 0; i < r.clocks.size(); ++i) {
            freq_metrics_.push_back({"DeepX C" + std::to_string(i), "MHz"});
            freq_values_.push_back(r.clocks[i]);
        }
        return true;
    }

    void poll() override {
        Reading r = read_status();
        for (size_t i = 0; i < temp_values_.size(); ++i)
            temp_values_[i] = (i < r.temps.size()) ? r.temps[i] : kNaN;
        for (size_t i = 0; i < freq_values_.size(); ++i)
            freq_values_[i] = (i < r.clocks.size()) ? r.clocks[i] : kNaN;
    }

private:
    struct Reading {
        std::vector<double> temps;
        std::vector<double> clocks;  // MHz
    };

    // One `dxrt-cli -s` shell-out yields both, from the same line:
    //   NPU 0: voltage 750 mV, clock 1000 MHz, temperature 51'C
    // Parsing them together keeps it to one subprocess per poll.
    Reading read_status() {
        std::string out = run_capture("timeout 5 " + cli_ + " -s 2>/dev/null");
        static const std::regex re_t(
            R"(NPU\s+(\d+)\s*:.*?temperature\s+([\d.]+)\s*'?\s*C)");
        static const std::regex re_c(
            R"(NPU\s+(\d+)\s*:.*?clock\s+([\d.]+)\s*MHz)");
        std::map<int, double> t_by_idx, c_by_idx;
        std::istringstream is(out);
        std::string line;
        while (std::getline(is, line)) {
            std::smatch m;
            if (std::regex_search(line, m, re_t))
                t_by_idx[std::stoi(m[1])] = std::stod(m[2]);
            if (std::regex_search(line, m, re_c))
                c_by_idx[std::stoi(m[1])] = std::stod(m[2]);
        }
        Reading r;
        for (auto& [idx, v] : t_by_idx) { (void)idx; r.temps.push_back(v); }
        for (auto& [idx, v] : c_by_idx) { (void)idx; r.clocks.push_back(v); }
        return r;
    }

    std::string cli_;
};

// ---------------------------------------------------------------------------
// MemryX MX3 — per-MPU temperature from sysfs/hwmon (pure kernel reads;
// the device is shared through the mxa-manager daemon regardless).
// ---------------------------------------------------------------------------
class MemryXProbe : public DeviceProbe {
public:
    const char* name() const override { return "MemryX"; }

    bool discover() {
        for (const auto& d : glob_paths("/sys/class/hwmon/hwmon*")) {
            std::string nm = read_file(d + "/name");
            while (!nm.empty() && (nm.back() == '\n' || nm.back() == ' '))
                nm.pop_back();
            if (nm != "memx0") continue;
            hwmon_ = d;
            break;
        }
        if (hwmon_.empty()) return false;
        for (int i = 1; i <= 16; ++i) {
            std::string raw = read_file(hwmon_ + "/temp" + std::to_string(i) +
                                        "_input");
            if (raw.find_first_of("0123456789") == std::string::npos) continue;
            slots_.push_back(i);
        }
        if (slots_.empty()) return false;
        bdf_ = find_pci_bdf_by_vendor(0x1fe9);  // MemryX
        for (size_t i = 0; i < slots_.size(); ++i) {
            temp_metrics_.push_back({"MemryX T" + std::to_string(i), "°C"});
            temp_values_.push_back(kNaN);
        }

        // Power comes only from the MemryX SDK, which lives in a Python venv.
        // Python import is ~4 s, so a per-tick shell-out is impossible; instead
        // run a persistent helper that connects once to the mxa-manager daemon
        // (multi-process-safe) and streams power once per second.
        // -DMB_MEMRYX_TELEMETRY=0 removes this helper entirely: no second mxa
        // client on the card, no get_power()/get_frequency_effective() I2C
        // traffic during a run. That is the configuration `mx_bench` runs in,
        // and it is the ONLY remaining difference between our depth-8 path and
        // the vendor tool's after the clock-write hypothesis was disproved
        // (2026-09-15, wedged at t=14 and t=10 with the setter already inert).
        //
        // Cost while it is off: MemryX loses its POW reading, so fps/W and
        // mJ/frame are NaN for that card, and the Frequency graph is empty.
        // Deliberate -- "never estimate watts" still applies.
        if (MB_MEMRYX_TELEMETRY && start_power_helper()) {
            power_metrics_.push_back({"MemryX POW", "W"});
            power_values_.assign(1, kNaN);
            // Same helper, same stream — the clocks ride along for free. One
            // per chip, matching the per-chip temperature sensors, so a
            // throttling dip can be read against the die that caused it.
            for (size_t i = 0; i < slots_.size(); ++i) {
                freq_metrics_.push_back({"MemryX C" + std::to_string(i), "MHz"});
                freq_values_.push_back(kNaN);
            }
        }

        poll();
        return true;
    }

    void poll() override {
        for (size_t i = 0; i < slots_.size(); ++i) {
            std::string raw = read_file(hwmon_ + "/temp" +
                                        std::to_string(slots_[i]) + "_input");
            try {
                temp_values_[i] =
                    raw.empty() ? kNaN : plausible_temp(std::stod(raw) / 1000.0);
            } catch (...) {
                temp_values_[i] = kNaN;
            }
        }
        if (power_fd_ >= 0) {
            drain_power_helper();
            power_values_[0] = plausible_power(last_power_);
            for (size_t i = 0; i < freq_values_.size(); ++i)
                freq_values_[i] = i < last_freqs_.size() ? last_freqs_[i] : kNaN;
        }
    }

    ~MemryXProbe() override {
        if (helper_pid_ > 0) {
            kill(helper_pid_, SIGTERM);
            waitpid(helper_pid_, nullptr, 0);
        }
        if (power_fd_ >= 0) close(power_fd_);
    }

private:
    // Locate a Python interpreter whose venv actually has the `memryx` package.
    static std::string find_memryx_python() {
        if (const char* env = std::getenv("MB_MEMRYX_PYTHON"))
            if (file_exists(env)) return env;
        std::vector<std::string> venvs;
        if (const char* home = std::getenv("HOME"))
            venvs.push_back(std::string(home) + "/mb-edgeai/memryx-env");
        for (const auto& v : venvs) {
            if (glob_paths(v + "/lib/python*/site-packages/memryx").empty())
                continue;
            std::string py = v + "/bin/python3";
            if (file_exists(py)) return py;
        }
        return {};
    }

    bool start_power_helper() {
        std::string py = find_memryx_python();
        if (py.empty()) return false;
        // os._exit(0) on a write failure, not `break`/`sys.exit`: when the
        // parent goes away the pipe breaks, and a normal exit would still let
        // the interpreter flush stdout on the way out and print
        // "BrokenPipeError ... Exception ignored" to the stderr it inherited
        // from us — i.e. straight into the user's terminal. _exit skips both
        // the traceback and the shutdown flush, so the helper dies silently.
        // Each line is: watts, then one effective MPU clock per chip, in MHz.
        //
        // get_frequency_effective(dev, group) is the reading that drops under
        // thermal throttling; get_frequency() returns the *configured* target
        // and would sit flat at 600/850 however hot the part got. Both take
        // (device, group) — passing a single int raises TypeError.
        //
        // The group index is NOT bounds-checked by the SDK: asking for a group
        // beyond get_total_chip_count() returns nonsense (2 MHz) rather than
        // failing, so the chip count has to gate the loop.
        static const char* kScript =
            "import sys,time,os\n"
            "try:\n"
            " from memryx import mxa\n"
            "except Exception:\n"
            " sys.exit(3)\n"
            "try: n=int(mxa.get_total_chip_count(0))\n"
            "except Exception: n=0\n"
            "while True:\n"
            // get_power() does not raise on a part without power telemetry —
            // it returns 0xFFFFFFFF mW, i.e. 4294967.295 W. Gate it here as
            // well as in plausible_power(), so the sentinel never reaches the
            // pipe and a reader of the raw helper output is not misled either.
            // Bound matches kPowerMaxPlausible: 1e6 mW = 1000 W.
            " try:\n"
            "  _w=mxa.get_power(0)\n"
            "  w=(_w/1000.0) if (0<=_w<1e6) else float('nan')\n"
            " except Exception: w=float('nan')\n"
            " fs=[]\n"
            " for g in range(n):\n"
            "  try: fs.append(float(mxa.get_frequency_effective(0,g)))\n"
            "  except Exception: fs.append(float('nan'))\n"
            " try:\n"
            "  sys.stdout.write(('%.4f'%w)+''.join(' %.1f'%f for f in fs)+'\\n')\n"
            "  sys.stdout.flush()\n"
            " except Exception:\n"
            "  os._exit(0)\n"
            " time.sleep(1)\n";
        int fds[2];
        if (pipe(fds) != 0) return false;
        pid_t pid = fork();
        if (pid < 0) { close(fds[0]); close(fds[1]); return false; }
        if (pid == 0) {  // child
            dup2(fds[1], STDOUT_FILENO);
            close(fds[0]);
            close(fds[1]);
            execl(py.c_str(), py.c_str(), "-u", "-c", kScript,
                  static_cast<char*>(nullptr));
            _exit(127);
        }
        close(fds[1]);
        fcntl(fds[0], F_SETFL, O_NONBLOCK);
        power_fd_ = fds[0];
        helper_pid_ = pid;
        return true;
    }

    void drain_power_helper() {
        char tmp[4096];
        ssize_t n;
        while ((n = read(power_fd_, tmp, sizeof(tmp))) > 0)
            pbuf_.append(tmp, n);
        size_t nl = pbuf_.rfind('\n');
        if (nl == std::string::npos) return;
        std::string complete = pbuf_.substr(0, nl);
        pbuf_.erase(0, nl + 1);
        size_t last = complete.rfind('\n');
        std::string line =
            (last == std::string::npos) ? complete : complete.substr(last + 1);
        std::istringstream ls(line);
        double w = kNaN;
        if (!(ls >> w)) return;
        last_power_ = w;
        std::vector<double> fs;
        for (double f; ls >> f;) fs.push_back(f);
        if (!fs.empty()) last_freqs_ = std::move(fs);
    }

    std::string hwmon_;
    std::vector<int> slots_;
    int power_fd_ = -1;
    pid_t helper_pid_ = -1;
    double last_power_ = kNaN;
    std::vector<double> last_freqs_;   // one effective clock per chip
    std::string pbuf_;
};

// ---------------------------------------------------------------------------
// Axelera Metis — ONE TEMPERATURE PATH, the board controller.
//
// `axcmd --board-temp` reads an I2C part at 0x48 over the board controller's
// own command channel (`CMD_BOARD_CTRL_SENSOR_TEMP`, 705), published as
// BRD<n>. One sensor on this board, a **0.0625 °C LSB**, and it is live:
// 50.81 → 50.87 → 50.94 over a few minutes of an idle fanless card. The board
// controller answers in any app-firmware state — it is the part that boots the
// card — so this reads on a cold card, in bootloader, and under load alike.
// Present in 1.7.0 and 1.8.0, so it needs no SDK upgrade.
//
// **THE COLLECTOR LOG RING (SYS, AI0–AI3) IS GONE — dropped 2026-12-05 at the
// user's decision, "unreliable, suspicious".** It was five 1 °C values scraped
// from `triton_trace --slog --peek` after raising the device log level to
// `inf:collector`, and it was the only per-aicore instrument there was. Three
// things ended it, and this comment is here so it is not reintroduced for the
// per-core detail:
//
//   - **It freezes silently.** Measured 2026-12-03 over an 85-minute log
//     spanning a 30-minute load cycle and a 54-minute cooldown: all five
//     columns held exactly ONE distinct value each (45/45/44/46/46) across all
//     5 084 rows while every other sensor moved 30–50 °C and the card's own
//     clocks went 50 → 800 → 50 MHz. It had been stuck across an app restart.
//     Zero variance where variance is certain is not a measurement.
//   - **Reading it was not passive.** The ring is empty at the firmware's
//     default log level, so the probe raised that level — a *global* device
//     state write, and the one write any probe here made. Its trigger was
//     "firmware present but no core_temps", which fires the instant a
//     benchmark's axr_device_connect() finishes uploading firmware: the worst
//     possible moment to open a second handle on this card. 2026-09-20 the
//     write landed one second after an upload and the link went down. That was
//     worked around with a busy gate rather than fixed.
//   - **`triton_trace` is on the card's critical path when it runs.** On
//     2026-12-05 a `triton_trace` process threw a kernel WARNING
//     (`path_noexec`, fs/exec.c:118, via mmap) 977 ms before a `Link down`
//     that killed the card — in a run where this probe had correctly declined
//     to touch the collector. Not a demonstrated cause; reason enough not to
//     be a second client on a card with this wedge history for a reading that
//     is frozen half the time.
//
// Voyager 1.9.0 moves further away from it, dropping the device log level to
// `err` by default for throughput — and `err` is the level the ring has to
// raise. So the per-aicore reading is not coming back by upgrading either.
//
// Consequence for logs: `<bdf>_SYS` and `<bdf>_AI0..3` stop being written.
// `csv-to-html-plot.py` still parses them, deliberately, because logs on disk
// carry them — same rule as the pre-2026-09-03 bare `_INA228` spelling.
//
// There is also a proper C entry point for the board sensor —
// `axl_dev_get_board_ctrl_sensor_temp()` in `/opt/axelera/*/include/libaxldev.h`,
// exported from libaxldev.so. It is deliberately NOT used: calling it means
// this probe holding an `axl_dev` handle of its own, i.e. a second opener on a
// card with a documented wedge history, where the shell-out is the same class
// of control-plane read the clock poll already makes safely every tick.
//
// **ONE COMMAND PER `axcmd` INVOCATION.** `--clock-all-actual --board-temp`
// runs the clock command and drops the temperature one *silently*, rc=0, and
// reversing the argv order makes no difference — the dispatch order is
// internal. So the two reads are two processes; joining them to save a fork
// would quietly cost the temperature.
//
// Presence is keyed on the /dev/metis-0:* node, not on a reading: the card
// registers as soon as the node exists, with NaN until data flows, so a
// present-but-silent Metis stays visible in the UI instead of vanishing.
// ---------------------------------------------------------------------------
class AxeleraProbe : public DeviceProbe {
public:
    const char* name() const override { return "Axelera"; }

    bool discover() {
        auto nodes = glob_paths("/dev/metis-0:*");
        if (nodes.empty()) return false;  // genuinely no Metis on this host
        device_ = basename_of(nodes.front());  // e.g. "metis-0:c6:0"

        bdf_ = find_pci_bdf_by_vendor(0x1f9d);  // Axelera

        // Both series come from `axcmd`, in two invocations (see the header:
        // one command per invocation, or the second is silently dropped).
        //
        // Per-AI-core clock: `--clock-all-actual` reports the *actual*
        // hardware frequency per clock domain, which is the one that moves —
        // the cores idle at 50 MHz against a configured 800. `--get-ck-profile`
        // returns only the configured profile and would sit flat. One series
        // per core, so a core that never leaves idle is visible as such.
        //
        // NEWEST runtime, not the oldest. glob() returns sorted, so .front()
        // is runtime-1.7.0 on a host where 1.8 sits beside it, and a 1.7 tool
        // against 1.8 firmware is a mismatch the card reports. Same rule CMake
        // already follows for AXR_LIB.
        auto axcmds = glob_paths("/opt/axelera/runtime-*/bin/axcmd");
        if (!axcmds.empty()) {
            axcmd_ = axcmds.back();
            for (int i = 0; i < 4; ++i) {
                freq_metrics_.push_back({"Axelera C" + std::to_string(i), "MHz"});
                freq_values_.push_back(kNaN);
            }

            // The live temperature path (see the header): one BRD<n> series per
            // board-controller sensor. Enumerated ONCE here rather than assumed,
            // because the count is a property of the board and this one carries
            // a single sensor; the metric list is fixed at discovery and the CSV
            // header is written from it, so it cannot grow later.
            //
            // A failed probe still declares BRD0. The board controller answers
            // whatever state the card's app firmware is in — it is the part that
            // boots the card — so an empty read here is a transient (the channel
            // does desync; an unsupported command is enough, which is how
            // `--bc-board-phase` was found to be unimplemented on this board
            // controller's v1.4 firmware), and a transient must not cost the
            // column for the rest of the session.
            auto brd = read_board_temps();
            size_t n = brd.empty() ? 1 : brd.size();
            for (size_t i = 0; i < n; ++i) {
                temp_metrics_.push_back({"Axelera BRD" + std::to_string(i), "°C"});
                temp_values_.push_back(kNaN);
            }
            board_count_ = n;
        } else {
            // No runtime on this host, so nothing can read the card. Declare
            // the one column anyway and say why it is empty: the metric list
            // is fixed at discovery and a column cannot appear later.
            temp_metrics_.push_back({"Axelera BRD0", "°C"});
            temp_values_.push_back(kNaN);
            board_count_ = 1;
            note_ = "axcmd not found — install the Axelera runtime";
        }

        poll();  // seed values + set note_
        return true;
    }

    void poll() override {
        if (axcmd_.empty()) return;          // note_ set at discovery
        auto brd = read_board_temps();
        for (size_t i = 0; i < board_count_; ++i)
            temp_values_[i] = (i < brd.size()) ? brd[i] : kNaN;
        auto clocks = read_clocks();
        for (size_t i = 0; i < freq_values_.size(); ++i)
            freq_values_[i] = (i < clocks.size()) ? clocks[i] : kNaN;

        // NAME WHY A READING IS MISSING, rather than leaving a bare gap. The
        // two reads fail independently and for different reasons, and the
        // clock one is the informative case: the board controller answers in
        // any firmware state, while the clock command needs app firmware, so
        // "temperature but no clocks" IS the bootloader state — which is what
        // the card sits in after a cold boot and after a wedge. This replaces
        // the version-mismatch banner the retired `triton_trace` peek carried;
        // axcmd prints no such banner, so it is derived from which read
        // succeeded instead of scraped.
        const bool have_t = !brd.empty(), have_c = !clocks.empty();
        if (have_t && !have_c)
            note_ = "no app firmware — clocks unavailable until a model loads "
                    "it (board temperature still reads)";
        else if (!have_t && have_c)
            note_ = "board controller did not answer — temperature unavailable";
        else if (!have_t && !have_c)
            note_ = "axcmd returned nothing — card unreachable";
        else
            note_.clear();
    }

private:
    // "aicore0: 800MHz" -> 800, indexed by core.
    std::vector<double> read_clocks() {
        std::string out = run_capture("timeout 4 " + axcmd_ + " --device " +
                                      device_ + " --clock-all-actual 2>/dev/null");
        static const std::regex re(R"(aicore(\d+)\s*:\s*([\d.]+)\s*MHz)");
        std::map<int, double> by_idx;
        for (std::sregex_iterator it(out.begin(), out.end(), re), end;
             it != end; ++it) {
            by_idx[std::stoi((*it)[1])] = std::stod((*it)[2]);
        }
        std::vector<double> v;
        for (auto& [idx, f] : by_idx) { (void)idx; v.push_back(f); }
        return v;
    }

    // "0: temp_sensor0@48 = 50.81" -> 50.81, indexed by the sensor's own idx.
    //
    // NOT gated on whether a benchmark is running: this is a control-plane
    // read on the same handle the clock poll already opens every tick without
    // disturbing it, and a temperature that stopped the moment load arrived
    // would be useless. With the collector write gone, no probe writes device
    // state at all, so there is nothing left to gate.
    std::vector<double> read_board_temps() {
        if (axcmd_.empty()) return {};
        std::string out = run_capture("timeout 4 " + axcmd_ + " --device " +
                                      device_ + " --board-temp 2>/dev/null");
        static const std::regex re(
            R"((\d+)\s*:\s*\S+@[0-9a-fA-F]+\s*=\s*(-?[\d.]+))");
        std::map<int, double> by_idx;
        for (std::sregex_iterator it(out.begin(), out.end(), re), end;
             it != end; ++it) {
            try {
                // Gated like every other temperature here: the board controller
                // can answer an error with a parse-able line, and a fabricated
                // in-range number beside genuine readings is worse than a gap.
                by_idx[std::stoi((*it)[1])] = plausible_temp(std::stod((*it)[2]));
            } catch (...) {}
        }
        std::vector<double> v;
        for (auto& [idx, t] : by_idx) { (void)idx; v.push_back(t); }
        return v;
    }

    std::string device_, axcmd_;
    size_t board_count_ = 0;   // board-controller series
};

// ---------------------------------------------------------------------------
// Qualcomm Dragonwing IQ (IQ-9075 EVK / QCS9075 and relatives) — the NPU here is
// the SoC's own Hexagon NSP, not an M.2 card, so there is no PCIe device and no
// vendor runtime to ask. Temperatures come straight from the kernel's TSENS
// thermal zones (`nsp-<instance>-<block>-<sensor>-thermal`), which is as passive
// as telemetry gets.
//
// Zone naming on this part is nsp-A-B-C: A = NSP instance, B = block within it,
// C = one of two redundant TSENS taps on the same block (they track within a
// degree of each other). We collapse each A/B pair to its **max** and expose one
// metric per block, so a 2x3x2 = 12-zone SoC reads as 6 legend entries.
//
// No power: this board exposes no current sensing anywhere in sysfs — no hwmon
// power*/curr* input, no shunt monitor in the device tree, no powercap/RAPL, and
// the PMIC VADC offers die temperatures and vph_pwr voltage but no current. The
// NSP also shares the package rail with CPU/GPU, so even a package-level number
// would not be an NPU number. Power for this device needs external
// instrumentation (INA228 / PMD2), which this probe deliberately does not fake.
// ---------------------------------------------------------------------------
class QualcommIQProbe : public DeviceProbe {
public:
    const char* name() const override { return name_.c_str(); }

    bool discover() {
        // Group the nsp-A-B-C zones by (instance, block); C is a redundant tap.
        static const std::regex re(R"(^nsp-(\d+)-(\d+)-(\d+)-thermal$)");
        std::map<std::pair<int, int>, std::vector<std::string>> blocks;
        for (const auto& z : glob_paths("/sys/class/thermal/thermal_zone*")) {
            std::string type = trim_sysfs(read_file(z + "/type"));
            std::smatch m;
            if (!std::regex_match(type, m, re)) continue;
            blocks[{std::stoi(m[1]), std::stoi(m[2])}].push_back(z + "/temp");
        }
        if (blocks.empty()) return false;

        name_ = board_name();
        if (name_.empty()) name_ = "Qualcomm";
        bdf_ = trim_sysfs(read_file("/sys/devices/soc0/machine"));  // "QCS9075"

        for (auto& [key, paths] : blocks) {
            char lbl[16];
            std::snprintf(lbl, sizeof(lbl), "N%d-%d", key.first, key.second);
            temp_metrics_.push_back({name_ + " " + lbl, "°C"});
            zones_.push_back(std::move(paths));
        }
        temp_values_.assign(temp_metrics_.size(), kNaN);
        poll();
        return true;
    }

    void poll() override {
        for (size_t i = 0; i < zones_.size(); ++i) {
            double best = kNaN;
            for (const auto& p : zones_[i]) {
                std::string raw = read_file(p);
                if (raw.empty()) continue;
                try {
                    // Gate before the max: a sentinel would otherwise always
                    // win and become this zone's reported temperature.
                    double c = plausible_temp(std::stod(raw) / 1000.0);
                    if (std::isnan(c)) continue;
                    if (std::isnan(best) || c > best) best = c;
                } catch (...) {
                }
            }
            temp_values_[i] = best;
        }
    }

private:
    std::string name_ = "Qualcomm";
    std::vector<std::vector<std::string>> zones_;  // per metric: redundant taps
};

// ---------------------------------------------------------------------------
// Board ambient — a TMP401-family remote/local temperature sensor (TI TMP411 on
// the IQ-9075 EVK, i2c-19 0x4c, sharing that bus with the amc6821 fan
// controller). This is *board* temperature, not NPU die temperature, so it is a
// separate DeviceProbe: it earns its own legend row and its own `avg`, rather
// than dragging the NSP average toward ambient.
//
// Only the sensor's **local** channel (temp1 = the chip's own die = board
// ambient) is exposed. TMP411 also has a valid remote-diode channel (temp2,
// ~65 °C here, temp2_fault=0), but what that diode is wired to isn't knowable
// without the board schematic, so it is deliberately left out rather than
// labelled with a guess.
//
// The chip is absent from every IQ-9075 device tree, so nothing binds it
// automatically — it must be instantiated once (see README). Until then this
// probe finds nothing and simply contributes no row. Reads here are plain sysfs;
// the one-time config write belongs to the in-tree tmp401 driver at bind, not to
// us, so per-tick behaviour stays passive.
// ---------------------------------------------------------------------------
// EdgeCortix SAKURA-II, through the card's own board management controller.
//
// This is the only M.2 card here that measures its OWN 3.3 V rail: the BMC is
// a Renesas RA4M3 (Cortex-M33) on the module, and `bmc telemetry` returns bus
// voltage, current, derived power and two temperatures. So unlike DeepX and
// MemryX -- which have no power sensor and needed an external INA228 shunt --
// this card gives power_for_device() a real number with no harness at all.
//
// ONE-SHOT PER POLL, NEVER A SESSION. The vendor's tools/README warns that
// starting telemetry before inference "may block the card and result in a
// 'Have not enough available Sakura Card' runtime error". That is a long-lived
// telemetry session holding the device; a single `-i 1` invocation does not.
// Verified 2026-12-09 rather than assumed: polling once a second from before a
// model load, through the whole load and a 1000-frame run, captured 40 samples
// and the benchmark measured 788.8 fps against 788.5 unpolled. Do NOT
// "optimise" this into a persistent `-i N` stream -- that is the configuration
// the warning is about, and it is the same second-opener hazard that got the
// Axelera collector ring removed on 2026-12-05.
//
// Purely a reader: `telemetry` queries, it does not configure. The BMC's
// `frequency` command IS a device-state write and is deliberately NOT used
// here -- Probes sets nothing.
class SakuraProbe : public DeviceProbe {
public:
    // Must match accel_name(Accel::Sakura): this name is what pairs the card's
    // watts with its frame rate in power_for_device(), and what device_accent()
    // matches to give the traces the card's colour.
    const char* name() const override { return "Sakura"; }

    bool discover() {
        bdf_ = find_pci_bdf_by_vendor(0x1fdc);
        if (bdf_.empty()) return false;        // no SAKURA-II on this host

        // MERA ships no system install, so the tool lives in whatever
        // developer package was unpacked. $MB_SAKURA_BMC overrides; otherwise
        // take the NEWEST match, the rule CMake and the Axelera probe follow.
        if (const char* env = ::getenv("MB_SAKURA_BMC")) {
            bmc_ = env;
        } else {
            for (const char* pat : {"/opt/edgecortix/*/tools/bmc",
                                    "/home/*/mb-edgeai/*/*/mera_package/tools/bmc"}) {
                auto hits = glob_paths(pat);
                if (!hits.empty()) { bmc_ = hits.back(); break; }
            }
        }
        if (bmc_.empty()) {
            note_ = "SAKURA-II present but no `bmc` tool found — no telemetry "
                    "(set $MB_SAKURA_BMC)";
            return false;
        }

        // Fixed for the process lifetime, like every other probe: Logger writes
        // its header once from these lists, so a column cannot appear later. A
        // failed first read therefore must not cost the columns -- declare them
        // and let poll() leave NaN.
        add(power_metrics_, power_values_, "Sakura POWER", "W");
        add(temp_metrics_, temp_values_, "Sakura TEMP", "\xc2\xb0""C");
        add(temp_metrics_, temp_values_, "Sakura T_SAK", "\xc2\xb0""C");
        add(voltage_metrics_, voltage_values_, "Sakura V3V3", "V");
        add(current_metrics_, current_values_, "Sakura I3V3", "A");
        poll();
        return true;
    }

    void poll() override {
        for (auto& v : power_values_) v = kNaN;
        for (auto& v : temp_values_) v = kNaN;
        for (auto& v : voltage_values_) v = kNaN;
        for (auto& v : current_values_) v = kNaN;

        // `-i 1` is one sample and the process exits; see the header.
        const std::string out = run_capture(
            "timeout 4 " + bmc_ + " telemetry -i 1 -d 0 2>/dev/null");

        // Output is a CSV header then one data row:
        //   V_P3V3,   I_P3V3,   TEMP,      T_SAK,    W_P3V3
        //     3.135,    2.944,     61,         61,   9.22944
        std::istringstream lines(out);
        std::string line;
        while (std::getline(lines, line)) {
            if (line.find("V_P3V3") != std::string::npos) continue;  // header
            double v = kNaN, i = kNaN, t = kNaN, ts = kNaN, w = kNaN;
            std::istringstream f(line);
            std::string tok;
            double* dst[5] = {&v, &i, &t, &ts, &w};
            int n = 0;
            while (n < 5 && std::getline(f, tok, ',')) {
                try { *dst[n] = std::stod(tok); } catch (...) { }
                ++n;
            }
            if (n < 5) continue;                       // not a data row
            power_values_[0]   = plausible_power(w);
            temp_values_[0]    = plausible_temp(t);
            temp_values_[1]    = plausible_temp(ts);
            voltage_values_[0] = v;
            current_values_[0] = i;
            return;                                     // first data row wins
        }
    }

private:
    void add(std::vector<MetricInfo>& m, std::vector<double>& v,
             const std::string& label, const std::string& unit) {
        MetricInfo mi;
        mi.label = label;
        mi.unit = unit;
        mi.device_name = name();
        mi.bdf = bdf_;
        m.push_back(mi);
        v.push_back(kNaN);
    }

    std::string bmc_;
};

class BoardThermalProbe : public DeviceProbe {
public:
    const char* name() const override { return name_.c_str(); }

    bool discover() {
        static const char* kFamily[] = {"tmp411", "tmp401", "tmp431", "tmp432",
                                        "tmp435"};
        for (const auto& d : glob_paths("/sys/class/hwmon/hwmon*")) {
            std::string nm = trim_sysfs(read_file(d + "/name"));
            bool known = false;
            for (const char* f : kFamily) known |= (nm == f);
            if (!known) continue;
            std::string p = d + "/temp1_input";
            if (read_file(p).find_first_of("0123456789") == std::string::npos)
                continue;
            path_ = p;
            // The i2c client this hwmon hangs off is named "<bus>-<addr>", e.g.
            // "19-004c" -> the locator "i2c-19 0x4c" for the legend.
            std::string node = basename_of(realpath_of(d + "/device"));
            unsigned bus = 0, addr = 0;
            if (std::sscanf(node.c_str(), "%u-%x", &bus, &addr) == 2) {
                char buf[64];
                std::snprintf(buf, sizeof(buf), "i2c-%u 0x%02x", bus, addr);
                bdf_ = buf;
            }
            break;
        }
        if (path_.empty()) return false;

        std::string board = board_name();
        name_ = board.empty() ? "Board" : board + " Board";
        temp_metrics_.push_back({name_ + " AMB", "°C"});
        temp_values_.assign(1, kNaN);
        poll();
        return true;
    }

    void poll() override {
        std::string raw = read_file(path_);
        try {
            temp_values_[0] =
                raw.empty() ? kNaN : plausible_temp(std::stod(raw) / 1000.0);
        } catch (...) {
            temp_values_[0] = kNaN;
        }
    }

private:
    static std::string realpath_of(const std::string& p) {
        char buf[PATH_MAX];
        const char* r = realpath(p.c_str(), buf);
        return r ? std::string(r) : std::string();
    }

    std::string name_ = "Board";
    std::string path_;
};

// ---------------------------------------------------------------------------
// ChargerLAB POWER-Z KM003C — a USB-C inline power meter on the board's own
// supply. The in-tree `powerz` hwmon driver already binds its vendor interface
// (bInterfaceClass ff), so this is plain sysfs: no libusb, no claim, nothing
// that could fight the meter's own control app. Passive like every other probe
// here.
//
// WHAT IT MEASURES IS THE WHOLE BOARD, NOT AN NPU. It sits in the USB-C supply
// feeding the EVK, so it reads CPU + GPU + NSP + DRAM + peripherals together.
// That is genuinely useful — it is the only real wattage available on the
// IQ-9075, whose SoC exposes none — but it is NOT per-accelerator power, and it
// must not be fed to `power_for_device()` as a card's draw. The device name
// deliberately matches no `accel_name()`, which is what keeps it out: a card
// with no rail of its own keeps reporting NaN and its efficiency figures stay
// 0, rather than silently inheriting a board-level number ~10x its real draw.
//
// Verified on this EVK 2026-09-07 by loading eight CPU cores: 11.3 W idle ->
// 22.5 W under load and back, with VBUS sagging 19.86 -> 19.75 V. So it really
// is this board's supply, and the voltage/current/power ordering of the graphs
// reads as cause then effect on it.
//
// Only VBUS/IBUS/TEMP are exposed. The driver also publishes in1..in5 (CC1,
// CC2, D+, D-, and the meter's internal VDD) — USB-C signalling levels, not
// board power. A 1.6 V CC line sharing the voltage graph with a 19.9 V bus
// would squash the trace that matters, so they are left out on the same
// principle as BoardThermalProbe's unlabelled remote diode.
// ---------------------------------------------------------------------------
class PowerZProbe : public DeviceProbe {
public:
    const char* name() const override { return name_.c_str(); }

    bool discover() {
        for (const auto& d : glob_paths("/sys/class/hwmon/hwmon*")) {
            if (trim_sysfs(read_file(d + "/name")) != "powerz") continue;
            if (read_file(d + "/in0_input").empty()) continue;
            if (read_file(d + "/curr1_input").empty()) continue;
            volt_path_ = d + "/in0_input";
            curr_path_ = d + "/curr1_input";
            if (!read_file(d + "/temp1_input").empty())
                temp_path_ = d + "/temp1_input";
            // Locator: the USB port path, matching the INA228 bridges' "usb
            // <port>" form. Taken from the hwmon's own device path
            // (.../usb3/3-1/3-1.4/3-1.4:1.0/hwmon/hwmonN) rather than by
            // re-globbing, so it is the port this meter is actually on.
            std::string real = realpath_of(d);
            const std::string iface = ":1.0";
            const size_t c = real.find(iface);
            if (c != std::string::npos) {
                const size_t b = real.rfind('/', c);
                if (b != std::string::npos)
                    bdf_ = "usb " + real.substr(b + 1, c - b - 1);
            }
            break;
        }
        if (volt_path_.empty()) return false;

        sysvoltage_metrics_.push_back({name_ + " SYS VBUS", "V"});
        syscurrent_metrics_.push_back({name_ + " SYS CURRENT", "A"});
        syspower_metrics_.push_back({name_ + " SYS POWER", "W"});
        sysvoltage_values_.assign(1, kNaN);
        syscurrent_values_.assign(1, kNaN);
        syspower_values_.assign(1, kNaN);
        if (!temp_path_.empty()) {
            temp_metrics_.push_back({name_ + " TEMP", "°C"});
            temp_values_.assign(1, kNaN);
        }
        poll();
        return true;
    }

    void poll() override {
        const double v = read_scaled(volt_path_, 1000.0);   // mV -> V
        // The KM003C reports IBUS **negative while the sink draws**, which is
        // its orientation convention and not a wiring fault (contrast the
        // INA228 rails, where reversed leads really were the bug and are fixed
        // per-rail in ina228.conf). Negate so a board that is drawing reads
        // positive, the way every other current in this app does.
        const double i = -read_scaled(curr_path_, 1000.0);  // mA -> A
        sysvoltage_values_[0] = v;
        syscurrent_values_[0] = i;
        // Magnitude, matching the INA228 POWER register, which is unsigned by
        // hardware. Draw is unsigned regardless of which way round the meter is
        // installed, so this stays right if someone reverses it.
        syspower_values_[0] = (std::isnan(v) || std::isnan(i))
                                  ? kNaN
                                  : plausible_power(std::fabs(v * i));
        if (!temp_path_.empty())
            temp_values_[0] = plausible_temp(read_scaled(temp_path_, 1000.0));
    }

private:
    static double read_scaled(const std::string& path, double div) {
        const std::string raw = read_file(path);
        if (raw.empty()) return kNaN;
        try {
            return std::stod(raw) / div;
        } catch (...) {
            return kNaN;
        }
    }
    static std::string realpath_of(const std::string& p) {
        char buf[PATH_MAX];
        const char* r = realpath(p.c_str(), buf);
        return r ? std::string(r) : std::string();
    }

    std::string name_ = "POWER-Z";
    std::string volt_path_, curr_path_, temp_path_;
};

// ---------------------------------------------------------------------------
// ElmorLabs PMD2 — inline DC power meter on the PSU harness, read over USB CDC.
// Like PowerZProbe it is a SYSTEM instrument, never a card's rail: everything
// goes to sysvoltage_/syscurrent_/syspower_ and can therefore never reach
// power_for_device() and inflate an efficiency figure.
//
// Protocol lifted from mb-powermon.py's PMD2Probe (itself from
// ElmorLabs/PMD2-Python): 115200 8N1 raw; 0x01 -> 3 bytes {vid, pid, fw};
// 0x04 -> a 122-byte packed SensorStruct:
//
//   uint16 Vdd_mV; int16 Tchip; 10 x { int16 V_mV; int32 I_mA; int32 P_mW };
//   uint16 EpsPower, PciePower, MbPower, TotalPower;  (WHOLE WATTS)
//   uint8 Ocp[10];
//
// **Everything measurable is published and therefore always logged** — one
// TOTAL, three group aggregates, and all ten rails in V, A and W: 34 metrics.
// Selecting what to *graph* is a UI filter (Graphs -> PMD2), never a change to
// what is discovered: `discover()` runs once and the Logger header is written
// once at open, so a metric that came and went would break both the fixed
// header and the rule that two logs from one binary stay diffable.
//
// Resolution is why the rails matter even though the groups look sufficient:
// the four aggregates are uint16 WHOLE WATTS, so MB moves in 1 W steps — too
// coarse to show an accelerator's delta — while the rails are mV/mA/mW.
// Verified self-consistent 2026-09-18: EPS 93 + MB 26 = TOTAL 119, and
// ATX12V+5V+5VSB+3.3V = 25.4 W against MB's 26.
//
// Deliberately NOT published: Tchip (the meter's own STM32 die — not the system
// and not any card, the same reason PowerZ's in1..in5 are suppressed) and the
// OCP flag bytes. Rails reading zero (HPWR1, PCIE1..3 on an all-M.2 host) ARE
// published: a flat zero is a measurement, and suppressing them would make the
// CSV schema depend on what happened to be plugged in.
// ---------------------------------------------------------------------------
class PMD2Probe : public DeviceProbe {
public:
    const char* name() const override { return name_.c_str(); }

    bool discover() {
        for (const auto& t : glob_paths("/sys/class/tty/ttyACM*")) {
            const std::string dev = realpath_of(t + "/device/..");
            if (dev.empty()) continue;
            if (trim_sysfs(read_file(dev + "/idVendor")) != "0483") continue;
            if (trim_sysfs(read_file(dev + "/idProduct")) != "5740") continue;
            if (!open_port("/dev/" + basename_of(t))) continue;
            bdf_ = "usb " + basename_of(dev);  // matches the INA228 "usb <port>" form
            break;
        }
        if (fd_ < 0) return false;
        Sensor s{};
        if (!read_sensor(&s)) { close_port(); return false; }

        // Order is the display order: total, then groups, then rails. The
        // legend groups by contiguous runs of device index, so keeping them
        // together keeps PMD2 to one row.
        // Every family shares ONE CSV namespace: the column is <bdf>_<LABEL>
        // with the device prefix stripped, so a rail labelled just "ATX12V" in
        // three families would emit the SAME column three times. Suffix each
        // with its family, exactly as the INA228 metrics do
        // (<Card> INA228 POWER/VBUS/CURRENT) and for the same reason.
        syspower_metrics_.push_back({name_ + std::string(" TOTAL"), "W"});
        for (const char* g : kGroupNames)
            syspower_metrics_.push_back({name_ + " " + g + " POWER", "W"});
        for (const char* r : kRailNames)
            syspower_metrics_.push_back({name_ + " " + r + " POWER", "W"});
        syspower_values_.assign(syspower_metrics_.size(), kNaN);

        for (const char* r : kRailNames) {
            sysvoltage_metrics_.push_back({name_ + " " + r + " VBUS", "V"});
            syscurrent_metrics_.push_back({name_ + " " + r + " CURRENT", "A"});
        }
        sysvoltage_values_.assign(sysvoltage_metrics_.size(), kNaN);
        syscurrent_values_.assign(syscurrent_metrics_.size(), kNaN);

        note_ = "PMD2 fw v" + std::to_string(fw_);
        poll();
        return true;
    }

    void poll() override {
        Sensor s{};
        if (!read_sensor(&s)) {
            for (auto& v : syspower_values_) v = kNaN;
            for (auto& v : sysvoltage_values_) v = kNaN;
            for (auto& v : syscurrent_values_) v = kNaN;
            return;
        }
        size_t k = 0;
        syspower_values_[k++] = plausible_power(s.total_w);
        syspower_values_[k++] = plausible_power(s.eps_w);
        syspower_values_[k++] = plausible_power(s.pcie_w);
        syspower_values_[k++] = plausible_power(s.mb_w);
        for (int i = 0; i < 10; ++i)
            syspower_values_[k++] = plausible_power(s.rail_mw[i] / 1000.0);
        for (int i = 0; i < 10; ++i) {
            sysvoltage_values_[i] = s.rail_mv[i] / 1000.0;
            syscurrent_values_[i] = s.rail_ma[i] / 1000.0;
        }
    }

    ~PMD2Probe() override { close_port(); }

private:
    struct Sensor {
        double rail_mv[10], rail_ma[10], rail_mw[10];
        double eps_w, pcie_w, mb_w, total_w;
    };
    static const char* const kGroupNames[3];
    static const char* const kRailNames[10];
    static constexpr size_t kSensorSize = 122;

    bool open_port(const std::string& node) {
        fd_ = ::open(node.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (fd_ < 0) return false;
        termios t{};
        if (tcgetattr(fd_, &t) != 0) { close_port(); return false; }
        cfmakeraw(&t);
        cfsetispeed(&t, B115200);
        cfsetospeed(&t, B115200);
        t.c_cflag |= (CLOCAL | CREAD);
        t.c_cc[VMIN] = 0;
        t.c_cc[VTIME] = 0;  // non-blocking; read_exact does its own timeout
        if (tcsetattr(fd_, TCSANOW, &t) != 0) { close_port(); return false; }
        tcflush(fd_, TCIOFLUSH);
        // Identify. A tty with the right USB ids that does not answer 0x01 is
        // not a PMD2, so this is the check, not the VID/PID match alone.
        unsigned char cmd = 0x01, buf[3];
        if (::write(fd_, &cmd, 1) != 1) { close_port(); return false; }
        if (read_exact(buf, sizeof buf, 1000) != sizeof buf) { close_port(); return false; }
        fw_ = buf[2];
        return true;
    }

    void close_port() {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
    }

    // All n bytes or nothing. A short read would desynchronise every later
    // poll, so it is a failure and the buffer is flushed rather than patched.
    ssize_t read_exact(unsigned char* dst, size_t n, int timeout_ms) {
        size_t got = 0;
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (got < n && std::chrono::steady_clock::now() < deadline) {
            const ssize_t r = ::read(fd_, dst + got, n - got);
            if (r > 0) { got += static_cast<size_t>(r); continue; }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return static_cast<ssize_t>(got);
    }

    bool read_sensor(Sensor* out) {
        if (fd_ < 0) return false;
        tcflush(fd_, TCIFLUSH);
        unsigned char cmd = 0x04;
        if (::write(fd_, &cmd, 1) != 1) return false;
        unsigned char b[kSensorSize];
        if (read_exact(b, kSensorSize, 500) != static_cast<ssize_t>(kSensorSize)) {
            tcflush(fd_, TCIFLUSH);
            return false;
        }
        auto u16 = [&](size_t o) { return static_cast<double>(b[o] | (b[o + 1] << 8)); };
        auto i16 = [&](size_t o) {
            return static_cast<double>(static_cast<int16_t>(b[o] | (b[o + 1] << 8)));
        };
        auto i32 = [&](size_t o) {
            return static_cast<double>(static_cast<int32_t>(
                static_cast<uint32_t>(b[o]) | (static_cast<uint32_t>(b[o + 1]) << 8) |
                (static_cast<uint32_t>(b[o + 2]) << 16) |
                (static_cast<uint32_t>(b[o + 3]) << 24)));
        };
        size_t o = 4;  // skip uint16 Vdd + int16 Tchip
        for (int i = 0; i < 10; ++i) {
            out->rail_mv[i] = i16(o); o += 2;
            out->rail_ma[i] = i32(o); o += 4;
            out->rail_mw[i] = i32(o); o += 4;
        }
        out->eps_w = u16(o);   o += 2;
        out->pcie_w = u16(o);  o += 2;
        out->mb_w = u16(o);    o += 2;
        out->total_w = u16(o);
        return true;
    }

    static std::string realpath_of(const std::string& p) {
        char buf[PATH_MAX];
        const char* r = realpath(p.c_str(), buf);
        return r ? std::string(r) : std::string();
    }

    std::string name_ = "PMD2";
    int fd_ = -1;
    int fw_ = -1;
};

const char* const PMD2Probe::kGroupNames[3] = {"EPS", "PCIE", "MB"};
const char* const PMD2Probe::kRailNames[10] = {
    "ATX12V", "ATX5V", "ATX5VSB", "ATX3.3V", "HPWR1",
    "EPS1", "EPS2", "PCIE1", "PCIE2", "PCIE3"};

// ---------------------------------------------------------------------------
// INA228 rail map, shared by every probe that carries an INA228: the FT232H
// bridges (keyed by USB port-path) and the RA6M5 boards (keyed by USB serial
// number). Outside the MB_HAVE_FTDI guard because an RA6M5 needs no libftdi.
// ---------------------------------------------------------------------------
namespace rails {

// Directory holding this executable, so the repo's own config/ can be found
// relative to the build tree rather than the current working directory.
inline std::string exe_dir() {
    char buf[PATH_MAX];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return {};
    buf[n] = '\0';
    std::string p(buf);
    const size_t slash = p.find_last_of('/');
    return slash == std::string::npos ? std::string() : p.substr(0, slash);
}

// Optional user map: USB port-path → legend label (which accelerator's rail this
// INA228 measures). Searched in order:
//   1. $MB_INA228_CONFIG
//   2. <repo>/config/ina228.conf  — the app's own config, versioned with it
//   3. $XDG_CONFIG_HOME/mb-benchmark-gui/ina228.conf (else ~/.config/…)
// Lines are "<port> = <label>[, <flag>...]", '#' starts a comment. No file found
// → empty map (probes fall back to "INA228#<n>").
//
// The one flag today is `invert`, which negates CURRENT and CHARGE for that
// rail. It exists because IN+/IN- can be wired either way round on the shunt
// breakout, and the INA228 reports the shunt drop signed: reversed leads give a
// negative current for a card that is drawing. VBUS, POWER and ENERGY are
// unsigned registers and are unaffected, which is why only two families move.
//
// Deliberately per-rail, not global: the harness can be corrected one breakout
// at a time, and a global switch would then be wrong for every other rail.
struct RailSpec {
    std::string label;
    bool invert = false;
};
inline std::map<std::string, RailSpec> load_label_map() {
    std::vector<std::string> candidates;
    if (const char* e = std::getenv("MB_INA228_CONFIG")) {
        candidates.push_back(e);
    } else {
        // The binary lives in <repo>/build, so config/ is one level up.
        const std::string exe = exe_dir();
        if (!exe.empty()) candidates.push_back(exe + "/../config/ina228.conf");

        std::string base;
        if (const char* x = std::getenv("XDG_CONFIG_HOME")) base = x;
        else if (const char* h = std::getenv("HOME")) base = std::string(h) + "/.config";
        if (!base.empty()) candidates.push_back(base + "/mb-benchmark-gui/ina228.conf");
    }
    std::string path;
    for (const auto& c : candidates) {
        std::ifstream probe(c);
        if (probe) { path = c; break; }
    }
    std::map<std::string, RailSpec> m;
    if (path.empty()) return m;
    std::ifstream f(path);
    if (!f) return m;
    auto trim = [](std::string s) {
        size_t a = s.find_first_not_of(" \t\r\n");
        size_t b = s.find_last_not_of(" \t\r\n");
        return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
    };
    std::string line;
    while (std::getline(f, line)) {
        auto hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(line.substr(0, eq)), val = trim(line.substr(eq + 1));
        if (key.empty() || val.empty()) continue;
        RailSpec spec;
        // "<label>[, flag[, flag...]]" — unknown flags are ignored rather than
        // fatal, so an older binary reading a newer config still maps the rail.
        std::size_t start = 0;
        for (int field = 0;; ++field) {
            const std::size_t comma = val.find(',', start);
            std::string tok = trim(val.substr(
                start, comma == std::string::npos ? comma : comma - start));
            std::string low = tok;
            for (auto& c : low) c = (char)std::tolower((unsigned char)c);
            if (field == 0) spec.label = tok;
            else if (low == "invert") spec.invert = true;
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
        if (!spec.label.empty()) m[key] = spec;
    }
    return m;
}

// Optional user map: which voltage rail each PicoScope input is clipped to, and
// how that channel is configured. Same search order and same line syntax as the
// INA228 map, one file along:
//   1. $MB_PICOSCOPE_CONFIG
//   2. <repo>/config/picoscope.conf
//   3. $XDG_CONFIG_HOME/mb-benchmark-gui/picoscope.conf
//
// Keys are "<serial>.A" / "<serial>.B"; values "<label>[, ac|dc][, <range>]".
//
// The serial says WHICH instrument the file describes; it does not select one.
// ps5000 has no open-by-serial entry point (that is a 5000A feature), so the
// probe opens the only unit present and then compares its serial against this
// file, noting a mismatch rather than labelling a different scope's channels
// with these rails. config/picoscope.conf carries the rest of the reasoning,
// including why `ac` is the default and why `dc` is almost always wrong here.
//
// Deliberately kept free of the ps5000 header: the range arrives as a name and
// a full-scale voltage, and pico:: alone turns that into a driver enum. That is
// what lets this loader — and so the whole config file — be read and tested on
// a host with no Pico SDK installed.
using ScopeChan = scope::ChannelSpec;
using ScopeSpec = scope::Spec;
// Full-scale volts for each range the driver offers. Names are matched
// case-insensitively; an unknown name leaves the default in place rather than
// being fatal, so an older binary still maps the rail.
inline double scope_range_volts(const std::string& low) {
    static const std::map<std::string, double> k = {
        {"10mv", 0.010}, {"20mv", 0.020}, {"50mv", 0.050}, {"100mv", 0.100},
        {"200mv", 0.200}, {"500mv", 0.500}, {"1v", 1.0},    {"2v", 2.0},
        {"5v", 5.0},      {"10v", 10.0},    {"20v", 20.0},  {"50v", 50.0},
    };
    auto it = k.find(low);
    return it == k.end() ? 0.0 : it->second;
}
inline std::vector<ScopeSpec> load_scope_map() {
    std::vector<std::string> candidates;
    if (const char* e = std::getenv("MB_PICOSCOPE_CONFIG")) {
        candidates.push_back(e);
    } else {
        const std::string exe = exe_dir();
        if (!exe.empty()) candidates.push_back(exe + "/../config/picoscope.conf");
        std::string base;
        if (const char* x = std::getenv("XDG_CONFIG_HOME")) base = x;
        else if (const char* h = std::getenv("HOME")) base = std::string(h) + "/.config";
        if (!base.empty()) candidates.push_back(base + "/mb-benchmark-gui/picoscope.conf");
    }
    std::string path;
    for (const auto& c : candidates) {
        std::ifstream probe(c);
        if (probe) { path = c; break; }
    }
    std::vector<ScopeSpec> out;
    unsigned block_samples = 0, block_ns = 0;   // bare global keys
    int trig_ch = 0; double trig_v = 0.0; bool trig_rise = true;
    unsigned trig_pre = 25; double trig_wait = 30.0, trig_us = 0.0;
    if (path.empty()) return out;
    std::ifstream f(path);
    if (!f) return out;
    auto trim = [](std::string v) {
        size_t a = v.find_first_not_of(" \t\r\n");
        size_t b = v.find_last_not_of(" \t\r\n");
        return a == std::string::npos ? std::string() : v.substr(a, b - a + 1);
    };
    auto lower = [](std::string v) {
        for (auto& c : v) c = (char)std::tolower((unsigned char)c);
        return v;
    };
    std::string line;
    while (std::getline(f, line)) {
        auto hash = line.find('#');
        if (hash != std::string::npos) line.erase(hash);
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = trim(line.substr(0, eq)), val = trim(line.substr(eq + 1));
        if (key.empty() || val.empty()) continue;
        // A bare global key, applied to every instrument this file
        // describes. Tested before the <serial>.<channel> split, which would
        // otherwise discard it for having no dot.
        if (lower(key) == "block_samples") {
            block_samples = (unsigned)std::strtoul(val.c_str(), nullptr, 10);
            continue;
        }
        if (lower(key) == "block_ns") {
            block_ns = (unsigned)std::strtoul(val.c_str(), nullptr, 10);
            continue;
        }
        // `block_trigger = <CHA|CHB> <above|below|rising|falling> <volts>
        //                  [dwell us] [pre %] [wait s]`
        //
        // One key rather than six, because the six are meaningless apart: a
        // threshold with no channel, or an edge with no threshold, is not a
        // half-configured trigger, it is a broken one.
        //
        // THE DIRECTION WORD CHOOSES THE KIND OF TRIGGER. `rising`/`falling`
        // are a plain edge; `above`/`below` are the pulse-width-qualified
        // form and take the dwell. They are not interchangeable -- see
        // scope_pico.h for why only the second separates the event from this
        // 8-bit front end's single-sample noise -- so a dwell given with
        // `falling` is ignored rather than silently changing the shape.
        if (lower(key) == "block_trigger") {
            std::istringstream ts(val);
            std::string chs, dirs;
            double volts = 0.0, us = 0.0, pre = 25.0, wait = 30.0;
            if (ts >> chs >> dirs >> volts) {
                const std::string d = lower(dirs);
                trig_ch = (lower(chs) == "chb" || lower(chs) == "b") ? 1 : 0;
                trig_rise = (d != "falling" && d != "below");
                trig_v = volts;
                const bool qualified = (d == "above" || d == "below");
                if (ts >> us && qualified) trig_us = us;
                if (ts >> pre) trig_pre = (unsigned)pre;
                if (ts >> wait) trig_wait = wait;
            }
            continue;
        }
        // Split the key at its LAST '.', because a serial may contain one.
        const size_t dot = key.find_last_of('.');
        if (dot == std::string::npos || dot + 2 != key.size()) continue;
        const char c = (char)std::toupper((unsigned char)key[dot + 1]);
        if (c != 'A' && c != 'B') continue;
        const std::string serial = key.substr(0, dot);
        if (serial.empty()) continue;

        ScopeChan spec;
        std::size_t start = 0;
        for (int field = 0;; ++field) {
            const std::size_t comma = val.find(',', start);
            const std::string tok = trim(val.substr(
                start, comma == std::string::npos ? comma : comma - start));
            const std::string low = lower(tok);
            if (field == 0) {
                spec.label = tok;
            } else if (low == "ac" || low == "dc") {
                spec.dc = (low == "dc");
            } else if (const double v = scope_range_volts(low)) {
                spec.range_name = tok;
                spec.range_v = v;
            }
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
        if (spec.label.empty()) continue;
        spec.set = true;
        ScopeSpec* dst = nullptr;
        for (auto& e : out)
            if (e.serial == serial) { dst = &e; break; }
        if (!dst) {
            out.push_back(ScopeSpec{});
            dst = &out.back();
            dst->serial = serial;
        }
        dst->ch[c == 'A' ? 0 : 1] = spec;
    }
    if (block_samples)
        for (auto& e : out) e.block_samples = block_samples;
    if (trig_v > 0.0)
        for (auto& e : out) {
            e.trigger_ch = trig_ch;
            e.trigger_v = trig_v;
            e.trigger_rise = trig_rise;
            e.trigger_us = trig_us;
            e.trigger_pre = trig_pre;
            e.trigger_wait_s = trig_wait;
        }
    if (block_ns)
        for (auto& e : out) e.block_ns = block_ns;
    return out;
}
}  // namespace rails

#if MB_HAVE_FTDI
// ---------------------------------------------------------------------------
// INA228 external power meter over an FT232H USB->I2C bridge (libftdi1 MPSSE).
// Reference-grade rail power that the on-card telemetry can't give (e.g. Axelera
// M.2, Qualcomm IQ). One sensor per bridge is the norm; each bridge becomes its
// own probe/legend row. Bridges carry no USB serial here, so they're selected by
// libusb bus/address and named by enumeration order (`INA228#0`, `INA228#1`) —
// a config file will later pin each to a specific accelerator. The MPSSE-I2C +
// INA228 register/calibration path is lifted verbatim from the hardware-
// validated envic_ai_cpp `mb_power_smoke`; defaults mirror mb-powermon.py's
// INA228Probe (15 mΩ shunt, 5 A full-scale).
// ---------------------------------------------------------------------------
namespace ftdi {

constexpr uint16_t kVid = 0x0403, kPid = 0x6014;  // FT232H
// MPSSE clock-data opcodes not defined by ftdi.h.
constexpr uint8_t OP_WR_BYTES = 0x11, OP_WR_BITS = 0x13,
                  OP_RD_BYTES = 0x20, OP_RD_BITS = 0x22;
constexpr uint8_t PIN_SCL = 0x01, PIN_SDA = 0x02;
constexpr uint8_t DIR_DRIVE = PIN_SCL | PIN_SDA, DIR_READ = PIN_SCL;
constexpr int HOLD = 6;  // repeat a GPIO state N times for I2C setup/hold time

// MPSSE bit-banged I2C master on one specific FT232H (by libusb bus/address).
class Ft232hI2c {
public:
    Ft232hI2c(int usb_bus, int usb_addr) : bus_(usb_bus), addr_(usb_addr) {}
    ~Ft232hI2c() {
        if (ftdi_) {
            ftdi_set_bitmode(ftdi_, 0x00, BITMODE_RESET);
            ftdi_usb_close(ftdi_);
            ftdi_free(ftdi_);
        }
    }
    std::string error;

    bool open() {
        ftdi_ = ftdi_new();
        if (!ftdi_) { error = "ftdi_new failed"; return false; }
        if (ftdi_usb_open_bus_addr(ftdi_, (uint8_t)bus_, (uint8_t)addr_) < 0) {
            error = std::string("ftdi_usb_open: ") + ftdi_get_error_string(ftdi_);
            return false;
        }
        ftdi_usb_reset(ftdi_);
        ftdi_set_interface(ftdi_, INTERFACE_A);
        ftdi_set_latency_timer(ftdi_, 1);
        ftdi_tcioflush(ftdi_);
        if (ftdi_set_bitmode(ftdi_, 0x00, BITMODE_RESET) < 0) { error = "bitmode reset"; return false; }
        if (ftdi_set_bitmode(ftdi_, 0x00, BITMODE_MPSSE) < 0) { error = "bitmode MPSSE"; return false; }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        buf_.clear();
        q(DIS_DIV_5); q(DIS_ADAPTIVE); q(EN_3_PHASE); q(LOOPBACK_END);
        q(TCK_DIVISOR); q(0xC7); q(0x00);  // ~100 kHz: 60MHz/(100kHz*3)-1 = 199
        gpio(PIN_SCL | PIN_SDA, DIR_DRIVE);
        if (!flush()) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        return true;
    }

    void start() {
        for (int i = 0; i < HOLD; ++i) gpio(PIN_SCL | PIN_SDA, DIR_DRIVE);
        for (int i = 0; i < HOLD; ++i) gpio(PIN_SCL,           DIR_DRIVE);
        for (int i = 0; i < HOLD; ++i) gpio(0x00,              DIR_DRIVE);
    }
    void stop() {
        for (int i = 0; i < HOLD; ++i) gpio(0x00,              DIR_DRIVE);
        for (int i = 0; i < HOLD; ++i) gpio(PIN_SCL,           DIR_DRIVE);
        for (int i = 0; i < HOLD; ++i) gpio(PIN_SCL | PIN_SDA, DIR_DRIVE);
        gpio(PIN_SCL | PIN_SDA, DIR_READ);
    }
    void rep_start() {
        for (int i = 0; i < HOLD; ++i) gpio(PIN_SDA, DIR_DRIVE);
        for (int i = 0; i < HOLD; ++i) gpio(PIN_SCL | PIN_SDA, DIR_DRIVE);
        start();
    }
    bool write_byte(uint8_t b) {
        gpio(0x00, DIR_DRIVE);
        q(OP_WR_BYTES); q(0x00); q(0x00); q(b);
        gpio(0x00, DIR_READ);
        q(OP_RD_BITS); q(0x00);
        q(SEND_IMMEDIATE);
        uint8_t ack = 0xFF;
        if (!flush_read(&ack, 1)) return false;
        return (ack & 0x01) == 0;
    }
    uint8_t read_byte(bool ack) {
        gpio(0x00, DIR_READ);
        q(OP_RD_BYTES); q(0x00); q(0x00);
        q(SEND_IMMEDIATE);
        uint8_t data = 0;
        flush_read(&data, 1);
        gpio(0x00, DIR_DRIVE);
        q(OP_WR_BITS); q(0x00); q(ack ? 0x00 : 0x80);
        flush();
        return data;
    }
    bool reg_read(uint8_t a, uint8_t reg, uint8_t* out, int n) {
        start();
        if (!write_byte((a << 1) | 0)) { stop(); error = "no ACK (addr+W)"; return false; }
        if (!write_byte(reg))          { stop(); error = "no ACK (reg)";    return false; }
        rep_start();
        if (!write_byte((a << 1) | 1)) { stop(); error = "no ACK (addr+R)"; return false; }
        for (int i = 0; i < n; ++i) out[i] = read_byte(i < n - 1);
        stop();
        return true;
    }
    bool ping(uint8_t a) {
        start();
        bool ack = write_byte((a << 1) | 0);
        stop();
        return ack;
    }

private:
    int bus_, addr_;
    ftdi_context* ftdi_ = nullptr;
    std::vector<uint8_t> buf_;
    void q(uint8_t b) { buf_.push_back(b); }
    void gpio(uint8_t val, uint8_t dir) { q(SET_BITS_LOW); q(val); q(dir); }
    bool flush() {
        if (buf_.empty()) return true;
        int rc = ftdi_write_data(ftdi_, buf_.data(), (int)buf_.size());
        bool ok = rc == (int)buf_.size();
        if (!ok) error = std::string("ftdi_write_data: ") + ftdi_get_error_string(ftdi_);
        buf_.clear();
        return ok;
    }
    bool flush_read(uint8_t* out, int n) {
        if (!flush()) return false;
        int got = 0;
        for (int tries = 0; tries < 1000 && got < n; ++tries) {
            int rc = ftdi_read_data(ftdi_, out + got, n - got);
            if (rc < 0) { error = "ftdi_read_data failed"; return false; }
            got += rc;
            if (rc == 0) std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        if (got < n) { error = "short read from FT232H"; return false; }
        return true;
    }
};

// TI INA228 register driver (big-endian). POWER is full 24-bit (no >>4).
struct Ina228 {
    Ft232hI2c* bus = nullptr;
    uint8_t addr = 0x40;
    double current_lsb = 0.0;
    enum Reg : uint8_t {
        CONFIG = 0x00, ADC_CONFIG = 0x01, SHUNT_CAL = 0x02, VSHUNT = 0x04,
        VBUS = 0x05, DIETEMP = 0x06, CURRENT = 0x07, POWER = 0x08,
        ENERGY = 0x09, CHARGE = 0x0A, DIAG_ALRT = 0x0B, BUVL = 0x0F,
        DEVICE_ID = 0x3F,
    };
    // DIAG_ALRT bit 15 latches a trip until the register is read; bit 3 is the
    // bus under-limit flag. Verified on hardware 2026-09-07: with BUVL set above
    // the live rail the flag sets, below it clears, and a read clears the latch.
    // That read-to-clear is the point — polled once a second it reports whether
    // the rail dipped AT ANY POINT in that second, catching transients far
    // shorter than we could sample directly. Note ADC_CONFIG averages 64
    // conversions (~67 ms), and the comparator sees that average, so a dip much
    // shorter than that is still smoothed away before it can be detected.
    static constexpr uint16_t kAlatch = 0x8000;
    static constexpr uint16_t kBusUnderLimit = 1u << 3;
    // BUVL is unsigned, 3.125 mV/LSB — 16x the VBUS LSB, i.e. it compares
    // against the top 16 bits of the 20-bit VBUS result. Measured, not assumed.
    static constexpr double kBuvlLsbV = 3.125e-3;
    // CONFIG bit 14. Writing it clears ENERGY and CHARGE; it is an ordinary R/W
    // bit, so it has to be written back to 0 or the accumulators stay pinned.
    static constexpr uint16_t kRstAcc = 0x4000;
    bool write_reg16(uint8_t reg, uint16_t v) {
        bus->start();
        bool ok = bus->write_byte((addr << 1) | 0) && bus->write_byte(reg) &&
                  bus->write_byte((uint8_t)(v >> 8)) && bus->write_byte((uint8_t)(v & 0xFF));
        bus->stop();
        return ok;
    }
    uint16_t read16(uint8_t reg, bool* ok) {
        uint8_t b[2] = {0, 0};
        *ok = bus->reg_read(addr, reg, b, 2);
        return (uint16_t)((b[0] << 8) | b[1]);
    }
    uint32_t read24(uint8_t reg, bool* ok) {
        uint8_t b[3] = {0, 0, 0};
        *ok = bus->reg_read(addr, reg, b, 3);
        return ((uint32_t)b[0] << 16) | ((uint32_t)b[1] << 8) | b[2];
    }
    uint32_t read24_raw20(uint8_t reg, bool* ok) { return read24(reg, ok) >> 4; }
    // ENERGY and CHARGE are 40-bit. reg_read() already takes an arbitrary byte
    // count, so this needs no new bus plumbing.
    uint64_t read40(uint8_t reg, bool* ok) {
        uint8_t b[5] = {0, 0, 0, 0, 0};
        *ok = bus->reg_read(addr, reg, b, 5);
        uint64_t v = 0;
        for (int i = 0; i < 5; ++i) v = (v << 8) | b[i];
        return v;
    }
    bool configure(double shunt_res, double max_current) {
        current_lsb = max_current / 524288.0;  // 2^19
        uint16_t cal = (uint16_t)(13107200000.0 * current_lsb * shunt_res + 0.5);
        // MODE 0xF is continuous bus + shunt + *temperature*, so DIETEMP is
        // already being converted — reading it needs no config change.
        uint16_t adc = (0xF << 12) | (5 << 9) | (5 << 6) | (5 << 3) | 3;  // 0xFB6B
        // Pulse RSTACC so the session's energy/charge series start at zero.
        // This is a device-state write, like the Axelera collector level: a
        // second client reading these accumulators would see them cleared. Kept
        // because nothing else on either host touches them, and a series that
        // began at an arbitrary carried-over value would be unreadable.
        if (!(write_reg16(CONFIG, kRstAcc) && write_reg16(CONFIG, 0x0000) &&
              write_reg16(ADC_CONFIG, adc) && write_reg16(SHUNT_CAL, cal)))
            return false;
        // Arm the latched bus-undervoltage detector. The threshold is the M.2
        // 3.3 V rail's own lower limit (3.3 V -9% = 3.003 V), so a trip means
        // the supply left spec, not merely that it sagged. Like RSTACC this is
        // device state another client would see; it drives only the ALERT pin
        // (unwired here) and the status flag, never the conversions.
        undervolt_limit_v = 3.0;
        return write_reg16(BUVL, (uint16_t)(undervolt_limit_v / kBuvlLsbV + 0.5)) &&
               write_reg16(DIAG_ALRT, kAlatch);
    }
    double power(bool* ok) { return read24(POWER, ok) * 3.2 * current_lsb; }  // W
    // Bus voltage. 24-bit register, 20-bit result in bits 23:4, 195.3125 uV/LSB.
    double bus_voltage(bool* ok) { return read24_raw20(VBUS, ok) * 195.3125e-6; }
    // THE RAW SHUNT VOLTAGE, read only by the diagnostic below.
    //
    // It is NOT in the polled families, and the reason this file gives for
    // that still holds: VSHUNT / CURRENT is always the programmed resistance,
    // so it cannot check the shunt against itself. What it CAN do is check the
    // chip against an independent instrument. The scope straddles the same two
    // terminals, so VSHUNT is the one register that says whether a
    // disagreement is about the VOLTAGE (a connection problem) or about the
    // SCALING (a calibration problem).
    //
    // Signed, 20 bits inside 24, sign-extended from bit 19 like CURRENT.
    // 312.5 nV/LSB at ADCRANGE = 0, which is what configure() writes; the
    // diagnostic reads CONFIG back rather than assuming it.
    double shunt_voltage(bool* ok, bool adcrange_low) {
        uint32_t raw = read24_raw20(VSHUNT, ok);
        if (raw & 0x80000) raw |= 0xFFF00000u;
        return (double)(int32_t)raw * (adcrange_low ? 78.125e-9 : 312.5e-9);
    }
    // Current. Same 20-in-24 layout as VBUS but SIGNED, so read24_raw20() is the
    // wrong helper on its own — unsigned it would report ~1.05 MA instead of
    // -3.9 A. Sign-extend from bit 19, the same way charge() does from bit 39.
    //
    // Reads NEGATIVE on every rail here, and that is the harness, not a fault:
    // IN+/IN- are wired the other way round, which is also why CHARGE is
    // negative while POWER and ENERGY (unsigned registers) are not. Reported as
    // measured rather than abs()'d — the sign is a real fact about the wiring,
    // and hiding it would mask a later rewire.
    double current(bool* ok) {
        uint32_t raw = read24_raw20(CURRENT, ok);
        if (raw & (1u << 19)) raw |= ~((1u << 20) - 1);
        return (double)(int32_t)raw * current_lsb;  // A
    }
    // True if the rail went below BUVL at any point since the last call. Reading
    // DIAG_ALRT clears the latch, so this is edge-triggered per poll.
    bool undervoltage(bool* ok) {
        return (read16(DIAG_ALRT, ok) & kBusUnderLimit) != 0;
    }
    double undervolt_limit_v = 0.0;
    // Monitor die temperature: signed 16-bit, 7.8125 m°C/LSB. A *full* 16-bit
    // register, so read24_raw20() is the wrong helper — and read16() is
    // unsigned, hence the cast.
    double die_temp(bool* ok) {
        return (int16_t)read16(DIETEMP, ok) * 0.0078125;  // °C
    }
    // 40-bit unsigned. LSB = 16 * 3.2 * current_lsb (488 uJ as configured), so
    // it rolls over after ~3.4 years at 5 W — not a practical concern.
    double energy(bool* ok) {
        return (double)read40(ENERGY, ok) * 16.0 * 3.2 * current_lsb;  // J
    }
    // 40-bit *signed*: sign-extend from bit 39.
    //
    // On this rig all four shunts read NEGATIVE charge, and that is the harness,
    // not a decode bug: measured 2026-08-08, P / |dQ/dt| comes out at 3.16-3.20 V
    // on every rail — the M.2 3.3 V rail, consistent to 1%. So the magnitude is
    // right and only the direction is flipped, because IN+/IN- are wired the
    // other way round. POWER and ENERGY are unsigned registers, so they are
    // unaffected and stay positive.
    //
    // Reported as measured rather than abs()'d: the sign is a real fact about
    // the wiring, and silently discarding it would hide a rewire later. Divide
    // by elapsed seconds for average current, and mind the sign.
    double charge(bool* ok) {
        uint64_t raw = read40(CHARGE, ok);
        if (raw & (1ULL << 39)) raw |= ~((1ULL << 40) - 1);
        return (double)(int64_t)raw * current_lsb;  // C
    }
};

// Enumerate FT232H bridges via sysfs. `bus`/`addr` (busnum/devnum) open the
// device with libftdi; `port` is the sysfs kernel name (e.g. "1-1"), the stable
// physical-port path used as the config key — unlike devnum, it survives replug.
struct Loc { int bus, addr; std::string port; };
inline std::vector<Loc> enumerate_bridges() {
    std::vector<Loc> out;
    for (const auto& d : glob_paths("/sys/bus/usb/devices/*")) {
        if (std::strtoul(trim_sysfs(read_file(d + "/idVendor")).c_str(), nullptr, 16) != kVid) continue;
        if (std::strtoul(trim_sysfs(read_file(d + "/idProduct")).c_str(), nullptr, 16) != kPid) continue;
        int bus = std::atoi(trim_sysfs(read_file(d + "/busnum")).c_str());
        int addr = std::atoi(trim_sysfs(read_file(d + "/devnum")).c_str());
        if (bus && addr) out.push_back({bus, addr, basename_of(d)});
    }
    return out;
}

}  // namespace ftdi

// One FT232H bridge and the INA228(s) on it, as a DeviceProbe. Passive w.r.t.
// the accelerator — it measures the rail, never touches the NPU.
class INA228Probe : public DeviceProbe {
public:
    // `label` (from the config file, keyed on `port`) names the accelerator whose
    // rail this INA228 measures; the legend row reads "INA228 - <label>" so the
    // sensor is always identifiable. Unmapped bridges fall back to "INA228#<n>".
    INA228Probe(int usb_bus, int usb_addr, std::string port, std::string label,
                int index, bool invert = false)
        : usb_bus_(usb_bus), usb_addr_(usb_addr), port_(std::move(port)),
          invert_(invert) {
        name_ = label.empty() ? "INA228#" + std::to_string(index)
                              : "INA228 - " + label;
        color_alias_ = label;  // share the mapped accelerator's swatch, if present
    }
    const char* name() const override { return name_.c_str(); }

    bool discover() {
        bus_ = std::make_unique<ftdi::Ft232hI2c>(usb_bus_, usb_addr_);
        if (!bus_->open()) {
            note_ = "FT232H open failed: " + bus_->error;
            return false;
        }
        // Canonical Adafruit-strap addresses; usually just one responds.
        for (uint8_t a : {0x40, 0x41, 0x44, 0x45}) {
            if (!bus_->ping(a)) continue;
            ftdi::Ina228 s;
            s.bus = bus_.get();
            s.addr = a;
            if (!s.configure(0.015, 5.0)) continue;
            sensors_.push_back(s);
            // All four families are declared here unconditionally, even though
            // the first read has not happened yet. The Logger writes its header
            // once at open, so a metric that only appeared after a successful
            // read would lose its column for the whole session.
            power_metrics_.push_back({name_ + " POW", "W"});
            power_values_.push_back(kNaN);
            temp_metrics_.push_back({name_ + " TEMP", "°C"});
            temp_values_.push_back(kNaN);
            energy_metrics_.push_back({name_ + " ENERGY", "J"});
            energy_values_.push_back(kNaN);
            charge_metrics_.push_back({name_ + " CHARGE", "C"});
            charge_values_.push_back(kNaN);
            voltage_metrics_.push_back({name_ + " VBUS", "V"});
            voltage_values_.push_back(kNaN);
            current_metrics_.push_back({name_ + " CURRENT", "A"});
            current_values_.push_back(kNaN);
        }
        if (sensors_.empty()) {
            note_ = "FT232H present but no INA228 responded";
            return false;
        }
        // If a bridge carries more than one sensor, disambiguate by I2C address.
        // Every family is indexed by the same sensor index, so all six have to
        // be relabelled together or they desynchronise.
        if (sensors_.size() > 1)
            for (size_t i = 0; i < sensors_.size(); ++i) {
                char l[40];
                auto tag = [&](const char* suffix) {
                    std::snprintf(l, sizeof l, "%s 0x%02X %s", name_.c_str(),
                                  sensors_[i].addr, suffix);
                    return std::string(l);
                };
                power_metrics_[i].label = tag("POW");
                temp_metrics_[i].label = tag("TEMP");
                energy_metrics_[i].label = tag("ENERGY");
                charge_metrics_[i].label = tag("CHARGE");
                voltage_metrics_[i].label = tag("VBUS");
                current_metrics_[i].label = tag("CURRENT");
            }
        bdf_ = "usb " + port_;  // stable physical-port locator (e.g. "usb 1-1")
        std::this_thread::sleep_for(std::chrono::milliseconds(50));  // settle
        return true;
    }

    void poll() override {
        for (size_t i = 0; i < sensors_.size(); ++i) {
            bool ok = false;
            double p = sensors_[i].power(&ok);
            power_values_[i] = ok ? plausible_power(p) : kNaN;
            // NaN only on an I2C failure — never 0. Zero is a real reading here
            // (0.0 W is the documented INA228 overflow signal, and a freshly
            // reset accumulator genuinely reads 0 J), so the two must not be
            // conflated. Same rule the Logger relies on.
            ok = false;
            const double t = sensors_[i].die_temp(&ok);
            temp_values_[i] = ok ? plausible_temp(t) : kNaN;
            ok = false;
            const double j = sensors_[i].energy(&ok);
            energy_values_[i] = ok ? j : kNaN;
            ok = false;
            const double c = sensors_[i].charge(&ok);
            // `invert` from ina228.conf, applied to the two SIGNED families only.
            // VBUS/POWER/ENERGY come from unsigned registers and cannot carry a
            // polarity error, so flipping them would be wrong, not merely
            // unnecessary.
            charge_values_[i] = ok ? (invert_ ? -c : c) : kNaN;
            ok = false;
            const double v = sensors_[i].bus_voltage(&ok);
            voltage_values_[i] = ok ? v : kNaN;
            ok = false;
            const double a = sensors_[i].current(&ok);
            current_values_[i] = ok ? (invert_ ? -a : a) : kNaN;
            // Latched bus-undervoltage. Reading DIAG_ALRT clears the latch, so
            // this answers "did the rail leave spec at any point in the last
            // second?" rather than "is it out of spec right now" — the only way
            // a 1 Hz poll can see a transient brown-out. Reported through the
            // note sink, which logs on transition rather than every second.
            ok = false;
            const bool uv = sensors_[i].undervoltage(&ok);
            if (ok && uv) ++undervolt_count_;
            if (undervolt_count_ != last_undervolt_count_) {
                char m[160];
                std::snprintf(m, sizeof m,
                              "%s: bus voltage dipped below %.2f V (%d time%s "
                              "since discovery) — supply may be browning out",
                              name_.c_str(), sensors_[i].undervolt_limit_v,
                              undervolt_count_, undervolt_count_ == 1 ? "" : "s");
                note_ = m;
                last_undervolt_count_ = undervolt_count_;
            }
        }
    }

private:
    int usb_bus_, usb_addr_;
    std::string port_, name_;
    std::unique_ptr<ftdi::Ft232hI2c> bus_;
    std::string diagnose() override {
        std::string out;
        char b[400];
        for (size_t i = 0; i < sensors_.size(); ++i) {
            auto& s = sensors_[i];
            bool ok1 = false, ok2 = false, ok3 = false, ok4 = false, ok5 = false;
            const uint16_t cfg = s.read16(ftdi::Ina228::CONFIG, &ok1);
            const uint16_t cal = s.read16(ftdi::Ina228::SHUNT_CAL, &ok2);
            // ADCRANGE is CONFIG bit 4: 0 = +/-163.84 mV (312.5 nV/LSB),
            // 1 = +/-40.96 mV (78.125 nV/LSB). Read back, never assumed --
            // getting this wrong is a silent factor of four.
            const bool lo = (cfg & 0x0010) != 0;
            const double vsh = s.shunt_voltage(&ok3, lo);
            const double cur = s.current(&ok4);
            const double vb = s.bus_voltage(&ok5);
            if (!(ok1 && ok2 && ok3 && ok4 && ok5)) { out += "INA228 read failed; "; continue; }
            // The shunt the chip BELIEVES it has, from its own calibration --
            // SHUNT_CAL = 13107.2e6 * current_lsb * R, inverted. If this is
            // not 15 mOhm the scaling is wrong; if it is, and the scope still
            // disagrees about the voltage, the connection is.
            const double r_implied = cal / (13107200000.0 * s.current_lsb);
            std::snprintf(b, sizeof b,
                "INA228#%zu: CONFIG 0x%04X (ADCRANGE %d, +/-%s mV), SHUNT_CAL %u, "
                "current_lsb %.4f mA; VSHUNT %.4f mV, CURRENT %.4f A, VBUS %.4f V; "
                "VSHUNT/CURRENT = %.2f mOhm, SHUNT_CAL implies %.2f mOhm; ",
                i, cfg, lo ? 1 : 0, lo ? "40.96" : "163.84", cal,
                s.current_lsb * 1000.0, vsh * 1000.0, cur, vb,
                cur != 0.0 ? 1000.0 * vsh / cur : 0.0, r_implied * 1000.0);
            out += b;
        }
        return out;
    }

    std::vector<ftdi::Ina228> sensors_;
    bool invert_ = false;   // ina228.conf `invert` — reversed IN+/IN- on this rail
    int undervolt_count_ = 0, last_undervolt_count_ = 0;
};
#endif  // MB_HAVE_FTDI

// ---------------------------------------------------------------------------
// SparkFun Thing Plus RA6M5 running firmware/mb-probe-ra6m5 — a SMART probe.
// Unlike the FT232H bridge, the board owns its sensors: it takes every INA228
// conversion (~5 Hz) and every FS3000 sample (8 Hz), and once per period sends
// one text line of per-period statistics over USB CDC. This side only parses.
// Protocol: docs/ra6m5-probe.md.
//
// One board appears as TWO DeviceProbes sharing one serial Link:
//   - RA6M5InaProbe, which mirrors INA228Probe exactly — same name scheme
//     ("INA228 - <card>" / "INA228#<n>"), same colour alias, same six families
//     — so the existing fold turns it into `<Card> INA228 <FAMILY>` and every
//     consumer (CSV, plotter, Telemetry -> INA228 switch, power_for_device)
//     treats it as just another shunt;
//   - RA6M5BoardProbe ("RA6M5"), carrying what belongs to no card: airflow,
//     the fan and the thermocouple. Folding those onto a card would
//     mislabel them, and in the temperature family a folded thermocouple would
//     collide with `<Card> INA228 TEMP`, because the fold names every metric of
//     a family by the family suffix alone.
//
// The mapping lives in ina228.conf like the FT232H rails', keyed on the
// board's USB serial number (the RA6M5 unique id), not its port-path: the
// board carries a serial, so the mapping follows the board between ports.
// ---------------------------------------------------------------------------
namespace ra6m5 {

struct Found { std::string node, serial, port; };

// Every /dev/ttyACM* whose USB device is 1b4f:0037 (the running sketch; 0036
// is the DFU bootloader, which has no tty).
inline std::vector<Found> enumerate() {
    std::vector<Found> out;
    for (const auto& t : glob_paths("/sys/class/tty/ttyACM*")) {
        char buf[PATH_MAX];
        const char* r = realpath((t + "/device/..").c_str(), buf);
        if (!r) continue;
        const std::string dev(r);
        if (trim_sysfs(read_file(dev + "/idVendor")) != "1b4f") continue;
        if (trim_sysfs(read_file(dev + "/idProduct")) != "0037") continue;
        out.push_back({"/dev/" + basename_of(t), trim_sysfs(read_file(dev + "/serial")),
                       basename_of(dev)});
    }
    return out;
}

class Link {
public:
    ~Link() { if (fd_ >= 0) ::close(fd_); }
    std::string error;   // why the link is down; empty while healthy
    std::string fw;      // "mb-probe-ra6m5 0.1.0"
    // Wire protocol the board answered with. 1 = fw <= 0.5.x, 2 = fw >= 0.6.0.
    // Needed because `ctl.src` kept its name and changed its meaning at 2: on
    // a protocol-1 board it is die-vs-heatsink, not the signal's provenance.
    int proto_ = 0;

    // Open the tty and run the `info` handshake. Opening asserts DTR, which
    // is what makes the firmware start reporting at all.
    bool open(const std::string& node) {
        fd_ = ::open(node.c_str(), O_RDWR | O_NOCTTY | O_NONBLOCK);
        if (fd_ < 0) { error = node + ": " + std::strerror(errno); return false; }
        termios t{};
        if (tcgetattr(fd_, &t) != 0) { error = "tcgetattr failed"; return false; }
        cfmakeraw(&t);
        cfsetispeed(&t, B115200);  // nominal on USB CDC
        cfsetospeed(&t, B115200);
        t.c_cflag |= (CLOCAL | CREAD);
        t.c_cc[VMIN] = 0;
        t.c_cc[VTIME] = 0;
        if (tcsetattr(fd_, TCSANOW, &t) != 0) { error = "tcsetattr failed"; return false; }
        tcflush(fd_, TCIOFLUSH);
        static const char cmd[] = "info\n";
        if (::write(fd_, cmd, sizeof cmd - 1) != (ssize_t)(sizeof cmd - 1)) {
            error = "write failed";
            return false;
        }
        // The I block arrives within a few ms; D lines may interleave with it
        // (they are whole lines, never split), and are ignored until "I end".
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        int proto = -1;
        while (std::chrono::steady_clock::now() < deadline) {
            std::string line;
            if (!next_line(&line)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            if (line.rfind("I ", 0) != 0) continue;
            const auto kv = parse_kv(line.substr(2));
            auto get = [&](const char* k) {
                auto it = kv.find(k);
                return it == kv.end() ? std::string() : it->second;
            };
            if (line == "I end") {
                // 1 = fw <= 0.5.x, 2 = fw 0.6.x, 3 = fw >= 0.7.0. Every one is
                // accepted: the channel list is read from the board's own
                // declare() block, so an older board simply has fewer columns
                // and the two places that care about the difference test
                // `proto_` directly.
                //
                // ** kMaxProto MUST BE RAISED IN THE SAME COMMIT AS kProtocol
                // ** IN mb-probe-ra6m5.ino. Rejecting here hides the board
                // COMPLETELY — no INA228, no airflow, no fan, no loop and no
                // columns — with one line in the startup note to explain it.
                // This has now happened TWICE: once when the check still read
                // `proto != 1` and 0.6.0 was flashed, and again on 2026-11-23
                // when 0.7.0 bumped to 3 and this list was not widened. The
                // symptom both times was the whole Telemetry row vanishing,
                // which does not look like a protocol problem.
                static constexpr int kMaxProto = 3;
                if (proto < 1 || proto > kMaxProto) {
                    error = "unsupported protocol " + std::to_string(proto) +
                            " (this host understands up to " +
                            std::to_string(kMaxProto) +
                            "; rebuild it to match the firmware)";
                    return false;
                }
                proto_ = proto;
                // Staleness is measured from here: a board that has just
                // answered is not "silent", even before its first D line.
                last_data_ = std::chrono::steady_clock::now();
                return true;
            }
            if (!get("proto").empty()) {
                proto = std::atoi(get("proto").c_str());
                fw = get("fw") + " " + get("ver");
            } else if (!get("sensor").empty()) {
                sensors_[get("sensor")] = get("present") == "1";
            } else if (!get("ch").empty()) {
                channels_.push_back(get("ch"));
            }
        }
        error = "no answer to `info` within 3 s";
        return false;
    }

    // Fire-and-forget command; the firmware's OK/E reply is drained by pump()
    // like any other non-D line.
    bool send(const std::string& cmd) {
        if (fd_ < 0) return false;
        const std::string line = cmd + "\n";
        return ::write(fd_, line.data(), line.size()) == (ssize_t)line.size();
    }

    bool sensor(const std::string& name) const {
        auto it = sensors_.find(name);
        return it != sensors_.end() && it->second;
    }
    bool has_channel(const std::string& ch) const {
        return std::find(channels_.begin(), channels_.end(), ch) != channels_.end();
    }

    // Drain whatever has arrived and keep the newest complete D line. Cheap and
    // non-blocking, so every probe sharing the link calls it from its own
    // poll() — the second call in a tick simply finds nothing new.
    void pump() {
        if (fd_ < 0) return;
        std::string line;
        while (next_line(&line)) {
            if (line.rfind("D ", 0) != 0) continue;
            latest_.clear();
            for (const auto& [k, v] : parse_kv(line.substr(2)))
                latest_[k] = std::strtod(v.c_str(), nullptr);  // "nan" -> NaN
            last_data_ = std::chrono::steady_clock::now();
            auto it = latest_.find("seq");
            seq_ = it == latest_.end() ? seq_ + 1 : static_cast<long>(it->second);
        }
    }

    // Newest value of a channel; NaN when absent, when the firmware reported
    // nan, or when no line has arrived for kStaleSeconds (unplugged, wedged).
    double value(const std::string& ch) const {
        if (stale()) return kNaN;
        auto it = latest_.find(ch);
        return it == latest_.end() ? kNaN : it->second;
    }
    bool stale() const {
        return std::chrono::steady_clock::now() - last_data_ >
               std::chrono::seconds(kStaleSeconds);
    }
    // Sequence number of the newest D line; lets a consumer act once per line
    // even though the host tick and the firmware period are not phase-locked.
    long seq() const { return seq_; }

private:
    static constexpr int kStaleSeconds = 3;
    int fd_ = -1;
    std::string rx_;
    std::map<std::string, bool> sensors_;
    std::vector<std::string> channels_;
    std::map<std::string, double> latest_;
    std::chrono::steady_clock::time_point last_data_{};
    long seq_ = -1;

    bool next_line(std::string* line) {
        for (;;) {
            const auto nl = rx_.find('\n');
            if (nl != std::string::npos) {
                *line = rx_.substr(0, nl);
                rx_.erase(0, nl + 1);
                if (!line->empty() && line->back() == '\r') line->pop_back();
                return true;
            }
            char buf[1024];
            const ssize_t r = ::read(fd_, buf, sizeof buf);
            if (r > 0) {
                rx_.append(buf, static_cast<size_t>(r));
                if (rx_.size() > 65536) rx_.clear();  // no newline in 64 KB: junk
                continue;
            }
            if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                // EIO / ENODEV once the board is unplugged or rebooted. No
                // reconnect: the metric list was fixed at discovery, and
                // staleness turns every value into a gap from here on.
                error = std::string("read: ") + std::strerror(errno);
                ::close(fd_);
                fd_ = -1;
            }
            return false;
        }
    }

    static std::map<std::string, std::string> parse_kv(const std::string& s) {
        std::map<std::string, std::string> m;
        std::istringstream in(s);
        std::string tok;
        while (in >> tok) {
            const auto eq = tok.find('=');
            if (eq != std::string::npos) m[tok.substr(0, eq)] = tok.substr(eq + 1);
        }
        return m;
    }
};

}  // namespace ra6m5

// The board's INA228, presented exactly as an FT232H-bridged one so that the
// fold, the CSV names and every consumer treat the two identically. Values are
// the firmware's per-period MEANS; energy and charge are the hardware
// accumulators as read at report time.
class RA6M5InaProbe : public DeviceProbe {
public:
    RA6M5InaProbe(std::shared_ptr<ra6m5::Link> link, std::string port,
                  std::string label, int index, bool invert)
        : link_(std::move(link)), port_(std::move(port)), invert_(invert) {
        name_ = label.empty() ? "INA228#" + std::to_string(index)
                              : "INA228 - " + label;
        color_alias_ = label;
    }
    const char* name() const override { return name_.c_str(); }

    bool discover() {
        if (!link_->sensor("ina228")) {
            note_ = "RA6M5 reports no INA228";
            return false;
        }
        // Same six families and labels as INA228Probe, declared up front for
        // the Logger's fixed header.
        power_metrics_.push_back({name_ + " POW", "W"});
        temp_metrics_.push_back({name_ + " TEMP", "°C"});
        energy_metrics_.push_back({name_ + " ENERGY", "J"});
        charge_metrics_.push_back({name_ + " CHARGE", "C"});
        voltage_metrics_.push_back({name_ + " VBUS", "V"});
        current_metrics_.push_back({name_ + " CURRENT", "A"});
        for (auto* v : {&power_values_, &temp_values_, &energy_values_,
                        &charge_values_, &voltage_values_, &current_values_})
            v->assign(1, kNaN);
        bdf_ = "usb " + port_;
        // Clear ENERGY/CHARGE so the session's series start at zero — the same
        // RSTACC pulse INA228Probe's configure() makes, and for the same
        // reason. Without it the board reports whatever it has integrated
        // since it was last flashed or powered.
        link_->send("reset_acc");
        return true;
    }

    void poll() override {
        link_->pump();
        power_values_[0] = plausible_power(link_->value("ina228.power"));
        temp_values_[0] = plausible_temp(link_->value("ina228.dietemp"));
        energy_values_[0] = link_->value("ina228.energy");
        voltage_values_[0] = link_->value("ina228.vbus");
        // `invert` from ina228.conf, on the two SIGNED families only — exactly
        // as INA228Probe applies it. The firmware reports them as measured.
        const double c = link_->value("ina228.charge");
        const double a = link_->value("ina228.current");
        charge_values_[0] = invert_ ? -c : c;
        current_values_[0] = invert_ ? -a : a;

        // The firmware counts every conversion below BUVL (3.00 V) in the
        // period — all ~5 of them, not one sampled instant — so this sees
        // dips a 1 Hz host read of the latch could only catch by luck. Counted
        // once per D line: the host tick and the firmware period drift, so
        // the same line can be seen by two ticks.
        if (link_->seq() != last_seq_) {
            last_seq_ = link_->seq();
            const double uv = link_->value("ina228.uv");
            if (!std::isnan(uv) && uv > 0) undervolt_count_ += static_cast<int>(uv);
        }
        if (undervolt_count_ != last_undervolt_count_) {
            note_ = name_ + ": bus voltage dipped below 3.00 V (" +
                    std::to_string(undervolt_count_) + " conversion" +
                    (undervolt_count_ == 1 ? "" : "s") +
                    " since discovery) — supply may be browning out";
            last_undervolt_count_ = undervolt_count_;
        }
    }

private:
    std::shared_ptr<ra6m5::Link> link_;
    std::string port_, name_;
    bool invert_ = false;
    long last_seq_ = -1;
    int undervolt_count_ = 0, last_undervolt_count_ = 0;
};

// What the board measures that belongs to no card. Always added when a board
// answers, because its startup note is where the log records the board's
// serial number — the key ina228.conf needs.
class RA6M5BoardProbe : public DeviceProbe {
public:
    RA6M5BoardProbe(std::shared_ptr<ra6m5::Link> link, std::string port,
                    std::string serial, std::string name, std::string ina_label)
        : link_(std::move(link)), port_(std::move(port)), serial_(std::move(serial)),
          name_(std::move(name)), ina_label_(std::move(ina_label)) {}
    const char* name() const override { return name_.c_str(); }

    bool discover() {
        bdf_ = "usb " + port_;
        if (link_->has_channel("fs3000.airflow")) {
            airflow_metrics_.push_back({name_ + " AIRFLOW", "m/s"});
            airflow_values_.assign(1, kNaN);
        }
        // Fan speed and duty. Labelled `FAN RPM` / `FAN DUTY`, so the CSV
        // columns are `usb <port>_FAN_RPM` / `_FAN_DUTY`.
        if (link_->has_channel("emc2101.rpm")) {
            fan_metrics_.push_back({name_ + " FAN RPM", "rpm"});
            fan_metrics_.push_back({name_ + " FAN DUTY", "%"});
            fan_values_.assign(2, kNaN);
        }
        // Temperatures are labelled after the chip, not "TEMP": two share this
        // family on this probe, and the CSV column is `usb <port>_<suffix>`.
        // EMC2101 = that chip's own die; MAX31855 = the thermocouple junction
        // (its cold-junction reading stays on the wire, like the min/max).
        for (const char* ch : {"emc2101.temp_int", "max31855.tc"}) {
            if (!link_->has_channel(ch)) continue;
            temp_channels_.push_back(ch);
            temp_metrics_.push_back(
                {name_ + (ch[0] == 'e' ? " EMC2101" : " MAX31855"), "°C"});
        }
        temp_values_.assign(temp_metrics_.size(), kNaN);
        // The on-board control loop (firmware >= 0.5.0). The firmware declares
        // these whenever the loop COULD run, not when it happens to be running,
        // so this list is fixed for the session exactly like every other — and
        // switching the loop on later fills columns that already exist.
        for (const char* ch : kCtlChannels) {
            if (!link_->has_channel(ch)) continue;
            ctl_channels_.push_back(ch);
            // `ctl.die_est` -> "RA6M5 CTL DIE_EST" -> `usb <port>_CTL_DIE_EST`.
            std::string key = ch + 4;  // past "ctl."
            for (char& c : key) c = static_cast<char>(std::toupper(c));
            ctl_metrics_.push_back({name_ + " CTL " + key, ctl_unit(ch)});
        }
        ctl_values_.assign(ctl_metrics_.size(), kNaN);
        note_ = link_->fw + ", serial " + serial_;
        if (link_->sensor("ina228"))
            note_ += ina_label_.empty()
                         ? ", INA228 unmapped (add `" + serial_ +
                               " = <card>` to ina228.conf)"
                         : ", INA228 -> " + ina_label_;
        if (link_->sensor("fs3000")) note_ += ", FS3000 airflow";
        if (link_->sensor("emc2101")) note_ += ", EMC2101 fan";
        if (link_->sensor("max31855")) note_ += ", MAX31855K thermocouple";
        if (!ctl_metrics_.empty()) {
            note_ += ", thermal control loop";
            // An older board still works — the channel list comes from its own
            // declare() — but its loop has three modes and its `ctl.src` means
            // something else, so the panel and this host disagree with it about
            // half of what it reports. Say so once, in the note that lands in
            // the CSV, rather than letting a log be read as if it were 0.6.0.
            if (link_->proto_ < 2)
                note_ += " (protocol 1: pre-0.6.0 firmware, re-flash for the "
                         "single-mode loop)";
        }
        startup_note_ = note_;
        return true;
    }

    void poll() override {
        link_->pump();
        if (!airflow_values_.empty())
            airflow_values_[0] = link_->value("fs3000.airflow");
        if (!fan_values_.empty()) {
            // The firmware reports rpm as nan when every sample in the period
            // was a stall (tach count 0xFFFF: no edges, i.e. below ~82 rpm).
            // That IS a reading — a stopped fan — so it plots as 0, not a gap.
            // A stale link still makes both values nan.
            double rpm = link_->value("emc2101.rpm");
            if (std::isnan(rpm) && link_->value("emc2101.stall") > 0) rpm = 0.0;
            fan_values_[0] = rpm;
            fan_values_[1] = link_->value("emc2101.duty");
        }
        // An open or shorted thermocouple reports nan (the firmware counts it
        // in max31855.fault), so a disconnected probe is a gap, not a value.
        for (size_t i = 0; i < temp_channels_.size(); ++i)
            temp_values_[i] = plausible_temp(link_->value(temp_channels_[i]));
        // Straight through: these are the loop's own numbers, and the two
        // enumerations must NOT be plausibility-gated — a mode of 0 is "off",
        // a real reading, not a sentinel to turn into a gap.
        for (size_t i = 0; i < ctl_channels_.size(); ++i)
            ctl_values_[i] = link_->value(ctl_channels_[i]);
        // One transition note when the stream stops, one when it resumes.
        note_ = link_->stale() ? (link_->error.empty() ? std::string("no data from board")
                                                       : link_->error)
                               : startup_note_;
    }

    // `fan <pct>`; the firmware answers OK/E, which pump() drains — the duty
    // read back in the next D line is the confirmation.
    bool set_fan_duty(double pct) override {
        if (!link_->sensor("emc2101")) return false;
        char b[32];
        std::snprintf(b, sizeof b, "fan %.1f", pct);
        return link_->send(b);
    }

    // Mode LAST, so the loop never runs a step with a stale setting. Before
    // 0.6.0 it went first, because selecting Smart installed that mode's own
    // 95 °C default and a caller's target had to follow it; with one mode there
    // is nothing for that ordering to protect, and the reverse is safer.
    // Each setting is independent and idempotent, so re-sending all of them
    // costs nothing and keeps one code path for "apply this configuration".
    bool set_fan_control(FanMode m, FanTc tc, double target) override {
        if (ctl_metrics_.empty()) return false;
        const char* tcw = tc == FanTc::Real    ? "real"
                          : tc == FanTc::Model ? "model"
                                               : "off";
        bool ok = link_->send(std::string("ctl.tc ") + tcw);
        // NaN means "auto": let the board name its own measured per-card bound
        // rather than this host asserting a number for a card it cannot see.
        if (std::isnan(target)) {
            ok = link_->send("ctl.target auto") && ok;
        } else {
            char b[48];
            std::snprintf(b, sizeof b, "ctl.target %.2f", target);
            ok = link_->send(b) && ok;
        }
        return link_->send(std::string("ctl.mode ") +
                           (m == FanMode::On ? "on" : "off")) && ok;
    }

    FanControlStatus fan_control_status() const override {
        FanControlStatus s;
        if (ctl_metrics_.empty()) return s;
        s.present = true;
        const double m = link_->value("ctl.mode");
        const double i = link_->value("ctl.src");
        const double st = link_->value("ctl.state");
        // A stale link makes every channel NaN; report the loop as absent-ish
        // rather than inventing mode 0, which would read as a deliberate "off".
        if (std::isnan(m)) { s.present = false; return s; }
        s.mode = static_cast<FanMode>(static_cast<int>(m));
        // A missing src defaults to None, not Measured: claiming a measurement
        // the board never reported is the one direction this must not guess in.
        // Same for a protocol-1 board, where the column exists but means
        // die-vs-heatsink — reading that as a provenance would invent one.
        s.src = (link_->proto_ < 2 || std::isnan(i))
                    ? FanSrc::None
                    : static_cast<FanSrc>(static_cast<int>(i));
        s.state = static_cast<int>(std::isnan(st) ? 0 : st);
        // `ctl.tc` is the REQUEST since 0.7.0 and `ctl.src` the result, so the
        // UI drives its own control from the former and reports the latter.
        const double tc = link_->value("ctl.tc");
        const double au = link_->value("ctl.auto");
        s.tc = std::isnan(tc) ? FanTc::Real
                              : static_cast<FanTc>(static_cast<int>(tc));
        // Absent on a pre-0.7.0 board, where it reads NaN and so false. A board
        // actually USING the model is kept as a floor: it obviously has one,
        // whatever it does or does not publish.
        const double mr = link_->value("ctl.model_ready");
        s.model_ready = (!std::isnan(mr) && mr != 0.0) || s.src == FanSrc::Modelled;
        s.target_auto = std::isnan(au) || au != 0.0;
        s.target = link_->value("ctl.target");
        s.in = link_->value("ctl.in");
        s.die_est = link_->value("ctl.die_est");
        s.err = link_->value("ctl.err");
        s.duty = link_->value("ctl.duty");
        return s;
    }

private:
    // Declared order is the CSV column order; it mirrors the firmware's own
    // declare() block in mb-probe-ra6m5.ino.
    static constexpr const char* kCtlChannels[] = {
        "ctl.mode", "ctl.src", "ctl.state", "ctl.tc", "ctl.model_ready",
        "ctl.auto", "ctl.target", "ctl.in", "ctl.die_est", "ctl.err", "ctl.duty",
        "ctl.ff", "ctl.integ", "ctl.sat"};
    static const char* ctl_unit(const std::string& ch) {
        if (ch == "ctl.mode" || ch == "ctl.src" || ch == "ctl.state") return "enum";
        if (ch == "ctl.tc") return "enum";   // 0 off, 1 real, 2 model
        if (ch == "ctl.model_ready" || ch == "ctl.auto") return "bool";
        if (ch == "ctl.sat") return "count";
        if (ch == "ctl.duty" || ch == "ctl.ff" || ch == "ctl.integ") return "%";
        return "°C";
    }

    std::shared_ptr<ra6m5::Link> link_;
    std::string port_, serial_, name_, ina_label_, startup_note_;
    std::vector<const char*> temp_channels_;  // aligned with temp_metrics_
    std::vector<const char*> ctl_channels_;   // aligned with ctl_metrics_
};

}  // namespace

// Is a Pico scope on the USB bus? Pure sysfs — no device open, exactly like
// accel_present()'s PCI scan, so asking costs nothing and cannot take the
// instrument away from another client. Yields the USB port-path, reported as
// the probe's bdf ("usb 5-2"), matching the form the INA228 bridges and the
// PMD2 already use. Unconditional: it needs no SDK, only sysfs.
namespace pico {
inline bool enumerate(std::string* port) {
    for (const auto& d : glob_paths("/sys/bus/usb/devices/*")) {
        if (trim_sysfs(read_file(d + "/idVendor")) != "0ce9") continue;
        *port = basename_of(d);
        return true;
    }
    return false;
}
}  // namespace pico

#if MB_HAVE_PICOSCOPE
// ---------------------------------------------------------------------------
// PicoScope 5000-series USB oscilloscope (libps5000) as a telemetry probe.
//
// WHAT IT ADDS THAT NOTHING ELSE HERE CAN. Every other voltage instrument on
// this rig is slow by construction: the INA228s run AVG=64, ~67 ms per
// conversion, and the comparator behind the latched undervoltage detector sees
// that *average*, so an excursion shorter than ~67 ms is smoothed away before
// it can be detected at all. The 2026-12-04 Axelera failure turned on exactly
// that blind spot — an 88 ms `Link down` with no sub-spec trip recorded, and no
// way to tell a fast dip from no dip. This probe streams at 1 MS/s and
// publishes the MIN and MAX actually seen inside each 1 Hz tick, so a
// microsecond excursion survives into the CSV.
//
// IT PUBLISHES EXCURSIONS, NOT VOLTS, AND THE HARDWARE FORCES THAT. This family
// is 8-bit and ps5000SetChannel() has no analogue offset (that arrived with the
// 5000A/FlexRes parts), so a DC-coupled 3.3 V rail must sit on the +-5 V range:
// ~39 mV per real LSB, against the ~100 mV questions this rig asks. AC-coupled
// on +-200 mV it is ~1.6 mV. So channels are AC-coupled by default and these
// values are signed excursions about the rail's own average; absolute volts keep
// coming from the INA228 at 16 bits. Combining the two is an analysis step with
// two error budgets in it — never do it in a probe. config/picoscope.conf
// carries the wiring and the rest of the argument.
//
// IT MUST NOT CARRY A COLOUR ALIAS, however tempting it is to fold it onto the
// card whose rail it measures. flatten()'s emit() REWRITES the label of any
// probe with an alias to "<Card> INA228<suffix>" — one name per family — so
// three metrics per channel would collapse into a single duplicated CSV column.
// Same restriction that keeps the RA6M5's thermocouple on its board probe. The
// rail is named in the label, from the config, instead.
//
// THE DEVICE CLAIM IS EXCLUSIVE, so capture is a switch and defaults to off.
// ps5000OpenUnit() takes the scope for this process alone: holding it open at
// launch would silently stop Pico's own GUI from ever seeing the instrument —
// the same class of conflict as Hailo's DVM_ALREADY_IN_USE and MemryX's local
// lock. Metrics are therefore declared at discovery from the config file
// WITHOUT opening anything (the lists are fixed for the process lifetime, so a
// column cannot appear later) and read as gaps until capture is switched on.
// ---------------------------------------------------------------------------
class PicoScopeProbe : public DeviceProbe {
public:
    const char* name() const override { return "PicoScope"; }

    bool discover() {
        std::string port;
        if (!pico::enumerate(&port)) return false;
        bdf_ = "usb " + port;

        auto cfg = rails::load_scope_map();
        if (cfg.empty()) {
            // Present but unmapped: say so with the line to add, exactly as the
            // RA6M5 board probe does for an unmapped shunt. No metrics, because
            // nothing here knows which rail either input is clipped to, and a
            // channel logged under a guessed rail name is worse than no column.
            note_ = "connected but unmapped — add `<serial>.A = <RAIL>, ac, 200mV` "
                    "to config/picoscope.conf";
            return false;
        }
        if (cfg.size() > 1)
            note_ = "picoscope.conf describes " + std::to_string(cfg.size()) +
                    " instruments; using the first (" + cfg.front().serial + ")";
        const scope::Spec spec = cfg.front();

        for (int c = 0; c < 2; ++c) {
            if (!spec.ch[c].set) continue;
            const std::string& l = spec.ch[c].label;
            ripple_metrics_.push_back({std::string(name()) + " " + l + " MIN", "V"});
            ripple_metrics_.push_back({std::string(name()) + " " + l + " MAX", "V"});
            ripple_metrics_.push_back({std::string(name()) + " " + l + " PP", "V"});
            chan_[n_chan_++] = c;
        }
        if (!n_chan_) {
            note_ = "picoscope.conf names no channels for " + spec.serial;
            return false;
        }
        ripple_values_.assign(ripple_metrics_.size(), kNaN);

        scope_ = std::make_unique<scope::Scope>(spec);
        scope_->start();
        if (note_.empty())
            note_ = std::to_string(n_chan_) + " channel(s) mapped (" + spec.serial +
                    "), capture off — Telemetry -> PicoScope -> Capture";
        return true;
    }

    void poll() override {
        if (!scope_) return;
        scope::Extremes e[2];
        scope_->take(e);
        for (int i = 0; i < n_chan_; ++i) {
            const scope::Extremes& x = e[chan_[i]];
            ripple_values_[i * 3 + 0] = x.vmin;
            ripple_values_[i * 3 + 1] = x.vmax;
            ripple_values_[i * 3 + 2] =
                (std::isnan(x.vmin) || std::isnan(x.vmax)) ? kNaN : x.vmax - x.vmin;
        }
        std::string n = scope_->note();
        // A clipped channel is reported loudly: the published number then
        // understates the real excursion, so every figure derived from it is a
        // lower bound and the reader has to know.
        for (int i = 0; i < n_chan_; ++i)
            if (e[chan_[i]].overflow)
                n += (n.empty() ? "" : "; ") + std::string("channel ") +
                     char('A' + chan_[i]) +
                     " OVERFLOWED its range — widen it in picoscope.conf, the "
                     "reading is a lower bound";
        note_ = n;
    }

    void set_capture(bool on) override {
        if (scope_) scope_->set_capture(on);
    }
    bool capturing() const override { return scope_ && scope_->capturing(); }
    void request_block(const std::string& path, unsigned samples) override {
        if (scope_) scope_->request_block(path, samples);
    }
    void set_trigger(int ch, double v, bool below, double us) override {
        if (scope_) scope_->set_trigger(ch, v, below, us);
    }
    bool trigger(int& ch, double& v, bool& below, double& us) const override {
        return scope_ && scope_->trigger(ch, v, below, us);
    }
    unsigned block_generation() const override {
        return scope_ ? scope_->block_generation() : 0;
    }

private:
    std::unique_ptr<scope::Scope> scope_;
    int chan_[2] = {0, 0};   // metric-triplet index -> channel 0/1
    int n_chan_ = 0;
};
#endif  // MB_HAVE_PICOSCOPE

void Probes::discover(std::vector<std::string>* notes) {
    auto try_add = [&](std::unique_ptr<DeviceProbe> p, bool ok) {
        if (ok) {
            if (notes) {
                // A present device with a note (e.g. version mismatch) is silent
                // for a nameable reason — report that instead of a sensor count.
                //
                // The BDF is here because it is the ONLY place the log records
                // which card an address is. Logger writes telemetry columns as
                // `<bdf>_<LABEL>` with the device name stripped (deliberately —
                // otherwise the column reads `<bdf>_MemryX_T0` and stops being
                // mb-powermon-compatible), and BDFs move across reboots: DeepX
                // and MemryX swapped between 2026-08-04 and 2026-08-08. Without
                // this, a log cannot be told which card is which after the fact,
                // and a plot can silently attribute one card's data to another.
                std::string msg = std::string(p->name());
                if (!p->bdf().empty()) msg += " @ " + p->bdf();
                msg += ": ";
                if (!p->note().empty()) {
                    msg += p->note();
                } else {
                    const size_t nt = p->temp_metrics().size();
                    const size_t np = p->power_metrics().size();
                    // The system families count too, or an inline supply meter
                    // reports as "1 temp sensor(s)" and looks half-detected.
                    const size_t ns = p->sysvoltage_metrics().size() +
                                      p->syscurrent_metrics().size() +
                                      p->syspower_metrics().size();
                    std::vector<std::string> parts;
                    if (nt) parts.push_back(std::to_string(nt) + " temp");
                    if (np) parts.push_back(std::to_string(np) + " power");
                    if (ns) parts.push_back(std::to_string(ns) + " system");
                    if (parts.empty()) parts.push_back("0");
                    for (size_t i = 0; i < parts.size(); ++i)
                        msg += (i ? " + " : "") + parts[i];
                    msg += " sensor(s)";
                }
                notes->push_back(std::move(msg));
            }
            devices_.push_back(std::move(p));
        } else if (notes) {
            notes->push_back(std::string(p->name()) + ": " +
                             (p->note().empty() ? "not present / no data"
                                                : p->note()));
        }
    };

    // ALPHABETICAL, to match `enum class Accel` — the telemetry legends group
    // by this call order while the benchmark graphs follow the enum, and the
    // two halves of the UI disagree if only one is changed.
    {
        auto p = std::make_unique<AxeleraProbe>();
        bool ok = p->discover();
        try_add(std::move(p), ok);
    }
    {
        auto p = std::make_unique<DeepXProbe>();
        bool ok = p->discover();
        try_add(std::move(p), ok);
    }
#if MB_HAVE_HAILO
    {
        auto p = std::make_unique<HailoProbe>();
        bool ok = p->discover();
        try_add(std::move(p), ok);
    }
#endif
    {
        auto p = std::make_unique<MemryXProbe>();
        bool ok = p->discover();
        try_add(std::move(p), ok);
    }
    {
        auto p = std::make_unique<QualcommIQProbe>();
        bool ok = p->discover();
        try_add(std::move(p), ok);
    }
    {
        auto p = std::make_unique<SakuraProbe>();
        bool ok = p->discover();
        try_add(std::move(p), ok);
    }
    {
        auto p = std::make_unique<BoardThermalProbe>();
        bool ok = p->discover();
        try_add(std::move(p), ok);
    }
    {
        // Before the INA228 bridges: both are external USB meters, and this
        // keeps the discovery order (and so the Power/Voltage/Current legend
        // order) reading board-level first, then per-rail.
        auto p = std::make_unique<PowerZProbe>();
        bool ok = p->discover();
        try_add(std::move(p), ok);
    }
    {
        // Same slot in the order as PowerZ, for the same reason: a board-level
        // meter reads before the per-rail shunts. Not exclusive with it — a
        // host can carry both, measuring the same board at different points
        // (PMD2 on the PSU harness, POWER-Z on a USB-C input).
        auto p = std::make_unique<PMD2Probe>();
        bool ok = p->discover();
        try_add(std::move(p), ok);
    }
    // Shared by both kinds of INA228 carrier, so an unmapped shunt's
    // "INA228#<n>" is unique across FT232H bridges and RA6M5 boards alike.
    const auto labels = rails::load_label_map();
    int ina_idx = 0;
#if MB_HAVE_FTDI
    // One probe per FT232H bridge (each carries an INA228). Bridges have no
    // serials, so the config file maps each by its stable USB port-path to an
    // accelerator label; unmapped bridges fall back to "INA228#<n>".
    {
        int& idx = ina_idx;
        for (const auto& br : ftdi::enumerate_bridges()) {
            auto it = labels.find(br.port);
            const std::string label =
                (it != labels.end()) ? it->second.label : std::string();
            const bool invert = (it != labels.end()) && it->second.invert;
            auto p = std::make_unique<INA228Probe>(br.bus, br.addr, br.port,
                                                   label, idx++, invert);
            bool ok = p->discover();
            try_add(std::move(p), ok);
        }
    }
#endif
    // RA6M5 boards, after the FT232H rails: the same kind of instrument. Keyed
    // in ina228.conf by USB serial number, since — unlike an FT232H — the
    // board has one. Needs no library, so it is not behind any build flag.
    {
        int board = 0;
        for (const auto& f : ra6m5::enumerate()) {
            auto link = std::make_shared<ra6m5::Link>();
            if (!link->open(f.node)) {
                if (notes)
                    notes->push_back("RA6M5 @ usb " + f.port + ": " + link->error);
                continue;
            }
            auto it = labels.find(f.serial);
            const std::string label =
                (it != labels.end()) ? it->second.label : std::string();
            const bool invert = (it != labels.end()) && it->second.invert;
            {
                auto p = std::make_unique<RA6M5InaProbe>(link, f.port, label,
                                                         ina_idx, invert);
                const bool ok = p->discover();
                if (ok) ++ina_idx;
                if (ok) try_add(std::move(p), ok);  // its absence is in the board note
            }
            const std::string name =
                board == 0 ? std::string("RA6M5") : "RA6M5#" + std::to_string(board);
            ++board;
            auto p = std::make_unique<RA6M5BoardProbe>(link, f.port, f.serial, name, label);
            const bool ok = p->discover();
            try_add(std::move(p), ok);
        }
    }
#if MB_HAVE_PICOSCOPE
    // APPENDED LAST, deliberately. Discovery order fixes the telemetry legend
    // order and the CSV column order, so adding an instrument at the end leaves
    // every existing column where it was — the same reason Logger appends the
    // airflow, fan and ctl families after everything else. It also costs
    // nothing here: the scope is the only contributor to the ripple family, so
    // its position in the order cannot group it with anything.
    {
        auto p = std::make_unique<PicoScopeProbe>();
        const bool ok = p->discover();
        try_add(std::move(p), ok);
    }
#endif

    flatten();
}

// Emission order that keeps an aliased device (a mapped INA228) adjacent to the
// device it names. This is not cosmetic: a folded metric takes its target's
// device index, and the legend groups by *contiguous runs* of that index — so a
// folded reading emitted out of position would open a second legend row for a
// card that already has one.
//
// The INA228 goes *before* its target, so a card's legend row reads
// "INA228 · TS0 · TS1". Every folded family uses this one order, which is what
// puts the INA228 cell in the same legend column on the Power, Temperature and
// Accumulated Energy graphs — they are read side by side, so they have to line
// up. Everything unaliased keeps discovery order.
std::vector<size_t> Probes::alias_device_order() const {
    std::vector<size_t> order;
    std::vector<bool> done(devices_.size(), false);
    for (size_t k = 0; k < devices_.size(); ++k) {
        if (!devices_[k]->color_alias().empty()) continue;  // placed via its target
        for (size_t a = 0; a < devices_.size(); ++a)  // INA228s aliased to k, first
            if (!done[a] && devices_[a]->color_alias() == devices_[k]->name()) {
                order.push_back(a);
                done[a] = true;
            }
        order.push_back(k);
        done[k] = true;
    }
    for (size_t a = 0; a < devices_.size(); ++a)  // any alias that matched nothing
        if (!done[a]) order.push_back(a);
    return order;
}

// If devices_[k] is a mapped INA228 (color_alias set) whose named accelerator is
// present *and* a PCIe (M.2) device, return that accelerator's index — the INA228
// reading should fold onto its row so the row's max spans both the on-die and
// shunt readings. Otherwise -1 (the INA228 keeps its own standalone row).
int Probes::pcie_merge_target(size_t k) const {
    const std::string& alias = devices_[k]->color_alias();
    if (alias.empty()) return -1;
    static const std::regex pcie(
        R"(^[0-9a-fA-F]{4}:[0-9a-fA-F]{2}:[0-9a-fA-F]{2}\.[0-9a-fA-F]$)");
    for (size_t j = 0; j < devices_.size(); ++j)
        if (j != k && devices_[j]->name() == alias &&
            std::regex_match(devices_[j]->bdf(), pcie))
            return static_cast<int>(j);
    return -1;
}

void Probes::flatten() {
    temp_metrics_.clear();
    power_metrics_.clear();
    freq_metrics_.clear();
    energy_metrics_.clear();
    charge_metrics_.clear();
    voltage_metrics_.clear();
    current_metrics_.clear();
    syspower_metrics_.clear();
    sysvoltage_metrics_.clear();
    syscurrent_metrics_.clear();
    airflow_metrics_.clear();
    fan_metrics_.clear();
    ctl_metrics_.clear();
    ripple_metrics_.clear();
    auto stamp = [](MetricInfo& m, size_t k, DeviceProbe* d) {
        m.device = static_cast<int>(k);
        m.device_name = d->name();
        m.bdf = d->bdf();
        m.color_alias = d->color_alias();
    };

    // A PCIe-mapped INA228 folds onto the accelerator it names: the metric takes
    // that accelerator's device / name / bdf, so it shares the legend row, the
    // colour, the per-device aggregate, the CSV column prefix, and — the part
    // that is easy to miss — the Graphs/Accelerators filter, which matches on
    // device_name. An unfolded shunt metric would stay on screen after its card
    // was unticked.
    //
    // `suffix` is what distinguishes the four families once folded. They share
    // one CSV namespace, so "<accel> INA228" for all of them would collide:
    // POWER / TEMP / ENERGY / CHARGE.
    //
    // Power was the bare "<accel> INA228" until 2026-09-03, i.e. CSV column
    // `<bdf>_INA228`. Logs written before that still carry the old name, so
    // tools/csv-to-html-plot.py deliberately accepts both spellings.
    auto emit = [&](const std::vector<size_t>& order,
                    const std::vector<MetricInfo>& (DeviceProbe::*get)() const,
                    const char* suffix, std::vector<MetricInfo>& out) {
        for (size_t k : order) {
            const int tgt = pcie_merge_target(k);
            for (auto m : (devices_[k].get()->*get)()) {
                if (tgt >= 0) {
                    m.device = tgt;
                    m.device_name = devices_[tgt]->name();
                    m.bdf = devices_[tgt]->bdf();
                    m.color_alias.clear();
                    m.label = std::string(devices_[tgt]->name()) + " INA228" + suffix;
                } else {
                    stamp(m, k, devices_[k].get());
                }
                out.push_back(std::move(m));
            }
        }
    };

    dev_order_ = alias_device_order();

    emit(dev_order_, &DeviceProbe::temp_metrics, " TEMP", temp_metrics_);
    emit(dev_order_, &DeviceProbe::power_metrics, " POWER", power_metrics_);
    emit(dev_order_, &DeviceProbe::energy_metrics, " ENERGY", energy_metrics_);
    emit(dev_order_, &DeviceProbe::charge_metrics, " CHARGE", charge_metrics_);
    emit(dev_order_, &DeviceProbe::voltage_metrics, " VBUS", voltage_metrics_);
    emit(dev_order_, &DeviceProbe::current_metrics, " CURRENT", current_metrics_);
    emit(dev_order_, &DeviceProbe::syspower_metrics, " SYS POWER", syspower_metrics_);
    emit(dev_order_, &DeviceProbe::sysvoltage_metrics, " SYS VBUS", sysvoltage_metrics_);
    emit(dev_order_, &DeviceProbe::syscurrent_metrics, " SYS CURRENT", syscurrent_metrics_);
    // Only an RA6M5 board probe publishes airflow, and it never carries a
    // colour alias, so the suffix is never applied — it is here for symmetry.
    emit(dev_order_, &DeviceProbe::airflow_metrics, " AIRFLOW", airflow_metrics_);
    emit(dev_order_, &DeviceProbe::fan_metrics, " FAN", fan_metrics_);
    emit(dev_order_, &DeviceProbe::ctl_metrics, " CTL", ctl_metrics_);
    // The scope probe carries no colour alias — it must not, or emit() would
    // rewrite all three of a channel's labels to one name and collide in the
    // CSV — so the suffix here is never applied, like airflow's.
    emit(dev_order_, &DeviceProbe::ripple_metrics, " RIPPLE", ripple_metrics_);

    // Frequency follows plain discovery order — there is no INA228-style
    // folding to do, since a clock always belongs to the card reporting it.
    for (size_t k = 0; k < devices_.size(); ++k)
        for (auto m : devices_[k]->freq_metrics()) {
            stamp(m, k, devices_[k].get());
            freq_metrics_.push_back(std::move(m));
        }
    temp_values_.assign(temp_metrics_.size(), kNaN);
    power_values_.assign(power_metrics_.size(), kNaN);
    freq_values_.assign(freq_metrics_.size(), kNaN);
    energy_values_.assign(energy_metrics_.size(), kNaN);
    charge_values_.assign(charge_metrics_.size(), kNaN);
    voltage_values_.assign(voltage_metrics_.size(), kNaN);
    current_values_.assign(current_metrics_.size(), kNaN);
    syspower_values_.assign(syspower_metrics_.size(), kNaN);
    sysvoltage_values_.assign(sysvoltage_metrics_.size(), kNaN);
    syscurrent_values_.assign(syscurrent_metrics_.size(), kNaN);
    airflow_values_.assign(airflow_metrics_.size(), kNaN);
    fan_values_.assign(fan_metrics_.size(), kNaN);
    ctl_values_.assign(ctl_metrics_.size(), kNaN);
    ripple_values_.assign(ripple_metrics_.size(), kNaN);
}

bool Probes::has_fan_control() const {
    for (const auto& d : devices_)
        if (!d->fan_metrics().empty()) return true;
    return false;
}

bool Probes::set_fan_duty(double pct) {
    bool any = false;
    for (auto& d : devices_) any = d->set_fan_duty(pct) || any;
    return any;
}

bool Probes::has_fan_loop() const {
    for (const auto& d : devices_)
        if (!d->ctl_metrics().empty()) return true;
    return false;
}

bool Probes::set_fan_control(FanMode m, FanTc tc, double target) {
    bool any = false;
    for (auto& d : devices_) any = d->set_fan_control(m, tc, target) || any;
    return any;
}

// The first board that answers. Two boards both running a loop would be two
// fans fighting over one airflow path, which ina228.conf's "don't map both"
// rule already warns against; nothing here tries to make that case coherent.
FanControlStatus Probes::fan_control_status() const {
    for (const auto& d : devices_) {
        const FanControlStatus s = d->fan_control_status();
        if (s.present) return s;
    }
    return {};
}

bool Probes::has_scope() const {
    for (const auto& d : devices_)
        if (!d->ripple_metrics().empty()) return true;
    return false;
}

void Probes::set_scope_capture(bool on) {
    for (auto& d : devices_) d->set_capture(on);
}

// One block capture -- a real waveform at the instrument's fastest timebase,
// as opposed to the per-tick min/max the streaming path publishes. The scope
// thread performs it and resumes streaming afterwards; this only records the
// wish, so it is safe from the GTK tick.
void Probes::request_scope_block(const std::string& path, unsigned samples) {
    for (auto& d : devices_) d->request_block(path, samples);
}

void Probes::set_scope_trigger(int ch, double volts, bool below, double us) {
    for (auto& d : devices_) d->set_trigger(ch, volts, below, us);
}

std::string Probes::shunt_diagnostic() const {
    std::string out;
    for (auto& d : devices_) {
        const std::string s = d->diagnose();
        if (!s.empty()) out += s;
    }
    return out;
}

std::string Probes::scope_note() const {
    for (auto& d : devices_)
        if (std::string(d->name()) == "PicoScope") return d->note();
    return {};
}

bool Probes::scope_trigger(int& ch, double& volts, bool& below, double& us) const {
    for (auto& d : devices_) if (d->trigger(ch, volts, below, us)) return true;
    return false;
}

unsigned Probes::scope_block_generation() const {
    for (const auto& d : devices_)
        if (unsigned g = d->block_generation()) return g;
    return 0;
}

bool Probes::scope_capturing() const {
    for (const auto& d : devices_)
        if (d->capturing()) return true;
    return false;
}

void Probes::poll() {
    for (auto& d : devices_) d->poll();

    // Surface note transitions once each. A probe rewrites note_ every poll, so
    // comparing against the previous text is what keeps this from firing 60
    // times a minute for a card that is simply idle.
    if (note_sink_) {
        if (last_notes_.size() != devices_.size()) last_notes_.assign(devices_.size(), "");
        for (size_t i = 0; i < devices_.size(); ++i) {
            const std::string& n = devices_[i]->note();
            if (n != last_notes_[i]) {
                last_notes_[i] = n;
                if (!n.empty()) note_sink_(std::string(devices_[i]->name()) + ": " + n);
            }
        }
    }
    // Each value vector is aligned to its own reordered metric list, so the fill
    // has to walk the same order flatten() emitted in — not discovery order.
    auto fill = [&](const std::vector<size_t>& order,
                    const std::vector<double>& (DeviceProbe::*get)() const,
                    std::vector<double>& out) {
        size_t i = 0;
        for (size_t k : order)
            for (double v : (devices_[k].get()->*get)())
                if (i < out.size()) out[i++] = v;
    };
    fill(dev_order_, &DeviceProbe::temp_values, temp_values_);
    fill(dev_order_, &DeviceProbe::power_values, power_values_);
    fill(dev_order_, &DeviceProbe::energy_values, energy_values_);
    fill(dev_order_, &DeviceProbe::charge_values, charge_values_);
    fill(dev_order_, &DeviceProbe::voltage_values, voltage_values_);
    fill(dev_order_, &DeviceProbe::current_values, current_values_);
    fill(dev_order_, &DeviceProbe::syspower_values, syspower_values_);
    fill(dev_order_, &DeviceProbe::sysvoltage_values, sysvoltage_values_);
    fill(dev_order_, &DeviceProbe::syscurrent_values, syscurrent_values_);
    fill(dev_order_, &DeviceProbe::airflow_values, airflow_values_);
    fill(dev_order_, &DeviceProbe::fan_values, fan_values_);
    fill(dev_order_, &DeviceProbe::ctl_values, ctl_values_);
    fill(dev_order_, &DeviceProbe::ripple_values, ripple_values_);
    size_t fi = 0;
    for (auto& d : devices_)
        for (double v : d->freq_values()) freq_values_[fi++] = v;
}

double Probes::power_for_device(const std::string& device_name) const {
    // Same rule as the legend's per-device "max": a card may report several
    // power metrics (on-die POW plus a folded-on INA228 shunt) and the largest
    // is the most complete figure for the board. NaN when it reports none.
    double best = std::nan("");
    for (size_t i = 0; i < power_metrics_.size() && i < power_values_.size(); ++i) {
        if (power_metrics_[i].device_name != device_name) continue;
        const double v = power_values_[i];
        if (!std::isnan(v) && (std::isnan(best) || v > best)) best = v;
    }
    return best;
}
