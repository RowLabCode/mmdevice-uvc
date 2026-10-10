// UVCCamera.cpp — Micro-Manager device adapter implementation
#include "UVCCamera.h"
#include "IPUCamera.h"
#include "ModuleInterface.h"
#include "CameraClaimRegistry.h"

#include <sstream>
#include <algorithm>
#include <cstring>
#include <cmath>

// Helper: wstring -> string (UTF-8)
static std::string WtoA(const std::wstring& ws) {
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(), nullptr, 0, nullptr, nullptr);
    std::string s(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), (int)ws.size(), &s[0], len, nullptr, nullptr);
    return s;
}

// Device names
static const char* g_DeviceName   = "UVCCamera";
static const char* g_Description  = "Media Foundation UVC Camera";

// Property names
static const char* g_Prop_Device       = "Device";
static const char* g_Prop_Resolution   = "Resolution";
static const char* g_Prop_PixelType    = "PixelType";

// Error codes
#define ERR_NO_CAMERAS        100
#define ERR_CAMERA_OPEN_FAILED 101
#define ERR_FORMAT_FAILED     102
#define ERR_SNAP_FAILED       103
#define ERR_SEQ_RUNNING       104
#define ERR_CAMERA_IN_USE     105

// ============================================================================
// Module interface
// ============================================================================

// IPU device constants (defined in IPUCamera.cpp as well, but we only
// need the name strings for registration here).
static const char* g_IPUName = "IPUCamera";
static const char* g_IPUDesc = "Intel IPU6 MIPI Camera (Media Foundation)";

MODULE_API void InitializeModuleData() {
    RegisterDevice(g_DeviceName, MM::CameraDevice, g_Description);
    RegisterDevice(g_IPUName,    MM::CameraDevice, g_IPUDesc);
}

MODULE_API MM::Device* CreateDevice(const char* deviceName) {
    if (!deviceName) return nullptr;
    if (strcmp(deviceName, g_DeviceName) == 0)
        return new CUVCCamera();
    if (strcmp(deviceName, g_IPUName) == 0)
        return new CIPUCamera();
    return nullptr;
}

MODULE_API void DeleteDevice(MM::Device* pDevice) {
    delete pDevice;
}

// ============================================================================
// SequenceThread
// ============================================================================

SequenceThread::SequenceThread(CUVCCamera* camera)
    : camera_(camera), numImages_(0), intervalMs_(0) {}

SequenceThread::~SequenceThread() {
    Stop();
    wait();
}

void SequenceThread::Stop() {
    stop_.store(true);
}

void SequenceThread::Start(long numImages, double intervalMs) {
    numImages_ = numImages;
    intervalMs_ = intervalMs;
    imageCounter_.store(0);
    stop_.store(false);
    activate();
}

bool SequenceThread::IsStopped() const {
    return stop_.load();
}

int SequenceThread::svc() {
    int ret = DEVICE_OK;

    try {
        do {
            // Read a frame from the camera
            size_t frameSize = (size_t)camera_->GetImageWidth() *
                               camera_->GetImageHeight() *
                               camera_->GetImageBytesPerPixel();
            std::vector<unsigned char> frameBuf(frameSize);

            ret = camera_->capture_.SnapImage(frameBuf.data(), frameSize, 5000);
            if (ret != 0) {
                camera_->LogMessage("SequenceThread: SnapImage failed");
                break;
            }

            // Flip the frame vertically (MF delivers bottom-up for SnapImage path)
            // Actually SnapImage already handles flipping, so skip here

            // Copy frame to imgBuf_ for InsertImage to use
            {
                memcpy(camera_->imgBuf_.data(), frameBuf.data(),
                       std::min(frameSize, camera_->imgBuf_.size()));
            }

            // Insert into MM circular buffer (use the just-copied imgBuf_)
            ret = camera_->InsertImage();
            if (ret != DEVICE_OK) {
                if (camera_->stopOnOverflow_) {
                    camera_->LogMessage("SequenceThread: buffer overflow, stopping");
                    break;
                }
                // Otherwise continue and drop frames
            }

            imageCounter_.fetch_add(1);

            // Frame rate throttling
            if (intervalMs_ > 0) {
                Sleep((DWORD)intervalMs_);
            }

        } while (!IsStopped() && imageCounter_.load() < numImages_);

    } catch (...) {
        camera_->LogMessage("Exception in SequenceThread");
    }

    stop_.store(true);
    camera_->seqRunning_.store(false);

    // Notify core that acquisition is finished
    MM::Core* cb = camera_->GetCoreCallback();
    if (cb)
        cb->AcqFinished(camera_, 0);

    return ret;
}

