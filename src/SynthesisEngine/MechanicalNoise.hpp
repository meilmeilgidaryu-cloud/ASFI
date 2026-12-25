#pragma once

#include "Core/Types.hpp"
#include "DSP/Noise.hpp"
#include "Core/Math.hpp"

namespace sfs {

class MechanicalNoise {
public:
    void prepare(float sampleRate) {
        sampleRate_ = sampleRate;
        noise_ = PinkNoise(0xC0FFEEu);
    }

    void setHammerGainScale(float gain) noexcept {
        hammerGainScale_ = clamp(gain, 0.0f, 3.0f);
    }

    void setHammerStats(const NoiseStatistics& ns) {
        hammerEnergy_ = std::max(ns.energy, 0.0f);
        hammerDecay_ = ns.decayRate > 0.1f ? ns.decayRate : 40.0f;
    }
    void setKeyOffStats(const NoiseStatistics& ns) {
        keyOffEnergy_ = std::max(ns.energy, 0.0f);
        keyOffDecayRate_ = ns.decayRate > 0.1f ? ns.decayRate : 25.0f;
    }
    void setPedalStats(const NoiseStatistics& ns) {
        pedalEnergy_ = std::max(ns.energy, 0.0f);
        pedalDecayRate_ = ns.decayRate > 0.1f ? ns.decayRate : 15.0f;
    }

    void triggerKeyOn(float velocity, float gain) {
        float e = (hammerEnergy_ > 1e-6f) ? hammerEnergy_ : 0.15f;
        keyOnEnv_ = gain * velocity * e * 1.2f;
        keyOnDecay_ = decayFactor(hammerDecay_ + 30.0f * velocity, sampleRate_);
    }

    void triggerKeyOff(float gain) {
        float e = (keyOffEnergy_ > 1e-6f) ? keyOffEnergy_ : 0.08f;
        keyOffEnv_ = gain * e;
        keyOffDecay_ = decayFactor(keyOffDecayRate_, sampleRate_);
    }

    void triggerPedal(float amount) {
        float e = (pedalEnergy_ > 1e-6f) ? pedalEnergy_ : 0.05f;
        pedalEnv_ = amount * e;
        pedalDecay_ = decayFactor(pedalDecayRate_, sampleRate_);
    }

    float process() noexcept {
        float out = 0.0f;
        if (keyOnEnv_ > 1e-5f) {
            out += noise_.process() * keyOnEnv_ * hammerGainScale_;
            keyOnEnv_ *= keyOnDecay_;
        }
        if (keyOffEnv_ > 1e-5f) {
            out += noise_.process() * keyOffEnv_ * 0.7f;
            keyOffEnv_ *= keyOffDecay_;
        }
        if (pedalEnv_ > 1e-5f) {
            out += noise_.process() * pedalEnv_;
            pedalEnv_ *= pedalDecay_;
        }
        return out;
    }

    void reset() noexcept {
        keyOnEnv_ = keyOffEnv_ = pedalEnv_ = 0.0f;
    }

private:
    PinkNoise noise_;
    float sampleRate_ = 48000.0f;
    float keyOnEnv_ = 0.0f, keyOnDecay_ = 0.99f;
    float keyOffEnv_ = 0.0f, keyOffDecay_ = 0.99f;
    float pedalEnv_ = 0.0f, pedalDecay_ = 0.99f;
    float hammerEnergy_ = 0.0f, hammerDecay_ = 40.0f;
    float keyOffEnergy_ = 0.0f, keyOffDecayRate_ = 25.0f;
    float pedalEnergy_ = 0.0f, pedalDecayRate_ = 15.0f;
    float hammerGainScale_ = 1.0f;
};

} // namespace sfs
