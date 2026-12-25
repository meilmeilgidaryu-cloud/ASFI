#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"
#include "Core/InstrumentProfile.hpp"
#include "Core/Simd.hpp"
#include "Core/SimdAdvanced.hpp"
#include "Core/ThreadPool.hpp"
#include "Core/AlignedBuffer.hpp"
#include "Core/SpscQueue.hpp"
#include "Core/ParallelRenderer.hpp"
#include "SynthesisEngine/Voice.hpp"
#include "SynthesisEngine/SympatheticResonance.hpp"
#include <array>
#include <vector>
#include <memory>
#include <algorithm>

namespace sfs {

class VoiceManager {
public:
    static constexpr size_t kMaxBlock = 512;

    void prepare(float sampleRate, size_t maxVoices = kDefaultPolyphony) {
        // Perform CPU capability probing before the first callback. Hot SIMD
        // kernels use this immutable cached result without one-time guards.
        (void)CpuFeatures::cached();
        sampleRate_ = sampleRate;
        maxVoices_ = std::max<size_t>(1, std::min(maxVoices, kMaxPolyphony));

        // Keep the large fixed-capacity voice arrays on the heap. Prepare all
        // slots here so a later polyphony change never allocates DSP state on
        // the real-time audio thread.
        voices_ = std::make_unique<Voice[]>(kMaxPolyphony);
        voiceKeys_ = std::make_unique<KeyProfile[]>(kMaxPolyphony);
        for (size_t i = 0; i < kMaxPolyphony; ++i) {
            voices_[i].prepare(sampleRate);
            voices_[i].setPitchBend(pitchBendSemitones_);
            voices_[i].setBrightness(brightness_);
            voices_[i].setResonanceScale(resonanceScale_);
            voices_[i].setHammerNoiseGain(hammerNoiseGain_);
            voices_[i].setMechanicalNoiseGain(mechanicalNoiseGain_);
            voices_[i].setStereoWidth(stereoWidth_);
            voiceKeys_[i].partials.reserve(kMaxPartialsPerVoice);
            voiceKeys_[i].bodyModes.reserve(kMaxModes);
        }
        activeIdx_.reserve(kMaxPolyphony);
        sympatheticFrequencies_.reserve(SympatheticResonance::kMaxSympathetic);
        heldNotes_.fill(false);
        sustainHeldVoices_.fill(false);
        sustainReleaseVelocity_.fill(0.5f);
        pitchBendSemitones_ = 0.0f;
        sympathetic_.prepare(sampleRate);
        activeCount_ = 0;
        sustainPedal_ = 0.0f;

        ensureRenderer_();
    }

    void setProfile(const InstrumentProfile* profile) {
        profile_ = profile;
        if (profile_) {
            micBlend_ = profile_->defaultMicBlend;
            micBlend_.normalize();

            // Only active voices need immediate profile-transition updates.
            // Idle slots receive the current profile's stats when next started.
            // Also reset stats when the new profile has no learned noise data,
            // preventing a previous instrument's noise model from leaking over.
            if (voices_) {
                const NoiseStatistics defaultNoise{};
                const auto& hammer = profile_->hasLearnedNoise
                    ? profile_->hammerNoise : defaultNoise;
                const auto& keyOff = profile_->hasLearnedNoise
                    ? profile_->keyOffNoise : defaultNoise;
                const auto& pedal = profile_->hasLearnedNoise
                    ? profile_->pedalNoise : defaultNoise;
                for (size_t i = 0; i < maxVoices_; ++i) {
                    if (voices_[i].isActive())
                        voices_[i].setNoiseStats(hammer, keyOff, pedal);
                }
            }
            updateSympatheticFromProfile();
        }
    }

    void setMicBlend(const MicBlendSettings& b) {
        micBlend_ = b;
        micBlend_.normalize();
    }
    MicBlendSettings micBlend() const { return micBlend_; }

