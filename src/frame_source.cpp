#include "frame_source.h"

#include "bench_input.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <linux/videodev2.h>

#ifdef MB_HAVE_JPEG
#include <jpeglib.h>
#include <csetjmp>
#endif

#ifdef MB_HAVE_OPENCV
#include <opencv2/opencv.hpp>
#endif

namespace {

constexpr std::uint32_t kMJPG = v4l2_fourcc('M', 'J', 'P', 'G');
constexpr std::uint32_t kYUYV = v4l2_fourcc('Y', 'U', 'Y', 'V');

std::string fourcc_str(std::uint32_t f) {
    return {static_cast<char>(f & 0xFF), static_cast<char>((f >> 8) & 0xFF),
            static_cast<char>((f >> 16) & 0xFF), static_cast<char>((f >> 24) & 0xFF)};
}

// EINTR is routine on these: ioctl() on a video node is interrupted by any
// signal the process takes, and a bare call would report a spurious failure.
int xioctl(int fd, unsigned long req, void* arg) {
    int r;
    do { r = ::ioctl(fd, req, arg); } while (r == -1 && errno == EINTR);
    return r;
}

// ---------------------------------------------------------------- YUYV -----
// Full-range BT.601. Integer maths: this runs per pixel per frame on the host
// and lands in the capture stage of the per-stage timing, so it is worth not
// doing in floating point.
void yuyv_to_rgb(const std::uint8_t* src, int w, int h, std::uint8_t* dst) {
    const int n = w * h / 2;
    for (int i = 0; i < n; ++i) {
        const int y0 = src[0], u = src[1] - 128, y1 = src[2], v = src[3] - 128;
        src += 4;
        const int ruv = (91881 * v) >> 16;
        const int guv = (-22554 * u - 46802 * v) >> 16;
        const int buv = (116130 * u) >> 16;
        for (const int y : {y0, y1}) {
            const auto clamp = [](int x) {
                return static_cast<std::uint8_t>(x < 0 ? 0 : (x > 255 ? 255 : x));
            };
            *dst++ = clamp(y + ruv);
            *dst++ = clamp(y + guv);
            *dst++ = clamp(y + buv);
        }
    }
}

// ---------------------------------------------------------------- JPEG -----
#ifdef MB_HAVE_JPEG
struct JpegErr {
    jpeg_error_mgr pub;
    std::jmp_buf jmp;
};
void jpeg_fail(j_common_ptr info) {
    std::longjmp(reinterpret_cast<JpegErr*>(info->err)->jmp, 1);
}

// libjpeg's default error handler calls exit(). A single corrupt MJPEG frame
// from a USB camera would then take the whole application down, which is not
// an acceptable failure mode for a dropped packet — hence the longjmp.
bool decode_jpeg(const std::uint8_t* data, std::size_t len, Frame& out) {
    jpeg_decompress_struct info{};
    JpegErr err{};
    info.err = jpeg_std_error(&err.pub);
    err.pub.error_exit = jpeg_fail;
    if (setjmp(err.jmp)) { jpeg_destroy_decompress(&info); return false; }

    jpeg_create_decompress(&info);
    jpeg_mem_src(&info, data, static_cast<unsigned long>(len));
    if (jpeg_read_header(&info, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&info);
        return false;
    }
    info.out_color_space = JCS_EXT_RGB;
    jpeg_start_decompress(&info);
    out.width = static_cast<int>(info.output_width);
    out.height = static_cast<int>(info.output_height);
    out.rgb.resize(static_cast<std::size_t>(out.width) * out.height * 3);
    while (info.output_scanline < info.output_height) {
        std::uint8_t* row = out.rgb.data() +
            static_cast<std::size_t>(info.output_scanline) * out.width * 3;
        jpeg_read_scanlines(&info, &row, 1);
    }
    jpeg_finish_decompress(&info);
    jpeg_destroy_decompress(&info);
    return true;
}
#else
bool decode_jpeg(const std::uint8_t*, std::size_t, Frame&) { return false; }
#endif

// Minimal binary PPM, so a build with neither OpenCV nor libjpeg still has a
// usable file source rather than none at all.
bool read_ppm(const std::string& path, Frame& out) {
    std::ifstream in(path, std::ios::binary);
    std::string magic;
    int w = 0, h = 0, maxv = 0;
    if (!(in >> magic >> w >> h >> maxv) || magic != "P6" || maxv != 255) return false;
    in.get();
    out.width = w;
    out.height = h;
    out.rgb.resize(static_cast<std::size_t>(w) * h * 3);
    in.read(reinterpret_cast<char*>(out.rgb.data()),
            static_cast<std::streamsize>(out.rgb.size()));
    return in.good() || in.eof();
}

// ----------------------------------------------------------- Synthetic -----
class SyntheticSource : public FrameSource {
public:
    // 640x480 is arbitrary and only matters in End-to-End, where the frame is
    // pre-processed like any other. In Model-only prime_raw() short-circuits
    // all of this.
    SyntheticSource() {
        frame_.width = 640;
        frame_.height = 480;
        frame_.rgb.resize(static_cast<std::size_t>(640) * 480 * 3);
        fill_pattern(frame_.rgb.data(), frame_.rgb.size());
    }
    bool next(Frame& out) override {
        out = frame_;
        out.index = ++n_;
        return true;
    }
    // The invariant this whole file is built around: identical bytes to
    // pre-2026-12-20, straight into the device buffer, no Frame in between.
    bool prime_raw(void* dst, std::size_t bytes) override {
        fill_pattern(dst, bytes);
        return true;
    }
    std::string describe() const override { return "synthetic"; }

private:
    Frame frame_;
    std::uint64_t n_ = 0;
};

// ---------------------------------------------------------------- File -----
class FileSource : public FrameSource {
public:
    explicit FileSource(const std::string& path) : path_(path) { open(); }

