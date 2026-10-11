// IPUCamera.cpp — Micro-Manager adapter for Intel IPU6 MIPI cameras
// Reuses MFCapture for capture + standard UVC controls, and adds
// Intel ISP extension-unit controls via IKsControl / KsProperty.
#include "IPUCamera.h"
#include "CameraClaimRegistry.h"
#include "ModuleInterface.h"

#include <sstream>
#include <iomanip>
#include <algorithm>
#include <cstring>
#include <cmath>
#include <set>

// DirectShow control flag constants (for UVC control compatibility)
// These match the values from strmif.h but avoid pulling in <dshow.h>
#ifndef VideoProcAmp_Flags_Auto
#define VideoProcAmp_Flags_Auto    0x0001L
#define VideoProcAmp_Flags_Manual  0x0002L
#endif
#ifndef CameraControl_Flags_Auto
#define CameraControl_Flags_Auto   0x0001L
#define CameraControl_Flags_Manual 0x0002L
#endif

// Helper: wstring -> string (UTF-8)
static std::string WtoA(const std::wstring& ws) {
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(),
                                  nullptr, 0, nullptr, nullptr);
    std::string s(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(),
                        &s[0], len, nullptr, nullptr);
    return s;
}


// Device names
static const char* g_IPUDeviceName   = "IPUCamera";
static const char* g_IPUDescription  = "Intel IPU6 MIPI Camera (DirectShow)";

// Property names
static const char* g_Prop_Device     = "Device";
static const char* g_Prop_Resolution = "Resolution";
static const char* g_Prop_PixelType  = "PixelType";
static const char* g_Prop_FrameRate  = "FrameRate";

// Error codes (offset from UVC to avoid collisions in same DLL)
#define IPU_ERR_NO_CAMERAS        200
#define IPU_ERR_CAMERA_OPEN       201
#define IPU_ERR_FORMAT_FAILED     202
#define IPU_ERR_SNAP_FAILED       203
#define IPU_ERR_SEQ_RUNNING       204
#define IPU_ERR_CAMERA_IN_USE     205

// ============================================================================
// IPUSequenceThread
// ============================================================================

IPUSequenceThread::IPUSequenceThread(CIPUCamera* camera)
    : camera_(camera), numImages_(0), intervalMs_(0) {}

IPUSequenceThread::~IPUSequenceThread() {
    Stop();
    wait();
}

void IPUSequenceThread::Stop() { stop_.store(true); }

void IPUSequenceThread::Start(long numImages, double intervalMs) {
    numImages_  = numImages;
    intervalMs_ = intervalMs;
    imageCounter_.store(0);
    stop_.store(false);
    activate();
}

bool IPUSequenceThread::IsStopped() const { return stop_.load(); }

int IPUSequenceThread::svc() {
    int ret = DEVICE_OK;
    const int kMaxMisses = 25;
    int misses = 0;
    camera_->LogMessage("[svc] sequence thread STARTED", true);
    try {
        do {
            if (IsStopped()) {
                camera_->LogMessage("[svc] IsStopped=true, exiting loop", true);
                break;
            }

            size_t frameSize = (size_t)camera_->GetImageWidth() *
                               camera_->GetImageHeight() *
                               camera_->GetImageBytesPerPixel();
            std::vector<unsigned char> frameBuf(frameSize);

            ret = camera_->capture_.SnapImage(frameBuf.data(), frameSize, 200);
            if (ret == -2) {
                if (++misses >= kMaxMisses) {
                    camera_->LogMessage("[svc] timeout: camera not delivering frames — aborting", true);
                    ret = IPU_ERR_SNAP_FAILED;
                    break;
                }
                // No frame yet — loop back without logging every miss
                ret = DEVICE_OK;
                continue;
            }
            if (misses > 0) {
                std::ostringstream msg;
                msg << "[svc] frame arrived after " << misses << " miss(es)";
                camera_->LogMessage(msg.str().c_str(), true);
                misses = 0;
            }
            if (ret != 0) {
                std::ostringstream msg;
                msg << "[svc] SnapImage returned error " << ret << " — stopping";
                camera_->LogMessage(msg.str().c_str(), true);
                break;
            }

            memcpy(camera_->imgBuf_.data(), frameBuf.data(),
                   std::min(frameSize, camera_->imgBuf_.size()));

            ret = camera_->InsertImage();
            if (ret != DEVICE_OK) {
                std::ostringstream msg;
                msg << "[svc] InsertImage returned " << ret;
                camera_->LogMessage(msg.str().c_str(), true);
                if (camera_->stopOnOverflow_) {
                    camera_->LogMessage("[svc] stopping on overflow", true);
                    break;
                }
            }

            imageCounter_.fetch_add(1);
            if (intervalMs_ > 0 && intervalMs_ < 100)
                Sleep((DWORD)intervalMs_);

        } while (!IsStopped() && imageCounter_.load() < numImages_);
    } catch (...) {
        camera_->LogMessage("[svc] EXCEPTION caught in sequence thread", true);
    }

    camera_->LogMessage("[svc] sequence thread EXITING", true);
    stop_.store(true);
    camera_->seqRunning_.store(false);

    MM::Core* cb = camera_->GetCoreCallback();
    if (cb) cb->AcqFinished(camera_, 0);
    return ret;
}

