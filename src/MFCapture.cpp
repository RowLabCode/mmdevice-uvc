// MFCapture.cpp — Media Foundation UVC camera capture implementation
#include "MFCapture.h"

#include <algorithm>
#include <cstring>
#include <cmath>
#include <sstream>

#pragma comment(lib, "mf.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "strmiids.lib")

// ---------------------------------------------------------------------------
// COM helpers
// ---------------------------------------------------------------------------

template <class T>
static void SafeRelease(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}

std::atomic<int> MFCapture::sMFRefCount_{0};

void MFCapture::MFStartup() {
    if (sMFRefCount_.fetch_add(1) == 0) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ::MFStartup(MF_VERSION);
    }
}

void MFCapture::MFShutdown() {
    if (sMFRefCount_.fetch_sub(1) == 1) {
        ::MFShutdown();
        CoUninitialize();
    }
}

// ---------------------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------------------

MFCapture::MFCapture() {
    MFStartup();
}

MFCapture::~MFCapture() {
    Close();
    MFShutdown();
}

// ---------------------------------------------------------------------------
// Device enumeration
// ---------------------------------------------------------------------------

std::vector<MFDeviceInfo> MFCapture::EnumerateDevices() {
    std::vector<MFDeviceInfo> result;

    // Use a temporary MFCapture to manage COM/MF lifecycle properly
    // (or if called standalone, do inline init/shutdown)
    int prevRef = sMFRefCount_.load();
    if (prevRef == 0) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        ::MFStartup(MF_VERSION);
    }

    IMFAttributes* attr = nullptr;
    HRESULT hr = MFCreateAttributes(&attr, 1);
    if (FAILED(hr)) goto cleanup;

    hr = attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                       MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    if (FAILED(hr)) { attr->Release(); goto cleanup; }

    {
        IMFActivate** devices = nullptr;
        UINT32 count = 0;
        hr = MFEnumDeviceSources(attr, &devices, &count);
        attr->Release();
        if (FAILED(hr)) goto cleanup;

        for (UINT32 i = 0; i < count; i++) {
            MFDeviceInfo info;
            info.index = (int)i;

            WCHAR* name = nullptr;
            UINT32 len = 0;
            devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME,
                                           &name, &len);
            if (name) { info.friendlyName = name; CoTaskMemFree(name); }

            WCHAR* link = nullptr;
            devices[i]->GetAllocatedString(
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                &link, &len);
            if (link) { info.symbolicLink = link; CoTaskMemFree(link); }

            result.push_back(std::move(info));
            devices[i]->Release();
        }
        CoTaskMemFree(devices);
    }

cleanup:
    if (prevRef == 0) {
        ::MFShutdown();
        CoUninitialize();
    }

    return result;
}

// ---------------------------------------------------------------------------
// Open / Close
// ---------------------------------------------------------------------------

int MFCapture::Open(int deviceIndex) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (source_) return -1; // already open

    IMFAttributes* attr = nullptr;
    HRESULT hr = MFCreateAttributes(&attr, 1);
    if (FAILED(hr)) return (int)hr;

    attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                  MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    hr = MFEnumDeviceSources(attr, &devices, &count);
    attr->Release();
    if (FAILED(hr)) return (int)hr;
    if ((UINT32)deviceIndex >= count) {
        for (UINT32 i = 0; i < count; i++) devices[i]->Release();
        CoTaskMemFree(devices);
        return -2; // index out of range
    }

    // Save the symbolic link before trying to activate — we may need it
    // for the fallback path (Intel IPU6/MIPI cameras).
    WCHAR* linkStr = nullptr;
    UINT32 linkLen = 0;
    devices[deviceIndex]->GetAllocatedString(
        MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
        &linkStr, &linkLen);
    std::wstring symLink;
    if (linkStr) { symLink = linkStr; CoTaskMemFree(linkStr); }

    hr = devices[deviceIndex]->ActivateObject(IID_PPV_ARGS(&source_));
    for (UINT32 i = 0; i < count; i++) devices[i]->Release();
    CoTaskMemFree(devices);

    // Fallback: if ActivateObject fails (common for Intel IPU6 AVStream cameras),
    // try creating the device source directly via MFCreateDeviceSource using
    // the symbolic link.  This routes through the Windows Camera Frame Server.
    if (FAILED(hr) && !symLink.empty()) {
        IMFAttributes* srcAttr = nullptr;
        HRESULT hr2 = MFCreateAttributes(&srcAttr, 2);
        if (SUCCEEDED(hr2)) {
            srcAttr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                             MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
            srcAttr->SetString(
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                symLink.c_str());
            hr2 = MFCreateDeviceSource(srcAttr, &source_);
            srcAttr->Release();
            if (SUCCEEDED(hr2))
                hr = S_OK; // override original error
        }
    }

    if (FAILED(hr)) return (int)hr;

    // Get DirectShow interfaces for UVC controls
    source_->QueryInterface(IID_PPV_ARGS(&procAmp_));
    source_->QueryInterface(IID_PPV_ARGS(&camControl_));

    // Try to get IKsControl for extension unit / KsProperty access
    source_->QueryInterface(IID_PPV_ARGS(&ksControl_));

    return CreateSourceReader();
}

