// DSCapture.cpp — DirectShow capture implementation
// Uses IGraphBuilder + ISampleGrabber for cameras that only work via DirectShow
// (e.g., Intel IPU6 FrameServer cameras where MF/WinRT InitializeAsync fails).
#include "DSCapture.h"

#include <dshow.h>
#include <dvdmedia.h>  // VIDEOINFOHEADER2, FORMAT_VideoInfo2
#include <cmath>
#include <algorithm>
#include <cwctype>
#include <cstring>
#include <cstdio>
#include <deque>
#include <functional>
#include <future>
#include <sstream>

// ============================================================================
// ISampleGrabber — removed from Windows SDK (was in qedit.h)
// ============================================================================

struct __declspec(uuid("0579154A-2B53-4994-B0D0-E773148EFF85"))
ISampleGrabberCB : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SampleCB(double SampleTime,
                                               IMediaSample* pSample) = 0;
    virtual HRESULT STDMETHODCALLTYPE BufferCB(double SampleTime,
                                               BYTE* pBuffer,
                                               long BufferLen) = 0;
};

struct __declspec(uuid("6B652FFF-11FE-4FCE-92AD-0266B5D7C78F"))
ISampleGrabber : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetOneShot(BOOL OneShot) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetMediaType(const AM_MEDIA_TYPE* pType) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetConnectedMediaType(AM_MEDIA_TYPE* pType) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBufferSamples(BOOL BufferThem) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentBuffer(long* pBufferSize,
                                                       long* pBuffer) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentSample(IMediaSample** ppSample) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCallback(ISampleGrabberCB* pCallback,
                                                  long WhichMethodToCallback) = 0;
};

// CLSIDs for SampleGrabber and NullRenderer (from qedit / DirectX SDK)
static const GUID CLSID_SampleGrabber =
    { 0xC1F400A0, 0x3F08, 0x11D3,
      { 0x9F, 0x0B, 0x00, 0x60, 0x08, 0x03, 0x9E, 0x37 } };
static const GUID CLSID_NullRenderer =
    { 0xC1F400A4, 0x3F08, 0x11D3,
      { 0x9F, 0x0B, 0x00, 0x60, 0x08, 0x03, 0x9E, 0x37 } };

// ============================================================================
// Helpers
// ============================================================================

static std::wstring ExtractUsbHardwareId(const std::wstring& devicePath) {
    std::wstring lower = devicePath;
    std::transform(lower.begin(), lower.end(), lower.begin(), towlower);

    size_t vidPos = lower.find(L"vid_");
    size_t pidPos = lower.find(L"pid_");
    if (vidPos == std::wstring::npos || pidPos == std::wstring::npos)
        return devicePath;

    size_t vidEnd = lower.find(L"&", vidPos);
    size_t pidEnd = lower.find(L"&", pidPos);
    if (vidEnd == std::wstring::npos) vidEnd = lower.size();
    if (pidEnd == std::wstring::npos) pidEnd = lower.size();

    std::wstring vid = devicePath.substr(vidPos, vidEnd - vidPos);
    std::wstring pid = devicePath.substr(pidPos, pidEnd - pidPos);
    return vid + L"&" + pid;
}

static void FreeMediaType(AM_MEDIA_TYPE& mt) {
    if (mt.cbFormat > 0 && mt.pbFormat) {
        CoTaskMemFree(mt.pbFormat);
        mt.pbFormat = nullptr;
        mt.cbFormat = 0;
    }
    if (mt.pUnk) {
        mt.pUnk->Release();
        mt.pUnk = nullptr;
    }
}

static void DeleteMediaType(AM_MEDIA_TYPE* pmt) {
    if (pmt) {
        FreeMediaType(*pmt);
        CoTaskMemFree(pmt);
    }
}

// ============================================================================
// DSCaptureImpl — COM interface pointers + state
// ============================================================================

struct DSCaptureImpl {
    IGraphBuilder*          graph          = nullptr;
    ICaptureGraphBuilder2*  captureBuilder = nullptr;
    IBaseFilter*            sourceFilter   = nullptr;
    IBaseFilter*            grabberFilter  = nullptr;
    IBaseFilter*            nullRenderer   = nullptr;
    IMediaControl*          mediaControl   = nullptr;
    ISampleGrabber*         sampleGrabber  = nullptr;
    IAMStreamConfig*        streamConfig   = nullptr;
    IAMVideoProcAmp*        videoProcAmp   = nullptr;
    IAMCameraControl*       cameraControl  = nullptr;

    // Callback (ref-counted COM object)
    ISampleGrabberCB*       grabberCB      = nullptr;

    bool bottomUp  = true;
    LONG stride    = 0;
    int  deviceIndex = -1;

    // Shutdown coordination for in-flight callbacks
    std::atomic<int> callbacksInFlight{0};
    std::atomic<bool> shuttingDown{false};

    // Desired format for Open()
    UINT32 desiredW   = 0;
    UINT32 desiredH   = 0;
    double desiredFps = 0;

    // ---- STA thread: all DirectShow COM objects live in this apartment ----
    // DirectShow COM objects (IGraphBuilder, IBaseFilter, etc.) are apartment-
    // threaded.  We create them on a single dedicated STA thread so that:
    //   (a) CoInitializeEx(COINIT_APARTMENTTHREADED) succeeds regardless of how
    //       the calling thread (Python/Qt main thread) has initialised COM.
    //   (b) IMediaControl::Stop() is always called from the owning apartment,
    //       which prevents it from deadlocking trying to marshal to a message
    //       pump that doesn't exist.
    // Open(), Close(), and any STA-bound COM call are dispatched to this thread
    // via _RunOnSTAThread(); the thread pumps messages so COM cross-apartment
    // marshaling also works for control interfaces.
    DWORD  staThreadId_    = 0;
    HANDLE staThreadHandle_ = nullptr;
    std::mutex              staReadyMutex_;
    std::condition_variable staReadyCv_;
    bool                    staReady_ = false;
    // Task queue protected by staQueueMutex_; tasks posted via PostThreadMessage
    std::mutex staQueueMutex_;
    std::deque<std::pair<std::function<void()>,
                         std::shared_ptr<std::promise<void>>>> staQueue_;