// ============================================================================
// CIPUCamera — Construction / Destruction
// ============================================================================

CIPUCamera::CIPUCamera() {
    InitializeDefaultErrorMessages();

    SetErrorText(IPU_ERR_NO_CAMERAS,    "No IPU/MIPI cameras found");
    SetErrorText(IPU_ERR_CAMERA_OPEN,   "Failed to open IPU camera");
    SetErrorText(IPU_ERR_FORMAT_FAILED, "Failed to set camera format");
    SetErrorText(IPU_ERR_SNAP_FAILED,   "Failed to capture image");
    SetErrorText(IPU_ERR_SEQ_RUNNING,   "Sequence acquisition is running");
    SetErrorText(IPU_ERR_CAMERA_IN_USE, "Selected camera is already in use by another UVCCamera driver instance or worker process");

    // Device selection (pre-init)
    CreatePropertyWithHandler(g_Prop_Device, "", MM::String, false,
        &CIPUCamera::OnDevice, true);

    PopulateDeviceList();
    CreatePropertyWithHandler("CameraUsage", "Checking Windows activity", MM::String, true,
        &CIPUCamera::OnCameraUsage, true);

    seqThread_ = new IPUSequenceThread(this);
}

CIPUCamera::~CIPUCamera() {
    if (seqThread_) {
        seqThread_->Stop();
        seqThread_->wait();
        delete seqThread_;
        seqThread_ = nullptr;
    }
    Shutdown();
}

// ============================================================================
// MMDevice API
// ============================================================================

int CIPUCamera::Initialize() {
    if (initialized_) return DEVICE_OK;

    if (deviceList_.empty())
        return IPU_ERR_NO_CAMERAS;

    // Honor the selected physical camera; never silently open a neighbor.
    int idx = deviceIndex_;
    if (idx < 0 || idx >= static_cast<int>(deviceList_.size())) return IPU_ERR_CAMERA_IN_USE;
    const auto& device = deviceList_[idx];
    const std::wstring claimKey = MakeCameraClaimKey(device);
    if (IsCameraDeviceClaimed(claimKey, this)) return IPU_ERR_CAMERA_IN_USE;
    capture_.Close();
    ReleaseClaimedCameraDevice(claimedDeviceKey_, this);
    claimedDeviceKey_.clear();
    if (!TryClaimCameraDevice(claimKey, this)) return IPU_ERR_CAMERA_IN_USE;
    int ret = device.symbolicLink.empty() ? capture_.Open(device.index) : capture_.Open(device.symbolicLink);
    if (ret != 0) {
        capture_.Close();
        ReleaseClaimedCameraDevice(claimKey, this);
        std::string message = "Failed to open selected camera. It may be in use, disconnected, "
                              "or blocked by Windows camera permissions. " + activityMonitor_.Status(device);
        SetErrorText(IPU_ERR_CAMERA_OPEN, message.c_str());
        return IPU_ERR_CAMERA_OPEN;
    }
    claimedDeviceKey_ = claimKey;

    // Get initial format
    imgWidth_      = capture_.GetWidth();
    imgHeight_     = capture_.GetHeight();
    imgBpp_        = capture_.GetBytesPerPixel();
    imgBitDepth_   = capture_.GetBitDepth();
    imgComponents_ = capture_.GetComponents();
    frameRate_     = capture_.GetFrameRate();

    ResizeImageBuffer();

    struct InitializationCleanup {
        CIPUCamera* camera;
        bool* initialized;
        ~InitializationCleanup() { if (!*initialized) camera->Shutdown(); }
    } cleanup{this, &initialized_};

    // --- Create properties ---

    int err;

    // Name & Description
    err = CreateStringProperty(MM::g_Keyword_Name, g_IPUDeviceName, true);
    if (err != DEVICE_OK) return err;
    err = CreateStringProperty(MM::g_Keyword_Description, g_IPUDescription, true);
    if (err != DEVICE_OK) return err;

    // Camera info
    std::string camName;
    if (idx < (int)deviceList_.size())
        camName = WtoA(deviceList_[idx].friendlyName);
    err = CreateStringProperty("CameraName", camName.c_str(), true);
    if (err != DEVICE_OK) return err;

    std::string driverId;
    if (idx < (int)deviceList_.size())
        driverId = WtoA(capture_.GetDeviceId());
    if (driverId.empty())
        driverId = "Unknown";
    err = CreateStringProperty("DriverVersion", driverId.c_str(), true);
    if (err != DEVICE_OK) return err;
    err = CreateStringProperty("CaptureBackend", "DirectShow", true);
    if (err != DEVICE_OK) return err;
    err = CreateStringProperty("CaptureOrientation",
        capture_.GetOrientationSummary().c_str(), true);
    if (err != DEVICE_OK) return err;

    // Report whether extension units are available
    err = CreateStringProperty("HasExtensionUnits",
        capture_.HasExtensionUnits() ? "Yes" : "No", true);
    if (err != DEVICE_OK) return err;

    // Resolution
    PopulateResolutions();

    // Frame rate
    PopulateFrameRates();

    // Pixel type
    err = CreatePropertyWithHandler(g_Prop_PixelType, pixelType_.c_str(),
        MM::String, false, &CIPUCamera::OnPixelType);
    if (err != DEVICE_OK) return err;
    std::vector<std::string> pixTypes;
    if (imgBpp_ == 3) {
        pixTypes.push_back("8bit RGB");
        pixelType_ = "8bit RGB";
    } else if (imgBpp_ == 4) {
        pixTypes.push_back("32bit RGBA");
        pixelType_ = "32bit RGBA";
    } else {
        pixTypes.push_back("8bit Mono");
        pixelType_ = "8bit Mono";
    }
    SetAllowedValues(g_Prop_PixelType, pixTypes);

    // Binning — hardware binning is not supported on this camera;
    // only 1:1 is offered to avoid presenting a broken feature.
    err = CreatePropertyWithHandler(MM::g_Keyword_Binning, "1",
        MM::Integer, false, &CIPUCamera::OnBinning);
    if (err != DEVICE_OK) return err;
    std::vector<std::string> binValues = {"1"};
    SetAllowedValues(MM::g_Keyword_Binning, binValues);

    // Exposure — probe hardware to decide if manual control is actually supported.
    // If the driver only supports auto mode, manual Set() calls are silently
    // ignored; mark the property read-only so the UI disables it.
    {
        bool manualExp = capture_.SupportsManualExposure();
        err = CreatePropertyWithHandler(MM::g_Keyword_Exposure,
            std::to_string(capture_.GetExposure()).c_str(),
            MM::Float, !manualExp, &CIPUCamera::OnExposure);
        if (err != DEVICE_OK) return err;
        if (manualExp)
            SetPropertyLimits(MM::g_Keyword_Exposure, 0.01, 10000.0);
    }

    // --- Standard UVC controls ---
    PopulateUVCControls();

    // --- Intel ISP / Extension Unit controls ---
    PopulateExtensionControls();

    SetProperty(MM::g_Keyword_Transpose_Correction, "1");

    initialized_ = true;
    return DEVICE_OK;
}

