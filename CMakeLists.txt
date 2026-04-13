cmake_minimum_required(VERSION 3.20)
project(mmgr_dal_UVCCamera
    VERSION 1.0.0
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ── MM Device SDK ──────────────────────────────────────────────────────────
set(MMDEVICE_DIR "${CMAKE_SOURCE_DIR}/mmCoreAndDevices/MMDevice")

# SDK sources that must be compiled into every device adapter DLL
set(MMDEVICE_SOURCES
    ${MMDEVICE_DIR}/MMDevice.cpp
    ${MMDEVICE_DIR}/ModuleInterface.cpp
    ${MMDEVICE_DIR}/Property.cpp
    ${MMDEVICE_DIR}/DeviceUtils.cpp
    ${MMDEVICE_DIR}/ImgBuffer.cpp
    ${MMDEVICE_DIR}/Debayer.cpp
)

# ── Adapter sources ───────────────────────────────────────────────────────
set(ADAPTER_SOURCES
    src/MFCapture.cpp
    src/UVCCamera.cpp
    src/IPUCamera.cpp
    src/DSCapture.cpp
)

# ── Build the DLL ─────────────────────────────────────────────────────────
add_library(mmgr_dal_UVCCamera SHARED
    ${ADAPTER_SOURCES}
    ${MMDEVICE_SOURCES}
)

target_include_directories(mmgr_dal_UVCCamera PRIVATE
    ${MMDEVICE_DIR}
    ${CMAKE_SOURCE_DIR}/src
)

# Micro-Manager expects MODULE_EXPORTS defined
target_compile_definitions(mmgr_dal_UVCCamera PRIVATE
    MODULE_EXPORTS
    WIN32
    _WINDOWS
    NOMINMAX
    WIN32_LEAN_AND_MEAN
)

# Media Foundation, DirectShow, and Kernel Streaming libraries
target_link_libraries(mmgr_dal_UVCCamera PRIVATE
    mf
    mfplat
    mfreadwrite
    mfuuid
    ole32
    oleaut32
    strmiids
    uuid
    ksproxy
)

# MSVC-specific settings
if(MSVC)
    target_compile_options(mmgr_dal_UVCCamera PRIVATE
        /W3          # Warning level 3
        /EHsc        # C++ exception handling
        /Zi          # Debug info
        /O2          # Optimize for speed
        /utf-8       # Source encoding
    )
    # Generate PDB for Release builds
    set_target_properties(mmgr_dal_UVCCamera PROPERTIES
        LINK_FLAGS_RELEASE "/DEBUG /OPT:REF /OPT:ICF"
    )
endif()

# Output name: mmgr_dal_UVCCamera.dll (no "lib" prefix)
set_target_properties(mmgr_dal_UVCCamera PROPERTIES
    PREFIX ""
    OUTPUT_NAME "mmgr_dal_UVCCamera"
)

# ── Standalone test executable ─────────────────────────────────────────────
add_executable(test_enumerate
    test/test_enumerate.cpp
    src/MFCapture.cpp
)

target_include_directories(test_enumerate PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)

target_compile_definitions(test_enumerate PRIVATE
    WIN32 _WINDOWS NOMINMAX WIN32_LEAN_AND_MEAN
)

target_link_libraries(test_enumerate PRIVATE
    mf mfplat mfreadwrite mfuuid ole32 oleaut32 strmiids uuid ksproxy
)

if(MSVC)
    target_compile_options(test_enumerate PRIVATE /W3 /EHsc /O2 /utf-8)
endif()

# ── IPU6 diagnostic test ──────────────────────────────────────────────────
add_executable(test_ipu_open
    test/test_ipu_open.cpp
)

target_include_directories(test_ipu_open PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)

target_compile_definitions(test_ipu_open PRIVATE
    WIN32 _WINDOWS NOMINMAX WIN32_LEAN_AND_MEAN
)

target_link_libraries(test_ipu_open PRIVATE
    mf mfplat mfreadwrite mfuuid ole32 oleaut32 strmiids uuid ksproxy
    windowsapp
)

if(MSVC)
    target_compile_options(test_ipu_open PRIVATE /W3 /EHsc /O2 /utf-8 /await)
endif()
# ── WinRT minimal compile test ────────────────────────────────────────────
add_executable(test_winrt_minimal
    test/test_winrt_minimal.cpp
)

target_compile_definitions(test_winrt_minimal PRIVATE
    WIN32 _WINDOWS NOMINMAX WIN32_LEAN_AND_MEAN
)

target_link_libraries(test_winrt_minimal PRIVATE
    windowsapp
    ole32
)

if(MSVC)
    target_compile_options(test_winrt_minimal PRIVATE /W3 /EHsc /O2 /utf-8 /std:c++17)
endif()

# ── WinRT capture integration test ────────────────────────────────────────
add_executable(test_winrt_capture
    test/test_winrt_capture.cpp
    src/WinRTCapture.cpp
)

target_include_directories(test_winrt_capture PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)

target_compile_definitions(test_winrt_capture PRIVATE
    WIN32 _WINDOWS NOMINMAX WIN32_LEAN_AND_MEAN
)

target_link_libraries(test_winrt_capture PRIVATE
    windowsapp
    ole32
)

if(MSVC)
    target_compile_options(test_winrt_capture PRIVATE /W3 /EHsc /O2 /utf-8)
endif()

# ── WinRT DeviceInformation diagnostic ────────────────────────────────────
add_executable(test_winrt_devinfo
    test/test_winrt_devinfo.cpp
)

target_compile_definitions(test_winrt_devinfo PRIVATE
    WIN32 _WINDOWS NOMINMAX WIN32_LEAN_AND_MEAN
)

target_link_libraries(test_winrt_devinfo PRIVATE
    windowsapp
    ole32
)

if(MSVC)
    target_compile_options(test_winrt_devinfo PRIVATE /W3 /EHsc /O2 /utf-8)
endif()

# ── DirectShow capture test ───────────────────────────────────────────────
add_executable(test_dscapture
    test/test_dscapture.cpp
    src/DSCapture.cpp
)

target_include_directories(test_dscapture PRIVATE
    ${CMAKE_SOURCE_DIR}/src
)

target_compile_definitions(test_dscapture PRIVATE
    WIN32 _WINDOWS NOMINMAX WIN32_LEAN_AND_MEAN
)

target_link_libraries(test_dscapture PRIVATE
    ole32 oleaut32 strmiids uuid
)

if(MSVC)
    target_compile_options(test_dscapture PRIVATE /W3 /EHsc /O2 /utf-8)
endif()

# ── Minimal DirectShow test ──────────────────────────────────────────────
add_executable(test_ds_minimal
    test/test_ds_minimal.cpp
)

target_compile_definitions(test_ds_minimal PRIVATE
    WIN32 _WINDOWS NOMINMAX WIN32_LEAN_AND_MEAN
)

target_link_libraries(test_ds_minimal PRIVATE
    ole32 oleaut32 strmiids uuid
)

if(MSVC)
    target_compile_options(test_ds_minimal PRIVATE /W3 /EHsc /O2 /utf-8)
endif()