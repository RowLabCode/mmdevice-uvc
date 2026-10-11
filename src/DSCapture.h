// DSCapture.h — DirectShow-based capture for Intel IPU6 / FrameServer cameras
// For cameras where Media Foundation and WinRT MediaCapture fail but
// DirectShow (CLSID_VideoInputDeviceCategory) still works.
// Implements the same interface as WinRTCapture/MFCapture for drop-in use.
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "CaptureTypes.h"

#include <mutex>
#include <atomic>
#include <condition_variable>
#include <functional>

// Forward-declare impl to keep header free of dshow.h
struct DSCaptureImpl;

class DSCapture {
public:
    DSCapture();
    ~DSCapture();

    // --- Lifecycle ---
    static std::vector<MFDeviceInfo> EnumerateDevices();
    int  Open(int deviceIndex);
    int  Open(const std::wstring& deviceId);
    void Close();
    bool IsOpen() const;

    // --- Format negotiation ---
    std::vector<MFFormat> GetSupportedFormats() const;
    int  SetFormat(UINT32 width, UINT32 height, double fps = 0.0,
                   const GUID* preferredSubtype = nullptr);
    MFFormat GetCurrentFormat() const;

    // --- Single frame capture ---
    int  SnapImage(unsigned char* buf, size_t bufSize, DWORD timeoutMs = 5000);

    // --- Continuous capture ---
    int  StartContinuous(FrameCallback cb);
    void StopContinuous();
    bool IsCapturingContinuous() const;

    // --- Camera controls (IAMVideoProcAmp / IAMCameraControl) ---
    std::vector<UVCControl> EnumerateControls();
    int  GetControlValue(const UVCControl& ctrl, long& value, long& flags);
    int  SetControlValue(const UVCControl& ctrl, long  value, long  flags);

    // --- Extension Unit stubs (not available via DirectShow) ---
    std::vector<XUControl> EnumerateExtensionControls();
    int  GetXUControlValue(const XUControl& ctrl, long& value);
    int  SetXUControlValue(const XUControl& ctrl, long  value);
    bool HasExtensionUnits() const;

    // --- Exposure helpers ---
    int    SetExposure(double ms);
    double GetExposure() const;
    // Returns true if the camera driver supports manual exposure control.
    // When false, Exposure should be presented as read-only in the UI.
    bool   SupportsManualExposure() const;

    // --- ROI (software crop) ---
    int  SetROI(unsigned x, unsigned y, unsigned w, unsigned h);
    int  GetROI(unsigned& x, unsigned& y, unsigned& w, unsigned& h) const;
    void ClearROI();
    bool HasHardwareROI() const;

    // --- Accessors ---
    UINT32 GetWidth()  const { return roiW_ ? roiW_ : width_; }
    UINT32 GetHeight() const { return roiH_ ? roiH_ : height_; }
    UINT32 GetBytesPerPixel() const { return bytesPerPixel_; }
    UINT32 GetBitDepth() const { return 8; }
    UINT32 GetComponents() const { return components_; }
    double GetFrameRate() const;

    // --- Device metadata ---
    std::wstring GetDeviceId() const;
    std::string GetBackendName() const;
    std::string GetOrientationSummary() const;

private:
    friend class DSGrabberCB;
    void OnFrame(const unsigned char* data, long len);

    DSCaptureImpl* impl_ = nullptr;

    // Format state
    UINT32 width_         = 0;
    UINT32 height_        = 0;
    UINT32 bytesPerPixel_ = 4;   // RGBA32 output
    UINT32 components_    = 4;
    double fps_           = 30.0;

    // ROI (software crop)
    unsigned roiX_ = 0, roiY_ = 0, roiW_ = 0, roiH_ = 0;

    // Exposure cache
    mutable double exposureMs_ = 10.0;

    // Latest frame (written by callback, read by SnapImage)
    std::vector<unsigned char> latestFrame_;
    std::mutex frameMutex_;
    std::condition_variable frameReady_;
    std::atomic<bool> hasFrame_{false};
    std::atomic<bool> closing_{false};  // wakes blocked SnapImage on Close()

    // Continuous capture
    std::atomic<bool> capturing_{false};
    FrameCallback     frameCallback_;

    mutable std::mutex mutex_;

    std::wstring deviceId_;
    bool bottomUp_ = true;
    LONG signedStride_ = 0;

    // --- STA thread: all DirectShow COM objects live in this apartment ---
    void _RunOnSTAThread(std::function<void()> fn);
};
