#pragma once

#include "Core/Types.hpp"
#include "DSP/ComplexResonator.hpp"
#include "StringExcitation.hpp"
#include <array>
#include <memory>
#include <vector>

namespace sfs {

// Models sympathetic string resonance when sustain pedal is down.
// Simplified: a bank of lightly damped resonators tuned to other open strings.
class SympatheticResonance {
public:
    static constexpr size_t kMaxSympathetic =
        kNumKeys * StringExcitationModel::kMaximumStrings;

    void prepare(float sampleRate) {
        sampleRate_ = std::isfinite(sampleRate) && sampleRate > 1.0f
            ? std::clamp(sampleRate, 8000.0f, 384000.0f) : 48000.0f;
        if (!resonators_)
            resonators_ = std::make_unique<ComplexResonator[]>(kMaxSympathetic);
        if (!scratchResonators_)
            scratchResonators_ =
                std::make_unique<ComplexResonator[]>(kMaxSympathetic);
        for (size_t i = 0; i < kMaxSympathetic; ++i)
            resonators_[i].reset();
        frequencies_.fill(0.0f);
        decayRates_.fill(kFallbackDecayRate);
        midiNotes_.fill(-1);
        stringIndices_.fill(0);
        stringGains_.fill(1.0f);
        isRinging_.fill(false);
        ringingCount_ = 0;
        active_ = 0;
    }

    // Compatibility path for older callers without measured per-key damping.
    // The fallback is intentionally finite and damped, never an almost
    // undamped 0.15/s resonator that can ring as a narrow synthetic whistle.
    void updateOpenStrings(const std::vector<float>& frequenciesHz, float gain) {
        updateOpenStrings_(frequenciesHz, nullptr, nullptr, nullptr,
                           nullptr, gain);
    }

    // Decay rates are the measured 1/s damping of each key's fundamental
    // partial. When a profile update changes damping but not pitch, the
    // resonator pole is updated in place so its existing phase/energy survives.
    void updateOpenStrings(const std::vector<float>& frequenciesHz,
                           const std::vector<float>& decayRatesPerSecond,
                           float gain) {
        updateOpenStrings_(frequenciesHz, &decayRatesPerSecond, nullptr,
                           nullptr, nullptr, gain);
    }

    // The MIDI identity keeps each measured string tied to its key when a
    // profile is refreshed; frequency matching remains the compatibility
    // fallback for callers that do not supply key numbers.
    void updateOpenStrings(const std::vector<float>& frequenciesHz,
                           const std::vector<float>& decayRatesPerSecond,
                           const std::vector<int>& midiNotes,
                           float gain) {
        updateOpenStrings_(frequenciesHz, &decayRatesPerSecond,
                           &midiNotes, nullptr, nullptr, gain);
    }

    // Full per-string overload. Each open unison string has a distinct
    // measured tuning and a linear amplitude weight whose squared sum is one.
    void updateOpenStrings(const std::vector<float>& frequenciesHz,
                           const std::vector<float>& decayRatesPerSecond,
                           const std::vector<int>& midiNotes,
                           const std::vector<int>& stringIndices,
                           const std::vector<float>& stringGains,
                           float gain) {
        updateOpenStrings_(frequenciesHz, &decayRatesPerSecond,
                           &midiNotes, &stringIndices, &stringGains, gain);
    }

    void setPedalAmount(float amount) noexcept { // 0..1
        const float nextAmount = clamp(amount, 0.0f, 1.0f);
        // With the pedal up, process() is muted and the bank does not advance.
        // Clear its frozen state on release so pressing the pedal later cannot
        // resurrect an old resonance tail.
        if (pedal_ >= 0.01f && nextAmount < 0.01f)
            reset();
        pedal_ = nextAmount;
    }

    // Legacy broad excitation retained for compatibility. VoiceManager uses
    // injectFromPartials() so only strings aligned with a measured source
    // partial receive energy.
    void inject(float energy) noexcept {
        if (pedal_ < 0.01f || !std::isfinite(energy) || energy <= 0.0f)
            return;
        const float impulse = energy * pedal_ * 0.02f;
        for (size_t i = 0; i < active_; ++i) {
            resonators_[i].excite(impulse);
            markRinging_(i);
        }
    }