// ============================================================================
// CUVCCamera — Construction / Destruction
// ============================================================================

CUVCCamera::CUVCCamera() {
    // Pre-init properties
    InitializeDefaultErrorMessages();
    SetErrorText(ERR_CAMERA_IN_USE, "Selected camera is already in use by another UVCCamera driver instance or worker process");

    SetErrorText(ERR_NO_CAMERAS,         "No UVC cameras found");
    SetErrorText(ERR_CAMERA_OPEN_FAILED, "Failed to open camera");
    SetErrorText(ERR_FORMAT_FAILED,      "Failed to set camera format");
    SetErrorText(ERR_SNAP_FAILED,        "Failed to capture image");
    SetErrorText(ERR_SEQ_RUNNING,        "Sequence acquisition is running");

    // Device selection (pre-init)
    CreatePropertyWithHandler(g_Prop_Device, "", MM::String, false,
        &CUVCCamera::OnDevice, true);

    // Populate device list for pre-init
    PopulateDeviceList();
    CreatePropertyWithHandler("CameraUsage", "Checking Windows activity", MM::String, true,
        &CUVCCamera::OnCameraUsage, true);

    seqThread_ = new SequenceThread(this);
}

CUVCCamera::~CUVCCamera() {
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

int CUVCCamera::Initialize() {
    if (initialized_) return DEVICE_OK;

    // Open the selected camera
    if (deviceList_.empty())
        return ERR_NO_CAMERAS;

    int idx = deviceIndex_;
    if (idx < 0 || idx >= static_cast<int>(deviceList_.size())) return ERR_CAMERA_IN_USE;
    const auto& device = deviceList_[idx];
    const auto claimKey = MakeCameraClaimKey(device);
    if (IsCameraDeviceClaimed(claimKey, this)) return ERR_CAMERA_IN_USE;
    capture_.Close();
    ReleaseClaimedCameraDevice(claimedDeviceKey_, this);
    claimedDeviceKey_.clear();
    if (!TryClaimCameraDevice(claimKey, this)) return ERR_CAMERA_IN_USE;
    int ret = device.symbolicLink.empty() ? capture_.Open(device.index) : capture_.Open(device.symbolicLink);
    if (ret != 0) {
        capture_.Close();
        ReleaseClaimedCameraDevice(claimKey, this);
        std::string message = "Failed to open selected camera. It may be in use, disconnected, "
                              "or blocked by Windows camera permissions. " + activityMonitor_.Status(device);
        SetErrorText(ERR_CAMERA_OPEN_FAILED, message.c_str());
        return ERR_CAMERA_OPEN_FAILED;
    }
    claimedDeviceKey_ = claimKey;
    struct InitializationCleanup {
        CUVCCamera* camera;
        bool* initialized;
        ~InitializationCleanup() { if (!*initialized) camera->Shutdown(); }
    } cleanup{this, &initialized_};

    // Get initial format info
    imgWidth_  = capture_.GetWidth();
    imgHeight_ = capture_.GetHeight();
    imgBpp_    = capture_.GetBytesPerPixel();
    imgBitDepth_ = capture_.GetBitDepth();
    imgComponents_ = capture_.GetComponents();

    // Allocate buffer
    ResizeImageBuffer();

    // --- Create properties ---

    // Name
    int err = CreateStringProperty(MM::g_Keyword_Name, g_DeviceName, true);
    if (err != DEVICE_OK) return err;

    // Description
    err = CreateStringProperty(MM::g_Keyword_Description, g_Description, true);
    if (err != DEVICE_OK) return err;

    // Camera name info
    std::string camName;
    if (idx < (int)deviceList_.size()) {
        camName = WtoA(deviceList_[idx].friendlyName);
    }
    err = CreateStringProperty("CameraName", camName.c_str(), true);
    if (err != DEVICE_OK) return err;

    // Resolution
    PopulateResolutions();

    // Pixel type
    err = CreatePropertyWithHandler(g_Prop_PixelType, pixelType_.c_str(),
        MM::String, false, &CUVCCamera::OnPixelType);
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

    // Binning (software)
    err = CreatePropertyWithHandler(MM::g_Keyword_Binning, "1",
        MM::Integer, false, &CUVCCamera::OnBinning);
    if (err != DEVICE_OK) return err;
    std::vector<std::string> binValues = {"1", "2", "4"};
    SetAllowedValues(MM::g_Keyword_Binning, binValues);

    // Exposure — probe hardware to decide if manual control is actually supported.
    // Many webcam drivers accept Set() calls but the hardware ignores them; marking
    // the property read-only prevents silent no-ops.
    {
        bool manualExp = capture_.SupportsManualExposure();
        err = CreatePropertyWithHandler(MM::g_Keyword_Exposure,
            std::to_string(capture_.GetExposure()).c_str(),
            MM::Float, !manualExp, &CUVCCamera::OnExposure);
        if (err != DEVICE_OK) return err;
        if (manualExp)
            SetPropertyLimits(MM::g_Keyword_Exposure, 0.01, 10000.0);
    }

    // --- UVC Controls ---
    PopulateUVCControls();

    initialized_ = true;
    return DEVICE_OK;
}

int CUVCCamera::Shutdown() {
    // Failed initialization may still own a capture and a process claim.
    StopSequenceAcquisition();
    capture_.Close();
    ReleaseClaimedCameraDevice(claimedDeviceKey_, this);
    claimedDeviceKey_.clear();
    initialized_ = false;
    return DEVICE_OK;
}

void CUVCCamera::GetName(char* name) const {
    CDeviceUtils::CopyLimitedString(name, g_DeviceName);
}

// ============================================================================
// Camera API
// ============================================================================

int CUVCCamera::SnapImage() {
    size_t bufSize = imgBuf_.size();
    if (bufSize == 0) return ERR_SNAP_FAILED;

    int ret = capture_.SnapImage(imgBuf_.data(), bufSize, 5000);
    return (ret == 0) ? DEVICE_OK : ERR_SNAP_FAILED;
}

const unsigned char* CUVCCamera::GetImageBuffer() {
    return imgBuf_.data();
}

unsigned CUVCCamera::GetImageWidth() const {
    if (binning_ > 1)
        return (capture_.GetWidth() / binning_);
    return capture_.GetWidth();
}

unsigned CUVCCamera::GetImageHeight() const {
    if (binning_ > 1)
        return (capture_.GetHeight() / binning_);
    return capture_.GetHeight();
}

unsigned CUVCCamera::GetImageBytesPerPixel() const {
    return imgBpp_;
}

unsigned CUVCCamera::GetBitDepth() const {
    return imgBitDepth_;
}

long CUVCCamera::GetImageBufferSize() const {
    return (long)GetImageWidth() * GetImageHeight() * GetImageBytesPerPixel();
}

double CUVCCamera::GetExposure() const {
    return capture_.GetExposure();
}

void CUVCCamera::SetExposure(double exp_ms) {
    capture_.SetExposure(exp_ms);
    OnExposureChanged(exp_ms);
}

int CUVCCamera::SetROI(unsigned x, unsigned y, unsigned xSize, unsigned ySize) {
    return capture_.SetROI(x, y, xSize, ySize) == 0 ? DEVICE_OK : DEVICE_ERR;
}

int CUVCCamera::GetROI(unsigned& x, unsigned& y, unsigned& xSize, unsigned& ySize) {
    return capture_.GetROI(x, y, xSize, ySize) == 0 ? DEVICE_OK : DEVICE_ERR;
}

int CUVCCamera::ClearROI() {
    capture_.ClearROI();
    return DEVICE_OK;
}

int CUVCCamera::GetBinning() const {
    return binning_;
}

int CUVCCamera::SetBinning(int binSize) {
    if (binSize < 1) binSize = 1;
    binning_ = binSize;
    return ResizeImageBuffer();
}

int CUVCCamera::IsExposureSequenceable(bool& isSequenceable) const {
    isSequenceable = false;
    return DEVICE_OK;
}

unsigned CUVCCamera::GetNumberOfComponents() const {
    return imgComponents_;
}

unsigned CUVCCamera::GetNumberOfChannels() const {
    return 1;
}

// ============================================================================
// Sequence Acquisition
// ============================================================================

int CUVCCamera::StartSequenceAcquisition(long numImages, double interval_ms,
                                          bool stopOnOverflow) {
    if (IsCapturing()) return ERR_SEQ_RUNNING;

    stopOnOverflow_ = stopOnOverflow;
    seqRunning_.store(true);

    // Prepare the core buffer
    MM::Core* cb = GetCoreCallback();
    if (cb) {
        int ret = cb->PrepareForAcq(this);
        if (ret != DEVICE_OK) {
            seqRunning_.store(false);
            return ret;
        }
    }

    seqThread_->Start(numImages, interval_ms);
    return DEVICE_OK;
}

int CUVCCamera::StartSequenceAcquisition(double interval) {
    return StartSequenceAcquisition(LONG_MAX, interval, false);
}

int CUVCCamera::StopSequenceAcquisition() {
    if (seqThread_ && !seqThread_->IsStopped()) {
        seqThread_->Stop();
        seqThread_->wait();
    }
    seqRunning_.store(false);
    return DEVICE_OK;
}

bool CUVCCamera::IsCapturing() {
    return seqRunning_.load();
}

int CUVCCamera::InsertImage() {
    MM::Core* cb = GetCoreCallback();
    if (!cb) return DEVICE_OK;

    unsigned w = GetImageWidth();
    unsigned h = GetImageHeight();
    unsigned bpp = GetImageBytesPerPixel();
    unsigned comp = GetNumberOfComponents();

    return cb->InsertImage(this, GetImageBuffer(), w, h, bpp, comp);
}

// ============================================================================
// Property handlers
// ============================================================================

void CUVCCamera::RefreshDeviceChoices() {
    std::vector<std::string> names;
    for (const auto& dev : deviceList_) {
        if (!IsCameraDeviceClaimed(MakeCameraClaimKey(dev), this))
            names.push_back(WtoA(dev.friendlyName));
    }
    SetAllowedValues(g_Prop_Device, names);
}

int CUVCCamera::OnCameraUsage(MM::PropertyBase* property, MM::ActionType action) {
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

int CUVCCamera::OnDevice(MM::PropertyBase* pProp, MM::ActionType eAct) {
    if (eAct == MM::BeforeGet) {
        RefreshDeviceChoices();
        if (deviceIndex_ >= 0 && deviceIndex_ < static_cast<int>(deviceList_.size()))
            pProp->Set(WtoA(deviceList_[deviceIndex_].friendlyName).c_str());
    } else if (eAct == MM::AfterSet) {
        std::string value;
        pProp->Get(value);
        if (value.empty() && !initialized_) { deviceIndex_ = -1; return DEVICE_OK; }
        for (size_t i = 0; i < deviceList_.size(); ++i) {
            if (WtoA(deviceList_[i].friendlyName) != value) continue;
            if (IsCameraDeviceClaimed(MakeCameraClaimKey(deviceList_[i]), this)) return ERR_CAMERA_IN_USE;
            if (initialized_ && static_cast<int>(i) != deviceIndex_) return DEVICE_INVALID_PROPERTY_VALUE;
            deviceIndex_ = static_cast<int>(i);
            return DEVICE_OK;
        }
        return DEVICE_INVALID_PROPERTY_VALUE;
    }
    return DEVICE_OK;
}

int CUVCCamera::OnResolution(MM::PropertyBase* pProp, MM::ActionType eAct) {
    if (eAct == MM::BeforeGet) {
        std::ostringstream oss;
        oss << capture_.GetWidth() << "x" << capture_.GetHeight();
        pProp->Set(oss.str().c_str());
    } else if (eAct == MM::AfterSet) {
        if (IsCapturing()) return ERR_SEQ_RUNNING;

        std::string val;
        pProp->Get(val);
        // Parse "WIDTHxHEIGHT"
        size_t xpos = val.find('x');
        if (xpos == std::string::npos) return DEVICE_INVALID_PROPERTY_VALUE;
        unsigned w = std::stoi(val.substr(0, xpos));
        unsigned h = std::stoi(val.substr(xpos + 1));

        int ret = capture_.SetFormat(w, h);
        if (ret != 0) return ERR_FORMAT_FAILED;

        imgWidth_      = capture_.GetWidth();
        imgHeight_     = capture_.GetHeight();
        imgBpp_        = capture_.GetBytesPerPixel();
        imgComponents_ = capture_.GetComponents();
        imgBitDepth_   = capture_.GetBitDepth();

        // Refresh PixelType string to match new format
        if (imgBpp_ == 3)
            pixelType_ = "8bit RGB";
        else if (imgBpp_ == 4)
            pixelType_ = "32bit RGBA";
        else
            pixelType_ = "8bit Mono";

        ResizeImageBuffer();
    }
    return DEVICE_OK;
}

int CUVCCamera::OnPixelType(MM::PropertyBase* pProp, MM::ActionType eAct) {
    if (eAct == MM::BeforeGet) {
        pProp->Set(pixelType_.c_str());
    }
    // Read-only for now (determined by camera format)
    return DEVICE_OK;
}

int CUVCCamera::OnExposure(MM::PropertyBase* pProp, MM::ActionType eAct) {
    if (eAct == MM::BeforeGet) {
        pProp->Set(capture_.GetExposure());
    } else if (eAct == MM::AfterSet) {
        double val;
        pProp->Get(val);
        capture_.SetExposure(val);
        OnExposureChanged(val);
    }
    return DEVICE_OK;
}

int CUVCCamera::OnBinning(MM::PropertyBase* pProp, MM::ActionType eAct) {
    if (eAct == MM::BeforeGet) {
        pProp->Set((long)binning_);
    } else if (eAct == MM::AfterSet) {
        long val;
        pProp->Get(val);
        binning_ = (int)val;
        ResizeImageBuffer();
    }
    return DEVICE_OK;
}

// Generic UVC control handler — handles both value and _Auto properties
int CUVCCamera::OnUVCControl(MM::PropertyBase* pProp, MM::ActionType eAct) {
    std::string propName = pProp->GetName();

    // Check whether this is an _Auto property
    static const std::string kAutoSuffix = "_Auto";
    bool isAutoProp = (propName.size() > kAutoSuffix.size()) &&
                      (propName.compare(propName.size() - kAutoSuffix.size(),
                                        kAutoSuffix.size(), kAutoSuffix) == 0);

    // Look up the base control (strip _Auto suffix if present)
    std::string lookupName = isAutoProp
        ? propName.substr(0, propName.size() - kAutoSuffix.size())
        : propName;

    const UVCControl* ctrl = nullptr;
    for (size_t i = 0; i < uvcControls_.size(); i++) {
        std::string mmName = std::string("UVC_") + uvcControls_[i].name;
        if (mmName == lookupName) {
            ctrl = &uvcControls_[i];
            break;
        }
    }
    if (!ctrl) return DEVICE_INVALID_PROPERTY;

    if (isAutoProp) {
        // --- Auto / Manual toggle ---
        if (eAct == MM::BeforeGet) {
            long value = 0, flags = 0;
            int ret = capture_.GetControlValue(*ctrl, value, flags);
            if (ret != 0) {
                // Can't read flags — default to Manual and continue gracefully
                pProp->Set("Manual");
                return DEVICE_OK;
            }
            long autoFlag = ctrl->isCamera ? CameraControl_Flags_Auto
                                           : VideoProcAmp_Flags_Auto;
            pProp->Set((flags & autoFlag) ? "Auto" : "Manual");
        } else if (eAct == MM::AfterSet) {
            std::string val;
            pProp->Get(val);
            long currentVal = 0, currentFlags = 0;
            capture_.GetControlValue(*ctrl, currentVal, currentFlags); // best-effort
            long newFlags = (val == "Auto")
                ? (ctrl->isCamera ? CameraControl_Flags_Auto  : VideoProcAmp_Flags_Auto)
                : (ctrl->isCamera ? CameraControl_Flags_Manual : VideoProcAmp_Flags_Manual);
            // Ignore set failure — device may not support auto for this control
            capture_.SetControlValue(*ctrl, currentVal, newFlags);
        }
    } else {
        // --- Numeric value ---
        if (eAct == MM::BeforeGet) {
            long value = 0, flags = 0;
            int ret = capture_.GetControlValue(*ctrl, value, flags);
            if (ret != 0) {
                // Can't read — use default value and continue gracefully
                LogMessage((std::string("UVC: cannot read ") + ctrl->name +
                            ", using default").c_str(), true);
                pProp->Set(ctrl->defaultVal);
                return DEVICE_OK;
            }
            pProp->Set(value);
        } else if (eAct == MM::AfterSet) {
            long value;
            pProp->Get(value);
            long flags = ctrl->isCamera ? CameraControl_Flags_Manual
                                        : VideoProcAmp_Flags_Manual;
            int ret = capture_.SetControlValue(*ctrl, value, flags);
            if (ret != 0) return DEVICE_ERR;
        }
    }
    return DEVICE_OK;
}

// ============================================================================
// Helpers
// ============================================================================

void CUVCCamera::PopulateDeviceList() {
    deviceList_ = MFCapture::EnumerateDevices();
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

void CUVCCamera::PopulateResolutions() {
    auto formats = capture_.GetSupportedFormats();

    // Collect unique resolutions
    std::vector<std::string> resolutions;
    for (const auto& f : formats) {
        std::ostringstream oss;
        oss << f.width << "x" << f.height;
        std::string res = oss.str();
        if (std::find(resolutions.begin(), resolutions.end(), res) == resolutions.end())
            resolutions.push_back(res);
    }

    if (resolutions.empty()) {
        // Driver returned no native media types — warn and fall back to the
        // current format so the property at least has one selectable value.
        LogMessage("WARNING: UVCCamera could not enumerate supported resolutions "
                   "from this camera driver.  The Resolution property will be "
                   "read-only (only the default format is available).  "
                   "This is a known limitation of some UVC webcam drivers.", false);
        std::ostringstream fallback;
        fallback << capture_.GetWidth() << "x" << capture_.GetHeight();
        resolutions.push_back(fallback.str());
    }

    // Sort by total pixels (ascending)
    std::sort(resolutions.begin(), resolutions.end(),
        [](const std::string& a, const std::string& b) {
            auto parse = [](const std::string& s) -> long {
                size_t x = s.find('x');
                return std::stol(s.substr(0, x)) * std::stol(s.substr(x + 1));
            };
            return parse(a) < parse(b);
        });

    // Current resolution
    std::ostringstream cur;
    cur << capture_.GetWidth() << "x" << capture_.GetHeight();
    resolution_ = cur.str();

    int err = CreatePropertyWithHandler(g_Prop_Resolution, resolution_.c_str(),
        MM::String, false, &CUVCCamera::OnResolution);
    if (err == DEVICE_OK && !resolutions.empty()) {
        SetAllowedValues(g_Prop_Resolution, resolutions);
    }
}

void CUVCCamera::PopulateUVCControls() {
    uvcControls_ = capture_.EnumerateControls();

    if (uvcControls_.empty()) {
        LogMessage("WARNING: UVCCamera found no UVC controls (IAMVideoProcAmp / "
                   "IAMCameraControl) on this camera.  This is normal for some "
                   "USB webcams whose drivers do not expose these interfaces.", false);
    }

    for (const auto& ctrl : uvcControls_) {
        std::string propName = std::string("UVC_") + ctrl.name;

        // Special handling for exposure — already covered by MM exposure
        if (ctrl.name == "Exposure") continue;

        int err = CreatePropertyWithHandler(propName.c_str(),
            std::to_string(ctrl.defaultVal).c_str(),
            MM::Integer, ctrl.readOnly, &CUVCCamera::OnUVCControl);
        if (err == DEVICE_OK && !ctrl.readOnly) {
            SetPropertyLimits(propName.c_str(), (double)ctrl.min, (double)ctrl.max);
        }

        // Add auto/manual property if supported
        if (ctrl.capsFlags & (VideoProcAmp_Flags_Auto | CameraControl_Flags_Auto)) {
            std::string autoName = propName + "_Auto";
            CreatePropertyWithHandler(autoName.c_str(), "Manual",
                MM::String, false, &CUVCCamera::OnUVCControl);
            std::vector<std::string> autoVals = {"Manual", "Auto"};
            SetAllowedValues(autoName.c_str(), autoVals);
        }
    }
}

int CUVCCamera::ResizeImageBuffer() {
    unsigned w = GetImageWidth();
    unsigned h = GetImageHeight();
    unsigned bpp = GetImageBytesPerPixel();

    imgBuf_.resize((size_t)w * h * bpp, 0);
    return DEVICE_OK;
}

void CUVCCamera::FlipImageVertically(unsigned char* buf,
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