    void ReleaseAll() {
        if (mediaControl) mediaControl->Stop();

#define SAFE_RELEASE(p) do { if (p) { (p)->Release(); (p) = nullptr; } } while(0)
        SAFE_RELEASE(streamConfig);
        SAFE_RELEASE(videoProcAmp);
        SAFE_RELEASE(cameraControl);
        SAFE_RELEASE(sampleGrabber);
        SAFE_RELEASE(mediaControl);
        SAFE_RELEASE(nullRenderer);
        SAFE_RELEASE(grabberFilter);
        SAFE_RELEASE(sourceFilter);
        SAFE_RELEASE(captureBuilder);
        SAFE_RELEASE(graph);
        SAFE_RELEASE(grabberCB);
#undef SAFE_RELEASE
    }
};

// ============================================================================
// DSGrabberCB — ISampleGrabberCB callback implementation
// Converts BGR (possibly bottom-up) to RGB (top-down) and signals SnapImage.
// ============================================================================

class DSGrabberCB : public ISampleGrabberCB {
public:
    DSGrabberCB(DSCapture* owner) : owner_(owner), refCount_(1) {}

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == __uuidof(ISampleGrabberCB)) {
            *ppv = static_cast<ISampleGrabberCB*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef()  override { return InterlockedIncrement(&refCount_); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG c = InterlockedDecrement(&refCount_);
        if (c == 0) delete this;
        return c;
    }

    // ISampleGrabberCB
    STDMETHODIMP SampleCB(double, IMediaSample*) override { return S_OK; }

    STDMETHODIMP BufferCB(double, BYTE* pBuffer, long bufLen) override {
        if (!owner_ || !owner_->impl_) return S_OK;

        DSCaptureImpl* impl = owner_->impl_;
        // If we're shutting down, skip processing to avoid races with Close()
        if (impl->shuttingDown.load()) return S_OK;

        UINT32 w      = owner_->width_;
        UINT32 h      = owner_->height_;
        LONG   stride = impl->stride;
        bool   flip   = impl->bottomUp;

        if (w == 0 || h == 0 || stride == 0) return S_OK;

        // Mark callback in-flight AFTER the early-return guard so the count
        // is never incremented without a matching decrement.
        impl->callbacksInFlight.fetch_add(1);

        size_t outSize = (size_t)w * h * 4; // RGBA

        {
            std::lock_guard<std::mutex> lock(owner_->frameMutex_);
            if (owner_->latestFrame_.size() != outSize)
                owner_->latestFrame_.resize(outSize);

            // BGR (possibly bottom-up) → RGBA (top-down) in one pass
            for (UINT32 row = 0; row < h; row++) {
                const BYTE* srcRow = flip
                    ? pBuffer + (h - 1 - row) * stride
                    : pBuffer + row * stride;
                BYTE* dstRow = owner_->latestFrame_.data() + row * w * 4;

                for (UINT32 col = 0; col < w; col++) {
                    // Convert BGR24 (srcRow: B,G,R) -> BGRA32 (dstRow: B,G,R,A)
                    dstRow[col * 4 + 0] = srcRow[col * 3 + 0]; // B
                    dstRow[col * 4 + 1] = srcRow[col * 3 + 1]; // G
                    dstRow[col * 4 + 2] = srcRow[col * 3 + 2]; // R
                    dstRow[col * 4 + 3] = 255;                  // A
                }
            }

            owner_->hasFrame_.store(true);
        }
        owner_->frameReady_.notify_one();

        // Done with callback
        impl->callbacksInFlight.fetch_sub(1);

        // Continuous capture callback
        if (owner_->capturing_.load() && owner_->frameCallback_) {
            owner_->frameCallback_(owner_->latestFrame_.data(), outSize, w, h, 4);
        }

        return S_OK;
    }

private:
    DSCapture* owner_;
    long refCount_;
};

// ============================================================================
// STA thread — owns all DirectShow COM objects
// ============================================================================

// Custom message used to wake the STA message loop when a task is queued.
static const UINT WM_STA_TASK = WM_USER + 100;

