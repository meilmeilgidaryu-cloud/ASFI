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
        pcmSample_ = nullptr;
        pcmCursor_ = 0.0;
        pcmBaseStep_ = 1.0;
        pcmStep_ = 1.0;
        pcmFadeInRemaining_ = 0;
        sampleInterval_ = 1.0f / std::max(sampleRate_, 1.0f);
        pitchBendRatio_ = 1.0f;
        baseFundamentalHz_ = 440.0f;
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
        updateStereoPan_();
        key_ = &key;
        updateEnvelopeCoefficients_();
        masterGain_ = masterGain;
        baseFundamentalHz_ = key.fundamentalHz * centsToRatio(ev.detuneCents);

        // A measured source Take is the authoritative sound, not a hint for
        // another bank of synthetic resonators. Play its original PCM waveform
        // directly; the old oscillator/modal/noise stack is used only when no
        // source recording was attached to this Take.
        pcmSample_ = key.runtimePcmAudio && key.runtimePcmAudio->valid()
            ? key.runtimePcmAudio : nullptr;
        if (pcmSample_) {
            const double sourceRateRatio =
                static_cast<double>(pcmSample_->sampleRate) /
                static_cast<double>(std::max(sampleRate_, 1.0f));
            const double transposition = std::isfinite(key.samplePitchRatio)
                ? std::clamp(static_cast<double>(key.samplePitchRatio),
                             0.25, 4.0) : 1.0;
            pcmBaseStep_ = sourceRateRatio * transposition *
                static_cast<double>(centsToRatio(ev.detuneCents));
            pcmStep_ = pcmBaseStep_ * pitchBendRatio_;
            pcmCursor_ = 0.0;
            pcmFadeInRemaining_ = 32;
            soa_.reset();
            modal_.reset();
            waveguide_.reset();
            mech_.reset();
            residualBank_.reset();
            dcBlock_.reset();
            age_ = 0.0f;
            gain_ = 1.0f;
            state_ = VoiceState::Sustain;
            return;
        }
        pcmCursor_ = 0.0;
        pcmFadeInRemaining_ = 0;

        // --- SIMD SoA resonator bank ---
        const size_t n = std::min(key.partials.size(), ResonatorSoA::kMax);
        soa_.count = 0;
        soa_.reset();

        const float f0 = baseFundamentalHz_ * pitchBendRatio_;
        const float force = key.hasMeasuredVelocityTake
            ? 1.0f
            : std::pow(velocity_, key.hammer.velocityCurve);
        size_t written = 0;
        for (size_t i = 0; i < n; ++i) {
            const auto& p = key.partials[i];
            const float baseFrequency = baseFundamentalHz_ * p.frequencyRatio;
            const float frequency = baseFrequency * pitchBendRatio_;
            if (frequency >= sampleRate_ * 0.49f || frequency < 20.0f) continue;
            const float amp = p.amplitude *
                (key.hasMeasuredVelocityTake
                    ? 1.0f : (0.55f + 0.45f * velocity_));
            const float decay = p.decayRate * (1.0f + 0.25f * (1.0f - velocity_));
            // Store the unbent frequency; pitch bend can then retune each lane
            // without resetting its resonator state.
            soa_.setup(written, baseFrequency, decay, amp, sampleRate_);
            soa_.excite(written, force * 0.75f, p.phase);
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
        soa_.setFrequencyRatio(pitchBendRatio_);

        modal_.setModes(globalModes.empty() ? key.bodyModes : globalModes);
        // A measured Take already contains the recorded string harmonics and
        // their measured decay. Adding the generic Karplus-Strong loop on top
        // duplicates the fundamental with an unrelated phase/decay and creates
        // metallic beating. Reserve this synthetic fallback for keys without
        // a measured velocity Take.
        waveguide_.reset();
        if (!key.hasMeasuredVelocityTake) {
            waveguide_.setFrequency(f0);
            waveguide_.setDecay(1.5f + 2.0f * (1.0f - velocity_));
        }

        modal_.excite(force * 0.2f);
        if (!key.hasMeasuredVelocityTake)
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
        updateEnvelopeCoefficients_();
        if (key_) mech_.triggerKeyOff(key_->keyOffNoiseGain);
    }

    void forceOff() {
        state_ = VoiceState::Finished;
        pcmSample_ = nullptr;
        pcmCursor_ = 0.0;
        pcmBaseStep_ = 1.0;
        pcmStep_ = 1.0;
        pcmFadeInRemaining_ = 0;
        soa_.reset();
        modal_.reset();
        waveguide_.reset();
        mech_.reset();
        toneFilter_.reset();
        residualFilter_.reset();
        residualBank_.reset();
        dcBlock_.reset();
    }

    // VoiceManager calls this after changing the per-voice key envelope
    // times while the note is still active.
    void refreshEnvelopeCoefficients() noexcept {
        updateEnvelopeCoefficients_();
    }

    void setNoiseStats(const NoiseStatistics& hammer,
                       const NoiseStatistics& keyOff,
                       const NoiseStatistics& pedal) {
        mech_.setHammerStats(hammer);
        mech_.setKeyOffStats(keyOff);
        mech_.setPedalStats(pedal);
    }

    void setPitchBend(float semitones) noexcept {
        pitchBendRatio_ = centsToRatio(clamp(semitones, -2.0f, 2.0f) * 100.0f);
        if (!isActive()) return;

        if (pcmSample_) {
            pcmStep_ = pcmBaseStep_ * pitchBendRatio_;
            return;
        }
        soa_.setFrequencyRatio(pitchBendRatio_);
        waveguide_.setFrequency(baseFundamentalHz_ * pitchBendRatio_);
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
        renderOneStereo_(left, right);
    }

    // The current DSP blocks are stateful IIR/resonator processors, so each
    // output frame is advanced in order. Keeping one shared sample renderer
    // guarantees identical envelope and filter behaviour for scalar and block calls.
    void processBlock(float* left, float* right, size_t nFrames) noexcept {
        if (!left || !right) return;
        for (size_t frame = 0; frame < nFrames; ++frame)
            renderOneStereo_(left[frame], right[frame]);
    }

    void setMasterGain(float gain) noexcept {
        masterGain_ = clamp(gain, 0.0f, 4.0f);
    }

    void setResonanceScale(float scale) noexcept {
        resonanceScale_ = clamp(scale, 0.0f, 3.0f);
    }

    void setHammerNoiseGain(float gain) noexcept {
        mech_.setHammerGainScale(gain);
    }

    void setMechanicalNoiseGain(float gain) noexcept {
        mechanicalNoiseGain_ = clamp(gain, 0.0f, 3.0f);
    }

    void setStereoWidth(float width) noexcept {
        stereoWidth_ = clamp(width, 0.0f, 1.0f);
        updateStereoPan_();
    }

    void setUseParallelResidual(bool enabled) noexcept {
        useParallelResidual_ = enabled;
    }