int CIPUCamera::Shutdown() {
    // Failed initialization may still own a capture and a process claim.
    StopSequenceAcquisition();
    capture_.Close();
    ReleaseClaimedCameraDevice(claimedDeviceKey_, this);
    claimedDeviceKey_.clear();
    initialized_ = false;
    return DEVICE_OK;
}

void CIPUCamera::GetName(char* name) const {
    CDeviceUtils::CopyLimitedString(name, g_IPUDeviceName);
}

// ============================================================================
// Camera API
// ============================================================================

int CIPUCamera::SnapImage() {
    size_t bufSize = imgBuf_.size();
    LogMessage("[SnapImage] called", true);
    if (bufSize == 0) {
        LogMessage("[SnapImage] buffer empty — failing", true);
        return IPU_ERR_SNAP_FAILED;
    }
    int ret = capture_.SnapImage(imgBuf_.data(), bufSize, 5000);
    if (ret != 0) {
        std::ostringstream msg;
        msg << "[SnapImage] DSCapture::SnapImage returned " << ret;
        LogMessage(msg.str().c_str(), true);
    }
    if (ret == 0)
        ApplyTranspose(imgBuf_.data(), GetImageWidth(), GetImageHeight(),
                       GetImageBytesPerPixel());
    return (ret == 0) ? DEVICE_OK : IPU_ERR_SNAP_FAILED;
}

const unsigned char* CIPUCamera::GetImageBuffer() {
    return imgBuf_.data();
}

unsigned CIPUCamera::GetImageWidth() const {
    return (binning_ > 1) ? (capture_.GetWidth() / binning_)
                          : capture_.GetWidth();
}

unsigned CIPUCamera::GetImageHeight() const {
    return (binning_ > 1) ? (capture_.GetHeight() / binning_)
                          : capture_.GetHeight();
}

unsigned CIPUCamera::GetImageBytesPerPixel() const { return imgBpp_; }
unsigned CIPUCamera::GetBitDepth() const          { return imgBitDepth_; }
long     CIPUCamera::GetImageBufferSize() const {
    return (long)GetImageWidth() * GetImageHeight() * GetImageBytesPerPixel();
}