static DWORD WINAPI DSCapture_STAThreadProc(LPVOID param)
{
    DSCaptureImpl* impl = static_cast<DSCaptureImpl*>(param);

    // Initialise COM as STA.  This ALWAYS succeeds on a fresh thread
    // regardless of how the process's main thread initialised COM.
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // Force-create the thread message queue before signalling ready so that
    // the very first PostThreadMessage() from the main thread never fails.
    MSG dummy;
    PeekMessageW(&dummy, nullptr, 0, 0, PM_NOREMOVE);

    // Signal the constructor that we are ready.
    {
        std::lock_guard<std::mutex> lk(impl->staReadyMutex_);
        impl->staReady_ = true;
    }
    impl->staReadyCv_.notify_all();

    // Pump messages.  GetMessage also dispatches COM cross-apartment calls
    // that arrive as hidden window messages, which is exactly what we want
    // for IAMVideoProcAmp / IAMCameraControl calls from other threads.
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        if (msg.message == WM_STA_TASK) {
            // Drain every queued task before going back to GetMessage.
            for (;;) {
                std::pair<std::function<void()>,
                          std::shared_ptr<std::promise<void>>> task;
                {
                    std::lock_guard<std::mutex> lk(impl->staQueueMutex_);
                    if (impl->staQueue_.empty()) break;
                    task = std::move(impl->staQueue_.front());
                    impl->staQueue_.pop_front();
                }
                try   { task.first(); }
                catch (...) {}
                task.second->set_value();
            }
        } else {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    CoUninitialize();
    return 0;
}

// ============================================================================
// DSCapture — Construction / Destruction
// ============================================================================

DSCapture::DSCapture() {
    impl_ = new DSCaptureImpl();

    // Start the dedicated STA thread and wait until it has its message queue
    // and COM apartment ready.
    impl_->staThreadHandle_ = CreateThread(
        nullptr, 0, DSCapture_STAThreadProc, impl_, 0, &impl_->staThreadId_);
    if (impl_->staThreadHandle_) {
        std::unique_lock<std::mutex> lk(impl_->staReadyMutex_);
        impl_->staReadyCv_.wait(lk, [&]{ return impl_->staReady_; });
        fprintf(stderr, "[DSCapture] STA thread started (id=%lu)\n",
                (unsigned long)impl_->staThreadId_);
    } else {
        fprintf(stderr, "[DSCapture] WARNING: failed to create STA thread (err=%lu)\n",
                GetLastError());
    }
}

DSCapture::~DSCapture() {
    Close();
    // Tell the STA thread to exit, then wait for it.
    if (impl_->staThreadId_) {
        PostThreadMessageW(impl_->staThreadId_, WM_QUIT, 0, 0);
        if (impl_->staThreadHandle_) {
            WaitForSingleObject(impl_->staThreadHandle_, 3000);
            CloseHandle(impl_->staThreadHandle_);
            impl_->staThreadHandle_ = nullptr;
        }
        impl_->staThreadId_ = 0;
    }
    delete impl_;
}

// ============================================================================
// _RunOnSTAThread — dispatch a callable to the STA thread and block until done
// ============================================================================

void DSCapture::_RunOnSTAThread(std::function<void()> fn)
{
    if (!impl_ || impl_->staThreadId_ == 0) {
        // STA thread not running; fall back to inline execution.
        fn();
        return;
    }
    if (GetCurrentThreadId() == impl_->staThreadId_) {
        // Already on the STA thread — run inline to avoid deadlock.
        fn();
        return;
    }
    auto prom = std::make_shared<std::promise<void>>();
    auto fut  = prom->get_future();
    {
        std::lock_guard<std::mutex> lk(impl_->staQueueMutex_);
        impl_->staQueue_.emplace_back(std::move(fn), std::move(prom));
    }
    PostThreadMessageW(impl_->staThreadId_, WM_STA_TASK, 0, 0);
    fut.get();  // block until the STA thread completes the task
}

// ============================================================================
// Enumeration
// ============================================================================

std::vector<MFDeviceInfo> DSCapture::EnumerateDevices() {
    std::vector<MFDeviceInfo> devices;

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool needUninit = SUCCEEDED(hr);

    ICreateDevEnum* pDevEnum = nullptr;
    hr = CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
                          IID_ICreateDevEnum, (void**)&pDevEnum);
    if (FAILED(hr)) {
        if (needUninit) CoUninitialize();
        return devices;
    }

    IEnumMoniker* pEnum = nullptr;
    hr = pDevEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &pEnum, 0);
    if (hr != S_OK || !pEnum) {
        pDevEnum->Release();
        if (needUninit) CoUninitialize();
        return devices;
    }

    IMoniker* pMoniker = nullptr;
    int idx = 0;
    while (pEnum->Next(1, &pMoniker, nullptr) == S_OK) {
        IPropertyBag* pBag = nullptr;
        hr = pMoniker->BindToStorage(nullptr, nullptr, IID_IPropertyBag, (void**)&pBag);
        if (SUCCEEDED(hr) && pBag) {
            MFDeviceInfo info;
            info.index = idx;

            VARIANT var;
            VariantInit(&var);
            if (SUCCEEDED(pBag->Read(L"FriendlyName", &var, nullptr)) &&
                var.vt == VT_BSTR) {
                info.friendlyName = var.bstrVal;
            }
            VariantClear(&var);

            VariantInit(&var);
            if (SUCCEEDED(pBag->Read(L"DevicePath", &var, nullptr)) &&
                var.vt == VT_BSTR) {
                info.symbolicLink = var.bstrVal;
                info.deviceId = ExtractUsbHardwareId(var.bstrVal);
            }
            VariantClear(&var);

            devices.push_back(info);
            pBag->Release();
        }
        pMoniker->Release();
        idx++;
    }

    pEnum->Release();
    pDevEnum->Release();
    if (needUninit) CoUninitialize();

    return devices;
}

// ============================================================================
// Open / Close
// ============================================================================

