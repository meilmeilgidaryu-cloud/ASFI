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
        readPos_ = 0;
        filterState_ = 0.0f;
    }

    void setFrequency(float hz) noexcept {
        float period = sampleRate_ / std::max(hz, 20.0f);
        delaySamples_ = period;
        // Fractional delay via linear interpolation later
    }

    void setDecay(float decayPerSecond) noexcept {
        // Simple one-pole loss filter coefficient
        loss_ = decayFactor(decayPerSecond * 0.5f, sampleRate_);
    }

    void excite(float impulse) noexcept {
        // Inject into delay line
        size_t pos = writePos_ % delay_.size();
        delay_[pos] += impulse;
    }

    float process() noexcept {
        if (delay_.empty()) return 0.0f;

        // Read with simple linear interpolation
        float read = readPos_;
        size_t i0 = static_cast<size_t>(read) % delay_.size();
        size_t i1 = (i0 + 1) % delay_.size();
        float frac = read - std::floor(read);
        float y = delay_[i0] * (1.0f - frac) + delay_[i1] * frac;

        // Simple averaging filter (lowpass) + loss
        float filtered = 0.5f * (y + filterState_);
        filterState_ = y;
        filtered *= loss_;

        // Write back
        delay_[writePos_ % delay_.size()] = filtered;
        writePos_ = (writePos_ + 1) % delay_.size();

        // Advance read pointer
        readPos_ += 1.0f;
        if (readPos_ >= static_cast<float>(delay_.size())) {
            readPos_ -= static_cast<float>(delay_.size());
        }

        return filtered;
    }

    void reset() noexcept {
        std::fill(delay_.begin(), delay_.end(), 0.0f);
        filterState_ = 0.0f;
        writePos_ = 0;
        readPos_ = 0.0f;
    }

private:
    std::vector<float> delay_;
    size_t maxDelaySamples_ = 0;
    size_t writePos_ = 0;
    float readPos_ = 0.0f;
    float delaySamples_ = 100.0f;
    float loss_ = 0.999f;
    float filterState_ = 0.0f;
    float sampleRate_ = 48000.0f;
};

} // namespace sfs
