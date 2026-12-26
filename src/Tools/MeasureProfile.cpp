#include "MeasurementEngine/MeasurementEngine.hpp"
#include "Core/InstrumentProfile.hpp"
#include "VoiceManager/VoiceManager.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cwchar>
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

void reportVelocityLayerPitchSpread(
    const sfs::InstrumentProfile& profile) {
    constexpr double kWarningSpreadCents = 25.0;
    struct TakePitch {
        int velocityMin = 1;
        int velocityMax = 127;
        double rawSourceCents = 0.0;
        double sfzTuneCents = 0.0;
        double mappedCents = 0.0;
        std::string source;
    };

    size_t notesWithLargeSpread = 0;
    double maximumSpreadCents = 0.0;
    const auto reportSet = [&](int midiNote, const std::string& microphone,
                               const sfs::KeyVelocityTakes& takeSet) {
        const double expectedHz = sfs::midiNoteToHz(midiNote);
        std::vector<TakePitch> pitches;
        pitches.reserve(takeSet.takes.size());
        for (const auto& take : takeSet.takes) {
            if (!take.measured || take.partials.empty() ||
                !std::isfinite(take.fundamentalHz) ||
                take.fundamentalHz <= 0.0f)
                continue;
            const double mappedCents = 1200.0 * std::log2(
                static_cast<double>(take.fundamentalHz) / expectedHz);
            if (!std::isfinite(mappedCents))
                continue;

            // SFZ tune/transpose metadata is encoded in the Take ID by the
            // parser. Keep the actual sample's measured pitch separate from
            // the mapped pitch so a velocity-layer discontinuity caused by
            // an authored opcode is not misdiagnosed as a source recording
            // mismatch. Missing metadata means an explicit zero-cent shift.
            double sfzTuneCents = 0.0;
            constexpr const char* kTuneMarker = "#tuneCents=";
            const std::string marker = kTuneMarker;
            const size_t tuneMarker = take.takeId.rfind(marker);
            if (tuneMarker != std::string::npos) {
                const std::string tuneText =
                    take.takeId.substr(tuneMarker + marker.size());
                try {
                    size_t consumed = 0;
                    const double parsed = std::stod(tuneText, &consumed);
                    if (consumed == tuneText.size() &&
                        std::isfinite(parsed) && std::abs(parsed) <= 2400.0)
                        sfzTuneCents = parsed;
                } catch (...) {
                    // A malformed diagnostic suffix must not reject a valid
                    // measured Take; report it as an unadjusted source sample.
                }
            }
            const double rawSourceCents = mappedCents - sfzTuneCents;
            const size_t separator = take.samplePath.find_last_of("/\\");
            const std::string source = separator == std::string::npos
                ? take.samplePath
                : take.samplePath.substr(separator + 1);
            pitches.push_back({
                std::clamp(take.midiVelocityMin, 1, 127),
                std::clamp(take.midiVelocityMax,
                           std::clamp(take.midiVelocityMin, 1, 127), 127),
                rawSourceCents,
                sfzTuneCents,
                mappedCents,
                source.empty() ? take.takeId : source
            });
        }

        if (pitches.size() < 2)
            return;
        const auto [mappedMinimum, mappedMaximum] = std::minmax_element(
            pitches.begin(), pitches.end(),
            [](const TakePitch& left, const TakePitch& right) {
                return left.mappedCents < right.mappedCents;
            });
        const auto [rawMinimum, rawMaximum] = std::minmax_element(
            pitches.begin(), pitches.end(),
            [](const TakePitch& left, const TakePitch& right) {
                return left.rawSourceCents < right.rawSourceCents;
            });
        const double mappedSpread =
            mappedMaximum->mappedCents - mappedMinimum->mappedCents;
        const double rawSourceSpread =
            rawMaximum->rawSourceCents - rawMinimum->rawSourceCents;
        maximumSpreadCents = std::max(maximumSpreadCents, mappedSpread);
        if (mappedSpread <= kWarningSpreadCents)
            return;

        ++notesWithLargeSpread;
        std::cout << "[ASFI] VELOCITY PITCH SPREAD: MIDI " << midiNote
                  << " | mapped-spread=" << mappedSpread << " cents"
                  << " | raw-source-spread=" << rawSourceSpread << " cents"
                  << " | mic=" << microphone << "\n";
        for (const auto& pitch : pitches) {
            std::cout << "[ASFI]   TAKE PITCH: velocity="
                      << pitch.velocityMin << "-" << pitch.velocityMax
                      << " | raw-source=" << pitch.rawSourceCents << " cents"
                      << " | SFZ tune/transpose=" << std::showpos
                      << pitch.sfzTuneCents << std::noshowpos << " cents"
                      << " | mapped=" << pitch.mappedCents << " cents"
                      << " | source=" << pitch.source << "\n";
        }
    };

    for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
        const int midiNote = profile.lowestMidiNote + keyIndex;
        if (profile.hasMicProfiles) {
            for (size_t micIndex = 0; micIndex < sfs::kMaxMicSlots; ++micIndex) {
                const auto& takeSet = profile.micKeyVelocityTakes[micIndex]
                    [static_cast<size_t>(keyIndex)];
                std::string microphone = std::to_string(micIndex);
                for (const auto& take : takeSet.takes) {
                    if (!take.micName.empty()) {
                        microphone = take.micName;
                        break;
                    }
                }
                reportSet(midiNote, microphone, takeSet);
            }
        } else {
            reportSet(midiNote, "primary", profile.keyVelocityTakes[
                static_cast<size_t>(keyIndex)]);
        }
    }

    std::cout << "[ASFI] VELOCITY PITCH CONSISTENCY: notes-over-"
              << kWarningSpreadCents << "c=" << notesWithLargeSpread
              << " | maximum-layer-spread=" << maximumSpreadCents
              << " cents | source-tuning-preserved=yes\n";
}

