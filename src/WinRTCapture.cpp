// WinRTCapture.cpp — WinRT MediaCapture/MediaFrameReader implementation
// For Intel IPU6 and other FrameServer v2 cameras.

#include "WinRTCapture.h"

#pragma comment(lib, "windowsapp")

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Media.Capture.h>
#include <winrt/Windows.Media.Capture.Frames.h>
#include <winrt/Windows.Media.MediaProperties.h>
#include <winrt/Windows.Media.Devices.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Storage.Streams.h>

// IMemoryBufferByteAccess — raw COM interface for bitmap pixel access
#include <MemoryBuffer.h>

#include <algorithm>
#include <cstring>
#include <cmath>

namespace wf  = winrt::Windows::Foundation;
namespace wfc = winrt::Windows::Foundation::Collections;
namespace wmc = winrt::Windows::Media::Capture;
namespace wmf = winrt::Windows::Media::Capture::Frames;
namespace wmp = winrt::Windows::Media::MediaProperties;
namespace wmd = winrt::Windows::Media::Devices;
namespace wgi = winrt::Windows::Graphics::Imaging;

// ---------------------------------------------------------------------------
// WinRT impl — pimpl to hide C++/WinRT types from the header
// ---------------------------------------------------------------------------

struct WinRTCaptureImpl {
    wmf::MediaFrameSourceGroup sourceGroup{nullptr};
    wmc::MediaCapture          mediaCapture{nullptr};
    wmf::MediaFrameSource      frameSource{nullptr};
    wmf::MediaFrameReader      frameReader{nullptr};
    winrt::event_token         frameArrivedToken{};
    bool                       readerStarted = false;

    void ReleaseAll() {
        if (readerStarted && frameReader) {
            try { frameReader.StopAsync().get(); } catch (...) {}
            readerStarted = false;
        }
        if (frameReader) {
            try { frameReader.FrameArrived(frameArrivedToken); } catch (...) {}
            frameReader = nullptr;
        }
        frameSource = nullptr;
        if (mediaCapture) {
            try { mediaCapture.Close(); } catch (...) {}
            mediaCapture = nullptr;
        }
        sourceGroup = nullptr;
    }
};

// ---------------------------------------------------------------------------
// Apartment init helper — ensures WinRT apartment is initialized
// ---------------------------------------------------------------------------

static void EnsureApartment() {
    // Try MTA init; if already initialized, that's fine
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (winrt::hresult_error const& e) {
        // RPC_E_CHANGED_MODE (0x80010106) is OK — means COM is already init'd
        if (e.code() != HRESULT(0x80010106))
            throw;
    }
}

// ---------------------------------------------------------------------------
// Construction / Destruction
// ---------------------------------------------------------------------------

WinRTCapture::WinRTCapture() = default;

WinRTCapture::~WinRTCapture() {
    Close();
}

// ---------------------------------------------------------------------------
// EnumerateDevices — find all MediaFrameSourceGroups (WinRT cameras)
// ---------------------------------------------------------------------------

std::vector<MFDeviceInfo> WinRTCapture::EnumerateDevices() {
    EnsureApartment();
    std::vector<MFDeviceInfo> result;

    try {
        auto groups = wmf::MediaFrameSourceGroup::FindAllAsync().get();
        int idx = 0;
        for (auto const& g : groups) {
            // Only include groups that have at least one color/video source
            bool hasColor = false;
            for (auto const& info : g.SourceInfos()) {
                if (info.SourceKind() == wmf::MediaFrameSourceKind::Color) {
                    hasColor = true;
                    break;
                }
            }
            if (!hasColor) continue;

            MFDeviceInfo di;
            di.friendlyName = g.DisplayName().c_str();
            di.symbolicLink = g.Id().c_str();
            di.index        = idx++;
            result.push_back(std::move(di));
        }
    } catch (...) {}

    return result;
}

// ---------------------------------------------------------------------------
// Open by index
// ---------------------------------------------------------------------------

