// test_ipu_open.cpp — diagnostic for Intel IPU6 camera activation
#include "MFCapture.h"
#include <cstdio>
#include <string>
#include <dshow.h>

// WinRT / C++/WinRT headers for MediaCapture
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Media.Capture.h>
#include <winrt/Windows.Media.Capture.Frames.h>
#include <winrt/Windows.Media.MediaProperties.h>
#include <winrt/Windows.Devices.Enumeration.h>

#pragma comment(lib, "strmiids.lib")
#pragma comment(lib, "windowsapp.lib")

// Try to open via DirectShow graph
static HRESULT TryDirectShow(const WCHAR* friendlyName) {
    ICreateDevEnum* pDevEnum = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_SystemDeviceEnum, nullptr,
        CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pDevEnum));
    if (FAILED(hr)) return hr;

    IEnumMoniker* pEnum = nullptr;
    hr = pDevEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &pEnum, 0);
    pDevEnum->Release();
    if (hr != S_OK || !pEnum) return E_FAIL;

    IMoniker* pMoniker = nullptr;
    while (pEnum->Next(1, &pMoniker, nullptr) == S_OK) {
        IPropertyBag* pBag = nullptr;
        hr = pMoniker->BindToStorage(nullptr, nullptr, IID_PPV_ARGS(&pBag));
        if (SUCCEEDED(hr)) {
            VARIANT var;
            VariantInit(&var);
            hr = pBag->Read(L"FriendlyName", &var, nullptr);
            if (SUCCEEDED(hr)) {
                printf("    DS device: %ls\n", var.bstrVal);
                if (wcsstr(var.bstrVal, friendlyName) ||
                    wcsstr(var.bstrVal, L"Webcam") ||
                    wcsstr(var.bstrVal, L"INT3480")) {
                    printf("    -> Trying BindToObject... ");
                    IBaseFilter* pFilter = nullptr;
                    hr = pMoniker->BindToObject(nullptr, nullptr,
                        IID_IBaseFilter, (void**)&pFilter);
                    if (SUCCEEDED(hr)) {
                        printf("OK!\n");
                        // Try to get a capture pin
                        IEnumPins* pPins = nullptr;
                        pFilter->EnumPins(&pPins);
                        if (pPins) {
                            IPin* pPin = nullptr;
                            int pinCount = 0;
                            while (pPins->Next(1, &pPin, nullptr) == S_OK) {
                                PIN_INFO pinInfo = {};
                                pPin->QueryPinInfo(&pinInfo);
                                printf("      Pin: %ls (%s)\n", pinInfo.achName,
                                    pinInfo.dir == PINDIR_OUTPUT ? "OUT" : "IN");
                                if (pinInfo.pFilter) pinInfo.pFilter->Release();
                                pPin->Release();
                                pinCount++;
                            }
                            pPins->Release();
                            printf("      Total pins: %d\n", pinCount);
                        }
                        pFilter->Release();
                    } else {
                        printf("FAILED (0x%08lX)\n", hr);
                    }
                }
            }
            VariantClear(&var);
            pBag->Release();
        }
        pMoniker->Release();
    }
    pEnum->Release();
    return S_OK;
}

