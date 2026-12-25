#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"

namespace sfs {

// High-quality complex phasor oscillator (stable, no drift)
class ComplexOscillator {
public:
    void reset() noexcept {
        re_ = 1.0f;
        im_ = 0.0f;
    }

    void setFrequency(float hz, float sampleRate) noexcept {
        const float w = kTwoPi * hz / sampleRate;
        cosW_ = std::cos(w);
        sinW_ = std::sin(w);
    }

    // Advance one sample, return real part (cosine phase)
    float process() noexcept {
        const float newRe = re_ * cosW_ - im_ * sinW_;
        const float newIm = re_ * sinW_ + im_ * cosW_;
        re_ = newRe;
        im_ = newIm;
        // Renormalize occasionally to fight floating-point drift
        if (++normCounter_ >= 512) {
            const float mag2 = re_ * re_ + im_ * im_;
            if (mag2 > 0.0f) {
                const float inv = 1.0f / std::sqrt(mag2);
                re_ *= inv;
                im_ *= inv;
            }
            normCounter_ = 0;
        }
        return re_;
    }

    float processSine() noexcept {
        process();
        return im_;
    }

    void setPhase(float radians) noexcept {
        re_ = std::cos(radians);
        im_ = std::sin(radians);
    }

private:
    float re_ = 1.0f;
    float im_ = 0.0f;
    float cosW_ = 1.0f;
    float sinW_ = 0.0f;
    int   normCounter_ = 0;
};

// Simple band-limited impulse train for excitation (very basic)
class ImpulseTrain {
public:
    void setFrequency(float hz, float sampleRate) noexcept {
        phaseInc_ = hz / sampleRate;
    }

    float process() noexcept {
        phase_ += phaseInc_;
        if (phase_ >= 1.0f) {
            phase_ -= 1.0f;
            return 1.0f;
        }
        return 0.0f;
    }

    void reset() noexcept { phase_ = 0.0f; }

private:
    float phase_ = 0.0f;
    float phaseInc_ = 0.0f;
};

} // namespace sfs
