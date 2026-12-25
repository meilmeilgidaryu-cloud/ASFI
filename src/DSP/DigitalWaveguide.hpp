#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"
#include <vector>
#include <cmath>

namespace sfs {

// Simple Karplus-Strong style digital waveguide (one delay line + filter)
// Used for additional string body / interaction. Not the primary harmonic source.
class DigitalWaveguide {
public:
    void prepare(float sampleRate, float maxDelayMs = 50.0f) {
        sampleRate_ = sampleRate;
        maxDelaySamples_ = static_cast<size_t>(sampleRate * maxDelayMs * 0.001f) + 4;
        delay_.assign(maxDelaySamples_, 0.0f);
        writePos_ = 0;
        filterState_ = 0.0f;
        excitation_ = 0.0f;
        delaySamples_ = std::min(
            sampleRate_ / 440.0f,
            static_cast<float>(std::max<size_t>(1, maxDelaySamples_ - 2)));
    }

    void setFrequency(float hz) noexcept {
        const float maximumFrequency = std::max(20.0f, sampleRate_ * 0.49f);
        const float safeFrequency = std::isfinite(hz)
            ? clamp(hz, 20.0f, maximumFrequency) : 440.0f;
        const float maximumDelay = static_cast<float>(
            std::max<size_t>(1, maxDelaySamples_ > 2 ? maxDelaySamples_ - 2 : 1));
        delaySamples_ = clamp(sampleRate_ / safeFrequency, 1.0f, maximumDelay);
    }

    void setDecay(float decayPerSecond) noexcept {
        // Simple one-pole loss filter coefficient
        loss_ = decayFactor(decayPerSecond * 0.5f, sampleRate_);
    }

    void excite(float impulse) noexcept {
        // The excitation enters the read path once; the delayed write-back
        // then sustains it at the period selected by setFrequency().
        excitation_ += impulse;
    }

    float process() noexcept {
        if (delay_.size() < 3) {
            excitation_ = 0.0f;
            return 0.0f;
        }

        const float bufferSize = static_cast<float>(delay_.size());
        float readPosition = static_cast<float>(writePos_) - delaySamples_;
        if (readPosition < 0.0f)
            readPosition += bufferSize;

        const size_t i0 = static_cast<size_t>(readPosition);
        const size_t i1 = (i0 + 1) % delay_.size();
        const float fraction = readPosition - static_cast<float>(i0);
        const float y = delay_[i0] * (1.0f - fraction) +
                        delay_[i1] * fraction + excitation_;
        excitation_ = 0.0f;

        // Fractional delay read + one-pole loop damping.
        const float filtered = 0.5f * (y + filterState_) * loss_;
        filterState_ = y;
        delay_[writePos_] = filtered;
        writePos_ = (writePos_ + 1) % delay_.size();
        return filtered;
    }

    void reset() noexcept {
        std::fill(delay_.begin(), delay_.end(), 0.0f);
        filterState_ = 0.0f;
        excitation_ = 0.0f;
        writePos_ = 0;
    }

private:
    std::vector<float> delay_;
    size_t maxDelaySamples_ = 0;
    size_t writePos_ = 0;
    float delaySamples_ = 100.0f;
    float loss_ = 0.999f;
    float filterState_ = 0.0f;
    float excitation_ = 0.0f;
    float sampleRate_ = 48000.0f;
};

} // namespace sfs
