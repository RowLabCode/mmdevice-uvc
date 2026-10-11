// MFCapture.h — Media Foundation UVC camera capture layer
// Provides device enumeration, format negotiation, UVC control access,
// and high-performance frame capture via IMFSourceReader.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <ks.h>
#include <ksproxy.h>
#include <vidcap.h>       // IAMVideoProcAmp, IAMCameraControl
#include <dshow.h>

#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include <functional>
#include <memory>

#include "CaptureTypes.h"  // MFDeviceInfo, MFFormat, UVCControl, XUControl

// ---------------------------------------------------------------------------
// MFCapture — one instance per physical camera
// ---------------------------------------------------------------------------

class MFCapture {
public:
    MFCapture();
    ~MFCapture();

    // --- Lifecycle ---
    static std::vector<MFDeviceInfo> EnumerateDevices();
    int  Open(int deviceIndex);
    int  Open(const std::wstring& symbolicLink);
    void Close();
    bool IsOpen() const;

    // --- Format negotiation ---
    std::vector<MFFormat> GetSupportedFormats() const;
    int  SetFormat(UINT32 width, UINT32 height, double fps = 0.0,
                   const GUID* preferredSubtype = nullptr);
    MFFormat GetCurrentFormat() const;

    // --- Device metadata ---
    std::wstring GetDeviceId() const;
    std::string GetBackendName() const;
    std::string GetOrientationSummary() const;
    UINT32 GetRotationDegrees() const;

    // --- Single frame capture ---
    int  SnapImage(unsigned char* buf, size_t bufSize, DWORD timeoutMs = 5000);

    // --- Continuous capture ---
    int  StartContinuous(FrameCallback cb);
    void StopContinuous();
    bool IsCapturingContinuous() const;

    // --- UVC controls ---
    std::vector<UVCControl> EnumerateControls();
    int  GetControlValue(const UVCControl& ctrl, long& value, long& flags);
    int  SetControlValue(const UVCControl& ctrl, long  value, long  flags);

    // --- Extension Unit (XU) / KsProperty controls ---
    std::vector<XUControl> EnumerateExtensionControls();
    int  GetXUControlValue(const XUControl& ctrl, long& value);
    int  SetXUControlValue(const XUControl& ctrl, long  value);
    bool HasExtensionUnits() const;

    // --- Exposure helpers ---
    int  SetExposure(double ms);
    double GetExposure() const;
    // Returns true if the camera driver supports manual exposure control.
    // When false, Exposure should be presented as read-only in the UI.
    bool SupportsManualExposure() const;

    // --- ROI (via Media Foundation) ---
    int  SetROI(unsigned x, unsigned y, unsigned w, unsigned h);
    int  GetROI(unsigned& x, unsigned& y, unsigned& w, unsigned& h) const;
    void ClearROI();
    bool HasHardwareROI() const;

    // --- Accessors ---
    UINT32 GetWidth()  const { return roiW_ ? roiW_ : width_; }
    UINT32 GetHeight() const { return roiH_ ? roiH_ : height_; }
    UINT32 GetBytesPerPixel() const { return bytesPerPixel_; }
    UINT32 GetBitDepth() const { return bitDepth_; }
    UINT32 GetComponents() const { return components_; }
    double GetFrameRate() const;

private:
    // helpers
    int  CreateSourceReader();
    int  ConfigureDecoder();
    int  ReadOneSample(unsigned char* buf, size_t bufSize, DWORD timeoutMs);
    void ReleaseAll();
    // Lock-free format enumeration — must only be called while mutex_ is held.
    std::vector<MFFormat> GetSupportedFormatsLocked() const;

    static void MFStartup();
    static void MFShutdown();
    static std::atomic<int> sMFRefCount_;

    // COM pointers (released in Close/destructor)
    IMFMediaSource*    source_     = nullptr;
    IMFSourceReader*   reader_     = nullptr;
    IAMVideoProcAmp*   procAmp_    = nullptr;
    IAMCameraControl*  camControl_ = nullptr;
    IKsControl*        ksControl_  = nullptr;

    // Format state
    UINT32 width_         = 0;
    UINT32 height_        = 0;
    UINT32 bytesPerPixel_ = 1;
    UINT32 bitDepth_      = 8;
    UINT32 components_    = 1;
    double fps_           = 30.0;
    GUID   subtype_       = {};

    // Cached format list (populated before ConfigureDecoder alters native types)
    std::vector<MFFormat> cachedFormats_;

    // Device metadata
    std::wstring deviceId_;

    // Signed negotiated stride. Positive is top-down; negative is bottom-up.
    // Its absolute value may include row padding.
    LONG mfStride_ = 0;
    UINT32 nativeRotation_ = 0;
    UINT32 outputRotation_ = 0;
    bool hasOutputRotation_ = false;
    // Actual access path observed on the most recently copied frame:
    // 0=not captured yet, 1=IMF2DBuffer::Lock2D, 2=linear RGB DIB, 3=linear.
    std::atomic<int> observedBufferPath_{0};
    std::atomic<LONG> observedPitch_{0};

    // ROI (software crop)
    unsigned roiX_ = 0, roiY_ = 0, roiW_ = 0, roiH_ = 0;

    // Exposure cache
    mutable double exposureMs_ = 10.0;

    // Continuous capture
    std::atomic<bool> capturing_{false};
    FrameCallback     frameCallback_;
    HANDLE            captureThread_ = nullptr;
    static DWORD WINAPI CaptureThreadProc(LPVOID param);

    mutable std::mutex mutex_;
};
