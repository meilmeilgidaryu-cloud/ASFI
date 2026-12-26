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
#include "SynthesisEngine/StringExcitation.hpp"
#include <array>
#include <vector>
#include <memory>
#include <limits>
#include <algorithm>
#include <cmath>

namespace sfs {

class VoiceManager {
public:
    static constexpr size_t kMaxBlock = 512;
    using EventTakeIndexByKey = std::array<std::vector<size_t>, kNumKeys>;
    struct EventTakeIndices {
        EventTakeIndexByKey hammer;
        EventTakeIndexByKey keyRelease;
    };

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
        // Scratch storage for multi-microphone Take blending is prepared
        // before audio starts; the Note On path never grows these vectors.
        micBlendScratch_.partials.reserve(kMaxPartialsPerVoice);
        micBlendScratch_.bodyModes.reserve(kMaxModes);
        activeIdx_.reserve(kMaxPolyphony);
        sympatheticFrequencies_.reserve(SympatheticResonance::kMaxSympathetic);
        sympatheticDecayRates_.reserve(SympatheticResonance::kMaxSympathetic);
        sympatheticMidiNotes_.reserve(SympatheticResonance::kMaxSympathetic);
        sympatheticStringIndices_.reserve(SympatheticResonance::kMaxSympathetic);
        sympatheticStringGains_.reserve(SympatheticResonance::kMaxSympathetic);
        heldNotes_.fill(false);
        sustainHeldVoices_.fill(false);
        sustainReleaseVelocity_.fill(0.5f);
        attackScaleAtVoiceStart_.fill(1.0f);
        releaseScaleAtVoiceStart_.fill(1.0f);
        hammerEventTakeCursors_.fill(0);
        keyReleaseEventTakeCursors_.fill(0);
        pitchBendSemitones_ = 0.0f;
        sympathetic_.prepare(sampleRate);
        activeCount_ = 0;
        sustainPedal_ = 0.0f;
        outputGain_ = 1.0f;

        ensureRenderer_();
    }

    void setProfile(const InstrumentProfile* profile) {
        profile_ = profile;
        rebuildProfileKeyLookups_();
        rebuildEventTakeIndices_();
        for (auto& slotCursors : roundRobinCursors_)
            slotCursors.fill(0);
        primaryRoundRobinCursors_.fill(0);
        hammerEventTakeCursors_.fill(0);
        keyReleaseEventTakeCursors_.fill(0);

        if (!profile_) {
            updateSympatheticFromProfile();
            return;
        }

        micBlend_ = profile_->defaultMicBlend;
        micBlend_.normalize();

        // Only active voices need immediate profile-transition updates.
        // Idle slots receive the current profile's stats when next started.
        // Also reset stats when the new profile has no learned noise data,
        // preventing a previous instrument's noise model from leaking over.
        if (voices_) {
            for (size_t i = 0; i < maxVoices_; ++i) {
                if (!voices_[i].isActive())
                    continue;
                const int midiVelocity = std::clamp(
                    static_cast<int>(std::lround(
                        voices_[i].velocity() * 127.0f)), 1, 127);
                setVoiceNoiseStats_(
                    voices_[i], voices_[i].midiNote(), midiVelocity, 0, 0);
            }
        }
        updateSympatheticFromProfile();
    }

    // Select the closest measured non-sustain event for one key/velocity.
    // Equal-ranked Takes rotate through roundRobinCursor without allocating
    // memory or reading their source files on the audio thread.
    static const SampleEventProfile* selectMeasuredEventTake(
        const InstrumentProfile& profile, SampleEventType requestedType,
        int midiNote, int midiVelocity, uint32_t roundRobinCursor = 0) noexcept {
        if (midiNote < kMidiNoteMin || midiNote > kMidiNoteMax)
            return nullptr;

        struct Score {
            int mappingRank = 0;
            int velocityRangeDistance = 0;
            int velocityCenterDistance = 0;
        };
        const int velocity = std::clamp(midiVelocity, 1, 127);
        const auto scoreFor = [&](const SampleEventProfile& event,
                                  Score& score) noexcept {
            const bool matchingType = event.eventType == requestedType ||
                (requestedType == SampleEventType::KeyRelease &&
                 event.eventType == SampleEventType::NoteRelease);
            if (!matchingType || event.midiNote != midiNote ||
                !event.hasAudioFeatures || !event.audioFeatures.measured ||
                !std::isfinite(event.audioFeatures.rmsLevel) ||
                event.audioFeatures.rmsLevel <= 1.0e-8f)
                return false;

            if (event.hasExplicitVelocityMapping) {
                score.mappingRank = 0;
            } else if (event.hasVelocityHint) {
                score.mappingRank = 1;
            } else if (event.measuredVelocity > 0) {
                score.mappingRank = 2;
            } else {
                score.mappingRank = 3;
            }

            const int low = std::clamp(
                static_cast<int>(event.velocityMin), 1, 127);
            const int high = std::clamp(
                static_cast<int>(event.velocityMax), low, 127);
            score.velocityRangeDistance = velocity < low
                ? low - velocity
                : (velocity > high ? velocity - high : 0);
            score.velocityCenterDistance = event.measuredVelocity > 0
                ? std::abs(static_cast<int>(event.measuredVelocity) - velocity)
                : 0;
            return true;
        };
        const auto better = [](const Score& a, const Score& b) noexcept {
            if (a.mappingRank != b.mappingRank)
                return a.mappingRank < b.mappingRank;
            if (a.velocityRangeDistance != b.velocityRangeDistance)
                return a.velocityRangeDistance < b.velocityRangeDistance;
            return a.velocityCenterDistance < b.velocityCenterDistance;
        };
        const auto equal = [](const Score& a, const Score& b) noexcept {
            return a.mappingRank == b.mappingRank &&
                   a.velocityRangeDistance == b.velocityRangeDistance &&
                   a.velocityCenterDistance == b.velocityCenterDistance;
        };

        Score bestScore{};
        bool haveBest = false;
        size_t bestCount = 0;
        for (const auto& event : profile.sampleEventTakes) {
            Score score;
            if (!scoreFor(event, score))
                continue;
            if (!haveBest || better(score, bestScore)) {
                bestScore = score;
                haveBest = true;
                bestCount = 1;
            } else if (equal(score, bestScore)) {
                ++bestCount;
            }
        }
        if (!haveBest || bestCount == 0)
            return nullptr;

        const size_t selected = static_cast<size_t>(roundRobinCursor) % bestCount;
        size_t matchingIndex = 0;
        for (const auto& event : profile.sampleEventTakes) {
            Score score;
            if (scoreFor(event, score) && equal(score, bestScore)) {
                if (matchingIndex++ == selected)
                    return &event;
            }
        }
        return nullptr;
    }

