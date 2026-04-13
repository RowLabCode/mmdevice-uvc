@echo off
setlocal

set CMAKE="C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
set BUILD_DIR=C:\Users\cjr101\Box\Projects\mmdevice-uvc\build
set OUT_DLL=%BUILD_DIR%\Release\mmgr_dal_UVCCamera.dll
set MM_DIR=C:\Users\cjr101\AppData\Local\pymmcore-plus\pymmcore-plus\mm\Micro-Manager_2.0.3_20260315

echo === Configuring ===
pushd "%BUILD_DIR%"
%CMAKE% .. -G "Visual Studio 18 2026"
if errorlevel 1 (
    echo CONFIGURE FAILED
    popd
    exit /b 1
)

echo === Building mmgr_dal_UVCCamera ===
%CMAKE% --build . --config Release --target mmgr_dal_UVCCamera
if errorlevel 1 (
    echo BUILD FAILED
    popd
    exit /b 1
)
popd

echo === Deploying DLL to Micro-Manager ===
copy /Y "%OUT_DLL%" "%MM_DIR%\"
if errorlevel 1 (
    echo COPY FAILED
    exit /b 1
)

echo === Done! ===
endlocal
