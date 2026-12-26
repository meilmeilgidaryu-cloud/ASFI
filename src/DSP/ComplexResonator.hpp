#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"
#include "Oscillator.hpp"

namespace sfs {

// Stable complex resonator (one-pole complex filter / recursive oscillator with decay)
class ComplexResonator {
public:
    void setup(float frequencyHz, float decayRate, float sampleRate) noexcept {
        sampleRate_ = std::isfinite(sampleRate) && sampleRate > 1.0f
            ? std::clamp(sampleRate, 8000.0f, 384000.0f) : 48000.0f;
        frequencyHz_ = std::isfinite(frequencyHz)
            ? std::clamp(frequencyHz, 0.0f, sampleRate_ * 0.49f) : 440.0f;
        decayRate_ = sanitizeDecayRate_(decayRate);
        updateCoefficients_();
        re_ = 0.0f;
        im_ = 0.0f;
    }

    // Retune the pole radius without clearing the accumulated string energy.
    // Sustain-pedal/profile refreshes can therefore update measured damping
    // while an already-ringing sympathetic string remains phase-continuous.
    void setDecayRate(float decayRate) noexcept {
        if (!std::isfinite(decayRate))
            return;
        decayRate_ = sanitizeDecayRate_(decayRate);
        updateCoefficients_();
    }

    float decayRate() const noexcept { return decayRate_; }

    // Retune measured key frequency without clearing the current oscillator
    // state; profile updates can alter tuning while a sympathetic tail rings.
    void setFrequency(float frequencyHz) noexcept {
        if (!std::isfinite(frequencyHz))
            return;
        frequencyHz_ = std::clamp(
            frequencyHz, 0.0f, sampleRate_ * 0.49f);
        updateCoefficients_();
    }

    float frequencyHz() const noexcept { return frequencyHz_; }

    void setGain(float g) noexcept {
        gain_ = std::isfinite(g) ? g : 0.0f;
    }

    void excite(float impulse) noexcept {
        re_ += impulse;
    }

    // Preserve the measured source-partial phase when coupling energy into a
    // sympathetic string. This avoids resetting every target to phase zero.
    void excite(float impulse, float phaseRadians) noexcept {
        if (!std::isfinite(impulse) || !std::isfinite(phaseRadians))
            return;
        re_ += impulse * std::cos(phaseRadians);
        im_ += impulse * std::sin(phaseRadians);
    }

    float process() noexcept {
        const float newRe = re_ * cosW_ - im_ * sinW_;
        const float newIm = re_ * sinW_ + im_ * cosW_;
        re_ = flushDenormal(newRe);
        im_ = flushDenormal(newIm);
        return re_ * gain_;
    }

    void reset() noexcept {
        re_ = im_ = 0.0f;
    }

    float energy() const noexcept {
        return re_ * re_ + im_ * im_;
    }

private:
    static float sanitizeDecayRate_(float value) noexcept {
        return std::isfinite(value)
            ? std::clamp(value, 0.01f, 1000.0f) : 4.0f;
    }

    void updateCoefficients_() noexcept {
        const float w = kTwoPi * frequencyHz_ / sampleRate_;
        const float radius = decayFactor(decayRate_, sampleRate_);
        cosW_ = radius * std::cos(w);
        sinW_ = radius * std::sin(w);
    }

    float re_ = 0.0f;
    float im_ = 0.0f;
    float cosW_ = 0.0f;
    float sinW_ = 0.0f;
    float gain_ = 1.0f;
    float frequencyHz_ = 440.0f;
    float decayRate_ = 4.0f;
    float sampleRate_ = 48000.0f;
};

// Bank of complex resonators for harmonic + inharmonic partials
class ResonatorBank {
public:
    static constexpr size_t kMaxResonators = kMaxPartialsPerVoice;

    void prepare(size_t num, float sampleRate) {
        num_ = std::min(num, kMaxResonators);
        sampleRate_ = sampleRate;
        for (size_t i = 0; i < num_; ++i) {
            resonators_[i].reset();
        }
    }

    void setPartial(size_t index, float freqHz, float decayRate, float gain) noexcept {
        if (index >= num_) return;
        resonators_[index].setup(freqHz, decayRate, sampleRate_);
        resonators_[index].setGain(gain);
    }

    void exciteAll(float impulse) noexcept {
        for (size_t i = 0; i < num_; ++i) {
            resonators_[i].excite(impulse);
        }
    }

    void excite(size_t index, float impulse) noexcept {
        if (index < num_) resonators_[index].excite(impulse);
    }

    float process() noexcept {
        float sum = 0.0f;
        for (size_t i = 0; i < num_; ++i) {
            sum += resonators_[i].process();
        }
        return sum;
    }

    void processBlock(float* out, size_t nFrames) noexcept {
        for (size_t f = 0; f < nFrames; ++f) {
            out[f] = process();
        }
    }

    void reset() noexcept {
        for (size_t i = 0; i < num_; ++i) resonators_[i].reset();
    }

    size_t size() const noexcept { return num_; }

private:
    std::array<ComplexResonator, kMaxResonators> resonators_{};
    size_t num_ = 0;
    float sampleRate_ = 48000.0f;
};

} // namespace sfs