    // Resolve a voice event from a prebuilt per-key candidate list. This
    // overload deliberately visits only indexed Takes; callers prepare the
    // index when changing profiles, never in the audio callback.
    static const SampleEventProfile* selectMeasuredEventTakeFromIndices(
        const InstrumentProfile& profile,
        const std::vector<size_t>& candidateIndices,
        SampleEventType requestedType,
        int midiNote, int midiVelocity,
        uint32_t roundRobinCursor = 0) noexcept {
        if (midiNote < kMidiNoteMin || midiNote > kMidiNoteMax)
            return nullptr;
        struct Score {
            int mappingRank = 0;
            int velocityRangeDistance = 0;
            int velocityCenterDistance = 0;
        };
        const int velocity = std::clamp(midiVelocity, 1, 127);
        const auto scoreFor = [&](const SampleEventProfile& event,
                                  Score& score) noexcept {
            const bool matchingType = event.eventType == requestedType ||
                (requestedType == SampleEventType::KeyRelease &&
                 event.eventType == SampleEventType::NoteRelease);
            if (!matchingType || event.midiNote != midiNote ||
                !event.hasAudioFeatures || !event.audioFeatures.measured ||
                !std::isfinite(event.audioFeatures.rmsLevel) ||
                event.audioFeatures.rmsLevel <= 1.0e-8f)
                return false;

            if (event.hasExplicitVelocityMapping) {
                score.mappingRank = 0;
            } else if (event.hasVelocityHint) {
                score.mappingRank = 1;
            } else if (event.measuredVelocity > 0) {
                score.mappingRank = 2;
            } else {
                score.mappingRank = 3;
            }

            const int low = std::clamp(
                static_cast<int>(event.velocityMin), 1, 127);
            const int high = std::clamp(
                static_cast<int>(event.velocityMax), low, 127);
            score.velocityRangeDistance = velocity < low
                ? low - velocity
                : (velocity > high ? velocity - high : 0);
            score.velocityCenterDistance = event.measuredVelocity > 0
                ? std::abs(static_cast<int>(event.measuredVelocity) - velocity)
                : 0;
            return true;
        };
        const auto better = [](const Score& a, const Score& b) noexcept {
            if (a.mappingRank != b.mappingRank)
                return a.mappingRank < b.mappingRank;
            if (a.velocityRangeDistance != b.velocityRangeDistance)
                return a.velocityRangeDistance < b.velocityRangeDistance;
            return a.velocityCenterDistance < b.velocityCenterDistance;
        };
        const auto equal = [](const Score& a, const Score& b) noexcept {
            return a.mappingRank == b.mappingRank &&
                   a.velocityRangeDistance == b.velocityRangeDistance &&
                   a.velocityCenterDistance == b.velocityCenterDistance;
        };

        Score bestScore{};
        bool haveBest = false;
        size_t bestCount = 0;
        for (const size_t index : candidateIndices) {
            if (index >= profile.sampleEventTakes.size())
                continue;
            const auto& event = profile.sampleEventTakes[index];
            Score candidateScore;
            if (!scoreFor(event, candidateScore))
                continue;
            if (!haveBest || better(candidateScore, bestScore)) {
                bestScore = candidateScore;
                haveBest = true;
                bestCount = 1;
            } else if (equal(candidateScore, bestScore)) {
                ++bestCount;
            }
        }
        if (!haveBest || bestCount == 0)
            return nullptr;

        const size_t selected = static_cast<size_t>(roundRobinCursor) % bestCount;
        size_t matchingIndex = 0;
        for (const size_t index : candidateIndices) {
            if (index >= profile.sampleEventTakes.size())
                continue;
            const auto& event = profile.sampleEventTakes[index];
            Score candidateScore;
            if (scoreFor(event, candidateScore) &&
                equal(candidateScore, bestScore)) {
                if (matchingIndex++ == selected)
                    return &event;
            }
        }
        return nullptr;
    }

    // Build both event indices in one profile pass. This function is called
    // on profile changes (or by tests), never from the render callback.
    static void buildMeasuredEventTakeIndices(
        const InstrumentProfile& profile,
        EventTakeIndexByKey& hammerByKey,
        EventTakeIndexByKey& keyReleaseByKey) {
        for (auto& indices : hammerByKey)
            indices.clear();
        for (auto& indices : keyReleaseByKey)
            indices.clear();

        const auto& events = profile.sampleEventTakes;
        for (size_t index = 0; index < events.size(); ++index) {
            const auto& event = events[index];
            if (event.midiNote < kMidiNoteMin ||
                event.midiNote > kMidiNoteMax ||
                !event.hasAudioFeatures || !event.audioFeatures.measured ||
                !std::isfinite(event.audioFeatures.rmsLevel) ||
                event.audioFeatures.rmsLevel <= 1.0e-8f)
                continue;

            const size_t keyIndex =
                static_cast<size_t>(event.midiNote - kMidiNoteMin);
            if (event.eventType == SampleEventType::HammerAction) {
                hammerByKey[keyIndex].push_back(index);
            } else if (event.eventType == SampleEventType::KeyRelease ||
                       event.eventType == SampleEventType::NoteRelease) {
                keyReleaseByKey[keyIndex].push_back(index);
            }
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

    ParallelRenderTimingSnapshot parallelRenderTiming() const noexcept {
        return renderer_ ? renderer_->timingSnapshot()
                         : ParallelRenderTimingSnapshot{};
    }

    void setSustainPedal(float amount) {
        const float nextAmount = clamp(amount, 0.0f, 1.0f);
        const bool wasDown = sustainPedal_ >= 0.1f;
        const bool sympatheticWasDown = sustainPedal_ >= 0.01f;
        sustainPedal_ = nextAmount;
        // The resonance bank becomes active at its 1% threshold, while voice
        // sustain/release ownership uses the existing 10% threshold.
        const bool pedalJustDown =
            !sympatheticWasDown && sustainPedal_ >= 0.01f;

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
        if (pedalJustDown)
            exciteSympatheticFromActiveVoices_();
    }

    KeyProfile blendedKey(int midiNote) const {
        return blendedKey(midiNote, 127);
    }

    // Expose the velocity-aware model for diagnostics and tests. noteOn()
    // advances the round-robin cursors; an inspection query remains stable.
    KeyProfile blendedKey(int midiNote, int midiVelocity) const {
        KeyProfile out;
        KeyProfile scratch;
        out.partials.reserve(kMaxPartialsPerVoice);
        out.bodyModes.reserve(kMaxModes);
        scratch.partials.reserve(kMaxPartialsPerVoice);
        scratch.bodyModes.reserve(kMaxModes);
        blendedKeyInto_(midiNote, std::clamp(midiVelocity, 1, 127),
                        out, false, &scratch);
        return out;
    }

    void noteOn(const NoteOnEvent& ev) {
        if (!profile_ || !voices_ || !voiceKeys_) return;
        size_t idx = findFreeVoice();
        const bool stealingVoice = idx == size_t(-1);
        if (stealingVoice) idx = stealVoice(ev.midiNote);
        if (idx == size_t(-1)) return;

        const int midiVelocity = std::clamp(
            static_cast<int>(std::lround(clamp(ev.velocity, 0.0f, 1.0f) * 127.0f)),
            1, 127);
        blendedKeyInto_(ev.midiNote, midiVelocity, voiceKeys_[idx], true,
                        &micBlendScratch_);
        // The selected measured velocity Take owns its own attack and release
        // envelope, so do not look these values up from a different static key.
        baseAttackTime_[idx] = voiceKeys_[idx].attackTime;
        baseReleaseTime_[idx] = voiceKeys_[idx].releaseTime;
        attackScaleAtVoiceStart_[idx] = attackScale_;
        releaseScaleAtVoiceStart_[idx] = releaseScale_;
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
        // Use note/velocity-specific measured event features when available.
        // The source PCM is never touched here; the profile contains only
        // numeric analysis results. Missing event data falls back to measured
        // category statistics, or remains silent when that category is absent.
        const size_t eventKeyIndex =
            ev.midiNote >= kMidiNoteMin && ev.midiNote <= kMidiNoteMax
                ? static_cast<size_t>(ev.midiNote - kMidiNoteMin)
                : kNumKeys;
        const uint32_t hammerCursor = eventKeyIndex < kNumKeys
            ? hammerEventTakeCursors_[eventKeyIndex]++ : 0;
        const uint32_t keyReleaseCursor = eventKeyIndex < kNumKeys
            ? keyReleaseEventTakeCursors_[eventKeyIndex]++ : 0;
        setVoiceNoiseStats_(
            voices_[idx], ev.midiNote, midiVelocity,
            hammerCursor, keyReleaseCursor);
        voices_[idx].noteOn(adjustedEvent, voiceKeys_[idx],
                            profile_->soundboardModes, masterGain_);
        if (ev.midiNote >= 0 && ev.midiNote < static_cast<int>(heldNotes_.size()))
            heldNotes_[static_cast<size_t>(ev.midiNote)] = true;
        // Replacing an active slot does not increase the active voice count.
        if (!stealingVoice)
            ++activeCount_;
        updateSympatheticFromProfile();
        if (sustainPedal_ >= 0.01f) {
            sympathetic_.injectFromPartials(
                voiceKeys_[idx], ev.midiNote,
                voices_[idx].fundamentalHz(),
                voices_[idx].currentEnergy());
        }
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
                const float sym = sympathetic_.process();
                left[f] += sym * 0.5f;
                right[f] += sym * 0.5f;
            }
            applyOutputLimiter_(left, right, nFrames);
            return;
        }

        // SIMD × multithread via ParallelVoiceRenderer
        ensureRenderer_();
        renderer_->render(
            activeIdx_.data(), nActive, left, right, nFrames,
            [this](size_t voiceIndex, float* L, float* R, size_t n) {
                voices_[voiceIndex].processBlock(L, R, n);
            });

        for (size_t f = 0; f < nFrames; ++f) {
            float sym = sympathetic_.process();
            left[f] += sym * 0.5f;
            right[f] += sym * 0.5f;
        }
        // Do not use a nonlinear soft clipper on the summed piano signal.
        // It creates new harmonics whenever several notes overlap. A linked
        // stereo peak limiter reduces gain before the output ceiling instead. 
        applyOutputLimiter_(left, right, nFrames);

        size_t still = 0;
        for (size_t v = 0; v < maxVoices_; ++v)
            if (voices_[v].isActive()) ++still;
        activeCount_ = still;
    }

private:
    void rebuildEventTakeIndices_() {
        if (!profile_) {
            if (!eventTakeIndices_)
                return;
            for (auto& indices : eventTakeIndices_->hammer)
                indices.clear();
            for (auto& indices : eventTakeIndices_->keyRelease)
                indices.clear();
            return;
        }
        if (!eventTakeIndices_)
            eventTakeIndices_ = std::make_unique<EventTakeIndices>();
        buildMeasuredEventTakeIndices(
            *profile_, eventTakeIndices_->hammer,
            eventTakeIndices_->keyRelease);
    }