    // Couple one note-on event to open strings whose measured fundamental
    // matches a partial of the played key. Each target is excited once by its
    // closest valid partial; no per-block DC-like reinjection is performed.
    void injectFromPartials(const KeyProfile& source,
                            int sourceMidiNote,
                            float actualFundamentalHz,
                            float sourceEnergy) noexcept {
        if (pedal_ < 0.01f || active_ == 0 ||
            !std::isfinite(actualFundamentalHz) ||
            actualFundamentalHz < 20.0f ||
            !std::isfinite(sourceEnergy) || sourceEnergy <= 0.0f)
            return;

        constexpr float kMatchToleranceRatio = 0.00463f; // approximately 8 cents
        const float excitationScale = sourceEnergy * pedal_ * 0.02f;
        for (size_t target = 0; target < active_; ++target) {
            if (midiNotes_[target] == sourceMidiNote)
                continue; // the played unison is rendered by its own voice

            const float targetHz = frequencies_[target];
            const float toleranceHz =
                std::max(0.25f, targetHz * kMatchToleranceRatio);
            float bestErrorHz = toleranceHz + 1.0f;
            float bestPartialLevel = 0.0f;
            float bestPhase = 0.0f;

            for (size_t partialIndex = 0;
                 partialIndex < source.partials.size(); ++partialIndex) {
                const auto& partial = source.partials[partialIndex];
                if (!std::isfinite(partial.frequencyRatio) ||
                    partial.frequencyRatio < 0.5f ||
                    partial.frequencyRatio > 48.0f ||
                    !std::isfinite(partial.amplitude) ||
                    partial.amplitude <= 0.0f ||
                    !std::isfinite(partial.phase) ||
                    !std::isfinite(partial.confidence) ||
                    partial.confidence < 0.05f)
                    continue;

                const auto* sourcePhasors =
                    StringExcitationModel::resolvePartialPhasors(
                        source, partialIndex);
                const size_t sourceStringCount = sourcePhasors
                    ? static_cast<size_t>(sourcePhasors->stringCount) : 1u;

                for (size_t sourceString = 0;
                     sourceString < sourceStringCount; ++sourceString) {
                    const float stringFrequencyRatio = sourcePhasors
                        ? sourcePhasors->frequencyRatios[sourceString] : 1.0f;
                    const float sourceStringWeight = sourcePhasors
                        ? sourcePhasors->amplitudeWeights[sourceString] : 1.0f;
                    const float sourcePhase = sourcePhasors
                        ? sourcePhasors->phaseRadians[sourceString] : partial.phase;
                    const float phasorConfidence = sourcePhasors
                        ? sourcePhasors->confidence : 1.0f;
                    const float partialHz = actualFundamentalHz *
                        partial.frequencyRatio * stringFrequencyRatio;
                    if (!std::isfinite(partialHz))
                        continue;

                    const float errorHz = std::abs(partialHz - targetHz);
                    if (errorHz > toleranceHz || errorHz >= bestErrorHz)
                        continue;

                    bestErrorHz = errorHz;
                    bestPhase = sourcePhase;
                    bestPartialLevel =
                        std::clamp(partial.amplitude, 0.0f, 16.0f) *
                        std::clamp(partial.confidence, 0.0f, 1.0f) *
                        std::clamp(sourceStringWeight, 0.0f, 1.0f) *
                        std::clamp(phasorConfidence, 0.0f, 1.0f);
                }
            }

            const float impulse = excitationScale * bestPartialLevel;
            if (bestPartialLevel > 0.0f &&
                std::isfinite(impulse) && impulse > 0.0f)
            {
                resonators_[target].excite(impulse, bestPhase);
                markRinging_(target);
            }
        }
    }

    size_t activeCount() const noexcept { return active_; }

    float energyForMidiNote(int midiNote) const noexcept {
        float energy = 0.0f;
        for (size_t i = 0; i < active_; ++i)
            if (midiNotes_[i] == midiNote)
                energy += resonators_[i].energy();
        return energy;
    }

    float energyForMidiNoteString(int midiNote, int stringIndex) const noexcept {
        for (size_t i = 0; i < active_; ++i)
            if (midiNotes_[i] == midiNote &&
                stringIndices_[i] == stringIndex)
                return resonators_[i].energy();
        return 0.0f;
    }

    float frequencyForMidiNote(int midiNote) const noexcept {
        return frequencyForMidiNoteString(midiNote, 0);
    }

    float frequencyForMidiNoteString(int midiNote,
                                     int stringIndex) const noexcept {
        for (size_t i = 0; i < active_; ++i)
            if (midiNotes_[i] == midiNote &&
                stringIndices_[i] == stringIndex)
                return frequencies_[i];
        return 0.0f;
    }

    // Only advance strings that have actually received sympathetic energy.
    // The open-string registry can contain up to 264 resonators, but sparse
    // passages usually ring only a handful of them.
    size_t activeResonatingStrings() const noexcept { return ringingCount_; }

