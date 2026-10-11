// UVCCamera.h — Micro-Manager device adapter for UVC cameras via Media Foundation
#pragma once

#include "DeviceBase.h"
#include "MFCapture.h"
#include "DSCapture.h"
#include "DeviceThreads.h"
#include "CameraActivityMonitor.h"

#include <string>
#include <vector>
#include <memory>
#include <atomic>
#include <mutex>
#include <condition_variable>

// Forward declaration
class SequenceThread;

enum class CaptureBackendKind {
    MediaFoundation,
    DirectShow,
};

class AutoCapture {
public:
    static std::vector<MFDeviceInfo> EnumerateDevices(
        std::vector<CaptureBackendKind>* backends = nullptr);

    int Open(const MFDeviceInfo& device, CaptureBackendKind backend);
    void Close();
    bool IsOpen() const;

    std::vector<MFFormat> GetSupportedFormats() const;
    int SetFormat(UINT32 width, UINT32 height, double fps = 0.0,
                  const GUID* preferredSubtype = nullptr);
    MFFormat GetCurrentFormat() const;

    std::wstring GetDeviceId() const;
    std::string GetBackendName() const;
    std::string GetOrientationSummary() const;
    UINT32 GetRotationDegrees() const;

    int SnapImage(unsigned char* buf, size_t bufSize, DWORD timeoutMs = 5000);

    std::vector<UVCControl> EnumerateControls();
    int GetControlValue(const UVCControl& ctrl, long& value, long& flags);
    int SetControlValue(const UVCControl& ctrl, long value, long flags);

    int SetExposure(double ms);
    double GetExposure() const;
    bool SupportsManualExposure() const;

    int SetROI(unsigned x, unsigned y, unsigned w, unsigned h);
    int GetROI(unsigned& x, unsigned& y, unsigned& w, unsigned& h) const;
    void ClearROI();

    UINT32 GetWidth() const;
    UINT32 GetHeight() const;
    UINT32 GetBytesPerPixel() const;
    UINT32 GetBitDepth() const;
    UINT32 GetComponents() const;

private:
    bool UseMediaFoundation() const {
        return activeBackend_ == CaptureBackendKind::MediaFoundation;
    }

    CaptureBackendKind activeBackend_ = CaptureBackendKind::MediaFoundation;
    bool isOpen_ = false;
    MFCapture mfCapture_;
    DSCapture dsCapture_;
};

// ---------------------------------------------------------------------------
// CUVCCamera — CCameraBase adapter wrapping MFCapture
// ---------------------------------------------------------------------------

class CUVCCamera : public CCameraBase<CUVCCamera> {
public:
    CUVCCamera();
    ~CUVCCamera();

    // --- MMDevice API ---
    int  Initialize();
    int  Shutdown();

    void GetName(char* name) const;
    bool Busy() { return false; }

    // --- MM::Camera API ---
    int  SnapImage();
    const unsigned char* GetImageBuffer();
    unsigned GetImageWidth()  const;
    unsigned GetImageHeight() const;
    unsigned GetImageBytesPerPixel() const;
    unsigned GetBitDepth() const;
    long     GetImageBufferSize() const;
    double   GetExposure() const;
    void     SetExposure(double exp_ms);

    int  SetROI(unsigned x, unsigned y, unsigned xSize, unsigned ySize);
    int  GetROI(unsigned& x, unsigned& y, unsigned& xSize, unsigned& ySize);
    int  ClearROI();

    int  GetBinning() const;
    int  SetBinning(int binSize);

    int  IsExposureSequenceable(bool& isSequenceable) const;

    int  StartSequenceAcquisition(long numImages, double interval_ms,
                                  bool stopOnOverflow);
    int  StartSequenceAcquisition(double interval);
    int  StopSequenceAcquisition();
    bool IsCapturing();

    // Multi-channel
    unsigned GetNumberOfComponents() const;
    unsigned GetNumberOfChannels()   const;

    // --- Property handlers (OnXxx callbacks) ---
    int OnDevice(MM::PropertyBase* pProp, MM::ActionType eAct);
    int OnCameraUsage(MM::PropertyBase* pProp, MM::ActionType eAct);
    int OnResolution(MM::PropertyBase* pProp, MM::ActionType eAct);
    int OnPixelType(MM::PropertyBase* pProp, MM::ActionType eAct);
    int OnBinning(MM::PropertyBase* pProp, MM::ActionType eAct);
    int OnExposure(MM::PropertyBase* pProp, MM::ActionType eAct);
    int OnUVCControl(MM::PropertyBase* pProp, MM::ActionType eAct);
    int OnImageOrientation(MM::PropertyBase* pProp, MM::ActionType eAct);
    int OnCaptureOrientation(MM::PropertyBase* pProp, MM::ActionType eAct);

private:
    friend class SequenceThread;

    int  InsertImage();
    int  ResizeImageBuffer();
    int  OpenSelectedDevice();
    void RefreshImageStateFromCapture();
    std::vector<std::string> CollectResolutionChoices() const;
    void RefreshSelectedDeviceProperties();
    void PopulateDeviceList();
    void RefreshDeviceChoices();
    void PopulateResolutions();
    void PopulateUVCControls();
    void ApplyTranspose(unsigned char* buf, unsigned w, unsigned h, unsigned bpp);
    void ApplyImageOrientation(unsigned char* buf, unsigned w, unsigned h,
                               unsigned bpp);
    unsigned EffectiveRotationDegrees() const;

    AutoCapture            capture_;
    std::vector<MFDeviceInfo> deviceList_;
    CameraActivityMonitor activityMonitor_;
    std::vector<CaptureBackendKind> deviceBackends_;
    std::vector<UVCControl>   uvcControls_;

    // Image buffer (for snap)
    std::vector<unsigned char> imgBuf_;
    unsigned     imgWidth_    = 0;
    unsigned     imgHeight_   = 0;
    unsigned     imgBpp_      = 1;
    unsigned     imgBitDepth_ = 8;
    unsigned     imgComponents_ = 1;

    // Properties
    std::string  deviceName_    = "";
    int          deviceIndex_   = 0;
    std::string  resolution_    = "640x480";
    std::string  pixelType_     = "8bit RGB";
    std::string  imageOrientation_ = "Automatic";
    std::wstring claimedDeviceKey_;
    int          binning_       = 1;

    // Sequence acquisition
    SequenceThread*        seqThread_      = nullptr;
    bool                   stopOnOverflow_ = false;
    std::atomic<bool>      seqRunning_{false};

    // Ring buffer for sequence acquisition frames
    static constexpr int RING_BUF_SIZE = 64;
    std::vector<std::vector<unsigned char>> ringBuf_;
    std::atomic<int> ringWriteIdx_{0};
    std::atomic<int> ringReadIdx_{0};

    bool initialized_ = false;
};

// ---------------------------------------------------------------------------
// SequenceThread — background thread for sequence acquisition
// ---------------------------------------------------------------------------

class SequenceThread : public MMDeviceThreadBase {
public:
    SequenceThread(CUVCCamera* camera);
    ~SequenceThread();

    void Stop();
    void Start(long numImages, double intervalMs);
    bool IsStopped() const;
    long GetImageCounter() const { return imageCounter_; }

private:
    int svc() override;

    CUVCCamera*        camera_;
    long               numImages_;
    double             intervalMs_;
    std::atomic<long>  imageCounter_{0};
    std::atomic<bool>  stop_{true};
};
