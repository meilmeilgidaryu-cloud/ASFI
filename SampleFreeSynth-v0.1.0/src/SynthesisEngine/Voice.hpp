#pragma once

#include "Core/Types.hpp"
#include "Core/InstrumentProfile.hpp"
#include "Core/Simd.hpp"
#include "Core/SimdPack.hpp"
#include "DSP/ModalBank.hpp"
#include "DSP/DigitalWaveguide.hpp"
#include "DSP/Noise.hpp"
#include "DSP/Filter.hpp"
#include "DSP/ParallelFilterBank.hpp"
#include "SympatheticResonance.hpp"
#include "MechanicalNoise.hpp"
#include <cmath>

namespace sfs {

enum class VoiceState {
    Idle,
    Attack,
    Sustain,
    Release,
    Finished
};

class Voice {
public:
    void prepare(float sampleRate) {
        sampleRate_ = sampleRate;
        sampleRateCached_ = sampleRate;
        soa_.count = 0;
        modal_.prepare(sampleRate);
        waveguide_.prepare(sampleRate);
        mech_.prepare(sampleRate);
        noise_ = PinkNoise(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(this)));
        toneFilter_.setLowpass(8000.0f, 0.707f, sampleRate);
        residualFilter_.setHighShelf(3000.0f, 0.7f, -3.0f, sampleRate);
        residualBank_.setupResidualBands(sampleRate);
        dcBlock_.reset();
        brightness_ = 0.5f;
    }

    void noteOn(const NoteOnEvent& ev, const KeyProfile& key,
                const std::vector<ModalResonatorParams>& globalModes,
                float masterGain = 1.0f) {
        midiNote_ = ev.midiNote;
        velocity_ = clamp(ev.velocity, 0.0f, 1.0f);
        key_ = &key;
        masterGain_ = masterGain;

        // --- SIMD SoA resonator bank ---
        const size_t n = std::min(key.partials.size(), ResonatorSoA::kMax);
        soa_.count = 0;
        soa_.reset();

        const float f0 = key.fundamentalHz * centsToRatio(ev.detuneCents);
        size_t written = 0;
        for (size_t i = 0; i < n; ++i) {
            const auto& p = key.partials[i];
            float freq = f0 * p.frequencyRatio;
            if (freq >= sampleRate_ * 0.49f || freq < 20.0f) continue;
            float amp = p.amplitude * (0.55f + 0.45f * velocity_);
            float decay = p.decayRate * (1.0f + 0.25f * (1.0f - velocity_));
            soa_.setup(written, freq, decay, amp, sampleRate_);
            ++written;
        }
        soa_.count = written;
        // Pad to SIMD width (silent slots) — fewer loop tails in stepAll_
        padResonatorSoA(soa_.re, soa_.im, soa_.cosW, soa_.sinW, soa_.gain,
                        soa_.count, ResonatorSoA::kMax);
        // Keep logical count for mix accuracy; step can run over padded
        // region safely because gain=0. Optionally bump count to padded:
        {
            size_t padded = padToSimdWidth(soa_.count, 8);
            if (padded <= ResonatorSoA::kMax) soa_.count = padded;
        }

        modal_.setModes(globalModes.empty() ? key.bodyModes : globalModes);
        waveguide_.setFrequency(f0);
        waveguide_.setDecay(1.5f + 2.0f * (1.0f - velocity_));

        float force = std::pow(velocity_, key.hammer.velocityCurve);
        soa_.excite(force * 0.75f);
        modal_.excite(force * 0.2f);
        waveguide_.excite(force * 0.15f);

        mech_.triggerKeyOn(velocity_, key.keyOffNoiseGain * 2.0f);
        residualBank_.applyBandEnergy(key.residual.bandEnergy, sampleRate_);
        residualBank_.reset();

        // Keep tone filter on current brightness
        setBrightness(brightness_);

        age_ = 0.0f;
        state_ = VoiceState::Attack;
        gain_ = 0.0f;
    }

    void noteOff(float releaseVelocity = 0.5f) {
        if (state_ == VoiceState::Idle || state_ == VoiceState::Finished) return;
        state_ = VoiceState::Release;
        releaseVel_ = releaseVelocity;
        if (key_) mech_.triggerKeyOff(key_->keyOffNoiseGain);
    }

    void forceOff() {
        state_ = VoiceState::Finished;
        soa_.reset();
        modal_.reset();
        waveguide_.reset();
        mech_.reset();
        toneFilter_.reset();
        residualFilter_.reset();
        residualBank_.reset();
        dcBlock_.reset();
    }

