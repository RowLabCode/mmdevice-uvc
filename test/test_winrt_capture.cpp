// test_winrt_capture.cpp — Test WinRTCapture frame capture
#include "WinRTCapture.h"
#include <cstdio>
#include <chrono>

int main() {
    printf("=== WinRTCapture Frame Test ===\n\n");

    // Enumerate
    auto devices = WinRTCapture::EnumerateDevices();
    printf("Found %zu device(s):\n", devices.size());
    for (const auto& d : devices) {
        printf("  [%d] %ls\n", d.index, d.friendlyName.c_str());
    }
    printf("\n");

    if (devices.empty()) {
        printf("No cameras found!\n");
        return 1;
    }

    // Open first device
    WinRTCapture cap;
    printf("Opening device 0...\n");
    int ret = cap.Open(0);
    if (ret != 0) {
        printf("Open by index FAILED: %d\n", ret);

        // Try opening with default camera (no source group)
        printf("\nTrying default camera open...\n");
        ret = cap.Open(std::wstring(L""));
        if (ret != 0) {
            printf("Default open also FAILED: %d\n", ret);
            return 1;
        }
    }
    printf("Open OK! %ux%u @ %.1f fps, %u bpp\n",
        cap.GetWidth(), cap.GetHeight(), cap.GetFrameRate(),
        cap.GetBytesPerPixel());

    // List formats
    auto formats = cap.GetSupportedFormats();
    printf("\nSupported formats (%zu):\n", formats.size());
    for (size_t i = 0; i < formats.size() && i < 20; i++) {
        double fps = (formats[i].fpsDenominator > 0)
            ? (double)formats[i].fpsNumerator / formats[i].fpsDenominator : 0;
        printf("  [%zu] %ux%u @ %.1f fps\n",
            i, formats[i].width, formats[i].height, fps);
    }

    // Enumerate controls
    auto controls = cap.EnumerateControls();
    printf("\nControls (%zu):\n", controls.size());
    for (const auto& c : controls) {
        long val = 0, flags = 0;
        cap.GetControlValue(c, val, flags);
        printf("  %s: val=%ld [%ld..%ld] step=%ld auto=%s\n",
            c.name.c_str(), val, c.min, c.max, c.step,
            (c.capsFlags & 0x1) ? "yes" : "no");
    }

    // Snap a frame
    printf("\nSnapping frame...\n");
    size_t bufSize = (size_t)cap.GetWidth() * cap.GetHeight() * cap.GetBytesPerPixel();
    std::vector<unsigned char> buf(bufSize, 0);

    auto t0 = std::chrono::high_resolution_clock::now();
    ret = cap.SnapImage(buf.data(), bufSize, 5000);
    auto t1 = std::chrono::high_resolution_clock::now();
    double snapMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    if (ret != 0) {
        printf("SnapImage FAILED: %d\n", ret);
    } else {
        // Check if frame has non-zero data
        size_t nonZero = 0;
        for (size_t i = 0; i < bufSize && i < 1000; i++) {
            if (buf[i] != 0) nonZero++;
        }
        printf("SnapImage OK! %.1f ms, bufSize=%zu, nonZero(first 1000)=%zu\n",
            snapMs, bufSize, nonZero);

        // Print first few pixel values (BGRA)
        printf("First 4 pixels (BGRA): ");
        for (int p = 0; p < 4 && p * 4 + 3 < (int)bufSize; p++) {
            int off = p * 4;
            printf("[%u,%u,%u,%u] ", buf[off], buf[off+1], buf[off+2], buf[off+3]);
        }
        printf("\n");
    }

    // Snap 10 frames for performance
    printf("\nBenchmark: 10 snaps...\n");
    auto t2 = std::chrono::high_resolution_clock::now();
    for (int i = 0; i < 10; i++) {
        ret = cap.SnapImage(buf.data(), bufSize, 5000);
        if (ret != 0) { printf("Snap %d failed\n", i); break; }
    }
    auto t3 = std::chrono::high_resolution_clock::now();
    double totalMs = std::chrono::duration<double, std::milli>(t3 - t2).count();
    printf("10 snaps in %.1f ms (%.1f fps)\n", totalMs, 10000.0 / totalMs);

    // Exposure
    printf("\nExposure: %.2f ms\n", cap.GetExposure());

    cap.Close();
    printf("\nDone!\n");
    return 0;
}