    void setMaxVoices(size_t n) noexcept {
        const size_t requested = std::max<size_t>(1, std::min(n, kMaxPolyphony));
        if (requested < maxVoices_ && voices_) {
            for (size_t i = requested; i < maxVoices_; ++i) {
                voices_[i].forceOff();
                sustainHeldVoices_[i] = false;
                sustainReleaseVelocity_[i] = 0.5f;
            }
        }
        // All slots were prepared during prepare(), so this is allocation-free.
        maxVoices_ = requested;
    }
    size_t maxVoices() const noexcept { return maxVoices_; }
    size_t activeVoices() const noexcept { return activeCount_; }

    void setSustainPedal(float amount) {
        const float nextAmount = clamp(amount, 0.0f, 1.0f);
        const bool wasDown = sustainPedal_ >= 0.1f;
        sustainPedal_ = nextAmount;

        // Notes released while the pedal was down remain sounding until the
        // pedal crosses the release threshold. Do not release a key that has
        // since been physically pressed again.
        if (wasDown && sustainPedal_ < 0.1f && voices_) {
            // Track sustain per voice rather than per MIDI note. This keeps
            // overlapping/re-triggered notes of the same pitch independent.
            for (size_t voice = 0; voice < maxVoices_; ++voice) {
                if (!sustainHeldVoices_[voice])
                    continue;
                if (voices_[voice].isActive())
                    voices_[voice].noteOff(sustainReleaseVelocity_[voice]);
                sustainHeldVoices_[voice] = false;
            }
        }

        sympathetic_.setPedalAmount(sustainPedal_);
        updateSympatheticFromProfile();
    }

    KeyProfile blendedKey(int midiNote) const {
        if (!profile_) return KeyProfile{};
        if (!profile_->hasMicProfiles) {
            KeyProfile key = profile_->getKey(midiNote);
            applyPerformanceScales_(key);
            return key;
        }

        KeyProfile out;
        float wsum = 0.0f;
        const MicSlot slots[4] = { MicSlot::Close, MicSlot::Player, MicSlot::Room, MicSlot::Ambient };
        for (MicSlot s : slots) {
            float w = micBlend_.weight(s);
            if (w < 1e-4f) continue;
            const auto& mk = profile_->getMicKey(s, midiNote);
            if (mk.partials.empty()) continue;
            if (out.partials.empty()) {
                out = mk;
                for (auto& p : out.partials) p.amplitude *= w;
                wsum = w;
            } else {
                out.inharmonicityB = (out.inharmonicityB * wsum + mk.inharmonicityB * w) / (wsum + w);
                out.attackTime = (out.attackTime * wsum + mk.attackTime * w) / (wsum + w);
                size_t n = std::min(out.partials.size(), mk.partials.size());
                for (size_t i = 0; i < n; ++i)
                    out.partials[i].amplitude += mk.partials[i].amplitude * w;
                if (mk.partials.size() > out.partials.size()) {
                    for (size_t i = out.partials.size(); i < mk.partials.size(); ++i) {
                        Partial p = mk.partials[i];
                        p.amplitude *= w;
                        out.partials.push_back(p);
                    }
                }
                out.residual.energy = (out.residual.energy * wsum + mk.residual.energy * w) / (wsum + w);
                wsum += w;
            }
        }
        if (out.partials.empty()) {
            out = profile_->getKey(midiNote);
            applyPerformanceScales_(out);
            return out;
        }
        float maxA = 0.0f;
        for (auto& pr : out.partials) maxA = std::max(maxA, pr.amplitude);
        if (maxA > 1e-9f)
            for (auto& pr : out.partials) pr.amplitude /= maxA;
        applyPerformanceScales_(out);
        return out;
    }

