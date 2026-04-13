// Minimal C++/WinRT compile test
#pragma comment(lib, "windowsapp")

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Media.Capture.h>
#include <winrt/Windows.Media.Capture.Frames.h>
#include <winrt/Windows.Media.MediaProperties.h>
#include <winrt/Windows.Media.Devices.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <cstdio>

using namespace winrt;
using namespace Windows::Foundation;
using namespace Windows::Media::Capture::Frames;

int main() {
    winrt::init_apartment();
    printf("WinRT init OK\n");

    // Enumerate MediaFrameSourceGroups
    auto groups = MediaFrameSourceGroup::FindAllAsync().get();
    printf("Found %u source groups:\n", groups.Size());
    for (auto const& g : groups) {
        printf("  %ls (id=%ls)\n",
            g.DisplayName().c_str(), g.Id().c_str());
    }

    winrt::uninit_apartment();
    printf("Done.\n");
    return 0;
}