// Try multiple activation strategies for the integrated webcam
int main() {
    printf("=== IPU6 Camera Activation Diagnostic ===\n\n");

    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION);

    // 1) Enumerate
    IMFAttributes* attr = nullptr;
    MFCreateAttributes(&attr, 1);
    attr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                  MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);

    IMFActivate** devices = nullptr;
    UINT32 count = 0;
    HRESULT hr = MFEnumDeviceSources(attr, &devices, &count);
    attr->Release();

    if (FAILED(hr) || count == 0) {
        printf("No cameras found (hr=0x%08lX, count=%u)\n", hr, count);
        MFShutdown(); CoUninitialize();
        return 1;
    }

    printf("Found %u MF camera(s)\n\n", count);

    for (UINT32 i = 0; i < count; i++) {
        WCHAR* name = nullptr; UINT32 nameLen = 0;
        devices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME,
                                       &name, &nameLen);
        WCHAR* link = nullptr; UINT32 linkLen = 0;
        devices[i]->GetAllocatedString(
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
            &link, &linkLen);

        printf("[%u] %ls\n    Link: %ls\n", i, name ? name : L"(null)",
               link ? link : L"(null)");

        std::wstring symLink = link ? link : L"";
        if (name) CoTaskMemFree(name);
        if (link) CoTaskMemFree(link);

        // Strategy 1: ActivateObject
        printf("  Strategy 1 (ActivateObject): ");
        IMFMediaSource* src1 = nullptr;
        hr = devices[i]->ActivateObject(IID_PPV_ARGS(&src1));
        if (SUCCEEDED(hr)) {
            printf("OK!\n");
            // Check presentation descriptor
            IMFPresentationDescriptor* pd = nullptr;
            hr = src1->CreatePresentationDescriptor(&pd);
            if (SUCCEEDED(hr)) {
                DWORD streamCount = 0;
                pd->GetStreamDescriptorCount(&streamCount);
                printf("    Streams: %lu\n", streamCount);
                pd->Release();
            }
            src1->Shutdown(); src1->Release();
        } else {
            printf("FAILED (0x%08lX)\n", hr);
        }

        // Strategy 2: MFCreateDeviceSource with symlink
        printf("  Strategy 2 (MFCreateDeviceSource): ");
        if (!symLink.empty()) {
            IMFAttributes* srcAttr = nullptr;
            MFCreateAttributes(&srcAttr, 2);
            srcAttr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                             MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
            srcAttr->SetString(
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                symLink.c_str());
            IMFMediaSource* src2 = nullptr;
            hr = MFCreateDeviceSource(srcAttr, &src2);
            srcAttr->Release();
            if (SUCCEEDED(hr)) {
                printf("OK!\n");
                src2->Shutdown(); src2->Release();
            } else {
                printf("FAILED (0x%08lX)\n", hr);
            }
        } else {
            printf("SKIP\n");
        }

        printf("\n");
    }

    for (UINT32 i = 0; i < count; i++) devices[i]->Release();
    CoTaskMemFree(devices);

    // DirectShow enumeration
    printf("=== DirectShow Enumeration ===\n");
    TryDirectShow(L"Integrated");
    printf("\n");

    // Also try Windows.Devices.Enumeration via DeviceInformation
    printf("=== Checking Frame Server (FrameServerMonitor) ===\n");
    // Try enumerating with FrameServer-specific attributes
    {
        IMFAttributes* fsAttr = nullptr;
        MFCreateAttributes(&fsAttr, 2);
        fsAttr->SetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                       MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        // Try with transform category
        IMFActivate** fsDevices = nullptr;
        UINT32 fsCount = 0;
        hr = MFEnumDeviceSources(fsAttr, &fsDevices, &fsCount);
        fsAttr->Release();
        printf("  MF sources: %u\n", fsCount);
        for (UINT32 i = 0; i < fsCount; i++) {
            WCHAR* n = nullptr; UINT32 nl = 0;
            fsDevices[i]->GetAllocatedString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME,
                                             &n, &nl);
            // Try getting additional attributes
            UINT32 hwMode = 0;
            fsDevices[i]->GetUINT32(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_HW_SOURCE,
                                    &hwMode);
            printf("  [%u] %ls (hwSource=%u)\n", i, n ? n : L"(null)", hwMode);
            if (n) CoTaskMemFree(n);
            fsDevices[i]->Release();
        }
        if (fsDevices) CoTaskMemFree(fsDevices);
    }

    MFShutdown();
    CoUninitialize();

    // === WinRT MediaCapture Test ===
    printf("\n=== WinRT MediaCapture Test ===\n");
    try {
        winrt::init_apartment(winrt::apartment_type::single_threaded);

        // Enumerate video capture devices via WinRT
        using namespace winrt::Windows::Devices::Enumeration;
        using namespace winrt::Windows::Media::Capture;
        using namespace winrt::Windows::Media::Capture::Frames;

        auto selector = MediaFrameSourceGroup::GetDeviceSelector();
        auto deviceList = DeviceInformation::FindAllAsync(selector).get();
        printf("WinRT frame source groups: %u\n", deviceList.Size());
        for (uint32_t i = 0; i < deviceList.Size(); i++) {
            auto dev = deviceList.GetAt(i);
            printf("  [%u] %ls\n       ID: %ls\n",
                i, dev.Name().c_str(), dev.Id().c_str());
        }

        // Also enumerate via standard video capture selector
        auto vidDevices = DeviceInformation::FindAllAsync(
            winrt::hstring(L"System.Devices.InterfaceClassGuid:=\"{E5323777-F976-4F5B-9B55-B94699C46E44}\"")).get();
        printf("\nWinRT video capture interfaces: %u\n", vidDevices.Size());
        for (uint32_t i = 0; i < vidDevices.Size(); i++) {
            auto dev = vidDevices.GetAt(i);
            printf("  [%u] %ls\n       ID: %ls\n       Enabled: %s\n",
                i, dev.Name().c_str(), dev.Id().c_str(),
                dev.IsEnabled() ? "true" : "false");
        }

        // Try to open each MediaFrameSourceGroup as MediaCapture
        for (uint32_t i = 0; i < deviceList.Size(); i++) {
            auto dev = deviceList.GetAt(i);
            printf("\nTrying MediaCapture with '%ls'... ", dev.Name().c_str());
            try {
                auto sourceGroup = MediaFrameSourceGroup::FromIdAsync(dev.Id()).get();
                if (!sourceGroup) {
                    printf("SKIP (null group)\n");
                    continue;
                }

                MediaCaptureInitializationSettings settings;
                settings.SourceGroup(sourceGroup);
                settings.SharingMode(MediaCaptureSharingMode::SharedReadOnly);
                settings.MemoryPreference(MediaCaptureMemoryPreference::Cpu);
                settings.StreamingCaptureMode(StreamingCaptureMode::Video);

                MediaCapture capture;
                capture.InitializeAsync(settings).get();
                printf("OK!\n");

                // List frame sources
                auto sources = capture.FrameSources();
                printf("  Frame sources: %u\n", sources.Size());
                for (auto const& pair : sources) {
                    auto info = pair.Value().Info();
                    printf("    Source: %ls (kind=%d, type=%d)\n",
                        info.Id().c_str(),
                        (int)info.SourceKind(),
                        (int)info.MediaStreamType());
                    // List supported formats
                    auto formats = pair.Value().SupportedFormats();
                    printf("    Formats: %u\n", formats.Size());
                    for (uint32_t f = 0; f < formats.Size() && f < 5; f++) {
                        auto fmt = formats.GetAt(f);
                        auto vf = fmt.VideoFormat();
                        printf("      %ux%u @ %.1f fps (%ls)\n",
                            vf.Width(), vf.Height(),
                            (double)fmt.FrameRate().Numerator() /
                                fmt.FrameRate().Denominator(),
                            fmt.Subtype().c_str());
                    }
                    if (formats.Size() > 5)
                        printf("      ... +%u more\n", formats.Size() - 5);
                }

                capture.Close();
            } catch (winrt::hresult_error const& ex) {
                printf("FAILED (0x%08X: %ls)\n",
                    (unsigned)ex.code(), ex.message().c_str());
            }
        }

        winrt::uninit_apartment();
    } catch (winrt::hresult_error const& ex) {
        printf("WinRT error: 0x%08X: %ls\n",
            (unsigned)ex.code(), ex.message().c_str());
    } catch (std::exception const& ex) {
        printf("Exception: %s\n", ex.what());
    }

    printf("\nDone.\n");
    return 0;
}