    void noteOn(const NoteOnEvent& ev) {
        if (!profile_ || !voices_ || !voiceKeys_) return;
        size_t idx = findFreeVoice();
        const bool stealingVoice = idx == size_t(-1);
        if (stealingVoice) idx = stealVoice(ev.midiNote);
        if (idx == size_t(-1)) return;

        blendedKeyInto_(ev.midiNote, voiceKeys_[idx]);
        blendedEnvelopeTimes_(ev.midiNote, baseAttackTime_[idx],
                              baseReleaseTime_[idx]);
        sustainHeldVoices_[idx] = false;
        sustainReleaseVelocity_[idx] = 0.5f;
        NoteOnEvent adjustedEvent = ev;
        adjustedEvent.detuneCents += detuneCents_;
        voices_[idx].setPitchBend(pitchBendSemitones_);
        voices_[idx].setBrightness(brightness_);
        voices_[idx].setResonanceScale(resonanceScale_);
        voices_[idx].setHammerNoiseGain(hammerNoiseGain_);
        voices_[idx].setMechanicalNoiseGain(mechanicalNoiseGain_);
        voices_[idx].setStereoWidth(stereoWidth_);
        // Slots are prepared in advance; initialize the slot's noise model
        // here rather than rewriting every idle voice during profile reload.
        const NoiseStatistics defaultNoise{};
        voices_[idx].setNoiseStats(
            profile_->hasLearnedNoise ? profile_->hammerNoise : defaultNoise,
            profile_->hasLearnedNoise ? profile_->keyOffNoise : defaultNoise,
            profile_->hasLearnedNoise ? profile_->pedalNoise : defaultNoise);
        voices_[idx].noteOn(adjustedEvent, voiceKeys_[idx],
                            profile_->soundboardModes, masterGain_);
        if (ev.midiNote >= 0 && ev.midiNote < static_cast<int>(heldNotes_.size()))
            heldNotes_[static_cast<size_t>(ev.midiNote)] = true;
        // Replacing an active slot does not increase the active voice count.
        if (!stealingVoice)
            ++activeCount_;
        updateSympatheticFromProfile();
    }

    void noteOff(const NoteOffEvent& ev) {
        if (!voices_) return;
        if (ev.midiNote >= 0 && ev.midiNote < static_cast<int>(heldNotes_.size()))
            heldNotes_[static_cast<size_t>(ev.midiNote)] = false;
        const bool sustainActive = sustainPedal_ >= 0.1f;
        for (size_t i = 0; i < maxVoices_; ++i) {
            if (!voices_[i].isActive() || voices_[i].midiNote() != ev.midiNote)
                continue;
            if (sustainActive) {
                sustainHeldVoices_[i] = true;
                sustainReleaseVelocity_[i] = clamp(ev.releaseVelocity, 0.0f, 1.0f);
            } else {
                sustainHeldVoices_[i] = false;
                voices_[i].noteOff(ev.releaseVelocity);
            }
        }
        updateSympatheticFromProfile();
    }

    void allNotesOff() {
        if (!voices_) {
            heldNotes_.fill(false);
            sustainHeldVoices_.fill(false);
            sustainReleaseVelocity_.fill(0.5f);
            activeCount_ = 0;
            return;
        }
        for (size_t i = 0; i < maxVoices_; ++i)
            if (voices_[i].isActive()) voices_[i].forceOff();
        heldNotes_.fill(false);
        sustainHeldVoices_.fill(false);
        sustainReleaseVelocity_.fill(0.5f);
        activeCount_ = 0;
        sympathetic_.reset();
    }

    void setPitchBend(float semitones) noexcept {
        pitchBendSemitones_ = clamp(semitones, -2.0f, 2.0f);
        if (!voices_) return;
        for (size_t i = 0; i < maxVoices_; ++i)
            voices_[i].setPitchBend(pitchBendSemitones_);
    }

    void setSympatheticGain(float gain) noexcept {
        sympatheticGainScale_ = clamp(gain, 0.0f, 2.0f);
        updateSympatheticFromProfile();
    }

    void setMasterGain(float g) noexcept { masterGain_ = clamp(g, 0.0f, 4.0f); }

    void setBrightness(float b) noexcept {
        brightness_ = clamp(b, 0.0f, 1.0f);
        if (!voices_) return;
        for (size_t i = 0; i < maxVoices_; ++i)
            voices_[i].setBrightness(brightness_);
    }