int DSCapture::Open(int deviceIndex) {
    int result = 0;
    _RunOnSTAThread([&]{
        fprintf(stderr, "[DSCapture::Open] deviceIndex=%d desired=%ux%u @%.1f\n",
                deviceIndex, impl_->desiredW, impl_->desiredH, impl_->desiredFps);
        // Close any previously open graph (runs inline since we're on STA thread).
        Close();

        // COM is already initialised as STA on this thread — no CoInitializeEx needed.

        impl_->deviceIndex = deviceIndex;

        // --- Find moniker ---
        ICreateDevEnum* pDevEnum = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
                              IID_ICreateDevEnum, (void**)&pDevEnum);
        if (FAILED(hr)) {
            fprintf(stderr, "DSCapture: CoCreateInstance(SystemDeviceEnum) failed 0x%08X\n",
                    (unsigned)hr);
            result = -1;
            return;
        }

        IEnumMoniker* pEnum = nullptr;
        hr = pDevEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &pEnum, 0);
        if (hr != S_OK || !pEnum) {
            pDevEnum->Release();
            fprintf(stderr, "DSCapture: No video capture devices found\n");
            result = -2;
            return;
        }

        IMoniker* pMoniker = nullptr;
        int idx = 0;
        while (pEnum->Next(1, &pMoniker, nullptr) == S_OK) {
            if (idx == deviceIndex) break;
            pMoniker->Release();
            pMoniker = nullptr;
            idx++;
        }
        pEnum->Release();
        pDevEnum->Release();

        if (!pMoniker) {
            fprintf(stderr, "DSCapture: Device index %d not found\n", deviceIndex);
            result = -3;
            return;
        }

        // Read device identifier from the selected moniker if available.
        {
            IPropertyBag* pBag = nullptr;
            if (SUCCEEDED(pMoniker->BindToStorage(nullptr, nullptr,
                                                  IID_IPropertyBag,
                                                  (void**)&pBag))) {
                VARIANT var;
                VariantInit(&var);
                if (SUCCEEDED(pBag->Read(L"DevicePath", &var, nullptr)) &&
                    var.vt == VT_BSTR) {
                    deviceId_ = ExtractUsbHardwareId(var.bstrVal);
                }
                VariantClear(&var);
                pBag->Release();
            }
        }

        // --- Create source filter ---
        hr = pMoniker->BindToObject(nullptr, nullptr, IID_IBaseFilter,
                                    (void**)&impl_->sourceFilter);
        pMoniker->Release();
        if (FAILED(hr)) {
            fprintf(stderr, "DSCapture: BindToObject failed 0x%08X\n", (unsigned)hr);
            result = -4;
            return;
        }

        // --- Build filter graph ---
        hr = CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
                              IID_IGraphBuilder, (void**)&impl_->graph);
        if (FAILED(hr)) {
            fprintf(stderr, "DSCapture: Create FilterGraph failed 0x%08X\n", (unsigned)hr);
            impl_->ReleaseAll();
            result = -5;
            return;
        }

        hr = CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER,
                              IID_ICaptureGraphBuilder2, (void**)&impl_->captureBuilder);
        if (FAILED(hr)) {
            fprintf(stderr, "DSCapture: Create CaptureGraphBuilder2 failed 0x%08X\n",
                    (unsigned)hr);
            impl_->ReleaseAll();
            result = -5;
            return;
        }
        impl_->captureBuilder->SetFiltergraph(impl_->graph);
        impl_->graph->AddFilter(impl_->sourceFilter, L"Source");

        // --- Get IAMStreamConfig and set desired format if requested ---
        hr = impl_->captureBuilder->FindInterface(
            &PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video,
            impl_->sourceFilter, IID_IAMStreamConfig,
            (void**)&impl_->streamConfig);

        if (SUCCEEDED(hr) && impl_->streamConfig &&
            impl_->desiredW > 0 && impl_->desiredH > 0) {
            // Try to set the desired resolution
            int count = 0, size = 0;
            if (SUCCEEDED(impl_->streamConfig->GetNumberOfCapabilities(&count, &size))) {
                std::vector<BYTE> sccBuf(size);
                AM_MEDIA_TYPE* bestMT = nullptr;
                double bestFpsDiff = 1e9;

                for (int i = 0; i < count; i++) {
                    AM_MEDIA_TYPE* pmt = nullptr;
                    if (FAILED(impl_->streamConfig->GetStreamCaps(i, &pmt, sccBuf.data())))
                        continue;
                    if (!pmt) continue;

                    // Support both FORMAT_VideoInfo and FORMAT_VideoInfo2
                    // (MIPI/IPU cameras often negotiate FORMAT_VideoInfo2)
                    UINT32 cw = 0, ch = 0;
                    double cfps = 0;
                    if (pmt->formattype == FORMAT_VideoInfo && pmt->pbFormat) {
                        VIDEOINFOHEADER* vih = (VIDEOINFOHEADER*)pmt->pbFormat;
                        cw   = vih->bmiHeader.biWidth;
                        ch   = (UINT32)abs(vih->bmiHeader.biHeight);
                        cfps = (vih->AvgTimePerFrame > 0) ? 10000000.0 / vih->AvgTimePerFrame : 0;
                    } else if (pmt->formattype == FORMAT_VideoInfo2 && pmt->pbFormat) {
                        VIDEOINFOHEADER2* vih2 = (VIDEOINFOHEADER2*)pmt->pbFormat;
                        cw   = vih2->bmiHeader.biWidth;
                        ch   = (UINT32)abs(vih2->bmiHeader.biHeight);
                        cfps = (vih2->AvgTimePerFrame > 0) ? 10000000.0 / vih2->AvgTimePerFrame : 0;
                    } else {
                        DeleteMediaType(pmt);
                        continue;
                    }

                    if (cw == impl_->desiredW && ch == impl_->desiredH) {
                        double fpsDiff = impl_->desiredFps > 0
                            ? std::abs(cfps - impl_->desiredFps) : 0;
                        if (!bestMT || fpsDiff < bestFpsDiff) {
                            if (bestMT) DeleteMediaType(bestMT);
                            bestMT = pmt;
                            bestFpsDiff = fpsDiff;
                            continue;
                        }
                    }
                    DeleteMediaType(pmt);
                }

                if (bestMT) {
                    impl_->streamConfig->SetFormat(bestMT);
                    DeleteMediaType(bestMT);
                }
            }
        }

        // --- Create SampleGrabber ---
        hr = CoCreateInstance(CLSID_SampleGrabber, nullptr, CLSCTX_INPROC_SERVER,
                              IID_IBaseFilter, (void**)&impl_->grabberFilter);
        if (FAILED(hr)) {
            fprintf(stderr, "DSCapture: Create SampleGrabber failed 0x%08X\n", (unsigned)hr);
            impl_->ReleaseAll();
            result = -6;
            return;
        }

        hr = impl_->grabberFilter->QueryInterface(__uuidof(ISampleGrabber),
                                                   (void**)&impl_->sampleGrabber);
        if (FAILED(hr)) {
            fprintf(stderr, "DSCapture: QI ISampleGrabber failed 0x%08X\n", (unsigned)hr);
            impl_->ReleaseAll();
            result = -6;
            return;
        }

        // Configure SampleGrabber to accept RGB24
        AM_MEDIA_TYPE grabMT = {};
        grabMT.majortype = MEDIATYPE_Video;
        grabMT.subtype   = MEDIASUBTYPE_RGB24;
        impl_->sampleGrabber->SetMediaType(&grabMT);
        impl_->sampleGrabber->SetOneShot(FALSE);
        impl_->sampleGrabber->SetBufferSamples(FALSE);

        impl_->graph->AddFilter(impl_->grabberFilter, L"SampleGrabber");

        // --- Create NullRenderer ---
        hr = CoCreateInstance(CLSID_NullRenderer, nullptr, CLSCTX_INPROC_SERVER,
                              IID_IBaseFilter, (void**)&impl_->nullRenderer);
        if (FAILED(hr)) {
            fprintf(stderr, "DSCapture: Create NullRenderer failed 0x%08X\n", (unsigned)hr);
            impl_->ReleaseAll();
            result = -7;
            return;
        }
        impl_->graph->AddFilter(impl_->nullRenderer, L"NullRenderer");

        // --- Connect: Source → SampleGrabber → NullRenderer ---
        hr = impl_->captureBuilder->RenderStream(
            &PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video,
            impl_->sourceFilter, impl_->grabberFilter, impl_->nullRenderer);
        if (FAILED(hr)) {
            fprintf(stderr, "DSCapture: RenderStream failed 0x%08X\n", (unsigned)hr);
            impl_->ReleaseAll();
            result = -8;
            return;
        }

        // --- Get negotiated format (supports VideoInfo and VideoInfo2) ---
        AM_MEDIA_TYPE connMT = {};
        hr = impl_->sampleGrabber->GetConnectedMediaType(&connMT);
        if (SUCCEEDED(hr) && connMT.pbFormat) {
            UINT32 w = 0, h = 0;
            LONG   stride = 0;
            bool   bottomUp = false;
            double connFps = 0;
            if (connMT.formattype == FORMAT_VideoInfo) {
                VIDEOINFOHEADER* vih = (VIDEOINFOHEADER*)connMT.pbFormat;
                w        = vih->bmiHeader.biWidth;
                h        = (UINT32)abs(vih->bmiHeader.biHeight);
                bottomUp = (vih->bmiHeader.biHeight > 0);
                stride   = ((w * 3 + 3) & ~3);
                connFps  = (vih->AvgTimePerFrame > 0) ? 10000000.0 / vih->AvgTimePerFrame : 0;
            } else if (connMT.formattype == FORMAT_VideoInfo2) {
                VIDEOINFOHEADER2* vih2 = (VIDEOINFOHEADER2*)connMT.pbFormat;
                w        = vih2->bmiHeader.biWidth;
                h        = (UINT32)abs(vih2->bmiHeader.biHeight);
                bottomUp = (vih2->bmiHeader.biHeight > 0);
                stride   = ((w * 3 + 3) & ~3);
                connFps  = (vih2->AvgTimePerFrame > 0) ? 10000000.0 / vih2->AvgTimePerFrame : 0;
            }
            if (w > 0 && h > 0) {
                width_          = w;
                height_         = h;
                impl_->bottomUp = bottomUp;
                impl_->stride   = stride;
                bottomUp_       = bottomUp;
                signedStride_   = bottomUp ? -stride : stride;
                if (connFps > 0) fps_ = connFps;
                fprintf(stderr, "DSCapture: Format %ux%u, stride=%ld, fps=%.1f, bottomUp=%d\n",
                        width_, height_, impl_->stride, fps_, impl_->bottomUp);
            } else {
                fprintf(stderr, "DSCapture: WARNING - format type recognised but dimensions are zero\n");
            }
            FreeMediaType(connMT);
        } else {
            fprintf(stderr, "DSCapture: WARNING - could not determine format\n");
            width_  = 640;
            height_ = 480;
            impl_->stride = ((width_ * 3 + 3) & ~3);
        }

        bytesPerPixel_ = 4;
        components_    = 4;

        // --- Set up callback ---
        DSGrabberCB* cb = new DSGrabberCB(this);
        impl_->grabberCB = cb;
        impl_->sampleGrabber->SetCallback(cb, 1); // 1 = BufferCB

        // --- Get control interfaces ---
        impl_->sourceFilter->QueryInterface(IID_IAMVideoProcAmp,
                                            (void**)&impl_->videoProcAmp);
        impl_->sourceFilter->QueryInterface(IID_IAMCameraControl,
                                            (void**)&impl_->cameraControl);

        // --- Get IMediaControl and start ---
        impl_->graph->QueryInterface(IID_IMediaControl, (void**)&impl_->mediaControl);
        hr = impl_->mediaControl->Run();
        if (FAILED(hr)) {
            fprintf(stderr, "DSCapture: MediaControl::Run failed 0x%08X\n", (unsigned)hr);
            impl_->ReleaseAll();
            result = -9;
            return;
        }

        fprintf(stderr, "DSCapture: Open OK — %ux%u @ %.1f fps (device %d)\n",
                width_, height_, fps_, deviceIndex);
        result = 0;
    });
    return result;
}