    NoiseStatistics eventNoiseFor_(
        SampleEventType eventType, int midiNote, int midiVelocity,
        const NoiseStatistics& categoryFallback,
        uint32_t roundRobinCursor) const noexcept {
        if (!profile_ || !eventTakeIndices_ ||
            midiNote < kMidiNoteMin || midiNote > kMidiNoteMax)
            return categoryFallback;

        const size_t keyIndex = static_cast<size_t>(midiNote - kMidiNoteMin);
        const auto& candidates = eventType == SampleEventType::HammerAction
            ? eventTakeIndices_->hammer[keyIndex]
            : eventTakeIndices_->keyRelease[keyIndex];
        const auto* take = selectMeasuredEventTakeFromIndices(
            *profile_, candidates, eventType, midiNote, midiVelocity,
            roundRobinCursor);
        return take
            ? makeNoiseStatisticsFromEvent(
                  take->audioFeatures, categoryFallback)
            : categoryFallback;
    }

    void setVoiceNoiseStats_(
        Voice& voice, int midiNote, int midiVelocity,
        uint32_t hammerCursor, uint32_t keyReleaseCursor) const noexcept {
        const NoiseStatistics noMeasurement{};
        const NoiseStatistics& hammerFallback = profile_ && profile_->hasLearnedNoise
            ? profile_->hammerNoise : noMeasurement;
        const NoiseStatistics& keyReleaseFallback =
            profile_ && profile_->hasLearnedNoise
                ? profile_->keyOffNoise : noMeasurement;
        const NoiseStatistics& pedalFallback = profile_ && profile_->hasLearnedNoise
            ? profile_->pedalNoise : noMeasurement;

        const NoiseStatistics hammer = eventNoiseFor_(
            SampleEventType::HammerAction, midiNote, midiVelocity,
            hammerFallback, hammerCursor);
        const NoiseStatistics keyRelease = eventNoiseFor_(
            SampleEventType::KeyRelease, midiNote, midiVelocity,
            keyReleaseFallback, keyReleaseCursor);
        voice.setNoiseStats(hammer, keyRelease, pedalFallback);
    }

    // Transparent block peak limiting protects WASAPI/VST float output from
    // overload without adding saturation harmonics. Gain reduction is
    // instantaneous at block boundaries; recovery is smoothed over 120 ms.
    void applyOutputLimiter_(float* left, float* right,
                             size_t nFrames) noexcept {
        if (!left || !right || nFrames == 0)
            return;

        constexpr float ceiling = 0.89125094f; // -1 dBFS
        float peak = 0.0f;
        for (size_t frame = 0; frame < nFrames; ++frame) {
            if (!std::isfinite(left[frame]))
                left[frame] = 0.0f;
            if (!std::isfinite(right[frame]))
                right[frame] = 0.0f;
            peak = std::max(peak, std::max(
                std::abs(left[frame]), std::abs(right[frame])));
        }

        const float targetGain = peak > ceiling
            ? ceiling / peak : 1.0f;
        if (targetGain < outputGain_) {
            outputGain_ = targetGain;
        } else {
            const float release = 1.0f - std::exp(
                -static_cast<float>(nFrames) /
                std::max(1.0f, sampleRate_ * 0.12f));
            outputGain_ += (targetGain - outputGain_) * release;
        }

        for (size_t frame = 0; frame < nFrames; ++frame) {
            left[frame] *= outputGain_;
            right[frame] *= outputGain_;
        }
    }

    void rebuildProfileKeyLookups_() noexcept {
        primarySourceKeyIndex_.fill(-1);
        for (auto& slot : micSourceKeyIndex_)
            slot.fill(-1);
        if (!profile_)
            return;

        const int availableKeys = std::clamp(profile_->numKeys, 1,
                                             static_cast<int>(kNumKeys));
        for (size_t targetIndex = 0; targetIndex < kNumKeys; ++targetIndex) {
            const int targetNote = kMidiNoteMin + static_cast<int>(targetIndex);
            int bestDistance = std::numeric_limits<int>::max();
            for (int candidate = 0; candidate < availableKeys; ++candidate) {
                if (profile_->keys[static_cast<size_t>(candidate)].partials.empty())
                    continue;
                const int candidateNote = profile_->lowestMidiNote + candidate;
                const int distance = std::abs(candidateNote - targetNote);
                if (distance < bestDistance) {
                    bestDistance = distance;
                    primarySourceKeyIndex_[targetIndex] =
                        static_cast<int16_t>(candidate);
                }
            }

            for (size_t mic = 0; mic < kMaxMicSlots; ++mic) {
                bestDistance = std::numeric_limits<int>::max();
                for (int candidate = 0; candidate < availableKeys; ++candidate) {
                    if (profile_->micKeys[mic][static_cast<size_t>(candidate)]
                            .partials.empty())
                        continue;
                    const int candidateNote = profile_->lowestMidiNote + candidate;
                    const int distance = std::abs(candidateNote - targetNote);
                    if (distance < bestDistance) {
                        bestDistance = distance;
                        micSourceKeyIndex_[mic][targetIndex] =
                            static_cast<int16_t>(candidate);
                    }
                }
            }
        }
    }

    static float pitchRatioForNotes_(int sourceNote, int targetNote) noexcept {
        if (sourceNote == targetNote)
            return 1.0f;
        return midiNoteToHz(targetNote) /
               std::max(1.0f, midiNoteToHz(sourceNote));
    }

    static void copyKeyProfileInto_(const KeyProfile& source,
                                    KeyProfile& destination,
                                    float pitchRatio = 1.0f) {
        destination.fundamentalHz =
            std::max(1.0f, source.fundamentalHz) * pitchRatio;
        destination.inharmonicityB = source.inharmonicityB;
        destination.numStrings = source.numStrings;
        destination.stringDetuneCents = source.stringDetuneCents;
        destination.decay = source.decay;
        destination.residual = source.residual;
        destination.hammer = source.hammer;
        destination.onsetDelayMs = source.onsetDelayMs;
        destination.attackTime = source.attackTime;
        destination.releaseTime = source.releaseTime;
        destination.keyOffNoiseGain = source.keyOffNoiseGain;
        destination.confidence = source.confidence;
        destination.hasMeasuredAttackTiming = source.hasMeasuredAttackTiming;
        destination.hasMeasuredVelocityTake = false;

        const size_t partialCount = std::min(source.partials.size(),
                                             kMaxPartialsPerVoice);
        destination.partials.assign(source.partials.begin(),
                                    source.partials.begin() + partialCount);
        destination.unisonPartials.clear();
        if (source.unisonPartials.size() >= partialCount)
            destination.unisonPartials.assign(
                source.unisonPartials.begin(),
                source.unisonPartials.begin() + partialCount);
        destination.partialEnvelopes.clear();
        if (source.partialEnvelopes.size() >= partialCount)
            destination.partialEnvelopes.assign(
                source.partialEnvelopes.begin(),
                source.partialEnvelopes.begin() + partialCount);
        const size_t modeCount = std::min(source.bodyModes.size(), kMaxModes);
        destination.bodyModes.assign(source.bodyModes.begin(),
                                     source.bodyModes.begin() + modeCount);
        if (pitchRatio != 1.0f) {
            for (auto& mode : destination.bodyModes)
                mode.frequency *= pitchRatio;
        }
    }

    static const VelocityTakeProfile* selectVelocityTake_(
        const KeyVelocityTakes& takeSet, int midiVelocity,
        uint16_t& roundRobinCursor, bool advanceRoundRobin) noexcept {
        const auto& candidates = takeSet.takesForVelocity(midiVelocity);
        if (candidates.empty())
            return nullptr;
        const size_t selected = advanceRoundRobin
            ? static_cast<size_t>(roundRobinCursor++) % candidates.size()
            : 0;
        const size_t takeIndex = candidates[selected];
        return takeIndex < takeSet.takes.size()
            ? &takeSet.takes[takeIndex] : nullptr;
    }

