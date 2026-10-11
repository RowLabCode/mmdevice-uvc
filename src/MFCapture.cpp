// MFCapture.cpp — Media Foundation UVC camera capture implementation
#include "MFCapture.h"

#include <algorithm>
#include <cwctype>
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

static HRESULT GetDefaultStride(IMFMediaType* type, LONG* stride) {
    if (!type || !stride)
        return E_POINTER;

    LONG value = 0;
    HRESULT hr = type->GetUINT32(
        MF_MT_DEFAULT_STRIDE, reinterpret_cast<UINT32*>(&value));
    if (FAILED(hr)) {
        GUID subtype = GUID_NULL;
        UINT32 width = 0;
        UINT32 height = 0;
        hr = type->GetGUID(MF_MT_SUBTYPE, &subtype);
        if (SUCCEEDED(hr))
            hr = MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &width, &height);
        if (SUCCEEDED(hr))
            hr = MFGetStrideForBitmapInfoHeader(subtype.Data1, width, &value);
        if (SUCCEEDED(hr))
            type->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(value));
    }

    if (SUCCEEDED(hr))
        *stride = value;
    return hr;
}

static HRESULT CopyMediaBufferToPacked(
    IMFMediaBuffer* mediaBuf,
    BYTE* dest,
    size_t destSize,
    UINT32 frameWidth,
    UINT32 frameHeight,
    UINT32 bytesPerPixel,
    LONG defaultStride,
    bool linearRgbDib,
    int* observedPath,
    LONG* observedPitch,
    UINT32 roiX = 0,
    UINT32 roiY = 0,
    UINT32 roiWidth = 0,
    UINT32 roiHeight = 0)
{
    if (!mediaBuf || !dest)
        return E_POINTER;

    const UINT32 outWidth = roiWidth ? roiWidth : frameWidth;
    const UINT32 outHeight = roiHeight ? roiHeight : frameHeight;
    const UINT32 dstStride = outWidth * bytesPerPixel;
    if (destSize < static_cast<size_t>(dstStride) * outHeight)
        return MF_E_BUFFERTOOSMALL;

    IMF2DBuffer* buffer2D = nullptr;
    if (SUCCEEDED(mediaBuf->QueryInterface(IID_PPV_ARGS(&buffer2D)))) {
        BYTE* scanline0 = nullptr;
        LONG pitch = 0;
        HRESULT hr = buffer2D->Lock2D(&scanline0, &pitch);
        if (SUCCEEDED(hr)) {
            if (observedPath) *observedPath = 1;
            if (observedPitch) *observedPitch = pitch;
            static std::atomic<bool> loggedPitch{false};
            if (!loggedPitch.exchange(true)) {
                fprintf(stderr, "MFCapture: Lock2D pitch=%ld (%s)\n",
                        pitch, pitch < 0 ? "bottom-up" : "top-down");
            }
            for (UINT32 row = 0; row < outHeight; ++row) {
                const UINT32 imageRow = roiY + row;
                const BYTE* srcLine =
                    scanline0 + static_cast<ptrdiff_t>(imageRow) * pitch
                    + static_cast<size_t>(roiX) * bytesPerPixel;
                memcpy(dest + static_cast<size_t>(row) * dstStride,
                       srcLine, dstStride);
            }
            buffer2D->Unlock2D();
        }
        buffer2D->Release();
        if (SUCCEEDED(hr))
            return hr;
    }

    BYTE* rawData = nullptr;
    DWORD maxLen = 0;
    DWORD curLen = 0;
    HRESULT hr = mediaBuf->Lock(&rawData, &maxLen, &curLen);
    if (FAILED(hr))
        return hr;

    const LONG signedStride = defaultStride != 0
        ? defaultStride
        : static_cast<LONG>(frameWidth * bytesPerPixel);
    const size_t srcStride = static_cast<size_t>(std::abs(signedStride));
    const bool bottomUp = linearRgbDib || signedStride < 0;
    if (observedPath) *observedPath = linearRgbDib ? 2 : 3;
    if (observedPitch) {
        *observedPitch = bottomUp
            ? -static_cast<LONG>(srcStride)
            : static_cast<LONG>(srcStride);
    }
    for (UINT32 row = 0; row < outHeight; ++row) {
        const UINT32 imageRow = roiY + row;
        const UINT32 memoryRow = bottomUp
            ? (frameHeight - 1 - imageRow)
            : imageRow;
        const BYTE* srcLine =
            rawData + static_cast<size_t>(memoryRow) * srcStride
            + static_cast<size_t>(roiX) * bytesPerPixel;
        memcpy(dest + static_cast<size_t>(row) * dstStride,
               srcLine, dstStride);
    }
    mediaBuf->Unlock();
    return S_OK;
}

