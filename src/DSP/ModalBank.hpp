#pragma once

#include "Core/Types.hpp"
#include "ComplexResonator.hpp"
#include <array>
#include <vector>
#include <cmath>
#include <algorithm>

namespace sfs {

class ModalBank {
public:
    static constexpr size_t kMaxModes = 8;

    void prepare(float sampleRate) {
        sampleRate_ = std::isfinite(sampleRate)
            ? std::clamp(sampleRate, 8000.0f, 384000.0f) : 48000.0f;
        for (auto& resonator : resonators_)
            resonator.reset();
        gains_.fill(0.0f);
        numModes_ = 0;
    }

    void setModes(const std::vector<ModalResonatorParams>& modes) {
        numModes_ = 0;
        gains_.fill(0.0f);
        for (const auto& mode : modes) {
            if (!duplicatesExisting_(mode.frequency))
                appendMode_(mode);
        }
        normalizeGains_();
    }

    // Per-key measured body modes take precedence; non-duplicate global
    // modes fill only a few remaining slots. Gain normalization limits the
    // total excitation independently of how many mode candidates were found.
    void setModes(const std::vector<ModalResonatorParams>& globalModes,
                  const std::vector<ModalResonatorParams>& keyModes) {
        numModes_ = 0;
        gains_.fill(0.0f);
        for (const auto& mode : keyModes)
            appendMode_(mode);
        for (const auto& mode : globalModes) {
            if (!duplicatesExisting_(mode.frequency))
                appendMode_(mode);
        }
        normalizeGains_();
    }

    void excite(float impulse) noexcept {
        if (!std::isfinite(impulse))
            return;
        for (size_t i = 0; i < numModes_; ++i)
            resonators_[i].excite(impulse * 0.35f);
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
            const float tolerance = std::max(2.0f, frequency * 0.003f);
            if (std::abs(previous - frequency) <= tolerance)
                return true;
        }
        return false;
    }

    void appendMode_(const ModalResonatorParams& mode) noexcept {
        // Soundboard modes are deliberately restricted to the audible body
        // band. Invalid decay is rejected rather than converted to an almost
        // undamped resonator; high-Q narrow peaks often sound like electronic
        // whistles when excited independently of the string harmonics.
        if (numModes_ >= kMaxModes ||
            !std::isfinite(mode.frequency) ||
            mode.frequency < 50.0f || mode.frequency > 5000.0f ||
            mode.frequency >= sampleRate_ * 0.40f ||
            !std::isfinite(mode.gain) || mode.gain <= 0.0f ||
            !std::isfinite(mode.decay) ||
            mode.decay < 0.35f || mode.decay > 45.0f ||
            !std::isfinite(mode.q))
            return;
        const size_t index = numModes_++;
        const float decay = std::clamp(mode.decay, 0.35f, 45.0f);
        const float q = std::clamp(mode.q, 1.0f, 30.0f);
        const float gain = std::clamp(mode.gain, 0.0f, 0.20f);
        resonators_[index].setup(mode.frequency, decay, sampleRate_);
        resonators_[index].setGain(gain);
        frequencies_[index] = mode.frequency;
        gains_[index] = gain;
        q_[index] = q;
    }

    void normalizeGains_() noexcept {
        float sum = 0.0f;
        for (size_t i = 0; i < numModes_; ++i)
            sum += gains_[i];
        const float scale = sum > 0.45f ? 0.45f / sum : 1.0f;
        if (scale >= 0.999999f)
            return;
        for (size_t i = 0; i < numModes_; ++i) {
            gains_[i] *= scale;
            resonators_[i].setGain(gains_[i]);
        }
    }

    std::array<ComplexResonator, kMaxModes> resonators_{};
    std::array<float, kMaxModes> q_{};
    std::array<float, kMaxModes> frequencies_{};
    std::array<float, kMaxModes> gains_{};
    size_t numModes_ = 0;
    float sampleRate_ = 48000.0f;
};

} // namespace sfs