int MFCapture::Open(const std::wstring& symbolicLink) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (source_) return -1;

    IMFAttributes* attr = nullptr;
    HRESULT hr = MFCreateAttributes(&attr, 2);
    if (FAILED(hr)) return (int)hr;

    attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                  MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
    attr->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                    symbolicLink.c_str());

    IMFActivate* activate = nullptr;
    // Use enumeration and match
    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    hr = MFEnumDeviceSources(attr, &devices, &count);
    attr->Release();
    if (FAILED(hr)) return (int)hr;

    bool found = false;
    for (UINT32 i = 0; i < count; i++) {
        WCHAR* link = nullptr;
        UINT32 len = 0;
        devices[i]->GetAllocatedString(
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
            &link, &len);
        bool match = (link && symbolicLink == link);
        if (link) CoTaskMemFree(link);
        if (match && !found) {
            hr = devices[i]->ActivateObject(IID_PPV_ARGS(&source_));
            found = true;
        }
        devices[i]->Release();
    }
    CoTaskMemFree(devices);

    if (!found) return -2;
    if (FAILED(hr)) return (int)hr;

    source_->QueryInterface(IID_PPV_ARGS(&procAmp_));
    source_->QueryInterface(IID_PPV_ARGS(&camControl_));

    // Try to get IKsControl for extension unit / KsProperty access
    source_->QueryInterface(IID_PPV_ARGS(&ksControl_));

    return CreateSourceReader();
}

int MFCapture::CreateSourceReader() {
    IMFAttributes* readerAttr = nullptr;
    HRESULT hr = MFCreateAttributes(&readerAttr, 2);
    if (SUCCEEDED(hr)) {
        // Enable hardware transforms (GPU decode if available)
        readerAttr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        // Low-latency mode
        readerAttr->SetUINT32(MF_LOW_LATENCY, TRUE);
    }

    hr = MFCreateSourceReaderFromMediaSource(source_, readerAttr, &reader_);
    SafeRelease(readerAttr);
    if (FAILED(hr)) return (int)hr;

    return ConfigureDecoder();
}