double CIPUCamera::GetExposure() const   { return capture_.GetExposure(); }
void   CIPUCamera::SetExposure(double e) { capture_.SetExposure(e); OnExposureChanged(e); }

int CIPUCamera::SetROI(unsigned x, unsigned y, unsigned w, unsigned h) {
    return capture_.SetROI(x, y, w, h) == 0 ? DEVICE_OK : DEVICE_ERR;
}
int CIPUCamera::GetROI(unsigned& x, unsigned& y, unsigned& w, unsigned& h) {
    return capture_.GetROI(x, y, w, h) == 0 ? DEVICE_OK : DEVICE_ERR;
}
int CIPUCamera::ClearROI() { capture_.ClearROI(); return DEVICE_OK; }

int CIPUCamera::GetBinning() const          { return binning_; }
int CIPUCamera::SetBinning(int b) {
    if (b < 1) b = 1;
    binning_ = b;
    return ResizeImageBuffer();
}

int CIPUCamera::IsExposureSequenceable(bool& s) const { s = false; return DEVICE_OK; }
unsigned CIPUCamera::GetNumberOfComponents() const { return imgComponents_; }
unsigned CIPUCamera::GetNumberOfChannels() const   { return 1; }

// ============================================================================
// Sequence Acquisition
// ============================================================================

int CIPUCamera::StartSequenceAcquisition(long numImages, double interval_ms,
                                          bool stopOnOverflow) {
    std::ostringstream msg;
    msg << "[StartSeqAcq] numImages=" << numImages
        << " interval_ms=" << interval_ms
        << " IsCapturing=" << IsCapturing();
    LogMessage(msg.str().c_str(), true);
    if (IsCapturing()) return IPU_ERR_SEQ_RUNNING;
    stopOnOverflow_ = stopOnOverflow;
    seqRunning_.store(true);

    MM::Core* cb = GetCoreCallback();
    if (cb) {
        int ret = cb->PrepareForAcq(this);
        if (ret != DEVICE_OK) {
            std::ostringstream m2;
            m2 << "[StartSeqAcq] PrepareForAcq failed: " << ret;
            LogMessage(m2.str().c_str(), true);
            seqRunning_.store(false);
            return ret;
        }
    }
    LogMessage("[StartSeqAcq] starting thread", true);
    seqThread_->Start(numImages, interval_ms);
    return DEVICE_OK;
}

int CIPUCamera::StartSequenceAcquisition(double interval) {
    return StartSequenceAcquisition(LONG_MAX, interval, false);
}

int CIPUCamera::StopSequenceAcquisition() {
    LogMessage("[StopSeqAcq] called", true);
    if (seqThread_ && !seqThread_->IsStopped()) {
        LogMessage("[StopSeqAcq] signalling thread stop + waiting", true);
        seqThread_->Stop();
        seqThread_->wait();
        LogMessage("[StopSeqAcq] thread joined", true);
    } else {
        LogMessage("[StopSeqAcq] thread already stopped", true);
    }
    seqRunning_.store(false);
    return DEVICE_OK;
}

bool CIPUCamera::IsCapturing() { return seqRunning_.load(); }

int CIPUCamera::InsertImage() {
    MM::Core* cb = GetCoreCallback();
    if (!cb) return DEVICE_OK;
    // Apply any pending transpose/mirror before handing the buffer to MMCore.
    ApplyTranspose(imgBuf_.data(), GetImageWidth(), GetImageHeight(),
                   GetImageBytesPerPixel());
    return cb->InsertImage(this, GetImageBuffer(),
        GetImageWidth(), GetImageHeight(),
        GetImageBytesPerPixel(), GetNumberOfComponents());
}

// ============================================================================
// Property handlers
// ============================================================================


void CIPUCamera::RefreshDeviceChoices() {
    std::vector<std::string> names;
    for (const auto& dev : deviceList_) {
        if (!IsCameraDeviceClaimed(MakeCameraClaimKey(dev), this))
            names.push_back(WtoA(dev.friendlyName));
    }
    SetAllowedValues(g_Prop_Device, names);
}

int CIPUCamera::OnCameraUsage(MM::PropertyBase* property, MM::ActionType action) {
    if (action == MM::BeforeGet) {
        std::string usage;
        for (size_t i = 0; i < deviceList_.size(); ++i) {
            if (deviceIndex_ >= 0 && i != static_cast<size_t>(deviceIndex_)) continue;
            if (!usage.empty()) usage += "; ";
            const auto& dev = deviceList_[i];
            usage += WtoA(dev.friendlyName) + ": ";
            usage += IsCameraDeviceClaimed(MakeCameraClaimKey(dev), this)
                ? "Already in use by another UVCCamera driver instance"
                : activityMonitor_.Status(dev);
        }
        property->Set(usage.empty() ? "No cameras found" : usage.c_str());
    }
    return DEVICE_OK;
}

