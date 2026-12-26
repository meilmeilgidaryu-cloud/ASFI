#include "MeasurementEngine/MeasurementEngine.hpp"
#include "Audio/PcmSampleLoader.hpp"
#include "Core/InstrumentProfile.hpp"
#include "VoiceManager/VoiceManager.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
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

struct AudioRenderMetrics {
    double sumSquares = 0.0;
    size_t sampleFrames = 0;
    float peak = 0.0f;

    double rms() const noexcept {
        return sampleFrames > 0
            ? std::sqrt(sumSquares / static_cast<double>(sampleFrames))
            : 0.0;
    }
};

bool appendRenderedFrames(
    sfs::VoiceManager& synth,
    size_t frames,
    std::vector<int16_t>& interleavedPcm,
    AudioRenderMetrics* metrics) {
    std::array<float, sfs::VoiceManager::kMaxBlock> left{};
    std::array<float, sfs::VoiceManager::kMaxBlock> right{};

    while (frames > 0) {
        const size_t count = std::min(frames, sfs::VoiceManager::kMaxBlock);
        synth.processBlock(left.data(), right.data(), count);
        for (size_t frame = 0; frame < count; ++frame) {
            if (!std::isfinite(left[frame]) || !std::isfinite(right[frame]))
                return false;

            const float l = std::clamp(left[frame], -1.0f, 1.0f);
            const float r = std::clamp(right[frame], -1.0f, 1.0f);
            interleavedPcm.push_back(static_cast<int16_t>(
                std::lrint(l * 32767.0f)));
            interleavedPcm.push_back(static_cast<int16_t>(
                std::lrint(r * 32767.0f)));

            if (metrics) {
                metrics->peak = std::max(
                    metrics->peak, std::max(std::abs(left[frame]),
                                             std::abs(right[frame])));
                metrics->sumSquares += 0.5 *
                    (static_cast<double>(left[frame]) * left[frame] +
                     static_cast<double>(right[frame]) * right[frame]);
                ++metrics->sampleFrames;
            }
        }
        frames -= count;
    }
    return true;
}

void writeU16(std::ofstream& output, uint16_t value) {
    const char bytes[2] = {
        static_cast<char>(value & 0xffu),
        static_cast<char>((value >> 8) & 0xffu)
    };
    output.write(bytes, sizeof(bytes));
}

void writeU32(std::ofstream& output, uint32_t value) {
    const char bytes[4] = {
        static_cast<char>(value & 0xffu),
        static_cast<char>((value >> 8) & 0xffu),
        static_cast<char>((value >> 16) & 0xffu),
        static_cast<char>((value >> 24) & 0xffu)
    };
    output.write(bytes, sizeof(bytes));
}

std::string pathToUtf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return std::string(reinterpret_cast<const char*>(value.data()),
                       value.size());
}

bool makeSamplePathsPortable(sfs::InstrumentProfile& profile,
                              const std::filesystem::path& sampleRoot) {
    std::error_code error;
    const auto root = std::filesystem::weakly_canonical(sampleRoot, error);
    if (error || root.empty())
        return false;

    const auto convert = [&](std::string& storedPath) {
        if (storedPath.empty())
            return true;
        auto sourcePath = std::filesystem::u8path(storedPath);
        if (!sourcePath.is_absolute())
            sourcePath = root / sourcePath;
        auto source = std::filesystem::weakly_canonical(sourcePath, error);
        if (error) {
            error.clear();
            source = sourcePath.lexically_normal();
        }
        auto relative = source.lexically_relative(root);
        if (relative.empty() || relative.is_absolute())
            return false;
        for (const auto& component : relative) {
            if (component == "..")
                return false;
        }
        storedPath = pathToUtf8(relative);
        return !storedPath.empty();
    };

    for (auto& takeSet : profile.keyVelocityTakes) {
        for (auto& take : takeSet.takes) {
            if (!convert(take.samplePath))
                return false;
        }
    }
    for (auto& micTakes : profile.micKeyVelocityTakes) {
        for (auto& takeSet : micTakes) {
            for (auto& take : takeSet.takes) {
                if (!convert(take.samplePath))
                    return false;
            }
        }
    }
    for (auto& event : profile.sampleEventTakes) {
        if (!convert(event.sourcePath))
            return false;
    }
    return true;
}

