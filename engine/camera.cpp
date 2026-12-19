// WinFace engine - Media Foundation camera. MJPG 720p from the device, decoded to RGB32 by MF,
// converted to mirrored BGR (same convention as the Python bench, so yaw signs match).
#include "camera.h"

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cwctype>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")

namespace fg {
namespace {

const GUID kSensorCameraCategory = {0x24e552d7, 0x6523, 0x47f7, {0xa6, 0x47, 0xd3, 0x46, 0x5b, 0xf1, 0xf5, 0xca}};

template <class T> void release(T*& p) { if (p) { p->Release(); p = nullptr; } }

double now_ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

std::wstring lower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return (wchar_t)std::towlower(c); });
    return s;
}

std::wstring get_string(IMFActivate* a, const GUID& key) {
    WCHAR* s = nullptr;
    UINT32 n = 0;
    std::wstring out;
    if (SUCCEEDED(a->GetAllocatedString(key, &s, &n))) { out.assign(s, n); CoTaskMemFree(s); }
    return out;
}

bool has_word(const std::wstring& s, const std::wstring& w) {   // whole word, case already lowered
    for (size_t p = s.find(w); p != std::wstring::npos; p = s.find(w, p + 1)) {
        bool l = p == 0 || !std::iswalnum(s[p - 1]), r = p + w.size() >= s.size() || !std::iswalnum(s[p + w.size()]);
        if (l && r) return true;
    }
    return false;
}

}  // namespace

// Real cameras sit on a hardware bus: USB webcams, and built-in cameras wired over PCI / ACPI / MIPI (Intel IPU,
// Surface, many new laptops show up as display#/acpi#). Virtual cameras (OBS, phone links, the Windows virtual
// camera API) are software devices with swd#/root# links and are never accepted.
bool is_hardware_camera(const std::wstring& link) {
    std::wstring l = lower(link);
    for (const wchar_t* p : {L"\\\\?\\usb#", L"\\\\?\\pci#", L"\\\\?\\acpi#", L"\\\\?\\display#"})
        if (l.rfind(p, 0) == 0) return true;
    return false;
}

// Windows Hello laptops often list their infrared sensor as a second camera. It sees in grey-scale infrared, which
// the colour face models cannot use, so it is never picked automatically.
bool is_infrared_camera(const std::wstring& name) {
    std::wstring n = lower(name);
    return has_word(n, L"ir") || n.find(L"infrared") != std::wstring::npos;
}

// HDMI capture dongles and similar sit on a real USB bus but can feed any video (a screen, a deepfake), so they are
// never used even though they are hardware.
bool is_capture_device(const std::wstring& name) {
    std::wstring n = lower(name);
    for (const wchar_t* w : {L"capture", L"hdmi", L"cam link", L"elgato", L"virtual", L"xsplit", L"manycam", L"droidcam",
                             L"iriun", L"epoccam", L"snap camera", L"video grabber", L"usb3 video"})
        if (n.find(w) != std::wstring::npos) return true;
    for (const wchar_t* w : {L"obs", L"ndi", L"camo"})   // short names: whole words only
        if (has_word(n, w)) return true;
    return false;
}

// the exact device: bus + ids + instance, e.g. usb#vid_0408&pid_5496&mi_00#8&5d2c72a&0&0000
std::wstring camera_instance(const std::wstring& symlink) {
    std::wstring v = lower(symlink);
    if (v.rfind(L"\\\\?\\", 0) == 0) v = v.substr(4);
    size_t h1 = v.find(L'#'), h2 = h1 == std::wstring::npos ? h1 : v.find(L'#', h1 + 1);
    size_t h3 = h2 == std::wstring::npos ? h2 : v.find(L'#', h2 + 1);
    return h3 != std::wstring::npos ? v.substr(0, h3) : v;
}

