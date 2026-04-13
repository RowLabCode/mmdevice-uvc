// test_winrt_devinfo.cpp — Try all WinRT camera open strategies
#pragma comment(lib, "windowsapp")

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Media.Capture.h>
#include <winrt/Windows.Media.Capture.Frames.h>
#include <winrt/Windows.Media.MediaProperties.h>
#include <winrt/Windows.Media.Devices.h>
#include <cstdio>

namespace wde = winrt::Windows::Devices::Enumeration;
namespace wmc = winrt::Windows::Media::Capture;
namespace wmf = winrt::Windows::Media::Capture::Frames;
namespace wmd = winrt::Windows::Media::Devices;

int main() {
    // Try STA (some WinRT camera APIs require single-threaded apartment)
    winrt::init_apartment(winrt::apartment_type::single_threaded);
    printf("=== WinRT Camera Open Strategy Test (STA) ===\n\n");

    // 1) Find video devices via DeviceInformation
    printf("--- Strategy 1: DeviceInformation (VideoCapture) ---\n");
    auto vidDevices = wde::DeviceInformation::FindAllAsync(
        wde::DeviceClass::VideoCapture).get();
    printf("Found %u video devices:\n", vidDevices.Size());
    for (uint32_t i = 0; i < vidDevices.Size(); i++) {
        auto d = vidDevices.GetAt(i);
        printf("  [%u] %ls\n      Id: %ls\n      Enabled: %s\n",
            i, d.Name().c_str(), d.Id().c_str(),
            d.IsEnabled() ? "yes" : "no");
    }
    printf("\n");

    // 2) Try opening each with VideoDeviceId
    printf("--- Strategy 2: InitializeAsync with VideoDeviceId ---\n");
    for (uint32_t i = 0; i < vidDevices.Size(); i++) {
        auto d = vidDevices.GetAt(i);
        printf("[%u] %ls\n", i, d.Name().c_str());

        wmc::MediaCaptureInitializationSettings settings;
        settings.VideoDeviceId(d.Id());
        settings.StreamingCaptureMode(wmc::StreamingCaptureMode::Video);

        wmc::MediaCapture mc;
        try {
            mc.InitializeAsync(settings).get();
            printf("  -> InitializeAsync OK!\n");

            auto srcs = mc.FrameSources();
            printf("  -> FrameSources: %u\n", srcs.Size());
            for (auto const& [id, src] : srcs) {
                printf("     %ls kind=%d\n", id.c_str(), (int)src.Info().SourceKind());
                auto fmts = src.SupportedFormats();
                for (uint32_t j = 0; j < fmts.Size() && j < 3; j++) {
                    auto vf = fmts.GetAt(j).VideoFormat();
                    auto fr = fmts.GetAt(j).FrameRate();
                    double fps = fr.Denominator() > 0
                        ? (double)fr.Numerator() / fr.Denominator() : 0;
                    printf("       %ux%u @ %.0f fps\n", vf.Width(), vf.Height(), fps);
                }
            }
            mc.Close();
        } catch (winrt::hresult_error const& e) {
            printf("  -> FAILED: 0x%08lX %ls\n",
                (unsigned long)(int32_t)e.code(), e.message().c_str());
        }
        printf("\n");
    }

    // 3) Source Groups with SourceGroup init
    printf("--- Strategy 3: SourceGroup ---\n");
    auto groups = wmf::MediaFrameSourceGroup::FindAllAsync().get();
    for (uint32_t i = 0; i < groups.Size(); i++) {
        auto g = groups.GetAt(i);
        printf("[%u] %ls\n  Sources: %u\n",
            i, g.DisplayName().c_str(), g.SourceInfos().Size());
        for (auto const& si : g.SourceInfos()) {
            auto di = si.DeviceInformation();
            printf("    Kind=%d Dev=%ls\n",
                (int)si.SourceKind(),
                di ? di.Name().c_str() : L"(null)");
        }

        wmc::MediaCaptureInitializationSettings settings;
        settings.SourceGroup(g);
        settings.StreamingCaptureMode(wmc::StreamingCaptureMode::Video);

        wmc::MediaCapture mc;
        try {
            mc.InitializeAsync(settings).get();
            printf("  -> InitializeAsync OK!\n");
            mc.Close();
        } catch (winrt::hresult_error const& e) {
            printf("  -> FAILED: 0x%08lX %ls\n",
                (unsigned long)(int32_t)e.code(), e.message().c_str());
        }
        printf("\n");
    }

    // 4) Bare InitializeAsync (default camera)
    printf("--- Strategy 4: Default camera (no settings) ---\n");
    {
        wmc::MediaCapture mc;
        try {
            mc.InitializeAsync().get();
            printf("  -> InitializeAsync OK!\n");
            mc.Close();
        } catch (winrt::hresult_error const& e) {
            printf("  -> FAILED: 0x%08lX %ls\n",
                (unsigned long)(int32_t)e.code(), e.message().c_str());
        }
    }

    winrt::uninit_apartment();
    printf("\nDone.\n");
    return 0;
}
