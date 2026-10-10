#pragma once

#include "CaptureTypes.h"
#include <mfapi.h>
#include <mfidl.h>
#include <wrl.h>
#include <mutex>
#include <algorithm>
#include <cwctype>
#include <unordered_map>
#include <sstream>

// Activity is advisory, not an exclusive ownership check: Windows supports
// shared capture. All property reads use cached notifications and never wait
// for the activity service or open a camera.
class CameraActivityCallback final : public Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
    IMFSensorActivitiesReportCallback, Microsoft::WRL::FtmBase> {
public:
    STDMETHODIMP OnActivitiesReport(IMFSensorActivitiesReport* reports) override {
        try {
            ULONG count = 0;
            if (FAILED(reports->GetCount(&count))) return S_OK;
            for (ULONG i = 0; i < count; ++i) {
                Microsoft::WRL::ComPtr<IMFSensorActivityReport> report;
                if (FAILED(reports->GetActivityReport(i, &report))) continue;
                wchar_t link[32768]{};
                ULONG written = 0, processes = 0;
                if (FAILED(report->GetSymbolicLink(link, 32768, &written)) ||
                    FAILED(report->GetProcessCount(&processes))) continue;
                std::vector<ULONG> pids;
                bool complete = true;
                for (ULONG p = 0; p < processes; ++p) {
                    Microsoft::WRL::ComPtr<IMFSensorProcessActivity> process;
                    BOOL streaming = FALSE;
                    ULONG pid = 0;
                    if (FAILED(report->GetProcessActivity(p, &process)) ||
                        FAILED(process->GetStreamingState(&streaming)) ||
                        FAILED(process->GetProcessId(&pid))) {
                        complete = false;
                        break;
                    }
                    if (streaming) pids.push_back(pid);
                }
                if (complete) {
                    std::wstring key(link);
                    std::transform(key.begin(), key.end(), key.begin(), towlower);
                    std::lock_guard<std::mutex> lock(mutex_);
                    activity_[key] = std::move(pids);
                }
            }
        } catch (...) {
            // Never let a C++ exception escape a COM callback.
        }
        return S_OK;
    }

    std::string Status(std::wstring link) {
        std::transform(link.begin(), link.end(), link.begin(), towlower);
        std::vector<ULONG> pids;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto found = activity_.find(link);
            if (found == activity_.end()) return "No Windows activity report; checked when opening";
            pids = found->second;
        }
        if (pids.empty()) return "No active use reported by Windows; checked when opening";
        std::ostringstream text;
        text << "In use by ";
        for (size_t i = 0; i < pids.size(); ++i) {
            if (i) text << ", ";
            HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pids[i]);
            wchar_t path[32768]{};
            DWORD length = 32768;
            std::wstring name;
            if (process) {
                if (QueryFullProcessImageNameW(process, 0, path, &length)) {
                    name = path;
                    const auto slash = name.find_last_of(L"\\/");
                    if (slash != std::wstring::npos) name.erase(0, slash + 1);
                }
                CloseHandle(process);
            }
            if (!name.empty()) {
                int bytes = WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, nullptr, 0, nullptr, nullptr);
                std::string utf8(static_cast<size_t>(bytes), '\0');
                WideCharToMultiByte(CP_UTF8, 0, name.c_str(), -1, &utf8[0], bytes, nullptr, nullptr);
                text << utf8.c_str() << " ";
            }
            text << "(PID " << pids[i] << ")";
        }
        text << "; shared access may be possible";
        return text.str();
    }
private:
    std::mutex mutex_;
    std::unordered_map<std::wstring, std::vector<ULONG>> activity_;
};

class CameraActivityMonitor {
public:
    CameraActivityMonitor() = default;
    CameraActivityMonitor(const CameraActivityMonitor&) = delete;
    CameraActivityMonitor& operator=(const CameraActivityMonitor&) = delete;
    ~CameraActivityMonitor() { Stop(); }

    void Start() {
        if (attempted_) return;
        attempted_ = true;
        HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(com) && com != RPC_E_CHANGED_MODE) return;
        if (SUCCEEDED(MFStartup(MF_VERSION))) {
            mfStarted_ = true;
            library_ = LoadLibraryExW(L"Mfsensorgroup.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            using CreateMonitor = HRESULT (WINAPI*)(IMFSensorActivitiesReportCallback*, IMFSensorActivityMonitor**);
            auto create = library_ ? reinterpret_cast<CreateMonitor>(
                GetProcAddress(library_, "MFCreateSensorActivityMonitor")) : nullptr;
            if (create) {
                callback_ = Microsoft::WRL::Make<CameraActivityCallback>();
                if (callback_ && SUCCEEDED(create(callback_.Get(), &monitor_)) &&
                    SUCCEEDED(monitor_->Start())) available_ = true;
            }
        }
        if (SUCCEEDED(com)) CoUninitialize();
    }

    void Stop() {
        if (monitor_) {
            monitor_->Stop();
            Microsoft::WRL::ComPtr<IMFShutdown> shutdown;
            if (SUCCEEDED(monitor_.As(&shutdown))) shutdown->Shutdown();
            monitor_.Reset();
        }
        callback_.Reset();
        if (library_) { FreeLibrary(library_); library_ = nullptr; }
        if (mfStarted_) { MFShutdown(); mfStarted_ = false; }
        available_ = false;
    }

    std::string Status(const MFDeviceInfo& device) {
        return available_ ? callback_->Status(device.symbolicLink)
                          : "Windows activity unavailable; checked when opening";
    }
private:
    bool attempted_ = false, mfStarted_ = false, available_ = false;
    HMODULE library_ = nullptr;
    Microsoft::WRL::ComPtr<CameraActivityCallback> callback_;
    Microsoft::WRL::ComPtr<IMFSensorActivityMonitor> monitor_;
};
