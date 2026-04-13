// test_dscapture.cpp — Test DSCapture with the IPU6 camera
#include "DSCapture.h"
#include <cstdio>
#include <cstring>

int main() {
    printf("=== DSCapture Test ===\n\n");

    // 1. Enumerate
    auto devices = DSCapture::EnumerateDevices();
    printf("Found %zu device(s):\n", devices.size());
    for (const auto& d : devices) {
        printf("  [%d] %ls\n       Path: %ls\n",
               d.index, d.friendlyName.c_str(), d.symbolicLink.c_str());
    }
    if (devices.empty()) {
        printf("No cameras found.\n");
        return 1;
    }

    // 2. Open first camera
    printf("\n--- Opening device 0 ---\n");
    DSCapture cap;
    int ret = cap.Open(0);
    if (ret != 0) {
        printf("Open FAILED: %d\n", ret);
        return 1;
    }
    printf("Opened: %ux%u, %u bpp, %.1f fps\n",
           cap.GetWidth(), cap.GetHeight(),
           cap.GetBytesPerPixel(), cap.GetFrameRate());

    // 3. List supported formats
    auto formats = cap.GetSupportedFormats();
    printf("\nSupported formats: %zu\n", formats.size());
    for (size_t i = 0; i < formats.size() && i < 20; i++) {
        double fps = (formats[i].fpsDenominator > 0)
            ? (double)formats[i].fpsNumerator / formats[i].fpsDenominator : 0;
        printf("  [%zu] %ux%u @ %.1f fps\n",
               i, formats[i].width, formats[i].height, fps);
    }
    if (formats.size() > 20)
        printf("  ... and %zu more\n", formats.size() - 20);

    // 4. List controls
    auto controls = cap.EnumerateControls();
    printf("\nControls: %zu\n", controls.size());
    for (const auto& c : controls) {
        long val = 0, flags = 0;
        cap.GetControlValue(c, val, flags);
        printf("  %s [%ld..%ld] step=%ld def=%ld cur=%ld %s\n",
               c.name.c_str(), c.min, c.max, c.step, c.defaultVal,
               val, (c.capsFlags & 0x01) ? "(auto capable)" : "");
    }

    // 5. Snap one frame
    printf("\n--- Snapping frame ---\n");
    size_t bufSize = (size_t)cap.GetWidth() * cap.GetHeight() * cap.GetBytesPerPixel();
    std::vector<unsigned char> buf(bufSize);
    ret = cap.SnapImage(buf.data(), bufSize, 5000);
    if (ret != 0) {
        printf("SnapImage FAILED: %d\n", ret);
    } else {
        // Quick sanity check: count non-zero pixels
        int nonZero = 0;
        for (size_t i = 0; i < bufSize && i < 10000; i++) {
            if (buf[i] != 0) nonZero++;
        }
        printf("SnapImage OK: %zu bytes, %d/10000 non-zero samples\n",
               bufSize, nonZero);
        
        // Print first 10 RGB values
        printf("First pixels (RGB): ");
        for (int i = 0; i < 10 && i * 3 + 2 < (int)bufSize; i++) {
            printf("(%d,%d,%d) ", buf[i*3], buf[i*3+1], buf[i*3+2]);
        }
        printf("\n");
    }

    // 6. Exposure
    printf("\nExposure: %.2f ms\n", cap.GetExposure());

    cap.Close();
    printf("\n=== Done ===\n");
    return 0;
}