    void setNoiseStats(const NoiseStatistics& hammer,
                       const NoiseStatistics& keyOff,
                       const NoiseStatistics& pedal) {
        mech_.setHammerStats(hammer);
        mech_.setKeyOffStats(keyOff);
        mech_.setPedalStats(pedal);
    }

    void setBrightness(float b) noexcept {
        brightness_ = clamp(b, 0.0f, 1.0f);
        float cutoff = 1000.0f * std::pow(18.0f, brightness_);
        toneFilter_.setLowpass(cutoff, 0.707f, sampleRateCached_);
    }

    bool isActive() const noexcept {
        return state_ != VoiceState::Idle && state_ != VoiceState::Finished;
    }
    bool isFinished() const noexcept { return state_ == VoiceState::Finished; }
    int  midiNote() const noexcept { return midiNote_; }
    float currentEnergy() const noexcept { return gain_ * velocity_; }

    void process(float& left, float& right) noexcept {
        if (!isActive()) {
            left = right = 0.0f;
            return;
        }
        float sample = renderOne_();
        left  = sample * 0.72f;
        right = sample * 0.68f;
    }

    // Block path: partial bank fills contiguous buffer (cache-friendly SoA+AVX2),
    // then per-sample modal/waveguide/filters/envelope (IIR sequential).
    void processBlock(float* left, float* right, size_t nFrames) noexcept {
        if (!isActive() || nFrames == 0) {
            for (size_t i = 0; i < nFrames; ++i) left[i] = right[i] = 0.0f;
            return;
        }
        if (nFrames > kVoiceBlockMax) nFrames = kVoiceBlockMax;
        soa_.processBlock(partialBuf_, nFrames);

        const float dt = 1.0f / sampleRate_;
        const float residualScale = (key_ && key_->residual.energy > 0.0f)
            ? key_->residual.energy * velocity_ * 0.12f : 0.0f;
        const float atk = key_ ? key_->attackTime : 0.005f;
        const float rel = key_ ? key_->releaseTime : 0.1f;
        const float atkCoeff = dt / std::max(atk, 0.0005f);
        const float relCoeff = std::exp(-dt / std::max(rel, 0.01f));
        const float outGain = masterGain_ * velocity_;

        for (size_t f = 0; f < nFrames; ++f) {
            float sample = partialBuf_[f];
            sample += modal_.process() * 0.35f;
            sample += waveguide_.process() * 0.25f;
            if (residualScale > 0.0f)
                sample += noise_.process() * residualScale;
            sample += mech_.process();
            if (useParallelResidual_) {
                // Parallel band EQ on residual path: dry + shaped
                float shaped = residualBank_.processSum(sample);
                sample = sample * 0.7f + shaped * 0.3f;
            } else {
                sample = residualFilter_.process(sample);
            }
            sample = toneFilter_.process(sample);
            sample = dcBlock_.process(sample);

            age_ += dt;
            if (state_ == VoiceState::Attack) {
                gain_ += (1.0f - gain_) * atkCoeff;
                if (gain_ > 0.995f) {
                    gain_ = 1.0f;
                    state_ = VoiceState::Sustain;
                }
            } else if (state_ == VoiceState::Release) {
                gain_ *= relCoeff;
                if (gain_ < 0.00008f) {
                    state_ = VoiceState::Finished;
                    soa_.reset();
                    modal_.reset();
                    waveguide_.reset();
                    for (size_t k = f; k < nFrames; ++k)
                        left[k] = right[k] = 0.0f;
                    return;
                }
            }
            sample *= gain_ * outGain;
            left[f]  = sample * 0.72f;
            right[f] = sample * 0.68f;
        }
    }

private:
    ResonatorSoA soa_;          // SIMD SoA partial bank
    ModalBank modal_;
    DigitalWaveguide waveguide_;
    MechanicalNoise mech_;
    PinkNoise noise_{};
    BiquadFilter toneFilter_;
    BiquadFilter residualFilter_;
    ParallelBiquadBank residualBank_;
    bool useParallelResidual_ = true;
    DCBlocker dcBlock_;
    const KeyProfile* key_ = nullptr;

    float sampleRate_ = 48000.0f;
    float sampleRateCached_ = 48000.0f;
    int   midiNote_ = 60;
    float velocity_ = 0.8f;
    float masterGain_ = 1.0f;
    float gain_ = 0.0f;
    float age_ = 0.0f;
    float releaseVel_ = 0.5f;
    float brightness_ = 0.5f;
    VoiceState state_ = VoiceState::Idle;
};

} // namespace sfs