namespace {

struct RawDevice {
    std::wstring name, link, inst;
    bool hw = false, ir = false;
    IMFActivate* act = nullptr;   // owned when keep_act == true
};

// Enumerates KSCATEGORY_SENSOR_CAMERA first (so Windows Hello IR sensors that are invisible to default VIDCAP
// enumeration are discovered and flagged as infrared), then default VIDCAP, deduplicating by camera_instance.
std::vector<RawDevice> enum_devices(bool keep_act) {
    std::vector<RawDevice> out;
    auto scan_cat = [&](const GUID* cat, bool force_ir) {
        IMFAttributes* attr = nullptr;
        MFCreateAttributes(&attr, 2);
        attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        if (cat) attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_CATEGORY, *cat);
        IMFActivate** devs = nullptr;
        UINT32 n = 0;
        if (SUCCEEDED(MFEnumDeviceSources(attr, &devs, &n))) {
            for (UINT32 i = 0; i < n; ++i) {
                std::wstring link = lower(get_string(devs[i], MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK));
                std::wstring name = get_string(devs[i], MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME);
                std::wstring inst = camera_instance(link);
                bool hw = is_hardware_camera(link) && !is_capture_device(name);
                bool ir = force_ir || is_infrared_camera(name);
                bool dup = false;
                for (auto& existing : out) {
                    if (existing.inst == inst) { existing.ir = existing.ir || ir; dup = true; break; }
                }
                if (!dup) {
                    if (keep_act) devs[i]->AddRef();
                    out.push_back({name, link, inst, hw, ir, keep_act ? devs[i] : nullptr});
                }
                devs[i]->Release();
            }
            CoTaskMemFree(devs);
        }
        release(attr);
    };
    scan_cat(&kSensorCameraCategory, true);
    scan_cat(nullptr, false);
    return out;
}

}  // namespace

std::vector<CameraEntry> list_cameras() {
    std::vector<CameraEntry> out;
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        for (auto& d : enum_devices(false))
            out.push_back({d.name, d.link, d.hw, d.ir});
        MFShutdown();
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return out;
}

Camera::Camera(const std::wstring& allowed_prefix) : allowed_(lower(allowed_prefix)) {}
Camera::~Camera() { close(); }