int MFCapture::ConfigureDecoder() {
    if (!reader_) return -1;

    // Get the native media type
    IMFMediaType* nativeType = nullptr;
    HRESULT hr = reader_->GetNativeMediaType(
        (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &nativeType);
    if (FAILED(hr)) return (int)hr;

    MFGetAttributeSize(nativeType, MF_MT_FRAME_SIZE, &width_, &height_);

    UINT32 num = 0, den = 1;
    MFGetAttributeRatio(nativeType, MF_MT_FRAME_RATE, &num, &den);
    fps_ = (den > 0) ? (double)num / den : 30.0;

    GUID nativeSub = {};
    nativeType->GetGUID(MF_MT_SUBTYPE, &nativeSub);
    SafeRelease(nativeType);

    // Request RGB24 output (Source Reader will insert a decoder/converter)
    IMFMediaType* outType = nullptr;
    hr = MFCreateMediaType(&outType);
    if (FAILED(hr)) return (int)hr;

    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB24);
    MFSetAttributeSize(outType, MF_MT_FRAME_SIZE, width_, height_);

    hr = reader_->SetCurrentMediaType(
        (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, outType);

    if (FAILED(hr)) {
        // Fallback: try RGB32
        outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
        hr = reader_->SetCurrentMediaType(
            (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, outType);
        if (SUCCEEDED(hr)) {
            bytesPerPixel_ = 4;
            bitDepth_ = 8;
            components_ = 4;
            subtype_ = MFVideoFormat_RGB32;
        }
    } else {
        bytesPerPixel_ = 3;
        bitDepth_ = 8;
        components_ = 3;
        subtype_ = MFVideoFormat_RGB24;
    }

    if (FAILED(hr)) {
        // Last resort: accept native format
        IMFMediaType* curType = nullptr;
        reader_->GetCurrentMediaType(
            (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &curType);
        if (curType) {
            curType->GetGUID(MF_MT_SUBTYPE, &subtype_);
            // Estimate bytes per pixel
            UINT32 stride = 0;
            curType->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride);
            bytesPerPixel_ = (stride > 0 && width_ > 0) ? stride / width_ : 2;
            bitDepth_ = 8;
            components_ = bytesPerPixel_;
            SafeRelease(curType);
        }
        hr = S_OK; // accept whatever format we got
    }

    SafeRelease(outType);

    // Try to set exposure auto initially so we get a usable image
    if (camControl_) {
        long val, flags;
        HRESULT hrc = camControl_->Get(CameraControl_Exposure, &val, &flags);
        if (SUCCEEDED(hrc)) {
            // Convert from log2(seconds) to ms
            exposureMs_ = std::pow(2.0, (double)val) * 1000.0;
        }
    }

    return 0;
}

void MFCapture::Close() {
    StopContinuous();

    std::lock_guard<std::mutex> lk(mutex_);
    ReleaseAll();
}

void MFCapture::ReleaseAll() {
    SafeRelease(reader_);
    SafeRelease(procAmp_);
    SafeRelease(camControl_);
    SafeRelease(ksControl_);
    if (source_) {
        source_->Shutdown();
        SafeRelease(source_);
    }
    width_ = height_ = 0;
    roiX_ = roiY_ = roiW_ = roiH_ = 0;
}

bool MFCapture::IsOpen() const {
    return source_ != nullptr;
}

// ---------------------------------------------------------------------------
// Format enumeration and selection
// ---------------------------------------------------------------------------

// Lock-free implementation — caller must hold mutex_.
std::vector<MFFormat> MFCapture::GetSupportedFormatsLocked() const {
    std::vector<MFFormat> result;
    if (!reader_) return result;

    for (DWORD i = 0; ; i++) {
        IMFMediaType* type = nullptr;
        HRESULT hr = reader_->GetNativeMediaType(
            (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, i, &type);
        if (FAILED(hr)) break;

        MFFormat fmt = {};
        fmt.nativeIndex = i;
        MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &fmt.width, &fmt.height);
        UINT32 num = 0, den = 1;
        MFGetAttributeRatio(type, MF_MT_FRAME_RATE, &num, &den);
        fmt.fpsNumerator = num;
        fmt.fpsDenominator = den;
        type->GetGUID(MF_MT_SUBTYPE, &fmt.subtype);
        type->Release();

        result.push_back(fmt);
    }
    return result;
}

std::vector<MFFormat> MFCapture::GetSupportedFormats() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return GetSupportedFormatsLocked();
}

int MFCapture::SetFormat(UINT32 width, UINT32 height, double fps,
                         const GUID* preferredSubtype) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!reader_) return -1;

    // Use lock-free variant — we already hold mutex_; calling the public
    // GetSupportedFormats() would try to re-acquire it, aborting the process.
    auto formats = GetSupportedFormatsLocked();

    // Find best matching native format
    int bestIdx = -1;
    double bestScore = -1e9;
    for (int i = 0; i < (int)formats.size(); i++) {
        const auto& f = formats[i];
        if (f.width != width || f.height != height)
            continue;
        double fpsVal = (f.fpsDenominator > 0) ?
            (double)f.fpsNumerator / f.fpsDenominator : 0;
        double score = 0;
        if (fps > 0)
            score -= std::abs(fpsVal - fps);
        else
            score += fpsVal; // prefer highest fps
        if (preferredSubtype && f.subtype == *preferredSubtype)
            score += 1000;
        if (score > bestScore) {
            bestScore = score;
            bestIdx = i;
        }
    }
    if (bestIdx < 0) return -2; // no matching format

    // Set native type
    IMFMediaType* nativeType = nullptr;
    HRESULT hr = reader_->GetNativeMediaType(
        (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM,
        formats[bestIdx].nativeIndex, &nativeType);
    if (FAILED(hr)) return (int)hr;

    hr = reader_->SetCurrentMediaType(
        (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, nativeType);
    SafeRelease(nativeType);
    if (FAILED(hr)) return (int)hr;

    width_ = width;
    height_ = height;
    fps_ = (formats[bestIdx].fpsDenominator > 0) ?
           (double)formats[bestIdx].fpsNumerator / formats[bestIdx].fpsDenominator : fps_;

    // Re-apply RGB output conversion
    return ConfigureDecoder();
}

MFFormat MFCapture::GetCurrentFormat() const {
    MFFormat fmt = {};
    fmt.width = width_;
    fmt.height = height_;
    fmt.fpsNumerator = (UINT32)(fps_ * 1000);
    fmt.fpsDenominator = 1000;
    fmt.subtype = subtype_;
    return fmt;
}

// ---------------------------------------------------------------------------
// Single-frame capture
// ---------------------------------------------------------------------------

int MFCapture::SnapImage(unsigned char* buf, size_t bufSize, DWORD timeoutMs) {
    std::lock_guard<std::mutex> lk(mutex_);
    return ReadOneSample(buf, bufSize, timeoutMs);
}

int MFCapture::ReadOneSample(unsigned char* buf, size_t bufSize, DWORD timeoutMs) {
    if (!reader_) return -1;

    // Flush to get a fresh frame
    HRESULT hr;
    DWORD streamIndex = 0, flags = 0;
    LONGLONG timestamp = 0;
    IMFSample* sample = nullptr;

    // Retry loop with timeout
    DWORD start = GetTickCount();
    while (true) {
        hr = reader_->ReadSample(
            (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM,
            0, &streamIndex, &flags, &timestamp, &sample);

        if (FAILED(hr)) return (int)hr;
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return -3;
        if (sample) break;

        if (GetTickCount() - start > timeoutMs) return -4; // timeout
        Sleep(1);
    }

    // Extract buffer
    IMFMediaBuffer* mediaBuf = nullptr;
    hr = sample->ConvertToContiguousBuffer(&mediaBuf);
    if (FAILED(hr)) {
        sample->Release();
        return (int)hr;
    }

    BYTE* rawData = nullptr;
    DWORD maxLen = 0, curLen = 0;
    hr = mediaBuf->Lock(&rawData, &maxLen, &curLen);
    if (SUCCEEDED(hr)) {
        // Handle ROI crop
        if (roiW_ > 0 && roiH_ > 0) {
            UINT32 srcStride = width_ * bytesPerPixel_;
            UINT32 dstStride = roiW_ * bytesPerPixel_;
            size_t needed = (size_t)dstStride * roiH_;
            if (bufSize >= needed) {
                // MF RGB is bottom-up, so flip the ROI calculation
                for (unsigned row = 0; row < roiH_; row++) {
                    unsigned srcRow = (height_ - 1 - (roiY_ + row));
                    const BYTE* srcLine = rawData + srcRow * srcStride + roiX_ * bytesPerPixel_;
                    // Write top-down into output buffer
                    unsigned dstRow = roiH_ - 1 - row;
                    memcpy(buf + dstRow * dstStride, srcLine, dstStride);
                }
            }
        } else {
            // Full frame — MF delivers bottom-up RGB, flip to top-down
            UINT32 stride = width_ * bytesPerPixel_;
            size_t needed = (size_t)stride * height_;
            if (bufSize >= needed && curLen >= needed) {
                for (unsigned row = 0; row < height_; row++) {
                    memcpy(buf + row * stride,
                           rawData + (height_ - 1 - row) * stride,
                           stride);
                }
            } else if (bufSize >= curLen) {
                memcpy(buf, rawData, curLen);
            }
        }
        mediaBuf->Unlock();
    }

    mediaBuf->Release();
    sample->Release();
    return 0;
}

// ---------------------------------------------------------------------------
// Continuous capture (sequence acquisition)
// ---------------------------------------------------------------------------

int MFCapture::StartContinuous(FrameCallback cb) {
    if (capturing_.load()) return -1;
    frameCallback_ = cb;
    capturing_.store(true);

    captureThread_ = CreateThread(nullptr, 0, CaptureThreadProc, this, 0, nullptr);
    if (!captureThread_) {
        capturing_.store(false);
        return -2;
    }
    return 0;
}

void MFCapture::StopContinuous() {
    capturing_.store(false);
    if (captureThread_) {
        WaitForSingleObject(captureThread_, 5000);
        CloseHandle(captureThread_);
        captureThread_ = nullptr;
    }
}

bool MFCapture::IsCapturingContinuous() const {
    return capturing_.load();
}

DWORD WINAPI MFCapture::CaptureThreadProc(LPVOID param) {
    MFCapture* self = (MFCapture*)param;

    while (self->capturing_.load()) {
        IMFSample* sample = nullptr;
        DWORD streamIndex = 0, flags = 0;
        LONGLONG timestamp = 0;

        HRESULT hr;
        {
            std::lock_guard<std::mutex> lk(self->mutex_);
            if (!self->reader_) break;
            hr = self->reader_->ReadSample(
                (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                0, &streamIndex, &flags, &timestamp, &sample);
        }

        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM))
            break;
        if (!sample) continue;

        IMFMediaBuffer* mediaBuf = nullptr;
        hr = sample->ConvertToContiguousBuffer(&mediaBuf);
        if (SUCCEEDED(hr)) {
            BYTE* rawData = nullptr;
            DWORD maxLen = 0, curLen = 0;
            hr = mediaBuf->Lock(&rawData, &maxLen, &curLen);
            if (SUCCEEDED(hr) && self->frameCallback_) {
                // Deliver frame via callback
                // For continuous capture, deliver the raw buffer directly
                // to minimize copies. The adapter will handle any flipping.
                self->frameCallback_(
                    rawData, curLen,
                    self->width_, self->height_, self->bytesPerPixel_);
                mediaBuf->Unlock();
            }
            mediaBuf->Release();
        }
        sample->Release();
    }

    return 0;
}

// ---------------------------------------------------------------------------
// UVC Controls
// ---------------------------------------------------------------------------

static const struct {
    long        property;
    const char* name;
    bool        isCamera;
} kUVCProperties[] = {
    // VideoProcAmp properties
    { VideoProcAmp_Brightness,           "Brightness",           false },
    { VideoProcAmp_Contrast,             "Contrast",             false },
    { VideoProcAmp_Hue,                  "Hue",                  false },
    { VideoProcAmp_Saturation,           "Saturation",           false },
    { VideoProcAmp_Sharpness,            "Sharpness",            false },
    { VideoProcAmp_Gamma,                "Gamma",                false },
    { VideoProcAmp_ColorEnable,          "ColorEnable",          false },
    { VideoProcAmp_WhiteBalance,         "WhiteBalance",         false },
    { VideoProcAmp_BacklightCompensation,"BacklightCompensation",false },
    { VideoProcAmp_Gain,                 "Gain",                 false },
    // CameraControl properties
    { CameraControl_Pan,                "Pan",                   true  },
    { CameraControl_Tilt,               "Tilt",                  true  },
    { CameraControl_Roll,               "Roll",                  true  },
    { CameraControl_Zoom,               "Zoom",                  true  },
    { CameraControl_Exposure,           "Exposure",              true  },
    { CameraControl_Iris,               "Iris",                  true  },
    { CameraControl_Focus,              "Focus",                 true  },
};

std::vector<UVCControl> MFCapture::EnumerateControls() {
    std::vector<UVCControl> result;
    std::lock_guard<std::mutex> lk(mutex_);

    for (const auto& prop : kUVCProperties) {
        UVCControl ctrl = {};
        ctrl.name = prop.name;
        ctrl.isCamera = prop.isCamera;
        ctrl.property = prop.property;

        HRESULT hr;
        if (prop.isCamera && camControl_) {
            hr = camControl_->GetRange(prop.property,
                &ctrl.min, &ctrl.max, &ctrl.step,
                &ctrl.defaultVal, &ctrl.capsFlags);
        } else if (!prop.isCamera && procAmp_) {
            hr = procAmp_->GetRange(prop.property,
                &ctrl.min, &ctrl.max, &ctrl.step,
                &ctrl.defaultVal, &ctrl.capsFlags);
        } else {
            continue;
        }
        if (SUCCEEDED(hr)) {
            result.push_back(ctrl);
        }
    }
    return result;
}

int MFCapture::GetControlValue(const UVCControl& ctrl, long& value, long& flags) {
    std::lock_guard<std::mutex> lk(mutex_);
    HRESULT hr;
    if (ctrl.isCamera && camControl_) {
        hr = camControl_->Get(ctrl.property, &value, &flags);
    } else if (!ctrl.isCamera && procAmp_) {
        hr = procAmp_->Get(ctrl.property, &value, &flags);
    } else {
        return -1;
    }
    return SUCCEEDED(hr) ? 0 : (int)hr;
}

int MFCapture::SetControlValue(const UVCControl& ctrl, long value, long flags) {
    std::lock_guard<std::mutex> lk(mutex_);
    HRESULT hr;
    if (ctrl.isCamera && camControl_) {
        hr = camControl_->Set(ctrl.property, value, flags);
    } else if (!ctrl.isCamera && procAmp_) {
        hr = procAmp_->Set(ctrl.property, value, flags);
    } else {
        return -1;
    }
    return SUCCEEDED(hr) ? 0 : (int)hr;
}

// ---------------------------------------------------------------------------
// Extension Unit (XU) / KsProperty Controls
// Intel IPU6 ISP and other MIPI cameras expose additional controls via
// IKsControl using vendor-defined property set GUIDs.
// ---------------------------------------------------------------------------

// Well-known Intel IPU6 ISP property set GUIDs
// {0F3F95DC-2632-4C4E-92C9-A04782F43BC8}  — Intel Camera ISP Controls
static const GUID PROPSETID_INTEL_IPU_ISP = {
    0x0F3F95DC, 0x2632, 0x4C4E,
    {0x92, 0xC9, 0xA0, 0x47, 0x82, 0xF4, 0x3B, 0xC8}
};
// {2C17E7EC-3B30-4F9E-879B-D1B9D17B9DF6}  — Intel Camera Sensor Controls
static const GUID PROPSETID_INTEL_IPU_SENSOR = {
    0x2C17E7EC, 0x3B30, 0x4F9E,
    {0x87, 0x9B, 0xD1, 0xB9, 0xD1, 0x7B, 0x9D, 0xF6}
};
// {1F5B2961-E5CE-4E43-8B4F-3B3E3A4B3E01}  — Intel Camera 3A Controls
static const GUID PROPSETID_INTEL_IPU_3A = {
    0x1F5B2961, 0xE5CE, 0x4E43,
    {0x8B, 0x4F, 0x3B, 0x3E, 0x3A, 0x4B, 0x3E, 0x01}
};

// Standard UVC Extension Unit GUIDs that may also be present
// {A29E7641-DE04-47E3-8B2B-F4341AFF003B}  — common XU GUID used by many vendors
static const GUID PROPSETID_VIDCAP_EXTENSION_UNIT = {
    0xA29E7641, 0xDE04, 0x47E3,
    {0x8B, 0x2B, 0xF4, 0x34, 0x1A, 0xFF, 0x00, 0x3B}
};

struct XUPropertyDef {
    GUID         propertySet;
    ULONG        propertyId;
    const char*  name;
    long         defaultVal;
    long         min;
    long         max;
    long         step;
};

// Known Intel IPU6 ISP properties to probe
static const XUPropertyDef kIPUProperties[] = {
    // ISP image processing controls
    { PROPSETID_INTEL_IPU_ISP, 0, "ISP_NoiseReduction",      50, 0, 100, 1 },
    { PROPSETID_INTEL_IPU_ISP, 1, "ISP_EdgeEnhancement",     50, 0, 100, 1 },
    { PROPSETID_INTEL_IPU_ISP, 2, "ISP_DigitalGain",        100, 0, 400, 1 },
    { PROPSETID_INTEL_IPU_ISP, 3, "ISP_Denoise3D",           50, 0, 100, 1 },
    { PROPSETID_INTEL_IPU_ISP, 4, "ISP_HDR_Mode",             0, 0,   3, 1 },
    { PROPSETID_INTEL_IPU_ISP, 5, "ISP_ToneMapping",         50, 0, 100, 1 },
    { PROPSETID_INTEL_IPU_ISP, 6, "ISP_ColorCorrection",     50, 0, 100, 1 },
    { PROPSETID_INTEL_IPU_ISP, 7, "ISP_LensShadingCorrect",   1, 0,   1, 1 },
    { PROPSETID_INTEL_IPU_ISP, 8, "ISP_DefectPixelCorrect",   1, 0,   1, 1 },
    // Sensor controls
    { PROPSETID_INTEL_IPU_SENSOR, 0, "Sensor_AnalogGain",   100, 0, 800, 1 },
    { PROPSETID_INTEL_IPU_SENSOR, 1, "Sensor_DigitalGain",  100, 0, 1600, 1 },
    { PROPSETID_INTEL_IPU_SENSOR, 2, "Sensor_IntegrationTime", 33, 1, 500, 1 },
    { PROPSETID_INTEL_IPU_SENSOR, 3, "Sensor_TestPattern",    0, 0,   5, 1 },
    // 3A (auto-exposure, auto-white-balance, auto-focus) controls
    { PROPSETID_INTEL_IPU_3A, 0, "AE_Mode",                   1, 0,   3, 1 },
    { PROPSETID_INTEL_IPU_3A, 1, "AE_TargetBrightness",     128, 0, 255, 1 },
    { PROPSETID_INTEL_IPU_3A, 2, "AE_AntiBandingMode",        2, 0,   3, 1 },
    { PROPSETID_INTEL_IPU_3A, 3, "AWB_Mode",                  1, 0,   5, 1 },
    { PROPSETID_INTEL_IPU_3A, 4, "AWB_ColorTemperature",   5500, 2000, 10000, 100 },
    { PROPSETID_INTEL_IPU_3A, 5, "AF_Mode",                   1, 0,   3, 1 },
    { PROPSETID_INTEL_IPU_3A, 6, "AF_Position",             128, 0, 255, 1 },
    // Common extension unit controls
    { PROPSETID_VIDCAP_EXTENSION_UNIT, 1, "XU_PowerLineFreq",  2, 0,   3, 1 },
    { PROPSETID_VIDCAP_EXTENSION_UNIT, 2, "XU_FaceDetection",  0, 0,   1, 1 },
    { PROPSETID_VIDCAP_EXTENSION_UNIT, 3, "XU_PrivacyMode",    0, 0,   1, 1 },
    { PROPSETID_VIDCAP_EXTENSION_UNIT, 4, "XU_DigitalZoom",  100, 100, 500, 1 },
};

std::vector<XUControl> MFCapture::EnumerateExtensionControls() {
    std::vector<XUControl> result;
    std::lock_guard<std::mutex> lk(mutex_);
    if (!ksControl_) return result;

    for (const auto& prop : kIPUProperties) {
        // Probe each known property by attempting a GET
        KSP_NODE ksProp = {};
        ksProp.Property.Set   = prop.propertySet;
        ksProp.Property.Id    = prop.propertyId;
        ksProp.Property.Flags = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_TOPOLOGY;
        ksProp.NodeId         = 0; // try node 0

        long value = 0;
        ULONG bytesReturned = 0;
        HRESULT hr = ksControl_->KsProperty(
            &ksProp.Property,
            sizeof(ksProp),
            &value,
            sizeof(value),
            &bytesReturned);

        if (SUCCEEDED(hr) || hr == HRESULT_FROM_WIN32(ERROR_MORE_DATA)) {
            XUControl ctrl = {};
            ctrl.name        = prop.name;
            ctrl.propertySet = prop.propertySet;
            ctrl.propertyId  = prop.propertyId;
            ctrl.min         = prop.min;
            ctrl.max         = prop.max;
            ctrl.step        = prop.step;
            ctrl.defaultVal  = prop.defaultVal;
            ctrl.currentVal  = (SUCCEEDED(hr)) ? value : prop.defaultVal;
            ctrl.size        = sizeof(long);
            ctrl.readOnly    = false;
            result.push_back(ctrl);
        }
        // If hr fails (E_PROP_ID_UNSUPPORTED etc.), skip this property
    }

    // Also try to enumerate via IKsTopologyInfo for any XU nodes we missed
    IKsTopologyInfo* topoInfo = nullptr;
    if (SUCCEEDED(source_->QueryInterface(IID_PPV_ARGS(&topoInfo)))) {
        DWORD numNodes = 0;
        if (SUCCEEDED(topoInfo->get_NumNodes(&numNodes))) {
            for (DWORD node = 0; node < numNodes; node++) {
                GUID nodeType = {};
                if (FAILED(topoInfo->get_NodeType(node, &nodeType)))
                    continue;
                // Check if this node is an extension unit
                // KSNODETYPE_DEV_SPECIFIC = {941C7AC0-C559-11D0-8A2B-00A0C9255AC1}
                static const GUID KSNODETYPE_DEV_SPECIFIC = {
                    0x941C7AC0, 0xC559, 0x11D0,
                    {0x8A, 0x2B, 0x00, 0xA0, 0xC9, 0x25, 0x5A, 0xC1}
                };
                if (nodeType != KSNODETYPE_DEV_SPECIFIC)
                    continue;

                // Probe properties 0..15 on this node for additional XU controls
                for (ULONG propId = 0; propId < 16; propId++) {
                    // Skip if we already have this property from the known list
                    bool alreadyFound = false;
                    for (const auto& existing : result) {
                        if (existing.propertyId == propId)
                            alreadyFound = true;
                    }
                    if (alreadyFound) continue;

                    KSP_NODE ksProp = {};
                    ksProp.Property.Set   = nodeType;
                    ksProp.Property.Id    = propId;
                    ksProp.Property.Flags = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_TOPOLOGY;
                    ksProp.NodeId         = node;

                    long value = 0;
                    ULONG bytesReturned = 0;
                    HRESULT hr = ksControl_->KsProperty(
                        &ksProp.Property,
                        sizeof(ksProp),
                        &value,
                        sizeof(value),
                        &bytesReturned);

                    if (SUCCEEDED(hr)) {
                        XUControl ctrl = {};
                        ctrl.name        = "XU_Node" + std::to_string(node) +
                                           "_Prop" + std::to_string(propId);
                        ctrl.propertySet = nodeType;
                        ctrl.propertyId  = propId;
                        ctrl.min         = 0;
                        ctrl.max         = 255;
                        ctrl.step        = 1;
                        ctrl.defaultVal  = value;
                        ctrl.currentVal  = value;
                        ctrl.size        = sizeof(long);
                        ctrl.readOnly    = false;
                        result.push_back(ctrl);
                    }
                }
            }
        }
        topoInfo->Release();
    }

    return result;
}

int MFCapture::GetXUControlValue(const XUControl& ctrl, long& value) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!ksControl_) return -1;

    KSP_NODE ksProp = {};
    ksProp.Property.Set   = ctrl.propertySet;
    ksProp.Property.Id    = ctrl.propertyId;
    ksProp.Property.Flags = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_TOPOLOGY;
    ksProp.NodeId         = 0;

    ULONG bytesReturned = 0;
    HRESULT hr = ksControl_->KsProperty(
        &ksProp.Property, sizeof(ksProp),
        &value, sizeof(value), &bytesReturned);

    return SUCCEEDED(hr) ? 0 : (int)hr;
}

