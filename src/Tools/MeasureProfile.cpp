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
        std::cout << "[ASFI] ENGINE DIAGNOSTICS BEGIN\\n"
                  << engine.lastReport()
                  << "[ASFI] ENGINE DIAGNOSTICS END\\n";
        profile.name = "VCSL Kawai Grand";
        profile.manufacturer = "Versilian Studios LLC / VCSL";
        profile.model = "Grand Piano, Kawai";
        profile.isValidated = profile.overallConfidence > 0.0f;

        struct ProfileMetrics {
            size_t tonalKeys = 0;
            size_t velocityKeys = 0;
            size_t velocityTakes = 0;
            size_t eventTakes = 0;
            std::string tonalKeyList;
            std::string velocityTakeList;
        };
        const auto collectMetrics = [](const sfs::InstrumentProfile& measured) {
            ProfileMetrics metrics;
            metrics.eventTakes = measured.sampleEventTakes.size();
            for (int keyIndex = 0; keyIndex < measured.numKeys; ++keyIndex) {
                const int midiNote = measured.lowestMidiNote + keyIndex;
                bool hasMeasuredTonalProfile = false;
                for (size_t micIndex = 0; micIndex < sfs::kMaxMicSlots;
                     ++micIndex) {
                    if (!measured.micKeys[micIndex]
                             [static_cast<size_t>(keyIndex)].partials.empty()) {
                        hasMeasuredTonalProfile = true;
                        break;
                    }
                }
                if (hasMeasuredTonalProfile) {
                    ++metrics.tonalKeys;
                    if (!metrics.tonalKeyList.empty())
                        metrics.tonalKeyList += ",";
                    metrics.tonalKeyList += std::to_string(midiNote);
                }

                const auto& takes =
                    measured.keyVelocityTakes[static_cast<size_t>(keyIndex)].takes;
                if (!takes.empty()) {
                    ++metrics.velocityKeys;
                    metrics.velocityTakes += takes.size();
                    if (!metrics.velocityTakeList.empty())
                        metrics.velocityTakeList += " ";
                    metrics.velocityTakeList += std::to_string(midiNote) + ":" +
                                                std::to_string(takes.size());
                }
            }
            return metrics;
        };

        const ProfileMetrics memoryMetrics = collectMetrics(profile);
        std::cout << "[ASFI] IN-MEMORY PROFILE: tonal-keys="
                  << memoryMetrics.tonalKeys
                  << " velocity-keys=" << memoryMetrics.velocityKeys
                  << " velocity-takes=" << memoryMetrics.velocityTakes
                  << " event-takes=" << memoryMetrics.eventTakes << "\n"
                  << "[ASFI] TONAL KEY MIDI: " << memoryMetrics.tonalKeyList << "\n"
                  << "[ASFI] VELOCITY TAKE DISTRIBUTION: "
                  << memoryMetrics.velocityTakeList << "\n";

        if (memoryMetrics.tonalKeys < 30 ||
            memoryMetrics.velocityKeys < 30 ||
            memoryMetrics.velocityTakes < 100) {
            std::cerr << "[ASFI] ERROR: Kawai Grand coverage is incomplete. "
                      << "Required >=30 tonal keys, >=30 velocity-mapped keys, "
                         "and >=100 measured velocity Takes; got "
                      << memoryMetrics.tonalKeys << "/"
                      << memoryMetrics.velocityKeys << "/"
                      << memoryMetrics.velocityTakes << ".\n";
            return 5;
        }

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

        const ProfileMetrics savedMetrics = collectMetrics(verify);
        std::cout << "[ASFI] ROUND-TRIP PROFILE: tonal-keys="
                  << savedMetrics.tonalKeys
                  << " velocity-keys=" << savedMetrics.velocityKeys
                  << " velocity-takes=" << savedMetrics.velocityTakes
                  << " event-takes=" << savedMetrics.eventTakes << "\n"
                  << "[ASFI] ROUND-TRIP TONAL KEY MIDI: "
                  << savedMetrics.tonalKeyList << "\n"
                  << "[ASFI] ROUND-TRIP VELOCITY TAKE DISTRIBUTION: "
                  << savedMetrics.velocityTakeList << "\n";

        if (savedMetrics.tonalKeys != memoryMetrics.tonalKeys ||
            savedMetrics.velocityKeys != memoryMetrics.velocityKeys ||
            savedMetrics.velocityTakes != memoryMetrics.velocityTakes ||
            savedMetrics.eventTakes != memoryMetrics.eventTakes) {
            std::cerr << "[ASFI] ERROR: preset serialization changed measured coverage.\n";
            return 6;
        }

        std::cout << "[ASFI] PRESET READY: " << outputPath << "\n"
                  << "[ASFI] tonal-keys=" << savedMetrics.tonalKeys
                  << " velocity-keys=" << savedMetrics.velocityKeys
                  << " velocity-takes=" << savedMetrics.velocityTakes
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
