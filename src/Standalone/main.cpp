#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "StandaloneApp.hpp"

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    sfs::StandaloneApp app;
    if (!app.initialize(true)) {
        MessageBoxW(nullptr,
                    L"ASFI could not initialize its audio and user interface.",
                    L"ASFI - Initialization Error",
                    MB_OK | MB_ICONERROR);
        return 1;
    }

    const int result = app.run();
    app.shutdown();
    return result;
}