    bool next(Frame& out) override {
#ifdef MB_HAVE_OPENCV
        if (cap_.isOpened()) {
            cv::Mat bgr;
            if (!cap_.read(bgr) || bgr.empty()) {       // loop at end of stream
                // SEEKING TO 0 IS NOT ENOUGH, AND A STILL IMAGE IS WHY. An
                // image opened through VideoCapture yields exactly one frame
                // and then ignores CAP_PROP_POS_FRAMES, so the retry failed and
                // the whole run died with "no frames in <path>" after a single
                // frame -- while the header promises this source loops forever.
                // Re-opening is what a container that will not seek needs too.
                cap_.set(cv::CAP_PROP_POS_FRAMES, 0);
                if (!cap_.read(bgr) || bgr.empty()) {
                    cap_.open(path_);
                    if (!cap_.read(bgr) || bgr.empty()) {
                        // Last resort: hand back the frame we already decoded.
                        // One picture repeated is exactly what a still IS, and
                        // it keeps the pre/infer/post timing meaningful.
                        if (loop_.valid()) { out = loop_; out.index = ++n_; return true; }
                        note_ = "no frames in " + path_;
                        return false;
                    }
                }
            }
            cv::Mat rgb;
            cv::cvtColor(bgr, rgb, cv::COLOR_BGR2RGB);
            out.width = rgb.cols;
            out.height = rgb.rows;
            out.rgb.assign(rgb.datastart, rgb.dataend);
            out.index = ++n_;
            if (!loop_.valid()) loop_ = out;   // kept once, for the fallback
            return true;
        }
#endif
        if (!still_.valid()) return false;
        out = still_;
        out.index = ++n_;
        return true;
    }

    std::string describe() const override {
        const std::string base = std::filesystem::path(path_).filename().string();
        if (!still_.valid() && note_.empty()) return "file " + base;
        return "file " + base + " " + std::to_string(still_.width) + "x" +
               std::to_string(still_.height);
    }
    std::string note() const override { return note_; }

private:
    void open() {
        namespace fs = std::filesystem;
        std::error_code ec;
        if (!fs::exists(path_, ec)) { note_ = "no such file: " + path_; return; }
#ifdef MB_HAVE_OPENCV
        if (cap_.open(path_)) return;      // handles both stills and video
#endif
        std::ifstream in(path_, std::ios::binary);
        std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(in)),
                                       std::istreambuf_iterator<char>());
        if (raw.size() > 3 && raw[0] == 0xFF && raw[1] == 0xD8) {
            if (decode_jpeg(raw.data(), raw.size(), still_)) return;
            note_ = "JPEG support not built in; cannot decode " + path_;
            return;
        }
        if (read_ppm(path_, still_)) return;
        note_ = "unsupported image format (build with OpenCV, or use JPEG/PPM): " + path_;
    }

    std::string path_, note_;
    Frame still_;
    std::uint64_t n_ = 0;
