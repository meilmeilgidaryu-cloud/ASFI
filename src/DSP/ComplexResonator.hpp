#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"
#include "Oscillator.hpp"

namespace sfs {

// Stable complex resonator (one-pole complex filter / recursive oscillator with decay)
class ComplexResonator {
public:
    void setup(float frequencyHz, float decayRate, float sampleRate) noexcept {
        const float w = kTwoPi * frequencyHz / sampleRate;
        const float r = decayFactor(decayRate, sampleRate);
        cosW_ = r * std::cos(w);
        sinW_ = r * std::sin(w);
        re_ = 0.0f;
        im_ = 0.0f;
    }

    void setGain(float g) noexcept { gain_ = g; }

    void excite(float impulse) noexcept {
        re_ += impulse;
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
    float re_ = 0.0f;
    float im_ = 0.0f;
    float cosW_ = 0.0f;
    float sinW_ = 0.0f;
    float gain_ = 1.0f;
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
