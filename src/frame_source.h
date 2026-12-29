// Where the bytes pushed through a card come from.
//
// THE DEFAULT SOURCE IS THE CONTROL, NOT A PLACEHOLDER. Until 2026-12-20 the
// only input was `fill_pattern()` from bench_input.h: a fixed xorshift byte
// pattern written ONCE in each runner's load() and reused for every frame.
// That is what makes two runs comparable, so `Synthetic` must stay available
// and must stay bit-identical to what that function produced — every figure in
// docs/reports/accel-compare was taken with it. The hard invariant:
//
//     Source == Synthetic  =>  the bytes entering the device are byte-for-byte
//                              what they were before this file existed.
//
// Everything else here is additive.
//
// TWO AXES, NOT ONE. `Source` says where bytes come from; `BenchMode` (in
// Catalog.h) says how much work is in the timed loop. They are independent and
// all six combinations are meaningful — in particular End-to-End + Synthetic,
// which measures pre/post cost with no camera attached and is reproducible.
// Fold them into one control and those cells disappear.
//
// No GTK dependency, and no hard dependency on OpenCV: FileSource degrades to
// a still image when MB_HAVE_OPENCV is not defined.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// One decoded frame, always 8-bit RGB, tightly packed. Deliberately the single
// interchange format: every card's pre-processing starts here, so a source
// only has to produce RGB and never has to know about any device's geometry.
struct Frame {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> rgb;     // width * height * 3
    std::uint64_t index = 0;           // monotonic, for the display slot
    bool valid() const { return width > 0 && height > 0 &&
                                rgb.size() == static_cast<std::size_t>(width) * height * 3; }
};

// A USB camera, as offered in the Source selector.
//
// IDENTIFIED BY bus_info, NEVER BY /dev/videoN. Node numbers move on replug and
// across reboots exactly as PCI BDFs do — this was demonstrated during
// development, when video0/video1 appeared mid-session. `bus_info` is what
// config/stream.conf stores and what a saved choice is resolved through.
struct CameraInfo {
    std::string node;      // "/dev/video0" — resolved at enumeration time only
    std::string card;      // "HD Pro Webcam C920"
    std::string bus_info;  // "usb-0000:04:00.3-1" — the stable id
    std::vector<std::uint32_t> formats;  // fourccs, capture formats only
    std::string label() const { return card + " (" + bus_info + ")"; }
    bool has_format(std::uint32_t fourcc) const;
};

// Capture-capable V4L2 devices, in node order.
//
// FILTERS ON device_caps & V4L2_CAP_VIDEO_CAPTURE, and that is the whole point
// of this function. A UVC camera publishes MORE THAN ONE /dev/video node: the
// C920 here publishes video0 (VIDEO_CAPTURE) and video1 (META_CAPTURE), with
// the same card name and the same bus_info because they are one USB interface.
// Globbing /dev/video* therefore lists one camera twice and the second entry
// fails on first use — the offered-then-fails pattern accel_present() exists
// to prevent.
//
// Use device_caps, NOT capabilities: the latter describes the whole physical
// device and reads identically on both nodes, so it does not discriminate.
std::vector<CameraInfo> enumerate_cameras();

// Resolve a saved bus_info to a present camera. Returns nullptr when it is
// gone, so the caller can fall back to the first capture device and say so
// rather than opening whatever now happens to be /dev/video0.
const CameraInfo* find_camera(const std::vector<CameraInfo>& cams,
                              const std::string& bus_info);

class FrameSource {
public:
    virtual ~FrameSource() = default;

    // Block until the next frame, or return false when the source is finished
    // or broken (`note()` says which). A looping source never returns false
    // for end-of-stream.
    virtual bool next(Frame& out) = 0;

    // What this source is, for describe()/the CSV — e.g.
    // "camera HD Pro Webcam C920 MJPG 640x480" or "synthetic".
    virtual std::string describe() const = 0;

    // Transient trouble worth surfacing once; empty when healthy.
    virtual std::string note() const { return {}; }

    // SYNTHETIC OVERRIDES THIS AND NOTHING ELSE DOES. Writing device bytes
    // directly is what keeps the default path bit-identical: routing the
    // xorshift pattern through an RGB Frame and a resize would change what
    // reaches the card and silently invalidate every existing measurement.
    // Returns false when the source has no opinion, i.e. the caller should
    // take a Frame and pre-process it normally.
    virtual bool prime_raw(void* dst, std::size_t bytes);
};

// The pre-2026-12-20 behaviour, unchanged: `fill_pattern()` straight into the
// device buffer. Its next() also yields an RGB frame (the same pattern read as
// pixels) so End-to-End + Synthetic works with no camera and no file.
std::unique_ptr<FrameSource> make_synthetic_source();

// A still image, or a video when built with OpenCV; loops forever.
// `note()` explains if the path could not be opened.
std::unique_ptr<FrameSource> make_file_source(const std::string& path);

// A USB camera. Prefers MJPG over YUYV: at 640x480 YUYV is ~18 MB/s of raw
// USB bandwidth and caps the achievable rate, while MJPG costs a libjpeg
// decode that lands in the capture stage — which is why the chosen format is
// reported and the per-stage timing separates capture from pre-processing.
// H.264 is deliberately ignored: decoding it would dwarf the inference.
std::unique_ptr<FrameSource> make_camera_source(const CameraInfo& cam,
                                                int want_width, int want_height);