    // Time scales are applied to per-voice profile copies. Attack/release
    // changes also update active envelopes; decay/in­harmonicity changes
    // affect subsequently triggered notes because resonator coefficients are
    // initialized at Note On.
    void setAttackScale(float scale) noexcept {
        attackScale_ = clamp(scale, 0.2f, 20.0f);
        refreshActiveVoiceProfiles_();
    }

    void setDecayTimeScale(float scale) noexcept {
        decayTimeScale_ = clamp(scale, 0.05f, 5.0f);
    }

    void setReleaseScale(float scale) noexcept {
        releaseScale_ = clamp(scale, 0.05f, 20.0f);
        refreshActiveVoiceProfiles_();
    }

    void setInharmonicityScale(float scale) noexcept {
        inharmonicityScale_ = clamp(scale, 0.0f, 2.0f);
    }

    void setDetuneCents(float cents) noexcept {
        detuneCents_ = clamp(cents, -20.0f, 20.0f);
    }

    void setResonanceScale(float scale) noexcept {
        resonanceScale_ = clamp(scale, 0.0f, 3.0f);
        if (!voices_) return;
        for (size_t i = 0; i < maxVoices_; ++i)
            voices_[i].setResonanceScale(resonanceScale_);
    }

    void setHammerNoiseGain(float gain) noexcept {
        hammerNoiseGain_ = clamp(gain, 0.0f, 3.0f);
        if (!voices_) return;
        for (size_t i = 0; i < maxVoices_; ++i)
            voices_[i].setHammerNoiseGain(hammerNoiseGain_);
    }

    void setMechanicalNoiseGain(float gain) noexcept {
        mechanicalNoiseGain_ = clamp(gain, 0.0f, 3.0f);
        if (!voices_) return;
        for (size_t i = 0; i < maxVoices_; ++i)
            voices_[i].setMechanicalNoiseGain(mechanicalNoiseGain_);
    }

    void setStereoWidth(float width) noexcept {
        stereoWidth_ = clamp(width, 0.0f, 1.0f);
        if (!voices_) return;
        for (size_t i = 0; i < maxVoices_; ++i)
            voices_[i].setStereoWidth(stereoWidth_);
    }

    float attackScale() const noexcept { return attackScale_; }
    float decayTimeScale() const noexcept { return decayTimeScale_; }
    float releaseScale() const noexcept { return releaseScale_; }
    float inharmonicityScale() const noexcept { return inharmonicityScale_; }
    float detuneCents() const noexcept { return detuneCents_; }

    // Block render: SIMD clear + optional parallel voice chunks + scaleAdd mix
    void processBlock(float* left, float* right, size_t nFrames) {
        if (!left || !right || nFrames == 0) return;
        if (!voices_) {
            Simd::clear(left, nFrames);
            Simd::clear(right, nFrames);
            activeCount_ = 0;
            return;
        }
        if (nFrames > kMaxBlock) nFrames = kMaxBlock;

        Simd::clear(left, nFrames);
        Simd::clear(right, nFrames);

        activeIdx_.clear();
        for (size_t v = 0; v < maxVoices_; ++v)
            if (voices_[v].isActive()) activeIdx_.push_back(v);
        const size_t nActive = activeIdx_.size();
        activeCount_ = nActive;

        if (nActive == 0) {
            for (size_t f = 0; f < nFrames; ++f) {
                float sym = sympathetic_.process();
                left[f] += sym * 0.5f;
                right[f] += sym * 0.5f;
            }
            return;
        }

        // SIMD × multithread via ParallelVoiceRenderer
        ensureRenderer_();
        renderer_->render(
            activeIdx_.data(), nActive, left, right, nFrames,
            [this](size_t voiceIndex, float* L, float* R, size_t n) {
                voices_[voiceIndex].processBlock(L, R, n);
            });

        float energy = 0.0f;
        for (size_t ai = 0; ai < nActive; ++ai)
            energy += voices_[activeIdx_[ai]].currentEnergy();
        sympathetic_.inject(energy * 0.01f / static_cast<float>(std::max<size_t>(1, nActive)));

        for (size_t f = 0; f < nFrames; ++f) {
            float sym = sympathetic_.process();
            left[f] += sym * 0.5f;
            right[f] += sym * 0.5f;
        }
#if SFS_HAS_AVX2
        softClip_fast(left, nFrames);
        softClip_fast(right, nFrames);
#else
        Simd::softClip(left, nFrames);
        Simd::softClip(right, nFrames);
#endif

        size_t still = 0;
        for (size_t v = 0; v < maxVoices_; ++v)
            if (voices_[v].isActive()) ++still;
        activeCount_ = still;
    }

private:
    static void copyKeyProfileInto_(const KeyProfile& source, KeyProfile& destination) {
        destination.fundamentalHz = source.fundamentalHz;
        destination.inharmonicityB = source.inharmonicityB;
        destination.numStrings = source.numStrings;
        destination.stringDetuneCents = source.stringDetuneCents;
        destination.decay = source.decay;
        destination.residual = source.residual;
        destination.hammer = source.hammer;
        destination.attackTime = source.attackTime;
        destination.releaseTime = source.releaseTime;
        destination.keyOffNoiseGain = source.keyOffNoiseGain;
        destination.confidence = source.confidence;

        const size_t partialCount = std::min(source.partials.size(),
                                             kMaxPartialsPerVoice);
        destination.partials.assign(source.partials.begin(),
                                    source.partials.begin() + partialCount);
        const size_t modeCount = std::min(source.bodyModes.size(), kMaxModes);
        destination.bodyModes.assign(source.bodyModes.begin(),
                                     source.bodyModes.begin() + modeCount);
    }