    float process() noexcept {
        if (pedal_ < 0.01f || ringingCount_ == 0)
            return 0.0f;
        float sum = 0.0f;
        size_t cursor = 0;
        while (cursor < ringingCount_) {
            const size_t index = ringingIndices_[cursor];
            sum += resonators_[index].process();
            if (resonators_[index].energy() < kSilenceEnergyThreshold) {
                resonators_[index].reset();
                isRinging_[index] = false;
                ringingIndices_[cursor] = ringingIndices_[--ringingCount_];
            } else {
                ++cursor;
            }
        }
        return sum * pedal_;
    }

    void reset() noexcept {
        if (!resonators_)
            return;
        for (size_t i = 0; i < active_; ++i)
            resonators_[i].reset();
        isRinging_.fill(false);
        ringingCount_ = 0;
    }

private:
    static constexpr float kFallbackDecayRate = 4.0f;
    static constexpr float kSilenceEnergyThreshold = 1.0e-18f;

    void markRinging_(size_t index) noexcept {
        if (index >= active_ || isRinging_[index] ||
            ringingCount_ >= kMaxSympathetic)
            return;
        isRinging_[index] = true;
        ringingIndices_[ringingCount_++] = index;
    }

    static float sanitizeDecayRate_(float value) noexcept {
        // Measured piano partial decay rates are accepted only in the range
        // supported by the analysis pipeline. Invalid/undamped fits use a
        // conservative fallback rather than a near-infinite ringing tail.
        return std::isfinite(value) && value >= 0.05f && value <= 120.0f
            ? std::clamp(value, 0.05f, 120.0f) : kFallbackDecayRate;
    }