int DSCapture::Open(const std::wstring& deviceId) {
    auto devices = EnumerateDevices();
    for (const auto& dev : devices) {
        if (dev.symbolicLink == deviceId)
            return Open(dev.index);
    }
    fprintf(stderr, "DSCapture: Device ID not found in enumeration\n");
    return -1;
}

void DSCapture::Close() {
    fprintf(stderr, "[DSCapture::Close] enter (width=%u height=%u)\n",
            (unsigned)width_, (unsigned)height_);
    StopContinuous();

    // Wake any thread blocked in SnapImage before we tear down the graph.
    {
        std::lock_guard<std::mutex> lk(frameMutex_);
        closing_.store(true);
    }
    frameReady_.notify_all();

    if (impl_) {
        // All COM teardown must happen on the STA thread that owns the objects.
        // _RunOnSTAThread falls back to inline execution if we are already on
        // the STA thread (e.g. when Close() is called from inside Open() on
        // an error path), so this is always safe to call.
        _RunOnSTAThread([&]{
            fprintf(stderr, "[DSCapture::Close] stopping graph, callbacksInFlight=%d\n",
                    (int)impl_->callbacksInFlight.load());
            impl_->shuttingDown.store(true);
            if (impl_->sampleGrabber)
                impl_->sampleGrabber->SetCallback(nullptr, 0);

            const int maxWaitMs = 200;
            int waited = 0;
            while (impl_->callbacksInFlight.load() > 0 && waited < maxWaitMs) {
                Sleep(10);
                waited += 10;
            }
            if (waited > 0)
                fprintf(stderr, "[DSCapture::Close] waited %d ms for callbacks\n", waited);

            impl_->ReleaseAll();
            impl_->shuttingDown.store(false);
        });
    }
    width_  = 0;
    height_ = 0;
    deviceId_.clear();
    closing_.store(false);
    fprintf(stderr, "[DSCapture::Close] done\n");
}