bool renderAndValidateKawaiProfile(
    const sfs::InstrumentProfile& profile,
    const std::string& presetPath) {
    constexpr int sampleRate = 48000;
    sfs::VoiceManager synth;
    synth.prepare(static_cast<float>(sampleRate), 16);
    synth.setProfile(&profile);
    synth.setMasterGain(0.7f);
    synth.setStereoWidth(0.7f);

    size_t playableNotes = 0;
    size_t velocityVariantNotes = 0;
    size_t pcmPlayableNotes = 0;
    for (int midiNote = sfs::kMidiNoteMin;
         midiNote <= sfs::kMidiNoteMax; ++midiNote) {
        const auto soft = synth.blendedKey(midiNote, 32);
        const auto hard = synth.blendedKey(midiNote, 112);
        if (soft.runtimePcmAudio && hard.runtimePcmAudio) {
            ++pcmPlayableNotes;
        } else {
            std::cout << "[ASFI] PCM NOTE GAP: midi=" << midiNote
                      << " soft=" << (soft.runtimePcmAudio ? "loaded" : "missing")
                      << " hard=" << (hard.runtimePcmAudio ? "loaded" : "missing")
                      << " soft-partials=" << soft.partials.size()
                      << " hard-partials=" << hard.partials.size() << "\\n";
        }
        if (soft.partials.empty() || hard.partials.empty() ||
            !std::isfinite(soft.fundamentalHz) ||
            !std::isfinite(hard.fundamentalHz) ||
            soft.fundamentalHz <= 0.0f || hard.fundamentalHz <= 0.0f)
            continue;

        const float expected = sfs::midiNoteToHz(midiNote);
        if (std::abs(soft.fundamentalHz / expected - 1.0f) > 0.05f ||
            std::abs(hard.fundamentalHz / expected - 1.0f) > 0.05f)
            continue;

        bool validPartials = true;
        bool velocityDiffers =
            soft.partials.size() != hard.partials.size() ||
            std::abs(soft.attackTime - hard.attackTime) > 1.0e-4f;
        const size_t common = std::min(
            soft.partials.size(), hard.partials.size());
        for (size_t index = 0; index < common; ++index) {
            const auto& a = soft.partials[index];
            const auto& b = hard.partials[index];
            if (!std::isfinite(a.frequencyRatio) ||
                !std::isfinite(a.amplitude) ||
                !std::isfinite(b.frequencyRatio) ||
                !std::isfinite(b.amplitude)) {
                validPartials = false;
                break;
            }
            if (std::abs(a.frequencyRatio - b.frequencyRatio) > 1.0e-4f ||
                std::abs(a.amplitude - b.amplitude) > 1.0e-4f)
                velocityDiffers = true;
        }
        if (!validPartials)
            continue;
        ++playableNotes;
        if (velocityDiffers)
            ++velocityVariantNotes;
    }

    std::cout << "[ASFI] SYNTHESIS COVERAGE: playable-notes="
              << playableNotes << "/" << sfs::kNumKeys
              << " velocity-variant-notes=" << velocityVariantNotes
              << " pcm-playable-notes=" << pcmPlayableNotes
              << "/" << sfs::kNumKeys << "\n";
    if (playableNotes != sfs::kNumKeys ||
        velocityVariantNotes < 20 ||
        pcmPlayableNotes != sfs::kNumKeys) {
        std::cerr << "[ASFI] ERROR: synthesis coverage/velocity/PCM routing failed.\n";
        return false;
    }

    std::filesystem::path previewFile =
        std::filesystem::u8path(presetPath);
    previewFile.replace_extension(".preview.wav");
    std::vector<int16_t> pcm;
    pcm.reserve(static_cast<size_t>(sampleRate) * 12 * 2);
    AudioRenderMetrics lowC4;
    AudioRenderMetrics highC4;
    struct PreviewNote {
        int midiNote;
        float velocity;
        AudioRenderMetrics* metrics;
    };
    const PreviewNote notes[] = {
        {48, 0.25f, nullptr},
        {48, 0.88f, nullptr},
        {60, 0.25f, &lowC4},
        {60, 0.88f, &highC4},
        {72, 0.88f, nullptr}
    };

    for (const auto& note : notes) {
        sfs::NoteOnEvent on;
        on.midiNote = note.midiNote;
        on.velocity = note.velocity;
        synth.noteOn(on);
        if (!appendRenderedFrames(
                synth, static_cast<size_t>(sampleRate),
                pcm, note.metrics)) {
            std::cerr << "[ASFI] ERROR: non-finite sample in synthesized preview.\n";
            return false;
        }

        sfs::NoteOffEvent off;
        off.midiNote = note.midiNote;
        synth.noteOff(off);
        if (!appendRenderedFrames(
                synth, static_cast<size_t>(sampleRate / 2), pcm, nullptr)) {
            std::cerr << "[ASFI] ERROR: non-finite release tail in synthesized preview.\n";
            return false;
        }
        synth.allNotesOff();
    }

    const double lowRms = lowC4.rms();
    const double highRms = highC4.rms();
    const double dynamicRatio = highRms /
        std::max(1.0e-12, lowRms);
    if (lowRms < 1.0e-4 || highRms < 1.0e-4 ||
        dynamicRatio < 1.25 || dynamicRatio > 12.0) {
        std::cerr << "[ASFI] ERROR: low/high velocity render dynamics are invalid. "
                  << "C4 RMS soft=" << lowRms
                  << " hard=" << highRms
                  << " dynamic-ratio=" << dynamicRatio
                  << " (expected 1.25..12.0)\n";
        return false;
    }

    if (pcm.size() >
        (std::numeric_limits<uint32_t>::max() - 36u) / sizeof(int16_t)) {
        std::cerr << "[ASFI] ERROR: synthesized preview is too large for PCM WAV.\n";
        return false;
    }
    const uint32_t dataBytes =
        static_cast<uint32_t>(pcm.size() * sizeof(int16_t));
    std::ofstream output(previewFile, std::ios::binary);
    if (!output)
        throw std::runtime_error(
            "Could not create synthesized preview: " + pathToUtf8(previewFile));

    output.write("RIFF", 4);
    writeU32(output, 36u + dataBytes);
    output.write("WAVEfmt ", 8);
    writeU32(output, 16u);
    writeU16(output, 1u);
    writeU16(output, 2u);
    writeU32(output, sampleRate);
    writeU32(output, sampleRate * 4u);
    writeU16(output, 4u);
    writeU16(output, 16u);
    output.write("data", 4);
    writeU32(output, dataBytes);
    output.write(reinterpret_cast<const char*>(pcm.data()),
                 static_cast<std::streamsize>(dataBytes));
    output.close();
    if (!output)
        throw std::runtime_error(
            "Failed writing synthesized preview: " + pathToUtf8(previewFile));

    std::cout << "[ASFI] SYNTHESIS PREVIEW READY: "
              << pathToUtf8(previewFile)
              << " | frames=" << pcm.size() / 2
              << " | C4 soft RMS=" << lowRms
              << " | C4 hard RMS=" << highRms
              << " | hard peak=" << highC4.peak << "\n";
    return true;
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

        const std::filesystem::path sampleRoot =
            std::filesystem::u8path(sampleDirectory);
        auto pcmReport = sfs::PcmSampleLoader::attach(
            profile, {sampleRoot});
        std::cout << "[ASFI] PCM SOURCE ASSETS: references="
                  << pcmReport.takeReferences
                  << " loaded-references=" << pcmReport.loadedTakeReferences
                  << " unique-files=" << pcmReport.loadedFiles
                  << " decoded-MiB=" << (pcmReport.decodedBytes / (1024 * 1024))
                  << " missing=" << pcmReport.missingTakeReferences << "\n";
        if (!pcmReport.hasSampleReferences() || !pcmReport.complete()) {
            for (const auto& error : pcmReport.errors)
                std::cerr << "[ASFI] PCM ERROR: " << error << "\n";
            std::cerr << "[ASFI] ERROR: original PCM source assets could not "
                         "all be loaded. Refusing to ship a synthetic-only Kawai preset.\n";
            return 8;
        }
        if (!makeSamplePathsPortable(profile, sampleRoot)) {
            std::cerr << "[ASFI] ERROR: could not convert Kawai source paths "
                         "to portable paths relative to the sample-content root.\n";
            return 9;
        }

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

        const auto roundTripPcm = sfs::PcmSampleLoader::attach(
            verify, {sampleRoot});
        std::cout << "[ASFI] PCM ROUND-TRIP: references="
                  << roundTripPcm.takeReferences
                  << " loaded=" << roundTripPcm.loadedTakeReferences
                  << " unique-files=" << roundTripPcm.loadedFiles
                  << " missing=" << roundTripPcm.missingTakeReferences << "\n";
        if (!roundTripPcm.complete()) {
            for (const auto& error : roundTripPcm.errors)
                std::cerr << "[ASFI] PCM ROUND-TRIP ERROR: " << error << "\n";
            std::cerr << "[ASFI] ERROR: PCM assets could not be reattached "
                         "after preset serialization.\n";
            return 10;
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

        if (!renderAndValidateKawaiProfile(verify, outputPath))
            return 7;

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