    void updateOpenStrings_(
        const std::vector<float>& frequenciesHz,
        const std::vector<float>* decayRatesPerSecond,
        const std::vector<int>* midiNotes,
        const std::vector<int>* stringIndices,
        const std::vector<float>* stringGains,
        float gain) {
        std::array<float, kMaxSympathetic> nextFrequencies{};
        std::array<float, kMaxSympathetic> nextDecayRates{};
        std::array<int, kMaxSympathetic> nextMidiNotes{};
        std::array<int, kMaxSympathetic> nextStringIndices{};
        std::array<float, kMaxSympathetic> nextStringGains{};
        nextMidiNotes.fill(-1);
        nextStringIndices.fill(0);
        nextStringGains.fill(1.0f);
        size_t nextCount = 0;
        for (size_t source = 0;
             source < frequenciesHz.size() && nextCount < kMaxSympathetic;
             ++source) {
            const float frequency = frequenciesHz[source];
            if (!std::isfinite(frequency) || frequency <= 0.0f ||
                frequency >= sampleRate_ * 0.49f)
                continue;
            const float measuredDecay =
                decayRatesPerSecond && source < decayRatesPerSecond->size()
                    ? (*decayRatesPerSecond)[source] : kFallbackDecayRate;
            nextFrequencies[nextCount] = frequency;
            nextDecayRates[nextCount] = sanitizeDecayRate_(measuredDecay);
            if (midiNotes && source < midiNotes->size())
                nextMidiNotes[nextCount] = (*midiNotes)[source];
            if (stringIndices && source < stringIndices->size())
                nextStringIndices[nextCount] = (*stringIndices)[source];
            if (stringGains && source < stringGains->size()) {
                const float weight = (*stringGains)[source];
                nextStringGains[nextCount] =
                    std::isfinite(weight) ? std::clamp(weight, 0.0f, 1.0f)
                                          : 0.0f;
            }
            ++nextCount;
        }

        const float safeGain = std::isfinite(gain)
            ? std::clamp(gain, 0.0f, 2.0f) : 0.0f;

        // Most refreshes keep the same ordered pitch set. Update gain and
        // damping in place without disturbing resonator state.
        if (nextCount == active_) {
            bool sameLayout = true;
            for (size_t i = 0; i < nextCount; ++i) {
                const float tolerance =
                    std::max(0.01f, nextFrequencies[i] * 1.0e-5f);
                if (std::abs(frequencies_[i] - nextFrequencies[i]) >
                        tolerance ||
                    midiNotes_[i] != nextMidiNotes[i] ||
                    stringIndices_[i] != nextStringIndices[i]) {
                    sameLayout = false;
                    break;
                }
            }
            if (sameLayout) {
                for (size_t i = 0; i < nextCount; ++i) {
                    resonators_[i].setGain(
                        safeGain * 0.08f * nextStringGains[i]);
                    stringGains_[i] = nextStringGains[i];
                    if (std::abs(decayRates_[i] - nextDecayRates[i]) > 1.0e-4f) {
                        resonators_[i].setDecayRate(nextDecayRates[i]);
                        decayRates_[i] = nextDecayRates[i];
                    }
                }
                return;
            }
        }

        // Note additions/removals can shift indices. Match by pitch so
        // unchanged strings keep their oscillation state across list reorders.
        // Keep both resonator banks in preallocated heap storage. VoiceManager
        // is embedded in UI/audio objects and may also be stack-constructed by
        // host tests; an 88-string inline bank plus this temporary copy bloats
        // those stack frames. Copy only live states into the preallocated
        // scratch bank, so a MIDI/control refresh does not allocate.
        if (!resonators_ || !scratchResonators_)
            return;
        for (size_t old = 0; old < active_; ++old)
            scratchResonators_[old] = resonators_[old];
        const auto previousFrequencies = frequencies_;
        const auto previousDecayRates = decayRates_;
        const auto previousMidiNotes = midiNotes_;
        const auto previousStringIndices = stringIndices_;
        const size_t previousCount = active_;
        std::array<bool, kMaxSympathetic> reused{};

        for (size_t i = 0; i < nextCount; ++i) {
            const float frequency = nextFrequencies[i];
            size_t matchedOld = previousCount;
            for (size_t old = 0; old < previousCount; ++old) {
                if (reused[old])
                    continue;
                const float oldFrequency = previousFrequencies[old];
                const float tolerance = std::max(0.01f, frequency * 1.0e-5f);
                const bool sameStringIdentity = nextMidiNotes[i] >= 0 &&
                    previousMidiNotes[old] >= 0 &&
                    nextMidiNotes[i] == previousMidiNotes[old] &&
                    nextStringIndices[i] == previousStringIndices[old];
                const bool legacyFrequencyMatch =
                    (nextMidiNotes[i] < 0 || previousMidiNotes[old] < 0) &&
                    std::abs(oldFrequency - frequency) <= tolerance;
                if (sameStringIdentity || legacyFrequencyMatch) {
                    resonators_[i] = scratchResonators_[old];
                    reused[old] = true;
                    matchedOld = old;
                    break;
                }
            }

            if (matchedOld == previousCount) {
                resonators_[i].setup(
                    frequency, nextDecayRates[i], sampleRate_);
            } else {
                const float previousFrequency =
                    previousFrequencies[matchedOld];
                const float frequencyTolerance =
                    std::max(0.01f, frequency * 1.0e-5f);
                if (std::abs(previousFrequency - frequency) >
                    frequencyTolerance)
                    resonators_[i].setFrequency(frequency);
                if (std::abs(previousDecayRates[matchedOld] -
                             nextDecayRates[i]) > 1.0e-4f) {
                    // Preserve the phase/state while applying newly measured
                    // tuning and damping from the matching key profile.
                    resonators_[i].setDecayRate(nextDecayRates[i]);
                }
            }
            resonators_[i].setGain(
                safeGain * 0.08f * nextStringGains[i]);
            frequencies_[i] = frequency;
            decayRates_[i] = nextDecayRates[i];
            midiNotes_[i] = nextMidiNotes[i];
            stringIndices_[i] = nextStringIndices[i];
            stringGains_[i] = nextStringGains[i];
        }
        active_ = nextCount;
        isRinging_.fill(false);
        ringingCount_ = 0;
        for (size_t i = 0; i < active_; ++i) {
            if (resonators_[i].energy() >= kSilenceEnergyThreshold)
                markRinging_(i);
        }
    }

    // Allocate the full piano unison-string banks in prepare(), not inline
    // in VoiceManager/MainComponent objects. All audio-path access remains
    // allocation-free after preparation.
    std::unique_ptr<ComplexResonator[]> resonators_;
    std::unique_ptr<ComplexResonator[]> scratchResonators_;
    std::array<float, kMaxSympathetic> frequencies_{};
    std::array<float, kMaxSympathetic> decayRates_{};
    std::array<int, kMaxSympathetic> midiNotes_{};
    std::array<int, kMaxSympathetic> stringIndices_{};
    std::array<float, kMaxSympathetic> stringGains_{};
    std::array<size_t, kMaxSympathetic> ringingIndices_{};
    std::array<bool, kMaxSympathetic> isRinging_{};
    size_t active_ = 0;
    size_t ringingCount_ = 0;
    float pedal_ = 0.0f;
    float sampleRate_ = 48000.0f;
};

} // namespace sfs
