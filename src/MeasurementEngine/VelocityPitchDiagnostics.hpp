#pragma once

#include "Core/Types.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace sfs {

// Offline measurement diagnostic. It compares the pitch measured from each
// source recording with the final pitch after its authored SFZ tune/transpose
// mapping. It never reads, stores, or renders waveform data.
class VelocityPitchDiagnostics {
public:
    static std::vector<std::string> collect(
        const InstrumentProfile& profile,
        double warningSpreadCents = 25.0) {
        std::vector<std::string> lines;
        if (!std::isfinite(warningSpreadCents) ||
            warningSpreadCents < 0.0 || profile.numKeys <= 0)
            return lines;

        struct TakePitch {
            int velocityMin = 1;
            int velocityMax = 127;
            double sourceCents = 0.0;
            double tuneCents = 0.0;
            double mappedCents = 0.0;
            std::string filename;
        };

        size_t warningCount = 0;
        size_t storedWarningCount = 0;
        constexpr size_t kMaximumWarnings = 16;
        constexpr size_t kMaximumTakeLines = 8;

        const auto inspectTakeSet = [&](int midiNote,
                                        const std::string& microphone,
                                        const KeyVelocityTakes& takeSet) {
            const double expectedHz = midiNoteToHz(midiNote);
            if (!std::isfinite(expectedHz) || expectedHz <= 0.0)
                return;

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

                // SfzParser preserves the region-level tune/transpose sum in
                // the Take ID. Subtract it to recover the raw source pitch;
                // do not modify the measured profile or the mapping itself.
                double tuneCents = 0.0;
                constexpr char kTuneMarker[] = "#tuneCents=";
                const std::string marker(kTuneMarker);
                const size_t markerAt = take.takeId.rfind(marker);
                if (markerAt != std::string::npos) {
                    const std::string value =
                        take.takeId.substr(markerAt + marker.size());
                    char* end = nullptr;
                    const double parsed = std::strtod(value.c_str(), &end);
                    if (end != value.c_str() && end &&
                        *end == '\0' && std::isfinite(parsed) &&
                        std::abs(parsed) <= 2400.0)
                        tuneCents = parsed;
                }

                std::string filename = take.samplePath;
                const size_t separator = filename.find_last_of("/\\\\");
                if (separator != std::string::npos)
                    filename.erase(0, separator + 1);
                if (filename.empty())
                    filename = take.takeId;

                const int velocityMin = std::clamp(
                    take.midiVelocityMin, 1, 127);
                pitches.push_back({
                    velocityMin,
                    std::clamp(take.midiVelocityMax, velocityMin, 127),
                    mappedCents - tuneCents,
                    tuneCents,
                    mappedCents,
                    std::move(filename)
                });
            }

            if (pitches.size() < 2)
                return;

            const auto [mappedMin, mappedMax] = std::minmax_element(
                pitches.begin(), pitches.end(),
                [](const TakePitch& left, const TakePitch& right) {
                    return left.mappedCents < right.mappedCents;
                });
            const auto [sourceMin, sourceMax] = std::minmax_element(
                pitches.begin(), pitches.end(),
                [](const TakePitch& left, const TakePitch& right) {
                    return left.sourceCents < right.sourceCents;
                });
            const double mappedSpread =
                mappedMax->mappedCents - mappedMin->mappedCents;
            const double sourceSpread =
                sourceMax->sourceCents - sourceMin->sourceCents;
            if (!std::isfinite(mappedSpread) ||
                mappedSpread <= warningSpreadCents)
                return;

            ++warningCount;
            if (storedWarningCount >= kMaximumWarnings)
                return;
            ++storedWarningCount;

            std::ostringstream summary;
            summary << std::fixed << std::setprecision(1)
                    << "SFZ VELOCITY PITCH WARNING: MIDI " << midiNote
                    << " / " << microphone
                    << " | mapped spread=" << mappedSpread << " cents"
                    << " | raw-source spread=" << sourceSpread << " cents";
            if (sourceSpread <= warningSpreadCents)
                summary << " | SFZ tune/transpose is the dominant cause";
            else
                summary << " | source pitch layers also differ";
            lines.push_back(summary.str());

            const size_t takeLines = std::min(
                pitches.size(), kMaximumTakeLines);
            for (size_t i = 0; i < takeLines; ++i) {
                const auto& pitch = pitches[i];
                std::ostringstream detail;
                detail << std::fixed << std::setprecision(1)
                       << "  VELOCITY TAKE: " << pitch.velocityMin << "-"
                       << pitch.velocityMax
                       << " | raw-source=" << pitch.sourceCents << " cents"
                       << " | SFZ=" << std::showpos << pitch.tuneCents
                       << std::noshowpos << " cents"
                       << " | mapped=" << pitch.mappedCents << " cents"
                       << " | file=" << pitch.filename;
                lines.push_back(detail.str());
            }
            if (pitches.size() > takeLines) {
                lines.push_back("  ... " +
                    std::to_string(pitches.size() - takeLines) +
                    " additional Takes omitted");
            }
        };

        const int keyCount = std::clamp(
            profile.numKeys, 0, static_cast<int>(kNumKeys));
        for (int keyIndex = 0; keyIndex < keyCount; ++keyIndex) {
            const int midiNote = profile.lowestMidiNote + keyIndex;
            if (midiNote < kMidiNoteMin || midiNote > kMidiNoteMax)
                continue;

            if (profile.hasMicProfiles) {
                for (size_t micIndex = 0;
                     micIndex < kMaxMicSlots; ++micIndex) {
                    inspectTakeSet(
                        midiNote,
                        micSlotName_(static_cast<MicSlot>(micIndex)),
                        profile.micKeyVelocityTakes[micIndex]
                            [static_cast<size_t>(keyIndex)]);
                }
            } else {
                inspectTakeSet(
                    midiNote, "Primary",
                    profile.keyVelocityTakes[static_cast<size_t>(keyIndex)]);
            }
        }

        if (warningCount > storedWarningCount) {
            lines.push_back(
                std::to_string(warningCount - storedWarningCount) +
                " additional SFZ velocity pitch warnings omitted");
        }
        return lines;
    }

private:
    static const char* micSlotName_(MicSlot slot) noexcept {
        switch (slot) {
            case MicSlot::Close: return "Close";
            case MicSlot::Player: return "Player";
            case MicSlot::Room: return "Room";
            case MicSlot::Ambient: return "Ambient";
        }
        return "Unknown";
    }
};

} // namespace sfs
