#include "MeasurementEngine/MeasurementEngine.hpp"
#include "Core/InstrumentProfile.hpp"

#include <algorithm>
#include <cwchar>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

std::string wideToUtf8(const wchar_t* value) {
    if (!value || !*value)
        return {};
#ifdef _WIN32
    const int required = WideCharToMultiByte(
        CP_UTF8, WC_ERR_INVALID_CHARS, value, -1, nullptr, 0, nullptr, nullptr);
    if (required <= 0)
        throw std::runtime_error("Unable to convert a command-line path to UTF-8.");
    std::string result(static_cast<size_t>(required), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value, -1,
                            result.data(), required, nullptr, nullptr) <= 0)
        throw std::runtime_error("Unable to convert a command-line path to UTF-8.");
    result.pop_back();
    return result;
#else
    return std::string(value, value + std::wcslen(value));
#endif
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 4) {
        std::wcerr
            << L"Usage: ASFI_ProfileBuilder.exe <instrument.sfz> "
               L"<instrument-sample-folder> <output.sfsp>\n";
        return 2;
    }

    try {
        const std::string sfzPath = wideToUtf8(argv[1]);
        const std::string sampleDirectory = wideToUtf8(argv[2]);
        const std::string outputPath = wideToUtf8(argv[3]);

        std::cout << "[ASFI] VCSL Kawai Grand measurement starting\n"
                  << "[ASFI] SFZ: " << sfzPath << "\n"
                  << "[ASFI] Samples: " << sampleDirectory << "\n";

        sfs::MeasurementEngine engine;
        engine.setProgressCallback([](const sfs::MeasurementProgressInfo& p) {
            std::cout << "[ASFI] " << static_cast<int>(
                std::clamp(p.overallProgress, 0.0f, 1.0f) * 100.0f)
                << "% | " << p.stage << " | " << p.detail
                << " | " << p.completed << "/" << p.total
                << " | workers=" << p.activeWorkers << std::endl;
        });

        auto profile = engine.measureLibrary(
            sampleDirectory, "VCSL Kawai Grand", sfzPath);
        profile.name = "VCSL Kawai Grand";
        profile.manufacturer = "Versilian Studios LLC / VCSL";
        profile.model = "Grand Piano, Kawai";
        profile.isValidated = profile.overallConfidence > 0.0f;

        if (!sfs::saveInstrumentProfile(profile, outputPath)) {
            std::cerr << "[ASFI] ERROR: could not save profile: "
                      << outputPath << "\n";
            return 3;
        }

        // Verify the serialized preset can be read back before it is shipped.
        sfs::InstrumentProfile verify;
        if (!sfs::loadInstrumentProfile(verify, outputPath) ||
            verify.name != "VCSL Kawai Grand" ||
            verify.numKeys != sfs::kNumKeys) {
            std::cerr << "[ASFI] ERROR: saved preset failed round-trip validation.\n";
            return 4;
        }

        size_t measuredKeys = 0;
        size_t measuredVelocityTakes = 0;
        for (int key = 0; key < verify.numKeys; ++key) {
            const auto& takes = verify.keyVelocityTakes[static_cast<size_t>(key)].takes;
            if (!takes.empty()) {
                ++measuredKeys;
                measuredVelocityTakes += takes.size();
            }
        }

        if (measuredKeys == 0 || measuredVelocityTakes == 0 ||
            verify.overallConfidence <= 0.0f) {
            std::cerr << "[ASFI] ERROR: measured preset contains no usable key/velocity data.\n";
            return 5;
        }

        std::cout << "[ASFI] PRESET READY: " << outputPath << "\n"
                  << "[ASFI] keys=" << measuredKeys
                  << " velocity-takes=" << measuredVelocityTakes
                  << " confidence=" << verify.overallConfidence
                  << " microphones=" << verify.microphones.size()
                  << " event-takes=" << verify.sampleEventTakes.size()
                  << "\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "[ASFI] ERROR: " << error.what() << "\n";
        return 1;
    }
}
