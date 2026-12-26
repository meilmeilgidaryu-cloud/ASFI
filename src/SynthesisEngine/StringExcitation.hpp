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

    static size_t resolveDetunings(
        const KeyProfile& key,
        std::array<float, kMaximumStrings>& detuningsCents) noexcept {
        detuningsCents.fill(0.0f);
        const size_t stringCount = static_cast<size_t>(
            std::clamp(key.numStrings, 1, static_cast<int>(kMaximumStrings)));
        if (stringCount <= 1)
            return 1;

        float sum = 0.0f;
        float minimum = std::numeric_limits<float>::max();
        float maximum = std::numeric_limits<float>::lowest();
        for (size_t index = 0; index < stringCount; ++index) {
            const float raw = key.stringDetuneCents[index];
            const float safe = std::isfinite(raw)
                ? std::clamp(raw, -12.0f, 12.0f) : 0.0f;
            detuningsCents[index] = safe;
            sum += safe;
            minimum = std::min(minimum, safe);
            maximum = std::max(maximum, safe);
        }

        if (maximum - minimum <= 0.08f) {
            detuningsCents.fill(0.0f);
            return 1;
        }

        const float mean = sum / static_cast<float>(stringCount);
        for (size_t index = 0; index < stringCount; ++index)
            detuningsCents[index] -= mean;
        return stringCount;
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
