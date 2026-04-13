@echo off
setlocal
set CMAKE="C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
set BUILD_DIR=C:\Users\cjr101\Box\Projects\mmdevice-uvc\build
pushd "%BUILD_DIR%"
%CMAKE% .. -G "Visual Studio 18 2026"
%CMAKE% --build . --config Release --target test_winrt_devinfo
if errorlevel 1 (
    echo BUILD FAILED
    popd
    exit /b 1
)
popd
echo === Running test_winrt_devinfo ===
"%BUILD_DIR%\Release\test_winrt_devinfo.exe"
endlocal