int WinRTCapture::Open(int deviceIndex) {
    auto devices = EnumerateDevices();
    if (deviceIndex < 0 || deviceIndex >= (int)devices.size())
        return -1;
    return Open(devices[deviceIndex].symbolicLink);
}

// ---------------------------------------------------------------------------
// Open by device ID (SourceGroup ID)
// ---------------------------------------------------------------------------

int WinRTCapture::Open(const std::wstring& deviceId) {
    Close();
    EnsureApartment();

    impl_ = new WinRTCaptureImpl();

    try {
        // Initialize MediaCapture
        wmc::MediaCaptureInitializationSettings settings;
        settings.MemoryPreference(wmc::MediaCaptureMemoryPreference::Cpu);
        settings.StreamingCaptureMode(wmc::StreamingCaptureMode::Video);

        if (!deviceId.empty()) {
            // Find the source group by ID
            fprintf(stderr, "  Step 1: FromIdAsync(%ls)...\n", deviceId.c_str());
            impl_->sourceGroup = wmf::MediaFrameSourceGroup::FromIdAsync(
                winrt::hstring(deviceId)).get();
            if (!impl_->sourceGroup) {
                fprintf(stderr, "  Step 1 FAILED: sourceGroup is null\n");
                delete impl_; impl_ = nullptr;
                return -1;
            }
            fprintf(stderr, "  Step 1 OK: %ls\n",
                impl_->sourceGroup.DisplayName().c_str());
            settings.SourceGroup(impl_->sourceGroup);
        } else {
            fprintf(stderr, "  Opening default camera (no source group)\n");
        }

        impl_->mediaCapture = wmc::MediaCapture();

        fprintf(stderr, "  Step 2: InitializeAsync...\n");
        impl_->mediaCapture.InitializeAsync(settings).get();
        fprintf(stderr, "  Step 2 OK\n");

        // Find the first Color frame source
        fprintf(stderr, "  Step 3: Finding color source...\n");
        for (auto const& [id, source] : impl_->mediaCapture.FrameSources()) {
            fprintf(stderr, "    Source: %ls kind=%d\n", id.c_str(),
                (int)source.Info().SourceKind());
            if (source.Info().SourceKind() == wmf::MediaFrameSourceKind::Color) {
                impl_->frameSource = source;
                break;
            }
        }
        if (!impl_->frameSource) {
            // Fallback: take any source
            for (auto const& [id, source] : impl_->mediaCapture.FrameSources()) {
                impl_->frameSource = source;
                break;
            }
        }
        if (!impl_->frameSource) {
            impl_->ReleaseAll();
            delete impl_; impl_ = nullptr;
            return -2;
        }

        // Get initial format info from the current format
        auto fmt = impl_->frameSource.CurrentFormat();
        auto props = fmt.VideoFormat();
        width_  = props.Width();
        height_ = props.Height();

        auto fmtSubtype = fmt.Subtype();
        // We'll request Bgra8 output from the frame reader
        bytesPerPixel_ = 4;
        components_    = 4;
        bitDepth_      = 8;

        // Get frame rate
        auto fr = fmt.FrameRate();
        if (fr.Denominator() > 0)
            fps_ = (double)fr.Numerator() / fr.Denominator();

        // Create frame reader requesting Bgra8 output
        impl_->frameReader = impl_->mediaCapture.CreateFrameReaderAsync(
            impl_->frameSource,
            wmp::MediaEncodingSubtypes::Bgra8()).get();

        // Register FrameArrived handler
        impl_->frameArrivedToken = impl_->frameReader.FrameArrived(
            [this](wmf::MediaFrameReader const& reader, wmf::MediaFrameArrivedEventArgs const&) {
                auto ref = reader.TryAcquireLatestFrame();
                if (!ref) return;

                auto videoFrame = ref.VideoMediaFrame();
                if (!videoFrame) return;

                auto bitmap = videoFrame.SoftwareBitmap();
                if (!bitmap) return;

                UINT32 w = bitmap.PixelWidth();
                UINT32 h = bitmap.PixelHeight();
                UINT32 bpp = 4; // Bgra8

                // Lock the bitmap buffer and copy pixel data
                auto buffer = bitmap.LockBuffer(
                    wgi::BitmapBufferAccessMode::Read);
                auto ref2 = buffer.CreateReference();

                UINT32 capacity = 0;
                BYTE* dataPtr = nullptr;

                // Get the raw pointer via IMemoryBufferByteAccess
                winrt::com_ptr<::Windows::Foundation::IMemoryBufferByteAccess> byteAccess;
                winrt::check_hresult(winrt::get_unknown(ref2)->QueryInterface(
                    __uuidof(::Windows::Foundation::IMemoryBufferByteAccess),
                    byteAccess.put_void()));
                byteAccess->GetBuffer(&dataPtr, &capacity);

                if (dataPtr && capacity > 0) {
                    size_t frameSize = (size_t)w * h * bpp;
                    size_t copySize = std::min(frameSize, (size_t)capacity);

                    {
                        std::lock_guard<std::mutex> lock(frameMutex_);
                        latestFrame_.resize(copySize);
                        memcpy(latestFrame_.data(), dataPtr, copySize);
                        latestWidth_  = w;
                        latestHeight_ = h;
                        hasFrame_.store(true);
                    }
                    frameReady_.notify_one();

                    // If continuous capture is active, invoke callback
                    if (capturing_.load() && frameCallback_) {
                        frameCallback_(latestFrame_.data(), copySize, w, h, bpp);
                    }
                }

                ref2.Close();
                buffer.Close();
                bitmap.Close();
            });

        // Start the reader
        auto status = impl_->frameReader.StartAsync().get();
        if (status != wmf::MediaFrameReaderStartStatus::Success) {
            impl_->ReleaseAll();
            delete impl_; impl_ = nullptr;
            return -3;
        }
        impl_->readerStarted = true;

        return 0; // success

    } catch (winrt::hresult_error const& e) {
        // Log the error for diagnostics
        OutputDebugStringW(L"WinRTCapture::Open failed: ");
        OutputDebugStringW(e.message().c_str());
        OutputDebugStringW(L"\n");
        fprintf(stderr, "WinRTCapture::Open exception: 0x%08lX %ls\n",
            (unsigned long)(int32_t)e.code(), e.message().c_str());

        if (impl_) {
            impl_->ReleaseAll();
            delete impl_;
            impl_ = nullptr;
        }
        return -4;
    }
}