static std::wstring ExtractUsbHardwareId(const std::wstring& symbolicLink) {
    std::wstring lower = symbolicLink;
    std::transform(lower.begin(), lower.end(), lower.begin(), towlower);

    size_t vidPos = lower.find(L"vid_");
    size_t pidPos = lower.find(L"pid_");
    if (vidPos == std::wstring::npos || pidPos == std::wstring::npos)
        return symbolicLink;

    size_t vidEnd = lower.find(L"&", vidPos);
    size_t pidEnd = lower.find(L"&", pidPos);
    if (vidEnd == std::wstring::npos) vidEnd = lower.size();
    if (pidEnd == std::wstring::npos) pidEnd = lower.size();

    std::wstring vid = symbolicLink.substr(vidPos, vidEnd - vidPos);
    std::wstring pid = symbolicLink.substr(pidPos, pidEnd - pidPos);
    return vid + L"&" + pid;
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

std::wstring MFCapture::GetDeviceId() const {
    return deviceId_;
}

std::string MFCapture::GetBackendName() const {
    return "MediaFoundation";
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
            if (link) {
                info.symbolicLink = link;
                info.deviceId = ExtractUsbHardwareId(link);
                CoTaskMemFree(link);
            }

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
    deviceId_ = ExtractUsbHardwareId(symLink);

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

    deviceId_ = ExtractUsbHardwareId(symbolicLink);
    source_->QueryInterface(IID_PPV_ARGS(&procAmp_));
    source_->QueryInterface(IID_PPV_ARGS(&camControl_));

    // Try to get IKsControl for extension unit / KsProperty access
    source_->QueryInterface(IID_PPV_ARGS(&ksControl_));

    return CreateSourceReader();
}

int MFCapture::CreateSourceReader() {
    IMFAttributes* readerAttr = nullptr;
    HRESULT hr = MFCreateAttributes(&readerAttr, 4);
    if (SUCCEEDED(hr)) {
        // Enable hardware transforms (GPU decode if available)
        readerAttr->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
        // Low-latency mode
        readerAttr->SetUINT32(MF_LOW_LATENCY, TRUE);
        // Allow the Source Reader to insert video processing transforms
        // (colour converters, resizers) so that requesting RGB24/RGB32 output
        // works even when the camera delivers YUY2, NV12, or MJPEG natively.
        // Without this, SetCurrentMediaType(RGB24) fails and we fall through
        // to the native (mono/YUV) passthrough path.
        readerAttr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    }

    hr = MFCreateSourceReaderFromMediaSource(source_, readerAttr, &reader_);
    SafeRelease(readerAttr);
    if (FAILED(hr)) return (int)hr;

    // Cache all supported native formats NOW, before ConfigureDecoder() calls
    // SetCurrentMediaType().  On many webcam drivers SetCurrentMediaType resets
    // the native-type enumeration, so GetNativeMediaType(i) for i > 0 fails
    // afterwards, making the resolution list appear empty.
    cachedFormats_ = GetSupportedFormatsLocked();

    return ConfigureDecoder();
}

int MFCapture::ConfigureDecoder() {
    if (!reader_) return -1;
    UINT32 nativeRotation = 0;

    // --- Step 1: Obtain base native type (for dimensions and as output-type template) ---
    //
    // Per MSDN guidance, the reliable way to insert a Source Reader decoder
    // (e.g. MJPEG → RGB24) is to:
    //   1. Get the native media type to read its frame-size / frame-rate.
    //   2. Clone it, then override only MF_MT_SUBTYPE with the desired RGB format.
    //   3. Call SetCurrentMediaType with the cloned type.
    //
    // This gives MF all the attributes it needs (frame size, frame rate, aspect
    // ratio) without hard-coding specific values that may differ from what the
    // decoder actually produces (e.g. MJPEG with 16-pixel height alignment).
    //
    // For the initial open (width_==0) we read native type index 0.
    // For SetFormat calls (width_ already set by caller) GetCurrentMediaType
    // returns the native type that SetFormat just configured.

    IMFMediaType* baseType = nullptr;

    if (width_ == 0 || height_ == 0) {
        // Initial open — read default (index 0) native type
        HRESULT hr0 = reader_->GetNativeMediaType(
            (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &baseType);
        if (FAILED(hr0)) return (int)hr0;

        MFGetAttributeSize(baseType, MF_MT_FRAME_SIZE, &width_, &height_);
        UINT32 num = 0, den = 1;
        MFGetAttributeRatio(baseType, MF_MT_FRAME_RATE, &num, &den);
        fps_ = (den > 0) ? (double)num / den : 30.0;
    } else {
        // SetFormat path — native input type was already set by SetFormat;
        // GetCurrentMediaType reflects that choice.
        reader_->GetCurrentMediaType(
            (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &baseType);
    }
    if (baseType)
        baseType->GetUINT32(MF_MT_VIDEO_ROTATION, &nativeRotation);
    nativeRotation_ = nativeRotation;

    // --- Step 2: Build output-type descriptor ---
    // Use a *minimal* type (major type + subtype only).  IMFSourceReader::
    // SetCurrentMediaType uses IMFMediaType::IsEqual to find a matching decoder
    // output, and any extra attributes we copy from the native (compressed) type
    // (frame size, frame rate, PAR) can cause false mismatches when the MJPEG
    // decoder pads frame dimensions to 16-pixel boundaries.  Partial types
    // with just major type + subtype are explicitly supported per MSDN.
    // Actual dimensions are read back from GetCurrentMediaType below.
    SafeRelease(baseType);   // no longer needed for output type construction

    IMFMediaType* outType = nullptr;
    HRESULT hr = MFCreateMediaType(&outType);
    if (FAILED(hr)) return (int)hr;

    outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB24);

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
            LONG stride = 0;
            GetDefaultStride(curType, &stride);
            bytesPerPixel_ = (stride != 0 && width_ > 0)
                ? static_cast<UINT32>(std::abs(stride)) / width_
                : 2;
            bitDepth_ = 8;
            components_ = bytesPerPixel_;
            SafeRelease(curType);
        }
        hr = S_OK; // accept whatever format we got
    }

    SafeRelease(outType);

    // Read back the actual negotiated output type to get accurate frame
    // dimensions (decoder may adjust for stride alignment) and signed stride.
    mfStride_ = 0;
    outputRotation_ = 0;
    hasOutputRotation_ = false;
    observedBufferPath_.store(0);
    observedPitch_.store(0);
    {
        IMFMediaType* actualType = nullptr;
        if (SUCCEEDED(reader_->GetCurrentMediaType(
                (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &actualType)) && actualType) {
            UINT32 outW = 0, outH = 0;
            if (SUCCEEDED(MFGetAttributeSize(actualType, MF_MT_FRAME_SIZE, &outW, &outH))
                    && outW > 0 && outH > 0) {
                width_  = outW;
                height_ = outH;
            }
            actualType->GetGUID(MF_MT_SUBTYPE, &subtype_);
            if (FAILED(GetDefaultStride(actualType, &mfStride_)))
                mfStride_ = static_cast<LONG>(width_ * bytesPerPixel_);
            UINT32 outputRotation = 0;
            hasOutputRotation_ = SUCCEEDED(
                actualType->GetUINT32(MF_MT_VIDEO_ROTATION, &outputRotation));
            outputRotation_ = outputRotation;
            fprintf(
                stderr,
                "MFCapture: negotiated %ux%u subtype=%08lx stride=%ld (%s), "
                "rotation native=%u output=%u\n",
                width_,
                height_,
                static_cast<unsigned long>(subtype_.Data1),
                mfStride_,
                mfStride_ < 0 ? "bottom-up" : "top-down",
                nativeRotation,
                outputRotation);
            SafeRelease(actualType);
        }
    }

    // Cache initial exposure value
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
    deviceId_.clear();
    observedBufferPath_.store(0);
    observedPitch_.store(0);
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
    // Return the pre-cached list (populated before SetCurrentMediaType was
    // called in ConfigureDecoder, which can destroy native-type enumeration
    // on some webcam drivers).
    if (!cachedFormats_.empty())
        return cachedFormats_;
    // Fallback: enumerate live if cache is empty (e.g. called before Open).
    return GetSupportedFormatsLocked();
}

int MFCapture::SetFormat(UINT32 width, UINT32 height, double fps,
                         const GUID* preferredSubtype) {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!reader_) return -1;

    // Use the pre-cached format list — avoid calling GetSupportedFormatsLocked()
    // here because on some drivers the native-type enumeration is corrupted after
    // the first SetCurrentMediaType call in ConfigureDecoder.
    auto formats = cachedFormats_.empty() ? GetSupportedFormatsLocked() : cachedFormats_;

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

    // Re-configure the decoder to get the correct stride/flip direction and
    // bytes-per-pixel for the new resolution.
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

    int observedPath = 0;
    LONG observedPitch = 0;
    const bool linearRgbDib =
        subtype_ == MFVideoFormat_RGB24 || subtype_ == MFVideoFormat_RGB32;
    hr = CopyMediaBufferToPacked(
        mediaBuf,
        buf,
        bufSize,
        width_,
        height_,
        bytesPerPixel_,
        mfStride_,
        linearRgbDib,
        &observedPath,
        &observedPitch,
        roiX_,
        roiY_,
        roiW_,
        roiH_);
    if (SUCCEEDED(hr)) {
        observedBufferPath_.store(observedPath);
        observedPitch_.store(observedPitch);
    }
    mediaBuf->Release();
    sample->Release();
    return SUCCEEDED(hr) ? 0 : static_cast<int>(hr);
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
    // Flush the source reader to unblock any ReadSample that is currently
    // waiting for a frame from the camera.  Without this, StopContinuous can
    // stall for up to one full frame period (= exposure time) before the
    // capture thread notices that capturing_ is false.
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (reader_)
            reader_->Flush((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM);
    }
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
        // Grab a safe reference to reader_ under the lock, then release the
        // lock before the blocking ReadSample call.  Holding the mutex across
        // ReadSample would deadlock any concurrent SetExposure / GetExposure
        // call (which also needs the mutex) for the full frame-wait period.
        IMFSourceReader* reader = nullptr;
        {
            std::lock_guard<std::mutex> lk(self->mutex_);
            if (!self->reader_) break;
            reader = self->reader_;
            reader->AddRef();
        }

        IMFSample* sample = nullptr;
        DWORD streamIndex = 0, flags = 0;
        LONGLONG timestamp = 0;
        HRESULT hr = reader->ReadSample(
            (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM,
            0, &streamIndex, &flags, &timestamp, &sample);
        reader->Release();

        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM))
            break;
        // After Flush() the source reader returns a null sample; the capturing_
        // flag will have been cleared by StopContinuous() so the loop exits.
        if (!sample) continue;

        IMFMediaBuffer* mediaBuf = nullptr;
        hr = sample->ConvertToContiguousBuffer(&mediaBuf);
        if (SUCCEEDED(hr)) {
            if (self->frameCallback_) {
                const UINT32 w = self->width_;
                const UINT32 h = self->height_;
                const UINT32 bpp = self->bytesPerPixel_;
                const size_t needed =
                    static_cast<size_t>(w) * h * bpp;
                std::vector<BYTE> tmp(needed);
                int observedPath = 0;
                LONG observedPitch = 0;
                const bool linearRgbDib =
                    self->subtype_ == MFVideoFormat_RGB24 ||
                    self->subtype_ == MFVideoFormat_RGB32;
                hr = CopyMediaBufferToPacked(
                    mediaBuf,
                    tmp.data(),
                    tmp.size(),
                    w,
                    h,
                    bpp,
                    self->mfStride_,
                    linearRgbDib,
                    &observedPath,
                    &observedPitch);
                if (SUCCEEDED(hr)) {
                    self->observedBufferPath_.store(observedPath);
                    self->observedPitch_.store(observedPitch);
                    self->frameCallback_(tmp.data(), needed, w, h, bpp);
                }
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
            // A control is writable only when the driver advertises manual-mode
            // support.  If only auto is available, manual Set() calls succeed
            // at the COM layer but the hardware ignores them — mark read-only
            // so the UI disables the widget rather than silently doing nothing.
            const long kManualFlag = ctrl.isCamera
                ? CameraControl_Flags_Manual      // 0x0002
                : VideoProcAmp_Flags_Manual;       // 0x0002
            ctrl.readOnly = !(ctrl.capsFlags & kManualFlag);
            result.push_back(ctrl);
        }
    }
    return result;
}