bool Camera::open(int width, int height, int fps) {
    const double t0 = now_ms();
    // MF needs COM on the calling thread (balanced per call; the capture thread keeps its own)
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    struct CoGuard { bool on; ~CoGuard() { if (on) CoUninitialize(); } } guard{SUCCEEDED(co)};
    if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) { err_ = "MFStartup failed"; return false; }
    mf_started_ = true;

    // 1. candidate cameras: the one chosen in Settings, or (automatic) hardware IR sensors first, then colour cameras
    auto all = enum_devices(true);
    struct Cand { IMFActivate* dev; bool ir; };
    std::vector<Cand> cands;
    int n_hw = 0;
    for (auto& d : all) {
        n_hw += d.hw;
        bool ok = allowed_.empty() ? d.hw : (d.hw && d.link.find(allowed_) != std::wstring::npos);
        if (ok) { cands.push_back({d.act, d.ir}); }
        else if (d.act) { d.act->Release(); }
    }
    if (cands.empty()) {
        err_ = !allowed_.empty() ? "the camera chosen in WinFace Settings is not connected - pick another one there"
             : n_hw == 0         ? "no camera found (virtual cameras cannot be used)"
                                 : "no usable camera found";
        return false;
    }

    // 2. open the first candidate that delivers a usable IR or colour format
    const DWORD stream = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
    auto try_device = [&](IMFActivate* dev, bool is_ir) -> bool {
        if (FAILED(dev->ActivateObject(IID_PPV_ARGS(&source_)))) { err_ = "camera busy or blocked (privacy settings?)"; return false; }
        // advanced processing: MJPG/YUY2/NV12 decode + colour conversion + resizing to width x height (bypassed for L8/L16)
        IMFAttributes* attr = nullptr;
        MFCreateAttributes(&attr, 2);
        attr->SetUINT32(MF_SOURCE_READER_ENABLE_ADVANCED_VIDEO_PROCESSING, TRUE);
        attr->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, FALSE);
        HRESULT hr = MFCreateSourceReaderFromMediaSource(source_, attr, &reader_);
        release(attr);
        if (FAILED(hr)) { err_ = "MFCreateSourceReaderFromMediaSource failed"; return false; }

        // device format: IR L8/L16 (>= 320px wide) or colour MJPG/YUY2/NV12/RGB (>= 640px wide)
        IMFMediaType* best = nullptr;
        int best_rank = -1;
        PixelFmt best_fmt = PixelFmt::RGB32;
        std::string best_desc;
        for (DWORD i = 0;; ++i) {
            IMFMediaType* t = nullptr;
            if (FAILED(reader_->GetNativeMediaType(stream, i, &t))) break;
            GUID sub{};
            UINT32 w = 0, h = 0, num = 0, den = 1;
            t->GetGUID(MF_MT_SUBTYPE, &sub);
            MFGetAttributeSize(t, MF_MT_FRAME_SIZE, &w, &h);
            MFGetAttributeRatio(t, MF_MT_FRAME_RATE, &num, &den);
            double f = den ? double(num) / den : 0;
            bool gray = sub == MFVideoFormat_L8 || sub == MFVideoFormat_L16;
            bool colour = sub == MFVideoFormat_MJPG || sub == MFVideoFormat_YUY2 || sub == MFVideoFormat_NV12 ||
                          sub == MFVideoFormat_RGB24 || sub == MFVideoFormat_RGB32 || sub == MFVideoFormat_I420;
            bool same_shape = std::abs(int(w) * height - int(h) * width) <= int(h) * 16 / 100;   // within ~1 %
            int rank = -1;
            if (gray && w >= 320 && f >= 14.5) {
                rank = (sub == MFVideoFormat_L8 ? 800 : 700) + (same_shape ? 100 : 0) + std::min<int>(w, 1280) / 20 + (f >= 29.5 ? 10 : 0);
            } else if (colour && (int)w == width && (int)h == height && f >= fps - 0.5) {
                rank = sub == MFVideoFormat_MJPG ? 1000 : 900;
            } else if (colour && w >= 640 && f >= 14.5) {
                rank = (same_shape ? 500 : 100) + std::min<int>(w, 1920) / 20 + (f >= 29.5 ? 10 : 0);
            }
            if (rank > best_rank) {
                release(best);
                best = t;
                best_rank = rank;
                best_fmt = (sub == MFVideoFormat_L8) ? PixelFmt::L8 : (sub == MFVideoFormat_L16) ? PixelFmt::L16 : PixelFmt::RGB32;
                char d[80];
                const char* tag = best_fmt == PixelFmt::L8 ? " (IR L8)"
                                : best_fmt == PixelFmt::L16 ? " (IR L16)"
                                : rank >= 900 ? "" : same_shape ? " (scaled)" : " (scaled, reshaped)";
                snprintf(d, sizeof d, "%ux%u @%.0f fps%s", w, h, f, tag);
                best_desc = d;
            } else {
                t->Release();
            }
        }
        if (!best) { err_ = "the camera offers no usable IR or colour video format"; return false; }
        hr = reader_->SetCurrentMediaType(stream, nullptr, best);
        release(best);
        if (FAILED(hr)) { err_ = "set device format failed"; return false; }
        fmt_ = best_fmt;
        if (fmt_ == PixelFmt::RGB32) {
            IMFMediaType* out = nullptr;
            MFCreateMediaType(&out);
            out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
            MFSetAttributeSize(out, MF_MT_FRAME_SIZE, width, height);
            hr = reader_->SetCurrentMediaType(stream, nullptr, out);
            release(out);
            if (FAILED(hr)) { err_ = "set RGB32 output failed"; return false; }
        }
        info_.name = get_string(dev, MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME);
        info_.symlink = lower(get_string(dev, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK));
        info_.format = best_desc;
        info_.infrared = is_ir || (fmt_ != PixelFmt::RGB32);
        return true;
    };
    bool opened = false;
    for (auto& c : cands) {
        if (!opened) {
            opened = try_device(c.dev, c.ir);
            if (!opened) {   // give the next camera a clean start
                release(reader_);
                if (source_) { source_->Shutdown(); release(source_); }
            }
        }
        c.dev->Release();
    }
    if (!opened) return false;

    IMFMediaType* cur = nullptr;
    reader_->GetCurrentMediaType(stream, &cur);
    UINT32 w = 0, h = 0;
    MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &w, &h);
    UINT32 st = 0;
    LONG bpp = fmt_ == PixelFmt::L8 ? 1 : fmt_ == PixelFmt::L16 ? 2 : 4;
    stride_ = SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &st)) ? (LONG)st : (LONG)w * bpp;
    release(cur);
    w_ = (int)w;
    h_ = (int)h;

    run_ = true;
    th_ = std::thread(&Camera::loop, this);
    // wait for the first frame so open_ms() measures "camera ready"
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait_for(lk, std::chrono::seconds(3), [&] { return seq_ > 0 || !run_; });
    open_ms_ = now_ms() - t0;
    if (seq_ == 0) { err_ = "no frame within 3 s"; return false; }
    return true;
}