bool DSCapture::IsOpen() const {
    return impl_ && impl_->graph && impl_->mediaControl;
}

std::wstring DSCapture::GetDeviceId() const {
    return deviceId_;
}

std::string DSCapture::GetBackendName() const {
    return "DirectShow";
}

// ============================================================================
// Format negotiation
// ============================================================================

std::vector<MFFormat> DSCapture::GetSupportedFormats() const {
    std::vector<MFFormat> formats;
    if (!impl_ || !impl_->streamConfig) return formats;

    int count = 0, size = 0;
    HRESULT hr = impl_->streamConfig->GetNumberOfCapabilities(&count, &size);
    if (FAILED(hr)) return formats;

    std::vector<BYTE> sccBuf(size);

    for (int i = 0; i < count; i++) {
        AM_MEDIA_TYPE* pmt = nullptr;
        hr = impl_->streamConfig->GetStreamCaps(i, &pmt, sccBuf.data());
        if (FAILED(hr) || !pmt) continue;

        if (pmt->pbFormat) {
            UINT32 fw = 0, fh = 0;
            LONGLONG avgTime = 0;
            GUID subtype = pmt->subtype;
            if (pmt->formattype == FORMAT_VideoInfo) {
                VIDEOINFOHEADER* vih = (VIDEOINFOHEADER*)pmt->pbFormat;
                fw = vih->bmiHeader.biWidth;
                fh = (UINT32)abs(vih->bmiHeader.biHeight);
                avgTime = vih->AvgTimePerFrame;
            } else if (pmt->formattype == FORMAT_VideoInfo2) {
                VIDEOINFOHEADER2* vih2 = (VIDEOINFOHEADER2*)pmt->pbFormat;
                fw = vih2->bmiHeader.biWidth;
                fh = (UINT32)abs(vih2->bmiHeader.biHeight);
                avgTime = vih2->AvgTimePerFrame;
            }
            if (fw > 0 && fh > 0) {
                MFFormat fmt;
                fmt.width  = fw;
                fmt.height = fh;
                if (avgTime > 0) {
                    fmt.fpsNumerator   = (UINT32)std::round(10000000.0 / avgTime);
                    fmt.fpsDenominator = 1;
                } else {
                    fmt.fpsNumerator   = 0;
                    fmt.fpsDenominator = 1;
                }
                fmt.subtype     = subtype;
                fmt.nativeIndex = (UINT32)i;
                formats.push_back(fmt);
            }
        }
        DeleteMediaType(pmt);
    }

    return formats;
}

int DSCapture::SetFormat(UINT32 w, UINT32 h, double fps, const GUID*) {
    fprintf(stderr, "[DSCapture::SetFormat] requested %ux%u @ %.1f fps (IsOpen=%d)\n",
            (unsigned)w, (unsigned)h, fps, (int)IsOpen());
    if (!IsOpen()) return -1;

    int devIdx = impl_->deviceIndex;
    impl_->desiredW   = w;
    impl_->desiredH   = h;
    impl_->desiredFps = fps;

    // Close and reopen with the desired format
    Close();
    int ret = Open(devIdx);
    fprintf(stderr, "[DSCapture::SetFormat] Open returned %d, actual format %ux%u @ %.1f\n",
            ret, (unsigned)width_, (unsigned)height_, fps_);
    return ret;
}

