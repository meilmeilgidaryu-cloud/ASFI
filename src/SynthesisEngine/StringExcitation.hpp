#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"
#include <array>
#include <algorithm>
#include <cmath>
#include <cstddef>

namespace sfs {

// Resolves the detuning of the unison strings for one piano key. Explicit
// measured detuning wins. When a profile contains no string offsets, use a
// subtle, deterministic note-dependent unison spread instead of rendering
// identical copies of the same partial. The offsets are centered so they do
// not alter the measured note's average tuning.
class StringExcitationModel {
public:
    static constexpr size_t kMaximumStrings = 3;

    static size_t resolveDetunings(
        const KeyProfile& key, int midiNote,
        std::array<float, kMaximumStrings>& detuningsCents) noexcept
    {
        detuningsCents.fill(0.0f);
        const size_t stringCount = static_cast<size_t>(
            std::clamp(key.numStrings, 1, static_cast<int>(kMaximumStrings)));

        float sum = 0.0f;
        bool hasExplicitDetuning = false;
        for (size_t stringIndex = 0; stringIndex < stringCount; ++stringIndex) {
            const float value = key.stringDetuneCents[stringIndex];
            const float safeValue = std::isfinite(value)
                ? std::clamp(value, -25.0f, 25.0f) : 0.0f;
            detuningsCents[stringIndex] = safeValue;
            sum += safeValue;
            hasExplicitDetuning = hasExplicitDetuning ||
                std::abs(safeValue) > 0.01f;
        }

        if (hasExplicitDetuning) {
            const float mean = sum / static_cast<float>(stringCount);
            for (size_t stringIndex = 0; stringIndex < stringCount; ++stringIndex)
                detuningsCents[stringIndex] -= mean;
            return stringCount;
        }

        if (stringCount == 1)
            return stringCount;

        // These small spreads create slow unison beating without turning the
        // note audibly out of tune. Varying the phase by MIDI key avoids a
        // uniform chorus pattern across the whole keyboard. Repeated Note Ons
        // of the same key always resolve to the same string frequencies.
        const float spreadCents = stringCount == 2 ? 0.85f : 1.15f;
        const float notePhase = static_cast<float>(midiNote) * 0.17320508f;
        for (size_t stringIndex = 0; stringIndex < stringCount; ++stringIndex) {
            const float phase = notePhase + kTwoPi *
                static_cast<float>(stringIndex) /
                static_cast<float>(stringCount);
            detuningsCents[stringIndex] = spreadCents * std::sin(phase);
        }

        // Floating-point roundoff aside, the equally spaced sine phases have
        // zero mean. Re-center explicitly to keep the fundamental pitch fixed.
        float mean = 0.0f;
        for (size_t stringIndex = 0; stringIndex < stringCount; ++stringIndex)
            mean += detuningsCents[stringIndex];
        mean /= static_cast<float>(stringCount);
        for (size_t stringIndex = 0; stringIndex < stringCount; ++stringIndex)
            detuningsCents[stringIndex] -= mean;

        return stringCount;
    }

    static float frequencyWithDetuning(
        float frequencyHz, float detuningCents) noexcept
    {
        if (!std::isfinite(frequencyHz) || frequencyHz <= 0.0f)
            return 0.0f;
        const float safeDetuning = std::isfinite(detuningCents)
            ? std::clamp(detuningCents, -25.0f, 25.0f) : 0.0f;
        return frequencyHz * centsToRatio(safeDetuning);
    }
};

} // namespace sfs
