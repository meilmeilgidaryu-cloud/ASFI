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
        active_ = 0;
    }

    // Call when pedal state or held notes change
    void updateOpenStrings(const std::vector<float>& frequenciesHz, float gain) {
        active_ = std::min(frequenciesHz.size(), kMaxSympathetic);
        for (size_t i = 0; i < active_; ++i) {
            // Very light damping for sympathetic
            resonators_[i].setup(frequenciesHz[i], 0.15f, sampleRate_);
            resonators_[i].setGain(gain * 0.08f);
        }
    }

    void setPedalAmount(float amount) noexcept { // 0..1
        pedal_ = clamp(amount, 0.0f, 1.0f);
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
    size_t active_ = 0;
    float pedal_ = 0.0f;
    float sampleRate_ = 48000.0f;
};

} // namespace sfs