int CIPUCamera::OnDevice(MM::PropertyBase* pProp, MM::ActionType eAct) {
    if (eAct == MM::BeforeGet) {
        RefreshDeviceChoices();
        if (deviceIndex_ >= 0 && deviceIndex_ < (int)deviceList_.size())
            pProp->Set(WtoA(deviceList_[deviceIndex_].friendlyName).c_str());
    } else if (eAct == MM::AfterSet) {
        std::string val;
        pProp->Get(val);
        if (val.empty() && !initialized_) { deviceIndex_ = -1; return DEVICE_OK; }
        bool found = false;
        for (int i = 0; i < (int)deviceList_.size(); i++) {
            if (WtoA(deviceList_[i].friendlyName) == val) {
                if (IsCameraDeviceClaimed(MakeCameraClaimKey(deviceList_[i]), this))
                    return IPU_ERR_CAMERA_IN_USE;
                if (initialized_ && i != deviceIndex_)
                    return DEVICE_INVALID_PROPERTY_VALUE;
                deviceIndex_ = i;
                found = true;
                break;
            }
        }
        if (!found) return DEVICE_INVALID_PROPERTY_VALUE;
    }
    return DEVICE_OK;
}

int CIPUCamera::OnResolution(MM::PropertyBase* pProp, MM::ActionType eAct) {
    if (eAct == MM::BeforeGet) {
        std::ostringstream oss;
        oss << capture_.GetWidth() << "x" << capture_.GetHeight();
        pProp->Set(oss.str().c_str());
    } else if (eAct == MM::AfterSet) {
        if (IsCapturing()) {
            LogMessage("[OnResolution] rejected — sequence running", true);
            return IPU_ERR_SEQ_RUNNING;
        }
        std::string val;
        pProp->Get(val);
        std::ostringstream msg;
        msg << "[OnResolution] setting " << val;
        LogMessage(msg.str().c_str(), true);
        size_t xpos = val.find('x');
        if (xpos == std::string::npos) return DEVICE_INVALID_PROPERTY_VALUE;
        unsigned w = 0, h = 0;
        try {
            w = (unsigned)std::stoi(val.substr(0, xpos));
            h = (unsigned)std::stoi(val.substr(xpos + 1));
        } catch (...) {
            return DEVICE_INVALID_PROPERTY_VALUE;
        }
        if (w == 0 || h == 0) return DEVICE_INVALID_PROPERTY_VALUE;

        int ret = capture_.SetFormat(w, h, frameRate_);
        if (ret != 0) {
            std::ostringstream m2;
            m2 << "[OnResolution] SetFormat failed: " << ret;
            LogMessage(m2.str().c_str(), true);
            return IPU_ERR_FORMAT_FAILED;
        }

        imgWidth_  = capture_.GetWidth();
        imgHeight_ = capture_.GetHeight();
        imgBpp_    = capture_.GetBytesPerPixel();
        std::ostringstream m3;
        m3 << "[OnResolution] actual format now " << imgWidth_ << "x" << imgHeight_
           << " bpp=" << imgBpp_;
        LogMessage(m3.str().c_str(), true);
        ResizeImageBuffer();
    }
    return DEVICE_OK;
}

int CIPUCamera::OnPixelType(MM::PropertyBase* pProp, MM::ActionType eAct) {
    if (eAct == MM::BeforeGet) pProp->Set(pixelType_.c_str());
    return DEVICE_OK;
}

int CIPUCamera::OnBinning(MM::PropertyBase* pProp, MM::ActionType eAct) {
    if (eAct == MM::BeforeGet) {
        pProp->Set((long)binning_);
    } else if (eAct == MM::AfterSet) {
        long val; pProp->Get(val);
        binning_ = (int)val;
        ResizeImageBuffer();
    }
    return DEVICE_OK;
}

int CIPUCamera::OnExposure(MM::PropertyBase* pProp, MM::ActionType eAct) {
    if (eAct == MM::BeforeGet) {
        pProp->Set(capture_.GetExposure());
    } else if (eAct == MM::AfterSet) {
        double val;
        pProp->Get(val);
        capture_.SetExposure(val);
    }
    return DEVICE_OK;
}

