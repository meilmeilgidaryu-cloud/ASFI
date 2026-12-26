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
        pendingKeyOnNoiseGain_ =
            std::isfinite(key.keyOffNoiseGain)
                ? clamp(key.keyOffNoiseGain, 0.0f, 0.25f) * 2.0f
                : 0.0f;
        pendingKeyOnTrigger_ = onsetDelayFramesRemaining_ > 0;
        if (!pendingKeyOnTrigger_) {
            // Preserve immediate key-on behavior for ordinary samples.
            mech_.triggerKeyOn(velocity_, pendingKeyOnNoiseGain_);
            pendingKeyOnNoiseGain_ = 0.0f;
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

        const float f0 = baseFundamentalHz_ * pitchBendRatio_;
        const float velocityCurve =
            std::isfinite(key.hammer.velocityCurve)
                ? clamp(key.hammer.velocityCurve, 0.1f, 4.0f) : 1.0f;
        const float force = key.hasMeasuredVelocityTake
            ? 1.0f
            : clamp(std::pow(velocity_, velocityCurve), 0.0f, 1.0f);
        // A piano's two or three strings are separate oscillators when
        // the source measurement resolves their individual tuning. Older or
        // unresolved profiles remain a single measured composite string bank;
        // we never duplicate those spectra just because the key is physically
        // multi-string. The procedural fallback already has deterministic
        // non-zero stringDetuneCents and therefore uses the same unison path.
        const size_t declaredStringCount = static_cast<size_t>(
            std::clamp(key.numStrings, 1, 3));
        std::array<float, 3> centeredStringDetunes{};
        float minimumStringDetune = 0.0f;
        float maximumStringDetune = 0.0f;
        float meanStringDetune = 0.0f;
        if (declaredStringCount > 1) {
            for (size_t stringIndex = 0;
                 stringIndex < declaredStringCount; ++stringIndex) {
                const float detune = std::isfinite(
                    key.stringDetuneCents[stringIndex])
                    ? clamp(key.stringDetuneCents[stringIndex], -12.0f, 12.0f)
                    : 0.0f;
                centeredStringDetunes[stringIndex] = detune;
                meanStringDetune += detune;
            }
            meanStringDetune /= static_cast<float>(declaredStringCount);
            minimumStringDetune = std::numeric_limits<float>::max();
            maximumStringDetune = std::numeric_limits<float>::lowest();
            for (size_t stringIndex = 0;
                 stringIndex < declaredStringCount; ++stringIndex) {
                centeredStringDetunes[stringIndex] -= meanStringDetune;
                minimumStringDetune = std::min(
                    minimumStringDetune, centeredStringDetunes[stringIndex]);
                maximumStringDetune = std::max(
                    maximumStringDetune, centeredStringDetunes[stringIndex]);
            }
        }
        const bool hasResolvedUnison = declaredStringCount > 1 &&
            maximumStringDetune - minimumStringDetune > 0.08f;
        const size_t renderStringCount =
            hasResolvedUnison ? declaredStringCount : size_t{1};
        const size_t partialsPerString = std::min(n, kMaxPartialsPerVoice);
        const float stringGain = 1.0f /
            static_cast<float>(renderStringCount);

        size_t written = 0;
        for (size_t stringIndex = 0;
             stringIndex < renderStringCount; ++stringIndex) {
            const float stringDetuneCents = hasResolvedUnison
                ? centeredStringDetunes[stringIndex] : 0.0f;
            const float stringFrequencyRatio =
                centsToRatio(stringDetuneCents);
            for (size_t i = 0; i < partialsPerString; ++i) {
                const auto& p = key.partials[i];
                if (!std::isfinite(p.frequencyRatio) ||
                    p.frequencyRatio < 0.5f || p.frequencyRatio > 48.0f ||
                    !std::isfinite(p.amplitude) || p.amplitude <= 0.0f ||
                    !std::isfinite(p.decayRate) || p.decayRate < 0.0f ||
                    !std::isfinite(p.phase) ||
                    !std::isfinite(p.confidence) || p.confidence < 0.02f)
                    continue;
                const float baseFrequency = baseFundamentalHz_ *
                    p.frequencyRatio * stringFrequencyRatio;
                const float frequency = baseFrequency * pitchBendRatio_;
                if (!std::isfinite(frequency) ||
                    frequency >= sampleRate_ * 0.45f || frequency < 20.0f)
                    continue;
                // Keep the measured velocity-layer gain curve intact while
                // dividing the coherent unison sum so adding real string
                // lanes does not create an artificial level jump.
                const float amplitude =
                    clamp(p.amplitude, 0.0f, 16.0f) * stringGain;
                const float amp = amplitude *
                    (key.hasMeasuredVelocityTake
                        ? 1.0f : (0.55f + 0.45f * velocity_));
                const float safeDecay = clamp(p.decayRate, 0.05f, 120.0f);
                const float decay =
                    safeDecay * (1.0f + 0.25f * (1.0f - velocity_));
                // Store the unbent frequency; pitch bend can then retune each
                // independent string lane without resetting its phase state.
                soa_.setup(written, baseFrequency, decay, amp, sampleRate_);
                soa_.exciteAtOutputPhase(
                    written, force * 0.75f, p.phase, frequency);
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
        pendingKeyOnNoiseGain_ = 0.0f;
        soa_.reset();
        modal_.reset();
        waveguide_.reset();
        waveguideEnabled_ = false;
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
            mech_.triggerKeyOn(velocity_, pendingKeyOnNoiseGain_);
            pendingKeyOnTrigger_ = false;
            pendingKeyOnNoiseGain_ = 0.0f;
        }

        const float residualScale = (key_ && key_->residual.energy > 0.0f)
            ? key_->residual.energy * velocity_ * 0.12f : 0.0f;

        // Keep the measured string/body partial bank dry. Residual band
        // energies describe the broadband hammer/noise component, not the
        // sustained tonal spectrum; applying those peaking filters to the
        // complete voice imprints the attack's strongest bands (often around
        // 1.6–3.2 kHz) onto every note and creates a nasal, electronic ring.
        float sample = soa_.process();
        sample += modal_.process() * (0.20f * resonanceScale_);
        if (waveguideEnabled_)
            sample += waveguide_.process() * (0.25f * resonanceScale_);
        if (residualScale > 0.0f) {
            float residual = noise_.process() * residualScale;
            residual = useParallelResidual_
                ? residualBank_.processCascade(residual)
                : residualFilter_.process(residual);
            sample += residual;
        }
        sample += mech_.process() * mechanicalNoiseGain_;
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
    bool waveguideEnabled_ = false;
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
    float pendingKeyOnNoiseGain_ = 0.0f;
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