int MFCapture::SetXUControlValue(const XUControl& ctrl, long value) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!ksControl_ || ctrl.readOnly) return -1;

    KSP_NODE ksProp = {};
    ksProp.Property.Set   = ctrl.propertySet;
    ksProp.Property.Id    = ctrl.propertyId;
    ksProp.Property.Flags = KSPROPERTY_TYPE_SET | KSPROPERTY_TYPE_TOPOLOGY;
    ksProp.NodeId         = 0;

    ULONG bytesReturned = 0;
    HRESULT hr = ksControl_->KsProperty(
        &ksProp.Property, sizeof(ksProp),
        &value, sizeof(value), &bytesReturned);

    return SUCCEEDED(hr) ? 0 : (int)hr;
}

bool MFCapture::HasExtensionUnits() const {
    return ksControl_ != nullptr;
}

// ---------------------------------------------------------------------------
// Exposure helpers
// ---------------------------------------------------------------------------

int MFCapture::SetExposure(double ms) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!camControl_) return -1;

    // DirectShow CameraControl_Exposure uses log2(seconds)
    // ms -> seconds -> log2
    double seconds = ms / 1000.0;
    if (seconds <= 0) seconds = 1e-6;
    long log2val = (long)std::round(std::log2(seconds));

    HRESULT hr = camControl_->Set(CameraControl_Exposure, log2val,
                                  CameraControl_Flags_Manual);
    if (SUCCEEDED(hr)) {
        exposureMs_ = ms;
    }
    return SUCCEEDED(hr) ? 0 : (int)hr;
}