    static float measuredVelocityGain_(
        const KeyVelocityTakes& takeSet,
        const VelocityTakeProfile& selected,
        int requestedVelocity) noexcept {
        // Build a fixed-size, allocation-free loudness curve from the measured
        // velocity Takes. Group round-robin recordings at the same representative
        // MIDI velocity so a change of selected Take at a layer boundary does not
        // reset its gain ramp.
        std::array<double, 127> logRmsSums{};
        std::array<uint32_t, 127> rmsCounts{};
        size_t anchorCount = 0;
        int firstAnchor = -1;

        for (const auto& take : takeSet.takes) {
            if (!std::isfinite(take.rmsLevel) || take.rmsLevel <= 1.0e-8f)
                continue;
            int center = 0;
            if (take.midiVelocity >= 1 && take.midiVelocity <= 127) {
                center = take.midiVelocity;
            } else if (take.velocityRangeKnown) {
                const int minimum =
                    std::clamp(take.midiVelocityMin, 1, 127);
                const int maximum =
                    std::clamp(take.midiVelocityMax, minimum, 127);
                center = (minimum + maximum) / 2;
            }
            if (center < 1 || center > 127)
                continue;

            const size_t index = static_cast<size_t>(center - 1);
            if (rmsCounts[index] == 0) {
                ++anchorCount;
                if (firstAnchor < 0)
                    firstAnchor = center;
                }
            logRmsSums[index] += std::log(
                static_cast<double>(take.rmsLevel));
            ++rmsCounts[index];
        }

        // Normalize against the strongest representative velocity
        // anchor (geometric mean across its round-robin Takes), not the
        // loudest individual recording. One unusually hot RR must not pull
        // the entire instrument's gain curve down by itself.
        double maximumRms = 0.0;
        for (size_t index = 0; index < rmsCounts.size(); ++index) {
            if (rmsCounts[index] == 0)
                continue;
            const double meanLogRms =
                logRmsSums[index] / static_cast<double>(rmsCounts[index]);
            const double meanRms = std::exp(meanLogRms);
            if (std::isfinite(meanRms))
                maximumRms = std::max(maximumRms, meanRms);
        }
        if (maximumRms <= 1.0e-8)
            return 1.0f;

        const int velocity = std::clamp(requestedVelocity, 1, 127);
        if (anchorCount < 2) {
            // A library with only one measured velocity anchor still needs a
            // continuous fallback response. Use the selected region's bounds
            // rather than pretending an unmeasured RMS curve exists.
            const int minimum =
                std::clamp(selected.midiVelocityMin, 1, 127);
            const int maximum =
                std::clamp(selected.midiVelocityMax, minimum, 127);
            const int center = selected.midiVelocity >= 1
                ? std::clamp(selected.midiVelocity, minimum, maximum)
                : (minimum + maximum) / 2;
            const float halfRange = std::max(
                1.0f, 0.5f * static_cast<float>(maximum - minimum));
            const float position = clamp(
                (static_cast<float>(velocity - center) / halfRange),
                -1.0f, 1.0f);
            const double selectedRelative =
                std::isfinite(selected.rmsLevel) && selected.rmsLevel > 1.0e-8f
                    ? static_cast<double>(selected.rmsLevel) / maximumRms
                    : 1.0;
            const double fallbackGain =
                std::pow(std::clamp(selectedRelative, 0.0, 1.0), 0.75) *
                std::pow(10.0, static_cast<double>(position) * (6.0 / 20.0));
            return clamp(static_cast<float>(fallbackGain), 0.12f, 2.0f);
        }

        int lowerAnchor = -1;
        int upperAnchor = -1;
        int firstTwo[2] = {-1, -1};
        int lastTwo[2] = {-1, -1};
        for (int center = 1; center <= 127; ++center) {
            if (rmsCounts[static_cast<size_t>(center - 1)] == 0)
                continue;
            if (firstTwo[0] < 0)
                firstTwo[0] = center;
            else if (firstTwo[1] < 0)
                firstTwo[1] = center;
            lastTwo[0] = lastTwo[1];
            lastTwo[1] = center;

            if (center <= velocity)
                lowerAnchor = center;
            if (center >= velocity && upperAnchor < 0)
                upperAnchor = center;
        }

        const auto meanLogRmsAt = [&](int center) noexcept {
            const size_t index = static_cast<size_t>(center - 1);
            return logRmsSums[index] /
                   static_cast<double>(rmsCounts[index]);
        };

        double targetLogRms = 0.0;
        if (lowerAnchor > 0 && lowerAnchor == upperAnchor) {
            targetLogRms = meanLogRmsAt(lowerAnchor);
        } else {
            int leftAnchor = lowerAnchor;
            int rightAnchor = upperAnchor;
            if (leftAnchor < 0) {
                leftAnchor = firstTwo[0];
                rightAnchor = firstTwo[1];
            } else if (rightAnchor < 0) {
                leftAnchor = lastTwo[0];
                rightAnchor = lastTwo[1];
            }

            if (leftAnchor <= 0 || rightAnchor <= leftAnchor) {
                // Defensive fallback for malformed or degenerate metadata.
                const int nearest = lowerAnchor > 0
                    ? lowerAnchor : (upperAnchor > 0 ? upperAnchor : firstAnchor);
                targetLogRms = meanLogRmsAt(nearest);
            } else {
                const double leftLog = meanLogRmsAt(leftAnchor);
                const double rightLog = meanLogRmsAt(rightAnchor);
                const double position =
                    static_cast<double>(velocity - leftAnchor) /
                    static_cast<double>(rightAnchor - leftAnchor);
                // Interpolate in log amplitude (dB) space. Extrapolating the
                // nearest segment at the ends keeps the response monotonic
                // beyond the first/last measured velocity center.
                targetLogRms =
                    leftLog + (rightLog - leftLog) * position;
            }
        }

        const double relativeRms = std::exp(targetLogRms) / maximumRms;
        const double gain = std::pow(
            std::max(0.0, relativeRms), 0.75);
        // Preserve the existing pianissimo floor and allow measured high-
        // velocity extrapolation up to +6 dB above the loudest Take anchor.
        return clamp(static_cast<float>(gain), 0.12f, 1.9952623f);
    }

    static void copyVelocityTakeInto_(
        const KeyProfile& base, const VelocityTakeProfile& take,
        const KeyVelocityTakes& takeSet, int sourceNote, int targetNote,
        int requestedVelocity, KeyProfile& destination) {
        const float pitchRatio = pitchRatioForNotes_(sourceNote, targetNote);
        copyKeyProfileInto_(base, destination, pitchRatio);

        if (!take.partials.empty()) {
            destination.partials.assign(
                take.partials.begin(),
                take.partials.begin() +
                    std::min(take.partials.size(), kMaxPartialsPerVoice));
        }
        destination.unisonPartials.clear();
        if (take.unisonPartials.size() >= destination.partials.size() &&
            !destination.partials.empty())
            destination.unisonPartials.assign(
                take.unisonPartials.begin(),
                take.unisonPartials.begin() + destination.partials.size());
        destination.partialEnvelopes.clear();
        if (take.partialEnvelopes.size() >= destination.partials.size() &&
            !destination.partials.empty())
            destination.partialEnvelopes.assign(
                take.partialEnvelopes.begin(),
                take.partialEnvelopes.begin() + destination.partials.size());
        if (!take.bodyModes.empty()) {
            destination.bodyModes.assign(
                take.bodyModes.begin(),
                take.bodyModes.begin() + std::min(take.bodyModes.size(), kMaxModes));
            for (auto& mode : destination.bodyModes)
                mode.frequency *= pitchRatio;
        }

        destination.fundamentalHz =
            std::max(1.0f, take.fundamentalHz) * pitchRatio;
        destination.inharmonicityB = take.inharmonicityB;
        // SFZ sample start latency and the measured amplitude-envelope attack
        // are independent properties. Keep both so the voice can wait for the
        // actual acoustic onset before beginning its attack ramp.
        destination.onsetDelayMs = clamp(
            std::isfinite(take.attackDelayMs) ? take.attackDelayMs : 0.0f,
            0.0f, 250.0f);
        destination.attackTime = clamp(
            std::isfinite(take.attackTime) ? take.attackTime : 0.005f,
            0.0005f, 1.0f);
        destination.releaseTime = take.releaseTime;
        destination.decay = take.decay;
        destination.residual = take.residual;
        destination.confidence = take.confidence;
        // A measured Take overrides the static anchor's timing
        // provenance; do not infer measurement from the base profile.
        destination.hasMeasuredAttackTiming = take.measured;
        destination.hasMeasuredVelocityTake = true;

        const float layerGain =
            measuredVelocityGain_(takeSet, take, requestedVelocity);
        for (auto& partial : destination.partials)
            partial.amplitude *= layerGain;
        for (auto& mode : destination.bodyModes)
            mode.gain *= layerGain;

        // The analyzer's per-band decay is more informative than the legacy
        // harmonic-number heuristic. Retain the existing partial estimate when
        // a band was not measurable; otherwise blend in the measured rate.
        double rateSum = 0.0;
        size_t measuredBandCount = 0;
        for (float rate : take.bandDecayRates) {
            if (std::isfinite(rate) && rate > 0.1f) {
                rateSum += rate;
                ++measuredBandCount;
            }
        }
        if (measuredBandCount > 0) {
            const float averageRate = static_cast<float>(
                rateSum / static_cast<double>(measuredBandCount));
            const float logRange = std::log(18000.0f / 30.0f);
            for (auto& partial : destination.partials) {
                const float frequency = std::max(
                    30.0f, destination.fundamentalHz * partial.frequencyRatio);
                const float normalized = clamp(
                    std::log(std::min(frequency, 18000.0f) / 30.0f) /
                        logRange,
                    0.0f, 0.9999f);
                const size_t band = std::min<size_t>(
                    7, static_cast<size_t>(normalized * 8.0f));
                const float measuredRate = take.bandDecayRates[band];
                if (std::isfinite(measuredRate) && measuredRate > 0.1f) {
                    const float differential = measuredRate - averageRate;
                    // The Take-level multi-stage envelope already carries the
                    // broadband decay. This lane should add only the measured
                    // frequency-dependent deviation from that average, not
                    // the legacy synthetic harmonic-number decay heuristic.
                    partial.decayRate = clamp(
                        0.1f + differential * 0.35f, 0.05f, 25.0f);
                }
            }
        }
    }

