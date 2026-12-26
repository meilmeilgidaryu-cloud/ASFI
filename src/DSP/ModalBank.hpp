#pragma once

#include "Core/Types.hpp"
#include "ComplexResonator.hpp"
#include <array>
#include <vector>
#include <cmath>

namespace sfs {

class ModalBank {
public:
    static constexpr size_t kMaxModes = 32;

    void prepare(float sampleRate) {
        sampleRate_ = sampleRate;
        for (auto& resonator : resonators_)
            resonator.reset();
        numModes_ = 0;
    }

    void setModes(const std::vector<ModalResonatorParams>& modes) {
        numModes_ = 0;
        for (const auto& mode : modes)
            appendMode_(mode);
    }

    // Per-key measured body modes take precedence; non-duplicate global
    // instrument modes fill the remaining fixed-capacity slots. This keeps
    // the audio-thread Note On path allocation-free.
    void setModes(const std::vector<ModalResonatorParams>& globalModes,
                  const std::vector<ModalResonatorParams>& keyModes) {
        numModes_ = 0;
        for (const auto& mode : keyModes)
            appendMode_(mode);
        for (const auto& mode : globalModes) {
            if (!duplicatesExisting_(mode.frequency))
                appendMode_(mode);
        }
    }

    void excite(float impulse) noexcept {
        for (size_t i = 0; i < numModes_; ++i) {
            resonators_[i].excite(
                impulse * (0.5f + 0.5f / (1.0f + q_[i] * 0.01f)));
        }
    }

    float process() noexcept {
        float sum = 0.0f;
        for (size_t i = 0; i < numModes_; ++i)
            sum += resonators_[i].process();
        return sum;
    }

    void reset() noexcept {
        for (size_t i = 0; i < numModes_; ++i)
            resonators_[i].reset();
    }

    size_t numModes() const noexcept { return numModes_; }

private:
    bool duplicatesExisting_(float frequency) const noexcept {
        if (!std::isfinite(frequency) || frequency <= 0.0f)
            return true;
        for (size_t i = 0; i < numModes_; ++i) {
            const float previous = frequencies_[i];
            const float tolerance = std::max(1.0f, frequency * 0.0025f);
            if (std::abs(previous - frequency) <= tolerance)
                return true;
        }
        return false;
    }

    void appendMode_(const ModalResonatorParams& mode) noexcept {
        if (numModes_ >= kMaxModes ||
            !std::isfinite(mode.frequency) ||
            mode.frequency < 20.0f || mode.frequency >= sampleRate_ * 0.49f ||
            !std::isfinite(mode.gain) || mode.gain <= 0.0f ||
            !std::isfinite(mode.decay) || !std::isfinite(mode.q))
            return;
        const size_t index = numModes_++;
        const float decay = std::clamp(mode.decay, 0.05f, 120.0f);
        const float q = std::clamp(mode.q, 0.1f, 200.0f);
        resonators_[index].setup(mode.frequency, decay, sampleRate_);
        resonators_[index].setGain(std::clamp(mode.gain, 0.0f, 1.0f));
        frequencies_[index] = mode.frequency;
        q_[index] = q;
    }

    std::array<ComplexResonator, kMaxModes> resonators_{};
    std::array<float, kMaxModes> q_{};
    std::array<float, kMaxModes> frequencies_{};
    size_t numModes_ = 0;
    float sampleRate_ = 48000.0f;
};

} // namespace sfs