// ---------------------------------------------------------------------------
// Close
// ---------------------------------------------------------------------------

void WinRTCapture::Close() {
    StopContinuous();
    hasFrame_.store(false);
    frameReady_.notify_all();

    if (impl_) {
        impl_->ReleaseAll();
        delete impl_;
        impl_ = nullptr;
    }

    width_ = height_ = 0;
    latestFrame_.clear();
}

bool WinRTCapture::IsOpen() const {
    return impl_ != nullptr && impl_->readerStarted;
}

// ---------------------------------------------------------------------------
// Format negotiation
// ---------------------------------------------------------------------------

std::vector<MFFormat> WinRTCapture::GetSupportedFormats() const {
    std::vector<MFFormat> result;
    if (!impl_ || !impl_->frameSource) return result;

    try {
        auto formats = impl_->frameSource.SupportedFormats();
        UINT32 idx = 0;
        for (auto const& fmt : formats) {
            auto vf = fmt.VideoFormat();
            auto fr = fmt.FrameRate();

            MFFormat mf;
            mf.width          = vf.Width();
            mf.height         = vf.Height();
            mf.fpsNumerator   = fr.Numerator();
            mf.fpsDenominator = fr.Denominator();
            mf.subtype        = {};  // WinRT uses string subtypes
            mf.nativeIndex    = idx++;
            result.push_back(mf);
        }
    } catch (...) {}

    return result;
}