    void blendedKeyInto_(int midiNote, KeyProfile& out) const {
        if (!profile_) {
            out.partials.clear();
            out.bodyModes.clear();
            return;
        }

        if (!profile_->hasMicProfiles) {
            copyKeyProfileInto_(profile_->getKey(midiNote), out);
            applyPerformanceScales_(out);
            return;
        }

        out.partials.clear();
        out.bodyModes.clear();
        float weightSum = 0.0f;
        const MicSlot slots[4] = {
            MicSlot::Close, MicSlot::Player, MicSlot::Room, MicSlot::Ambient
        };

        for (MicSlot slot : slots) {
            const float weight = micBlend_.weight(slot);
            if (weight < 1e-4f) continue;
            const auto& micKey = profile_->getMicKey(slot, midiNote);
            if (micKey.partials.empty()) continue;

            if (out.partials.empty()) {
                copyKeyProfileInto_(micKey, out);
                for (auto& partial : out.partials)
                    partial.amplitude *= weight;
                weightSum = weight;
                continue;
            }

            out.inharmonicityB =
                (out.inharmonicityB * weightSum +
                 micKey.inharmonicityB * weight) / (weightSum + weight);
            out.attackTime =
                (out.attackTime * weightSum +
                 micKey.attackTime * weight) / (weightSum + weight);

            const size_t commonCount =
                std::min(out.partials.size(), micKey.partials.size());
            for (size_t i = 0; i < commonCount; ++i)
                out.partials[i].amplitude +=
                    micKey.partials[i].amplitude * weight;

            for (size_t i = commonCount;
                 i < micKey.partials.size() &&
                 out.partials.size() < kMaxPartialsPerVoice; ++i) {
                Partial partial = micKey.partials[i];
                partial.amplitude *= weight;
                out.partials.push_back(partial); // capacity reserved in prepare()
            }

            out.residual.energy =
                (out.residual.energy * weightSum +
                 micKey.residual.energy * weight) / (weightSum + weight);
            weightSum += weight;
        }

        if (out.partials.empty()) {
            copyKeyProfileInto_(profile_->getKey(midiNote), out);
            applyPerformanceScales_(out);
            return;
        }

        float maxAmplitude = 0.0f;
        for (const auto& partial : out.partials)
            maxAmplitude = std::max(maxAmplitude, partial.amplitude);
        if (maxAmplitude > 1e-9f) {
            for (auto& partial : out.partials)
                partial.amplitude /= maxAmplitude;
        }
        applyPerformanceScales_(out);
    }