#ifdef MB_HAVE_OPENCV
    cv::VideoCapture cap_;
    Frame loop_;   // the first decoded frame, for a source that will not rewind
#endif
};

// -------------------------------------------------------------- Camera -----
class V4L2Source : public FrameSource {
public:
    V4L2Source(const CameraInfo& cam, int w, int h) : cam_(cam) { open(w, h); }
    ~V4L2Source() override { close(); }

    bool next(Frame& out) override {
        if (fd_ < 0) return false;
        v4l2_buffer buf{};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        if (xioctl(fd_, VIDIOC_DQBUF, &buf) == -1) {
            note_ = std::string("camera dequeue failed: ") + std::strerror(errno);
            return false;
        }
        bool ok = false;
        const auto* data = static_cast<const std::uint8_t*>(bufs_[buf.index].ptr);
        if (fmt_ == kMJPG) {
            ok = decode_jpeg(data, buf.bytesused, out);
            if (!ok) note_ = "dropped a corrupt MJPEG frame";
        } else {
            out.width = w_;
            out.height = h_;
            out.rgb.resize(static_cast<std::size_t>(w_) * h_ * 3);
            yuyv_to_rgb(data, w_, h_, out.rgb.data());
            ok = true;
        }
        out.index = ++n_;
        // Requeue even on a decode failure, or the ring starves after a few
        // bad frames and the camera stops delivering entirely.
        xioctl(fd_, VIDIOC_QBUF, &buf);
        return ok;
    }

    std::string describe() const override {
        if (fd_ < 0) return "camera (unavailable)";
        return "camera " + cam_.card + " " + fourcc_str(fmt_) + " " +
               std::to_string(w_) + "x" + std::to_string(h_);
    }
    std::string note() const override { return note_; }

private:
    struct Buf { void* ptr = nullptr; std::size_t len = 0; };

    void open(int want_w, int want_h) {
        fd_ = ::open(cam_.node.c_str(), O_RDWR | O_NONBLOCK);
        if (fd_ < 0) { note_ = "cannot open " + cam_.node + ": " + std::strerror(errno); return; }
        // MJPG first: YUYV at 640x480 is ~18 MB/s of USB bandwidth and caps
        // the rate, while MJPG trades that for a libjpeg decode on the host.
        fmt_ = cam_.has_format(kMJPG) ? kMJPG : kYUYV;
#ifndef MB_HAVE_JPEG
        if (fmt_ == kMJPG && !cam_.has_format(kYUYV)) {
            note_ = "camera offers only MJPG and this build has no JPEG decoder";
            close();
            return;
        }
        fmt_ = cam_.has_format(kYUYV) ? kYUYV : fmt_;
#endif
        v4l2_format f{};
        f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        f.fmt.pix.width = static_cast<__u32>(want_w);
        f.fmt.pix.height = static_cast<__u32>(want_h);
        f.fmt.pix.pixelformat = fmt_;
        f.fmt.pix.field = V4L2_FIELD_NONE;
        if (xioctl(fd_, VIDIOC_S_FMT, &f) == -1) {
            note_ = std::string("cannot set camera format: ") + std::strerror(errno);
            close();
            return;
        }
        // The driver may hand back something other than what was asked for;
        // believe IT, not the request, or every later size calculation is wrong.
        w_ = static_cast<int>(f.fmt.pix.width);
        h_ = static_cast<int>(f.fmt.pix.height);
        fmt_ = f.fmt.pix.pixelformat;

        v4l2_requestbuffers req{};
        req.count = 4;
        req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        req.memory = V4L2_MEMORY_MMAP;
        if (xioctl(fd_, VIDIOC_REQBUFS, &req) == -1 || req.count < 2) {
            note_ = "camera would not provide mmap buffers";
            close();
            return;
        }
        bufs_.resize(req.count);
        for (unsigned i = 0; i < req.count; ++i) {
            v4l2_buffer b{};
            b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            b.memory = V4L2_MEMORY_MMAP;
            b.index = i;
            if (xioctl(fd_, VIDIOC_QUERYBUF, &b) == -1) { close(); return; }
            bufs_[i].len = b.length;
            bufs_[i].ptr = ::mmap(nullptr, b.length, PROT_READ | PROT_WRITE,
                                  MAP_SHARED, fd_, b.m.offset);
            if (bufs_[i].ptr == MAP_FAILED) { bufs_[i].ptr = nullptr; close(); return; }
            if (xioctl(fd_, VIDIOC_QBUF, &b) == -1) { close(); return; }
        }
        v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        if (xioctl(fd_, VIDIOC_STREAMON, &t) == -1) {
            note_ = std::string("camera STREAMON failed: ") + std::strerror(errno);
            close();
            return;
        }
        // O_NONBLOCK was needed so a dead camera cannot wedge the worker on
        // open; clear it now so next() blocks for a frame instead of spinning.
        const int fl = ::fcntl(fd_, F_GETFL, 0);
        if (fl != -1) ::fcntl(fd_, F_SETFL, fl & ~O_NONBLOCK);
        streaming_ = true;
    }

