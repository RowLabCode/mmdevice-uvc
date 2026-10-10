// UVCCamera.h — Micro-Manager device adapter for UVC cameras via Media Foundation
#pragma once

#include "DeviceBase.h"
#include "MFCapture.h"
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

private:
    friend class SequenceThread;

    int  InsertImage();
    int  ResizeImageBuffer();
    void PopulateDeviceList();
    void RefreshDeviceChoices();
    void PopulateResolutions();
    void PopulateUVCControls();
    void FlipImageVertically(unsigned char* buf, unsigned w, unsigned h, unsigned bpp);

    MFCapture              capture_;
    std::vector<MFDeviceInfo> deviceList_;
    CameraActivityMonitor activityMonitor_;
    std::wstring claimedDeviceKey_;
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