    // Read only the envelope fields needed for live attack/release edits.
    // Release time follows the first non-empty weighted mic profile, matching
    // blendedKeyInto_(); attack time is weighted across all selected mics.
    void blendedEnvelopeTimes_(int midiNote, float& attackTime,
                               float& releaseTime) const {
        if (!profile_) {
            attackTime = 0.005f;
            releaseTime = 0.1f;
            return;
        }

        if (!profile_->hasMicProfiles) {
            const auto& key = profile_->getKey(midiNote);
            attackTime = key.attackTime;
            releaseTime = key.releaseTime;
            return;
        }

        const MicSlot slots[4] = {
            MicSlot::Close, MicSlot::Player, MicSlot::Room, MicSlot::Ambient
        };
        float weightSum = 0.0f;
        bool foundProfile = false;
        for (MicSlot slot : slots) {
            const float weight = micBlend_.weight(slot);
            if (weight < 1e-4f) continue;
            const auto& key = profile_->getMicKey(slot, midiNote);
            if (key.partials.empty()) continue;

            if (!foundProfile) {
                attackTime = key.attackTime;
                releaseTime = key.releaseTime;
                weightSum = weight;
                foundProfile = true;
            } else {
                attackTime = (attackTime * weightSum + key.attackTime * weight) /
                             (weightSum + weight);
                weightSum += weight;
            }
        }

        if (!foundProfile) {
            const auto& key = profile_->getKey(midiNote);
            attackTime = key.attackTime;
            releaseTime = key.releaseTime;
        }
    }

    void applyPerformanceScales_(KeyProfile& key) const noexcept {
        key.attackTime = clamp(key.attackTime * attackScale_, 0.0005f, 1.0f);
        key.releaseTime = clamp(key.releaseTime * releaseScale_, 0.01f, 10.0f);

        const float originalB = std::max(key.inharmonicityB, 0.0f);
        const float adjustedB = originalB * inharmonicityScale_;
        for (auto& partial : key.partials) {
            partial.decayRate = clamp(partial.decayRate / decayTimeScale_,
                                      0.01f, 2000.0f);
            if (originalB > 1.0e-9f) {
                // Partial lists can omit harmonics, so their vector index is
                // not necessarily the harmonic number. Estimate the harmonic
                // from the measured frequency ratio, then modify only the
                // inharmonicity factor while preserving the measured spacing.
                const int harmonic = std::max(
                    1, static_cast<int>(std::lround(partial.frequencyRatio)));
                const float harmonicSquared =
                    static_cast<float>(harmonic * harmonic);
                const float baseFactor =
                    std::sqrt(1.0f + originalB * harmonicSquared);
                const float adjustedFactor =
                    std::sqrt(1.0f + adjustedB * harmonicSquared);
                if (baseFactor > 1.0e-9f)
                    partial.frequencyRatio *= adjustedFactor / baseFactor;
            }
        }
        key.inharmonicityB = adjustedB;
    }

    void refreshActiveVoiceProfiles_() noexcept {
        if (!voices_ || !voiceKeys_)
            return;
        for (size_t voice = 0; voice < maxVoices_; ++voice) {
            if (!voices_[voice].isActive())
                continue;

            // Attack/release controls only alter envelope timing. Do not
            // rebuild/copy every partial and modal profile on the audio thread.
            voiceKeys_[voice].attackTime = clamp(
                baseAttackTime_[voice] * attackScale_, 0.0005f, 1.0f);
            voiceKeys_[voice].releaseTime = clamp(
                baseReleaseTime_[voice] * releaseScale_, 0.01f, 10.0f);
            voices_[voice].refreshEnvelopeCoefficients();
        }
    }

    void ensureRenderer_() {
        if (renderer_) return;
        ParallelRenderConfig config;
        // The current ThreadPool dispatch uses a mutex and std::function jobs.
        // Keep it out of the real-time callback until a bounded lock-free
        // worker handoff is implemented and measured. The serial-only renderer
        // also avoids creating any idle worker threads for this engine.
        config.minVoicesForParallel = kMaxPolyphony + 1;
        config.useParallel = false;
        renderer_ = std::make_unique<ParallelVoiceRenderer>(config);
    }