MFFormat DSCapture::GetCurrentFormat() const {
    MFFormat fmt = {};
    fmt.width  = width_;
    fmt.height = height_;
    if (fps_ > 0) {
        fmt.fpsNumerator   = (UINT32)std::round(fps_);
        fmt.fpsDenominator = 1;
    }
    fmt.subtype     = MEDIASUBTYPE_RGB24;
    fmt.nativeIndex = 0;
    return fmt;
}

// ============================================================================
// Frame capture
// ============================================================================

int DSCapture::SnapImage(unsigned char* buf, size_t bufSize, DWORD timeoutMs) {
    if (!IsOpen() || closing_.load()) {
        fprintf(stderr, "[DSCapture::SnapImage] called while closed/closing (IsOpen=%d closing=%d)\n",
                (int)IsOpen(), (int)closing_.load());
        return -1;
    }

    hasFrame_.store(false);

    std::unique_lock<std::mutex> lock(frameMutex_);
    if (!frameReady_.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                              [this] { return hasFrame_.load() || closing_.load(); })) {
        return -2; // timeout
    }
    if (closing_.load()) return -1; // camera is shutting down

    // Apply ROI
    UINT32 outW = roiW_ ? roiW_ : width_;
    UINT32 outH = roiH_ ? roiH_ : height_;
    size_t outSize = (size_t)outW * outH * 4;

    if (bufSize < outSize) return -3;

    if (roiW_ == 0 && roiH_ == 0) {
        memcpy(buf, latestFrame_.data(), outSize);
    } else {
        for (unsigned row = 0; row < outH; row++) {
            const unsigned char* src =
                latestFrame_.data() + ((roiY_ + row) * width_ + roiX_) * 4;
            unsigned char* dst = buf + row * outW * 4;
            memcpy(dst, src, (size_t)outW * 4);
        }
    }

    return 0;
}

// ============================================================================
// Continuous capture
// ============================================================================

int DSCapture::StartContinuous(FrameCallback cb) {
    if (!IsOpen()) return -1;
    frameCallback_ = cb;
    capturing_.store(true);
    return 0;
}

void DSCapture::StopContinuous() {
    capturing_.store(false);
    frameCallback_ = nullptr;
}

bool DSCapture::IsCapturingContinuous() const {
    return capturing_.load();
}

// ============================================================================
// Camera controls (IAMVideoProcAmp / IAMCameraControl)
// ============================================================================

std::vector<UVCControl> DSCapture::EnumerateControls() {
    std::vector<UVCControl> controls;
    if (!impl_) return controls;

    // VideoProcAmp properties
    if (impl_->videoProcAmp) {
        struct { const char* name; long prop; } vpProps[] = {
            {"Brightness",     VideoProcAmp_Brightness},
            {"Contrast",       VideoProcAmp_Contrast},
            {"Hue",            VideoProcAmp_Hue},
            {"Saturation",     VideoProcAmp_Saturation},
            {"Sharpness",      VideoProcAmp_Sharpness},
            {"Gamma",          VideoProcAmp_Gamma},
            {"WhiteBalance",   VideoProcAmp_WhiteBalance},
            {"BacklightComp",  VideoProcAmp_BacklightCompensation},
            {"Gain",           VideoProcAmp_Gain},
        };
        for (auto& p : vpProps) {
            long mn, mx, step, def, caps;
            if (SUCCEEDED(impl_->videoProcAmp->GetRange(
                    p.prop, &mn, &mx, &step, &def, &caps))) {
                UVCControl ctrl;
                ctrl.name      = p.name;
                ctrl.min       = mn;
                ctrl.max       = mx;
                ctrl.step      = step;
                ctrl.defaultVal = def;
                ctrl.capsFlags = caps;
                ctrl.isCamera  = false;
                ctrl.property  = p.prop;
                ctrl.readOnly  = !(caps & VideoProcAmp_Flags_Manual);
                controls.push_back(ctrl);
            }
        }
    }

    // CameraControl properties
    if (impl_->cameraControl) {
        struct { const char* name; long prop; } ccProps[] = {
            {"Pan",      CameraControl_Pan},
            {"Tilt",     CameraControl_Tilt},
            {"Roll",     CameraControl_Roll},
            {"Zoom",     CameraControl_Zoom},
            {"Exposure", CameraControl_Exposure},
            {"Iris",     CameraControl_Iris},
            {"Focus",    CameraControl_Focus},
        };
        for (auto& p : ccProps) {
            long mn, mx, step, def, caps;
            if (SUCCEEDED(impl_->cameraControl->GetRange(
                    p.prop, &mn, &mx, &step, &def, &caps))) {
                UVCControl ctrl;
                ctrl.name      = p.name;
                ctrl.min       = mn;
                ctrl.max       = mx;
                ctrl.step      = step;
                ctrl.defaultVal = def;
                ctrl.capsFlags = caps;
                ctrl.isCamera  = true;
                ctrl.property  = p.prop;
                ctrl.readOnly  = !(caps & CameraControl_Flags_Manual);
                controls.push_back(ctrl);
            }
        }
    }

    return controls;
}