    void close() {
        if (fd_ < 0) return;
        if (streaming_) {
            v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            xioctl(fd_, VIDIOC_STREAMOFF, &t);
            streaming_ = false;
        }
        for (auto& b : bufs_)
            if (b.ptr) ::munmap(b.ptr, b.len);
        bufs_.clear();
        ::close(fd_);
        fd_ = -1;
    }

    CameraInfo cam_;
    int fd_ = -1, w_ = 0, h_ = 0;
    std::uint32_t fmt_ = 0;
    bool streaming_ = false;
    std::vector<Buf> bufs_;
    std::string note_;
    std::uint64_t n_ = 0;
};

}  // namespace

bool CameraInfo::has_format(std::uint32_t fourcc) const {
    return std::find(formats.begin(), formats.end(), fourcc) != formats.end();
}

bool FrameSource::prime_raw(void*, std::size_t) { return false; }

std::vector<CameraInfo> enumerate_cameras() {
    namespace fs = std::filesystem;
    std::vector<CameraInfo> out;
    std::error_code ec;
    std::vector<std::string> nodes;
    for (const auto& e : fs::directory_iterator("/dev", ec)) {
        const std::string n = e.path().filename().string();
        if (n.rfind("video", 0) == 0) nodes.push_back(e.path().string());
    }
    std::sort(nodes.begin(), nodes.end());

    for (const auto& node : nodes) {
        const int fd = ::open(node.c_str(), O_RDWR | O_NONBLOCK);
        if (fd < 0) continue;
        v4l2_capability cap{};
        if (xioctl(fd, VIDIOC_QUERYCAP, &cap) == -1) { ::close(fd); continue; }

        // device_caps describes THIS NODE; capabilities describes the whole
        // physical device and reads identically on a camera's capture and
        // metadata nodes, so it cannot tell them apart. Using the wrong one
        // lists a single webcam twice.
        const std::uint32_t dcaps =
            (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
        if (!(dcaps & V4L2_CAP_VIDEO_CAPTURE) || !(dcaps & V4L2_CAP_STREAMING)) {
            ::close(fd);
            continue;
        }

        CameraInfo info;
        info.node = node;
        info.card = reinterpret_cast<const char*>(cap.card);
        info.bus_info = reinterpret_cast<const char*>(cap.bus_info);
        for (std::uint32_t i = 0; i < 64; ++i) {
            v4l2_fmtdesc d{};
            d.index = i;
            d.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
            if (xioctl(fd, VIDIOC_ENUM_FMT, &d) == -1) break;
            info.formats.push_back(d.pixelformat);
        }
        ::close(fd);
        out.push_back(std::move(info));
    }
    return out;
}

const CameraInfo* find_camera(const std::vector<CameraInfo>& cams,
                              const std::string& bus_info) {
    if (bus_info.empty()) return nullptr;
    for (const auto& c : cams)
        if (c.bus_info == bus_info) return &c;
    return nullptr;
}

std::unique_ptr<FrameSource> make_synthetic_source() {
    return std::make_unique<SyntheticSource>();
}

std::unique_ptr<FrameSource> make_file_source(const std::string& path) {
    return std::make_unique<FileSource>(path);
}

std::unique_ptr<FrameSource> make_camera_source(const CameraInfo& cam, int w, int h) {
    return std::make_unique<V4L2Source>(cam, w, h);
}