int CIPUCamera::OnFrameRate(MM::PropertyBase* pProp, MM::ActionType eAct) {
    if (eAct == MM::BeforeGet) {
        pProp->Set(capture_.GetFrameRate());
    } else if (eAct == MM::AfterSet) {
        if (IsCapturing()) {
            LogMessage("[OnFrameRate] rejected — sequence running", true);
            return IPU_ERR_SEQ_RUNNING;
        }
        double val;
        pProp->Get(val);
        std::ostringstream msg;
        msg << "[OnFrameRate] setting " << val << " fps";
        LogMessage(msg.str().c_str(), true);
        frameRate_ = val;
        int ret = capture_.SetFormat(capture_.GetWidth(), capture_.GetHeight(), val);
        if (ret != 0) {
            std::ostringstream m2;
            m2 << "[OnFrameRate] SetFormat failed: " << ret;
            LogMessage(m2.str().c_str(), true);
            return IPU_ERR_FORMAT_FAILED;
        }
        LogMessage("[OnFrameRate] done", true);
    }
    return DEVICE_OK;
}

// Generic UVC control handler — same logic as UVCCamera
int CIPUCamera::OnUVCControl(MM::PropertyBase* pProp, MM::ActionType eAct) {
    std::string propName = pProp->GetName();

    static const std::string kAutoSuffix = "_Auto";
    bool isAutoProp = (propName.size() > kAutoSuffix.size()) &&
        (propName.compare(propName.size() - kAutoSuffix.size(),
                          kAutoSuffix.size(), kAutoSuffix) == 0);

    std::string lookupName = isAutoProp
        ? propName.substr(0, propName.size() - kAutoSuffix.size())
        : propName;

    const UVCControl* ctrl = nullptr;
    for (size_t i = 0; i < uvcControls_.size(); i++) {
        std::string mmName = std::string("UVC_") + uvcControls_[i].name;
        if (mmName == lookupName) { ctrl = &uvcControls_[i]; break; }
    }
    if (!ctrl) return DEVICE_INVALID_PROPERTY;

    if (isAutoProp) {
        if (eAct == MM::BeforeGet) {
            long value = 0, flags = 0;
            int ret = capture_.GetControlValue(*ctrl, value, flags);
            if (ret != 0) { pProp->Set("Manual"); return DEVICE_OK; }
            long autoFlag = ctrl->isCamera ? CameraControl_Flags_Auto
                                           : VideoProcAmp_Flags_Auto;
            pProp->Set((flags & autoFlag) ? "Auto" : "Manual");
        } else if (eAct == MM::AfterSet) {
            if (!capture_.IsOpen()) return DEVICE_OK;
            std::string val; pProp->Get(val);
            long curVal = 0, curFlags = 0;
            capture_.GetControlValue(*ctrl, curVal, curFlags);
            long newFlags = (val == "Auto")
                ? (ctrl->isCamera ? CameraControl_Flags_Auto  : VideoProcAmp_Flags_Auto)
                : (ctrl->isCamera ? CameraControl_Flags_Manual : VideoProcAmp_Flags_Manual);
            capture_.SetControlValue(*ctrl, curVal, newFlags);
        }
    } else {
        if (eAct == MM::BeforeGet) {
            long value = 0, flags = 0;
            int ret = capture_.GetControlValue(*ctrl, value, flags);
            if (ret != 0) { pProp->Set(ctrl->defaultVal); return DEVICE_OK; }
            pProp->Set(value);
        } else if (eAct == MM::AfterSet) {
            if (!capture_.IsOpen()) return DEVICE_OK; // camera closed — ignore
            long value; pProp->Get(value);

            // Snap to the nearest valid step boundary, then clamp to [min, max].
            // MM enforces min/max but not step alignment; misaligned values can
            // crash buggy drivers (e.g. Intel IPU6 VideoProcAmp).
            if (ctrl->step > 0) {
                long offset = value - ctrl->min;
                offset = ((offset + ctrl->step / 2) / ctrl->step) * ctrl->step;
                value = ctrl->min + offset;
            }
            value = std::max((long)ctrl->min, std::min((long)ctrl->max, value));

            // Write snapped value back to property so the UI reflects reality.
            pProp->Set(value);

            long flags = ctrl->isCamera ? CameraControl_Flags_Manual
                                        : VideoProcAmp_Flags_Manual;
            int ret = capture_.SetControlValue(*ctrl, value, flags);
            if (ret != 0) {
                // Revert displayed value to what the driver actually has.
                long actual = value, actualFlags = 0;
                capture_.GetControlValue(*ctrl, actual, actualFlags);
                pProp->Set(actual);
                std::ostringstream msg;
                msg << "[OnUVCControl] SetControlValue failed (" << ctrl->name
                    << "=" << value << ") ret=" << ret;
                LogMessage(msg.str().c_str(), true);
                return DEVICE_OK; // don't hard-fail — log and move on
            }
        }
    }
    return DEVICE_OK;
}