private:
    void updateStereoPan_() noexcept {
        // Piano perspective: low keys sit left, high keys right. Width=0 is
        // mono-centred; width=1 spans the keyboard with equal-power panning.
        const float normalized = clamp(
            (static_cast<float>(midiNote_) - 64.0f) / 44.0f, -1.0f, 1.0f);
        const float pan = normalized * stereoWidth_;
        const float angle = (pan + 1.0f) * (kPi * 0.25f);
        panLeftGain_ = std::cos(angle);
        panRightGain_ = std::sin(angle);
    }

    void updateEnvelopeCoefficients_() noexcept {
        const float attack = key_ ? key_->attackTime : 0.005f;
        const float release = key_ ? key_->releaseTime : 0.1f;
        attackCoeff_ = sampleInterval_ / std::max(attack, 0.0005f);
        releaseCoeff_ = std::exp(-sampleInterval_ / std::max(release, 0.01f));
    }

    void renderOneStereo_(float& left, float& right) noexcept {
        if (pcmSample_) {
            renderPcmOne_(left, right);
            return;
        }
        const float sample = renderOne_();
        left = sample * panLeftGain_;
        right = sample * panRightGain_;
    }

    static float readPcmChannel_(const PcmAudio& audio, double position,
                                 size_t channel) noexcept {
        const size_t frames = audio.frameCount();
        if (frames < 4 || !std::isfinite(position))
            return 0.0f;
        const double bounded = std::clamp(
            position, 0.0, static_cast<double>(frames - 1));
        const size_t index = static_cast<size_t>(bounded);
        const float t = static_cast<float>(bounded - index);
        const size_t ch = std::min<size_t>(channel, audio.channels - 1);
        const auto at = [&](int64_t frame) noexcept {
            const int64_t safeFrame = std::clamp<int64_t>(
                frame, 0, static_cast<int64_t>(frames - 1));
            const size_t sampleIndex =
                static_cast<size_t>(safeFrame) * audio.channels + ch;
            const float sample = audio.interleaved[sampleIndex];
            return std::isfinite(sample) ? sample : 0.0f;
        };
        const float y0 = at(static_cast<int64_t>(index) - 1);
        const float y1 = at(static_cast<int64_t>(index));
        const float y2 = at(static_cast<int64_t>(index) + 1);
        const float y3 = at(static_cast<int64_t>(index) + 2);

        // Four-point Catmull-Rom interpolation keeps pitch-shifted source
        // recordings smoother than linear interpolation with little CPU cost.
        const float a = -0.5f * y0 + 1.5f * y1 - 1.5f * y2 + 0.5f * y3;
        const float b = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
        const float c = -0.5f * y0 + 0.5f * y2;
        return ((a * t + b) * t + c) * t + y1;
    }

    void renderPcmOne_(float& left, float& right) noexcept {
        left = 0.0f;
        right = 0.0f;
        if (!pcmSample_ || !isActive())
            return;

        const size_t frames = pcmSample_->frameCount();
        if (frames < 4 || pcmCursor_ >= static_cast<double>(frames - 1)) {
            forceOff();
            return;
        }

        if (state_ == VoiceState::Release) {
            gain_ *= releaseCoeff_;
            if (gain_ < 0.00008f) {
                forceOff();
                return;
            }
        }

        float envelope = gain_ * masterGain_;
        if (pcmFadeInRemaining_ > 0) {
            constexpr float fadeLength = 32.0f;
            envelope *= (fadeLength -
                static_cast<float>(pcmFadeInRemaining_)) / fadeLength;
            --pcmFadeInRemaining_;
        }

        if (pcmSample_->channels == 2) {
            const float sourceLeft = readPcmChannel_(
                *pcmSample_, pcmCursor_, 0);
            const float sourceRight = readPcmChannel_(
                *pcmSample_, pcmCursor_, 1);
            const float mid = 0.5f * (sourceLeft + sourceRight);
            const float side = 0.5f * (sourceLeft - sourceRight) *
                               stereoWidth_;
            left = (mid + side) * envelope;
            right = (mid - side) * envelope;
        } else {
            const float mono = readPcmChannel_(
                *pcmSample_, pcmCursor_, 0) * envelope;
            left = mono * panLeftGain_;
            right = mono * panRightGain_;
        }

        pcmCursor_ += pcmStep_;
    }

    float renderOne_() noexcept {
        if (!isActive()) return 0.0f;
        const float residualScale = (key_ && key_->residual.energy > 0.0f)
            ? key_->residual.energy * velocity_ * 0.12f : 0.0f;

        float sample = soa_.process();
        sample += modal_.process() * (0.35f * resonanceScale_);
        sample += waveguide_.process() * (0.25f * resonanceScale_);
        if (residualScale > 0.0f)
            sample += noise_.process() * residualScale;
        sample += mech_.process() * mechanicalNoiseGain_;

        if (useParallelResidual_) {
            const float shaped = residualBank_.processSum(sample);
            sample = sample * 0.7f + shaped * 0.3f;
        } else {
            sample = residualFilter_.process(sample);
        }
        sample = toneFilter_.process(sample);
        sample = dcBlock_.process(sample);

        age_ += sampleInterval_;
        if (state_ == VoiceState::Attack) {
            gain_ += (1.0f - gain_) * attackCoeff_;
            if (gain_ > 0.995f) {
                gain_ = 1.0f;
                state_ = VoiceState::Sustain;
            }
        } else if (state_ == VoiceState::Release) {
            gain_ *= releaseCoeff_;
            if (gain_ < 0.00008f) {
                forceOff();
                return 0.0f;
            }
        }

        // The measured multi-stage envelope captures the instrument's
        // broad-band decay over the full recording. The resonator lanes add
        // the per-partial damping; applying both layers avoids the static,
        // indefinitely uniform harmonic spectrum of the first renderer.
        const float measuredDecay = key_
            ? clamp(key_->decay.evaluate(age_), 0.0f, 1.0f)
            : 1.0f;
        const float velocityGain = key_ && key_->hasMeasuredVelocityTake
            ? 1.0f : velocity_;
        return sample * measuredDecay * gain_ * masterGain_ * velocityGain;
    }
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
    const PcmAudio* pcmSample_ = nullptr;
    double pcmCursor_ = 0.0;
    double pcmBaseStep_ = 1.0;
    double pcmStep_ = 1.0;
    uint32_t pcmFadeInRemaining_ = 0;

    float sampleRate_ = 48000.0f;
    float sampleRateCached_ = 48000.0f;
    float sampleInterval_ = 1.0f / 48000.0f;
    float attackCoeff_ = 1.0f / (48000.0f * 0.005f);
    float releaseCoeff_ = 0.9997917f;
    float baseFundamentalHz_ = 440.0f;
    float pitchBendRatio_ = 1.0f;
    int   midiNote_ = 60;
    float velocity_ = 0.8f;
    float masterGain_ = 1.0f;
    float gain_ = 0.0f;
    float age_ = 0.0f;
    float releaseVel_ = 0.5f;
    float brightness_ = 0.5f;
    float resonanceScale_ = 1.0f;
    float mechanicalNoiseGain_ = 1.0f;
    float stereoWidth_ = 0.75f;
    float panLeftGain_ = 0.72f;
    float panRightGain_ = 0.68f;
    VoiceState state_ = VoiceState::Idle;
};

} // namespace sfs