int WinRTCapture::SetFormat(UINT32 width, UINT32 height, double fps,
                            const GUID* /*preferredSubtype*/) {
    if (!impl_ || !impl_->frameSource) return -1;

    try {
        auto formats = impl_->frameSource.SupportedFormats();

        // Find best match: exact resolution, closest fps
        wmf::MediaFrameFormat bestFmt{nullptr};
        double bestFpsDiff = 1e9;

        for (auto const& fmt : formats) {
            auto vf = fmt.VideoFormat();
            if (vf.Width() != width || vf.Height() != height)
                continue;

            auto fr = fmt.FrameRate();
            double fmtFps = (fr.Denominator() > 0)
                ? (double)fr.Numerator() / fr.Denominator() : 0;
            double diff = (fps > 0) ? std::abs(fmtFps - fps) : 0;

            if (!bestFmt || diff < bestFpsDiff) {
                bestFmt = fmt;
                bestFpsDiff = diff;
            }
        }

        if (!bestFmt) return -1;

        // Stop reader, set format, restart
        if (impl_->readerStarted) {
            impl_->frameReader.StopAsync().get();
            impl_->readerStarted = false;
        }

        impl_->frameSource.SetFormatAsync(bestFmt).get();

        // Update cached format info
        auto props = bestFmt.VideoFormat();
        width_  = props.Width();
        height_ = props.Height();
        auto fr = bestFmt.FrameRate();
        if (fr.Denominator() > 0)
            fps_ = (double)fr.Numerator() / fr.Denominator();

        // Restart reader
        hasFrame_.store(false);
        auto status = impl_->frameReader.StartAsync().get();
        impl_->readerStarted = (status == wmf::MediaFrameReaderStartStatus::Success);

        return impl_->readerStarted ? 0 : -2;

    } catch (...) {
        return -3;
    }
}

MFFormat WinRTCapture::GetCurrentFormat() const {
    MFFormat f = {};
    f.width  = width_;
    f.height = height_;
    f.fpsNumerator   = (UINT32)(fps_ * 1000);
    f.fpsDenominator = 1000;
    return f;
}

// ---------------------------------------------------------------------------
// Frame capture
// ---------------------------------------------------------------------------

int WinRTCapture::SnapImage(unsigned char* buf, size_t bufSize, DWORD timeoutMs) {
    if (!IsOpen()) return -1;

    // Wait for a frame to arrive
    {
        std::unique_lock<std::mutex> lock(frameMutex_);
        if (!hasFrame_.load()) {
            auto pred = [this]() { return hasFrame_.load() || !IsOpen(); };
            if (!frameReady_.wait_for(lock,
                    std::chrono::milliseconds(timeoutMs), pred)) {
                return -2; // timeout
            }
        }
        if (!IsOpen()) return -1;

        // Copy frame data to output buffer
        size_t copySize = std::min(bufSize, latestFrame_.size());
        if (copySize > 0) {
            memcpy(buf, latestFrame_.data(), copySize);
        }
        // Mark consumed so next SnapImage waits for a fresh frame
        hasFrame_.store(false);
    }

    return 0;
}

// ---------------------------------------------------------------------------
// Continuous capture
// ---------------------------------------------------------------------------

int WinRTCapture::StartContinuous(FrameCallback cb) {
    if (!IsOpen()) return -1;
    frameCallback_ = cb;
    capturing_.store(true);
    return 0;
}

void WinRTCapture::StopContinuous() {
    capturing_.store(false);
    frameCallback_ = nullptr;
}

bool WinRTCapture::IsCapturingContinuous() const {
    return capturing_.load();
}

// ---------------------------------------------------------------------------
// Camera controls via VideoDeviceController
// ---------------------------------------------------------------------------