// Extension unit control handler
int CIPUCamera::OnXUControl(MM::PropertyBase* pProp, MM::ActionType eAct) {
    std::string propName = pProp->GetName();

    // Find the matching XU control
    const XUControl* ctrl = nullptr;
    for (size_t i = 0; i < xuControls_.size(); i++) {
        std::string mmName = std::string("IPU_") + xuControls_[i].name;
        if (mmName == propName) { ctrl = &xuControls_[i]; break; }
    }
    if (!ctrl) return DEVICE_INVALID_PROPERTY;

    if (eAct == MM::BeforeGet) {
        long value = 0;
        int ret = capture_.GetXUControlValue(*ctrl, value);
        if (ret != 0) {
            LogMessage((std::string("XU: cannot read ") + ctrl->name +
                        ", using default").c_str(), true);
            pProp->Set(ctrl->defaultVal);
            return DEVICE_OK;
        }
        pProp->Set(value);
    } else if (eAct == MM::AfterSet) {
        if (ctrl->readOnly) return DEVICE_OK; // silently ignore
        long value; pProp->Get(value);
        int ret = capture_.SetXUControlValue(*ctrl, value);
        if (ret != 0) {
            LogMessage((std::string("XU: cannot set ") + ctrl->name).c_str(), true);
            return DEVICE_ERR;
        }
    }
    return DEVICE_OK;
}

// ============================================================================
// Helpers
// ============================================================================

void CIPUCamera::PopulateDeviceList() {
    auto allDevices = DSCapture::EnumerateDevices();

    // Keep only non-USB cameras (Intel MIPI / IPU connected via ACPI/PCIe).
    // Standard USB webcams work via UVCCamera; listing them here confuses
    // users and they will not function correctly through the DirectShow
    // Intel-IPU path used by this driver.
    deviceList_.clear();
    for (const auto& dev : allDevices) {
        const auto& link = dev.symbolicLink;
        bool isUSB = (link.find(L"USB#") != std::wstring::npos ||
                      link.find(L"usb#") != std::wstring::npos);
        if (!isUSB)
            deviceList_.push_back(dev);
    }

    if (deviceList_.empty()) {
        // No MIPI cameras found — this device adapter is not useful on this
        // machine, but avoid crashing: leave the allowed-values list empty.
        return;
    }

    activityMonitor_.Start();
    RefreshDeviceChoices();
    deviceIndex_ = -1;
    for (size_t i = 0; i < deviceList_.size(); ++i) {
        if (!IsCameraDeviceClaimed(MakeCameraClaimKey(deviceList_[i]), this)) {
            deviceIndex_ = static_cast<int>(i);
            SetProperty(g_Prop_Device, WtoA(deviceList_[i].friendlyName).c_str());
            break;
        }
    }
}

void CIPUCamera::PopulateResolutions() {
    auto formats = capture_.GetSupportedFormats();

    std::vector<std::string> resolutions;
    for (const auto& f : formats) {
        std::ostringstream oss;
        oss << f.width << "x" << f.height;
        std::string res = oss.str();
        if (std::find(resolutions.begin(), resolutions.end(), res) == resolutions.end())
            resolutions.push_back(res);
    }

    std::sort(resolutions.begin(), resolutions.end(),
        [](const std::string& a, const std::string& b) {
            auto parse = [](const std::string& s) -> long {
                size_t x = s.find('x');
                return std::stol(s.substr(0, x)) * std::stol(s.substr(x + 1));
            };
            return parse(a) < parse(b);
        });

    std::ostringstream cur;
    cur << capture_.GetWidth() << "x" << capture_.GetHeight();
    resolution_ = cur.str();

    int err = CreatePropertyWithHandler(g_Prop_Resolution, resolution_.c_str(),
        MM::String, false, &CIPUCamera::OnResolution);
    if (err == DEVICE_OK && !resolutions.empty())
        SetAllowedValues(g_Prop_Resolution, resolutions);
}

void CIPUCamera::PopulateFrameRates() {
    auto formats = capture_.GetSupportedFormats();

    // Collect unique frame rates for the current resolution
    std::set<double> fpsSet;
    for (const auto& f : formats) {
        if (f.width == capture_.GetWidth() && f.height == capture_.GetHeight()) {
            double fps = (f.fpsDenominator > 0)
                ? (double)f.fpsNumerator / f.fpsDenominator : 0;
            if (fps > 0) fpsSet.insert(fps);
        }
    }

    // If we have multiple frame rates, create a selection property
    if (!fpsSet.empty()) {
        std::vector<std::string> fpsStrings;
        for (double fps : fpsSet) {
            // Format as integer if whole number, else 1 decimal
            std::ostringstream oss;
            if (fps == std::round(fps))
                oss << (int)fps;
            else
                oss << std::fixed << std::setprecision(1) << fps;
            fpsStrings.push_back(oss.str());
        }

        int err = CreatePropertyWithHandler(g_Prop_FrameRate,
            std::to_string((int)capture_.GetFrameRate()).c_str(),
            MM::Float, false, &CIPUCamera::OnFrameRate);
        if (err == DEVICE_OK) {
            double minFps = *fpsSet.begin();
            double maxFps = *fpsSet.rbegin();
            SetPropertyLimits(g_Prop_FrameRate, minFps, maxFps);
        }
    }
}

