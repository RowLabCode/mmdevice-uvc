// test_ds_minimal.cpp — Minimal DirectShow BindToObject test
// Mirrors exactly what OpenCV's videoInput library does
#include <dshow.h>
#include <cstdio>

#pragma comment(lib, "strmiids.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

int main() {
    printf("=== Minimal DirectShow Test ===\n\n");

    // Match OpenCV: CoInitialize(NULL) = STA
    HRESULT hr = CoInitialize(NULL);
    printf("CoInitialize: 0x%08X\n", (unsigned)hr);

    ICreateDevEnum* pDevEnum = NULL;
    hr = CoCreateInstance(CLSID_SystemDeviceEnum, NULL, CLSCTX_INPROC_SERVER,
                          IID_ICreateDevEnum, (void**)&pDevEnum);
    printf("CoCreateInstance(SystemDeviceEnum): 0x%08X\n", (unsigned)hr);
    if (FAILED(hr)) return 1;

    IEnumMoniker* pEnum = NULL;
    hr = pDevEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &pEnum, 0);
    printf("CreateClassEnumerator: 0x%08X\n", (unsigned)hr);
    if (hr != S_OK || !pEnum) { pDevEnum->Release(); return 1; }

    IMoniker* pMoniker = NULL;
    int idx = 0;
    while (pEnum->Next(1, &pMoniker, NULL) == S_OK) {
        // Get device name
        IPropertyBag* pBag = NULL;
        pMoniker->BindToStorage(0, 0, IID_IPropertyBag, (void**)&pBag);
        VARIANT var;
        VariantInit(&var);
        if (pBag) {
            pBag->Read(L"FriendlyName", &var, NULL);
            printf("\n[%d] %ls\n", idx, var.bstrVal ? var.bstrVal : L"<unknown>");
            VariantClear(&var);
            pBag->Release();
        }

        // Try BindToObject — this is the call that fails
        IBaseFilter* pFilter = NULL;
        hr = pMoniker->BindToObject(0, 0, IID_IBaseFilter, (void**)&pFilter);
        printf("    BindToObject: 0x%08X", (unsigned)hr);
        if (SUCCEEDED(hr) && pFilter) {
            printf(" -> SUCCESS!\n");

            // Try to build a simple graph
            IGraphBuilder* pGraph = NULL;
            hr = CoCreateInstance(CLSID_FilterGraph, NULL, CLSCTX_INPROC_SERVER,
                                  IID_IGraphBuilder, (void**)&pGraph);
            if (SUCCEEDED(hr)) {
                pGraph->AddFilter(pFilter, L"Source");
                printf("    AddFilter: OK\n");

                // Get IAMStreamConfig
                ICaptureGraphBuilder2* pBuilder = NULL;
                hr = CoCreateInstance(CLSID_CaptureGraphBuilder2, NULL,
                                      CLSCTX_INPROC_SERVER,
                                      IID_ICaptureGraphBuilder2, (void**)&pBuilder);
                if (SUCCEEDED(hr)) {
                    pBuilder->SetFiltergraph(pGraph);
                    IAMStreamConfig* pConfig = NULL;
                    hr = pBuilder->FindInterface(&PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video,
                                                  pFilter, IID_IAMStreamConfig,
                                                  (void**)&pConfig);
                    if (SUCCEEDED(hr) && pConfig) {
                        int count = 0, size = 0;
                        pConfig->GetNumberOfCapabilities(&count, &size);
                        printf("    Stream capabilities: %d\n", count);
                        pConfig->Release();
                    }
                    pBuilder->Release();
                }
                pGraph->Release();
            }
            pFilter->Release();
        } else {
            printf(" -> FAILED\n");
        }

        pMoniker->Release();
        pMoniker = NULL;
        idx++;
    }

    pEnum->Release();
    pDevEnum->Release();
    CoUninitialize();

    printf("\n=== Done ===\n");
    return 0;
}
