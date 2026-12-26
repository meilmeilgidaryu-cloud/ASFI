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
#include "StringExcitation.hpp"
#include "SympatheticResonance.hpp"
#include "MechanicalNoise.hpp"
#include <cmath>
#include <memory>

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
        sampleInterval_ = 1.0f / std::max(sampleRate_, 1.0f);
        pitchBendRatio_ = 1.0f;
        baseFundamentalHz_ = 440.0f;
        soa_.count = 0;
        modal_.prepare(sampleRate);
        waveguide_.prepare(sampleRate);
        mech_.prepare(sampleRate,
            static_cast<uint64_t>(reinterpret_cast<uintptr_t>(this)) ^
                0xA0761D6478BD642FULL);
        noise_ = PinkNoise(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(this)));
        toneFilter_.setLowpass(8000.0f, 0.707f, sampleRate);
        residualFilter_.setHighShelf(3000.0f, 0.7f, -3.0f, sampleRate);
        residualBank_.setupResidualBands(sampleRate);
        if (!transientState_)
            transientState_ = std::make_unique<TransientState>();
        transientState_->toneFilter.setLowpass(8000.0f, 0.707f, sampleRate);
        transientState_->toneFilter.reset();
        transientState_->dcBlock.reset();
        dcBlock_.reset();
        brightness_ = 0.5f;
    }

    void noteOn(const NoteOnEvent& ev, const KeyProfile& key,
                const std::vector<ModalResonatorParams>& globalModes,
                float masterGain = 1.0f) {
        midiNote_ = std::clamp(ev.midiNote, kMidiNoteMin, kMidiNoteMax);
        velocity_ = std::isfinite(ev.velocity)
            ? clamp(ev.velocity, 0.0f, 1.0f) : 0.8f;
        updateStereoPan_();
        key_ = &key;
        updateEnvelopeCoefficients_();
        const float onsetDelayMs = std::isfinite(key.onsetDelayMs)
            ? clamp(key.onsetDelayMs, 0.0f, 250.0f) : 0.0f;
        const double onsetDelayFrames =
            static_cast<double>(onsetDelayMs) * 0.001 *
            static_cast<double>(std::max(sampleRate_, 1.0f));
        onsetDelayFramesRemaining_ = static_cast<size_t>(
            std::ceil(onsetDelayFrames));
        pendingKeyOnTrigger_ = onsetDelayFramesRemaining_ > 0;
        if (!pendingKeyOnTrigger_) {
            // Preserve immediate key-on behavior for ordinary samples.
            mech_.triggerKeyOn(velocity_);
        }
        masterGain_ = std::isfinite(masterGain)
            ? clamp(masterGain, 0.0f, 4.0f) : 0.0f;
        const float expectedFundamental = midiNoteToHz(midiNote_);
        const float measuredFundamental =
            std::isfinite(key.fundamentalHz) &&
            key.fundamentalHz >= expectedFundamental * 0.25f &&
            key.fundamentalHz <= expectedFundamental * 4.0f
                ? key.fundamentalHz : expectedFundamental;
        const float detuneCents = std::isfinite(ev.detuneCents)
            ? clamp(ev.detuneCents, -2400.0f, 2400.0f) : 0.0f;
        baseFundamentalHz_ = clamp(
            measuredFundamental * centsToRatio(detuneCents),
            20.0f, std::max(20.0f, sampleRate_ * 0.40f));

        // --- SIMD SoA resonator bank ---
        const size_t n = std::min(key.partials.size(), kMaxPartialsPerVoice);
        soa_.count = 0;
        soa_.reset();
        partialBaseGain_.fill(0.0f);
        partialIndex_.fill(0);
        partialEnvelopeUpdateCountdown_ = 0;

        const float f0 = baseFundamentalHz_ * pitchBendRatio_;
        const float velocityCurve =
            std::isfinite(key.hammer.velocityCurve)
                ? clamp(key.hammer.velocityCurve, 0.1f, 4.0f) : 1.0f;
        const float force = key.hasMeasuredVelocityTake
            ? 1.0f
            : clamp(std::pow(velocity_, velocityCurve), 0.0f, 1.0f);
        // A partial is expanded into individual strings only when its
        // measured complex phasors passed the decomposition confidence gate.
        // Otherwise preserve the measured composite frequency/amplitude/phase.
        const size_t partialsPerString =
            std::min(n, kMaxPartialsPerVoice);
        size_t written = 0;
        for (size_t i = 0; i < partialsPerString; ++i) {
            const auto& p = key.partials[i];
            if (!std::isfinite(p.frequencyRatio) ||
                p.frequencyRatio < 0.5f || p.frequencyRatio > 48.0f ||
                !std::isfinite(p.amplitude) || p.amplitude <= 0.0f ||
                !std::isfinite(p.decayRate) || p.decayRate < 0.0f ||
                !std::isfinite(p.phase) ||
                !std::isfinite(p.confidence) || p.confidence < 0.02f)
                continue;

            const auto* phasors =
                StringExcitationModel::resolvePartialPhasors(key, i);
            const size_t laneCount = phasors
                ? static_cast<size_t>(phasors->stringCount) : 1u;
            for (size_t stringIndex = 0;
                 stringIndex < laneCount && written < ResonatorSoA::kMax;
                 ++stringIndex) {
                const float stringFrequencyRatio = phasors
                    ? phasors->frequencyRatios[stringIndex] : 1.0f;
                const float amplitudeWeight = phasors
                    ? phasors->amplitudeWeights[stringIndex] : 1.0f;
                const float phase = phasors
                    ? phasors->phaseRadians[stringIndex] : p.phase;
                const float baseFrequency = baseFundamentalHz_ *
                    p.frequencyRatio * stringFrequencyRatio;
                const float frequency = baseFrequency * pitchBendRatio_;
                if (!std::isfinite(frequency) ||
                    frequency >= sampleRate_ * 0.45f || frequency < 20.0f)
                    continue;

                const float amplitude =
                    clamp(p.amplitude, 0.0f, 16.0f) * amplitudeWeight;
                const float amp = amplitude *
                    (key.hasMeasuredVelocityTake
                        ? 1.0f : (0.55f + 0.45f * velocity_));
                const float safeDecay = clamp(p.decayRate, 0.05f, 120.0f);
                const float decay =
                    safeDecay * (1.0f + 0.25f * (1.0f - velocity_));
                soa_.setup(written, baseFrequency, decay, amp, sampleRate_);
                partialBaseGain_[written] = amp;
                partialIndex_[written] = static_cast<uint8_t>(i);
                soa_.exciteAtOutputPhase(
                    written, force * 0.75f, phase, frequency);
                ++written;
            }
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

        modal_.setModes(globalModes, key.bodyModes);
        // The measured partial bank is already the string model, regardless
        // of whether the current velocity selected a dedicated Take or the
        // key's static measured profile. Adding a second Karplus-Strong string
        // on top creates a second, phase-unrelated fundamental and metallic
        // beating. Use the waveguide only when no valid tonal partial survived
        // validation; sparse but non-empty measurements remain authoritative.
        waveguide_.reset();
        waveguideEnabled_ = (written == 0);
        if (waveguideEnabled_) {
            waveguide_.setFrequency(f0);
            waveguide_.setDecay(1.5f + 2.0f * (1.0f - velocity_));
        }

        modal_.excite(force * 0.08f);
        if (waveguideEnabled_)
            waveguide_.excite(force * 0.15f);

        // Defer the hammer/mechanical trigger until the measured sample onset.
        // Modal and resonator states are already initialized but are not advanced
        // while onsetDelayFramesRemaining_ is non-zero.
        std::array<float, 8> safeBandEnergy{};
        for (size_t band = 0; band < safeBandEnergy.size(); ++band) {
            const float value = key.residual.bandEnergy[band];
            safeBandEnergy[band] = std::isfinite(value)
                ? clamp(value, 0.0f, 1.0f) : 0.0f;
        }
        residualBank_.applyBandEnergy(safeBandEnergy, sampleRate_);
        residualBank_.reset();
        if (transientState_) {
            transientState_->toneFilter.reset();
            transientState_->dcBlock.reset();
        }
        prepareResidualEnvelope_(key.residual);
        if (!pendingKeyOnTrigger_)
            triggerResidualEnvelope_();

        // Keep tone filter on current brightness
        setBrightness(brightness_);

        age_ = 0.0f;
        state_ = VoiceState::Attack;
        // The measurement pipeline defines onset as the 10%-of-peak crossing.
        // A sample with no leading onset delay has already reached that point
        // at Note On; a delayed sample initializes here when its wait expires.
        gain_ = (key.hasMeasuredAttackTiming && pendingKeyOnTrigger_)
            ? 0.0f
            : (key.hasMeasuredAttackTiming ? 0.1f : 0.0f);
    }

    void noteOff(float releaseVelocity = 0.5f) {
        if (state_ == VoiceState::Idle || state_ == VoiceState::Finished) return;
        // A key released before the measured acoustic onset must not produce a
        // late phantom note after its MIDI Note Off has already arrived.
        if (pendingKeyOnTrigger_) {
            forceOff();
            return;
        }
        state_ = VoiceState::Release;
        releaseVel_ = releaseVelocity;
        updateEnvelopeCoefficients_();
        if (key_) mech_.triggerKeyOff(key_->keyOffNoiseGain);
    }

    void forceOff() {
        state_ = VoiceState::Finished;
        onsetDelayFramesRemaining_ = 0;
        pendingKeyOnTrigger_ = false;
        soa_.reset();
        modal_.reset();
        waveguide_.reset();
        waveguideEnabled_ = false;
        mech_.reset();
        resetResidualEnvelope_();
        toneFilter_.reset();
        residualFilter_.reset();
        residualBank_.reset();
        if (transientState_) {
            transientState_->toneFilter.reset();
            transientState_->dcBlock.reset();
        }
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
        pitchBendRatio_ = centsToRatio(
            (std::isfinite(semitones)
                ? clamp(semitones, -2.0f, 2.0f) : 0.0f) * 100.0f);
        if (!isActive()) return;

        soa_.setFrequencyRatio(pitchBendRatio_);
        if (waveguideEnabled_)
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
    float velocity() const noexcept { return velocity_; }
    float fundamentalHz() const noexcept {
        return baseFundamentalHz_ * pitchBendRatio_;
    }

    void process(float& left, float& right) noexcept {
        const float sample = renderOne_();
        left = sample * panLeftGain_;
        right = sample * panRightGain_;
    }

    // The current DSP blocks are stateful IIR/resonator processors, so each
    // output frame is advanced in order. Keeping one shared sample renderer
    // guarantees identical envelope and filter behaviour for scalar and block calls.
    void processBlock(float* left, float* right, size_t nFrames) noexcept {
        if (!left || !right) return;
        for (size_t frame = 0; frame < nFrames; ++frame) {
            const float sample = renderOne_();
            left[frame] = sample * panLeftGain_;
            right[frame] = sample * panRightGain_;
        }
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
    struct TransientState {
        BiquadFilter toneFilter;
        DCBlocker dcBlock;
        float amplitude = 0.0f;
        float attack = 0.0f;
        float decay = 1.0f;
        float attackCoefficient = 1.0f;
        float decayCoefficient = 0.99f;
        bool envelopeActive = false;
    };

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
        if (key_ && key_->hasMeasuredAttackTiming) {
            // Measured key attackTime is the 10%-to-90% rise interval.
            constexpr float kLogNine = 2.1972245773362196f;
            const float attackExponent =
                -kLogNine * sampleInterval_ / std::max(attack, 0.0005f);
            attackCoeff_ = clamp(-std::expm1(attackExponent), 0.0f, 1.0f);
        } else {
            // Procedural/default keys have no measured 10% onset crossing.
            // Preserve their original smooth 0%-to-90% attack behavior.
            constexpr float kLogTen = 2.302585092994046f;
            const float attackExponent =
                -kLogTen * sampleInterval_ / std::max(attack, 0.0005f);
            attackCoeff_ = clamp(-std::expm1(attackExponent), 0.0f, 1.0f);
        }
        releaseCoeff_ = std::exp(-sampleInterval_ / std::max(release, 0.01f));
    }

    void prepareResidualEnvelope_(const NoiseStatistics& stats) noexcept {
        if (!transientState_)
            return;
        auto& envelope = *transientState_;
        const float energy = std::isfinite(stats.energy)
            ? clamp(stats.energy, 0.0f, 0.35f) : 0.0f;
        envelope.amplitude = energy * velocity_ * 0.12f;

        const float attackMs = std::isfinite(stats.attackMs)
            ? clamp(stats.attackMs, 0.1f, 100.0f) : 5.0f;
        const float attackSeconds = attackMs * 0.001f;
        constexpr float kLogTen = 2.302585092994046f;
        envelope.attackCoefficient = clamp(
            -std::expm1(-kLogTen /
                (attackSeconds * std::max(sampleRate_, 1.0f))),
            0.0f, 1.0f);

        const float decayRate = std::isfinite(stats.decayRate) &&
                stats.decayRate > 0.1f
            ? clamp(stats.decayRate, 5.0f, 120.0f) : 20.0f;
        envelope.decayCoefficient = decayFactor(
            decayRate, std::max(sampleRate_, 1.0f));
        resetResidualEnvelope_();
    }

    void triggerResidualEnvelope_() noexcept {
        if (!transientState_)
            return;
        auto& envelope = *transientState_;
        envelope.attack = 0.0f;
        envelope.decay = 1.0f;
        envelope.envelopeActive = envelope.amplitude > 1.0e-8f;
    }

    void resetResidualEnvelope_() noexcept {
        if (!transientState_)
            return;
        auto& envelope = *transientState_;
        envelope.attack = 0.0f;
        envelope.decay = 1.0f;
        envelope.envelopeActive = false;
    }

    float nextResidualEnvelope_() noexcept {
        if (!transientState_ || !transientState_->envelopeActive)
            return 0.0f;
        auto& envelope = *transientState_;
        envelope.attack +=
            (1.0f - envelope.attack) * envelope.attackCoefficient;
        envelope.decay *= envelope.decayCoefficient;
        const float value =
            envelope.amplitude * envelope.attack * envelope.decay;
        if (!std::isfinite(value) || envelope.decay < 1.0e-5f) {
            resetResidualEnvelope_();
            return 0.0f;
        }
        return value;
    }

    float renderOne_() noexcept {
        if (!isActive()) return 0.0f;

        // Keep the resonator, modal, mechanical-noise and envelope clocks
        // stationary until the measured acoustic onset. Exactly N output
        // frames remain silent for a delay of N samples.
        if (onsetDelayFramesRemaining_ > 0) {
            --onsetDelayFramesRemaining_;
            return 0.0f;
        }
        if (pendingKeyOnTrigger_) {
            // Measured sample keys begin at the 10% onset threshold. An
            // unmeasured/default voice keeps its procedural 0% start.
            gain_ = key_ && key_->hasMeasuredAttackTiming ? 0.1f : 0.0f;
            mech_.triggerKeyOn(velocity_);
            triggerResidualEnvelope_();
            pendingKeyOnTrigger_ = false;
        }

        const bool residualWasActive =
            transientState_ && transientState_->envelopeActive;
        const float residualScale = nextResidualEnvelope_();

        // Modulate each partial by the measured residual time envelope.
        // The profile stores only the delta from the already-applied global
        // attack/decay and exponential resonator model.
        if (key_ && !key_->partialEnvelopes.empty() &&
            key_->partialEnvelopes.size() == key_->partials.size()) {
            // The curves change slowly compared with the audio sample rate.
            // Refresh every 16 frames (0.33 ms at 48 kHz) to keep callback
            // cost low while avoiding audible block-rate gain steps.
            if (partialEnvelopeUpdateCountdown_ == 0) {
                size_t envelopeKnot = 0;
                float envelopeBlend = 0.0f;
                PartialAmplitudeEnvelope::locate(
                    age_, envelopeKnot, envelopeBlend);
                for (size_t lane = 0; lane < soa_.count; ++lane) {
                    const size_t partialIndex = partialIndex_[lane];
                    const float residual = partialIndex <
                            key_->partialEnvelopes.size()
                        ? key_->partialEnvelopes[partialIndex].evaluateAt(
                            envelopeKnot, envelopeBlend)
                        : 1.0f;
                    soa_.gain[lane] = partialBaseGain_[lane] * residual;
                }
                partialEnvelopeUpdateCountdown_ = 15;
            } else {
                --partialEnvelopeUpdateCountdown_;
            }
        }

        // Keep the measured string/body partial bank dry. Residual band
        // energies describe the broadband hammer/noise component, not the
        // sustained tonal spectrum; applying those peaking filters to the
        // complete voice imprints the attack's strongest bands (often around
        // 1.6–3.2 kHz) onto every note and creates a nasal, electronic ring.
        float sample = soa_.process();
        sample += modal_.process() * (0.20f * resonanceScale_);
        if (waveguideEnabled_)
            sample += waveguide_.process() * (0.25f * resonanceScale_);

        // Percussive and mechanical transients have their own measured decay
        // curves. Keep them outside the harmonic note-decay multiplier below,
        // otherwise their independently measured tails are attenuated twice.
        float residualSample = 0.0f;
        if (residualScale > 0.0f) {
            float residual = noise_.process() * residualScale;
            residualSample = useParallelResidual_
                ? residualBank_.processCascade(residual)
                : residualFilter_.process(residual);
        } else if (residualWasActive) {
            // Do not let the residual filter's state ring after the measured
            // percussive envelope has reached its noise floor.
            residualBank_.reset();
            residualFilter_.reset();
        }
        const float mechanicalSample =
            mech_.process() * mechanicalNoiseGain_;
        const float transientInput = residualSample + mechanicalSample;
        const float filteredTransient = transientState_
            ? transientState_->dcBlock.process(
                transientState_->toneFilter.process(transientInput))
            : 0.0f;
        sample = dcBlock_.process(toneFilter_.process(sample));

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
        const float commonGain = gain_ * masterGain_ * velocityGain;
        return (sample * measuredDecay + filteredTransient) * commonGain;
    }
    ResonatorSoA soa_;          // SIMD SoA partial bank
    std::array<float, ResonatorSoA::kMax> partialBaseGain_{};
    std::array<uint8_t, ResonatorSoA::kMax> partialIndex_{};
    uint8_t partialEnvelopeUpdateCountdown_ = 0;
    ModalBank modal_;
    DigitalWaveguide waveguide_;
    bool waveguideEnabled_ = false;
    MechanicalNoise mech_;
    PinkNoise noise_{};
    BiquadFilter toneFilter_;
    BiquadFilter residualFilter_;
    ParallelBiquadBank residualBank_;
    bool useParallelResidual_ = true;
    DCBlocker dcBlock_;
    std::unique_ptr<TransientState> transientState_;
    const KeyProfile* key_ = nullptr;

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
    size_t onsetDelayFramesRemaining_ = 0;
    bool pendingKeyOnTrigger_ = false;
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
