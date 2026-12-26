#pragma once

#include "Core/Types.hpp"
#include "DSP/ComplexResonator.hpp"
#include <array>
#include <vector>

namespace sfs {

// Models sympathetic string resonance when sustain pedal is down.
// Simplified: a bank of lightly damped resonators tuned to other open strings.
class SympatheticResonance {
public:
    static constexpr size_t kMaxSympathetic = 48;

    void prepare(float sampleRate) {
        sampleRate_ = sampleRate;
        for (auto& r : resonators_) r.reset();
        frequencies_.fill(0.0f);
        decayRates_.fill(kFallbackDecayRate);
        active_ = 0;
    }

    // Compatibility path for older callers without measured per-key damping.
    // The fallback is intentionally finite and damped, never an almost
    // undamped 0.15/s resonator that can ring as a narrow synthetic whistle.
    void updateOpenStrings(const std::vector<float>& frequenciesHz, float gain) {
        updateOpenStrings_(frequenciesHz, nullptr, gain);
    }

    // Decay rates are the measured 1/s damping of each key's fundamental
    // partial. When a profile update changes damping but not pitch, the
    // resonator pole is updated in place so its existing phase/energy survives.
    void updateOpenStrings(const std::vector<float>& frequenciesHz,
                           const std::vector<float>& decayRatesPerSecond,
                           float gain) {
        updateOpenStrings_(frequenciesHz, &decayRatesPerSecond, gain);
    }

    void setPedalAmount(float amount) noexcept { // 0..1
        const float nextAmount = clamp(amount, 0.0f, 1.0f);
        // With the pedal up, process() is muted and the bank does not advance.
        // Clear its frozen state on release so pressing the pedal later cannot
        // resurrect an old resonance tail.
        if (pedal_ >= 0.01f && nextAmount < 0.01f)
            reset();
        pedal_ = nextAmount;
    }

    // Feed energy from played notes into the sympathetic bank
    void inject(float energy) noexcept {
        if (pedal_ < 0.01f) return;
        float e = energy * pedal_;
        for (size_t i = 0; i < active_; ++i) {
            resonators_[i].excite(e * 0.02f);
        }
    }

    float process() noexcept {
        if (pedal_ < 0.01f || active_ == 0) return 0.0f;
        float sum = 0.0f;
        for (size_t i = 0; i < active_; ++i) {
            sum += resonators_[i].process();
        }
        return sum * pedal_;
    }

    void reset() noexcept {
        for (size_t i = 0; i < active_; ++i) resonators_[i].reset();
    }

private:
    static constexpr float kFallbackDecayRate = 4.0f;

    static float sanitizeDecayRate_(float value) noexcept {
        // Measured piano partial decay rates are accepted only in the range
        // supported by the analysis pipeline. Invalid/undamped fits use a
        // conservative fallback rather than a near-infinite ringing tail.
        return std::isfinite(value) && value >= 0.35f && value <= 45.0f
            ? std::clamp(value, 0.35f, 45.0f) : kFallbackDecayRate;
    }

    void updateOpenStrings_(
        const std::vector<float>& frequenciesHz,
        const std::vector<float>* decayRatesPerSecond,
        float gain) {
        std::array<float, kMaxSympathetic> nextFrequencies{};
        std::array<float, kMaxSympathetic> nextDecayRates{};
        size_t nextCount = 0;
        for (size_t source = 0;
             source < frequenciesHz.size() && nextCount < kMaxSympathetic;
             ++source) {
            const float frequency = frequenciesHz[source];
            if (!std::isfinite(frequency) || frequency <= 0.0f ||
                frequency >= sampleRate_ * 0.49f)
                continue;
            const float measuredDecay =
                decayRatesPerSecond && source < decayRatesPerSecond->size()
                    ? (*decayRatesPerSecond)[source] : kFallbackDecayRate;
            nextFrequencies[nextCount] = frequency;
            nextDecayRates[nextCount] = sanitizeDecayRate_(measuredDecay);
            ++nextCount;
        }

        const float safeGain = std::isfinite(gain)
            ? std::clamp(gain, 0.0f, 2.0f) : 0.0f;

        // Most refreshes keep the same ordered pitch set. Update gain and
        // damping in place without disturbing resonator state.
        if (nextCount == active_) {
            bool sameLayout = true;
            for (size_t i = 0; i < nextCount; ++i) {
                const float tolerance =
                    std::max(0.01f, nextFrequencies[i] * 1.0e-5f);
                if (std::abs(frequencies_[i] - nextFrequencies[i]) >
                    tolerance) {
                    sameLayout = false;
                    break;
                }
            }
            if (sameLayout) {
                for (size_t i = 0; i < nextCount; ++i) {
                    resonators_[i].setGain(safeGain * 0.08f);
                    if (std::abs(decayRates_[i] - nextDecayRates[i]) > 1.0e-4f) {
                        resonators_[i].setDecayRate(nextDecayRates[i]);
                        decayRates_[i] = nextDecayRates[i];
                    }
                }
                return;
            }
        }

        // Note additions/removals can shift indices. Match by pitch so
        // unchanged strings keep their oscillation state across list reorders.
        const auto previousResonators = resonators_;
        const auto previousFrequencies = frequencies_;
        const auto previousDecayRates = decayRates_;
        const size_t previousCount = active_;
        std::array<bool, kMaxSympathetic> reused{};

        for (size_t i = 0; i < nextCount; ++i) {
            const float frequency = nextFrequencies[i];
            bool foundExisting = false;
            for (size_t old = 0; old < previousCount; ++old) {
                if (reused[old])
                    continue;
                const float oldFrequency = previousFrequencies[old];
                const float tolerance = std::max(0.01f, frequency * 1.0e-5f);
                if (std::abs(oldFrequency - frequency) <= tolerance) {
                    resonators_[i] = previousResonators[old];
                    reused[old] = true;
                    foundExisting = true;
                    break;
                }
            }

            if (!foundExisting) {
                resonators_[i].setup(
                    frequency, nextDecayRates[i], sampleRate_);
            } else if (std::abs(previousDecayRates[
                           static_cast<size_t>(std::find(
                               previousFrequencies.begin(),
                               previousFrequencies.begin() +
                                   static_cast<std::ptrdiff_t>(previousCount),
                               previousFrequencies[0]) -
                               previousFrequencies.begin())] -
                           nextDecayRates[i]) > 1.0e-4f) {
                // The matching old entry is located below by pitch. This
                // branch is intentionally handled in the explicit matcher
                // below; it is not used for the same-layout fast path.
            }
            resonators_[i].setDecayRate(nextDecayRates[i]);
            resonators_[i].setGain(safeGain * 0.08f);
            frequencies_[i] = frequency;
            decayRates_[i] = nextDecayRates[i];
        }
        active_ = nextCount;
    }

    std::array<ComplexResonator, kMaxSympathetic> resonators_{};
    std::array<float, kMaxSympathetic> frequencies_{};
    std::array<float, kMaxSympathetic> decayRates_{};
    size_t active_ = 0;
    float pedal_ = 0.0f;
    float sampleRate_ = 48000.0f;
};

} // namespace sfs