// Control IDs (arbitrary, for property identification)
enum WinRTControlId {
    CTRL_BRIGHTNESS = 0,
    CTRL_CONTRAST,
    CTRL_HUE,
    CTRL_SATURATION,
    CTRL_SHARPNESS,
    CTRL_WHITE_BALANCE,
    CTRL_BACKLIGHT,
    CTRL_PAN,
    CTRL_TILT,
    CTRL_ZOOM,
    CTRL_ROLL,
    CTRL_EXPOSURE,
    CTRL_FOCUS,
};

struct ControlDef {
    const char* name;
    int id;
    bool isCamera;  // true = camera control, false = video proc amp
};

static const ControlDef s_controlDefs[] = {
    {"Brightness",            CTRL_BRIGHTNESS,    false},
    {"Contrast",              CTRL_CONTRAST,      false},
    {"Hue",                   CTRL_HUE,           false},
    {"WhiteBalance",          CTRL_WHITE_BALANCE, false},
    {"BacklightCompensation", CTRL_BACKLIGHT,     false},
    {"Pan",                   CTRL_PAN,           true},
    {"Tilt",                  CTRL_TILT,          true},
    {"Zoom",                  CTRL_ZOOM,          true},
    {"Roll",                  CTRL_ROLL,          true},
    {"Exposure",              CTRL_EXPOSURE,      true},
    {"Focus",                 CTRL_FOCUS,         true},
};

// Helper: get the MediaDeviceControl for a given control ID
static wmd::MediaDeviceControl GetMediaControl(
    wmc::MediaCapture const& mc, int ctrlId)
{
    auto vdc = mc.VideoDeviceController();
    switch (ctrlId) {
        case CTRL_BRIGHTNESS:    return vdc.Brightness();
        case CTRL_CONTRAST:      return vdc.Contrast();
        case CTRL_HUE:           return vdc.Hue();
        case CTRL_WHITE_BALANCE: return vdc.WhiteBalance();
        case CTRL_BACKLIGHT:     return vdc.BacklightCompensation();
        case CTRL_PAN:           return vdc.Pan();
        case CTRL_TILT:          return vdc.Tilt();
        case CTRL_ZOOM:          return vdc.Zoom();
        case CTRL_ROLL:          return vdc.Roll();
        case CTRL_EXPOSURE:      return vdc.Exposure();
        case CTRL_FOCUS:         return vdc.Focus();
        default:                 return nullptr;
    }
}

std::vector<UVCControl> WinRTCapture::EnumerateControls() {
    std::vector<UVCControl> result;
    if (!impl_ || !impl_->mediaCapture) return result;

    try {
        for (const auto& def : s_controlDefs) {
            auto ctrl = GetMediaControl(impl_->mediaCapture, def.id);
            if (!ctrl) continue;

            auto caps = ctrl.Capabilities();
            if (!caps.Supported()) continue;

            UVCControl uc;
            uc.name      = def.name;
            uc.min       = (long)caps.Min();
            uc.max       = (long)caps.Max();
            uc.step      = (long)caps.Step();
            uc.defaultVal = (long)caps.Default();
            uc.isCamera  = def.isCamera;
            uc.property  = def.id;

            // Set capsFlags for auto mode support
            // Match DirectShow convention: Auto=0x1, Manual=0x2
            uc.capsFlags = 0x2; // Manual always supported
            if (caps.AutoModeSupported())
                uc.capsFlags |= 0x1; // Auto flag

            result.push_back(uc);
        }
    } catch (...) {}

    return result;
}

int WinRTCapture::GetControlValue(const UVCControl& ctrl, long& value, long& flags) {
    if (!impl_ || !impl_->mediaCapture) return -1;

    try {
        auto mc = GetMediaControl(impl_->mediaCapture, ctrl.property);
        if (!mc) return -1;

        double val = 0;
        if (!mc.TryGetValue(val)) return -1;
        value = (long)val;

        bool autoMode = false;
        mc.TryGetAuto(autoMode);
        // Match DirectShow flag convention: Auto=0x1, Manual=0x2
        flags = autoMode ? 0x1 : 0x2;

        return 0;
    } catch (...) {
        return -1;
    }
}