// SEH wrappers isolate driver-level access violations from C++ frames.
// MSVC requires __try/__except to be in functions without C++ objects.
static int TrySafeGetVPA(IAMVideoProcAmp* vpa, long prop, long* val, long* flags) {
    __try {
        return SUCCEEDED(vpa->Get(prop, val, flags)) ? 0 : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        fprintf(stderr, "[DSCapture] SEH exception in VideoProcAmp::Get prop=%ld\n", prop);
        return -2;
    }
}
static int TrySafeSetVPA(IAMVideoProcAmp* vpa, long prop, long val, long flags) {
    __try {
        return SUCCEEDED(vpa->Set(prop, val, flags)) ? 0 : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        fprintf(stderr, "[DSCapture] SEH exception in VideoProcAmp::Set prop=%ld val=%ld\n", prop, val);
        return -2;
    }
}
static int TrySafeGetCC(IAMCameraControl* cc, long prop, long* val, long* flags) {
    __try {
        return SUCCEEDED(cc->Get(prop, val, flags)) ? 0 : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        fprintf(stderr, "[DSCapture] SEH exception in CameraControl::Get prop=%ld\n", prop);
        return -2;
    }
}
static int TrySafeSetCC(IAMCameraControl* cc, long prop, long val, long flags) {
    __try {
        return SUCCEEDED(cc->Set(prop, val, flags)) ? 0 : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        fprintf(stderr, "[DSCapture] SEH exception in CameraControl::Set prop=%ld val=%ld\n", prop, val);
        return -2;
    }
}

int DSCapture::GetControlValue(const UVCControl& ctrl, long& value, long& flags) {
    if (!impl_ || !IsOpen()) return -1;

    if (ctrl.isCamera && impl_->cameraControl)
        return TrySafeGetCC(impl_->cameraControl, ctrl.property, &value, &flags);
    if (!ctrl.isCamera && impl_->videoProcAmp)
        return TrySafeGetVPA(impl_->videoProcAmp, ctrl.property, &value, &flags);
    return -1;
}

int DSCapture::SetControlValue(const UVCControl& ctrl, long value, long flags) {
    if (!impl_ || !IsOpen()) {
        fprintf(stderr, "[DSCapture::SetControlValue] skipped — camera not open (%s=%ld)\n",
                ctrl.name.c_str(), value);
        return -1;
    }

    int ret;
    if (ctrl.isCamera && impl_->cameraControl)
        ret = TrySafeSetCC(impl_->cameraControl, ctrl.property, value, flags);
    else if (!ctrl.isCamera && impl_->videoProcAmp)
        ret = TrySafeSetVPA(impl_->videoProcAmp, ctrl.property, value, flags);
    else
        return -1;

    if (ret != 0)
        fprintf(stderr, "[DSCapture::SetControlValue] failed ret=%d %s=%ld\n",
                ret, ctrl.name.c_str(), value);
    return ret;
}

// ============================================================================
// Extension Units — not available via DirectShow
// ============================================================================

std::vector<XUControl> DSCapture::EnumerateExtensionControls() { return {}; }
int  DSCapture::GetXUControlValue(const XUControl&, long&) { return -1; }
int  DSCapture::SetXUControlValue(const XUControl&, long)  { return -1; }
bool DSCapture::HasExtensionUnits() const { return false; }

// ============================================================================
// Exposure
// DirectShow CameraControl_Exposure uses log2(seconds).
// ms = 2^value * 1000   ⟺   value = log2(ms / 1000)
// ============================================================================

int DSCapture::SetExposure(double ms) {
    if (!impl_ || !impl_->cameraControl) return -1;

    long dsVal = (long)std::round(std::log2(ms / 1000.0));
    HRESULT hr = impl_->cameraControl->Set(CameraControl_Exposure, dsVal,
                                           CameraControl_Flags_Manual);
    if (SUCCEEDED(hr)) {
        exposureMs_ = ms;
        return 0;
    }
    return -1;
}

double DSCapture::GetExposure() const {
    if (!impl_ || !impl_->cameraControl) return exposureMs_;

    long dsVal = 0, flags = 0;
    HRESULT hr = impl_->cameraControl->Get(CameraControl_Exposure, &dsVal, &flags);
    if (SUCCEEDED(hr)) {
        exposureMs_ = std::pow(2.0, dsVal) * 1000.0;
    }
    return exposureMs_;
}

bool DSCapture::SupportsManualExposure() const {
    if (!impl_ || !impl_->cameraControl) return false;
    long minV, maxV, step, def, caps;
    HRESULT hr = impl_->cameraControl->GetRange(CameraControl_Exposure,
                                                &minV, &maxV, &step, &def, &caps);
    return SUCCEEDED(hr) && (caps & CameraControl_Flags_Manual);
}

// ============================================================================
// ROI (software crop)
// ============================================================================

int DSCapture::SetROI(unsigned x, unsigned y, unsigned w, unsigned h) {
    if (x + w > width_ || y + h > height_) return -1;
    roiX_ = x; roiY_ = y; roiW_ = w; roiH_ = h;
    return 0;
}

int DSCapture::GetROI(unsigned& x, unsigned& y, unsigned& w, unsigned& h) const {
    x = roiX_; y = roiY_;
    w = roiW_ ? roiW_ : width_;
    h = roiH_ ? roiH_ : height_;
    return 0;
}

void DSCapture::ClearROI() { roiX_ = roiY_ = roiW_ = roiH_ = 0; }
bool DSCapture::HasHardwareROI() const { return false; }

// ============================================================================
// Frame rate
// ============================================================================

double DSCapture::GetFrameRate() const { return fps_; }

std::string DSCapture::GetOrientationSummary() const {
    std::ostringstream oss;
    oss << "stride=" << signedStride_
        << " layout=" << (bottomUp_ ? "bottom-up" : "top-down");
    return oss.str();
}

// ============================================================================
// OnFrame — not used directly (callback goes through DSGrabberCB)
// ============================================================================

void DSCapture::OnFrame(const unsigned char*, long) {}