    bool copyPrimaryKeyForNote_(int midiNote, int midiVelocity,
                                KeyProfile& destination,
                                bool advanceRoundRobin) const {
        const size_t targetIndex = static_cast<size_t>(
            std::clamp(midiNote, kMidiNoteMin, kMidiNoteMax) - kMidiNoteMin);
        const int sourceIndex = primarySourceKeyIndex_[targetIndex];
        if (sourceIndex < 0)
            return false;

        const auto& base = profile_->keys[static_cast<size_t>(sourceIndex)];
        const int sourceNote = profile_->lowestMidiNote + sourceIndex;
        const auto& takeSet =
            profile_->keyVelocityTakes[static_cast<size_t>(sourceIndex)];
        const auto* take = selectVelocityTake_(
            takeSet, midiVelocity, primaryRoundRobinCursors_[targetIndex],
            advanceRoundRobin);
        if (take) {
            copyVelocityTakeInto_(base, *take, takeSet, sourceNote,
                                  midiNote, midiVelocity, destination);
        } else {
            copyKeyProfileInto_(
                base, destination, pitchRatioForNotes_(sourceNote, midiNote));
        }
        return true;
    }

    bool copyMicKeyForNote_(MicSlot slot, int midiNote, int midiVelocity,
                            KeyProfile& destination,
                            bool advanceRoundRobin) const {
        const size_t micIndex = static_cast<size_t>(slot);
        const size_t targetIndex = static_cast<size_t>(
            std::clamp(midiNote, kMidiNoteMin, kMidiNoteMax) - kMidiNoteMin);
        const int sourceIndex = micSourceKeyIndex_[micIndex][targetIndex];
        if (sourceIndex < 0)
            return false;

        const auto& base = profile_->micKeys[micIndex]
            [static_cast<size_t>(sourceIndex)];
        const int sourceNote = profile_->lowestMidiNote + sourceIndex;
        const auto& takeSet = profile_->micKeyVelocityTakes[micIndex]
            [static_cast<size_t>(sourceIndex)];
        const auto* take = selectVelocityTake_(
            takeSet, midiVelocity,
            roundRobinCursors_[micIndex][targetIndex],
            advanceRoundRobin);
        if (take) {
            copyVelocityTakeInto_(base, *take, takeSet, sourceNote,
                                  midiNote, midiVelocity, destination);
        } else {
            copyKeyProfileInto_(
                base, destination, pitchRatioForNotes_(sourceNote, midiNote));
        }
        return true;
    }