void CIPUCamera::PopulateUVCControls() {
    uvcControls_ = capture_.EnumerateControls();

    for (const auto& ctrl : uvcControls_) {
        std::string propName = std::string("UVC_") + ctrl.name;
        if (ctrl.name == "Exposure") continue; // handled by MM exposure prop

        // Read the live value from the driver; fall back to defaultVal
        long initVal = ctrl.defaultVal;
        {
            long dummy = 0;
            if (capture_.GetControlValue(ctrl, initVal, dummy) != 0)
                initVal = ctrl.defaultVal;
        }
        int err = CreatePropertyWithHandler(propName.c_str(),
            std::to_string(initVal).c_str(),
            MM::Integer, ctrl.readOnly, &CIPUCamera::OnUVCControl);
        if (err == DEVICE_OK && !ctrl.readOnly)
            SetPropertyLimits(propName.c_str(), (double)ctrl.min, (double)ctrl.max);

        if (ctrl.capsFlags & (VideoProcAmp_Flags_Auto | CameraControl_Flags_Auto)) {
            std::string autoName = propName + "_Auto";
            CreatePropertyWithHandler(autoName.c_str(), "Manual",
                MM::String, false, &CIPUCamera::OnUVCControl);
            std::vector<std::string> autoVals = {"Manual", "Auto"};
            SetAllowedValues(autoName.c_str(), autoVals);
        }
    }
}

void CIPUCamera::PopulateExtensionControls() {
    xuControls_ = capture_.EnumerateExtensionControls();

    for (const auto& ctrl : xuControls_) {
        std::string propName = std::string("IPU_") + ctrl.name;

        int err = CreatePropertyWithHandler(propName.c_str(),
            std::to_string(ctrl.currentVal).c_str(),
            MM::Integer, ctrl.readOnly, &CIPUCamera::OnXUControl);
        if (err == DEVICE_OK)
            SetPropertyLimits(propName.c_str(), (double)ctrl.min, (double)ctrl.max);
    }

    // Log count of discovered XU controls
    std::ostringstream msg;
    msg << "IPUCamera: discovered " << xuControls_.size() << " extension-unit controls";
    LogMessage(msg.str().c_str(), true);
}

int CIPUCamera::ResizeImageBuffer() {
    unsigned w   = GetImageWidth();
    unsigned h   = GetImageHeight();
    unsigned bpp = GetImageBytesPerPixel();
    imgBuf_.resize((size_t)w * h * bpp, 0);
    return DEVICE_OK;
}

void CIPUCamera::FlipImageVertically(unsigned char* buf,
    unsigned w, unsigned h, unsigned bpp)
{
    unsigned stride = w * bpp;
    std::vector<unsigned char> row(stride);
    for (unsigned i = 0; i < h / 2; i++) {
        unsigned char* top = buf + i * stride;
        unsigned char* bot = buf + (h - 1 - i) * stride;
        memcpy(row.data(), top, stride);
        memcpy(top, bot, stride);
        memcpy(bot, row.data(), stride);
    }
}

void CIPUCamera::ApplyTranspose(unsigned char* buf,
    unsigned w, unsigned h, unsigned bpp)
{
    // Read the MM built-in transpose/mirror flags.
    // These are stored by CCameraBase; our driver must apply them explicitly.
    char valX[8] = "0", valY[8] = "0";
    GetProperty(MM::g_Keyword_Transpose_MirrorX, valX);
    GetProperty(MM::g_Keyword_Transpose_MirrorY, valY);
    const bool mirrorX = (valX[0] == '1');
    const bool mirrorY = (valY[0] == '1');

    if (!mirrorX && !mirrorY) return;

    const unsigned stride = w * bpp;

    if (mirrorY) {
        // Flip vertically: swap row i with row (h-1-i)
        std::vector<unsigned char> row(stride);
        for (unsigned i = 0; i < h / 2; i++) {
            unsigned char* top = buf + i * stride;
            unsigned char* bot = buf + (h - 1 - i) * stride;
            memcpy(row.data(), top, stride);
            memcpy(top, bot, stride);
            memcpy(bot, row.data(), stride);
        }
    }

    if (mirrorX) {
        // Flip horizontally: reverse each row pixel-by-pixel
        std::vector<unsigned char> px(bpp);
        for (unsigned r = 0; r < h; r++) {
            unsigned char* row = buf + r * stride;
            for (unsigned c = 0; c < w / 2; c++) {
                unsigned char* left  = row + c * bpp;
                unsigned char* right = row + (w - 1 - c) * bpp;
                memcpy(px.data(), left, bpp);
                memcpy(left, right, bpp);
                memcpy(right, px.data(), bpp);
            }
        }
    }
}