void Camera::loop() {
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    struct CoGuard { bool on; ~CoGuard() { if (on) CoUninitialize(); } } guard{SUCCEEDED(co)};
    const DWORD stream = (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM;
    while (run_) {
        DWORD idx = 0, flags = 0;
        LONGLONG ts = 0;
        IMFSample* s = nullptr;
        HRESULT hr = reader_->ReadSample(stream, 0, &idx, &flags, &ts, &s);
        if (FAILED(hr) || (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM))) {
            err_ = "camera read failed";
            run_ = false;
            cv_.notify_all();
            break;
        }
        if (!s) continue;
        IMFMediaBuffer* buf = nullptr;
        if (SUCCEEDED(s->ConvertToContiguousBuffer(&buf))) {
            BYTE* p = nullptr;
            DWORD len = 0;
            IMF2DBuffer* b2 = nullptr;
            LONG pitch = stride_;
            bool locked2d = SUCCEEDED(buf->QueryInterface(IID_PPV_ARGS(&b2))) && SUCCEEDED(b2->Lock2D(&p, &pitch));
            if (!locked2d && SUCCEEDED(buf->Lock(&p, nullptr, &len)) && stride_ < 0)
                p += size_t(-stride_) * (h_ - 1);  // bottom-up buffer: start at the last row
            if (p) {
                Image img(w_, h_, 3);
                for (int y = 0; y < h_; ++y) {
                    const BYTE* src = p + (ptrdiff_t)y * pitch;
                    uint8_t* dst = img.row(y);
                    if (fmt_ == PixelFmt::L8) {
                        for (int x = 0; x < w_; ++x) {   // L8 -> mirrored BGR (Y, Y, Y)
                            uint8_t v = src[w_ - 1 - x];
                            dst[3 * x] = dst[3 * x + 1] = dst[3 * x + 2] = v;
                        }
                    } else if (fmt_ == PixelFmt::L16) {
                        const uint16_t* src16 = reinterpret_cast<const uint16_t*>(src);
                        for (int x = 0; x < w_; ++x) {   // L16 -> mirrored BGR (top 8 bits)
                            uint8_t v = uint8_t(src16[w_ - 1 - x] >> 8);
                            dst[3 * x] = dst[3 * x + 1] = dst[3 * x + 2] = v;
                        }
                    } else {
                        for (int x = 0; x < w_; ++x) {   // BGRA -> BGR, mirrored horizontally
                            const BYTE* q = src + (size_t)(w_ - 1 - x) * 4;
                            dst[3 * x] = q[0]; dst[3 * x + 1] = q[1]; dst[3 * x + 2] = q[2];
                        }
                    }
                }
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    frame_ = std::move(img);
                    ++seq_;
                    ts_ms_ = now_ms();
                }
                cv_.notify_all();
            }
            if (locked2d) b2->Unlock2D(); else if (p) buf->Unlock();
            release(b2);
            buf->Release();
        }
        s->Release();
    }
}

bool Camera::next(Image& out, uint64_t& seq, double& ts_ms, int timeout_ms) {
    std::unique_lock<std::mutex> lk(mu_);
    if (!cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&] { return seq_ > seq || !run_; })) return false;
    if (seq_ <= seq) return false;
    out = frame_;
    seq = seq_;
    ts_ms = ts_ms_;
    return true;
}

void Camera::close() {
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    struct CoGuard { bool on; ~CoGuard() { if (on) CoUninitialize(); } } guard{SUCCEEDED(co)};
    run_ = false;
    cv_.notify_all();
    if (th_.joinable()) th_.join();
    release(reader_);
    if (source_) { source_->Shutdown(); release(source_); }  // turns the camera (and its LED) off
    if (mf_started_) { MFShutdown(); mf_started_ = false; }
}

}  // namespace fg