double MFCapture::GetExposure() const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!camControl_) return exposureMs_;

    long val = 0, flags = 0;
    HRESULT hr = camControl_->Get(CameraControl_Exposure, &val, &flags);
    if (SUCCEEDED(hr)) {
        exposureMs_ = std::pow(2.0, (double)val) * 1000.0;
    }
    return exposureMs_;
}

// ---------------------------------------------------------------------------
// ROI (software crop — most UVC cameras don't support hardware ROI)
// ---------------------------------------------------------------------------

int MFCapture::SetROI(unsigned x, unsigned y, unsigned w, unsigned h) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (x + w > width_ || y + h > height_) return -1;
    roiX_ = x; roiY_ = y; roiW_ = w; roiH_ = h;
    return 0;
}

int MFCapture::GetROI(unsigned& x, unsigned& y, unsigned& w, unsigned& h) const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (roiW_ == 0 && roiH_ == 0) {
        x = y = 0; w = width_; h = height_;
    } else {
        x = roiX_; y = roiY_; w = roiW_; h = roiH_;
    }
    return 0;
}

void MFCapture::ClearROI() {
    std::lock_guard<std::mutex> lk(mutex_);
    roiX_ = roiY_ = roiW_ = roiH_ = 0;
}

bool MFCapture::HasHardwareROI() const {
    return false; // standard UVC cameras don't support hardware ROI
}

double MFCapture::GetFrameRate() const {
    return fps_;
}
