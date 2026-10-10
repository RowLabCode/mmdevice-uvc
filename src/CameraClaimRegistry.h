#pragma once

#include "CaptureTypes.h"

#include <algorithm>
#include <cwctype>
#include <mutex>
#include <string>
#include <unordered_map>
#include <bcrypt.h>
#include <array>

#pragma comment(lib, "bcrypt.lib")

inline std::wstring NormalizeCameraClaimValue(const std::wstring& value) {
    std::wstring normalized = value;
    std::transform(
        normalized.begin(),
        normalized.end(),
        normalized.begin(),
        [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); }
    );
    return normalized;
}

inline std::wstring MakeCameraClaimKey(const MFDeviceInfo& device) {
    if (!device.symbolicLink.empty())
        return L"link:" + NormalizeCameraClaimValue(device.symbolicLink);
    if (!device.deviceId.empty())
        return L"id:" + NormalizeCameraClaimValue(device.deviceId);
    if (!device.friendlyName.empty())
        return L"name:" + NormalizeCameraClaimValue(device.friendlyName);
    return {};
}

struct CameraClaimRegistryState {
    std::mutex mutex;
    std::unordered_map<std::wstring, const void*> owners;
    std::unordered_map<std::wstring, HANDLE> processLocks;
};

inline CameraClaimRegistryState& CameraClaimRegistry() {
    static CameraClaimRegistryState registry;
    return registry;
}


// Exclusive, delete-on-close file handles work across worker processes and can
// be released on a different thread from Initialize(). Windows releases them
// automatically if a camera worker exits without calling Shutdown().
inline HANDLE OpenCameraProcessClaim(const std::wstring& claimKey) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::array<unsigned char, 32> digest{};
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
        return INVALID_HANDLE_VALUE;
    NTSTATUS status = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0);
    if (status >= 0)
        status = BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(claimKey.data())),
                                static_cast<ULONG>(claimKey.size() * sizeof(wchar_t)), 0);
    if (status >= 0)
        status = BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0);
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (status < 0)
        return INVALID_HANDLE_VALUE;

    wchar_t temp[MAX_PATH + 1]{};
    const DWORD length = GetTempPathW(MAX_PATH + 1, temp);
    if (length == 0 || length > MAX_PATH)
        return INVALID_HANDLE_VALUE;
    std::wstring directory = std::wstring(temp) + L"mmdevice-uvc-claims";
    if (!CreateDirectoryW(directory.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
        return INVALID_HANDLE_VALUE;
    std::wstring path = directory + L"\\";
    for (unsigned char byte : digest) {
        path += L"0123456789abcdef"[byte >> 4];
        path += L"0123456789abcdef"[byte & 15];
    }
    return CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                       FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
}

inline bool IsCameraDeviceClaimed(const std::wstring& claimKey, const void* owner) {
    if (claimKey.empty()) return false;
    auto& registry = CameraClaimRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto it = registry.owners.find(claimKey);
    if (it != registry.owners.end()) return it->second != owner;
    HANDLE handle = OpenCameraProcessClaim(claimKey);
    if (handle == INVALID_HANDLE_VALUE) return true;
    CloseHandle(handle);
    return false;
}

inline bool TryClaimCameraDevice(const std::wstring& claimKey, const void* owner) {
    if (claimKey.empty())
        return true;

    auto& registry = CameraClaimRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto it = registry.owners.find(claimKey);
    if (it != registry.owners.end())
        return it->second == owner;
    HANDLE handle = OpenCameraProcessClaim(claimKey);
    if (handle == INVALID_HANDLE_VALUE)
        return false;
    registry.processLocks[claimKey] = handle;
    registry.owners[claimKey] = owner;
    return true;
}

inline void ReleaseClaimedCameraDevice(const std::wstring& claimKey, const void* owner) {
    if (claimKey.empty())
        return;

    auto& registry = CameraClaimRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    auto it = registry.owners.find(claimKey);
    if (it != registry.owners.end() && it->second == owner) {
        auto handle = registry.processLocks.find(claimKey);
        if (handle != registry.processLocks.end()) {
            CloseHandle(handle->second);
            registry.processLocks.erase(handle);
        }
        registry.owners.erase(it);
    }
}