bool appendRenderedFrames(
    sfs::VoiceManager& synth,
    size_t frames,
    AudioRenderMetrics* metrics) {
    std::array<float, sfs::VoiceManager::kMaxBlock> left{};
    std::array<float, sfs::VoiceManager::kMaxBlock> right{};

    while (frames > 0) {
        const size_t count = std::min(frames, sfs::VoiceManager::kMaxBlock);
        synth.processBlock(left.data(), right.data(), count);
        for (size_t frame = 0; frame < count; ++frame) {
            const float l = left[frame];
            const float r = right[frame];
            if (!std::isfinite(l) || !std::isfinite(r))
                return false;

            // Measure the algorithmic render in place. Audio frames are used
            // only for finite-value/RMS checks and are never serialized,
            // cached, or retained as a playback asset.
            if (metrics) {
                metrics->peak = std::max(
                    metrics->peak, std::max(std::abs(l), std::abs(r)));
                metrics->sumSquares += 0.5 *
                    (static_cast<double>(l) * l +
                     static_cast<double>(r) * r);
                ++metrics->sampleFrames;
            }
        }
        frames -= count;
    }
    return true;
}

bool renderAndValidateKawaiProfile(
    const sfs::InstrumentProfile& profile) {
    constexpr int sampleRate = 48000;
    sfs::VoiceManager synth;
    synth.prepare(static_cast<float>(sampleRate), 16);
    synth.setProfile(&profile);
    synth.setMasterGain(0.7f);
    synth.setStereoWidth(0.7f);

    // Keep measured source tuning instead of silently forcing equal temperament.
    // Deviations beyond 150 cents suggest a wrong root or failed pitch analysis.
    constexpr float kPitchWarningCents = 25.0f;
    constexpr float kMaximumPitchDeviationCents = 150.0f;
    size_t playableNotes = 0;
    size_t velocityVariantNotes = 0;
    std::vector<std::string> uncoveredNoteDiagnostics;
    std::vector<std::string> sourcePitchWarnings;
    for (int midiNote = sfs::kMidiNoteMin;
         midiNote <= sfs::kMidiNoteMax; ++midiNote) {
        const auto soft = synth.blendedKey(midiNote, 32);
        const auto hard = synth.blendedKey(midiNote, 112);
        const float expected = sfs::midiNoteToHz(midiNote);
        const float softFundamental = soft.fundamentalHz;
        const float hardFundamental = hard.fundamentalHz;
        const auto centsError = [expected](float value) {
            return std::isfinite(value) && value > 0.0f
                ? 1200.0f * std::log2(value / expected)
                : std::numeric_limits<float>::quiet_NaN();
        };
        const float softPitchCents = centsError(softFundamental);
        const float hardPitchCents = centsError(hardFundamental);
        std::string failureReason;
        if (soft.partials.empty() || hard.partials.empty() ||
            !std::isfinite(softFundamental) ||
            !std::isfinite(hardFundamental) ||
            softFundamental <= 0.0f || hardFundamental <= 0.0f) {
            failureReason = "missing/non-finite partial profile";
        } else if (!std::isfinite(softPitchCents) ||
                   !std::isfinite(hardPitchCents) ||
                   std::abs(softPitchCents) > kMaximumPitchDeviationCents ||
                   std::abs(hardPitchCents) > kMaximumPitchDeviationCents) {
            failureReason =
                "fundamental deviation exceeds +/-150 cents (possible wrong root)";
        }

        if (!failureReason.empty()) {
            uncoveredNoteDiagnostics.push_back(
                "MIDI " + std::to_string(midiNote) + " " + failureReason +
                " | expected=" + std::to_string(expected) +
                " Hz soft=" + std::to_string(softFundamental) +
                " Hz (" + std::to_string(softPitchCents) +
                " cents) hard=" + std::to_string(hardFundamental) +
                " Hz (" + std::to_string(hardPitchCents) +
                " cents) | partials=" +
                std::to_string(soft.partials.size()) + "/" +
                std::to_string(hard.partials.size()));
            continue;
        }

        if (std::abs(softPitchCents) > kPitchWarningCents ||
            std::abs(hardPitchCents) > kPitchWarningCents) {
            sourcePitchWarnings.push_back(
                "MIDI " + std::to_string(midiNote) +
                " | expected=" + std::to_string(expected) +
                " Hz soft=" + std::to_string(softFundamental) +
                " Hz (" + std::to_string(softPitchCents) +
                " cents) hard=" + std::to_string(hardFundamental) +
                " Hz (" + std::to_string(hardPitchCents) +
                " cents) | measured source tuning retained");
        }

        bool validPartials = true;
        bool velocityDiffers =
            soft.partials.size() != hard.partials.size() ||
            std::abs(soft.attackTime - hard.attackTime) > 1.0e-4f;
        size_t invalidPartialIndex = 0;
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
                invalidPartialIndex = index;
                break;
            }
            if (std::abs(a.frequencyRatio - b.frequencyRatio) > 1.0e-4f ||
                std::abs(a.amplitude - b.amplitude) > 1.0e-4f)
                velocityDiffers = true;
        }
        if (!validPartials) {
            uncoveredNoteDiagnostics.push_back(
                "MIDI " + std::to_string(midiNote) +
                " contains non-finite partial data at index " +
                std::to_string(invalidPartialIndex));
            continue;
        }
        ++playableNotes;
        if (velocityDiffers)
            ++velocityVariantNotes;
    }

    std::cout << "[ASFI] SYNTHESIS COVERAGE: playable-notes="
              << playableNotes << "/" << sfs::kNumKeys
              << " velocity-variant-notes=" << velocityVariantNotes
              << " source-pitch-warning-notes=" << sourcePitchWarnings.size()
              << "\n";
    if (!sourcePitchWarnings.empty()) {
        for (const auto& warning : sourcePitchWarnings)
            std::cout << "[ASFI] SOURCE PITCH WARNING: "
                      << warning << "\n";
    }
    if (!uncoveredNoteDiagnostics.empty()) {
        for (const auto& diagnostic : uncoveredNoteDiagnostics)
            std::cout << "[ASFI] SYNTHESIS COVERAGE GAP: "
                      << diagnostic << "\n";
    }
    if (playableNotes != sfs::kNumKeys || velocityVariantNotes < 20) {
        std::cerr << "[ASFI] ERROR: synthesis coverage/velocity routing failed.\n";
        return false;
    }

    AudioRenderMetrics lowC4;
    AudioRenderMetrics highC4;
    struct RenderCheckNote {
        int midiNote;
        float velocity;
        AudioRenderMetrics* metrics;
    };
    const RenderCheckNote notes[] = {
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
                synth, static_cast<size_t>(sampleRate), note.metrics)) {
            std::cerr << "[ASFI] ERROR: non-finite algorithmic render output.\n";
            return false;
        }

        sfs::NoteOffEvent off;
        off.midiNote = note.midiNote;
        synth.noteOff(off);
        if (!appendRenderedFrames(
                synth, static_cast<size_t>(sampleRate / 2), nullptr)) {
            std::cerr << "[ASFI] ERROR: non-finite algorithmic release tail.\n";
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

    std::cout << "[ASFI] ALGORITHMIC RENDER CHECK PASSED"
              << " | notes=5 | duration=7.5s"
              << " | audio-files-written=0"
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

        // Report velocity-dependent pitch dispersion with the source filename
        // and MIDI range. This is diagnostic only: keep measured source tuning
        // untouched, because the profile may intentionally model an acoustic
        // instrument whose tuning is not equal-tempered.
        reportVelocityLayerPitchSpread(profile);

        struct ProfileMetrics {
            size_t tonalKeys = 0;
            size_t velocityKeys = 0;
            size_t velocityTakes = 0;
            size_t eventTakes = 0;
            size_t explicitVelocityCells = 0;
            size_t nearestLayerFallbackCells = 0;
            size_t unrouteableVelocityCells = 0;
            size_t sourceNotesWithoutExplicitVelocityRanges = 0;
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

                const auto& takeSet =
                    measured.keyVelocityTakes[static_cast<size_t>(keyIndex)];
                const auto& takes = takeSet.takes;
                if (!takes.empty()) {
                    ++metrics.velocityKeys;
                    metrics.velocityTakes += takes.size();
                    const bool hasExplicitVelocityRange = std::any_of(
                        takes.begin(), takes.end(),
                        [](const sfs::VelocityTakeProfile& take) {
                            return take.hasExplicitVelocityMapping;
                        });
                    if (!hasExplicitVelocityRange)
                        ++metrics.sourceNotesWithoutExplicitVelocityRanges;
                    for (int velocity = 1; velocity <= 127; ++velocity) {
                        if (takeSet.isVelocityMeasured(velocity)) {
                            ++metrics.explicitVelocityCells;
                        } else if (!takeSet.takesForVelocity(velocity).empty()) {
                            ++metrics.nearestLayerFallbackCells;
                        } else {
                            ++metrics.unrouteableVelocityCells;
                        }
                    }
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
                  << "[ASFI] SOURCE COVERAGE: directly-measured-tonal-keys="
                  << memoryMetrics.tonalKeys << "/" << sfs::kNumKeys << "\n"
                  << "[ASFI] VELOCITY MAP COVERAGE: explicit-SFZ-range-cells="
                  << memoryMetrics.explicitVelocityCells << "/"
                  << memoryMetrics.velocityKeys * 127
                  << " nearest-layer-fallback-cells="
                  << memoryMetrics.nearestLayerFallbackCells
                  << " unrouteable-cells=" << memoryMetrics.unrouteableVelocityCells
                  << " source-notes-without-explicit-ranges="
                  << memoryMetrics.sourceNotesWithoutExplicitVelocityRanges << "\n"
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
                  << "[ASFI] ROUND-TRIP VELOCITY MAP COVERAGE: explicit-SFZ-range-cells="
                  << savedMetrics.explicitVelocityCells << "/"
                  << savedMetrics.velocityKeys * 127
                  << " nearest-layer-fallback-cells="
                  << savedMetrics.nearestLayerFallbackCells
                  << " unrouteable-cells=" << savedMetrics.unrouteableVelocityCells
                  << " source-notes-without-explicit-ranges="
                  << savedMetrics.sourceNotesWithoutExplicitVelocityRanges << "\n"
                  << "[ASFI] ROUND-TRIP TONAL KEY MIDI: "
                  << savedMetrics.tonalKeyList << "\n"
                  << "[ASFI] ROUND-TRIP VELOCITY TAKE DISTRIBUTION: "
                  << savedMetrics.velocityTakeList << "\n";

        if (savedMetrics.tonalKeys != memoryMetrics.tonalKeys ||
            savedMetrics.velocityKeys != memoryMetrics.velocityKeys ||
            savedMetrics.velocityTakes != memoryMetrics.velocityTakes ||
            savedMetrics.eventTakes != memoryMetrics.eventTakes ||
            savedMetrics.explicitVelocityCells != memoryMetrics.explicitVelocityCells ||
            savedMetrics.nearestLayerFallbackCells != memoryMetrics.nearestLayerFallbackCells ||
            savedMetrics.unrouteableVelocityCells != memoryMetrics.unrouteableVelocityCells ||
            savedMetrics.sourceNotesWithoutExplicitVelocityRanges !=
                memoryMetrics.sourceNotesWithoutExplicitVelocityRanges) {
            std::cerr << "[ASFI] ERROR: preset serialization changed measured coverage.\n";
            return 6;
        }

        if (!renderAndValidateKawaiProfile(verify))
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