    size_t findFreeVoice() const {
        for (size_t i = 0; i < maxVoices_; ++i)
            if (!voices_[i].isActive()) return i;
        return size_t(-1);
    }
    size_t stealVoice(int) {
        size_t q = 0; float minE = 1e9f;
        for (size_t i = 0; i < maxVoices_; ++i)
            if (voices_[i].isActive()) {
                float e = voices_[i].currentEnergy();
                if (e < minE) { minE = e; q = i; }
            }
        voices_[q].forceOff();
        return q;
    }
    void updateSympatheticFromProfile() {
        if (!profile_) {
            // Never leave a previous profile's resonators sounding after the
            // profile has been detached.
            sympathetic_.setPedalAmount(0.0f);
            sympathetic_.reset();
            sympatheticFrequencies_.clear();
            return;
        }

        // The sympathetic bank is inaudible with the pedal up. Defer its
        // expensive frequency/coefficients rebuild until the pedal is pressed;
        // setSustainPedal() calls this again after updating the pedal state.
        if (sustainPedal_ < 0.01f)
            return;

        sympatheticFrequencies_.clear();

        // Sustain-held notes remain acoustically open after the physical key
        // is released. Include their pitches in the sympathetic bank until
        // the pedal is lifted; deduplicate pitches from overlapping voices.
        std::array<bool, 128> soundingNotes = heldNotes_;
        for (size_t voice = 0; voices_ && voice < maxVoices_; ++voice) {
            if (!sustainHeldVoices_[voice] || !voices_[voice].isActive())
                continue;
            const int midiNote = voices_[voice].midiNote();
            if (midiNote >= 0 && midiNote < static_cast<int>(soundingNotes.size()))
                soundingNotes[static_cast<size_t>(midiNote)] = true;
        }

        for (size_t note = 0;
             note < soundingNotes.size() &&
             sympatheticFrequencies_.size() < SympatheticResonance::kMaxSympathetic;
             ++note) {
            if (!soundingNotes[note]) continue;
            sympatheticFrequencies_.push_back(
                profile_->getKey(static_cast<int>(note)).fundamentalHz);
        }
        sympathetic_.setPedalAmount(sustainPedal_);
        sympathetic_.updateOpenStrings(sympatheticFrequencies_,
                                        profile_->pedal.sympatheticGain * sympatheticGainScale_);
    }

    std::unique_ptr<Voice[]> voices_;
    std::unique_ptr<KeyProfile[]> voiceKeys_;
    SympatheticResonance sympathetic_;
    const InstrumentProfile* profile_ = nullptr;
    MicBlendSettings micBlend_{};
    std::array<bool, 128> heldNotes_{};
    std::array<bool, kMaxPolyphony> sustainHeldVoices_{};
    std::array<float, kMaxPolyphony> sustainReleaseVelocity_{};
    std::array<float, kMaxPolyphony> baseAttackTime_{};
    std::array<float, kMaxPolyphony> baseReleaseTime_{};
    std::vector<float> sympatheticFrequencies_;
    float sampleRate_ = 48000.0f;
    size_t maxVoices_ = kDefaultPolyphony;
    size_t activeCount_ = 0;
    float masterGain_ = 0.5f;
    float brightness_ = 0.5f;
    float pitchBendSemitones_ = 0.0f;
    float sympatheticGainScale_ = 1.0f;
    float attackScale_ = 1.0f;
    float decayTimeScale_ = 1.0f;
    float releaseScale_ = 1.0f;
    float inharmonicityScale_ = 1.0f;
    float detuneCents_ = 3.0f;
    float resonanceScale_ = 1.0f;
    float hammerNoiseGain_ = 1.0f;
    float mechanicalNoiseGain_ = 1.0f;
    float stereoWidth_ = 0.75f;
    float sustainPedal_ = 0.0f;

    std::vector<size_t> activeIdx_;
    std::unique_ptr<ParallelVoiceRenderer> renderer_;
};

} // namespace sfs