int MFCapture::GetControlValue(const UVCControl& ctrl, long& value, long& flags) {
    // Snapshot interface pointers under the lock, then call Get() without holding
    // it.  camControl_/procAmp_ are only Released inside ReleaseAll() which runs
    // after the capture thread has been joined, so the pointer remains valid here.
    IAMCameraControl*  cc  = nullptr;
    IAMVideoProcAmp*   vpa = nullptr;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        cc  = camControl_;
        vpa = procAmp_;
        if (cc)  cc->AddRef();
        if (vpa) vpa->AddRef();
    }
    HRESULT hr;
    if (ctrl.isCamera && cc) {
        hr = cc->Get(ctrl.property, &value, &flags);
        cc->Release();
        if (vpa) vpa->Release();
    } else if (!ctrl.isCamera && vpa) {
        hr = vpa->Get(ctrl.property, &value, &flags);
        if (cc) cc->Release();
        vpa->Release();
    } else {
        if (cc)  cc->Release();
        if (vpa) vpa->Release();
        return -1;
    }
    return SUCCEEDED(hr) ? 0 : (int)hr;
}

int MFCapture::SetControlValue(const UVCControl& ctrl, long value, long flags) {
    // Same snapshot pattern as GetControlValue — avoids holding mutex_ across
    // a potentially slow IAMCameraControl/IAMVideoProcAmp::Set call.
    IAMCameraControl*  cc  = nullptr;
    IAMVideoProcAmp*   vpa = nullptr;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        cc  = camControl_;
        vpa = procAmp_;
        if (cc)  cc->AddRef();
        if (vpa) vpa->AddRef();
    }
    HRESULT hr;
    if (ctrl.isCamera && cc) {
        hr = cc->Set(ctrl.property, value, flags);
        cc->Release();
        if (vpa) vpa->Release();
    } else if (!ctrl.isCamera && vpa) {
        hr = vpa->Set(ctrl.property, value, flags);
        if (cc) cc->Release();
        vpa->Release();
    } else {
        if (cc)  cc->Release();
        if (vpa) vpa->Release();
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
    // Snapshot camControl_ under the lock, then call Set() WITHOUT holding it.
    // Some camera drivers block inside camControl_->Set() while the hardware
    // applies the new exposure (up to one full frame period at long exposures).
    // Holding mutex_ across that call would starve the capture thread's brief
    // AddRef section and could cause an apparent deadlock / UI hang.
    IAMCameraControl* ctrl = nullptr;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        ctrl = camControl_;
        if (ctrl) ctrl->AddRef();
    }
    if (!ctrl) return -1;

    double seconds = ms / 1000.0;
    if (seconds <= 0) seconds = 1e-6;
    long log2val = (long)std::round(std::log2(seconds));

    HRESULT hr = ctrl->Set(CameraControl_Exposure, log2val, CameraControl_Flags_Manual);
    ctrl->Release();
    if (SUCCEEDED(hr)) exposureMs_ = ms;
    return SUCCEEDED(hr) ? 0 : (int)hr;
}