    void blendedKeyInto_(int midiNote, int midiVelocity,
                         KeyProfile& out, bool advanceRoundRobin,
                         KeyProfile* micScratch) const {
        if (!profile_) {
            out.partials.clear();
            out.bodyModes.clear();
            return;
        }

        if (!profile_->hasMicProfiles) {
            if (!copyPrimaryKeyForNote_(midiNote, midiVelocity,
                                        out, advanceRoundRobin)) {
                out.partials.clear();
                out.bodyModes.clear();
                return;
            }
            applyPerformanceScales_(out);
            return;
        }

        int selectedMicCount = 0;
        MicSlot selectedMic = MicSlot::Close;
        const MicSlot slots[4] = {
            MicSlot::Close, MicSlot::Player, MicSlot::Room, MicSlot::Ambient
        };
        for (MicSlot slot : slots) {
            if (micBlend_.weight(slot) >= 1.0e-4f) {
                ++selectedMicCount;
                selectedMic = slot;
            }
        }

        // A single selected microphone (the common factory-preset case) can
        // use its exact velocity Take and nearest measured pitch anchor. This
        // prevents measured Kawai layers from being replaced by the static
        // "best take" profile or by the unrelated default piano profile.
        if (selectedMicCount == 1) {
            if (copyMicKeyForNote_(selectedMic, midiNote, midiVelocity,
                                   out, advanceRoundRobin)) {
                applyPerformanceScales_(out);
                return;
            }
        }

        // When every selected microphone has a velocity Take for this
        // MIDI velocity, blend those Takes rather than silently reverting to
        // each mic's static "best" key profile. Incomplete velocity coverage
        // keeps the legacy static blend as a consistent fallback.
        bool allSelectedMicsHaveTakes =
            selectedMicCount > 1 && micScratch != nullptr;
        if (allSelectedMicsHaveTakes) {
            const size_t targetIndex = static_cast<size_t>(
                std::clamp(midiNote, kMidiNoteMin, kMidiNoteMax) -
                kMidiNoteMin);
            for (MicSlot slot : slots) {
                if (micBlend_.weight(slot) < 1.0e-4f)
                    continue;
                const size_t micIndex = static_cast<size_t>(slot);
                const int sourceIndex = micSourceKeyIndex_[micIndex][targetIndex];
                if (sourceIndex < 0) {
                    allSelectedMicsHaveTakes = false;
                    break;
                }
                const auto& takeSet = profile_->micKeyVelocityTakes[micIndex]
                    [static_cast<size_t>(sourceIndex)];
                const auto& candidates = takeSet.takesForVelocity(midiVelocity);
                const bool hasUsableTake = std::any_of(
                    candidates.begin(), candidates.end(),
                    [&](uint16_t takeIndex) {
                        return takeIndex < takeSet.takes.size() &&
                               !takeSet.takes[takeIndex].partials.empty();
                    });
                if (!hasUsableTake) {
                    allSelectedMicsHaveTakes = false;
                    break;
                }
            }
        }

        if (allSelectedMicsHaveTakes) {
            out.partials.clear();
            out.bodyModes.clear();
            float accumulatedWeight = 0.0f;
            double onsetDelaySum = 0.0;
            bool firstMic = true;

            for (MicSlot slot : slots) {
                const float weight = micBlend_.weight(slot);
                if (weight < 1.0e-4f)
                    continue;
                if (!copyMicKeyForNote_(slot, midiNote, midiVelocity,
                                        *micScratch, advanceRoundRobin) ||
                    !micScratch->hasMeasuredVelocityTake) {
                    allSelectedMicsHaveTakes = false;
                    break;
                }

                onsetDelaySum += static_cast<double>(
                    micScratch->onsetDelayMs) * weight;
                const bool micHasMeasuredAttack =
                    micScratch->hasMeasuredAttackTiming;
                if (firstMic) {
                    copyKeyProfileInto_(*micScratch, out);
                    for (auto& partial : out.partials)
                        partial.amplitude *= weight;
                    for (auto& mode : out.bodyModes)
                        mode.gain *= weight;
                    accumulatedWeight = weight;
                    firstMic = false;
                    continue;
                }

                const float combinedWeight = accumulatedWeight + weight;
                out.hasMeasuredAttackTiming =
                    out.hasMeasuredAttackTiming && micHasMeasuredAttack;
                out.fundamentalHz =
                    (out.fundamentalHz * accumulatedWeight +
                     micScratch->fundamentalHz * weight) / combinedWeight;
                out.inharmonicityB =
                    (out.inharmonicityB * accumulatedWeight +
                     micScratch->inharmonicityB * weight) / combinedWeight;
                out.attackTime =
                    (out.attackTime * accumulatedWeight +
                     micScratch->attackTime * weight) / combinedWeight;
                out.releaseTime =
                    (out.releaseTime * accumulatedWeight +
                     micScratch->releaseTime * weight) / combinedWeight;
                out.confidence =
                    (out.confidence * accumulatedWeight +
                     micScratch->confidence * weight) / combinedWeight;
                out.keyOffNoiseGain =
                    (out.keyOffNoiseGain * accumulatedWeight +
                     micScratch->keyOffNoiseGain * weight) / combinedWeight;

                // Take spectra from different microphone captures need not
                // have identical partial ordering or even identical measured
                // peaks. Merge by frequency, retaining distinct partials.
                // A multi-mic blend has no single valid per-string phase.
                out.unisonPartials.clear();
                out.partialEnvelopes.clear();
                for (const auto& sourcePartial : micScratch->partials) {
                    if (!std::isfinite(sourcePartial.frequencyRatio) ||
                        sourcePartial.frequencyRatio <= 0.0f ||
                        !std::isfinite(sourcePartial.amplitude) ||
                        sourcePartial.amplitude <= 0.0f)
                        continue;
                    const float sourceRatio =
                        std::max(0.01f, sourcePartial.frequencyRatio);
                    const float tolerance =
                        std::max(1.0e-4f, sourceRatio * 1.0e-3f);
                    auto match = std::find_if(
                        out.partials.begin(), out.partials.end(),
                        [&](const Partial& existing) {
                            return std::abs(existing.frequencyRatio -
                                            sourcePartial.frequencyRatio) <= tolerance;
                        });
                    const float weightedAmplitude =
                        sourcePartial.amplitude * weight;
                    if (match != out.partials.end()) {
                        match->amplitude += weightedAmplitude;
                    } else if (out.partials.size() < kMaxPartialsPerVoice) {
                        Partial distinct = sourcePartial;
                        distinct.amplitude = weightedAmplitude;
                        out.partials.push_back(distinct);
                    }
                }

                // Preserve microphone-specific body resonances without
                // duplicating modes that represent the same frequency.
                for (const auto& sourceMode : micScratch->bodyModes) {
                    if (!std::isfinite(sourceMode.frequency) ||
                        sourceMode.frequency <= 0.0f ||
                        !std::isfinite(sourceMode.gain))
                        continue;
                    const float tolerance =
                        std::max(3.0f, sourceMode.frequency * 0.002f);
                    auto match = std::find_if(
                        out.bodyModes.begin(), out.bodyModes.end(),
                        [&](const ModalResonatorParams& existing) {
                            return std::abs(existing.frequency -
                                            sourceMode.frequency) <= tolerance;
                        });
                    if (match != out.bodyModes.end()) {
                        match->gain += sourceMode.gain * weight;
                        match->q = (match->q * accumulatedWeight +
                                    sourceMode.q * weight) / combinedWeight;
                        match->decay = (match->decay * accumulatedWeight +
                                        sourceMode.decay * weight) / combinedWeight;
                    } else if (out.bodyModes.size() < kMaxModes) {
                        ModalResonatorParams distinct = sourceMode;
                        distinct.gain *= weight;
                        out.bodyModes.push_back(distinct);
                    }
                }
                accumulatedWeight = combinedWeight;
            }

            if (allSelectedMicsHaveTakes && !firstMic &&
                accumulatedWeight > 0.0f) {
                out.onsetDelayMs = static_cast<float>(
                    onsetDelaySum / static_cast<double>(accumulatedWeight));
                // Do not normalize the combined Take spectrum to unit energy:
                // copyVelocityTakeInto_ has already restored each measured
                // layer's relative RMS level. Unit-energy normalization here
                // would erase the soft/forte dynamic range.
                out.hasMeasuredVelocityTake = true;
                applyPerformanceScales_(out);
                return;
            }

            // A malformed/stale map must not leave a partially blended voice.
            out.partials.clear();
            out.unisonPartials.clear();
            out.partialEnvelopes.clear();
            out.bodyModes.clear();
        }

        // Multi-microphone blends without complete velocity coverage retain
        // the independent per-mic static profiles as a safe fallback. Merge
        // partials by actual frequency rather than vector position: different
        // microphones can report different peak counts and partial ordering.
        out.partials.clear();
        out.bodyModes.clear();
        float weightSum = 0.0f;
        for (MicSlot slot : slots) {
            const float weight = micBlend_.weight(slot);
            if (weight < 1.0e-4f)
                continue;
            const size_t targetIndex = static_cast<size_t>(
                std::clamp(midiNote, kMidiNoteMin, kMidiNoteMax) -
                kMidiNoteMin);
            const int sourceIndex =
                micSourceKeyIndex_[static_cast<size_t>(slot)][targetIndex];
            if (sourceIndex < 0)
                continue;
            const auto& source = profile_->micKeys[static_cast<size_t>(slot)]
                [static_cast<size_t>(sourceIndex)];
            const float sourcePitchRatio = pitchRatioForNotes_(
                profile_->lowestMidiNote + sourceIndex, midiNote);
            const float sourceFundamental =
                std::max(1.0f, source.fundamentalHz) * sourcePitchRatio;
            if (weightSum <= 0.0f) {
                copyKeyProfileInto_(source, out, sourcePitchRatio);
                for (auto& partial : out.partials)
                    partial.amplitude *= weight;
                for (auto& mode : out.bodyModes)
                    mode.gain *= weight;
                weightSum = weight;
                continue;
            }

            const float combinedWeight = weightSum + weight;
            const float previousFundamental =
                std::max(1.0f, out.fundamentalHz);
            const float blendedFundamental =
                (previousFundamental * weightSum +
                 sourceFundamental * weight) / combinedWeight;
            const float previousFrequencyScale =
                previousFundamental / std::max(1.0f, blendedFundamental);
            for (auto& partial : out.partials)
                partial.frequencyRatio *= previousFrequencyScale;
            out.fundamentalHz = blendedFundamental;

            out.inharmonicityB =
                (out.inharmonicityB * weightSum +
                 source.inharmonicityB * weight) / combinedWeight;
            out.attackTime =
                (out.attackTime * weightSum +
                 source.attackTime * weight) / combinedWeight;
            out.onsetDelayMs =
                (out.onsetDelayMs * weightSum +
                 source.onsetDelayMs * weight) / combinedWeight;
            out.releaseTime =
                (out.releaseTime * weightSum +
                 source.releaseTime * weight) / combinedWeight;
            out.confidence =
                (out.confidence * weightSum +
                 source.confidence * weight) / combinedWeight;
            out.keyOffNoiseGain =
                (out.keyOffNoiseGain * weightSum +
                 source.keyOffNoiseGain * weight) / combinedWeight;
            out.hasMeasuredAttackTiming =
                out.hasMeasuredAttackTiming && source.hasMeasuredAttackTiming;

            for (const auto& sourcePartial : source.partials) {
                if (!std::isfinite(sourcePartial.frequencyRatio) ||
                    sourcePartial.frequencyRatio <= 0.0f ||
                    !std::isfinite(sourcePartial.amplitude) ||
                    sourcePartial.amplitude <= 0.0f)
                    continue;
                const float sourceFrequency =
                    sourceFundamental * sourcePartial.frequencyRatio;
                const float sourceRatio =
                    sourceFrequency / std::max(1.0f, blendedFundamental);
                auto match = std::find_if(
                    out.partials.begin(), out.partials.end(),
                    [&](const Partial& existing) {
                        if (!std::isfinite(existing.frequencyRatio) ||
                            existing.frequencyRatio <= 0.0f)
                            return false;
                        const float existingFrequency =
                            blendedFundamental * existing.frequencyRatio;
                        const float tolerance = std::max(
                            0.1f, sourceFrequency * 0.001f);
                        return std::abs(existingFrequency - sourceFrequency) <=
                               tolerance;
                    });
                const float incomingAmplitude =
                    sourcePartial.amplitude * weight;
                if (match != out.partials.end()) {
                    const float previousAmplitude =
                        std::max(0.0f, match->amplitude);
                    const float previousPhase = std::isfinite(match->phase)
                        ? match->phase : 0.0f;
                    const float sourcePhase = std::isfinite(sourcePartial.phase)
                        ? sourcePartial.phase : 0.0f;
                    const float real =
                        previousAmplitude * std::cos(previousPhase) +
                        incomingAmplitude * std::cos(sourcePhase);
                    const float imaginary =
                        previousAmplitude * std::sin(previousPhase) +
                        incomingAmplitude * std::sin(sourcePhase);
                    match->amplitude = std::sqrt(
                        real * real + imaginary * imaginary);
                    match->phase = std::atan2(imaginary, real);
                    match->decayRate =
                        (match->decayRate * weightSum +
                         sourcePartial.decayRate * weight) / combinedWeight;
                    match->bandwidth =
                        (match->bandwidth * weightSum +
                         sourcePartial.bandwidth * weight) / combinedWeight;
                    match->confidence =
                        (match->confidence * weightSum +
                         sourcePartial.confidence * weight) / combinedWeight;
                } else if (out.partials.size() < kMaxPartialsPerVoice) {
                    Partial distinct = sourcePartial;
                    distinct.frequencyRatio = sourceRatio;
                    distinct.amplitude = incomingAmplitude;
                    out.partials.push_back(distinct);
                }
            }

            for (const auto& sourceMode : source.bodyModes) {
                if (!std::isfinite(sourceMode.frequency) ||
                    sourceMode.frequency <= 0.0f ||
                    !std::isfinite(sourceMode.gain))
                    continue;
                const float sourceFrequency =
                    sourceMode.frequency * sourcePitchRatio;
                const float tolerance = std::max(
                    3.0f, sourceFrequency * 0.002f);
                auto mode = std::find_if(
                    out.bodyModes.begin(), out.bodyModes.end(),
                    [&](const ModalResonatorParams& existing) {
                        return std::abs(existing.frequency - sourceFrequency) <=
                               tolerance;
                    });
                if (mode != out.bodyModes.end()) {
                    mode->gain += sourceMode.gain * weight;
                    mode->q = (mode->q * weightSum +
                               sourceMode.q * weight) / combinedWeight;
                    mode->decay = (mode->decay * weightSum +
                                   sourceMode.decay * weight) / combinedWeight;
                } else if (out.bodyModes.size() < kMaxModes) {
                    ModalResonatorParams distinct = sourceMode;
                    distinct.frequency = sourceFrequency;
                    distinct.gain *= weight;
                    out.bodyModes.push_back(distinct);
                }
            }

            const int previousStageCount = std::clamp(
                out.decay.numStages, 0,
                static_cast<int>(out.decay.stages.size()));
            const int sourceStageCount = std::clamp(
                source.decay.numStages, 0,
                static_cast<int>(source.decay.stages.size()));
            const int mergedStageCount =
                std::max(previousStageCount, sourceStageCount);
            for (int stageIndex = 0;
                 stageIndex < mergedStageCount; ++stageIndex) {
                auto& destinationStage =
                    out.decay.stages[static_cast<size_t>(stageIndex)];
                if (stageIndex < previousStageCount &&
                    stageIndex < sourceStageCount) {
                    const auto& sourceStage =
                        source.decay.stages[static_cast<size_t>(stageIndex)];
                    destinationStage.timeSeconds =
                        (destinationStage.timeSeconds * weightSum +
                         sourceStage.timeSeconds * weight) / combinedWeight;
                    destinationStage.rate =
                        (destinationStage.rate * weightSum +
                         sourceStage.rate * weight) / combinedWeight;
                } else if (stageIndex >= previousStageCount) {
                    destinationStage =
                        source.decay.stages[static_cast<size_t>(stageIndex)];
                }
            }
            out.decay.numStages = mergedStageCount;
            if (out.hasMeasuredAttackTiming && mergedStageCount > 0) {
                const float timingDelta =
                    out.attackTime - out.decay.stages[0].timeSeconds;
                if (std::isfinite(timingDelta)) {
                    for (int stageIndex = 0;
                         stageIndex < mergedStageCount; ++stageIndex) {
                        auto& stage =
                            out.decay.stages[static_cast<size_t>(stageIndex)];
                        stage.timeSeconds = std::max(
                            0.0f, stage.timeSeconds + timingDelta);
                    }
                }
            }
            weightSum = combinedWeight;
        }

        // A blended multi-mic spectrum has no single microphone-specific
        // partial phase or time-envelope curve. Keep the mixed spectrum on
        // the established broadband/exponential model only.
        out.unisonPartials.clear();
        out.partialEnvelopes.clear();
        if (out.partials.empty()) {
            if (!copyPrimaryKeyForNote_(midiNote, midiVelocity,
                                        out, advanceRoundRobin))
                copyKeyProfileInto_(profile_->getKey(midiNote), out);
        }
        applyPerformanceScales_(out);
    }

