// CaptureTypes.h — Shared type definitions for capture layers
// Used by both MFCapture (legacy MF) and WinRTCapture (WinRT MediaCapture).
#pragma once

#include <string>
#include <vector>
#include <functional>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <guiddef.h>

// ---------------------------------------------------------------------------
// Device info — represents a discoverable camera
// ---------------------------------------------------------------------------

struct MFDeviceInfo {
    std::wstring friendlyName;
    std::wstring symbolicLink;   // also used for WinRT device IDs
    std::wstring deviceId;       // parsed VID/PID or device path for driver metadata
    int          index;          // zero-based enumeration order
};

// ---------------------------------------------------------------------------
// Format descriptor — one supported resolution / fps / pixel-format combo
// ---------------------------------------------------------------------------

struct MFFormat {
    UINT32 width;
    UINT32 height;
    UINT32 fpsNumerator;
    UINT32 fpsDenominator;
    GUID   subtype;             // MFVideoFormat_NV12, MFVideoFormat_YUY2, ...
    UINT32 nativeIndex;         // index into source reader / frame source types
};

// ---------------------------------------------------------------------------
// UVC control descriptor (one per controllable camera parameter)
// ---------------------------------------------------------------------------

struct UVCControl {
    std::string  name;           // human-readable
    long         min;
    long         max;
    long         step;
    long         defaultVal;
    long         capsFlags;      // auto/manual capability flags
    bool         isCamera;       // true=CameraControl, false=VideoProcAmp
    long         property;       // DirectShow property enum value (or WinRT ID)
    // True when the driver only supports auto mode and manual writes are silently
    // ignored.  Set during enumeration from capsFlags.  Properties marked
    // readOnly are created as read-only in MM so the UI disables them.
    bool         readOnly = false;
};

// ---------------------------------------------------------------------------
// Extension-unit (XU) control — for Intel ISP / vendor-specific
// ---------------------------------------------------------------------------

struct XUControl {
    std::string  name;           // human-readable
    GUID         propertySet;    // KsProperty set GUID
    ULONG        propertyId;     // property ID within the set
    long         min;
    long         max;
    long         step;
    long         defaultVal;
    long         currentVal;
    ULONG        size;           // data size in bytes
    bool         readOnly;
};

// ---------------------------------------------------------------------------
// Frame callback type — used for continuous capture
// ---------------------------------------------------------------------------

using FrameCallback = std::function<void(const unsigned char* data,
                                         size_t size,
                                         UINT32 width,
                                         UINT32 height,
                                         UINT32 bytesPerPixel)>;
