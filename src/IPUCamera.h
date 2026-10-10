// IPUCamera.h — Micro-Manager device adapter for Intel IPU6 MIPI cameras
// Shares MFCapture infrastructure with UVCCamera but adds Intel ISP
// extension-unit controls (noise reduction, HDR, 3A, sensor controls, etc.)
#pragma once

#include "DeviceBase.h"
#include "DSCapture.h"
#include "DeviceThreads.h"
#include "CameraActivityMonitor.h"

#include <string>
#include <vector>
#include <memory>
#include <atomic>
#include <mutex>

// Forward declaration
class IPUSequenceThread;

// ---------------------------------------------------------------------------
// CIPUCamera — CCameraBase adapter for Intel IPU6 MIPI cameras
// ---------------------------------------------------------------------------

class CIPUCamera : public CCameraBase<CIPUCamera> {
public:
    CIPUCamera();
    ~CIPUCamera();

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

    // --- Property handlers ---
    int OnDevice(MM::PropertyBase* pProp, MM::ActionType eAct);
    int OnCameraUsage(MM::PropertyBase* pProp, MM::ActionType eAct);
    int OnResolution(MM::PropertyBase* pProp, MM::ActionType eAct);
    int OnPixelType(MM::PropertyBase* pProp, MM::ActionType eAct);
    int OnBinning(MM::PropertyBase* pProp, MM::ActionType eAct);
    int OnExposure(MM::PropertyBase* pProp, MM::ActionType eAct);
    int OnUVCControl(MM::PropertyBase* pProp, MM::ActionType eAct);
    int OnXUControl(MM::PropertyBase* pProp, MM::ActionType eAct);
    int OnFrameRate(MM::PropertyBase* pProp, MM::ActionType eAct);

private:
    friend class IPUSequenceThread;

    int  InsertImage();
    int  ResizeImageBuffer();
    void PopulateDeviceList();
    void RefreshDeviceChoices();
    void PopulateResolutions();
    void PopulateFrameRates();
    void PopulateUVCControls();
    void PopulateExtensionControls();
    void FlipImageVertically(unsigned char* buf, unsigned w, unsigned h, unsigned bpp);
    void ApplyTranspose(unsigned char* buf, unsigned w, unsigned h, unsigned bpp);

    DSCapture               capture_;
    std::vector<MFDeviceInfo> deviceList_;
    CameraActivityMonitor activityMonitor_;
    std::wstring claimedDeviceKey_;
    std::vector<UVCControl>   uvcControls_;
    std::vector<XUControl>    xuControls_;

    // Image buffer (for snap)
    std::vector<unsigned char> imgBuf_;
    unsigned     imgWidth_    = 0;
    unsigned     imgHeight_   = 0;
    unsigned     imgBpp_      = 1;
    unsigned     imgBitDepth_ = 8;
    unsigned     imgComponents_ = 1;

    // Properties
    std::string  deviceName_    = "";
    int          deviceIndex_   = -1;
    std::string  resolution_    = "1920x1080";
    std::string  pixelType_     = "8bit RGB";
    double       frameRate_     = 30.0;
    int          binning_       = 1;

    // Sequence acquisition
    IPUSequenceThread*     seqThread_      = nullptr;
    bool                   stopOnOverflow_ = false;
    std::atomic<bool>      seqRunning_{false};

    bool initialized_ = false;
};

// ---------------------------------------------------------------------------
// IPUSequenceThread — background thread for sequence acquisition
// ---------------------------------------------------------------------------

class IPUSequenceThread : public MMDeviceThreadBase {
public:
    IPUSequenceThread(CIPUCamera* camera);
    ~IPUSequenceThread();

    void Stop();
    void Start(long numImages, double intervalMs);
    bool IsStopped() const;
    long GetImageCounter() const { return imageCounter_; }

private:
    int svc() override;

    CIPUCamera*        camera_;
    long               numImages_;
    double             intervalMs_;
    std::atomic<long>  imageCounter_{0};
    std::atomic<bool>  stop_{true};
};
