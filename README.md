# mmdevice-uvc

A Windows device adapter project for UVC and Intel IPU6 cameras, including capture implementations for Media Foundation, DirectShow, and WinRT.

## Contents

- `CMakeLists.txt` — main build script for `mmgr_dal_UVCCamera` and test executables
- `src/` — adapter source and capture implementation files
- `test/` — standalone test programs for camera enumeration, capture, WinRT, and DirectShow
- `build/` — generated build artifacts (ignored by git)
- `archive-scripts/` — helper scripts moved out of the root for infrequent use
- `mmCoreAndDevices/` — nested Micro-Manager SDK repository, intentionally excluded from this outer repo

## Getting started

1. Install Visual Studio Build Tools with C++ and Windows SDK support.
2. Open a Developer PowerShell for VS and run:
   ```powershell
   cd C:\Users\cjr101\Box\Projects\mmdevice-uvc
   cmake -S . -B build -G "Visual Studio 18 2026"
   cmake --build build --config Release
   ```
3. The adapter DLL and test binaries will be generated under `build/Release`.

## Notes

- The outer repository is set up with git and pushed to GitHub at `https://github.com/RowLabCode/mmdevice-uvc`.
- The nested `mmCoreAndDevices` directory is a separate repository and is not tracked in this outer repo.
- If you want to reuse helper scripts, they are located in `archive-scripts/`.

## License

No license is specified in this repository.
