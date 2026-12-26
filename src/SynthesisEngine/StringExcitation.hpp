#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace sfs {

// Converts measured per-key tuning metadata into stable independent string
// offsets. A multi-string profile with no resolved detuning remains a single
// composite resonator bank; the renderer never fabricates string offsets.
class StringExcitationModel {
public:
    static constexpr size_t kMaximumStrings = 3;

    // The measurement currently estimates per-string frequency offsets from
    // upper partials, but each stored Partial still contains one aggregate
    // amplitude and one aggregate phase for the *mixed* string sound.
    // Replicating that same phasor across separately detuned oscillators invents
    // per-string phase relationships and creates artificial chorus/beating.
    // Keep the measured composite partial intact until independent complex
    // amplitudes (magnitude + phase) are measured and retained per string.
    // The tuning offsets remain in KeyProfile as diagnostic/profile metadata.
    static size_t resolveDetunings(
        const KeyProfile&,
        std::array<float, kMaximumStrings>& detuningsCents) noexcept {
        detuningsCents.fill(0.0f);
        return 1;
    }

    static float frequencyWithDetuning(
        float frequencyHz, float detuningCents) noexcept {
        if (!std::isfinite(frequencyHz) || frequencyHz <= 0.0f)
            return 0.0f;
        const float safeDetuning = std::isfinite(detuningCents)
            ? std::clamp(detuningCents, -12.0f, 12.0f) : 0.0f;
        return frequencyHz * centsToRatio(safeDetuning);
    }
};

} // namespace sfs