int WinRTCapture::SetControlValue(const UVCControl& ctrl, long value, long flags) {
    if (!impl_ || !impl_->mediaCapture) return -1;

    try {
        auto mc = GetMediaControl(impl_->mediaCapture, ctrl.property);
        if (!mc) return -1;

        // Set auto/manual mode (DirectShow: Auto=0x1, Manual=0x2)
        bool autoMode = (flags & 0x1) != 0;
        mc.TrySetAuto(autoMode);

        if (!autoMode) {
            if (!mc.TrySetValue((double)value)) return -1;
        }

        return 0;
    } catch (...) {
        return -1;
    }
}

// ---------------------------------------------------------------------------
// Extension unit stubs — not available via WinRT
// ---------------------------------------------------------------------------

std::vector<XUControl> WinRTCapture::EnumerateExtensionControls() {
    return {};
}

int WinRTCapture::GetXUControlValue(const XUControl&, long& value) {
    value = 0;
    return -1;
}

int WinRTCapture::SetXUControlValue(const XUControl&, long) {
    return -1;
}

bool WinRTCapture::HasExtensionUnits() const {
    return false;
}

// ---------------------------------------------------------------------------
// Exposure helpers
// ---------------------------------------------------------------------------

int WinRTCapture::SetExposure(double ms) {
    if (!impl_ || !impl_->mediaCapture) return -1;

    try {
        auto vdc = impl_->mediaCapture.VideoDeviceController();
        auto expCtrl = vdc.ExposureControl();
        if (expCtrl.Supported()) {
            // ExposureControl uses TimeSpan (100ns units)
            auto duration = wf::TimeSpan(static_cast<int64_t>(ms * 10000.0));
            expCtrl.SetValueAsync(duration).get();
            exposureMs_ = ms;
            return 0;
        }
        // Fallback to MediaDeviceControl (log2 units)
        auto exp = vdc.Exposure();
        if (exp && exp.Capabilities().Supported()) {
            // Convert ms to log2 value: DirectShow uses log2(seconds)
            double seconds = ms / 1000.0;
            double log2val = log2(seconds);
            exp.TrySetValue(log2val);
            exposureMs_ = ms;
            return 0;
        }
    } catch (...) {}
    return -1;
}

double WinRTCapture::GetExposure() const {
    if (!impl_ || !impl_->mediaCapture) return exposureMs_;

    try {
        auto vdc = impl_->mediaCapture.VideoDeviceController();
        auto expCtrl = vdc.ExposureControl();
        if (expCtrl.Supported()) {
            auto val = expCtrl.Value();
            exposureMs_ = val.count() / 10000.0;  // 100ns → ms
            return exposureMs_;
        }
        auto exp = vdc.Exposure();
        if (exp && exp.Capabilities().Supported()) {
            double val = 0;
            if (exp.TryGetValue(val)) {
                // Convert log2 seconds → ms
                exposureMs_ = pow(2.0, val) * 1000.0;
                return exposureMs_;
            }
        }
    } catch (...) {}
    return exposureMs_;
}

// ---------------------------------------------------------------------------
// ROI (software crop — same as MFCapture)
// ---------------------------------------------------------------------------

int WinRTCapture::SetROI(unsigned x, unsigned y, unsigned w, unsigned h) {
    if (x + w > width_ || y + h > height_) return -1;
    roiX_ = x; roiY_ = y; roiW_ = w; roiH_ = h;
    return 0;
}

int WinRTCapture::GetROI(unsigned& x, unsigned& y, unsigned& w, unsigned& h) const {
    x = roiX_; y = roiY_; w = roiW_; h = roiH_;
    return 0;
}

void WinRTCapture::ClearROI() {
    roiX_ = roiY_ = roiW_ = roiH_ = 0;
}

bool WinRTCapture::HasHardwareROI() const { return false; }

// ---------------------------------------------------------------------------
// Accessors
// ---------------------------------------------------------------------------

double WinRTCapture::GetFrameRate() const { return fps_; }
