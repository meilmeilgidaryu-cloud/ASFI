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
        active_ = 0;
    }

    // Call when pedal state or held notes change. Keep the state of existing
    // resonators when their pitch remains present; repeated MIDI/CC updates
    // must not truncate an already audible sympathetic tail.
    void updateOpenStrings(const std::vector<float>& frequenciesHz, float gain) {
        const size_t nextCount = std::min(frequenciesHz.size(), kMaxSympathetic);

        // Most updates keep the same ordered set of open strings. Only their
        // gain may have changed, so retain all oscillator state in-place.
        if (nextCount == active_) {
            bool sameLayout = true;
            for (size_t i = 0; i < nextCount; ++i) {
                const float frequency = frequenciesHz[i];
                const float tolerance = std::max(0.01f, frequency * 1.0e-5f);
                if (std::abs(frequencies_[i] - frequency) > tolerance) {
                    sameLayout = false;
                    break;
                }
            }
            if (sameLayout) {
                for (size_t i = 0; i < nextCount; ++i)
                    resonators_[i].setGain(gain * 0.08f);
                return;
            }
        }

        // Note additions/removals can shift indices. Match old entries by
        // frequency so unchanged strings keep their accumulated resonant state.
        const auto previousResonators = resonators_;
        const auto previousFrequencies = frequencies_;
        const size_t previousCount = active_;
        std::array<bool, kMaxSympathetic> reused{};

        for (size_t i = 0; i < nextCount; ++i) {
            const float frequency = frequenciesHz[i];
            bool foundExisting = false;
            for (size_t old = 0; old < previousCount; ++old) {
                if (reused[old]) continue;
                const float previousFrequency = previousFrequencies[old];
                const float tolerance = std::max(0.01f, frequency * 1.0e-5f);
                if (std::abs(previousFrequency - frequency) <= tolerance) {
                    resonators_[i] = previousResonators[old];
                    reused[old] = true;
                    foundExisting = true;
                    break;
                }
            }

            if (!foundExisting)
                resonators_[i].setup(frequency, 0.15f, sampleRate_);
            resonators_[i].setGain(gain * 0.08f);
            frequencies_[i] = frequency;
        }

        active_ = nextCount;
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
    std::array<ComplexResonator, kMaxSympathetic> resonators_{};
    std::array<float, kMaxSympathetic> frequencies_{};
    size_t active_ = 0;
    float pedal_ = 0.0f;
    float sampleRate_ = 48000.0f;
};

} // namespace sfs
