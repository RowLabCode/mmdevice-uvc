// test_enumerate.cpp — Standalone test: enumerate cameras, controls, and capture
#include "MFCapture.h"
#include <cstdio>
#include <string>

int main() {
    printf("=== Camera Enumerator (UVC + IPU6) ===\n\n");

    auto devices = MFCapture::EnumerateDevices();
    if (devices.empty()) {
        printf("No cameras found.\n");
        return 1;
    }

    printf("Found %zu camera(s):\n", devices.size());
    for (const auto& dev : devices) {
        printf("  [%d] %ls\n", dev.index, dev.friendlyName.c_str());
        printf("       Link: %ls\n", dev.symbolicLink.c_str());
    }
    printf("\n");

    // Test each camera
    for (const auto& dev : devices) {
        printf("========================================\n");
        printf("Opening [%d] %ls ...\n", dev.index, dev.friendlyName.c_str());

        MFCapture cap;
        int ret = cap.Open(dev.index);
        if (ret != 0) {
            printf("  Failed to open (error %d = 0x%08X)\n\n", ret, (unsigned)ret);
            continue;
        }

        printf("  Format: %ux%u @ %.1f fps, %u bpp\n",
            cap.GetWidth(), cap.GetHeight(), cap.GetFrameRate(),
            cap.GetBytesPerPixel());

        // Supported formats
        auto formats = cap.GetSupportedFormats();
        printf("  Supported formats (%zu):\n", formats.size());
        for (const auto& f : formats) {
            double fps = (f.fpsDenominator > 0) ?
                (double)f.fpsNumerator / f.fpsDenominator : 0;
            printf("    %ux%u @ %.1f fps (subtype %08lx-%04x-...)\n",
                f.width, f.height, fps,
                f.subtype.Data1, f.subtype.Data2);
        }

        // UVC controls
        auto controls = cap.EnumerateControls();
        printf("  UVC Controls (%zu):\n", controls.size());
        for (const auto& c : controls) {
            long val = 0, flags = 0;
            cap.GetControlValue(c, val, flags);
            printf("    %-25s: value=%ld  range=[%ld..%ld] step=%ld default=%ld %s\n",
                c.name.c_str(), val, c.min, c.max, c.step, c.defaultVal,
                (flags & 0x2) ? "[Auto]" : "[Manual]");
        }

        // Extension Unit / KsProperty controls
        printf("  Extension Units: %s\n", cap.HasExtensionUnits() ? "Yes" : "No");
        auto xuCtrls = cap.EnumerateExtensionControls();
        printf("  XU Controls (%zu):\n", xuCtrls.size());
        for (const auto& xu : xuCtrls) {
            long val = 0;
            cap.GetXUControlValue(xu, val);
            printf("    %-30s: value=%ld  range=[%ld..%ld] step=%ld default=%ld %s\n",
                xu.name.c_str(), val, xu.min, xu.max, xu.step, xu.defaultVal,
                xu.readOnly ? "[RO]" : "[RW]");
        }

        // Snap a frame
        printf("  Snapping frame...\n");
        size_t bufSize = (size_t)cap.GetWidth() * cap.GetHeight() * cap.GetBytesPerPixel();
        std::vector<unsigned char> buf(bufSize);
        ret = cap.SnapImage(buf.data(), bufSize);
        if (ret == 0) {
            size_t nonzero = 0;
            for (size_t i = 0; i < bufSize; i++)
                if (buf[i] != 0) nonzero++;
            printf("  OK! %zu bytes, non-zero: %zu (%.1f%%)\n",
                bufSize, nonzero, 100.0 * nonzero / bufSize);
        } else {
            printf("  SnapImage failed (error %d)\n", ret);
        }

        // Continuous capture — 50 frames
        printf("  Continuous capture (50 frames)...\n");
        long frameCount = 0;
        LARGE_INTEGER freq, t0, t1;
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&t0);

        cap.StartContinuous([&](const unsigned char* data, size_t size,
                                UINT32 w, UINT32 h, UINT32 bpp) {
            frameCount++;
            if (frameCount >= 50)
                cap.StopContinuous();
        });

        while (cap.IsCapturingContinuous())
            Sleep(10);

        QueryPerformanceCounter(&t1);
        double elapsed = (double)(t1.QuadPart - t0.QuadPart) / freq.QuadPart;
        printf("  %ld frames in %.2f s = %.1f fps\n\n",
            frameCount, elapsed, frameCount / elapsed);

        cap.Close();
    }

    printf("Done.\n");
    return 0;
}
