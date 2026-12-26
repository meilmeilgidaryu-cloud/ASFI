#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

namespace sfs {

// Resolves only per-partial string phasors that passed the numerical
// decomposition and profile validation gates. The aggregate partial remains
// the fallback whenever any component is missing or malformed.
class StringExcitationModel {
public:
    static constexpr size_t kMaximumStrings = 3;
    static constexpr float kMinimumPhasorConfidence = 0.68f;

    static const UnisonPartialPhasors* resolvePartialPhasors(
        const KeyProfile& key, size_t partialIndex) noexcept {
        if (key.numStrings < 2 || key.numStrings > 3 ||
            partialIndex >= key.partials.size() ||
            partialIndex >= key.unisonPartials.size())
            return nullptr;

        const auto& phasors = key.unisonPartials[partialIndex];
        if (!phasors.measured ||
            phasors.stringCount != static_cast<uint8_t>(key.numStrings) ||
            phasors.confidence < kMinimumPhasorConfidence ||
            !std::isfinite(phasors.confidence) ||
            phasors.confidence > 1.0f)
            return nullptr;

        float weightEnergy = 0.0f;
        for (size_t index = 0; index < phasors.stringCount; ++index) {
            const float ratio = phasors.frequencyRatios[index];
            const float weight = phasors.amplitudeWeights[index];
            const float phase = phasors.phaseRadians[index];
            if (!std::isfinite(ratio) || ratio < 0.98f || ratio > 1.02f ||
                !std::isfinite(weight) || weight <= 0.0f || weight > 1.0f ||
                !std::isfinite(phase) ||
                std::abs(phase) > 3.141593f + 1.0e-3f)
                return nullptr;
            weightEnergy += weight * weight;
        }
        if (!std::isfinite(weightEnergy) ||
            std::abs(weightEnergy - 1.0f) > 0.02f)
            return nullptr;
        return &phasors;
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