    static void setAttackTimePreservingDecayOffset_(
        KeyProfile& key, float nextAttackTime) noexcept {
        const float previousAttackTime = std::isfinite(key.attackTime)
            ? key.attackTime : 0.005f;
        const float next = clamp(
            std::isfinite(nextAttackTime) ? nextAttackTime : previousAttackTime,
            0.0005f, 1.0f);
        const float offsetDelta = next - previousAttackTime;
        if (key.hasMeasuredAttackTiming &&
            key.decay.numStages > 0 &&
            std::isfinite(offsetDelta) &&
            std::abs(offsetDelta) > 1.0e-8f) {
            const int count = std::clamp(
                key.decay.numStages, 0,
                static_cast<int>(key.decay.stages.size()));
            for (int index = 0; index < count; ++index) {
                auto& stage = key.decay.stages[static_cast<size_t>(index)];
                if (std::isfinite(stage.timeSeconds))
                    stage.timeSeconds = std::max(
                        0.0f, stage.timeSeconds + offsetDelta);
            }
        }
        key.attackTime = next;
    }

    void applyPerformanceScales_(KeyProfile& key) const noexcept {
        setAttackTimePreservingDecayOffset_(
            key, key.attackTime * attackScale_);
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
            const float attackScaleAtStart = std::max(
                attackScaleAtVoiceStart_[voice], 1.0e-4f);
            setAttackTimePreservingDecayOffset_(
                voiceKeys_[voice],
                baseAttackTime_[voice] * attackScale_ / attackScaleAtStart);
            const float releaseScaleAtStart = std::max(
                releaseScaleAtVoiceStart_[voice], 1.0e-4f);
            voiceKeys_[voice].releaseTime = clamp(
                baseReleaseTime_[voice] * releaseScale_ /
                    releaseScaleAtStart,
                0.01f, 10.0f);
            voices_[voice].refreshEnvelopeCoefficients();
        }
    }

    void ensureRenderer_() {
        if (renderer_) return;
        ParallelRenderConfig config;
        // The real-time renderer uses persistent workers, fixed buffers, and
        // atomic generation handoff instead of queue/mutex job submission.
        config.minVoicesForParallel = 12;
        config.useParallel = true;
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
    static bool hasUsableSympatheticPartials_(const KeyProfile& key) noexcept {
        if (!std::isfinite(key.fundamentalHz) || key.fundamentalHz <= 0.0f)
            return false;
        for (const auto& partial : key.partials) {
            if (std::isfinite(partial.frequencyRatio) &&
                partial.frequencyRatio >= 0.5f &&
                partial.frequencyRatio <= 48.0f &&
                std::isfinite(partial.amplitude) &&
                partial.amplitude > 0.0f &&
                std::isfinite(partial.confidence) &&
                partial.confidence >= 0.05f)
                return true;
        }
        return false;
    }

    static size_t sympatheticFundamentalPartialIndex_(
        const KeyProfile& key) noexcept {
        size_t bestIndex = key.partials.size();
        float bestRatioError = std::numeric_limits<float>::max();
        for (size_t index = 0; index < key.partials.size(); ++index) {
            const auto& partial = key.partials[index];
            if (!std::isfinite(partial.frequencyRatio) ||
                partial.frequencyRatio < 0.85f ||
                partial.frequencyRatio > 1.15f ||
                !std::isfinite(partial.amplitude) || partial.amplitude <= 0.0f ||
                !std::isfinite(partial.decayRate) ||
                partial.decayRate < 0.05f || partial.decayRate > 120.0f ||
                !std::isfinite(partial.confidence) || partial.confidence < 0.05f)
                continue;
            const float ratioError = std::abs(partial.frequencyRatio - 1.0f);
            if (ratioError < bestRatioError) {
                bestRatioError = ratioError;
                bestIndex = index;
            }
        }
        return bestIndex;
    }

    static float sympatheticDecayForKey_(const KeyProfile& key) noexcept {
        // Prefer the measured fundamental partial; its decay is more
        // representative of the open string than an upper harmonic.
        const size_t fundamentalIndex =
            sympatheticFundamentalPartialIndex_(key);
        if (fundamentalIndex < key.partials.size())
            return key.partials[fundamentalIndex].decayRate;

        // Sparse profiles may not contain a separable fundamental partial.
        // Use the first measured broadband envelope stage when reliable.
        if (key.decay.numStages > 0) {
            const float measuredRate = key.decay.stages[0].rate;
            if (std::isfinite(measuredRate) &&
                measuredRate >= 0.05f && measuredRate <= 120.0f)
                return measuredRate;
        }
        return 4.0f;
    }

    static int sympatheticStringCount_(
        const KeyProfile& key,
        size_t fundamentalIndex,
        const UnisonPartialPhasors*& phasors) noexcept {
        phasors = nullptr;
        if (fundamentalIndex < key.partials.size()) {
            phasors = StringExcitationModel::resolvePartialPhasors(
                key, fundamentalIndex);
        }
        if (phasors)
            return std::clamp<int>(phasors->stringCount, 1, 3);

        const int candidateCount = std::clamp(key.numStrings, 1, 3);
        if (candidateCount <= 1)
            return 1;

        // If phase decomposition is not confident, only expand to separate
        // strings when the independent measured tuning offsets are distinct.
        // A default all-zero detune map is a single composite resonance.
        for (int stringIndex = 1; stringIndex < candidateCount; ++stringIndex) {
            if (!std::isfinite(key.stringDetuneCents[stringIndex]) ||
                !std::isfinite(key.stringDetuneCents[0]))
                continue;
            if (std::abs(key.stringDetuneCents[stringIndex] -
                         key.stringDetuneCents[0]) >= 0.05f)
                return candidateCount;
        }
        return 1;
    }

    void updateSympatheticFromProfile() {
        if (!profile_) {
            // Never leave a previous profile's resonators sounding after the
            // profile has been detached.
            sympathetic_.setPedalAmount(0.0f);
            sympathetic_.reset();
            sympatheticFrequencies_.clear();
            sympatheticDecayRates_.clear();
            sympatheticMidiNotes_.clear();
            sympatheticStringIndices_.clear();
            sympatheticStringGains_.clear();
            return;
        }

        // The sympathetic bank is inaudible with the pedal up. Defer its
        // expensive frequency/coefficients rebuild until the pedal is pressed;
        // setSustainPedal() calls this again after updating the pedal state.
        if (sustainPedal_ < 0.01f)
            return;

        sympatheticFrequencies_.clear();
        sympatheticDecayRates_.clear();
        sympatheticMidiNotes_.clear();
        sympatheticStringIndices_.clear();
        sympatheticStringGains_.clear();

        // A fully depressed sustain pedal lifts every damper. Register each
        // measured open string, retaining the unison detuning and per-string
        // amplitude weights whenever their decomposition is trustworthy.
        // Iterate the fixed profile array directly so malformed numKeys
        // metadata can never index beyond its 88 stored key records.
        const int keyCount = std::clamp(
            profile_->numKeys, 0, static_cast<int>(kNumKeys));
        for (int keyIndex = 0;
             keyIndex < keyCount &&
             sympatheticFrequencies_.size() < SympatheticResonance::kMaxSympathetic;
             ++keyIndex) {
            const int midiNote = profile_->lowestMidiNote + keyIndex;
            if (midiNote < kMidiNoteMin || midiNote > kMidiNoteMax)
                continue;
            const auto& key = profile_->keys[static_cast<size_t>(keyIndex)];
            if (!hasUsableSympatheticPartials_(key) ||
                key.fundamentalHz < 20.0f ||
                key.fundamentalHz >= sampleRate_ * 0.49f)
                continue;

            const size_t fundamentalIndex =
                sympatheticFundamentalPartialIndex_(key);
            const UnisonPartialPhasors* phasors = nullptr;
            const int stringCount = sympatheticStringCount_(
                key, fundamentalIndex, phasors);
            const float fallbackStringGain = 1.0f /
                std::sqrt(static_cast<float>(stringCount));
            for (int stringIndex = 0;
                 stringIndex < stringCount &&
                 sympatheticFrequencies_.size() <
                    SympatheticResonance::kMaxSympathetic;
                 ++stringIndex) {
                float frequency = StringExcitationModel::frequencyWithDetuning(
                    key.fundamentalHz, key.stringDetuneCents[stringIndex]);
                if (phasors && fundamentalIndex < key.partials.size()) {
                    // Per-partial phasor ratios are the direct measured string
                    // frequencies. Preserve them instead of collapsing the
                    // detuned unison back to a single center frequency.
                    frequency = key.fundamentalHz *
                        key.partials[fundamentalIndex].frequencyRatio *
                        phasors->frequencyRatios[stringIndex];
                }
                if (!std::isfinite(frequency) ||
                    frequency < 20.0f ||
                    frequency >= sampleRate_ * 0.49f)
                    continue;

                const float stringGain = phasors
                    ? phasors->amplitudeWeights[stringIndex]
                    : fallbackStringGain;
                sympatheticMidiNotes_.push_back(midiNote);
                sympatheticFrequencies_.push_back(frequency);
                sympatheticDecayRates_.push_back(
                    sympatheticDecayForKey_(key));
                sympatheticStringIndices_.push_back(stringIndex);
                sympatheticStringGains_.push_back(stringGain);
            }
        }
        sympathetic_.setPedalAmount(sustainPedal_);
        sympathetic_.updateOpenStrings(
            sympatheticFrequencies_, sympatheticDecayRates_,
            sympatheticMidiNotes_, sympatheticStringIndices_,
            sympatheticStringGains_,
            profile_->pedal.sympatheticGain * sympatheticGainScale_);
    }

    void exciteSympatheticFromActiveVoices_() noexcept {
        if (!voices_ || !voiceKeys_ || sustainPedal_ < 0.01f)
            return;
        for (size_t voice = 0; voice < maxVoices_; ++voice) {
            if (!voices_[voice].isActive())
                continue;
            sympathetic_.injectFromPartials(
                voiceKeys_[voice], voices_[voice].midiNote(),
                voices_[voice].fundamentalHz(),
                voices_[voice].currentEnergy());
        }
    }

    std::unique_ptr<Voice[]> voices_;
    std::unique_ptr<KeyProfile[]> voiceKeys_;
    std::array<int16_t, kNumKeys> primarySourceKeyIndex_{};
    std::array<std::array<int16_t, kNumKeys>, kMaxMicSlots>
        micSourceKeyIndex_{};
    mutable std::array<uint16_t, kNumKeys> primaryRoundRobinCursors_{};
    mutable std::array<std::array<uint16_t, kNumKeys>, kMaxMicSlots>
        roundRobinCursors_{};
    std::array<uint32_t, kNumKeys> hammerEventTakeCursors_{};
    std::array<uint32_t, kNumKeys> keyReleaseEventTakeCursors_{};
    std::unique_ptr<EventTakeIndices> eventTakeIndices_;
    SympatheticResonance sympathetic_;
    const InstrumentProfile* profile_ = nullptr;
    MicBlendSettings micBlend_{};
    std::array<bool, 128> heldNotes_{};
    std::array<bool, kMaxPolyphony> sustainHeldVoices_{};
    std::array<float, kMaxPolyphony> sustainReleaseVelocity_{};
    std::array<float, kMaxPolyphony> baseAttackTime_{};
    std::array<float, kMaxPolyphony> baseReleaseTime_{};
    std::array<float, kMaxPolyphony> attackScaleAtVoiceStart_{};
    std::array<float, kMaxPolyphony> releaseScaleAtVoiceStart_{};
    std::vector<float> sympatheticFrequencies_;
    std::vector<float> sympatheticDecayRates_;
    std::vector<int> sympatheticMidiNotes_;
    std::vector<int> sympatheticStringIndices_;
    std::vector<float> sympatheticStringGains_;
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
    // Leave measured tuning authoritative; no global sharp offset by default.
    float detuneCents_ = 0.0f;
    float resonanceScale_ = 1.0f;
    float hammerNoiseGain_ = 1.0f;
    float mechanicalNoiseGain_ = 1.0f;
    float stereoWidth_ = 0.75f;
    float sustainPedal_ = 0.0f;
    float outputGain_ = 1.0f;

    std::vector<size_t> activeIdx_;
    KeyProfile micBlendScratch_;
    std::unique_ptr<ParallelVoiceRenderer> renderer_;
};

} // namespace sfs