bool MFCapture::SupportsManualExposure() const {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!camControl_) return false;
    long minV, maxV, step, def, caps;
    HRESULT hr = camControl_->GetRange(CameraControl_Exposure,
                                       &minV, &maxV, &step, &def, &caps);
    return SUCCEEDED(hr) && (caps & CameraControl_Flags_Manual);
}

double MFCapture::GetExposure() const {
    IAMCameraControl* ctrl = nullptr;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        ctrl = camControl_;
        if (ctrl) ctrl->AddRef();
    }
    if (!ctrl) return exposureMs_;

    long val = 0, flags = 0;
    HRESULT hr = ctrl->Get(CameraControl_Exposure, &val, &flags);
    ctrl->Release();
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

std::string MFCapture::GetOrientationSummary() const {
    const int path = observedBufferPath_.load();
    const char* pathName = path == 1 ? "lock2d" :
        path == 2 ? "linear-rgb-dib" : path == 3 ? "linear" : "unobserved";
    std::ostringstream oss;
    oss << "negotiatedStride=" << mfStride_
        << " buffer=" << pathName
        << " observedPitch=" << observedPitch_.load()
        << " rotation=" << nativeRotation_ << "/" << outputRotation_
        << " normalization=top-down";
    return oss.str();
}

UINT32 MFCapture::GetRotationDegrees() const {
    const UINT32 rotation = hasOutputRotation_ ? outputRotation_ : nativeRotation_;
    switch (rotation) {
    case 90:
    case 180:
    case 270:
        return rotation;
    default:
        return 0;
    }
}
