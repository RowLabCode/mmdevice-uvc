// WinRTCapture.h — WinRT MediaCapture/MediaFrameReader capture layer
// For Intel IPU6 FrameServer cameras that require the modern WinRT API.
// Implements the same interface as MFCapture for drop-in replacement.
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

// Forward-declare WinRT impl to keep header light
struct WinRTCaptureImpl;

// ---------------------------------------------------------------------------
// WinRTCapture — one instance per physical camera
// Uses WinRT MediaCapture + MediaFrameReader for FrameServer v2 cameras.
// ---------------------------------------------------------------------------

class WinRTCapture {
public:
    WinRTCapture();
    ~WinRTCapture();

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

    // --- Camera controls (via VideoDeviceController) ---
    std::vector<UVCControl> EnumerateControls();
    int  GetControlValue(const UVCControl& ctrl, long& value, long& flags);
    int  SetControlValue(const UVCControl& ctrl, long  value, long  flags);

    // --- Extension Unit stubs (not available via WinRT) ---
    std::vector<XUControl> EnumerateExtensionControls();
    int  GetXUControlValue(const XUControl& ctrl, long& value);
    int  SetXUControlValue(const XUControl& ctrl, long  value);
    bool HasExtensionUnits() const;

    // --- Exposure helpers ---
    int    SetExposure(double ms);
    double GetExposure() const;

    // --- ROI (software crop) ---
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
    WinRTCaptureImpl* impl_ = nullptr;

    // Format state
    UINT32 width_         = 0;
    UINT32 height_        = 0;
    UINT32 bytesPerPixel_ = 4;   // BGRA8 = 4 bytes
    UINT32 bitDepth_      = 8;
    UINT32 components_    = 4;   // BGRA
    double fps_           = 30.0;

    // ROI (software crop)
    unsigned roiX_ = 0, roiY_ = 0, roiW_ = 0, roiH_ = 0;

    // Exposure cache
    mutable double exposureMs_ = 10.0;

    // Latest frame buffer (written by FrameArrived, read by SnapImage)
    std::vector<unsigned char> latestFrame_;
    UINT32 latestWidth_  = 0;
    UINT32 latestHeight_ = 0;
    std::mutex frameMutex_;
    std::condition_variable frameReady_;
    std::atomic<bool> hasFrame_{false};

    // Continuous capture
    std::atomic<bool> capturing_{false};
    FrameCallback     frameCallback_;

    mutable std::mutex mutex_;
};
