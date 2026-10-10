#include "CameraClaimRegistry.h"
#include "CameraActivityMonitor.h"
#include <iostream>
#include "MMDevice.h"
#include <thread>
#include <stdexcept>

using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Make;
using Microsoft::WRL::RuntimeClass;
using Microsoft::WRL::RuntimeClassFlags;
using Microsoft::WRL::ClassicCom;

static void Require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

class Process final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFSensorProcessActivity> {
public:
    bool streaming = true;
    STDMETHODIMP GetProcessId(ULONG* value) override { *value = GetCurrentProcessId(); return S_OK; }
    STDMETHODIMP GetStreamingState(BOOL* value) override { *value = streaming; return S_OK; }
    STDMETHODIMP GetStreamingMode(MFSensorDeviceMode* value) override { *value = static_cast<MFSensorDeviceMode>(0); return S_OK; }
    STDMETHODIMP GetReportTime(FILETIME* value) override { *value = {}; return S_OK; }
};

class Report final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFSensorActivityReport> {
public:
    ComPtr<Process> process = Make<Process>();
    STDMETHODIMP GetFriendlyName(LPWSTR value, ULONG size, ULONG* written) override {
        if (size < 7) return E_INVALIDARG;
        wcscpy_s(value, size, L"Webcam"); *written = 7; return S_OK;
    }
    STDMETHODIMP GetSymbolicLink(LPWSTR value, ULONG size, ULONG* written) override {
        if (size < 12) return E_INVALIDARG;
        wcscpy_s(value, size, L"device-link"); *written = 12; return S_OK;
    }
    STDMETHODIMP GetProcessCount(ULONG* value) override { *value = 1; return S_OK; }
    STDMETHODIMP GetProcessActivity(ULONG index, IMFSensorProcessActivity** value) override {
        return index == 0 ? process.CopyTo(value) : E_INVALIDARG;
    }
};

class Reports final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMFSensorActivitiesReport> {
public:
    ComPtr<Report> report = Make<Report>();
    STDMETHODIMP GetCount(ULONG* value) override { *value = 1; return S_OK; }
    STDMETHODIMP GetActivityReport(ULONG index, IMFSensorActivityReport** value) override {
        return index == 0 ? report.CopyTo(value) : E_INVALIDARG;
    }
    STDMETHODIMP GetActivityReportByDeviceName(LPCWSTR, IMFSensorActivityReport** value) override {
        return report.CopyTo(value);
    }
};

static void Child(const std::wstring& argument) {
    wchar_t executable[MAX_PATH]{};
    Require(GetModuleFileNameW(nullptr, executable, MAX_PATH) != 0, "Cannot find test executable");
    std::wstring command = L"\"" + std::wstring(executable) + L"\" " + argument;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    Require(CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                           nullptr, nullptr, &startup, &process), "Cannot launch test child");
    DWORD wait = WaitForSingleObject(process.hProcess, 5000);
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    Require(wait == WAIT_OBJECT_0 && code == 0, "Cross-process test failed");
}

int wmain(int argc, wchar_t** argv) {
    try {
        const std::wstring run = argc > 2 ? argv[2] : std::to_wstring(GetCurrentProcessId());
        const std::wstring key = L"unit-test:" + run;
        int owner = 0, other = 0;
        if (argc > 1 && std::wstring(argv[1]) == L"--collision") {
            Require(!TryClaimCameraDevice(key, &owner), "Another process acquired claimed camera");
            return 0;
        }
        if (argc > 1 && std::wstring(argv[1]) == L"--abandon") {
            Require(TryClaimCameraDevice(key + L"-abandon", &owner), "Child cannot acquire claim");
            return 0; // No release: exercise OS cleanup on process exit.
        }
        Require(TryClaimCameraDevice(key, &owner), "Cannot acquire initial claim");
        Require(TryClaimCameraDevice(key, &owner), "Same owner must be idempotent");
        Require(!TryClaimCameraDevice(key, &other), "Duplicate instance acquired claim");
        ReleaseClaimedCameraDevice(key, &other);
        Require(IsCameraDeviceClaimed(key, &other), "Wrong owner released claim");
        Child(L"--collision " + run);
        std::thread release([&] { ReleaseClaimedCameraDevice(key, &owner); });
        release.join();
        Require(TryClaimCameraDevice(key, &other), "Cannot release on a different thread");
        ReleaseClaimedCameraDevice(key, &other);
        Child(L"--abandon " + run);
        Require(TryClaimCameraDevice(key + L"-abandon", &owner), "Exited child left a stale claim");
        ReleaseClaimedCameraDevice(key + L"-abandon", &owner);

        MFDeviceInfo first{};
        first.symbolicLink = L"DEVICE-LINK";
        MFDeviceInfo same{};
        same.symbolicLink = L"device-link";
        Require(MakeCameraClaimKey(first) == MakeCameraClaimKey(same), "Device identities are case sensitive");
        same.symbolicLink = L"other-link";
        Require(MakeCameraClaimKey(first) != MakeCameraClaimKey(same), "Different cameras share identity");

        HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        auto callback = Make<CameraActivityCallback>();
        auto reports = Make<Reports>();
        Require(SUCCEEDED(callback->OnActivitiesReport(reports.Get())), "Cannot parse activity report");
        auto status = callback->Status(L"DEVICE-LINK");
        Require(status.find("PID " + std::to_string(GetCurrentProcessId())) != std::string::npos,
                "Streaming process missing from status");
        reports->report->process->streaming = false;
        callback->OnActivitiesReport(reports.Get());
        Require(callback->Status(L"device-link").find("No active use") != std::string::npos,
                "Inactive process reported as using camera");
        Require(callback->Status(L"unknown").find("No Windows activity report") != std::string::npos,
                "Missing report reported as available");
        CameraActivityMonitor monitor;
        monitor.Start();
        std::cout << "Windows activity smoke check: " << monitor.Status(first) << '\n';
        monitor.Stop();
        if (SUCCEEDED(com)) CoUninitialize();
        // Loading and deleting adapters without Initialize must release monitor
        // callbacks and must not touch an already-deleted sequence thread.
        HMODULE driver = LoadLibraryW(L"mmgr_dal_UVCCamera.dll");
        Require(driver != nullptr, "Cannot load built driver");
        auto create = reinterpret_cast<MM::Device* (*)(const char*)>(GetProcAddress(driver, "CreateDevice"));
        auto destroy = reinterpret_cast<void (*)(MM::Device*)>(GetProcAddress(driver, "DeleteDevice"));
        Require(create && destroy, "Driver lifecycle exports missing");
        for (const char* name : {"UVCCamera", "IPUCamera"}) {
            MM::Device* device = create(name);
            Require(device != nullptr, "Cannot create camera adapter");
            char usage[MM::MaxStrLength]{};
            Require(device->GetProperty("CameraUsage", usage) == DEVICE_OK, "CameraUsage property missing");
            std::cout << name << " CameraUsage: " << usage << '\n';
            destroy(device);
        }
        FreeLibrary(driver);
        std::cout << "Camera availability tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
