// Basic smoke tests – can be expanded with a real framework later
// Keep assert() active in every configuration: test fixtures intentionally
// combine setup and validation in assertion expressions.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "Core/Types.hpp"
#include "Core/ParallelRenderer.hpp"
#include "Core/InstrumentProfile.hpp"
#include "GUI/MainComponent.hpp"
#include "DSP/ComplexResonator.hpp"
#include "DSP/ParallelFilterBank.hpp"
#include "DSP/DigitalWaveguide.hpp"
#include "MeasurementEngine/InharmonicityEstimator.hpp"
#include "MeasurementEngine/MeasurementEngine.hpp"
#include "MeasurementEngine/ParallelAnalysis.hpp"
#include "MeasurementEngine/WavLoader.hpp"
#include "MeasurementEngine/SfzParser.hpp"
#include "MeasurementEngine/VelocityPitchDiagnostics.hpp"
#include "MeasurementEngine/UnisonPartialPhasorEstimator.hpp"
#include "MeasurementEngine/PartialEnvelopeEstimator.hpp"
#include "MeasurementEngine/UnisonPartialPhasorEstimator.hpp"
#include "VoiceManager/VoiceManager.hpp"
#include "SynthesisEngine/Voice.hpp"
#include "SynthesisEngine/MechanicalNoise.hpp"
#include "MIDI/MidiHandler.hpp"
#include "Audio/WasapiDevice.hpp"
#include "VST3/PluginProcessor.hpp"
#include <algorithm>
#include <bit>
#include <iostream>
#include <cmath>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <thread>
#include <stdexcept>
#include <utility>

// Keep the large InstrumentProfile return slot out of the already sizeable
// smoke-test main stack frame. On Windows Debug, MSVC reserves storage for a
// by-value return even when the caller discards it and measureLibrary throws
// early on an empty directory.
static bool measureLibraryThrows(
    sfs::MeasurementEngine& engine,
    const std::string& directory,
    std::string* errorText = nullptr)
{
    try {
        auto discardedProfile = engine.measureLibrary(directory);
        (void)discardedProfile;
        return false;
    } catch (const std::runtime_error& error) {
        if (errorText)
            *errorText = error.what();
        return true;
    }
}

#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static void runSympatheticDecayRegressionTests() {
    using namespace sfs;

    // Sympathetic refreshes must preserve resonator energy when pitches are
    // unchanged and when the held-note list reorders after a key is added.
    SympatheticResonance sympatheticStateTest;
    sympatheticStateTest.prepare(48000.0f);
    sympatheticStateTest.setPedalAmount(1.0f);
    const std::vector<float> oneOpenString{440.0f};
    sympatheticStateTest.updateOpenStrings(oneOpenString, 1.0f);
    sympatheticStateTest.inject(1.0f);
    sympatheticStateTest.updateOpenStrings(oneOpenString, 1.0f);
    assert(std::abs(sympatheticStateTest.process()) > 1.0e-8f);

    const std::vector<float> twoOpenStrings{440.0f, 660.0f};
    const std::vector<float> reorderedOpenStrings{660.0f, 440.0f};
    sympatheticStateTest.updateOpenStrings(twoOpenStrings, 1.0f);
    sympatheticStateTest.inject(1.0f);
    sympatheticStateTest.updateOpenStrings(reorderedOpenStrings, 1.0f);
    assert(std::abs(sympatheticStateTest.process()) > 1.0e-8f);

    // Releasing the pedal must clear the frozen bank rather than resurrect
    // old resonance when the pedal is pressed again.
    sympatheticStateTest.setPedalAmount(0.0f);
    sympatheticStateTest.setPedalAmount(1.0f);
    assert(std::abs(sympatheticStateTest.process()) < 1.0e-8f);

    // Updating a resonator's damping must preserve its current oscillation
    // state rather than restarting the string from silence.
    ComplexResonator dampingRetune;
    dampingRetune.setup(440.0f, 1.0f, 48000.0f);
    dampingRetune.setGain(1.0f);
    dampingRetune.excite(1.0f);
    for (size_t frame = 0; frame < 192; ++frame)
        (void)dampingRetune.process();
    const float energyBeforeDampingUpdate = dampingRetune.energy();
    dampingRetune.setDecayRate(24.0f);
    assert(std::abs(dampingRetune.decayRate() - 24.0f) < 1.0e-6f);
    assert(std::abs(dampingRetune.energy() - energyBeforeDampingUpdate) <
           std::max(1.0e-8f, energyBeforeDampingUpdate * 1.0e-6f));

    // The sympathetic bank must use the per-key measured decay rates rather
    // than assigning every string the same near-undamped generic tail.
    const std::vector<float> measuredOpenString{440.0f};
    const std::vector<float> slowMeasuredDecay{0.1f};
    const std::vector<float> fastMeasuredDecay{90.0f};
    SympatheticResonance slowSympathetic;
    SympatheticResonance fastSympathetic;
    slowSympathetic.prepare(48000.0f);
    fastSympathetic.prepare(48000.0f);
    slowSympathetic.setPedalAmount(1.0f);
    fastSympathetic.setPedalAmount(1.0f);
    slowSympathetic.updateOpenStrings(
        measuredOpenString, slowMeasuredDecay, 1.0f);
    fastSympathetic.updateOpenStrings(
        measuredOpenString, fastMeasuredDecay, 1.0f);
    slowSympathetic.inject(1.0f);
    fastSympathetic.inject(1.0f);

    double slowTailEnergy = 0.0;
    double fastTailEnergy = 0.0;
    for (size_t frame = 0; frame < 12000; ++frame) {
        const float slowSample = slowSympathetic.process();
        const float fastSample = fastSympathetic.process();
        assert(std::isfinite(slowSample));
        assert(std::isfinite(fastSample));
        if (frame >= 7200 && frame < 9600) {
            slowTailEnergy += static_cast<double>(slowSample) * slowSample;
            fastTailEnergy += static_cast<double>(fastSample) * fastSample;
        }
    }
    assert(slowTailEnergy > fastTailEnergy * 64.0);

    // A decay-only profile refresh keeps the active oscillation alive.
    SympatheticResonance liveDampingUpdate;
    liveDampingUpdate.prepare(48000.0f);
    liveDampingUpdate.setPedalAmount(1.0f);
    liveDampingUpdate.updateOpenStrings(
        measuredOpenString, slowMeasuredDecay, 1.0f);
    liveDampingUpdate.inject(1.0f);
    for (size_t frame = 0; frame < 192; ++frame)
        (void)liveDampingUpdate.process();
    const std::vector<float> updatedMeasuredDecay{18.0f};
    liveDampingUpdate.updateOpenStrings(
        measuredOpenString, updatedMeasuredDecay, 1.0f);
    double preservedTailEnergy = 0.0;
    for (size_t frame = 0; frame < 64; ++frame) {
        const float sample = liveDampingUpdate.process();
        preservedTailEnergy += static_cast<double>(sample) * sample;
    }
    assert(preservedTailEnergy > 1.0e-8);
}


#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static void runSelectiveSympatheticCouplingTests() {
    using namespace sfs;

    SympatheticResonance bank;
    bank.prepare(48000.0f);
    bank.setPedalAmount(1.0f);

    // Every measured piano key is an open-string candidate while the sustain
    // pedal is fully down, not just the pitches currently held by MIDI.
    std::vector<float> openStringFrequencies;
    std::vector<float> openStringDecayRates;
    std::vector<int> openStringMidiNotes;
    openStringFrequencies.reserve(kNumKeys);
    openStringDecayRates.reserve(kNumKeys);
    openStringMidiNotes.reserve(kNumKeys);
    for (int midiNote = kMidiNoteMin; midiNote <= kMidiNoteMax; ++midiNote) {
        const float frequency = 440.0f *
            std::pow(2.0f, static_cast<float>(midiNote - 69) / 12.0f);
        openStringMidiNotes.push_back(midiNote);
        openStringFrequencies.push_back(frequency);
        openStringDecayRates.push_back(12.0f);
    }
    bank.updateOpenStrings(openStringFrequencies, openStringDecayRates,
                           openStringMidiNotes, 1.0f);
    assert(bank.activeCount() == kNumKeys);

    // An A4 source has measured partials at its own fundamental, octave and
    // twelfth. Only the matching A5 and E6 open strings should be excited;
    // the neighboring B5 string must remain silent.
    KeyProfile source;
    source.fundamentalHz = 440.0f;
    source.partials.push_back({1.0f, 1.0f, 0.1f, 12.0f, 0.0f, 1.0f});
    source.partials.push_back({2.0f, 0.25f, 0.35f, 18.0f, 0.0f, 0.95f});
    source.partials.push_back({3.0f, 0.12f, -0.2f, 24.0f, 0.0f, 0.90f});
    bank.injectFromPartials(source, 69, 440.0f, 0.8f);

    assert(bank.energyForMidiNote(69) == 0.0f);
    const float octaveEnergy = bank.energyForMidiNote(81);
    const float twelfthEnergy = bank.energyForMidiNote(88);
    assert(octaveEnergy > 1.0e-8f);
    assert(twelfthEnergy > 1.0e-8f);
    assert(bank.energyForMidiNote(83) == 0.0f);

    // No repeated block-level reinjection: the matched string must decay
    // naturally after its single event-driven excitation.
    for (size_t frame = 0; frame < 12000; ++frame)
        (void)bank.process();
    assert(bank.energyForMidiNote(81) < octaveEnergy * 0.01f);
    assert(bank.energyForMidiNote(83) == 0.0f);

    // Updating the profile's measured tuning for an existing key must retune
    // its pole while retaining the current resonator state.
    SympatheticResonance retunedBank;
    retunedBank.prepare(48000.0f);
    retunedBank.setPedalAmount(1.0f);
    const std::vector<float> originalPitch{440.0f};
    const std::vector<float> changedPitch{445.0f};
    const std::vector<float> measuredDecay{8.0f};
    const std::vector<int> measuredMidi{69};
    retunedBank.updateOpenStrings(
        originalPitch, measuredDecay, measuredMidi, 1.0f);
    retunedBank.inject(1.0f);
    for (size_t frame = 0; frame < 128; ++frame)
        (void)retunedBank.process();
    const float energyBeforeRetune = retunedBank.energyForMidiNote(69);
    retunedBank.updateOpenStrings(
        changedPitch, measuredDecay, measuredMidi, 1.0f);
    assert(std::abs(retunedBank.frequencyForMidiNote(69) - 445.0f) <
           1.0e-5f);
    assert(std::abs(retunedBank.energyForMidiNote(69) - energyBeforeRetune) <
           std::max(1.0e-8f, energyBeforeRetune * 1.0e-6f));

    // A measured three-string key remains three separate sympathetic
    // resonators. The source's per-string phasors must selectively excite
    // the corresponding octave strings with their measured phase/weights.
    SympatheticResonance unisonBank;
    unisonBank.prepare(48000.0f);
    unisonBank.setPedalAmount(1.0f);
    const float unisonWeight = 1.0f / std::sqrt(3.0f);
    const std::vector<float> unisonTargetFrequencies{
        880.0f * 0.999f, 880.0f, 880.0f * 1.001f
    };
    const std::vector<float> unisonTargetDecay{120.0f, 120.0f, 120.0f};
    const std::vector<int> unisonTargetMidi{81, 81, 81};
    const std::vector<int> unisonTargetIndices{0, 1, 2};
    const std::vector<float> unisonTargetGains{
        unisonWeight, unisonWeight, unisonWeight
    };
    unisonBank.updateOpenStrings(
        unisonTargetFrequencies, unisonTargetDecay,
        unisonTargetMidi, unisonTargetIndices, unisonTargetGains, 1.0f);
    assert(unisonBank.activeCount() == 3);

    KeyProfile threeStringSource;
    threeStringSource.fundamentalHz = 440.0f;
    threeStringSource.numStrings = 3;
    threeStringSource.partials = {
        {1.0f, 0.80f, 0.0f, 12.0f, 0.0f, 0.98f},
        {2.0f, 0.45f, 0.1f, 18.0f, 0.0f, 0.96f}
    };
    threeStringSource.unisonPartials.resize(2);
    auto& octavePhasors = threeStringSource.unisonPartials[1];
    octavePhasors.frequencyRatios = {0.999f, 1.0f, 1.001f};
    octavePhasors.amplitudeWeights = {
        unisonWeight, unisonWeight, unisonWeight
    };
    octavePhasors.phaseRadians = {-0.2f, 0.0f, 0.2f};
    octavePhasors.confidence = 0.92f;
    octavePhasors.stringCount = 3;
    octavePhasors.measured = true;

    unisonBank.injectFromPartials(threeStringSource, 69, 440.0f, 0.8f);
    for (int stringIndex = 0; stringIndex < 3; ++stringIndex) {
        assert(unisonBank.energyForMidiNoteString(81, stringIndex) >
               1.0e-8f);
        assert(std::abs(
            unisonBank.frequencyForMidiNoteString(81, stringIndex) -
            unisonTargetFrequencies[static_cast<size_t>(stringIndex)]) <
            1.0e-4f);
    }
    assert(unisonBank.energyForMidiNote(81) > 3.0e-8f);
    assert(unisonBank.activeResonatingStrings() == 3);

    // Once the measured tail falls below the silence threshold, inactive
    // open-string resonators leave the per-sample processing list.
    for (size_t frame = 0; frame < 12000; ++frame)
        (void)unisonBank.process();
    assert(unisonBank.activeResonatingStrings() == 0);
}

int main() {
    using namespace sfs;

    // Mechanical transients must be driven by measured event statistics.
    // Missing hammer/key-off/pedal captures must not produce generic noise.
    {
        MechanicalNoise silentMechanical;
        silentMechanical.prepare(48000.0f, 0x1234u);
        const NoiseStatistics noMeasurement{};
        silentMechanical.setHammerStats(noMeasurement);
        silentMechanical.setKeyOffStats(noMeasurement);
        silentMechanical.setPedalStats(noMeasurement);
        silentMechanical.triggerKeyOn(0.9f);
        silentMechanical.triggerKeyOff(0.05f);
        silentMechanical.triggerPedal(1.0f);
        for (size_t frame = 0; frame < 512; ++frame)
            assert(std::abs(silentMechanical.process()) < 1.0e-12f);

        NoiseStatistics measuredHammer;
        measuredHammer.energy = 0.18f;
        measuredHammer.attackMs = 1.2f;
        measuredHammer.decayRate = 34.0f;
        measuredHammer.bandEnergy = {
            0.015f, 0.040f, 0.085f, 0.070f,
            0.035f, 0.012f, 0.004f, 0.001f
        };

        // Different voices must not share an identical pseudo-noise stream.
        MechanicalNoise firstVoiceMechanical;
        MechanicalNoise secondVoiceMechanical;
        firstVoiceMechanical.prepare(48000.0f, 0x11112222u);
        secondVoiceMechanical.prepare(48000.0f, 0x33334444u);
        firstVoiceMechanical.setHammerStats(measuredHammer);
        secondVoiceMechanical.setHammerStats(measuredHammer);
        firstVoiceMechanical.triggerKeyOn(0.85f);
        secondVoiceMechanical.triggerKeyOn(0.85f);

        double firstEnergy = 0.0;
        double secondEnergy = 0.0;
        double differenceEnergy = 0.0;
        for (size_t frame = 0; frame < 2048; ++frame) {
            const float first = firstVoiceMechanical.process();
            const float second = secondVoiceMechanical.process();
            assert(std::isfinite(first));
            assert(std::isfinite(second));
            firstEnergy += static_cast<double>(first) * first;
            secondEnergy += static_cast<double>(second) * second;
            const double difference = static_cast<double>(first) - second;
            differenceEnergy += difference * difference;
        }
        assert(firstEnergy > 1.0e-8);
        assert(secondEnergy > 1.0e-8);
        assert(differenceEnergy > 1.0e-7);
    }

    // Per-key mechanical Take lookup uses numeric event measurements only.
    // It must honor MIDI velocity mapping, rotate equivalent Takes, and never
    // treat missing/invalid event measurements as synthetic source material.
    {
        NoiseStatistics categoryFallback;
        categoryFallback.attackMs = 2.4f;
        categoryFallback.decayRate = 18.0f;
        categoryFallback.roughness = 0.15f;
        categoryFallback.bandEnergy = {
            0.1f, 0.2f, 0.3f, 0.4f,
            0.5f, 0.6f, 0.7f, 0.8f
        };

        AcousticEventProfile measuredEvent;
        measuredEvent.measured = true;
        measuredEvent.peakLevel = 0.22f;
        measuredEvent.rmsLevel = 0.075f;
        measuredEvent.decayRate = 42.0f;
        measuredEvent.transientness = 0.73f;
        measuredEvent.bandEnergy = {
            2.0f, 4.0f, 8.0f, 4.0f,
            2.0f, 1.0f, 0.5f, 0.25f
        };
        const NoiseStatistics perKeyNoise =
            makeNoiseStatisticsFromEvent(measuredEvent, categoryFallback);
        assert(std::abs(perKeyNoise.energy - 0.075f) < 1.0e-7f);
        assert(std::abs(perKeyNoise.decayRate - 42.0f) < 1.0e-6f);
        assert(std::abs(perKeyNoise.roughness - 0.73f) < 1.0e-6f);
        assert(std::abs(perKeyNoise.attackMs - categoryFallback.attackMs) < 1.0e-7f);
        assert(std::abs(perKeyNoise.bandEnergy[0] - 0.25f) < 1.0e-6f);
        assert(std::abs(perKeyNoise.bandEnergy[2] - 1.0f) < 1.0e-6f);
        assert(std::abs(perKeyNoise.bandEnergy[7] - 0.03125f) < 1.0e-6f);

        AcousticEventProfile missingEvent;
        const NoiseStatistics unchangedFallback =
            makeNoiseStatisticsFromEvent(missingEvent, categoryFallback);
        assert(unchangedFallback.energy == categoryFallback.energy);
        assert(unchangedFallback.decayRate == categoryFallback.decayRate);
        assert(unchangedFallback.bandEnergy == categoryFallback.bandEnergy);

        auto eventProfileStorage = std::make_unique<InstrumentProfile>();
        auto& eventProfile = *eventProfileStorage;
        const auto makeEventTake = [&](SampleEventType type, int midiNote,
                                       int velocityMin, int velocityMax,
                                       int measuredVelocity, bool explicitRange,
                                       float rms) {
            SampleEventProfile take;
            take.eventType = type;
            take.midiNote = static_cast<int16_t>(midiNote);
            take.velocityMin = static_cast<uint8_t>(velocityMin);
            take.velocityMax = static_cast<uint8_t>(velocityMax);
            take.measuredVelocity = static_cast<uint8_t>(measuredVelocity);
            take.hasExplicitVelocityMapping = explicitRange;
            take.hasAudioFeatures = true;
            take.audioFeatures.measured = true;
            take.audioFeatures.rmsLevel = rms;
            take.audioFeatures.decayRate = 35.0f;
            return take;
        };

        auto unrelatedKey = makeEventTake(
            SampleEventType::HammerAction, 61, 1, 127, 64, true, 0.09f);
        auto softHammerA = makeEventTake(
            SampleEventType::HammerAction, 60, 1, 63, 32, true, 0.04f);
        auto softHammerB = makeEventTake(
            SampleEventType::HammerAction, 60, 1, 63, 32, true, 0.05f);
        auto hardHammer = makeEventTake(
            SampleEventType::HammerAction, 60, 64, 127, 96, true, 0.08f);
        auto keyRelease = makeEventTake(
            SampleEventType::NoteRelease, 60, 1, 127, 64, true, 0.03f);
        auto unpitchedHammer = makeEventTake(
            SampleEventType::HammerAction, -1, 1, 127, 64, true, 0.2f);
        eventProfile.sampleEventTakes.push_back(unrelatedKey);
        eventProfile.sampleEventTakes.push_back(softHammerA);
        eventProfile.sampleEventTakes.push_back(softHammerB);
        eventProfile.sampleEventTakes.push_back(hardHammer);
        eventProfile.sampleEventTakes.push_back(keyRelease);
        eventProfile.sampleEventTakes.push_back(unpitchedHammer);

        const auto* softTake0 = VoiceManager::selectMeasuredEventTake(
            eventProfile, SampleEventType::HammerAction, 60, 32, 0);
        const auto* softTake1 = VoiceManager::selectMeasuredEventTake(
            eventProfile, SampleEventType::HammerAction, 60, 32, 1);
        const auto* hardTake = VoiceManager::selectMeasuredEventTake(
            eventProfile, SampleEventType::HammerAction, 60, 96, 0);
        const auto* releaseTake = VoiceManager::selectMeasuredEventTake(
            eventProfile, SampleEventType::KeyRelease, 60, 64, 0);

        assert(softTake0 == &eventProfile.sampleEventTakes[1]);
        assert(softTake1 == &eventProfile.sampleEventTakes[2]);
        assert(hardTake == &eventProfile.sampleEventTakes[3]);
        assert(releaseTake == &eventProfile.sampleEventTakes[4]);
        assert(VoiceManager::selectMeasuredEventTake(
            eventProfile, SampleEventType::HammerAction, 62, 64) == nullptr);
        assert(VoiceManager::selectMeasuredEventTake(
            eventProfile, SampleEventType::HammerAction, 60, 64) ==
            &eventProfile.sampleEventTakes[3]);
        auto eventIndices = std::make_unique<VoiceManager::EventTakeIndices>();
        VoiceManager::buildMeasuredEventTakeIndices(
            eventProfile, eventIndices->hammer, eventIndices->keyRelease);
        const size_t c4KeyIndex = static_cast<size_t>(60 - kMidiNoteMin);
        const size_t cSharp4KeyIndex = static_cast<size_t>(61 - kMidiNoteMin);
        assert(eventIndices->hammer[c4KeyIndex].size() == 3);
        assert(eventIndices->keyRelease[c4KeyIndex].size() == 1);
        assert(eventIndices->hammer[cSharp4KeyIndex].size() == 1);
        assert(eventIndices->keyRelease[cSharp4KeyIndex].empty());

        const auto* indexedSoftTake = VoiceManager::selectMeasuredEventTakeFromIndices(
            eventProfile, eventIndices->hammer[c4KeyIndex],
            SampleEventType::HammerAction, 60, 32, 1);
        const auto* indexedHardTake = VoiceManager::selectMeasuredEventTakeFromIndices(
            eventProfile, eventIndices->hammer[c4KeyIndex],
            SampleEventType::HammerAction, 60, 96, 0);
        const auto* indexedReleaseTake = VoiceManager::selectMeasuredEventTakeFromIndices(
            eventProfile, eventIndices->keyRelease[c4KeyIndex],
            SampleEventType::KeyRelease, 60, 64, 0);
        assert(indexedSoftTake == softTake1);
        assert(indexedHardTake == hardTake);
        assert(indexedReleaseTake == releaseTake);
        assert(VoiceManager::selectMeasuredEventTakeFromIndices(
            eventProfile, std::vector<size_t>{9999},
            SampleEventType::HammerAction, 60, 32) == nullptr);
        assert(VoiceManager::selectMeasuredEventTakeFromIndices(
            eventProfile, eventIndices->hammer[cSharp4KeyIndex],
            SampleEventType::HammerAction, 60, 32) == nullptr);
    }

    // SFZ tune is in cents and transpose is converted from semitones.
    assert(std::abs(sfzPitchAdjustmentRatio(81.0f) -
                    std::exp2(81.0f / 1200.0f)) < 1.0e-7f);
    assert(std::abs(sfzPitchAdjustmentRatio(-1200.0f) - 0.5f) < 1.0e-7f);
    assert(sfzPitchAdjustmentRatio(std::numeric_limits<float>::quiet_NaN()) ==
           1.0f);

    // Measurement logs must distinguish a real source-sample pitch mismatch
    // from a discontinuity introduced by SFZ tune/transpose metadata.
    {
        InstrumentProfile pitchDiagnosticProfile;
        pitchDiagnosticProfile.numKeys = kNumKeys;
        pitchDiagnosticProfile.lowestMidiNote = kMidiNoteMin;
        pitchDiagnosticProfile.hasMicProfiles = true;
        constexpr int testNote = 22;
        const float expected = midiNoteToHz(testNote);
        auto& takeSet = pitchDiagnosticProfile.micKeyVelocityTakes[
            static_cast<size_t>(MicSlot::Player)]
            [static_cast<size_t>(testNote - kMidiNoteMin)];

        const auto addTake = [&](int velocityMin, int velocityMax,
                                 float sourceCents, float tuneCents,
                                 const char* filename) {
            VelocityTakeProfile take;
            take.midiVelocityMin = velocityMin;
            take.midiVelocityMax = velocityMax;
            take.velocityRangeKnown = true;
            take.hasExplicitVelocityMapping = true;
            take.fundamentalHz = expected * centsToRatio(
                sourceCents + tuneCents);
            take.takeId = std::string(filename) +
                (std::abs(tuneCents) > 1.0e-6f
                    ? "#tuneCents=" + std::to_string(tuneCents) : "");
            take.samplePath = filename;
            take.partials = {{1.0f, 1.0f, 0.0f, 0.01f, 0.0f, 1.0f}};
            take.measured = true;
            takeSet.takes.push_back(std::move(take));
        };

        addTake(1, 65, -116.18f, 81.0f, "soft-layer.wav");
        addTake(66, 99, -112.29f, 0.0f, "medium-layer.wav");
        addTake(100, 127, -108.39f, 0.0f, "hard-layer.wav");

        const auto warnings =
            VelocityPitchDiagnostics::collect(pitchDiagnosticProfile);
        assert(warnings.size() == 4);
        assert(warnings[0].find("MIDI 22 / Player") != std::string::npos);
        assert(warnings[0].find("mapped spread=77.1 cents") != std::string::npos);
        assert(warnings[0].find("raw-source spread=7.8 cents") !=
               std::string::npos);
        assert(warnings[0].find("SFZ tune/transpose is the dominant cause") !=
               std::string::npos);
        assert(warnings[1].find("SFZ=+81.0 cents") != std::string::npos);
    }

    // WASAPI capability menus must distinguish shared and exclusive formats
    // instead of presenting the same global sample-rate list to every device.
    {
        AudioDeviceInfo endpoint;
        endpoint.supportedSharedSampleRates = {44100, 48000};
        endpoint.supportedExclusiveSampleRates = {48000, 96000};
        assert(endpoint.supportsSampleRate(44100, false));
        assert(endpoint.supportsSampleRate(48000, false));
        assert(!endpoint.supportsSampleRate(96000, false));
        assert(!endpoint.supportsSampleRate(44100, true));
        assert(endpoint.supportsSampleRate(48000, true));
        assert(endpoint.supportsSampleRate(96000, true));
        assert(endpoint.sampleRatesForMode(false).size() == 2);
        assert(endpoint.sampleRatesForMode(true).size() == 2);
    }

    // HPSS complementary masks reconstruct the original magnitude field.
    {
        std::vector<std::vector<float>> magnitudes(24,
            std::vector<float>(32, 0.0f));
        for (size_t frame = 0; frame < magnitudes.size(); ++frame) {
            for (size_t bin = 0; bin < magnitudes[frame].size(); ++bin) {
                const float harmonic = 0.2f + 0.01f * static_cast<float>(bin);
                const float transient = (frame == 8 && bin > 10 && bin < 17)
                    ? 0.8f : 0.0f;
                magnitudes[frame][bin] = harmonic + transient;
            }
        }
        const auto separated = HPSS::separate(magnitudes, 7, 7);
        assert(separated.harmonic.size() == magnitudes.size());
        assert(separated.percussive.size() == magnitudes.size());
        for (size_t frame = 0; frame < magnitudes.size(); ++frame) {
            for (size_t bin = 0; bin < magnitudes[frame].size(); ++bin) {
                const float reconstructed =
                    separated.harmonic[frame][bin] +
                    separated.percussive[frame][bin];
                assert(std::abs(reconstructed - magnitudes[frame][bin]) < 1e-5f);
            }
        }
    }

    // Recover a synthetic three-stage decay and its true stage boundaries.
    {
        constexpr float envelopeRate = 1000.0f;
        std::vector<float> envelope(2500);
        for (size_t i = 0; i < envelope.size(); ++i) {
            const float time = static_cast<float>(i) / envelopeRate;
            const float exponent = time <= 0.15f
                ? 4.0f * time
                : (time <= 1.0f
                    ? 4.0f * 0.15f + 2.0f * (time - 0.15f)
                    : 4.0f * 0.15f + 2.0f * 0.85f +
                      0.5f * (time - 1.0f));
            envelope[i] = std::exp(-exponent);
        }
        const auto fitted = DecayFitter::fit(envelope, envelopeRate, 3, 0.025f);
        assert(fitted.numStages == 3);
        assert(std::abs(fitted.stages[0].rate - 4.0f) < 0.20f);
        assert(std::abs(fitted.stages[1].rate - 2.0f) < 0.20f);
        assert(std::abs(fitted.stages[2].rate - 0.5f) < 0.20f);
        assert(std::abs(fitted.stages[1].timeSeconds - 0.175f) < 0.002f);
        assert(std::abs(fitted.stages[2].timeSeconds - 1.025f) < 0.002f);
    }

    // Recover actual tuning and stiff-string inharmonicity from synthetic
    // partial frequencies, rejecting an unrelated low-level resonance.
    {
        constexpr float expectedF0 = 440.0f;
        constexpr float actualF0 = 441.2f;
        constexpr double actualB = 0.00035;
        std::vector<std::pair<float, float>> partials;
        for (int harmonic = 1; harmonic <= 8; ++harmonic) {
            const double n = static_cast<double>(harmonic);
            const float frequency = static_cast<float>(
                n * actualF0 * std::sqrt(1.0 + actualB * n * n));
            partials.emplace_back(frequency,
                1.0f / static_cast<float>(harmonic));
        }
        partials.emplace_back(1733.0f, 0.002f);
        const auto estimate =
            InharmonicityEstimator::estimate(partials, expectedF0);
        assert(estimate.numPartialsUsed >= 7);
        assert(std::abs(estimate.f0 - actualF0) < 0.25f);
        assert(std::abs(estimate.B - static_cast<float>(actualB)) < 2.0e-5f);
        assert(estimate.confidence > 0.75f);
    }

    // A source recording can be more than 50 cents away from its SFZ
    // key-center. Coarse robust pitch fitting must recover that physical
    // source pitch before PartialRefiner applies its harmonic deviation gate,
    // so the fundamental and low harmonics are not discarded.
    {
        constexpr float sampleRate = 48000.0f;
        constexpr float expectedF0 = 29.135235f; // MIDI 22
        constexpr float sourceDetuneCents = -112.0f;
        const float actualF0 =
            expectedF0 * std::exp2(sourceDetuneCents / 1200.0f);
        constexpr float inharmonicity = 0.00035f;
        constexpr size_t frames = 96000;
        std::vector<float> detunedPiano(frames, 0.0f);
        for (size_t frame = 0; frame < frames; ++frame) {
            const float time = static_cast<float>(frame) / sampleRate;
            const float envelope = std::exp(-1.15f * time);
            for (int harmonic = 1; harmonic <= 10; ++harmonic) {
                const float order = static_cast<float>(harmonic);
                const float frequency = inharmonicPartialFreq(
                    actualF0, inharmonicity, harmonic);
                const float amplitude =
                    0.62f * std::pow(order, -1.22f);
                detunedPiano[frame] += envelope * amplitude *
                    std::sin(kTwoPi * frequency * time + 0.11f * order);
            }
        }

        const auto detunedAnalysis = AnalysisPipeline::analyze(
            detunedPiano.data(), detunedPiano.size(), sampleRate, expectedF0);
        const float measuredOffsetCents = 1200.0f * std::log2(
            detunedAnalysis.fundamentalHz / expectedF0);
        // SFZ tune is applied after raw source-pitch measurement. Keep both
        // domains explicit: this layer is physically about -112 cents flat,
        // while its authored +81-cent correction should leave it about
        // -31 cents from the MIDI key center.
        constexpr float sfzTuneCents = 81.0f;
        const float mappedFundamental = detunedAnalysis.fundamentalHz *
            sfzPitchAdjustmentRatio(sfzTuneCents);
        const float mappedOffsetCents = 1200.0f * std::log2(
            mappedFundamental / expectedF0);
        const bool retainedFundamental = std::any_of(
            detunedAnalysis.partials.begin(), detunedAnalysis.partials.end(),
            [&](const Partial& partial) {
                const float frequency =
                    detunedAnalysis.fundamentalHz * partial.frequencyRatio;
                return std::abs(1200.0f * std::log2(
                    frequency / detunedAnalysis.fundamentalHz)) < 8.0f;
            });
        const size_t retainedLowHarmonics = static_cast<size_t>(
            std::count_if(
                detunedAnalysis.partials.begin(), detunedAnalysis.partials.end(),
                [](const Partial& partial) {
                    return std::isfinite(partial.frequencyRatio) &&
                           partial.frequencyRatio >= 0.75f &&
                           partial.frequencyRatio <= 5.5f;
                }));

        std::cerr << "[ASFI detuned-source regression] MIDI 22 | expected="
                  << expectedF0 << " Hz | actual=" << actualF0
                  << " Hz | measured=" << detunedAnalysis.fundamentalHz
                  << " Hz | offset=" << measuredOffsetCents
                  << " cents | mapped-offset=" << mappedOffsetCents
                  << " cents | partials=" << detunedAnalysis.partials.size()
                  << " | low-harmonics=" << retainedLowHarmonics
                  << " | fundamental-partial="
                  << (retainedFundamental ? "yes" : "no") << std::endl;
        assert(!detunedAnalysis.partials.empty());
        assert(std::abs(measuredOffsetCents - sourceDetuneCents) < 20.0f);
        assert(std::abs(mappedOffsetCents -
                        (sourceDetuneCents + sfzTuneCents)) < 20.0f);
        assert(retainedFundamental);
        assert(retainedLowHarmonics >= 5);
        assert(std::abs(detunedAnalysis.inharmonicityB - inharmonicity) < 0.0012f);
    }

    // CQT time spacing follows the capped window; low-note frames no longer
    // skip multiple whole analysis windows.
    {
        CQT transform;
        CQT::Params params;
        params.minFreq = 27.5f;
        params.maxFreq = 1200.0f;
        params.binsPerOctave = 36;
        params.sampleRate = 48000.0f;
        params.hopFactor = 0.25f;
        transform.prepare(params);
        std::vector<float> tone(48000);
        for (size_t i = 0; i < tone.size(); ++i)
            tone[i] = 0.5f * std::sin(
                kTwoPi * 440.0f * static_cast<float>(i) / 48000.0f);
        const auto spectrum = transform.process(tone.data(), tone.size());
        assert(!spectrum.empty());
        assert(transform.frameHop() == 2048);
        assert(spectrum.size() >= 20);
    }

    // Sub-bin waveform fitting refines a CQT estimate to the actual sinusoid.
    {
        constexpr float sampleRate = 48000.0f;
        constexpr float trueFrequency = 441.27f;
        std::vector<float> signal(48000);
        for (size_t i = 0; i < signal.size(); ++i) {
            const double phase = 2.0 * static_cast<double>(kPi) *
                trueFrequency * static_cast<double>(i) / sampleRate;
            signal[i] = 0.7f * static_cast<float>(std::sin(phase));
        }
        PartialRefiner::RefinedPartial partial;
        partial.frequency = 439.0f;
        partial.amplitude = 1.0f;
        partial.confidence = 0.95f;
        std::vector<PartialRefiner::RefinedPartial> partials{partial};
        PartialRefiner::refineFrequenciesFromWaveform(
            partials, signal.data(), signal.size(), sampleRate, 0.0f, 0.01f);
        assert(std::abs(partials.front().frequency - trueFrequency) < 0.15f);
    }

    // Key-specific body modes must be retained alongside non-duplicate
    // global modes, with no temporary vector allocation in the Note On path.
    {
        ModalBank bank;
        bank.prepare(48000.0f);
        const std::vector<ModalResonatorParams> globalModes{
            {440.0f, 0.15f, 12.0f, 1.5f},
            {880.0f, 0.10f, 18.0f, 2.0f}
        };
        const std::vector<ModalResonatorParams> keyModes{
            {440.6f, 0.20f, 16.0f, 1.0f},
            {660.0f, 0.12f, 14.0f, 2.5f}
        };
        bank.setModes(globalModes, keyModes);
        assert(bank.numModes() == 3);
        bank.reset();
    }

    // Preset browser always protects the built-in default while allowing
    // any saved measured preset (including factory-derived tones) to be removed.
    MainComponent presetBrowser;
    assert(presetBrowser.presets().selectedIndex == 0);
    const PresetEntry factoryPreset{
        "Default Acoustic Piano", "Factory", "", false, true};
    const PresetEntry measuredPreset{
        "VCSL Kawai Grand", "Measured instrument", "Kawai.sfsp", false, false};
    assert(!isPresetDeletable(factoryPreset));
    assert(isPresetDeletable(measuredPreset));
    presetBrowser.addPreset(factoryPreset);
    presetBrowser.addPreset(measuredPreset);
    presetBrowser.presets().selectedIndex = 1;
    assert(presetBrowser.presets().presets.size() == 2);
    assert(presetBrowser.presets().presets[1].name == "VCSL Kawai Grand");
    presetBrowser.clearPresets();
    assert(presetBrowser.presets().presets.empty());
    assert(presetBrowser.presets().selectedIndex == -1);

    // The measurement log must preserve entries beyond the former 200-line
    // cap so the scrollable GUI can expose the complete history.
    MeasurementStudioState measurementLog;
    for (int i = 0; i < 250; ++i)
        measurementLog.addLog("Measurement event " + std::to_string(i));
    assert(measurementLog.logLines.size() == 250);
    assert(measurementLog.logLines.front() == "Measurement event 0");
    assert(measurementLog.logLines.back() == "Measurement event 249");
    const std::string copiedLogText = measurementLog.joinedLogText();
    assert(copiedLogText.find("Measurement event 0\r\n") == 0);
    assert(copiedLogText.find("\r\nMeasurement event 249") != std::string::npos);
    assert(copiedLogText.find("Measurement event 248") != std::string::npos);

    // Long-running measurement stages must keep producing readable progress
    // history even when the overall percentage does not cross a 10% boundary.
    MeasurementStudioState progressLog;
    const auto progressStart =
        std::chrono::steady_clock::time_point{} + std::chrono::seconds(1);
    assert(progressLog.shouldAppendProgressLog(
        "Merging filename metadata", 0.08f, progressStart));
    assert(!progressLog.shouldAppendProgressLog(
        "Merging filename metadata", 0.081f,
        progressStart + std::chrono::seconds(2)));
    assert(progressLog.shouldAppendProgressLog(
        "Merging filename metadata", 0.082f,
        progressStart + std::chrono::seconds(3)));
    assert(progressLog.shouldAppendProgressLog(
        "Classifying sample recordings", 0.085f,
        progressStart + std::chrono::milliseconds(3100)));
    assert(progressLog.shouldAppendProgressLog(
        "Classifying sample recordings", 0.10f,
        progressStart + std::chrono::milliseconds(3200)));

    auto reportTestStage = [](const char* stage) {
        std::cerr << "[ASFI test] " << stage << std::endl;
    };
    reportTestStage("begin: profile and audio fixtures");

    // Media Foundation is initialized on the test's main thread and
    // explicitly shut down after decoder fallback checks.
    const bool mediaFoundationAvailable = initializeMediaFoundation();
    reportTestStage("media foundation initialized");

    // Profile
    // InstrumentProfile owns hundreds of vector-bearing key records. Keep
    // the fixture on the heap so Debug stack instrumentation cannot exhaust
    // the single test runner's main-thread stack when later engines are created.
    auto profileStorage = createDefaultPianoProfileStorage();
    auto& p = *profileStorage;
    reportTestStage("default profile created");
    assert(p.numKeys == 88);
    assert(p.keys[0].fundamentalHz > 20.0f);
    assert(!p.keys[40].partials.empty());

    // Residual EQ bands are unity-referenced peaking filters. Applying them
    // must not sum eight copies of the same dry signal and create +9 dB gain.
    ParallelBiquadBank residualEqFixture;
    residualEqFixture.setupResidualBands(48000.0f);
    float residualEqOutput = 0.0f;
    for (int frame = 0; frame < 256; ++frame)
        residualEqOutput = residualEqFixture.processCascade(0.25f);
    assert(std::abs(residualEqOutput - 0.25f) < 1.0e-5f);

    // WAV reader: chunk padding, stereo downmix, recursive discovery, and
    // strict detection of truncated RIFF payloads.
    auto writeU16Le = [](std::ofstream& out, uint16_t value) {
        const char bytes[2] = {
            static_cast<char>(value & 0xffu),
            static_cast<char>((value >> 8) & 0xffu)
        };
        out.write(bytes, sizeof(bytes));
    };
    auto writeU32Le = [](std::ofstream& out, uint32_t value) {
        const char bytes[4] = {
            static_cast<char>(value & 0xffu),
            static_cast<char>((value >> 8) & 0xffu),
            static_cast<char>((value >> 16) & 0xffu),
            static_cast<char>((value >> 24) & 0xffu)
        };
        out.write(bytes, sizeof(bytes));
    };
    auto writeU64Le = [&](std::ofstream& out, uint64_t value) {
        writeU32Le(out, static_cast<uint32_t>(value & 0xFFFFFFFFu));
        writeU32Le(out, static_cast<uint32_t>(value >> 32));
    };
    auto writeBEU16 = [](std::ofstream& out, uint16_t value) {
        const char bytes[2] = {
            static_cast<char>((value >> 8) & 0xffu),
            static_cast<char>(value & 0xffu)
        };
        out.write(bytes, sizeof(bytes));
    };
    auto writeBEU32 = [](std::ofstream& out, uint32_t value) {
        const char bytes[4] = {
            static_cast<char>((value >> 24) & 0xffu),
            static_cast<char>((value >> 16) & 0xffu),
            static_cast<char>((value >> 8) & 0xffu),
            static_cast<char>(value & 0xffu)
        };
        out.write(bytes, sizeof(bytes));
    };
    const auto wavTestDir =
        std::filesystem::temp_directory_path() / "ASFI-WavLoader-Smoke";
    std::filesystem::remove_all(wavTestDir);
    std::filesystem::create_directories(wavTestDir / "nested");
    const auto wavPath = wavTestDir / "nested" / "stereo-test.wav";
    {
        std::ofstream out(wavPath, std::ios::binary);
        assert(out.good());
        out.write("RIFF", 4);
        writeU32Le(out, 54); // WAVE(4) + JUNK(10) + fmt(24) + data(16)
        out.write("WAVE", 4);

        // Odd-length unknown chunks must consume a RIFF pad byte.
        out.write("JUNK", 4);
        writeU32Le(out, 1);
        out.put(static_cast<char>(0x7f));
        out.put('\0');

        out.write("fmt ", 4);
        writeU32Le(out, 16);
        writeU16Le(out, 1);       // PCM
        writeU16Le(out, 2);       // stereo
        writeU32Le(out, 44100);
        writeU32Le(out, 44100 * 4);
        writeU16Le(out, 4);
        writeU16Le(out, 16);

        out.write("data", 4);
        writeU32Le(out, 8);
        writeU16Le(out, 16384);   // +0.5
        writeU16Le(out, static_cast<uint16_t>(-16384)); // -0.5
        writeU16Le(out, 32767);
        writeU16Le(out, static_cast<uint16_t>(-32768));
        assert(out.good());
    }
    const WavData stereoWav = WavLoader::load(wavPath.string());
    assert(stereoWav.valid);
    assert(stereoWav.sampleRate == 44100);
    assert(stereoWav.numChannels == 2);
    assert(stereoWav.numFrames == 2);
    assert(stereoWav.samples.size() == 2);
    assert(std::abs(stereoWav.samples[0]) < 1e-7f);
    assert(std::abs(stereoWav.samples[1] + 1.0f / 65536.0f) < 1e-7f);
    assert(stereoWav.leftSamples.size() == 2);
    assert(stereoWav.rightSamples.size() == 2);
    assert(std::abs(stereoWav.leftSamples[0] - 0.5f) < 1e-7f);
    assert(std::abs(stereoWav.rightSamples[0] + 0.5f) < 1e-7f);
    assert(stereoWav.leftSamples[1] > 0.9999f);
    assert(stereoWav.rightSamples[1] < -0.9999f);
    const auto discoveredWavs = WavLoader::findWavFiles(wavTestDir.string());
    assert(discoveredWavs.size() == 1);

    size_t discoveryProgressCallbacks = 0;
    size_t lastDiscoveredAudioCount = 0;
    size_t lastScannedEntryCount = 0;
    std::string lastDiscoveredAudioPath;
    const auto discoveredWithProgress = WavLoader::findAudioFiles(
        wavTestDir.string(),
        [&](size_t count, size_t scanned, const std::string& path) {
            ++discoveryProgressCallbacks;
            lastDiscoveredAudioCount = count;
            lastScannedEntryCount = scanned;
            lastDiscoveredAudioPath = path;
        });
    assert(discoveredWithProgress.size() == 1);
    assert(discoveryProgressCallbacks >= 1);
    assert(lastDiscoveredAudioCount == 1);
    assert(lastScannedEntryCount >= 1);
    assert(std::filesystem::path(lastDiscoveredAudioPath).filename() ==
           wavPath.filename());

    size_t filenameParseCallbacks = 0;
    size_t lastFilenameParseCompleted = 0;
    size_t lastFilenameParseTotal = 0;
    const auto parsedFilenameSamples = KontaktMapper::scanLibrary(
        wavTestDir.string(), {},
        [&](size_t completed, size_t total, const std::string& path) {
            ++filenameParseCallbacks;
            lastFilenameParseCompleted = completed;
            lastFilenameParseTotal = total;
            assert(std::filesystem::path(path).filename() ==
                   wavPath.filename());
        });
    assert(parsedFilenameSamples.empty());
    assert(filenameParseCallbacks == 1);
    assert(lastFilenameParseCompleted == 1);
    assert(lastFilenameParseTotal == 1);

    // Build compact NCW fixtures in memory. The decoder must consume the NCW
    // block stream directly; no decoded WAV or persistent PCM artifact exists.
    const auto ncwFixtureDir = wavTestDir / "ncw-fixtures";
    std::filesystem::create_directories(ncwFixtureDir);
    auto writeNcwFixture = [&](const std::filesystem::path& path,
                               uint16_t channels, uint16_t bitsPerSample,
                               bool floatSamples, bool midSide,
                               bool deltaEncoded, int16_t blockBitsOverride,
                               const std::vector<std::vector<int32_t>>& source) {
        assert(channels >= 1 && channels <= 2);
        assert(source.size() == channels);
        assert(bitsPerSample == 16 || bitsPerSample == 24 ||
               bitsPerSample == 32);
        const size_t frameCount = source.front().size();
        assert(frameCount > 0 && frameCount <= 512);
        for (const auto& channel : source)
            assert(channel.size() == frameCount);
        assert(!deltaEncoded || (bitsPerSample == 16 && !floatSamples));

        const unsigned int encodedWidth = blockBitsOverride != 0
            ? static_cast<unsigned int>(std::abs(
                static_cast<int>(blockBitsOverride)))
            : deltaEncoded ? 16u : static_cast<unsigned int>(bitsPerSample);
        const size_t payloadBytes = 64u * encodedWidth;
        const uint32_t dataSize = static_cast<uint32_t>(
            channels * (16u + payloadBytes));
        std::vector<uint8_t> bytes(128, 0);
        const uint8_t fileMagic[8] = {
            0x01, 0xA8, 0x9E, 0xD6, 0x31, 0x01, 0x00, 0x00
        };
        std::memcpy(bytes.data(), fileMagic, sizeof(fileMagic));
        auto putU16 = [&](size_t offset, uint16_t value) {
            bytes[offset] = static_cast<uint8_t>(value & 0xffu);
            bytes[offset + 1] = static_cast<uint8_t>(value >> 8);
        };
        auto putU32 = [&](size_t offset, uint32_t value) {
            for (unsigned int byte = 0; byte < 4; ++byte)
                bytes[offset + byte] =
                    static_cast<uint8_t>((value >> (byte * 8)) & 0xffu);
        };
        auto appendU16 = [&](uint16_t value) {
            bytes.push_back(static_cast<uint8_t>(value & 0xffu));
            bytes.push_back(static_cast<uint8_t>(value >> 8));
        };
        auto appendU32 = [&](uint32_t value) {
            for (unsigned int byte = 0; byte < 4; ++byte)
                bytes.push_back(static_cast<uint8_t>(
                    (value >> (byte * 8)) & 0xffu));
        };
        putU16(8, channels);
        putU16(10, bitsPerSample);
        putU32(12, 44100);
        putU32(16, static_cast<uint32_t>(frameCount));
        putU32(20, 120);
        putU32(24, 128);
        putU32(28, dataSize);
        putU32(120, 0);
        putU32(124, dataSize);

        for (uint16_t channelIndex = 0; channelIndex < channels;
             ++channelIndex) {
            std::array<int32_t, 512> padded{};
            for (size_t frame = 0; frame < 512; ++frame) {
                padded[frame] = source[channelIndex][
                    std::min(frame, frameCount - 1)];
            }

            const uint8_t blockMagic[4] = {0x16, 0x0C, 0x9A, 0x3E};
            bytes.insert(bytes.end(), std::begin(blockMagic),
                         std::end(blockMagic));
            const int32_t base = deltaEncoded ? padded[0] : 0;
            appendU32(static_cast<uint32_t>(base));
            const int16_t blockBits = blockBitsOverride != 0
                ? blockBitsOverride
                : static_cast<int16_t>(deltaEncoded
                    ? encodedWidth : -static_cast<int>(encodedWidth));
            appendU16(static_cast<uint16_t>(blockBits));
            const uint16_t flags = static_cast<uint16_t>(
                (floatSamples ? 0x0002u : 0u) |
                (midSide ? 0x0001u : 0u));
            appendU16(flags);
            appendU32(0);

            std::vector<uint8_t> packedPayload(payloadBytes, 0);
            size_t bitCursor = 0;
            for (size_t frame = 0; frame < 512; ++frame) {
                int32_t encoded = padded[frame];
                if (deltaEncoded) {
                    encoded = frame + 1 < 512
                        ? padded[frame + 1] - padded[frame] : 0;
                }
                const uint32_t raw = static_cast<uint32_t>(encoded);
                for (unsigned int bit = 0; bit < encodedWidth; ++bit) {
                    if ((raw & (uint32_t{1} << bit)) != 0) {
                        packedPayload[bitCursor / 8] |=
                            static_cast<uint8_t>(uint8_t{1} <<
                                                 (bitCursor % 8));
                    }
                    ++bitCursor;
                }
            }
            bytes.insert(bytes.end(), packedPayload.begin(),
                         packedPayload.end());
        }

        std::ofstream out(path, std::ios::binary);
        assert(out.good());
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
        assert(out.good());
    };

    const auto directNcwPath = ncwFixtureDir / "C4_v80_RR1.ncw";
    writeNcwFixture(directNcwPath, 2, 16, false, false, false, 0,
        {{16384, -16384, 8192, -8192},
         {-16384, 16384, -8192, 8192}});
    const WavData directNcw = WavLoader::load(directNcwPath.string());
    assert(directNcw.valid);
    assert(directNcw.sampleRate == 44100);
    assert(directNcw.numChannels == 2);
    assert(directNcw.bitsPerSample == 16);
    assert(directNcw.numFrames == 4);
    assert(std::abs(directNcw.leftSamples[0] - 0.5f) < 1e-6f);
    assert(std::abs(directNcw.rightSamples[0] + 0.5f) < 1e-6f);
    assert(std::abs(directNcw.samples[0]) < 1e-7f);

    const auto midSideNcwPath = ncwFixtureDir / "C5_v80_RR1.ncw";
    writeNcwFixture(midSideNcwPath, 2, 16, false, true, false, 0,
        {{0, 16384, -16384, 8192},
         {0, 8192, 4096, -4096}});
    const WavData midSideNcw = WavLoader::load(midSideNcwPath.string());
    assert(midSideNcw.valid);
    assert(std::abs(midSideNcw.leftSamples[1] - 0.75f) < 1e-6f);
    assert(std::abs(midSideNcw.rightSamples[1] - 0.25f) < 1e-6f);
    assert(std::abs(midSideNcw.leftSamples[2] + 0.375f) < 1e-6f);
    assert(std::abs(midSideNcw.rightSamples[2] + 0.625f) < 1e-6f);

    const auto floatNcwPath = ncwFixtureDir / "A4_v64.ncw";
    writeNcwFixture(floatNcwPath, 1, 32, true, false, false, 0,
        {{std::bit_cast<int32_t>(0.5f),
          std::bit_cast<int32_t>(-0.25f),
          std::bit_cast<int32_t>(1.25f),
          std::bit_cast<int32_t>(0.0f)}});
    const WavData floatNcw = WavLoader::load(floatNcwPath.string());
    assert(floatNcw.valid);
    assert(floatNcw.bitsPerSample == 32);
    assert(floatNcw.numChannels == 1);
    assert(std::abs(floatNcw.samples[0] - 0.5f) < 1e-6f);
    assert(std::abs(floatNcw.samples[1] + 0.25f) < 1e-6f);
    assert(std::abs(floatNcw.samples[2] - 1.25f) < 1e-6f);

    const auto deltaNcwPath = ncwFixtureDir / "C6_v96.ncw";
    writeNcwFixture(deltaNcwPath, 1, 16, false, false, true, 0,
        {{1000, 1200, 1600, 1000}});
    const WavData deltaNcw = WavLoader::load(deltaNcwPath.string());
    assert(deltaNcw.valid);
    assert(std::abs(deltaNcw.samples[0] - 1000.0f / 32768.0f) < 1e-6f);
    assert(std::abs(deltaNcw.samples[1] - 1200.0f / 32768.0f) < 1e-6f);
    assert(std::abs(deltaNcw.samples[2] - 1600.0f / 32768.0f) < 1e-6f);

    const auto oneBitNcwPath = ncwFixtureDir / "C7_v32.ncw";
    writeNcwFixture(oneBitNcwPath, 1, 16, false, false, false, -1,
        {{0, -1, 0, -1}});
    const WavData oneBitNcw = WavLoader::load(oneBitNcwPath.string());
    assert(oneBitNcw.valid);
    assert(std::abs(oneBitNcw.samples[0]) < 1e-7f);
    assert(std::abs(oneBitNcw.samples[1] + 1.0f / 32768.0f) < 1e-7f);

    const auto discoveredNcw = WavLoader::findAudioFiles(ncwFixtureDir.string());
    assert(discoveredNcw.size() == 5);
    const auto parsedNcwTake =
        KontaktMapper::parseSamplePath(directNcwPath.string());
    assert(parsedNcwTake.valid);
    assert(parsedNcwTake.midiNote == 60);
    assert(parsedNcwTake.hasVelocityHint);
    const auto mappedNcwTakes = KontaktMapper::scanLibrary(ncwFixtureDir.string());
    assert(mappedNcwTakes.size() == 5);

    const auto corruptNcwPath = ncwFixtureDir / "corrupt.ncw";
    {
        std::ofstream out(corruptNcwPath, std::ios::binary);
        out.write("not-an-ncw-file", 15);
        assert(out.good());
    }
    const WavData corruptNcw = WavLoader::load(corruptNcwPath.string());
    assert(!corruptNcw.valid);
    assert(corruptNcw.error.find("Truncated NCW") != std::string::npos);

    // Kontakt asset inventory identifies instrument presets and monoliths
    // without attempting to unpack or decrypt their private contents.
    auto writeEmptyAsset = [&](const char* name) {
        std::ofstream out(ncwFixtureDir / name, std::ios::binary);
        assert(out.good());
        out.write("ASFI", 4);
        assert(out.good());
    };
    writeEmptyAsset("The Maverick.nki");
    auto writeU16At = [](std::vector<uint8_t>& bytes, size_t offset, uint16_t value) {
        bytes.at(offset) = static_cast<uint8_t>(value & 0xFFu);
        bytes.at(offset + 1) = static_cast<uint8_t>((value >> 8) & 0xFFu);
    };
    auto writeU32At = [](std::vector<uint8_t>& bytes, size_t offset, uint32_t value) {
        for (size_t byte = 0; byte < 4; ++byte)
            bytes.at(offset + byte) = static_cast<uint8_t>((value >> (byte * 8)) & 0xFFu);
    };
    auto writeU64At = [](std::vector<uint8_t>& bytes, size_t offset, uint64_t value) {
        for (size_t byte = 0; byte < 8; ++byte)
            bytes.at(offset + byte) = static_cast<uint8_t>((value >> (byte * 8)) & 0xFFu);
    };
    {
        std::vector<uint8_t> nkiHeader(222, 0);
        writeU32At(nkiHeader, 0, 0x7FA89012u);
        writeU32At(nkiHeader, 4, 0);
        writeU16At(nkiHeader, 8, 272);
        writeU32At(nkiHeader, 10, 0xEA37631Au);
        writeU16At(nkiHeader, 14, 1);
        writeU16At(nkiHeader, 32, 88);
        writeU16At(nkiHeader, 34, 3);
        writeU16At(nkiHeader, 36, 1);
        writeU32At(nkiHeader, 38, 123456u);
        writeU32At(nkiHeader, 42, 1u);
        std::ofstream out(ncwFixtureDir / "The Maverick.nki", std::ios::binary | std::ios::trunc);
        assert(out.good());
        out.write(reinterpret_cast<const char*>(nkiHeader.data()),
                  static_cast<std::streamsize>(nkiHeader.size()));
        assert(out.good());
    }
    writeEmptyAsset("The Maverick.nkm");
    writeEmptyAsset("The Maverick.nkb");
    writeEmptyAsset("The Maverick.nkp");
    writeEmptyAsset("MAVERICK_001.nkx");
    writeEmptyAsset("The Maverick.nkc");
    writeEmptyAsset("The Maverick.nkr");
    writeEmptyAsset("The Maverick.nicnt");
    const KontaktAssetInventory kontaktAssets =
        KontaktMapper::inspectKontaktAssets(ncwFixtureDir.string());
    assert(kontaktAssets.ncwFiles == 6);
    assert(kontaktAssets.nkiInstruments == 1);
    assert(kontaktAssets.nkmMultis == 1);
    assert(kontaktAssets.nkbBanks == 1);
    assert(kontaktAssets.nkpPresets == 1);
    assert(kontaktAssets.nkxMonoliths == 1);
    assert(kontaktAssets.nkcCaches == 1);
    assert(kontaktAssets.nkrResources == 1);
    assert(kontaktAssets.nicntManifests == 1);
    assert(kontaktAssets.nkxBytes == 4);
    assert(kontaktAssets.nkiExamples.size() == 1);
    assert(kontaktAssets.nkiHeaderInfo.size() == 1);
    const auto& nkiHeaderInfo = kontaktAssets.nkiHeaderInfo.front();
    assert(nkiHeaderInfo.validHeader);
    assert(nkiHeaderInfo.format == KontaktPresetFormat::NKSv42);
    assert(nkiHeaderInfo.patchType == 1);
    assert(nkiHeaderInfo.numberOfZones == 88);
    assert(nkiHeaderInfo.numberOfGroups == 3);
    assert(nkiHeaderInfo.numberOfInstruments == 1);
    assert(nkiHeaderInfo.embeddedAudioBytes == 123456u);
    assert(nkiHeaderInfo.monolithFlagKnown && nkiHeaderInfo.isMonolith);
    assert(kontaktAssets.nkxExamples.size() == 1);
    assert(kontaktAssets.nkxExamples.front() == "MAVERICK_001.nkx");

    // NISound is identified from its bounded outer item header only. The
    // parser deliberately does not traverse an EncryptionItem or payload.
    const auto nisFixturePath = ncwFixtureDir / "NISound-header.nki";
    {
        std::vector<uint8_t> nisHeader(72, 0);
        writeU64At(nisHeader, 0, 72);
        writeU32At(nisHeader, 8, 1);
        std::memcpy(nisHeader.data() + 12, "hsin", 4);
        // ItemData: 20-byte header + 4-byte RepositoryRoot payload.
        writeU64At(nisHeader, 40, 24);
        std::memcpy(nisHeader.data() + 48, "DSIN", 4);
        writeU32At(nisHeader, 52, 0x76u);
        writeU32At(nisHeader, 56, 1);
        writeU32At(nisHeader, 60, 1);
        // Child-list header follows the complete ItemData block.
        writeU32At(nisHeader, 64, 1);
        writeU32At(nisHeader, 68, 0);
        std::ofstream out(nisFixturePath, std::ios::binary);
        assert(out.good());
        out.write(reinterpret_cast<const char*>(nisHeader.data()),
                  static_cast<std::streamsize>(nisHeader.size()));
        assert(out.good());
    }
    const auto nisHeaderInfo =
        KontaktMapper::inspectKontaktNkiHeader(nisFixturePath);
    assert(nisHeaderInfo.validHeader);
    assert(nisHeaderInfo.format == KontaktPresetFormat::NISound);

    // AIFF uses big-endian chunk metadata, signed PCM samples, and an 80-bit
    // extended sample-rate field. Decode a known 44.1 kHz mono fixture.
    const auto aiffPath = wavTestDir / "nested" / "piano-test.aiff";
    {
        std::ofstream out(aiffPath, std::ios::binary);
        assert(out.good());
        out.write("FORM", 4);
        writeBEU32(out, 50); // AIFF type + COMM(26) + SSND(20)
        out.write("AIFF", 4);
        out.write("COMM", 4);
        writeBEU32(out, 18);
        writeBEU16(out, 1);       // mono
        writeBEU32(out, 2);       // two sample frames
        writeBEU16(out, 16);      // 16-bit PCM
        writeBEU16(out, 0x400e);  // 44100 Hz extended80 exponent
        const uint8_t rateMantissa[8] = {
            0xac, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
        };
        out.write(reinterpret_cast<const char*>(rateMantissa), sizeof(rateMantissa));
        out.write("SSND", 4);
        writeBEU32(out, 12); // offset + blockSize + two samples
        writeBEU32(out, 0);
        writeBEU32(out, 0);
        writeBEU16(out, 0x4000); // +0.5
        writeBEU16(out, 0xc000); // -0.5
        assert(out.good());
    }
    const WavData aiffAudio = WavLoader::load(aiffPath.string());
    assert(aiffAudio.valid);
    assert(aiffAudio.sampleRate == 44100);
    assert(aiffAudio.numChannels == 1);
    assert(aiffAudio.bitsPerSample == 16);
    assert(aiffAudio.numFrames == 2);
    assert(std::abs(aiffAudio.samples[0] - 0.5f) < 1e-7f);
    assert(std::abs(aiffAudio.samples[1] + 0.5f) < 1e-7f);

    // AIFC fl32 is big-endian IEEE float. Its Pascal compression name is
    // included and the odd COMM chunk size must be correctly padded.
    const auto aifcPath = wavTestDir / "nested" / "float-test.aifc";
    {
        std::ofstream out(aifcPath, std::ios::binary);
        assert(out.good());
        out.write("FORM", 4);
        writeBEU32(out, 60); // AIFC type + padded COMM(32) + SSND(24)
        out.write("AIFC", 4);
        out.write("COMM", 4);
        writeBEU32(out, 23); // 18-byte base + 4-byte compression + empty PString
        writeBEU16(out, 1);
        writeBEU32(out, 2);
        writeBEU16(out, 32);
        writeBEU16(out, 0x400e);
        const uint8_t floatRateMantissa[8] = {
            0xac, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
        };
        out.write(reinterpret_cast<const char*>(floatRateMantissa),
                  sizeof(floatRateMantissa));
        out.write("fl32", 4);
        out.put('\0'); // Empty compression-name Pascal string
        out.put('\0'); // Odd COMM chunk pad byte
        out.write("SSND", 4);
        writeBEU32(out, 16);
        writeBEU32(out, 0);
        writeBEU32(out, 0);
        const uint8_t floatSamples[8] = {
            0x3f, 0x00, 0x00, 0x00, // +0.5f
            0xbf, 0x00, 0x00, 0x00  // -0.5f
        };
        out.write(reinterpret_cast<const char*>(floatSamples),
                  sizeof(floatSamples));
        assert(out.good());
    }
    const WavData aifcAudio = WavLoader::load(aifcPath.string());
    assert(aifcAudio.valid);
    assert(aifcAudio.sampleRate == 44100);
    assert(aifcAudio.bitsPerSample == 32);
    assert(aifcAudio.numFrames == 2);
    assert(std::abs(aifcAudio.samples[0] - 0.5f) < 1e-7f);
    assert(std::abs(aifcAudio.samples[1] + 0.5f) < 1e-7f);

    // A real FLAC bitstream (64 mono frames, 44.1 kHz, 16-bit) generated
    // with libFLAC verifies decoder integration rather than signature sniffing.
    static constexpr uint8_t flacFixture[] = {
        0x66,0x4c,0x61,0x43,0x00,0x00,0x00,0x22,0x10,0x00,0x10,0x00,0x00,0x00,0x4b,0x00,
        0x00,0x4b,0x0a,0xc4,0x40,0xf0,0x00,0x00,0x00,0x40,0xdb,0x1d,0x90,0xf4,0x3e,0xe0,
        0x62,0x46,0x6e,0x7a,0xe1,0xe6,0xd2,0x83,0xeb,0x4d,0x03,0x00,0x00,0x12,0x00,0x00,
        0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x40,0x84,
        0x00,0x00,0x28,0x20,0x00,0x00,0x00,0x72,0x65,0x66,0x65,0x72,0x65,0x6e,0x63,0x65,
        0x20,0x6c,0x69,0x62,0x46,0x4c,0x41,0x43,0x20,0x31,0x2e,0x35,0x2e,0x30,0x20,0x32,
        0x30,0x32,0x35,0x30,0x32,0x31,0x31,0x00,0x00,0x00,0x00,0xff,0xf8,0x69,0x08,0x00,
        0x3f,0xa0,0x46,0x00,0x00,0x11,0xf0,0x21,0x25,0x2b,0x4e,0xb4,0x1c,0x2d,0x80,0x1a,
        0xe7,0x8b,0x00,0x84,0xc4,0x49,0x97,0x46,0xbe,0x78,0xb0,0xa1,0x63,0x4a,0x5b,0x6d,
        0x93,0x11,0x26,0x5d,0x1a,0xf9,0xe2,0xc2,0x85,0x8d,0x29,0x6d,0xb6,0x4c,0x44,0x99,
        0x74,0x6b,0xe7,0x8b,0x0a,0x16,0x34,0xa5,0xb6,0xd9,0x31,0x12,0x65,0xd1,0xaf,0x9e,
        0x2c,0x28,0x58,0xd0,0x05,0xfd
    };
    const auto flacPath = wavTestDir / "tiny-test.flac";
    {
        std::ofstream out(flacPath, std::ios::binary);
        out.write(reinterpret_cast<const char*>(flacFixture),
                  sizeof(flacFixture));
        assert(out.good());
    }
    if (mediaFoundationAvailable) {
        const auto invalidCompressedPath =
            wavTestDir / "invalid-media-source.unsupported";
        {
            std::ofstream out(invalidCompressedPath, std::ios::binary);
            out.write("not an audio stream", 19);
            assert(out.good());
        }
        const WavData invalidCompressed =
            WavLoader::load(invalidCompressedPath.string());
        assert(!invalidCompressed.valid);
        assert(!invalidCompressed.error.empty());
    }

    const WavData flacAudio = WavLoader::load(flacPath.string());
    assert(flacAudio.valid);
    assert(flacAudio.sampleRate == 44100);
    assert(flacAudio.numChannels == 1);
    assert(flacAudio.bitsPerSample == 16);
    assert(flacAudio.numFrames == 64);
    assert(std::abs(flacAudio.samples[0]) < 1e-7f);
    assert(std::abs(flacAudio.samples[4] - (12000.0f / 32768.0f)) < 1e-4f);
    assert(std::abs(flacAudio.samples[12] + (12000.0f / 32768.0f)) < 1e-4f);

    const auto truncatedPath = wavTestDir / "truncated.wav";
    std::filesystem::copy_file(wavPath, truncatedPath);
    std::filesystem::resize_file(truncatedPath,
                                 std::filesystem::file_size(truncatedPath) - 1);
    const WavData truncatedWav = WavLoader::load(truncatedPath.string());
    assert(!truncatedWav.valid);
    reportTestStage("completed: basic WAV/AIFF/AIFC/FLAC fixtures");

    // WAVE_FORMAT_EXTENSIBLE PCM24 with validBitsPerSample==0 uses the
    // container bit depth and sign-extends 24-bit negative samples correctly.
    const auto extensiblePath = wavTestDir / "extensible-24.wav";
    {
        std::ofstream out(extensiblePath, std::ios::binary);
        assert(out.good());
        out.write("RIFF", 4);
        writeU32Le(out, 70); // WAVE(4) + fmt(48) + data(18 incl. pad)
        out.write("WAVE", 4);
        out.write("fmt ", 4);
        writeU32Le(out, 40);
        writeU16Le(out, 0xFFFE); // WAVE_FORMAT_EXTENSIBLE
        writeU16Le(out, 1);
        writeU32Le(out, 48000);
        writeU32Le(out, 48000 * 3);
        writeU16Le(out, 3);
        writeU16Le(out, 24);
        writeU16Le(out, 22); // extension size
        writeU16Le(out, 0);  // zero means valid bits == container bits
        writeU32Le(out, 0);  // channel mask
        writeU32Le(out, 1);  // PCM subtype GUID Data1
        writeU16Le(out, 0);
        writeU16Le(out, 0x0010);
        const uint8_t guidTail[8] = {
            0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71
        };
        out.write(reinterpret_cast<const char*>(guidTail), sizeof(guidTail));
        out.write("data", 4);
        writeU32Le(out, 9);
        const uint8_t pcm24[9] = {
            0x00, 0x00, 0x80, // -1.0
            0x00, 0x00, 0x00, // 0.0
            0xFF, 0xFF, 0x7F  // near +1.0
        };
        out.write(reinterpret_cast<const char*>(pcm24), sizeof(pcm24));
        out.put('\0'); // RIFF pad for odd data chunk size
        assert(out.good());
    }
    const WavData extensibleWav = WavLoader::load(extensiblePath.string());
    assert(extensibleWav.valid);
    assert(extensibleWav.bitsPerSample == 24);
    assert(extensibleWav.numFrames == 3);
    assert(std::abs(extensibleWav.samples[0] + 1.0f) < 1e-7f);
    assert(std::abs(extensibleWav.samples[1]) < 1e-7f);
    assert(extensibleWav.samples[2] > 0.9999f);

    // RF64 replaces RIFF's 32-bit size fields with a leading ds64 chunk.
    // This compact fixture exercises the 64-bit container/data-size path.
    const auto rf64Path = wavTestDir / "rf64-sample.rf64";
    {
        std::ofstream out(rf64Path, std::ios::binary);
        assert(out.good());
        out.write("RF64", 4);
        writeU32Le(out, 0xFFFFFFFFu);
        out.write("WAVE", 4);
        out.write("ds64", 4);
        writeU32Le(out, 40);
        writeU64Le(out, 100); // file size minus the initial 8 bytes
        writeU64Le(out, 4);   // data chunk size
        writeU64Le(out, 2);   // sample-frame count
        writeU32Le(out, 1);   // one auxiliary 64-bit chunk size
        out.write("JUNK", 4);
        writeU64Le(out, 3);
        out.write("JUNK", 4);
        writeU32Le(out, 0xFFFFFFFFu);
        out.write("abc", 3);
        out.put('\0'); // RIFF alignment byte for the odd-sized JUNK chunk
        out.write("fmt ", 4);
        writeU32Le(out, 16);
        writeU16Le(out, 1);
        writeU16Le(out, 1);
        writeU32Le(out, 44100);
        writeU32Le(out, 88200);
        writeU16Le(out, 2);
        writeU16Le(out, 16);
        out.write("data", 4);
        writeU32Le(out, 0xFFFFFFFFu);
        writeU16Le(out, 16384);
        writeU16Le(out, static_cast<uint16_t>(-16384));
        assert(out.good());
    }
    const WavData rf64Audio = WavLoader::load(rf64Path.string());
    assert(rf64Audio.valid);
    assert(rf64Audio.sampleRate == 44100);
    assert(rf64Audio.numFrames == 2);
    assert(std::abs(rf64Audio.samples[0] - 0.5f) < 1e-7f);
    assert(std::abs(rf64Audio.samples[1] + 0.5f) < 1e-7f);

    // RIFX is the big-endian WAVE variant; metadata and signed PCM data must
    // both be byte-swapped, unlike ordinary little-endian RIFF/WAVE.
    const auto rifxPath = wavTestDir / "big-endian-rifx.wav";
    {
        std::ofstream out(rifxPath, std::ios::binary);
        assert(out.good());
        out.write("RIFX", 4);
        writeBEU32(out, 40); // WAVE(4) + fmt(24) + data(12)
        out.write("WAVE", 4);
        out.write("fmt ", 4);
        writeBEU32(out, 16);
        writeBEU16(out, 1);
        writeBEU16(out, 1);
        writeBEU32(out, 44100);
        writeBEU32(out, 88200);
        writeBEU16(out, 2);
        writeBEU16(out, 16);
        out.write("data", 4);
        writeBEU32(out, 4);
        writeBEU16(out, 0x4000);
        writeBEU16(out, 0xC000);
        assert(out.good());
    }
    const WavData rifxAudio = WavLoader::load(rifxPath.string());
    assert(rifxAudio.valid);
    assert(rifxAudio.sampleRate == 44100);
    assert(rifxAudio.numFrames == 2);
    assert(std::abs(rifxAudio.samples[0] - 0.5f) < 1e-7f);
    assert(std::abs(rifxAudio.samples[1] + 0.5f) < 1e-7f);

    // RIFX float32 payloads require endian-aware bit reconstruction too.
    const auto rifxFloatPath = wavTestDir / "big-endian-float.WAVE";
    {
        std::ofstream out(rifxFloatPath, std::ios::binary);
        assert(out.good());
        out.write("RIFX", 4);
        writeBEU32(out, 44); // WAVE(4) + fmt(24) + data(16)
        out.write("WAVE", 4);
        out.write("fmt ", 4);
        writeBEU32(out, 16);
        writeBEU16(out, 3);  // IEEE float
        writeBEU16(out, 1);  // mono
        writeBEU32(out, 48000);
        writeBEU32(out, 48000 * 4);
        writeBEU16(out, 4);
        writeBEU16(out, 32);
        out.write("data", 4);
        writeBEU32(out, 8);
        const uint8_t float32Samples[8] = {
            0x3F, 0x00, 0x00, 0x00, // +0.5f
            0xBF, 0x00, 0x00, 0x00  // -0.5f
        };
        out.write(reinterpret_cast<const char*>(float32Samples),
                  sizeof(float32Samples));
        assert(out.good());
    }
    const WavData rifxFloatAudio = WavLoader::load(rifxFloatPath.string());
    assert(rifxFloatAudio.valid);
    assert(rifxFloatAudio.bitsPerSample == 32);
    assert(std::abs(rifxFloatAudio.samples[0] - 0.5f) < 1e-7f);
    assert(std::abs(rifxFloatAudio.samples[1] + 0.5f) < 1e-7f);

    // WAVE_FORMAT_EXTENSIBLE's 5.1 speaker mask is honored during fold-down.
    // An isolated LFE signal must not leak into the tonal measurement signal.
    const auto surroundPath = wavTestDir / "surround-lfe.wav";
    {
        std::ofstream out(surroundPath, std::ios::binary);
        assert(out.good());
        out.write("RIFF", 4);
        writeU32Le(out, 72); // WAVE(4) + fmt(48) + data(20)
        out.write("WAVE", 4);
        out.write("fmt ", 4);
        writeU32Le(out, 40);
        writeU16Le(out, 0xFFFE);
        writeU16Le(out, 6);
        writeU32Le(out, 48000);
        writeU32Le(out, 48000 * 12);
        writeU16Le(out, 12);
        writeU16Le(out, 16);
        writeU16Le(out, 22);
        writeU16Le(out, 16);
        writeU32Le(out, 0x3F); // FL, FR, FC, LFE, BL, BR
        writeU32Le(out, 1);
        writeU16Le(out, 0);
        writeU16Le(out, 0x0010);
        const uint8_t guidTail[8] = {
            0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71
        };
        out.write(reinterpret_cast<const char*>(guidTail), sizeof(guidTail));
        out.write("data", 4);
        writeU32Le(out, 12);
        writeU16Le(out, 0);
        writeU16Le(out, 0);
        writeU16Le(out, 0);
        writeU16Le(out, 32767); // LFE only
        writeU16Le(out, 0);
        writeU16Le(out, 0);
        assert(out.good());
    }
    const WavData surroundAudio = WavLoader::load(surroundPath.string());
    assert(surroundAudio.valid);
    assert(surroundAudio.numChannels == 6);
    assert(surroundAudio.numFrames == 1);
    assert(std::abs(surroundAudio.samples[0]) < 1e-7f);

    // The discovered fixtures include WAV, RF64, RIFX, AIFF, AIFC, FLAC,
    // WAVE_FORMAT_EXTENSIBLE, and a deliberately truncated WAV.
    const auto discoveredAudio = WavLoader::findAudioFiles(wavTestDir.string());
    assert(discoveredAudio.size() == 16);

    // SFZ path normalization works on both Windows and POSIX and malformed
    // integer opcodes are ignored rather than throwing out of measurement.
    const auto sfzDir = wavTestDir / "mappings";
    std::filesystem::create_directories(sfzDir);
    const auto sfzPath = sfzDir / "piano.sfz";
    {
        std::ofstream out(sfzPath);
        out << "default_path=samples\n"
               "<region>\n"
               "sample=\"C4 close.wav\"\n"
               "key=60\n"
               "tune=81\n"
               "lovel=20\n"
               "hivel=120\n"
               "<region>\n"
               "sample=samples/bad.wav\n"
               "key=not-a-number\n";
    }
    const auto defaultVelocitySfzPath = sfzDir / "default-velocity.sfz";
    {
        std::ofstream out(defaultVelocitySfzPath);
        out << "<region> sample=\"single-layer C4.wav\" key=60\n";
    }
    const auto defaultVelocityRegions =
        SfzParser::parse(defaultVelocitySfzPath.string(), sfzDir.string());
    assert(defaultVelocityRegions.size() == 1);
    assert(defaultVelocityRegions[0].velocityRangeKnown);
    assert(!defaultVelocityRegions[0].hasExplicitVelocityMapping);
    assert(defaultVelocityRegions[0].midiVelocityMin == 1);
    assert(defaultVelocityRegions[0].midiVelocityMax == 127);
    // Do not let this temporary fixture alter the later recursive SFZ
    // discovery-count regression test.
    std::filesystem::remove(defaultVelocitySfzPath);

    const auto parsedRegions = SfzParser::parse(sfzPath.string(), sfzDir.string());
    assert(parsedRegions.size() == 1);
    assert(parsedRegions[0].midiNote == 60);
    assert(std::abs(parsedRegions[0].pitchTuneCents - 81.0f) < 1.0e-6f);
    assert(parsedRegions[0].hasExplicitVelocityMapping);
    assert(!parsedRegions[0].hasVelocityHint);
    assert(std::abs(parsedRegions[0].velocityMin - 20.0f / 127.0f) < 1e-6f);
    assert(std::filesystem::path(parsedRegions[0].path) ==
           sfzDir / "samples" / "C4 close.wav");

    // Real-world SFZ libraries commonly put several opcodes and even several
    // section tags on one line. Control/global/group opcodes are inherited by
    // regions, quoted and unquoted sample paths may contain spaces, and note ranges map to
    // their midpoint when no explicit pitch center is supplied.
    reportTestStage("starting: multi-region SFZ fixtures");
    const auto layeredSfzPath = sfzDir / "layered-piano.sfz";
    {
        std::ofstream out(layeredSfzPath);
        assert(out.good());
        out << "<control> default_path=\"alternate samples\"\n"
               "<global> lovel=12 hivel=96\n"
               "<group> group=17 seq_length=3 transpose=1\n"
               "<region> sample=\"Grand Piano/Sample C4.wav\" key=60 seq_position=2 tune=81 "
               "mic_type=\"Neumann KM184\" mic_position=\"Close ORTF\" "
               "mic_orientation=cardioid "
               "mic_distance_mm=250 micdelay=0.35ms "
               "mic_azimuth_deg=45 mic_elevation_deg=-10\n"
               "<region> sample=\"Grand Piano/Range D4.wav\" lokey=61 hikey=64 seq_position=3\n"
               "<group> group=18 lovel=30 hivel=80 "
               "<region> sample=E4.wav pitch_keycenter=65 trigger=release // trailing comment\n"
               "<region> sample=Pedal_Down.wav label=pedal_down\n"
               "<region> sample=\"Grand Piano/Note Attack F4.wav\" key=65 "
               "trigger=attack\n"
               "<region> sample=\"Grand Piano/Mic Distance G4.wav\" key=67 "
               "mic_type=DPA mic_position=Room mic_distance_m=1.25 "
               "mic_delay=1.25\n"
               // VCSL Kawai SFZ uses an unquoted path containing spaces.
               "<region> sample=Grand Piano, Kawai/Sustains/Kawai C4.wav "
               "key=60 lovel=55 hivel=83 seq_position=1\n";
    }
    const auto layeredRegions =
        SfzParser::parse(layeredSfzPath.string(), sfzDir.string());
    reportTestStage("completed: multi-region SFZ parse");
    assert(layeredRegions.size() == 7);
    assert(layeredRegions[6].rawName ==
           "Grand Piano, Kawai/Sustains/Kawai C4.wav");
    assert(layeredRegions[6].midiNote == 60);
    assert(layeredRegions[6].midiVelocityMin == 55);
    assert(layeredRegions[6].midiVelocityMax == 83);
    assert(layeredRegions[6].roundRobin == 1);
    assert(layeredRegions[0].midiNote == 60);
    assert(layeredRegions[0].groupId == 17);
    assert(layeredRegions[0].roundRobin == 2);
    assert(layeredRegions[0].velocityRangeKnown);
    assert(layeredRegions[0].hasExplicitVelocityMapping);
    assert(!layeredRegions[0].hasVelocityHint);
    assert(layeredRegions[0].midiVelocityMin == 12);
    assert(layeredRegions[0].midiVelocityMax == 96);
    assert(std::abs(layeredRegions[0].pitchTuneCents - 181.0f) < 1.0e-6f);
    assert(layeredRegions[0].micType == "Neumann KM184");
    assert(layeredRegions[0].micPositionName == "Close ORTF");
    assert(layeredRegions[0].mic == KontaktMicPosition::Close);
    assert(layeredRegions[0].micOrientation == "cardioid");
    assert(std::abs(layeredRegions[0].micDistanceMeters - 0.25f) < 1e-6f);
    assert(std::abs(layeredRegions[0].explicitMicDelayMs - 0.35f) < 1e-5f);
    assert(layeredRegions[0].micDirectionMeasured);
    assert(std::abs(layeredRegions[0].micAzimuthDegrees - 45.0f) < 1e-6f);
    assert(std::abs(layeredRegions[0].micElevationDegrees + 10.0f) < 1e-6f);
    assert(std::abs(layeredRegions[0].velocityMin - 12.0f / 127.0f) < 1e-6f);
    assert(std::abs(layeredRegions[0].velocityMax - 96.0f / 127.0f) < 1e-6f);
    assert(std::filesystem::path(layeredRegions[0].path) ==
           sfzDir / "alternate samples" / "Grand Piano" / "Sample C4.wav");
    assert(layeredRegions[1].midiNote == 62);
    assert(layeredRegions[1].groupId == 17);
    assert(layeredRegions[1].roundRobin == 3);
    // Region-level tune=81 on region 0 must not leak into the next region;
    // only the enclosing group's transpose=1 semitone is inherited.
    assert(std::abs(layeredRegions[1].pitchTuneCents - 100.0f) < 1.0e-6f);
    assert(layeredRegions[2].midiNote == 65);
    assert(layeredRegions[2].groupId == 18);
    // Starting a new group clears the prior group's transpose as well.
    assert(std::abs(layeredRegions[2].pitchTuneCents) < 1.0e-6f);
    assert(std::abs(layeredRegions[6].pitchTuneCents) < 1.0e-6f);
    assert(layeredRegions[2].articulation == KontaktArticulation::KeyRelease);
    assert(std::abs(layeredRegions[2].velocityMin - 30.0f / 127.0f) < 1e-6f);
    assert(std::abs(layeredRegions[2].velocityMax - 80.0f / 127.0f) < 1e-6f);
    assert(layeredRegions[3].midiNote == -1);
    assert(layeredRegions[3].articulation == KontaktArticulation::PedalDown);
    assert(layeredRegions[4].midiNote == 65);
    assert(layeredRegions[4].articulation == KontaktArticulation::Sustain);
    assert(layeredRegions[5].midiNote == 67);
    assert(layeredRegions[5].micType == "DPA");
    assert(layeredRegions[5].micPositionName == "Room");
    assert(std::abs(layeredRegions[5].micDistanceMeters - 1.25f) < 1e-6f);
    assert(std::abs(layeredRegions[5].explicitMicDelayMs - 1.25f) < 1e-5f);

    // SFZ note opcodes accept musical pitch names as well as MIDI integers.
    // This matches real libraries that spell the 88-key range A0 through C8.
    const auto noteNameSfzPath = sfzDir / "piano-note-names.sfz";
    {
        std::ofstream out(noteNameSfzPath);
        assert(out.good());
        out << "<region> sample=A0.wav key=a0\n"
               "<region> sample=A-sharp0.wav pitch_keycenter=a#0\n"
               "<region> sample=D-flat4.wav key=db4\n"
               // Ivy Piano in 162 has C4 Take regions without pitch_keycenter;
               // their key is defined only by lokey/hikey.
               "<region> sample=C4.wav lokey=c4 hikey=c4\n"
               "<region> sample=C8.wav lokey=c8 hikey=c8\n";
    }
    const auto noteNameRegions =
        SfzParser::parse(noteNameSfzPath.string(), sfzDir.string());
    assert(noteNameRegions.size() == 5);
    assert(noteNameRegions[0].midiNote == 21);  // A0
    assert(noteNameRegions[1].midiNote == 22);  // A#0
    assert(noteNameRegions[2].midiNote == 61);  // Db4 / C#4
    assert(noteNameRegions[3].midiNote == 60);  // C4 from lokey/hikey only
    assert(noteNameRegions[4].midiNote == 108); // C8
    static constexpr const char* sharpNoteNames[12] = {
        "C", "C#", "D", "D#", "E", "F",
        "F#", "G", "G#", "A", "A#", "B"
    };
    for (int expectedMidi = 21; expectedMidi <= 108; ++expectedMidi) {
        const std::string pitchName =
            std::string(sharpNoteNames[expectedMidi % 12]) +
            std::to_string(expectedMidi / 12 - 1);
        int parsedMidi = -1;
        assert(SfzParser::parseMidiNoteValue(pitchName, parsedMidi));
        assert(parsedMidi == expectedMidi);
    }

    // Ivy Audio - Piano in 162 stores its two SFZ files in the instrument
    // folder and the actual FLAC files one directory below in "Piano in 162
    // Samples". Selecting the sample folder must still discover both SFZs.
    const auto ivyInstrumentRoot = sfzDir / "Ivy Audio - Piano in 162 sfz";
    const auto ivySampleRoot = ivyInstrumentRoot / "Piano in 162 Samples";
    const auto ivyAmbientDir = ivySampleRoot / "Ambient" / "PedalOffAmbient";
    const auto ivyCloseDir = ivySampleRoot / "Close" / "PedalOffClose";
    std::filesystem::create_directories(ivyAmbientDir);
    std::filesystem::create_directories(ivyCloseDir);
    const auto ivyAmbientSample =
        ivyAmbientDir / "01-PedalOffPianissimo1Ambient.flac";
    const auto ivyCloseSample =
        ivyCloseDir / "01-PedalOffPianissimo1Close.flac";
    for (const auto& samplePath : {ivyAmbientSample, ivyCloseSample}) {
        std::ofstream out(samplePath, std::ios::binary);
        out.write("fixture", 7);
        assert(out.good());
    }
    const auto ivyAmbientSfz = ivyInstrumentRoot / "IvyAudio-PianoIn162-Ambient.sfz";
    const auto ivyCloseSfz = ivyInstrumentRoot / "IvyAudio-PianoIn162-Close.sfz";
    {
        std::ofstream out(ivyAmbientSfz);
        assert(out.good());
        out << "<region> sample=Piano in 162 Samples\\Ambient\\PedalOffAmbient\\01-PedalOffPianissimo1Ambient.flac\n"
               "lokey=a0 hikey=a0 pitch_keycenter=a0 hivel=33\n";
    }
    {
        std::ofstream out(ivyCloseSfz);
        assert(out.good());
        out << "<region> sample=Piano in 162 Samples\\Close\\PedalOffClose\\01-PedalOffPianissimo1Close.flac\n"
               "lokey=a0 hikey=a0 pitch_keycenter=a0 hivel=33\n";
    }
    assert(SfzParser::findSfzFiles(ivySampleRoot.string()).empty());
    const auto discoveredIvySfz =
        SfzParser::findSfzFilesForSampleDirectory(ivySampleRoot.string());
    assert(discoveredIvySfz.size() == 2);
    for (const auto& ivySfz : discoveredIvySfz) {
        const auto regions = SfzParser::parse(ivySfz);
        assert(regions.size() == 1);
        assert(regions.front().midiNote == 21);
        assert(std::filesystem::is_regular_file(regions.front().path));
        assert(std::filesystem::weakly_canonical(regions.front().path).string()
               .find(std::filesystem::weakly_canonical(ivySampleRoot).string()) == 0);
    }

    // Filename fallback for this bank uses a one-based 01-88 key index.
    // PedalOff / PedalOn in a note filename are pedal-state labels, not
    // standalone pedal-event recordings.
    for (int keyIndex = 1; keyIndex <= 88; ++keyIndex) {
        const std::string keyLabel = keyIndex < 10
            ? "0" + std::to_string(keyIndex) : std::to_string(keyIndex);
        const std::string filename = keyLabel +
            "-PedalOffPianissimo1Ambient.flac";
        const auto fallback = KontaktMapper::parseSamplePath(
            (ivyAmbientDir / filename).string());
        assert(fallback.valid);
        assert(fallback.midiNote == 20 + keyIndex);
        assert(fallback.articulation == KontaktArticulation::Unknown);
        assert(fallback.mic == KontaktMicPosition::Ambient);
    }
    const auto pedalOnClose = KontaktMapper::parseSamplePath(
        (ivyCloseDir / "88-PedalOnPianissimo1Close.flac").string());
    assert(pedalOnClose.valid);
    assert(pedalOnClose.midiNote == 108);
    assert(pedalOnClose.articulation == KontaktArticulation::Unknown);
    assert(pedalOnClose.mic == KontaktMicPosition::Close);

    const auto discoveredSfz = SfzParser::findSfzFiles(wavTestDir.string());
    assert(discoveredSfz.size() == 5);

    // Filename-mapped Take layers preserve the note token ahead of velocity,
    // RR and microphone numbers in the same filename.
    const auto namedTakeDir = wavTestDir / "named-takes";
    std::filesystem::create_directories(namedTakeDir);
    const std::array<const char*, 11> namedTakeFiles{{
        "C4_vel64_RR1_Neumann_Close_dist25cm_az_45deg_el_-10deg.wav",
        "C4_vel96_RR2_Neumann_Close_dist25cm.wav",
        "C4_v80_RR5_Neumann_Close_dist25cm.wav",
        "C4_velocity20-100_RR3_group7_DPA_Room_cardioid.wav",
        "key_press.wav",
        "key_release.wav",
        "hammer_noise.wav",
        "action.wav",
        "damper.wav",
        "pedal_down.wav",
        "pedal_up.wav"
    }};
    for (const char* filename : namedTakeFiles) {
        std::ofstream out(namedTakeDir / filename, std::ios::binary);
        out.write("fixture", 7);
        assert(out.good());
    }
    // Probe metadata tokens in increasing complexity before scanning the
    // directory. This makes Windows CRT fast-fail reports attributable to one
    // exact annotation rather than the whole recursive scan.
    const std::array<const char*, 7> metadataProbes{{
        "C4.wav",
        "C4_vel64_RR1.wav",
        "C4_vel64_RR1_Neumann.wav",
        "C4_vel64_RR1_Neumann_Close.wav",
        "C4_vel64_RR1_Neumann_Close_dist25cm.wav",
        "C4_vel64_RR1_Neumann_Close_dist25cm_az_45deg.wav",
        "C4_vel64_RR1_Neumann_Close_dist25cm_az_45deg_el_-10deg.wav"
    }};
    for (const char* probe : metadataProbes) {
        reportTestStage((std::string("metadata probe: ") + probe).c_str());
        const auto parsed =
            KontaktMapper::parseSamplePath((namedTakeDir / probe).string());
        assert(parsed.valid);
        reportTestStage("metadata probe passed");
    }

    // Parse each synthetic filename independently before recursive discovery
    // so a malformed token cannot obscure which Take/event mapping fails.
    for (const char* filename : namedTakeFiles) {
        reportTestStage((std::string("parse filename: ") + filename).c_str());
        const auto singleTake =
            KontaktMapper::parseSamplePath((namedTakeDir / filename).string());
        assert(singleTake.valid);
        reportTestStage("parsed filename successfully");
    }
    reportTestStage("starting: named Take and event scan");
    const auto namedTakes = KontaktMapper::scanLibrary(namedTakeDir.string());
    reportTestStage("completed: named Take and event scan");
    assert(namedTakes.size() == namedTakeFiles.size());
    for (const auto& take : namedTakes) {
        if (take.articulation == KontaktArticulation::Sustain)
            assert(take.midiNote == 60);
        else
            assert(take.midiNote == -1 || (take.midiNote >= 21 && take.midiNote <= 108));
    }
    const auto exactVelocityTake = std::find_if(
        namedTakes.begin(), namedTakes.end(),
        [](const KontaktSampleRef& take) {
            return take.midiVelocityMin == 64 && take.midiVelocityMax == 64;
        });
    assert(exactVelocityTake != namedTakes.end());
    assert(exactVelocityTake->velocityRangeKnown);
    assert(exactVelocityTake->hasVelocityHint);
    assert(!exactVelocityTake->hasExplicitVelocityMapping);
    assert(exactVelocityTake->roundRobin == 1);
    assert(exactVelocityTake->micType == "neumann");
    assert(exactVelocityTake->micPositionName == "Close");
    assert(std::abs(exactVelocityTake->micDistanceMeters - 0.25f) < 1e-6f);
    assert(exactVelocityTake->micDirectionMeasured);
    assert(std::abs(exactVelocityTake->micAzimuthDegrees - 45.0f) < 1e-6f);
    assert(std::abs(exactVelocityTake->micElevationDegrees + 10.0f) < 1e-6f);
    const auto rangeTake = std::find_if(
        namedTakes.begin(), namedTakes.end(),
        [](const KontaktSampleRef& take) {
            return take.midiVelocityMin == 20 && take.midiVelocityMax == 100;
        });
    assert(rangeTake != namedTakes.end());
    assert(rangeTake->roundRobin == 3);
    assert(rangeTake->groupId == 7);
    assert(rangeTake->micType == "dpa");
    assert(rangeTake->micPositionName == "Room");
    assert(exactVelocityTake->takeId != rangeTake->takeId);
    const auto compactVelocityTake = std::find_if(
        namedTakes.begin(), namedTakes.end(),
        [](const KontaktSampleRef& take) {
            return take.midiVelocityMin == 80 && take.midiVelocityMax == 80;
        });
    assert(compactVelocityTake != namedTakes.end());
    assert(compactVelocityTake->velocityRangeKnown);
    assert(compactVelocityTake->roundRobin == 5);
    assert(compactVelocityTake->takeId != exactVelocityTake->takeId);

    // A filename hint must fill every SFZ region that references the same
    // sample path, while preserving region-specific keys/groups and explicit
    // SFZ velocity bounds.
    KontaktSampleRef regionA;
    regionA.path = exactVelocityTake->path;
    regionA.midiNote = 60;
    KontaktSampleRef regionB = regionA;
    regionB.midiNote = 61;
    regionB.groupId = 5;
    KontaktSampleRef explicitRegion = regionA;
    explicitRegion.midiNote = 62;
    explicitRegion.hasExplicitVelocityMapping = true;
    explicitRegion.velocityRangeKnown = true;
    explicitRegion.midiVelocityMin = 12;
    explicitRegion.midiVelocityMax = 96;
    explicitRegion.velocityMin = 12.0f / 127.0f;
    explicitRegion.velocityMax = 96.0f / 127.0f;
    std::vector<KontaktSampleRef> mappedRegions{
        regionA, regionB, explicitRegion
    };
    const std::vector<KontaktSampleRef> filenameMetadata{*exactVelocityTake};
    KontaktMapper::mergeFilenameMetadata(mappedRegions, filenameMetadata);
    assert(mappedRegions.size() == 3);
    assert(mappedRegions[0].midiNote == 60);
    assert(mappedRegions[1].midiNote == 61);
    assert(mappedRegions[1].groupId == 5);
    for (size_t i = 0; i < 2; ++i) {
        assert(mappedRegions[i].velocityRangeKnown);
        assert(mappedRegions[i].hasVelocityHint);
        assert(!mappedRegions[i].hasExplicitVelocityMapping);
        assert(mappedRegions[i].midiVelocityMin == 64);
        assert(mappedRegions[i].midiVelocityMax == 64);
        assert(mappedRegions[i].mic == KontaktMicPosition::Close);
    }
    assert(mappedRegions[2].hasExplicitVelocityMapping);
    assert(mappedRegions[2].midiVelocityMin == 12);
    assert(mappedRegions[2].midiVelocityMax == 96);
    assert(mappedRegions[2].mic == KontaktMicPosition::Close);

    const auto findEvent = [&](KontaktArticulation articulation) {
        return std::find_if(namedTakes.begin(), namedTakes.end(),
            [articulation](const KontaktSampleRef& sample) {
                return sample.articulation == articulation;
            });
    };
    assert(findEvent(KontaktArticulation::KeyPress) != namedTakes.end());
    assert(findEvent(KontaktArticulation::KeyRelease) != namedTakes.end());
    assert(findEvent(KontaktArticulation::Hammer) != namedTakes.end());
    assert(findEvent(KontaktArticulation::Action) != namedTakes.end());
    assert(findEvent(KontaktArticulation::Damper) != namedTakes.end());
    assert(findEvent(KontaktArticulation::PedalDown) != namedTakes.end());
    assert(findEvent(KontaktArticulation::PedalUp) != namedTakes.end());

    std::filesystem::remove_all(wavTestDir);
    shutdownMediaFoundation();
    reportTestStage("completed: expanded audio formats, Media Foundation fallback and SFZ fixtures");
    reportTestStage("starting: mechanical event analysis");

    // Event analysis records onset/active duration and spectral characteristics
    // independently of pitched-note fundamental detection.
    std::vector<float> mechanicalEvent(8192, 0.0f);
    for (size_t i = 480; i < mechanicalEvent.size(); ++i) {
        const float t = static_cast<float>(i - 480) / 48000.0f;
        mechanicalEvent[i] = 0.7f * std::exp(-t * 36.0f) *
            std::sin(2.0f * kPi * 1800.0f * t);
    }
    const auto eventMetrics = AnalysisPipeline::analyzeEvent(
        mechanicalEvent.data(), mechanicalEvent.size(), 48000.0f);
    assert(eventMetrics.measured);
    assert(eventMetrics.onsetDelayMs >= 5.0f);
    assert(eventMetrics.durationMs > 5.0f);
    assert(eventMetrics.peakLevel > 0.1f);
    assert(eventMetrics.spectralCentroidHz > 0.0f);
    assert(eventMetrics.bandDecayMeasured);
    for (float rate : eventMetrics.bandDecayRates)
        assert(std::isfinite(rate));
    reportTestStage("completed: mechanical event analysis");
    reportTestStage("starting: stereo pitch analysis");

    // Stereo metrics are retained alongside the mono pitch-analysis signal.
    std::vector<float> stereoLeft(8192);
    std::vector<float> stereoRight(8192);
    for (size_t i = 0; i < stereoLeft.size(); ++i) {
        const float phase = 2.0f * kPi * 440.0f *
                            static_cast<float>(i) / 48000.0f;
        stereoLeft[i] = 0.8f * std::sin(phase);
        stereoRight[i] = 0.2f * std::sin(phase - 2.0f * kPi * 8.0f / 48000.0f);
    }
    const auto stereoMetrics = AnalysisPipeline::analyze(
        stereoLeft.data(), stereoLeft.size(), 48000.0f, 440.0f,
        stereoLeft.data(), stereoRight.data());
    assert(stereoMetrics.stereoPan < -0.3f);
    assert(stereoMetrics.stereoWidth > 0.1f);
    assert(std::abs(stereoMetrics.interChannelDelayMs) < 2.5f);
    assert(stereoMetrics.spectralCentroidHz > 0.0f);
    reportTestStage("completed: stereo pitch analysis");
    reportTestStage("starting: static SFZ note analysis");

    // A single measured SFZ key (without velocity-layer metadata) still has
    // measured onset and 10%-to-90% attack timing. This provenance is separate
    // from hasMeasuredVelocityTake.
    MeasurementEngine singleSampleMeasurement;
    const KeyProfile measuredStaticSample = singleSampleMeasurement.analyzeNote(
        stereoLeft.data(), stereoLeft.size(), 48000.0f, 60);
    assert(measuredStaticSample.hasMeasuredAttackTiming);
    assert(std::isfinite(measuredStaticSample.onsetDelayMs));
    assert(measuredStaticSample.onsetDelayMs >= 0.0f);
    assert(measuredStaticSample.attackTime > 0.0f);
    assert(!measuredStaticSample.hasMeasuredVelocityTake);
    reportTestStage("completed: static SFZ note analysis");
    reportTestStage("starting: partial phase analysis");
    const auto measured440 = std::min_element(
        stereoMetrics.partials.begin(), stereoMetrics.partials.end(),
        [](const Partial& left, const Partial& right) {
            return std::abs(left.frequencyRatio - 1.0f) <
                   std::abs(right.frequencyRatio - 1.0f);
        });
    assert(measured440 != stereoMetrics.partials.end());
    assert(std::abs(measured440->frequencyRatio * 440.0f - 440.0f) < 4.0f);

    // The partial-phase estimator must preserve a known attack phase rather
    // than leaving every harmonic at the renderer's default phase of zero.
    constexpr float sourcePhase = 0.73f;
    std::vector<float> phasedSine(8192);
    for (size_t i = 0; i < phasedSine.size(); ++i) {
        const float t = static_cast<float>(i) / 48000.0f;
        phasedSine[i] = 0.7f * std::cos(
            2.0f * kPi * 440.0f * t + sourcePhase);
    }
    std::vector<PartialRefiner::RefinedPartial> phaseFixture{
        {440.0f, 1.0f, 0.0f, 1.0f, 1}
    };
    PartialRefiner::estimatePhases(
        phaseFixture, phasedSine.data(), phasedSine.size(), 48000.0f, 0.0f);
    assert(std::abs(phaseFixture.front().phase - sourcePhase) < 0.05f);

    // Phase must be estimated at the final model-blended render frequency,
    // and compensate for the resonator's advance-before-first-output step.
    constexpr float renderedPartialFrequency = 445.0f;
    std::vector<float> renderedFrequencySine(8192);
    for (size_t i = 0; i < renderedFrequencySine.size(); ++i) {
        const float t = static_cast<float>(i) / 48000.0f;
        renderedFrequencySine[i] = 0.7f * std::cos(
            2.0f * kPi * renderedPartialFrequency * t + sourcePhase);
    }
    std::vector<Partial> renderedPhaseFixture{
        {renderedPartialFrequency / 440.0f, 1.0f, 0.0f, 0.01f, 0.0f, 1.0f}
    };
    PartialRefiner::estimateEnginePhases(
        renderedPhaseFixture, renderedFrequencySine.data(),
        renderedFrequencySine.size(), 48000.0f, 440.0f, 0.0f);
    ResonatorSoA phaseAlignedRenderer;
    phaseAlignedRenderer.setup(
        0, renderedPartialFrequency, 0.0f, 1.0f, 48000.0f);
    phaseAlignedRenderer.exciteAtOutputPhase(
        0, 0.7f, renderedPhaseFixture.front().phase,
        renderedPartialFrequency);
    const float firstRenderedSample = phaseAlignedRenderer.process();
    assert(std::abs(firstRenderedSample -
                    renderedFrequencySine.front()) < 0.01f);
    reportTestStage("completed: partial phase analysis");
    reportTestStage("starting: partial energy and stiff-string analysis");

    // The partial bank must preserve relative spectral ratios while keeping
    // the sum of squared lane amplitudes bounded. Peak-only normalization
    // allowed dense piano spectra to overload the voice and master bus.
    const std::vector<PartialRefiner::RefinedPartial> energyFixture{
        {110.0f, 1.0f, 0.0f, 1.0f, 1},
        {220.0f, 0.5f, 0.0f, 1.0f, 2},
        {330.0f, 0.25f, 0.0f, 1.0f, 3}
    };
    const auto energyNormalized = PartialRefiner::toEnginePartials(
        energyFixture, 110.0f, 0.0f);
    double partialEnergy = 0.0;
    for (const auto& partial : energyNormalized)
        partialEnergy += static_cast<double>(partial.amplitude) *
                         partial.amplitude;
    assert(std::abs(partialEnergy - 1.0) < 1.0e-5);
    assert(std::abs(energyNormalized[1].amplitude /
                    energyNormalized[0].amplitude - 0.5f) < 1.0e-5f);

    // Piano unison strings produce several close spectral lines. Estimate
    // the individual cent offsets from their sustained upper partial, and do
    // not invent split strings when the source contains only one oscillator.
    {
        constexpr float unisonRate = 48000.0f;
        constexpr float unisonCenter = 1760.0f;
        constexpr size_t unisonFrames = 120000;
        const std::array<float, 3> expectedDetune{-2.4f, 0.0f, 2.4f};
        const std::array<float, 3> stringAmplitudes{0.45f, 0.40f, 0.35f};
        const std::array<float, 3> stringPhases{0.20f, -0.80f, 1.10f};
        std::vector<float> unisonSignal(unisonFrames, 0.0f);
        for (size_t frame = 0; frame < unisonSignal.size(); ++frame) {
            const float time = static_cast<float>(frame) / unisonRate;
            for (size_t stringIndex = 0; stringIndex < 3; ++stringIndex) {
                const float frequency = unisonCenter *
                    centsToRatio(expectedDetune[stringIndex]);
                unisonSignal[frame] += stringAmplitudes[stringIndex] *
                    std::cos(kTwoPi * frequency * time +
                             stringPhases[stringIndex]);
            }
        }
        const auto unison = UnisonDetuneEstimator::estimate(
            unisonSignal.data(), unisonSignal.size(), unisonRate,
            unisonCenter, 3, 0.0f, 0.0f);
        assert(unison.measured);
        assert(unison.stringCount == 3);
        for (size_t stringIndex = 0; stringIndex < 3; ++stringIndex)
            assert(std::abs(unison.detuneCents[stringIndex] -
                            expectedDetune[stringIndex]) < 0.35f);

        std::vector<float> singleStringSignal(unisonFrames);
        for (size_t frame = 0; frame < singleStringSignal.size(); ++frame) {
            const float time = static_cast<float>(frame) / unisonRate;
            singleStringSignal[frame] =
                0.7f * std::cos(kTwoPi * unisonCenter * time + 0.4f);
        }
        const auto singleString = UnisonDetuneEstimator::estimate(
            singleStringSignal.data(), singleStringSignal.size(), unisonRate,
            unisonCenter, 3, 0.0f, 0.0f);
        assert(!singleString.measured);
        assert(singleString.detuneCents[0] == 0.0f);
        assert(singleString.detuneCents[1] == 0.0f);
        assert(singleString.detuneCents[2] == 0.0f);
    }

    // A controlled synthetic partial must recover independent per-string
    // onset magnitudes and phases, not just the shared frequency offsets.
    {
        constexpr float sampleRate = 48000.0f;
        constexpr float centerFrequency = 1760.0f;
        constexpr size_t frames = 120000;
        const std::array<float, 3> detunes{-2.4f, 0.0f, 2.4f};
        const std::array<float, 3> amplitudes{0.45f, 0.40f, 0.35f};
        const std::array<float, 3> phases{0.20f, -0.80f, 1.10f};
        std::vector<float> signal(frames, 0.0f);
        for (size_t frame = 0; frame < frames; ++frame) {
            const float time = static_cast<float>(frame) / sampleRate;
            const float envelope = std::exp(-0.18f * time);
            for (size_t stringIndex = 0; stringIndex < 3; ++stringIndex) {
                const float frequency =
                    centerFrequency * centsToRatio(detunes[stringIndex]);
                signal[frame] += envelope * amplitudes[stringIndex] *
                    std::cos(kTwoPi * frequency * time + phases[stringIndex]);
            }
        }

        const auto fit = UnisonPartialPhasorEstimator::estimate(
            signal.data(), signal.size(), sampleRate, centerFrequency, 3,
            detunes, 0.0f, 0.005f, 0.18f);
        assert(fit.measured);
        assert(fit.stringCount == 3);
        const float amplitudeNorm = std::sqrt(
            amplitudes[0] * amplitudes[0] +
            amplitudes[1] * amplitudes[1] +
            amplitudes[2] * amplitudes[2]);
        for (size_t stringIndex = 0; stringIndex < 3; ++stringIndex) {
            const float expectedWeight = amplitudes[stringIndex] / amplitudeNorm;
            assert(std::abs(fit.amplitudeWeights[stringIndex] -
                            expectedWeight) < 0.035f);
            const float phaseError = std::remainder(
                fit.phaseRadians[stringIndex] - phases[stringIndex],
                2.0f * kPi);
            assert(std::abs(phaseError) < 0.18f);
            assert(std::abs(fit.frequencyRatios[stringIndex] -
                            centsToRatio(detunes[stringIndex])) < 1.0e-6f);
        }

        std::vector<float> oneString(frames, 0.0f);
        for (size_t frame = 0; frame < frames; ++frame) {
            const float time = static_cast<float>(frame) / sampleRate;
            oneString[frame] =
                0.7f * std::cos(kTwoPi * centerFrequency * time + 0.4f);
        }
        const auto rejected = UnisonPartialPhasorEstimator::estimate(
            oneString.data(), oneString.size(), sampleRate, centerFrequency,
            3, detunes, 0.0f, 0.005f, 0.0f);
        assert(!rejected.measured);
    }

    // Time-varying partial measurement must recover changes relative to
    // the broadband decay and existing single-rate partial damping model.
    {
        constexpr float sampleRate = 48000.0f;
        constexpr size_t frames = 6u * 48000u;
        constexpr float attackTime = 0.04f;
        constexpr float broadbandRate = 0.35f;
        constexpr float partialRate = 1.2f;
        constexpr float partialFrequency = 880.0f;
        MultiStageDecay broadbandDecay;
        broadbandDecay.numStages = 1;
        broadbandDecay.stages[0] = {0.0f, broadbandRate};

        std::vector<float> signal(frames, 0.0f);
        for (size_t frame = 0; frame < frames; ++frame) {
            const float time = static_cast<float>(frame) / sampleRate;
            const float attack = 1.0f - 0.9f *
                std::exp(-2.302585092994046f * time / attackTime);
            const float broadband = std::exp(-broadbandRate * time);
            const float partialDecay = std::exp(-partialRate * time);
            const float residualShape = 1.0f + 0.70f *
                (1.0f - std::exp(-time / 1.5f));
            const float amplitude =
                0.55f * attack * broadband * partialDecay * residualShape;
            signal[frame] = amplitude *
                std::cos(kTwoPi * partialFrequency * time + 0.23f);
        }

        Partial measuredPartial;
        measuredPartial.frequencyRatio = 2.0f;
        measuredPartial.amplitude = 0.55f;
        measuredPartial.phase = 0.23f;
        measuredPartial.decayRate = partialRate;
        measuredPartial.confidence = 0.95f;
        const std::vector<Partial> partials{measuredPartial};
        const auto envelopes = PartialEnvelopeEstimator::estimate(
            signal.data(), signal.size(), sampleRate, 440.0f,
            0.0f, attackTime, broadbandDecay, partials);
        assert(envelopes.size() == 1);
        assert(envelopes[0].measured);
        assert(envelopes[0].validKnots >= 9);
        assert(std::abs(envelopes[0].evaluate(0.32f) - 1.0f) < 1.0e-4f);
        assert(envelopes[0].evaluate(2.56f) > 1.15f);
        assert(envelopes[0].evaluate(2.56f) < 1.8f);
        assert(envelopes[0].confidence > 0.5f);

        PartialAmplitudeEnvelope neutralEnvelope;
        assert(!neutralEnvelope.measured);
        assert(neutralEnvelope.evaluate(1.0f) == 1.0f);
        neutralEnvelope.measured = true;
        neutralEnvelope.validKnots = static_cast<uint8_t>(
            PartialAmplitudeEnvelope::kKnotCount);
        neutralEnvelope.confidence = 1.0f;
        neutralEnvelope.residualScale[0] = 0.75f;
        neutralEnvelope.residualScale[1] = 1.25f;
        const float geometricMidpoint = std::sqrt(0.02f * 0.04f);
        assert(std::abs(neutralEnvelope.evaluate(geometricMidpoint) -
                        1.0f) < 1.0e-6f);

        const auto shortSource = PartialEnvelopeEstimator::estimate(
            signal.data(), 12000, sampleRate, 440.0f,
            0.0f, attackTime, broadbandDecay, partials);
        assert(shortSource.size() == 1);
        assert(!shortSource[0].measured);

        // Very low partials cannot be separated with the bounded short
        // analysis windows; they must use the legacy measured decay model.
        std::vector<float> bassSignal(frames, 0.0f);
        for (size_t frame = 0; frame < frames; ++frame) {
            const float time = static_cast<float>(frame) / sampleRate;
            bassSignal[frame] = 0.7f * std::exp(-0.6f * time) *
                std::cos(kTwoPi * 80.0f * time);
        }
        Partial bassPartial;
        bassPartial.frequencyRatio = 2.0f;
        bassPartial.amplitude = 0.7f;
        bassPartial.decayRate = 0.6f;
        bassPartial.confidence = 0.95f;
        const auto bassEnvelope = PartialEnvelopeEstimator::estimate(
            bassSignal.data(), bassSignal.size(), sampleRate, 40.0f,
            0.0f, attackTime, broadbandDecay, {bassPartial});
        assert(bassEnvelope.size() == 1);
        assert(!bassEnvelope[0].measured);
    }

    // Verify the complete analysis path can recover unison offsets from a
    // multi-string piano note, not just from a pre-isolated synthetic partial.
    {
        constexpr float unisonF0 = 261.6256f;
        constexpr float unisonRate = 48000.0f;
        constexpr size_t unisonFrames = 120000;
        const std::array<float, 3> cents{-2.4f, 0.0f, 2.4f};
        const std::array<float, 3> phases{0.20f, -0.80f, 1.10f};
        std::vector<float> pianoUnison(unisonFrames, 0.0f);
        for (size_t frame = 0; frame < pianoUnison.size(); ++frame) {
            const float time = static_cast<float>(frame) / unisonRate;
            const float envelope = std::exp(-time * 0.18f);
            for (size_t stringIndex = 0; stringIndex < 3; ++stringIndex) {
                const float tuning = centsToRatio(cents[stringIndex]);
                for (int harmonic = 1; harmonic <= 8; ++harmonic) {
                    const float order = static_cast<float>(harmonic);
                    const float frequency = inharmonicPartialFreq(
                        unisonF0, 0.0002f, harmonic) * tuning;
                    const float amplitude =
                        0.65f * std::pow(order, -1.25f) /
                        static_cast<float>(3);
                    pianoUnison[frame] += envelope * amplitude *
                        std::cos(kTwoPi * frequency * time +
                                 phases[stringIndex] * order);
                }
            }
        }
        const auto analysis = AnalysisPipeline::analyze(
            pianoUnison.data(), pianoUnison.size(), unisonRate, unisonF0);
        assert(!analysis.partials.empty());
        assert(analysis.numStrings == 3);
        assert(analysis.stringDetuningMeasured);
        for (size_t stringIndex = 0; stringIndex < 3; ++stringIndex)
            assert(std::abs(analysis.stringDetuneCents[stringIndex] -
                            cents[stringIndex]) < 0.65f);
        assert(analysis.unisonPartials.size() == analysis.partials.size());
        assert(std::any_of(analysis.unisonPartials.begin(),
                           analysis.unisonPartials.end(),
                           [](const UnisonPartialPhasors& value) {
                               return value.measured;
                           }));
        assert(analysis.partialEnvelopes.size() == analysis.partials.size());
        for (size_t index = 0; index < analysis.partialEnvelopes.size(); ++index) {
            const bool independentlyDetuned =
                index < analysis.unisonPartials.size() &&
                analysis.unisonPartials[index].measured;
            if (independentlyDetuned)
                assert(!analysis.partialEnvelopes[index].measured);
        }
    }

    // Measured tuning metadata alone is not enough to create individual
    // strings. Only a matching, normalized per-partial complex phasor enables
    // multi-lane synthesis; incomplete/corrupt data falls back to one lane.
    {
        KeyProfile unresolvedKey;
        unresolvedKey.numStrings = 3;
        unresolvedKey.stringDetuneCents = {-2.4f, 0.0f, 2.4f};
        unresolvedKey.partials.push_back(
            {1.0f, 0.8f, 0.2f, 2.0f, 0.01f, 0.9f});
        assert(StringExcitationModel::resolvePartialPhasors(
                   unresolvedKey, 0) == nullptr);

        auto& keyPhasors = unresolvedKey.unisonPartials.emplace_back();
        keyPhasors.frequencyRatios = {
            centsToRatio(-2.4f), 1.0f, centsToRatio(2.4f)
        };
        keyPhasors.amplitudeWeights = {
            0.45f / 0.6964194f, 0.40f / 0.6964194f, 0.35f / 0.6964194f
        };
        keyPhasors.phaseRadians = {0.2f, -0.8f, 1.1f};
        keyPhasors.confidence = 0.92f;
        keyPhasors.stringCount = 3;
        keyPhasors.measured = true;
        const auto* resolved =
            StringExcitationModel::resolvePartialPhasors(unresolvedKey, 0);
        assert(resolved != nullptr && resolved->stringCount == 3);

        KeyProfile malformedKey = unresolvedKey;
        malformedKey.unisonPartials[0].amplitudeWeights = {0.5f, 0.5f, 0.5f};
        assert(StringExcitationModel::resolvePartialPhasors(
                   malformedKey, 0) == nullptr);

        KeyProfile lowConfidenceKey = unresolvedKey;
        lowConfidenceKey.unisonPartials[0].confidence = 0.3f;
        assert(StringExcitationModel::resolvePartialPhasors(
                   lowConfidenceKey, 0) == nullptr);

        KeyProfile singleStringKey;
        singleStringKey.numStrings = 1;
        singleStringKey.partials = unresolvedKey.partials;
        singleStringKey.unisonPartials = unresolvedKey.unisonPartials;
        assert(StringExcitationModel::resolvePartialPhasors(
                   singleStringKey, 0) == nullptr);

        std::array<float, StringExcitationModel::kMaximumStrings> detunes{};
        assert(ResonatorSoA::kMax == kMaxPartialsPerVoice * 3);
        assert(StringExcitationModel::frequencyWithDetuning(440.0f, -1.0f) <
               440.0f);
        assert(StringExcitationModel::frequencyWithDetuning(440.0f, 1.0f) >
               440.0f);
    }

    // The acoustic profile is the pitch authority by default. A uniform
    // positive tuning offset is an intentional user control, not a piano
    // factory default.
    {
        VoiceManager tuningDefaults;
        assert(std::abs(tuningDefaults.detuneCents()) < 1.0e-7f);
        MainComponent guiTuningDefaults;
        assert(std::abs(guiTuningDefaults.getParameter("detune")) < 1.0e-7f);
    }

    // A stiff piano string's 20th partial can sit close to the 30th integer
    // harmonic. The renderer must recover its actual stiff-string mode number,
    // not blend it toward the incorrectly rounded 30th-mode frequency.
    {
        constexpr float stiffF0 = 110.0f;
        constexpr float stiffB = 0.003f;
        constexpr int actualMode = 20;
        const float measuredFrequency =
            inharmonicPartialFreq(stiffF0, stiffB, actualMode);
        const PartialRefiner::RefinedPartial highStiffPartial{
            measuredFrequency, 1.0f, 0.2f, 0.98f, 2.0f, 30
        };
        const auto corrected = PartialRefiner::toEnginePartials(
            std::vector<PartialRefiner::RefinedPartial>{highStiffPartial},
            stiffF0, stiffB);
        assert(corrected.size() == 1);
        assert(std::abs(corrected.front().frequencyRatio -
                        measuredFrequency / stiffF0) < 1.0e-4f);
    }
    reportTestStage("completed: stiff-string partial mapping");


    // A persistent non-harmonic peak is recorded as a body resonance mode,
    // separately from the note's harmonic partial series.
    std::vector<float> resonantNote(16384);
    for (size_t i = 0; i < resonantNote.size(); ++i) {
        const float t = static_cast<float>(i) / 48000.0f;
        resonantNote[i] =
            0.55f * std::sin(2.0f * kPi * 440.0f * t) +
            0.14f * std::sin(2.0f * kPi * 880.0f * t) +
            0.30f * std::sin(2.0f * kPi * 1500.0f * t) *
                std::exp(-t * 2.0f);
    }
    reportTestStage("starting: non-harmonic body resonance analysis");
    const auto resonanceAnalysis = AnalysisPipeline::analyze(
        resonantNote.data(), resonantNote.size(), 48000.0f, 440.0f);
    reportTestStage("completed: non-harmonic body resonance analysis");
    assert(!resonanceAnalysis.bodyModes.empty());
    const auto resonancePeak = std::min_element(
        resonanceAnalysis.bodyModes.begin(), resonanceAnalysis.bodyModes.end(),
        [](const ModalResonatorParams& left, const ModalResonatorParams& right) {
            return std::abs(left.frequency - 1500.0f) <
                   std::abs(right.frequency - 1500.0f);
        });
    assert(resonancePeak != resonanceAnalysis.bodyModes.end());
    assert(std::abs(resonancePeak->frequency - 1500.0f) < 120.0f);
    assert(resonancePeak->decay >= 0.35f);
    assert(resonancePeak->decay <= 45.0f);
    // A stiff-string upper partial may be >85 cents away from an integer
    // harmonic. It must remain in the string bank rather than being excited
    // again as a narrow soundboard mode. A separate decaying body peak remains.
    reportTestStage("starting: stiff-string body-mode discrimination");
    {
        constexpr float stiffModeF0 = 220.0f;
        constexpr float stiffModeB = 0.0025f;
        constexpr size_t stiffModeFrames = 48000;
        std::vector<float> stiffModeNote(stiffModeFrames, 0.0f);
        const float actualSeventhPartial =
            inharmonicPartialFreq(stiffModeF0, stiffModeB, 7);
        for (size_t frame = 0; frame < stiffModeNote.size(); ++frame) {
            const float time = static_cast<float>(frame) / 48000.0f;
            const float stringEnvelope = std::exp(-time * 0.85f);
            for (int harmonic = 1; harmonic <= 10; ++harmonic) {
                const float order = static_cast<float>(harmonic);
                const float frequency =
                    inharmonicPartialFreq(stiffModeF0, stiffModeB, harmonic);
                const float amplitude = 0.65f * std::pow(order, -1.18f);
                stiffModeNote[frame] += stringEnvelope * amplitude *
                    std::sin(kTwoPi * frequency * time + 0.13f * order);
            }
            stiffModeNote[frame] += 0.16f *
                std::sin(kTwoPi * 1500.0f * time + 0.37f) *
                std::exp(-time * 4.0f);
        }
        const auto stiffModeAnalysis = AnalysisPipeline::analyze(
            stiffModeNote.data(), stiffModeNote.size(), 48000.0f,
            stiffModeF0);
        std::string stiffModeDiagnostic =
            "stiff-mode analysis: B=" +
            std::to_string(stiffModeAnalysis.inharmonicityB) +
            " confidence=" + std::to_string(stiffModeAnalysis.confidence) +
            " partials=" + std::to_string(stiffModeAnalysis.partials.size()) +
            " body-modes=" + std::to_string(stiffModeAnalysis.bodyModes.size());
        for (const auto& mode : stiffModeAnalysis.bodyModes)
            stiffModeDiagnostic += " " + std::to_string(mode.frequency);
        reportTestStage(stiffModeDiagnostic.c_str());
        assert(std::abs(stiffModeAnalysis.inharmonicityB - stiffModeB) < 0.0012f);
        const auto bodyMode = std::min_element(
            stiffModeAnalysis.bodyModes.begin(),
            stiffModeAnalysis.bodyModes.end(),
            [](const ModalResonatorParams& left,
               const ModalResonatorParams& right) {
                return std::abs(left.frequency - 1500.0f) <
                       std::abs(right.frequency - 1500.0f);
            });
        assert(bodyMode != stiffModeAnalysis.bodyModes.end());
        assert(std::abs(bodyMode->frequency - 1500.0f) < 140.0f);
        const auto falseStringMode = std::find_if(
            stiffModeAnalysis.bodyModes.begin(),
            stiffModeAnalysis.bodyModes.end(),
            [&](const ModalResonatorParams& mode) {
                return std::abs(1200.0f * std::log2(
                    mode.frequency / actualSeventhPartial)) < 68.0f;
            });
        assert(falseStringMode == stiffModeAnalysis.bodyModes.end());
    }
    reportTestStage("completed: stiff-string body-mode discrimination");

    // Different velocity and round-robin Takes of one piano key should agree
    // on the underlying string tuning. A single corrupt Take must not pull the
    // stored key tuning away from the consensus.
    reportTestStage("starting: robust unison detune aggregation");
    {
        const std::vector<std::array<float, 3>> estimates{
            {-2.05f, 0.02f, 2.03f},
            {-1.96f, -0.01f, 1.97f},
            {-2.10f, 0.07f, 2.03f},
            {6.0f, 0.0f, -6.0f}, // reversed/corrupt outlier is excluded
            {std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f}
        };
        std::array<float, 3> robust{};
        assert(UnisonDetuneEstimator::aggregateDetunings(
            estimates, 3, robust));
        assert(robust[0] < robust[1] && robust[1] < robust[2]);
        assert(std::abs(robust[0] + 2.0f) < 0.20f);
        assert(std::abs(robust[1]) < 0.15f);
        assert(std::abs(robust[2] - 2.0f) < 0.20f);
        assert(std::abs(robust[0] + robust[1] + robust[2]) < 1.0e-5f);

        const std::vector<std::array<float, 3>> twoStringEstimates{
            {-1.25f, 1.25f, 0.0f},
            {-1.15f, 1.15f, 0.0f},
            {-1.3f, 1.3f, 0.0f}
        };
        std::array<float, 3> twoStringRobust{};
        assert(UnisonDetuneEstimator::aggregateDetunings(
            twoStringEstimates, 2, twoStringRobust));
        assert(std::abs(twoStringRobust[0] + 1.23f) < 0.15f);
        assert(std::abs(twoStringRobust[1] - 1.23f) < 0.15f);
        assert(twoStringRobust[2] == 0.0f);

        const std::vector<std::array<float, 3>> inconsistentEstimates{
            {-1.8f, 0.0f, 1.8f},
            {1.8f, 0.0f, -1.8f}
        };
        std::array<float, 3> inconsistentResult{};
        assert(!UnisonDetuneEstimator::aggregateDetunings(
            inconsistentEstimates, 3, inconsistentResult));
        assert((inconsistentResult == std::array<float, 3>{0.0f, 0.0f, 0.0f}));
    }
    reportTestStage("completed: robust unison detune aggregation");

    for (const auto& partial : resonanceAnalysis.partials) {
        const float frequency =
            resonanceAnalysis.fundamentalHz * partial.frequencyRatio;
        // The independent 1500 Hz body resonance is not injected as a third
        // harmonic into the sustained string bank.
        assert(std::abs(frequency - 1500.0f) > 80.0f);
    }

    // ModalBank refuses non-decaying, high-Q, and ultrasonic candidates.
    {
        ModalBank safeModes;
        safeModes.prepare(48000.0f);
        const std::vector<ModalResonatorParams> invalidModes{
            {1500.0f, 0.9f, 180.0f, 0.0f},
            {7200.0f, 0.8f, 18.0f, 1.0f},
            {2200.0f, 0.7f, 14.0f,
             std::numeric_limits<float>::quiet_NaN()}
        };
        safeModes.setModes(invalidModes);
        assert(safeModes.numModes() == 0);
        const std::vector<ModalResonatorParams> validModes{
            {1500.0f, 0.20f, 12.0f, 2.0f},
            {1500.8f, 0.20f, 12.0f, 2.0f},
            {2200.0f, 0.20f, 18.0f, 3.0f}
        };
        safeModes.setModes(validModes);
        assert(safeModes.numModes() == 2);
        safeModes.excite(0.08f);
        float maximumModeSample = 0.0f;
        for (int i = 0; i < 48000; ++i) {
            const float sample = safeModes.process();
            assert(std::isfinite(sample));
            maximumModeSample = std::max(maximumModeSample, std::abs(sample));
        }
        assert(maximumModeSample < 0.015f);
    }
    reportTestStage("modal bank 48000-frame stability passed");

    // Leading sample silence and the measured attack must not be folded into
    // the decay fit. The broadband decay envelope starts at the 90% attack
    // point and remains flat before that point in the runtime note clock.
    constexpr size_t prerollDecayFrames = 16384;
    constexpr size_t prerollDecayStart = 960;
    std::vector<float> prerollDecayNote(prerollDecayFrames, 0.0f);
    for (size_t frame = prerollDecayStart;
         frame < prerollDecayNote.size(); ++frame) {
        const float t = static_cast<float>(frame - prerollDecayStart) /
                        48000.0f;
        const float amplitude =
            (1.0f - std::exp(-t * 120.0f)) * std::exp(-t * 1.6f);
        prerollDecayNote[frame] = amplitude *
            (0.65f * std::sin(2.0f * kPi * 440.0f * t) +
             0.22f * std::sin(2.0f * kPi * 880.0f * t + 0.31f) +
             0.11f * std::sin(2.0f * kPi * 1320.0f * t + 0.57f));
    }
    reportTestStage("starting: preroll decay analysis");
    const auto prerollDecayAnalysis = AnalysisPipeline::analyze(
        prerollDecayNote.data(), prerollDecayNote.size(), 48000.0f, 440.0f);
    reportTestStage("completed: preroll decay analysis");
    assert(!prerollDecayAnalysis.partials.empty());
    assert(prerollDecayAnalysis.onsetDelayMs > 10.0f);
    assert(prerollDecayAnalysis.attackTime > 0.001f);
    assert(std::abs(prerollDecayAnalysis.decay.stages[0].timeSeconds -
                    prerollDecayAnalysis.attackTime) < 1.0e-6f);
    assert(prerollDecayAnalysis.decay.evaluate(
               prerollDecayAnalysis.attackTime * 0.5f) == 1.0f);
    const auto fundamentalDecayPartial = std::find_if(
        prerollDecayAnalysis.partials.begin(),
        prerollDecayAnalysis.partials.end(),
        [](const Partial& partial) {
            return std::abs(partial.frequencyRatio - 1.0f) < 0.10f;
        });
    assert(fundamentalDecayPartial != prerollDecayAnalysis.partials.end());
    // The synthetic string has a known 1.6 s^-1 exponential tail. This guards
    // against using unrelated transient energy to flatten the partial decay.
    assert(std::abs(fundamentalDecayPartial->decayRate - 1.6f) < 0.9f);

    // The same harmonic content at a quiet recorded layer level must remain
    // measurable. Piano sample banks contain much quieter velocity layers and
    // long decays than the synthetic full-scale analysis fixture.
    std::vector<float> quietResonantNote(resonantNote.size());
    std::transform(resonantNote.begin(), resonantNote.end(),
                   quietResonantNote.begin(),
                   [](float sample) { return sample * 0.0125f; });
    reportTestStage("starting: quiet partial analysis");
    const auto quietResonanceAnalysis = AnalysisPipeline::analyze(
        quietResonantNote.data(), quietResonantNote.size(), 48000.0f, 440.0f);
    reportTestStage("completed: quiet partial analysis");
    assert(!quietResonanceAnalysis.partials.empty());
    assert(quietResonanceAnalysis.confidence > 0.05f);

    // Sample-start latency is measured at sub-millisecond resolution rather
    // than quantized to the 256-frame decay-analysis hop.
    constexpr float onsetFixtureRate = 44100.0f;
    constexpr size_t onsetFixtureFrames = 8192;
    constexpr size_t onsetFixtureStart = 163;
    std::vector<float> preciseOnsetFixture(onsetFixtureFrames, 0.0f);
    for (size_t frame = onsetFixtureStart;
         frame < preciseOnsetFixture.size(); ++frame) {
        const float time = static_cast<float>(frame - onsetFixtureStart) /
                           onsetFixtureRate;
        preciseOnsetFixture[frame] =
            0.65f * std::sin(2.0f * kPi * 440.0f * time) +
            0.20f * std::sin(2.0f * kPi * 880.0f * time + 0.3f);
    }
    reportTestStage("starting: precise onset analysis");
    const auto preciseOnsetAnalysis = AnalysisPipeline::analyze(
        preciseOnsetFixture.data(), preciseOnsetFixture.size(),
        onsetFixtureRate, 440.0f);
    reportTestStage("completed: precise onset analysis");
    const float expectedOnsetMs =
        1000.0f * static_cast<float>(onsetFixtureStart) / onsetFixtureRate;
    assert(!preciseOnsetAnalysis.partials.empty());
    assert(std::abs(preciseOnsetAnalysis.onsetDelayMs - expectedOnsetMs) < 0.5f);

    // A brief isolated click before the actual note must not be mistaken for
    // the sustained acoustic onset.
    constexpr float transientFixtureRate = 48000.0f;
    constexpr size_t transientFixtureStart = 720;
    std::vector<float> transientOnsetFixture(onsetFixtureFrames, 0.0f);
    transientOnsetFixture[96] = 1.0f;
    for (size_t frame = transientFixtureStart;
         frame < transientOnsetFixture.size(); ++frame) {
        const float time = static_cast<float>(frame - transientFixtureStart) /
                           transientFixtureRate;
        transientOnsetFixture[frame] =
            0.65f * std::sin(2.0f * kPi * 440.0f * time) +
            0.20f * std::sin(2.0f * kPi * 880.0f * time + 0.3f);
    }
    reportTestStage("starting: transient rejection analysis");
    const auto transientOnsetAnalysis = AnalysisPipeline::analyze(
        transientOnsetFixture.data(), transientOnsetFixture.size(),
        transientFixtureRate, 440.0f);
    reportTestStage("completed: transient rejection analysis");
    const float expectedTransientNoteMs =
        1000.0f * static_cast<float>(transientFixtureStart) /
        transientFixtureRate;
    assert(!transientOnsetAnalysis.partials.empty());
    assert(std::abs(transientOnsetAnalysis.onsetDelayMs -
                    expectedTransientNoteMs) < 0.5f);

    // Microphone annotation parsing does not infer a distance from a generic
    // "close" label, but records explicitly named type, angle, distance and delay.
    KontaktSampleRef micMetadata;
    KontaktMapper::inferMicMetadata(
        micMetadata, "Close Neumann KM184 cardioid dist_25cm delay_0.7ms");
    assert(micMetadata.mic == KontaktMicPosition::Close);
    assert(micMetadata.micType == "neumann");
    assert(micMetadata.micOrientation == "cardioid");
    assert(std::abs(micMetadata.micDistanceMeters - 0.25f) < 1e-6f);
    assert(std::abs(micMetadata.explicitMicDelayMs - 0.7f) < 1e-5f);

    // MIDI velocities are exact integer buckets and each velocity can resolve
    // multiple round-robin takes while retaining each source sample separately.
    KeyVelocityTakes velocityKey;
    const auto makeTestUnisonPhasor = [] {
        UnisonPartialPhasors phasor;
        phasor.frequencyRatios = {
            centsToRatio(-2.4f), 1.0f, centsToRatio(2.4f)
        };
        const float norm = std::sqrt(0.40f * 0.40f +
                                      0.35f * 0.35f +
                                      0.25f * 0.25f);
        phasor.amplitudeWeights = {
            0.40f / norm, 0.35f / norm, 0.25f / norm
        };
        phasor.phaseRadians = {0.2f, -0.8f, 1.1f};
        phasor.confidence = 0.91f;
        phasor.stringCount = 3;
        phasor.measured = true;
        return phasor;
    };
    const auto makeTestPartialEnvelope = [] {
        PartialAmplitudeEnvelope envelope;
        envelope.residualScale = {
            0.80f, 0.88f, 0.94f, 1.00f, 1.00f,
            1.06f, 1.12f, 1.18f, 1.22f, 1.25f
        };
        envelope.confidence = 0.89f;
        envelope.validKnots = static_cast<uint8_t>(
            PartialAmplitudeEnvelope::kKnotCount);
        envelope.measured = true;
        return envelope;
    };
    VelocityTakeProfile quietTake;
    quietTake.partials.push_back({1.0f, 0.8f, 0.2f, 2.0f, 0.01f, 0.9f});
    quietTake.unisonPartials.push_back(makeTestUnisonPhasor());
    quietTake.partialEnvelopes.push_back(makeTestPartialEnvelope());
    quietTake.midiVelocityMin = 1;
    quietTake.midiVelocityMax = 48;
    quietTake.midiVelocity = 24;
    quietTake.velocityRangeKnown = true;
    quietTake.hasExplicitVelocityMapping = true;
    quietTake.roundRobinIndex = 1;
    quietTake.takeId = "soft-rr1";
    quietTake.micAzimuthDegrees = 45.0f;
    quietTake.micElevationDegrees = -10.0f;
    quietTake.micDirectionMeasured = true;
    quietTake.measured = true;
    quietTake.attackDelayMs = 2.25f;
    quietTake.bodyModes.push_back({1500.0f, 0.3f, 22.0f, 4.0f});
    velocityKey.takes.push_back(quietTake);
    velocityKey.midiVelocityMap.resize(127);
    velocityKey.midiVelocityMap[0].push_back(0);
    velocityKey.midiVelocityMap[47].push_back(0);
    VelocityTakeProfile loudTake = quietTake;
    loudTake.attackDelayMs = 7.5f;
    loudTake.midiVelocityMin = 49;
    loudTake.midiVelocityMax = 127;
    loudTake.midiVelocity = 88;
    loudTake.roundRobinIndex = 2;
    loudTake.takeId = "loud-rr2";
    velocityKey.takes.push_back(loudTake);
    velocityKey.midiVelocityMap[48].push_back(1);
    velocityKey.midiVelocityMap[126].push_back(1);
    velocityKey.midiVelocityMeasured.resize(127, 0);
    for (size_t velocity = 0; velocity < 127; ++velocity)
        velocityKey.midiVelocityMeasured[velocity] = true;
    assert(velocityKey.takesForVelocity(1).size() == 1);
    assert(velocityKey.takesForVelocity(48).front() == 0);
    assert(velocityKey.takesForVelocity(49).front() == 1);
    assert(velocityKey.takesForVelocity(127).front() == 1);
    assert(velocityKey.takesForVelocity(0).empty());
    assert(velocityKey.isVelocityMeasured(1));
    assert(velocityKey.isVelocityMeasured(127));

    // Sparse exact-velocity samples still resolve every MIDI input, but only
    // the recorded velocity points are labeled as directly measured.
    KeyVelocityTakes sparseVelocityMap;
    VelocityTakeProfile exact64;
    exact64.velocityRangeKnown = true;
    exact64.hasExplicitVelocityMapping = true;
    exact64.midiVelocity = 64;
    exact64.midiVelocityMin = 64;
    exact64.midiVelocityMax = 64;
    sparseVelocityMap.takes.push_back(exact64);
    sparseVelocityMap.midiVelocityMap.resize(127);
    sparseVelocityMap.midiVelocityMap[63].push_back(0);
    sparseVelocityMap.midiVelocityMeasured.resize(127, 0);
    sparseVelocityMap.midiVelocityMeasured[63] = 1;
    VelocityTakeProfile exact96 = exact64;
    exact96.midiVelocity = 96;
    exact96.midiVelocityMin = 96;
    exact96.midiVelocityMax = 96;
    sparseVelocityMap.takes.push_back(exact96);
    sparseVelocityMap.midiVelocityMap[95].push_back(1);
    sparseVelocityMap.midiVelocityMeasured[95] = 1;
    sparseVelocityMap.completeMissingVelocities();
    assert(sparseVelocityMap.takesForVelocity(1).front() == 0);
    assert(sparseVelocityMap.takesForVelocity(127).front() == 1);
    assert(sparseVelocityMap.takesForVelocity(80).size() == 2);
    assert(!sparseVelocityMap.isVelocityMeasured(1));
    assert(sparseVelocityMap.isVelocityMeasured(64));
    assert(!sparseVelocityMap.isVelocityMeasured(127));

    KeyVelocityTakes unknownVelocityMap;
    unknownVelocityMap.takes.push_back(VelocityTakeProfile{});
    unknownVelocityMap.completeMissingVelocities();
    assert(unknownVelocityMap.takesForVelocity(64).empty());

    // An unlayered SFZ region is a valid full-range Take. It can serve
    // every input velocity, but none of those values are falsely labeled as
    // independently measured velocity layers.
    KeyVelocityTakes defaultRangeMap;
    VelocityTakeProfile defaultRangeTake;
    defaultRangeTake.velocityRangeKnown = true;
    defaultRangeTake.hasExplicitVelocityMapping = false;
    defaultRangeTake.midiVelocityMin = 1;
    defaultRangeTake.midiVelocityMax = 127;
    defaultRangeMap.takes.push_back(defaultRangeTake);
    defaultRangeMap.completeMissingVelocities();
    assert(defaultRangeMap.takesForVelocity(1).size() == 1);
    assert(defaultRangeMap.takesForVelocity(64).front() == 0);
    assert(defaultRangeMap.takesForVelocity(127).front() == 0);
    assert(!defaultRangeMap.isVelocityMeasured(1));
    assert(!defaultRangeMap.isVelocityMeasured(64));
    assert(!defaultRangeMap.isVelocityMeasured(127));

    KeyVelocityTakes filenameHintOnlyMap;
    VelocityTakeProfile filenameHintTake;
    filenameHintTake.velocityRangeKnown = true;
    filenameHintTake.hasVelocityHint = true;
    filenameHintTake.midiVelocity = 64;
    filenameHintTake.midiVelocityMin = 64;
    filenameHintTake.midiVelocityMax = 64;
    filenameHintOnlyMap.takes.push_back(filenameHintTake);
    filenameHintOnlyMap.completeMissingVelocities();
    assert(filenameHintOnlyMap.takesForVelocity(64).empty());
    assert(!filenameHintOnlyMap.isVelocityMeasured(64));

    // Version-6 profile serialization round-trips Take variations, event
    // provenance, per-string phasors, and time-varying partial envelopes.
    const auto serializedProfilePath =
        std::filesystem::temp_directory_path() /
        std::filesystem::u8path(u8"ASFI-계측-프리셋-v6-test.sfsprof");
    const auto serializedProfilePath8 = serializedProfilePath.u8string();
    const std::string serializedProfilePathUtf8(
        reinterpret_cast<const char*>(serializedProfilePath8.data()),
        serializedProfilePath8.size());
    auto serializationSource = createDefaultPianoProfileStorage();
    serializationSource->keyVelocityTakes[39] = velocityKey;
    serializationSource->micKeyVelocityTakes[
        static_cast<size_t>(MicSlot::Close)][39] = velocityKey;
    serializationSource->hasMicProfiles = true;
    serializationSource->defaultMicBlend = {0.7f, 0.2f, 0.1f, 0.0f};
    // Replace the factory's procedural 24-partial fixture with a one-partial
    // measured profile so the one-entry phasor vector remains index-aligned.
    serializationSource->keys[39].partials.clear();
    serializationSource->keys[39].unisonPartials.clear();
    serializationSource->keys[39].partialEnvelopes.clear();
    serializationSource->micKeys[static_cast<size_t>(MicSlot::Close)][39] =
        serializationSource->keys[39];
    serializationSource->micKeys[static_cast<size_t>(MicSlot::Close)][39]
        .partials.push_back({1.0f, 0.8f, 0.0f, 2.0f, 0.01f, 0.9f});
    serializationSource->micKeys[static_cast<size_t>(MicSlot::Close)][39]
        .unisonPartials.push_back(makeTestUnisonPhasor());
    serializationSource->micKeys[static_cast<size_t>(MicSlot::Close)][39]
        .partialEnvelopes.push_back(makeTestPartialEnvelope());
    serializationSource->keys[39].partials.push_back(
        {1.0f, 0.75f, 0.15f, 1.8f, 0.01f, 0.92f});
    serializationSource->keys[39].unisonPartials.push_back(
        makeTestUnisonPhasor());
    serializationSource->keys[39].partialEnvelopes.push_back(
        makeTestPartialEnvelope());
    serializationSource->micKeys[static_cast<size_t>(MicSlot::Close)][39]
        .bodyModes.push_back({2400.0f, 0.2f, 18.0f, 5.0f});
    serializationSource->micKeys[static_cast<size_t>(MicSlot::Close)][39]
        .onsetDelayMs = 1.75f;
    serializationSource->micKeys[static_cast<size_t>(MicSlot::Close)][39]
        .hasMeasuredAttackTiming = true;
    serializationSource->keys[39].bodyModes =
        {{1500.0f, 0.3f, 22.0f, 4.0f}};
    serializationSource->keys[39].onsetDelayMs = 3.25f;
    serializationSource->keys[39].hasMeasuredAttackTiming = true;
    MicrophoneProfile serializedMic;
    serializedMic.name = "Close Neumann";
    serializedMic.microphoneType = "neumann";
    serializedMic.position = "Close";
    serializedMic.orientation = "cardioid";
    serializedMic.azimuthDegrees = 45.0f;
    serializedMic.elevationDegrees = -10.0f;
    serializedMic.directionMeasured = true;
    serializedMic.distanceMeters = 0.25f;
    serializedMic.relativeDelayMs = 0.35f;
    serializedMic.frequencyResponseDb[3] = -2.5f;
    serializedMic.frequencyResponseMeasured = true;
    serializedMic.relativeDelayMeasured = true;
    serializationSource->microphones.push_back(serializedMic);
    serializationSource->eventProfiles[
        static_cast<size_t>(AcousticEventKind::Hammer)] = eventMetrics;

    SampleEventProfile releaseTake;
    releaseTake.eventType = SampleEventType::NoteRelease;
    releaseTake.midiNote = 60;
    releaseTake.velocityMin = 40;
    releaseTake.velocityMax = 60;
    releaseTake.measuredVelocity = 50;
    releaseTake.hasExplicitVelocityMapping = true;
    releaseTake.takeIndex = 2;
    releaseTake.roundRobinIndex = 3;
    releaseTake.groupId = 17;
    releaseTake.microphone = MicSlot::Room;
    releaseTake.hasMicrophoneMapping = true;
    releaseTake.sourcePath = "Samples\\Release C4 vel50 RR3.wav";
    releaseTake.audioFeatures = eventMetrics;
    releaseTake.hasAudioFeatures = true;
    releaseTake.tonalFeatures = serializationSource->keys[39];
    releaseTake.tonalFeatures.onsetDelayMs = 3.25f;
    releaseTake.tonalFeatures.hasMeasuredAttackTiming = true;
    releaseTake.hasTonalFeatures = true;
    serializationSource->sampleEventTakes.push_back(releaseTake);

    SampleEventProfile unpitchedEvent;
    unpitchedEvent.eventType = SampleEventType::MechanicalNoise;
    unpitchedEvent.midiNote = -1;
    unpitchedEvent.velocityMin = 1;
    unpitchedEvent.velocityMax = 127;
    unpitchedEvent.measuredVelocity = 0;
    unpitchedEvent.sourcePath = "Samples\\Damper Action.wav";
    unpitchedEvent.audioFeatures = eventMetrics;
    unpitchedEvent.hasAudioFeatures = true;
    serializationSource->sampleEventTakes.push_back(unpitchedEvent);

    assert(serializationSource->keys[39].partials.size() ==
           serializationSource->keys[39].unisonPartials.size());
    assert(serializationSource->keys[39].partials.size() ==
           serializationSource->keys[39].partialEnvelopes.size());
    assert(serializationSource->micKeys[static_cast<size_t>(MicSlot::Close)][39]
               .partials.size() ==
           serializationSource->micKeys[static_cast<size_t>(MicSlot::Close)][39]
               .unisonPartials.size());
    assert(serializationSource->micKeys[static_cast<size_t>(MicSlot::Close)][39]
               .partials.size() ==
           serializationSource->micKeys[static_cast<size_t>(MicSlot::Close)][39]
               .partialEnvelopes.size());
    assert(velocityKey.takes[0].partials.size() ==
           velocityKey.takes[0].partialEnvelopes.size());
    reportTestStage("starting: profile save/load round trip");
    assert(saveInstrumentProfile(*serializationSource, serializedProfilePathUtf8));
    reportTestStage("completed: profile save; starting profile load");
    auto serializationLoaded = std::make_unique<InstrumentProfile>();
    assert(loadInstrumentProfile(*serializationLoaded, serializedProfilePathUtf8));
    reportTestStage("completed: profile load");
    assert(serializationLoaded->keyVelocityTakes[39].takes.size() == 2);
    assert(serializationLoaded->keyVelocityTakes[39].takesForVelocity(1).front() == 0);
    assert(serializationLoaded->keyVelocityTakes[39].takesForVelocity(127).front() == 1);
    assert(serializationLoaded->keyVelocityTakes[39].isVelocityMeasured(1));
    assert(serializationLoaded->keyVelocityTakes[39].isVelocityMeasured(127));
    assert(serializationLoaded->keyVelocityTakes[39].takes[1].takeId == "loud-rr2");
    assert(std::abs(serializationLoaded->keyVelocityTakes[39].takes[0].attackDelayMs -
                    2.25f) < 1e-6f);
    assert(std::abs(serializationLoaded->keyVelocityTakes[39].takes[1].attackDelayMs -
                    7.5f) < 1e-6f);
    assert(serializationLoaded->keyVelocityTakes[39].takes[0].micDirectionMeasured);
    assert(std::abs(serializationLoaded->keyVelocityTakes[39].takes[0].micAzimuthDegrees - 45.0f) < 1e-6f);
    assert(std::abs(serializationLoaded->keyVelocityTakes[39].takes[0].micElevationDegrees + 10.0f) < 1e-6f);
    assert(serializationLoaded->keys[39].bodyModes.size() == 1);
    assert(serializationLoaded->keys[39].unisonPartials.size() == 1);
    assert(serializationLoaded->keys[39].unisonPartials[0].measured);
    assert(serializationLoaded->keys[39].partialEnvelopes.size() == 1);
    assert(serializationLoaded->keys[39].partialEnvelopes[0].measured);
    assert(serializationLoaded->keys[39].partialEnvelopes[0].validKnots ==
           PartialAmplitudeEnvelope::kKnotCount);
    assert(std::abs(serializationLoaded->keys[39].partialEnvelopes[0]
                        .evaluate(0.32f) - 1.0f) < 1e-6f);
    assert(serializationLoaded->keys[39].unisonPartials[0].stringCount == 3);
    const float serializedPhasorNorm = std::sqrt(
        0.40f * 0.40f + 0.35f * 0.35f + 0.25f * 0.25f);
    assert(std::abs(serializationLoaded->keys[39].unisonPartials[0]
                        .amplitudeWeights[0] - 0.40f / serializedPhasorNorm) <
           1e-6f);
    assert(serializationLoaded->keyVelocityTakes[39].takes[0]
               .unisonPartials.size() == 1);
    assert(serializationLoaded->keyVelocityTakes[39].takes[0]
               .unisonPartials[0].measured);
    assert(serializationLoaded->keyVelocityTakes[39].takes[0]
               .partialEnvelopes.size() == 1);
    assert(serializationLoaded->keyVelocityTakes[39].takes[0]
               .partialEnvelopes[0].measured);
    assert(serializationLoaded->hasMicProfiles);
    assert(std::abs(serializationLoaded->defaultMicBlend.close - 0.7f) < 1e-6f);
    const auto& savedCloseMicKey =
        serializationLoaded->micKeys[static_cast<size_t>(MicSlot::Close)][39];
    assert(savedCloseMicKey.partials.size() ==
           serializationSource->micKeys[static_cast<size_t>(MicSlot::Close)][39]
               .partials.size());
    assert(!savedCloseMicKey.partials.empty());
    assert(std::abs(savedCloseMicKey.partials.back().amplitude - 0.8f) < 1e-6f);
    assert(savedCloseMicKey.unisonPartials.size() ==
           serializationSource->micKeys[static_cast<size_t>(MicSlot::Close)][39]
               .unisonPartials.size());
    assert(savedCloseMicKey.unisonPartials.back().measured);
    assert(savedCloseMicKey.partialEnvelopes.size() ==
           serializationSource->micKeys[static_cast<size_t>(MicSlot::Close)][39]
               .partialEnvelopes.size());
    assert(savedCloseMicKey.partialEnvelopes.back().measured);
    assert(savedCloseMicKey.bodyModes.size() == 1);
    assert(std::abs(savedCloseMicKey.bodyModes[0].frequency - 2400.0f) < 1e-6f);
    assert(serializationLoaded->keyVelocityTakes[39].takes[0].bodyModes.size() == 1);
    assert(serializationLoaded->micKeyVelocityTakes[
        static_cast<size_t>(MicSlot::Close)][39].takes.size() == 2);
    assert(serializationLoaded->microphones.size() == 1);
    assert(serializationLoaded->microphones[0].microphoneType == "neumann");
    assert(std::abs(serializationLoaded->microphones[0].distanceMeters - 0.25f) < 1e-6f);
    assert(serializationLoaded->microphones[0].directionMeasured);
    assert(std::abs(serializationLoaded->microphones[0].azimuthDegrees - 45.0f) < 1e-6f);
    assert(std::abs(serializationLoaded->microphones[0].elevationDegrees + 10.0f) < 1e-6f);
    assert(std::abs(serializationLoaded->microphones[0].frequencyResponseDb[3] + 2.5f) < 1e-6f);
    assert(serializationLoaded->eventProfiles[
        static_cast<size_t>(AcousticEventKind::Hammer)].measured);
    assert(serializationLoaded->formatVersion == "6.0");
    assert(serializationLoaded->keys[39].hasMeasuredAttackTiming);
    assert(std::abs(serializationLoaded->keys[39].onsetDelayMs - 3.25f) < 1e-6f);
    assert(!serializationLoaded->keys[0].hasMeasuredAttackTiming);
    const auto& loadedCloseMicTiming =
        serializationLoaded->micKeys[static_cast<size_t>(MicSlot::Close)][39];
    assert(loadedCloseMicTiming.hasMeasuredAttackTiming);
    assert(std::abs(loadedCloseMicTiming.onsetDelayMs - 1.75f) < 1e-6f);
    assert(serializationLoaded->sampleEventTakes.size() == 2);
    const auto& loadedReleaseTake = serializationLoaded->sampleEventTakes[0];
    assert(loadedReleaseTake.eventType == SampleEventType::NoteRelease);
    assert(loadedReleaseTake.midiNote == 60);
    assert(loadedReleaseTake.measuredVelocity == 50);
    assert(loadedReleaseTake.hasExplicitVelocityMapping);
    assert(loadedReleaseTake.takeIndex == 2);
    assert(loadedReleaseTake.roundRobinIndex == 3);
    assert(loadedReleaseTake.groupId == 17);
    assert(loadedReleaseTake.microphone == MicSlot::Room);
    assert(loadedReleaseTake.hasMicrophoneMapping);
    assert(loadedReleaseTake.sourcePath == releaseTake.sourcePath);
    assert(loadedReleaseTake.hasAudioFeatures);
    assert(loadedReleaseTake.audioFeatures.measured);
    assert(loadedReleaseTake.hasTonalFeatures);
    assert(loadedReleaseTake.tonalFeatures.hasMeasuredAttackTiming);
    assert(loadedReleaseTake.tonalFeatures.partialEnvelopes.size() == 1);
    assert(loadedReleaseTake.tonalFeatures.partialEnvelopes[0].measured);
    assert(std::abs(loadedReleaseTake.tonalFeatures.onsetDelayMs - 3.25f) < 1e-6f);
    assert(!loadedReleaseTake.tonalFeatures.partials.empty());
    assert(loadedReleaseTake.tonalFeatures.unisonPartials.size() == 1);
    assert(loadedReleaseTake.tonalFeatures.unisonPartials[0].measured);
    const auto& loadedMechanicalTake = serializationLoaded->sampleEventTakes[1];
    assert(loadedMechanicalTake.eventType == SampleEventType::MechanicalNoise);
    assert(loadedMechanicalTake.midiNote == -1);
    assert(loadedMechanicalTake.measuredVelocity == 0);
    assert(!loadedMechanicalTake.hasExplicitVelocityMapping);
    assert(loadedMechanicalTake.hasAudioFeatures);
    assert(!loadedMechanicalTake.hasTonalFeatures);
    assert(serializationLoaded->keyVelocityTakes[39].takes[0].hasExplicitVelocityMapping);
    assert(!serializationLoaded->keyVelocityTakes[39].takes[0].hasVelocityHint);
    std::filesystem::remove(serializedProfilePath);

    // Version-1 profiles retain their original binary layout and remain
    // readable after the append-only version-3 event-take extension.
    const auto profileV1Path =
        std::filesystem::temp_directory_path() / "ASFI-profile-v1-compat.sfsprof";
    {
        std::ofstream out(profileV1Path, std::ios::binary);
        assert(out.good());
        const uint32_t magic = 0x53465350;
        const uint32_t version = 1;
        const auto writeLegacyString = [&](const std::string& value) {
            const uint32_t length = static_cast<uint32_t>(value.size());
            out.write(reinterpret_cast<const char*>(&length), sizeof(length));
            if (length)
                out.write(value.data(), static_cast<std::streamsize>(length));
        };
        out.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
        out.write(reinterpret_cast<const char*>(&version), sizeof(version));
        writeLegacyString("Legacy v1 profile");
        writeLegacyString("Original manufacturer");
        writeLegacyString("Original model");
        writeLegacyString("0.1.0");
        writeLegacyString("1.1");
        const uint64_t profileId = 42;
        const float sampleRate = 44100.0f;
        const int numKeys = 1;
        const int lowestMidiNote = 60;
        const float confidence = 0.75f;
        const bool validated = false;
        const PedalModel pedal{};
        const float stereoWidth = 0.5f;
        const float roomSize = 0.25f;
        out.write(reinterpret_cast<const char*>(&profileId), sizeof(profileId));
        out.write(reinterpret_cast<const char*>(&sampleRate), sizeof(sampleRate));
        out.write(reinterpret_cast<const char*>(&numKeys), sizeof(numKeys));
        out.write(reinterpret_cast<const char*>(&lowestMidiNote), sizeof(lowestMidiNote));
        out.write(reinterpret_cast<const char*>(&confidence), sizeof(confidence));
        out.write(reinterpret_cast<const char*>(&validated), sizeof(validated));
        out.write(reinterpret_cast<const char*>(&pedal), sizeof(pedal));
        out.write(reinterpret_cast<const char*>(&stereoWidth), sizeof(stereoWidth));
        out.write(reinterpret_cast<const char*>(&roomSize), sizeof(roomSize));

        const KeyProfile& legacyKey = p.keys[39];
        out.write(reinterpret_cast<const char*>(&legacyKey.fundamentalHz), sizeof(float));
        out.write(reinterpret_cast<const char*>(&legacyKey.inharmonicityB), sizeof(float));
        out.write(reinterpret_cast<const char*>(&legacyKey.numStrings), sizeof(int));
        out.write(reinterpret_cast<const char*>(legacyKey.stringDetuneCents.data()),
                  sizeof(float) * 3);
        const uint32_t partialCount = static_cast<uint32_t>(
            std::min(legacyKey.partials.size(), size_t(kMaxPartialsPerVoice)));
        out.write(reinterpret_cast<const char*>(&partialCount), sizeof(partialCount));
        for (uint32_t i = 0; i < partialCount; ++i)
            out.write(reinterpret_cast<const char*>(&legacyKey.partials[i]), sizeof(Partial));
        out.write(reinterpret_cast<const char*>(&legacyKey.decay), sizeof(MultiStageDecay));
        out.write(reinterpret_cast<const char*>(&legacyKey.residual), sizeof(NoiseStatistics));
        out.write(reinterpret_cast<const char*>(&legacyKey.hammer), sizeof(HammerModel));
        out.write(reinterpret_cast<const char*>(&legacyKey.attackTime), sizeof(float));
        out.write(reinterpret_cast<const char*>(&legacyKey.releaseTime), sizeof(float));
        out.write(reinterpret_cast<const char*>(&legacyKey.keyOffNoiseGain), sizeof(float));
        out.write(reinterpret_cast<const char*>(&legacyKey.confidence), sizeof(float));
        assert(out.good());
    }
    auto legacyV1Loaded = std::make_unique<InstrumentProfile>();
    assert(loadInstrumentProfile(*legacyV1Loaded, profileV1Path.string()));
    assert(legacyV1Loaded->name == "Legacy v1 profile");
    assert(legacyV1Loaded->formatVersion == "1.1");
    assert(legacyV1Loaded->numKeys == 1);
    assert(legacyV1Loaded->lowestMidiNote == 60);
    assert(std::abs(legacyV1Loaded->sampleRateUsed - 44100.0f) < 1.0e-6f);
    assert(std::abs(legacyV1Loaded->keys[0].fundamentalHz -
                    p.keys[39].fundamentalHz) < 1.0e-6f);
    assert(!legacyV1Loaded->hasMicProfiles);
    assert(legacyV1Loaded->keyVelocityTakes[0].takes.empty());
    assert(legacyV1Loaded->sampleEventTakes.empty());
    std::filesystem::remove(profileV1Path);

    // An empty library and silent audio must never be reported as a successful
    // measurement or manufacture a default profile with a false success state.
    const auto emptyLibraryDir =
        std::filesystem::temp_directory_path() / "ASFI-Empty-Library-Smoke";
    std::filesystem::remove_all(emptyLibraryDir);
    std::filesystem::create_directories(emptyLibraryDir);
    reportTestStage("empty-library: directory ready");
    const auto fourMicBlend =
        MeasurementEngine::defaultMicBlendForAvailability(true, true, true, true);
    assert(fourMicBlend.close > 0.0f);
    assert(fourMicBlend.player > 0.0f);
    assert(fourMicBlend.room > 0.0f);
    assert(fourMicBlend.ambient > 0.0f);
    assert(std::abs(fourMicBlend.close + fourMicBlend.player +
                    fourMicBlend.room + fourMicBlend.ambient - 1.0f) < 1e-6f);
    const auto noMicBlend =
        MeasurementEngine::defaultMicBlendForAvailability(false, false, false, false);
    assert(std::abs(noMicBlend.close - 1.0f) < 1e-6f);
    assert(noMicBlend.player == 0.0f && noMicBlend.room == 0.0f &&
           noMicBlend.ambient == 0.0f);
    reportTestStage("empty-library: mic blend checks passed");
    assert(SfzParser::findSfzFiles(emptyLibraryDir.string()).empty());
    reportTestStage("empty-library: direct SFZ search returned empty");
    assert(SfzParser::findSfzFilesForSampleDirectory(
        emptyLibraryDir.string()).empty());
    reportTestStage("empty-library: SFZ parent search short-circuited");
    const auto emptyKontaktInventory =
        KontaktMapper::inspectKontaktAssets(emptyLibraryDir.string());
    assert(emptyKontaktInventory.ncwFiles == 0);
    assert(emptyKontaktInventory.nkiInstruments == 0);
    reportTestStage("empty-library: Kontakt inventory returned empty");

    MeasurementEngine emptyLibraryEngine;
    bool preparationStageReported = false;
    bool filenameScanCompletionReported = false;
    bool sfzMappingStageReported = false;
    emptyLibraryEngine.setProgressCallback(
        [&](const MeasurementProgressInfo& progress) {
            if (progress.stage == "Preparing measurement")
                preparationStageReported = true;
            if (progress.stage == "Sample filename scan complete")
                filenameScanCompletionReported =
                    progress.completed == progress.total;
            if (progress.stage == "Parsing SFZ mappings")
                sfzMappingStageReported = true;
            std::cerr << "[ASFI empty-library progress] "
                      << progress.stage << " | " << progress.detail
                      << " | " << progress.completed << "/"
                      << progress.total << std::endl;
        });
    reportTestStage("empty-library: starting no-sample scan");
    std::string emptyLibraryError;
    const bool emptyLibraryRejected = measureLibraryThrows(
        emptyLibraryEngine, emptyLibraryDir.string(), &emptyLibraryError);
    assert(emptyLibraryRejected);
    assert(emptyLibraryError.find("No usable WAV samples") != std::string::npos);
    assert(preparationStageReported);
    assert(!filenameScanCompletionReported);
    assert(!sfzMappingStageReported);
    reportTestStage("empty-library: empty root rejected before recursive scan");

    // Progress notification failures during the initial scan are advisory and
    // must not replace the real empty-library diagnostic.
    MeasurementEngine throwingScanProgressEngine;
    throwingScanProgressEngine.setProgressCallback(
        [](const MeasurementProgressInfo&) {
            throw std::runtime_error("simulated scan UI notification failure");
        });
    std::string throwingScanError;
    const bool emptyLibraryStillRejected = measureLibraryThrows(
        throwingScanProgressEngine, emptyLibraryDir.string(),
        &throwingScanError);
    assert(emptyLibraryStillRejected);
    assert(throwingScanError.find("No usable WAV samples") != std::string::npos);
    reportTestStage("empty-library: throwing progress callback rejected");

    MeasurementEngine cancelledLibraryEngine;
    cancelledLibraryEngine.requestCancel();
    const bool cancelledBeforeScan = measureLibraryThrows(
        cancelledLibraryEngine, emptyLibraryDir.string());
    assert(cancelledBeforeScan);
    reportTestStage("empty-library: cancellation check passed");

    // Worker completions may come from several pool threads, but UI progress
    // must remain on the single measurement-caller thread that owns its SPSC
    // queue. Invalid paths keep this test independent of external audio files.
    ThreadPool exceptionSafePool(1);
    std::atomic<bool> workerSurvivedException{false};
    exceptionSafePool.enqueue([]() { throw std::runtime_error("test worker exception"); });
    exceptionSafePool.enqueue([&]() {
        workerSurvivedException.store(true, std::memory_order_release);
    });
    exceptionSafePool.wait();
    assert(exceptionSafePool.failedJobs() == 1);
    assert(workerSurvivedException.load(std::memory_order_acquire));
    reportTestStage("measurement workers: exception recovery passed");

    ThreadPool progressTestPool(2);
    std::vector<ParallelNoteJob> progressJobs(8);
    for (size_t index = 0; index < progressJobs.size(); ++index) {
        progressJobs[index].midiNote = 48 + static_cast<int>(index);
        progressJobs[index].path = (emptyLibraryDir / "missing.flac").string();
    }
    const auto progressCaller = std::this_thread::get_id();
    bool progressCallbackCalled = false;
    bool progressOnCallerThread = true;
    const auto rejectedJobs = runParallelAnalysis(
        progressJobs, progressTestPool, nullptr,
        [&](size_t completed, size_t total, size_t activeWorkers,
            const ParallelNoteJob* latestCompleted) {
            progressCallbackCalled = true;
            progressOnCallerThread =
                progressOnCallerThread &&
                std::this_thread::get_id() == progressCaller;
            assert(completed <= total);
            assert(total == progressJobs.size());
            assert(activeWorkers <= progressTestPool.size());
            if (latestCompleted)
                assert(latestCompleted->midiNote >= 48 &&
                       latestCompleted->midiNote < 56);
        });
    assert(rejectedJobs.size() == progressJobs.size());
    assert(progressCallbackCalled);
    assert(progressOnCallerThread);
    reportTestStage("completed: scan and caller-thread progress");
    for (const auto& job : rejectedJobs)
        assert(!job.ok);

    // A valid measured WAV must populate the static KeyProfile with the same
    // onset/attack data as its velocity Take. This prevents legacy/static
    // fallback voices from silently using the procedural attack envelope.
    const auto measuredTimingDir =
        std::filesystem::temp_directory_path() / "ASFI-Measured-Timing";
    std::filesystem::remove_all(measuredTimingDir);
    std::filesystem::create_directories(measuredTimingDir);
    const auto measuredTimingWavPath =
        measuredTimingDir / "measured-timing-c4.wav";
    constexpr uint32_t measuredTimingRate = 44100;
    constexpr size_t measuredTimingFrames = 16384;
    constexpr size_t measuredTimingStart = 171;
    std::vector<int16_t> measuredTimingPcm(measuredTimingFrames, 0);
    const float measuredTimingF0 = midiNoteToHz(60);
    for (size_t frame = measuredTimingStart;
         frame < measuredTimingPcm.size(); ++frame) {
        const float time = static_cast<float>(frame - measuredTimingStart) /
                           static_cast<float>(measuredTimingRate);
        const float sample =
            0.55f * std::sin(2.0f * kPi * measuredTimingF0 * time) +
            0.22f * std::sin(4.0f * kPi * measuredTimingF0 * time + 0.31f) +
            0.11f * std::sin(6.0f * kPi * measuredTimingF0 * time + 0.57f);
        measuredTimingPcm[frame] = static_cast<int16_t>(
            std::lround(clamp(sample, -0.999f, 0.999f) * 32767.0f));
    }
    {
        std::ofstream out(measuredTimingWavPath, std::ios::binary);
        assert(out.good());
        out.write("RIFF", 4);
        writeU32Le(out, static_cast<uint32_t>(
            36 + measuredTimingPcm.size() * sizeof(int16_t)));
        out.write("WAVE", 4);
        out.write("fmt ", 4);
        writeU32Le(out, 16);
        writeU16Le(out, 1); // PCM
        writeU16Le(out, 1); // mono
        writeU32Le(out, measuredTimingRate);
        writeU32Le(out, measuredTimingRate * 2);
        writeU16Le(out, 2);
        writeU16Le(out, 16);
        out.write("data", 4);
        writeU32Le(out, static_cast<uint32_t>(
            measuredTimingPcm.size() * sizeof(int16_t)));
        for (int16_t sample : measuredTimingPcm)
            writeU16Le(out, static_cast<uint16_t>(sample));
        assert(out.good());
    }
    ParallelNoteJob measuredTimingJob;
    measuredTimingJob.midiNote = 60;
    measuredTimingJob.path = measuredTimingWavPath.string();
    measuredTimingJob.midiVelocityMin = 64;
    measuredTimingJob.midiVelocityMax = 127;
    measuredTimingJob.velocityRangeKnown = true;
    measuredTimingJob.hasExplicitVelocityMapping = true;
    measuredTimingJob.velocityCenter = 0.75f;
    ThreadPool measuredTimingPool(1);
    const std::vector<ParallelNoteJob> measuredTimingJobs{measuredTimingJob};
    const auto measuredTimingResults = runParallelAnalysis(
        measuredTimingJobs, measuredTimingPool, nullptr);
    assert(measuredTimingResults.size() == 1);
    assert(measuredTimingResults[0].ok);
    assert(measuredTimingResults[0].key.hasMeasuredAttackTiming);
    assert(measuredTimingResults[0].key.onsetDelayMs > 1.0f);
    assert(measuredTimingResults[0].key.attackTime > 0.0f);
    assert(std::abs(
        measuredTimingResults[0].key.onsetDelayMs -
        measuredTimingResults[0].take.attackDelayMs) < 1.0e-6f);
    assert(std::abs(
        measuredTimingResults[0].key.attackTime -
        measuredTimingResults[0].take.attackTime) < 1.0e-6f);
    std::filesystem::remove_all(measuredTimingDir);

    // A progress callback is advisory: if client/UI notification throws,
    // analysis must still finish, join every worker, and return its results.
    ThreadPool throwingProgressPool(2);
    bool throwingProgressCallbackCalled = false;
    const auto resultsAfterProgressFailure = runParallelAnalysis(
        progressJobs, throwingProgressPool, nullptr,
        [&](size_t, size_t, size_t, const ParallelNoteJob*) {
            throwingProgressCallbackCalled = true;
            throw std::runtime_error("simulated UI progress failure");
        });
    assert(throwingProgressCallbackCalled);
    assert(resultsAfterProgressFailure.size() == progressJobs.size());
    assert(throwingProgressPool.failedJobs() == 0);
    for (const auto& job : resultsAfterProgressFailure)
        assert(!job.ok);

    // Pool destruction must drain jobs already accepted into the queue.
    std::atomic<size_t> drainedTasks{0};
    {
        ThreadPool drainingPool(2);
        for (size_t i = 0; i < 64; ++i)
            drainingPool.enqueue([&drainedTasks]() {
                drainedTasks.fetch_add(1, std::memory_order_relaxed);
            });
    }
    assert(drainedTasks.load(std::memory_order_relaxed) == 64);

    std::array<std::atomic<size_t>, 17> parallelVisits{};
    ThreadPool parallelForPool(3);
    parallelFor(0, parallelVisits.size(), parallelForPool,
        [&](size_t index) {
            parallelVisits[index].fetch_add(1, std::memory_order_relaxed);
        });
    for (const auto& visits : parallelVisits)
        assert(visits.load(std::memory_order_relaxed) == 1);

    // Reversed half-open ranges are empty and must not underflow size_t.
    std::atomic<size_t> reversedRangeVisits{0};
    parallelFor(10, 5, parallelForPool,
        [&](size_t) {
            reversedRangeVisits.fetch_add(1, std::memory_order_relaxed);
        });
    assert(reversedRangeVisits.load(std::memory_order_relaxed) == 0);

    // Exercise the actual worker-render path and verify that each voice is
    // mixed exactly once into the output buffers.
    ParallelRenderConfig parallelConfig;
    parallelConfig.maxWorkers = 2;
    parallelConfig.minVoicesForParallel = 1;
    parallelConfig.useParallelReduce = false;
    ParallelVoiceRenderer parallelRenderer(parallelConfig);
    const std::array<size_t, 5> renderIndices{0, 1, 2, 3, 4};
    alignas(32) std::array<float, 64> parallelLeft{};
    alignas(32) std::array<float, 64> parallelRight{};
    parallelRenderer.render(
        renderIndices.data(), renderIndices.size(),
        parallelLeft.data(), parallelRight.data(), parallelLeft.size(),
        [](size_t voice, float* left, float* right, size_t frames) {
            std::fill_n(left, frames, static_cast<float>(voice + 1));
            std::fill_n(right, frames, -static_cast<float>(voice + 1));
        });
    for (size_t frame = 0; frame < parallelLeft.size(); ++frame) {
        assert(std::abs(parallelLeft[frame] - 15.0f) < 1e-5f);
        assert(std::abs(parallelRight[frame] + 15.0f) < 1e-5f);
    }

    // Repeated blocks exercise worker wakeups across rapidly reused generations.
    for (size_t block = 0; block < 128; ++block) {
        parallelLeft.fill(0.0f);
        parallelRight.fill(0.0f);
        parallelRenderer.render(
            renderIndices.data(), renderIndices.size(),
            parallelLeft.data(), parallelRight.data(), parallelLeft.size(),
            [block](size_t voice, float* left, float* right, size_t frames) {
                const float value = static_cast<float>(voice + 1) +
                                    static_cast<float>(block) * 0.001f;
                std::fill_n(left, frames, value);
                std::fill_n(right, frames, -value);
            });
        const float expected = 15.0f + static_cast<float>(block) * 0.005f;
        for (size_t frame = 0; frame < parallelLeft.size(); ++frame) {
            assert(std::abs(parallelLeft[frame] - expected) < 1e-4f);
            assert(std::abs(parallelRight[frame] + expected) < 1e-4f);
        }
    }
    const auto parallelTiming = parallelRenderer.timingSnapshot();
    assert(parallelTiming.workerCount == 2);
    assert(parallelTiming.dispatchCount >= 129);
    assert(parallelTiming.lastDispatchNanoseconds > 0);
    assert(parallelTiming.maxDispatchNanoseconds >=
           parallelTiming.lastDispatchNanoseconds);

    // A callback-thread failure must still wait for all dispatched workers
    // before returning control to the caller.
    bool parallelMainFailureReported = false;
    try {
        parallelRenderer.render(
            renderIndices.data(), renderIndices.size(),
            parallelLeft.data(), parallelRight.data(), parallelLeft.size(),
            [](size_t voice, float* left, float* right, size_t frames) {
                if (voice == 0)
                    throw std::runtime_error("simulated callback-thread failure");
                std::fill_n(left, frames, 1.0f);
                std::fill_n(right, frames, -1.0f);
            });
    } catch (const std::runtime_error&) {
        parallelMainFailureReported = true;
    }
    assert(parallelMainFailureReported);

    // Worker exceptions must be surfaced instead of silently dropping voices.
    ParallelVoiceRenderer failingParallelRenderer(parallelConfig);
    bool parallelWorkerFailureReported = false;
    try {
        failingParallelRenderer.render(
            renderIndices.data(), renderIndices.size(),
            parallelLeft.data(), parallelRight.data(), parallelLeft.size(),
            [](size_t voice, float* left, float* right, size_t frames) {
                if (voice == 2)
                    throw std::runtime_error("simulated voice-render failure");
                std::fill_n(left, frames, 1.0f);
                std::fill_n(right, frames, -1.0f);
            });
    } catch (const std::runtime_error&) {
        parallelWorkerFailureReported = true;
    }
    assert(parallelWorkerFailureReported);

    // Sparse blocks leave several persistent worker slots idle. Every slot
    // must still acknowledge each dispatch before its shared context is reused.
    ParallelRenderConfig sparseConfig;
    sparseConfig.maxWorkers = 4;
    sparseConfig.minVoicesForParallel = 1;
    sparseConfig.useParallelReduce = false;
    ParallelVoiceRenderer sparseRenderer(sparseConfig);
    const std::array<size_t, 2> sparseIndices{0, 1};
    for (size_t block = 0; block < 128; ++block) {
        parallelLeft.fill(0.0f);
        parallelRight.fill(0.0f);
        sparseRenderer.render(
            sparseIndices.data(), sparseIndices.size(),
            parallelLeft.data(), parallelRight.data(), parallelLeft.size(),
            [block](size_t voice, float* left, float* right, size_t frames) {
                const float value = static_cast<float>(voice + 1) +
                                    static_cast<float>(block) * 0.001f;
                std::fill_n(left, frames, value);
                std::fill_n(right, frames, -value);
            });
        const float expected = 3.0f + static_cast<float>(block) * 0.002f;
        for (size_t frame = 0; frame < parallelLeft.size(); ++frame) {
            assert(std::abs(parallelLeft[frame] - expected) < 1e-4f);
            assert(std::abs(parallelRight[frame] + expected) < 1e-4f);
        }
    }
    const auto sparseTiming = sparseRenderer.timingSnapshot();
    assert(sparseTiming.workerCount == 4);
    assert(sparseTiming.dispatchCount == 128);
    assert(sparseTiming.lastDispatchNanoseconds > 0);
    reportTestStage("completed: thread pool and parallel renderer");

    std::array<float, 2048> silentSamples{};
    const auto silentAnalysis =
        AnalysisPipeline::analyze(silentSamples.data(), silentSamples.size(),
                                  44100.0f, 440.0f);
    assert(silentAnalysis.confidence == 0.0f);
    assert(silentAnalysis.partials.empty());
    const auto invalidAnalysis =
        AnalysisPipeline::analyze(nullptr, 2048, 44100.0f, 440.0f);
    assert(invalidAnalysis.confidence == 0.0f);
    std::filesystem::remove_all(emptyLibraryDir);

    // Resonator stability
    ComplexResonator r;
    r.setup(440.0f, 1.0f, 48000.0f);
    r.excite(1.0f);
    float sum = 0.0f;
    for (int i = 0; i < 48000; ++i) {
        float s = r.process();
        sum += s * s;
        assert(std::isfinite(s));
    }
    assert(sum > 0.0f);
    reportTestStage("completed: resonator DSP");

    // The waveguide feedback delay must track the played fundamental:
    // 440 Hz repeats after about 109 frames at 48 kHz, while 220 Hz repeats
    // after about 218 frames. This also guards against reading and writing
    // the same circular-buffer position (which bypasses the delay).
    DigitalWaveguide waveguide440;
    waveguide440.prepare(48000.0f);
    waveguide440.setFrequency(440.0f);
    waveguide440.setDecay(0.1f);
    waveguide440.excite(1.0f);
    std::array<float, 260> waveguide440Output{};
    for (float& sample : waveguide440Output)
        sample = waveguide440.process();

    DigitalWaveguide waveguide220;
    waveguide220.prepare(48000.0f);
    waveguide220.setFrequency(220.0f);
    waveguide220.setDecay(0.1f);
    waveguide220.excite(1.0f);
    std::array<float, 260> waveguide220Output{};
    for (float& sample : waveguide220Output)
        sample = waveguide220.process();

    auto maxAbsInRange = [](const auto& samples, size_t begin, size_t end) {
        float maximum = 0.0f;
        for (size_t index = begin; index < end; ++index)
            maximum = std::max(maximum, std::abs(samples[index]));
        return maximum;
    };
    assert(maxAbsInRange(waveguide440Output, 100, 120) > 0.01f);
    assert(maxAbsInRange(waveguide220Output, 210, 230) > 0.01f);
    assert(maxAbsInRange(waveguide220Output, 100, 120) < 1e-7f);

    runSympatheticDecayRegressionTests();
    runSelectiveSympatheticCouplingTests();

    reportTestStage("completed: waveguide and sympathetic resonance");

    // Inharmonicity
    std::vector<std::pair<float, float>> peaks = {
        {440.0f, 1.0f}, {881.5f, 0.7f}, {1324.0f, 0.4f}, {1768.0f, 0.25f}
    };
    auto res = InharmonicityEstimator::estimate(peaks, 440.0f);
    assert(res.B > 0.0f && res.B < 0.01f);

    // MIDI callback dispatch (hardware-independent injection path).
    MidiHandler midi;
    int receivedNoteOn = 0;
    int receivedNoteOff = 0;
    int receivedCc = 0;
    float receivedBend = 0.0f;
    midi.setNoteOnCallback([&](const NoteOnEvent& event) {
        assert(event.midiNote == 60);
        assert(event.velocity > 0.74f && event.velocity < 0.76f);
        ++receivedNoteOn;
    });
    midi.setNoteOffCallback([&](const NoteOffEvent& event) {
        assert(event.midiNote == 60);
        ++receivedNoteOff;
    });
    midi.setCcCallback([&](int controller, float value) {
        assert(controller == 64);
        assert(value > 0.49f && value < 0.51f);
        ++receivedCc;
    });
    midi.setPitchBendCallback([&](float semitones) {
        receivedBend = semitones;
    });
    midi.injectNoteOn(60, 0.75f);
    midi.injectNoteOff(60);
    midi.injectCC(64, 0.5f);
    midi.injectPitchBend(1.25f);
    const auto midiDevices = midi.enumerateDevices();
    assert(!midiDevices.empty());
    if (midiDevices.front().id == "virtual") {
        assert(midi.open("virtual"));
        assert(midi.isOpen());
        midi.close();
        assert(!midi.isOpen());
    }
    assert(receivedNoteOn == 1);
    assert(receivedNoteOff == 1);
    assert(receivedCc == 1);
    assert(std::abs(receivedBend - 1.25f) < 1e-6f);

    reportTestStage("completed: MIDI");

    // Shared-mode period requests are rounded to an endpoint-supported
    // fundamental period and remain inside the advertised frame range.
    assert(resolveWasapiSharedPeriodFrames(256, 48, 128, 480) == 240);
    assert(resolveWasapiSharedPeriodFrames(64, 48, 128, 480) == 144);
    assert(resolveWasapiSharedPeriodFrames(6912, 48, 128, 480) == 480);
    assert(resolveWasapiSharedPeriodFrames(256, 0, 128, 480) == 0);
    assert(resolveWasapiSharedPeriodFrames(256, 48, 0, 480) == 0);
    assert(resolveWasapiSharedPeriodFrames(256, 48, 480, 128) == 0);

    // WASAPI endpoint failure must still leave a usable offline callback.
    WasapiDevice offlineAudio;
    AudioSettings offlineSettings;
    offlineSettings.deviceId = "missing-endpoint-for-offline-test";
    offlineSettings.sampleRate = 44100;
    offlineSettings.bufferSize = 128;
    int offlineCallbackCount = 0;
    int offlineFormatCount = 0;
    int offlineSampleRate = 0;
    int offlineBufferFrames = 0;
    assert(offlineAudio.initialize(
        offlineSettings,
        [&](float* outLeft, float* outRight, size_t frames) {
            ++offlineCallbackCount;
            for (size_t frame = 0; frame < frames; ++frame) {
                outLeft[frame] = 0.25f;
                outRight[frame] = -0.25f;
            }
        },
        [&](int sampleRate, int bufferFrames) {
            ++offlineFormatCount;
            offlineSampleRate = sampleRate;
            offlineBufferFrames = bufferFrames;
        }));
    assert(offlineAudio.isRunning());
    assert(!offlineAudio.isHardwareActive());
    assert(offlineAudio.canProcessOffline());
    assert(offlineFormatCount == 1);
    assert(offlineSampleRate == 44100);
    assert(offlineBufferFrames == 128);
    std::array<float, 64> offlineLeft{}, offlineRight{};
    offlineAudio.processOffline(offlineLeft.data(), offlineRight.data(),
                                offlineLeft.size());
    assert(offlineCallbackCount == 1);
    for (size_t frame = 0; frame < offlineLeft.size(); ++frame) {
        assert(std::abs(offlineLeft[frame] - 0.25f) < 1e-7f);
        assert(std::abs(offlineRight[frame] + 0.25f) < 1e-7f);
    }
    offlineAudio.shutdown();
    assert(!offlineAudio.isRunning());
    assert(offlineAudio.canProcessOffline());
    reportTestStage("completed: WASAPI offline fallback");

    // A not-yet-prepared engine accepts control messages without touching
    // unallocated voice state and produces deterministic silence.
    VoiceManager coldManager;
    coldManager.setSustainPedal(1.0f);
    coldManager.setSustainPedal(0.0f);
    coldManager.setPitchBend(1.0f);
    coldManager.setBrightness(0.7f);
    coldManager.setResonanceScale(0.8f);
    coldManager.setHammerNoiseGain(0.9f);
    coldManager.setMechanicalNoiseGain(0.6f);
    coldManager.setStereoWidth(0.5f);
    coldManager.setAttackScale(1.5f);
    coldManager.noteOff(NoteOffEvent{});
    coldManager.allNotesOff();
    std::array<float, 16> coldLeft, coldRight;
    coldLeft.fill(1.0f);
    coldRight.fill(-1.0f);
    coldManager.processBlock(coldLeft.data(), coldRight.data(), coldLeft.size());
    for (float sample : coldLeft) assert(sample == 0.0f);
    for (float sample : coldRight) assert(sample == 0.0f);

    // A serial-only renderer must not create an unused background thread pool.
    ParallelRenderConfig serialConfig;
    serialConfig.useParallel = false;
    ParallelVoiceRenderer serialRenderer(serialConfig);
    assert(serialRenderer.workerCount() == 0);

    // SPSC queue FIFO, full, and empty conditions.
    SpscQueue<RtMessage, 4> queue;
    for (int i = 0; i < 3; ++i) {
        RtMessage message;
        message.note = 60 + i;
        assert(queue.tryPush(message));
    }
    RtMessage overflow;
    assert(!queue.tryPush(overflow));
    for (int i = 0; i < 3; ++i) {
        RtMessage received;
        assert(queue.tryPop(received));
        assert(received.note == 60 + i);
    }
    RtMessage empty;
    assert(!queue.tryPop(empty));

    // Resonator pitch-bend retuning preserves the stored baseline frequency.
    ResonatorSoA pitchResonator;
    pitchResonator.setup(0, 440.0f, 1.0f, 1.0f, 48000.0f);
    pitchResonator.count = 1;
    const float unbentCos = pitchResonator.cosW[0];
    pitchResonator.setFrequencyRatio(centsToRatio(100.0f));
    assert(std::abs(pitchResonator.cosW[0] - unbentCos) > 1e-4f);
    pitchResonator.setFrequencyRatio(1.0f);
    assert(std::abs(pitchResonator.cosW[0] - unbentCos) < 1e-6f);

    reportTestStage("starting: voice manager tests");
    // VoiceManager smoke test: the voice must retain a stable KeyProfile after noteOn.
    VoiceManager manager;
    manager.prepare(48000.0f, 16);
    manager.setMaxVoices(24);
    assert(manager.maxVoices() == 24);
    manager.setMaxVoices(16);
    assert(manager.maxVoices() == 16);
    manager.setProfile(&p);
    manager.setPitchBend(1.0f);
    NoteOnEvent on;
    on.midiNote = 60;
    on.velocity = 0.8f;
    manager.noteOn(on);
    assert(manager.activeVoices() == 1);
    // Live envelope edits update cached per-voice coefficients without
    // rebuilding the full partial/modal key profile.
    manager.setAttackScale(1.5f);
    manager.setReleaseScale(1.25f);
    manager.setAttackScale(1.0f);
    manager.setReleaseScale(1.0f);
    manager.setPitchBend(-1.0f); // active voice retunes in place
    manager.setPitchBend(0.0f);

    std::array<float, VoiceManager::kMaxBlock> left{};
    std::array<float, VoiceManager::kMaxBlock> right{};
    manager.processBlock(left.data(), right.data(), 128);
    bool hasSignal = false;
    for (size_t i = 0; i < 128; ++i) {
        assert(std::isfinite(left[i]));
        assert(std::isfinite(right[i]));
        hasSignal = hasSignal || std::abs(left[i]) > 1e-8f || std::abs(right[i]) > 1e-8f;
    }
    assert(hasSignal);

    NoteOffEvent off;
    off.midiNote = 60;
    manager.noteOff(off);
    // A release-time change during the release stage must refresh the cached
    // multiplier for the already sounding voice.
    manager.setReleaseScale(1.5f);
    manager.setReleaseScale(1.0f);
    for (int block = 0; block < 64 && manager.activeVoices() > 0; ++block)
        manager.processBlock(left.data(), right.data(), 128);
    manager.allNotesOff();
    assert(manager.activeVoices() == 0);

    // Voice stealing reuses an active slot; the public active count must
    // remain capped at the configured polyphony rather than incrementing.
    VoiceManager stealingManager;
    stealingManager.prepare(48000.0f, 1);
    stealingManager.setProfile(&p);
    NoteOnEvent firstStolenNote;
    firstStolenNote.midiNote = 60;
    firstStolenNote.velocity = 0.8f;
    stealingManager.noteOn(firstStolenNote);
    assert(stealingManager.activeVoices() == 1);
    NoteOnEvent replacementNote;
    replacementNote.midiNote = 67;
    replacementNote.velocity = 0.8f;
    stealingManager.noteOn(replacementNote);
    assert(stealingManager.activeVoices() == 1);
    stealingManager.allNotesOff();

    // Sustain pedal holds released voices, and lifting it releases only those
    // voices. Re-triggering the same pitch while the pedal is down must not
    // accidentally keep an older released voice alive.
    manager.setSustainPedal(1.0f);
    NoteOnEvent sustainedOn;
    sustainedOn.midiNote = 60;
    sustainedOn.velocity = 0.8f;
    manager.noteOn(sustainedOn);
    NoteOffEvent sustainedOff;
    sustainedOff.midiNote = 60;
    sustainedOff.releaseVelocity = 0.35f;
    manager.noteOff(sustainedOff);
    assert(manager.activeVoices() == 1);

    manager.noteOn(sustainedOn); // New physical press of the same MIDI key.
    assert(manager.activeVoices() == 2);
    manager.setSustainPedal(0.0f); // Release the older pedal-held voice only.
    for (int block = 0; block < 1024 && manager.activeVoices() > 1; ++block)
        manager.processBlock(left.data(), right.data(), 128);
    assert(manager.activeVoices() == 1);

    manager.noteOff(sustainedOff); // The re-triggered key now releases normally.
    for (int block = 0; block < 1024 && manager.activeVoices() > 0; ++block)
        manager.processBlock(left.data(), right.data(), 128);
    assert(manager.activeVoices() == 0);

    // Multi-stage decay segments are continuous and each measured rate is
    // integrated once. The final stage used to be multiplied twice.
    MultiStageDecay decayCurve;
    decayCurve.numStages = 3;
    decayCurve.stages[0] = {0.0f, 1.0f};
    decayCurve.stages[1] = {0.1f, 2.0f};
    decayCurve.stages[2] = {0.5f, 4.0f};
    assert(std::abs(decayCurve.evaluate(0.1f) - std::exp(-0.1f)) < 1e-5f);
    assert(std::abs(decayCurve.evaluate(0.2f) - std::exp(-0.3f)) < 1e-5f);
    assert(std::abs(decayCurve.evaluate(0.6f) -
                    std::exp(-1.3f)) < 1e-5f);

    // A fitted decay begins at the end of the measured 10%-to-90% attack,
    // not at the beginning of the source file or the beginning of the note.
    std::vector<float> exponentialDecayEnvelope(2000);
    for (size_t frame = 0; frame < exponentialDecayEnvelope.size(); ++frame) {
        const float t = static_cast<float>(frame) / 1000.0f;
        exponentialDecayEnvelope[frame] = std::exp(-2.0f * t);
    }
    const auto attackOffsetDecay = DecayFitter::fit(
        exponentialDecayEnvelope, 1000.0f, 3, 0.025f);
    assert(std::abs(attackOffsetDecay.stages[0].timeSeconds - 0.025f) < 1e-6f);
    assert(attackOffsetDecay.evaluate(0.020f) == 1.0f);
    assert(std::abs(attackOffsetDecay.evaluate(0.175f) -
                    std::exp(-0.3f)) < 0.01f);

    // Kawai-style measured profiles must use the actual MIDI velocity Take
    // and the nearest measured pitch anchor instead of a static/default key.
    auto measuredTakeStorage = std::make_unique<InstrumentProfile>();
    auto& measuredTakeProfile = *measuredTakeStorage;
    measuredTakeProfile.name = "Measured velocity regression";
    measuredTakeProfile.numKeys = kNumKeys;
    measuredTakeProfile.lowestMidiNote = kMidiNoteMin;
    measuredTakeProfile.hasMicProfiles = true;
    measuredTakeProfile.defaultMicBlend = {0.0f, 1.0f, 0.0f, 0.0f};
    KeyProfile& measuredAnchor =
        measuredTakeProfile.getMicKey(MicSlot::Player, 60);
    measuredAnchor.fundamentalHz = midiNoteToHz(60);
    measuredAnchor.inharmonicityB = 0.001f;
    measuredAnchor.attackTime = 0.012f;
    measuredAnchor.releaseTime = 0.2f;
    measuredAnchor.decay.numStages = 1;
    measuredAnchor.decay.stages[0] = {0.0f, 1.0f};
    measuredAnchor.partials = {
        {1.0f, 1.0f, 0.0f, 0.01f, 0.0f, 1.0f},
        {2.0f, 0.5f, 0.0f, 0.01f, 0.0f, 1.0f}
    };

    auto& measuredTakeSet = measuredTakeProfile.micKeyVelocityTakes[1][60 - kMidiNoteMin];
    VelocityTakeProfile quietLayer;
    quietLayer.midiVelocityMin = 1;
    quietLayer.midiVelocityMax = 63;
    quietLayer.velocityRangeKnown = true;
    quietLayer.hasExplicitVelocityMapping = true;
    quietLayer.fundamentalHz = midiNoteToHz(60);
    quietLayer.inharmonicityB = 0.001f;
    quietLayer.attackTime = 0.025f;
    quietLayer.attackDelayMs = 5.0f;
    quietLayer.releaseTime = 0.24f;
    quietLayer.rmsLevel = 0.004f;
    quietLayer.partials = {
        {1.0f, 1.0f, 0.0f, 0.01f, 0.0f, 1.0f},
        {2.0f, 0.5f, 0.0f, 0.01f, 0.0f, 1.0f}
    };
    quietLayer.decay.numStages = 1;
    quietLayer.decay.stages[0] = {0.0f, 1.0f};
    quietLayer.confidence = 0.95f;
    quietLayer.measured = true;

    VelocityTakeProfile strongLayer = quietLayer;
    strongLayer.midiVelocityMin = 64;
    strongLayer.midiVelocityMax = 127;
    strongLayer.attackTime = 0.004f;
    strongLayer.attackDelayMs = 9.0f;
    strongLayer.rmsLevel = 0.016f;
    strongLayer.partials = {
        {1.0f, 1.0f, 0.0f, 0.01f, 0.0f, 1.0f},
        {3.0f, 0.8f, 0.0f, 0.01f, 0.0f, 1.0f}
    };
    strongLayer.bandDecayRates = {1.0f, 1.0f, 1.0f, 1.0f,
                                  9.0f, 9.0f, 9.0f, 9.0f};
    measuredTakeSet.takes = {quietLayer, strongLayer};
    measuredTakeSet.midiVelocityMap.resize(127);
    measuredTakeSet.midiVelocityMeasured.assign(127, 0);
    for (int velocity = 1; velocity <= 127; ++velocity) {
        const size_t index = velocity <= 63 ? 0 : 1;
        measuredTakeSet.midiVelocityMap[static_cast<size_t>(velocity - 1)]
            .push_back(static_cast<uint16_t>(index));
        measuredTakeSet.midiVelocityMeasured[static_cast<size_t>(velocity - 1)] = 1;
    }

    VoiceManager velocityManager;
    velocityManager.prepare(48000.0f, 8);
    velocityManager.setProfile(&measuredTakeProfile);
    const KeyProfile softVelocityKey = velocityManager.blendedKey(60, 32);
    const KeyProfile hardVelocityKey = velocityManager.blendedKey(60, 112);
    assert(softVelocityKey.partials.size() == 2);
    assert(hardVelocityKey.partials.size() == 2);
    assert(std::abs(softVelocityKey.partials[1].frequencyRatio - 2.0f) < 1e-5f);
    assert(std::abs(hardVelocityKey.partials[1].frequencyRatio - 3.0f) < 1e-5f);
    assert(softVelocityKey.hasMeasuredVelocityTake);
    assert(hardVelocityKey.hasMeasuredVelocityTake);
    assert(hardVelocityKey.partials[1].amplitude >
           softVelocityKey.partials[1].amplitude * 1.5f);
    assert(softVelocityKey.partials[1].amplitude >= 0.12f);
    assert(hardVelocityKey.attackTime < softVelocityKey.attackTime);
    // Sample onset latency and the envelope attack are independent measured
    // properties: changing one Take must not be folded into the other.
    assert(std::abs(softVelocityKey.attackTime - 0.025f) < 1e-6f);
    assert(std::abs(hardVelocityKey.attackTime - 0.004f) < 1e-6f);
    assert(std::abs(softVelocityKey.onsetDelayMs - 5.0f) < 1e-6f);
    assert(std::abs(hardVelocityKey.onsetDelayMs - 9.0f) < 1e-6f);
    assert(hardVelocityKey.partials[1].decayRate >
           hardVelocityKey.partials[0].decayRate * 5.0f);

    // MIDI velocity must remain continuous inside a single mapped SFZ layer;
    // selecting the same Take at two velocities must not produce equal gain.
    const KeyProfile softLayerLowVelocity = velocityManager.blendedKey(60, 16);
    const KeyProfile softLayerHighVelocity = velocityManager.blendedKey(60, 48);
    const KeyProfile hardLayerLowVelocity = velocityManager.blendedKey(60, 80);
    const KeyProfile hardLayerHighVelocity = velocityManager.blendedKey(60, 112);
    assert(softLayerHighVelocity.partials[0].amplitude >
           softLayerLowVelocity.partials[0].amplitude * 1.5f);
    assert(hardLayerHighVelocity.partials[0].amplitude >
           hardLayerLowVelocity.partials[0].amplitude * 1.5f);

    // The selected Take changes at MIDI 64. Its gain must follow the same
    // measured RMS curve on both sides instead of restarting at a new
    // +/-6 dB layer-local ramp.
    const KeyProfile velocityBoundaryLow = velocityManager.blendedKey(60, 63);
    const KeyProfile velocityBoundaryHigh = velocityManager.blendedKey(60, 64);
    assert(!velocityBoundaryLow.partials.empty());
    assert(!velocityBoundaryHigh.partials.empty());
    const float boundaryLowGain =
        velocityBoundaryLow.partials[0].amplitude;
    const float boundaryHighGain =
        velocityBoundaryHigh.partials[0].amplitude;
    const float boundaryGainRatio = std::max(boundaryLowGain, boundaryHighGain) /
        std::max(1.0e-8f, std::min(boundaryLowGain, boundaryHighGain));
    assert(boundaryGainRatio < 1.05f);

    // Check all MIDI values: the measured loudness curve must rise
    // monotonically and no adjacent velocity step may create a sudden jump.
    float previousVelocityGain = 0.0f;
    for (int velocity = 1; velocity <= 127; ++velocity) {
        const KeyProfile velocityKey = velocityManager.blendedKey(60, velocity);
        assert(!velocityKey.partials.empty());
        const float currentGain = velocityKey.partials[0].amplitude;
        assert(currentGain + 1.0e-6f >= previousVelocityGain);
        if (previousVelocityGain > 0.0f) {
            const float adjacentRatio =
                std::max(currentGain, previousVelocityGain) /
                std::max(1.0e-8f, std::min(currentGain, previousVelocityGain));
            assert(adjacentRatio < 1.05f);
        }
        previousVelocityGain = currentGain;
    }

    // A loud Take with no MIDI velocity metadata must not enter the measured
    // velocity RMS normalization range. The MIDI 112-selected Take and its
    // output gain must remain unchanged when such a stray file is present.
    const KeyProfile mappedVelocityReference =
        velocityManager.blendedKey(60, 112);
    VelocityTakeProfile unmappedLoudTake = quietLayer;
    unmappedLoudTake.midiVelocity = 0;
    unmappedLoudTake.velocityRangeKnown = false;
    unmappedLoudTake.hasExplicitVelocityMapping = false;
    unmappedLoudTake.hasVelocityHint = false;
    unmappedLoudTake.midiVelocityMin = 1;
    unmappedLoudTake.midiVelocityMax = 127;
    unmappedLoudTake.rmsLevel = 0.064f;
    measuredTakeSet.takes.push_back(unmappedLoudTake);
    const KeyProfile mappedVelocityAfterUnmapped =
        velocityManager.blendedKey(60, 112);
    assert(std::abs(mappedVelocityAfterUnmapped.partials[0].amplitude -
                    mappedVelocityReference.partials[0].amplitude) < 1.0e-6f);
    measuredTakeSet.takes.pop_back();

    // The normalization ceiling must use the representative RR anchor mean,
    // not the loudest individual round-robin recording. A single hot RR at
    // the same MIDI velocity must not pull the mapped Take's gain down.
    const KeyProfile roundRobinGainReference =
        velocityManager.blendedKey(60, 95);
    VelocityTakeProfile loudRoundRobinTake = strongLayer;
    loudRoundRobinTake.roundRobinIndex = 2;
    loudRoundRobinTake.takeId = "strong-layer-hot-rr";
    loudRoundRobinTake.rmsLevel = 0.064f;
    measuredTakeSet.takes.push_back(loudRoundRobinTake);
    const KeyProfile roundRobinGainAfterHotTake =
        velocityManager.blendedKey(60, 95);
    assert(std::abs(roundRobinGainAfterHotTake.partials[0].amplitude -
                    roundRobinGainReference.partials[0].amplitude) < 1.0e-6f);
    measuredTakeSet.takes.pop_back();

    // Changing the attack scale must move the measured decay start by the
    // same amount; otherwise the broadband tail begins before the attack ends.
    measuredTakeSet.takes[0].decay.stages[0] = {0.025f, 1.0f};
    measuredTakeSet.takes[1].decay.stages[0] = {0.004f, 1.0f};
    velocityManager.setAttackScale(2.0f);
    const KeyProfile scaledSoftVelocityKey =
        velocityManager.blendedKey(60, 32);
    assert(std::abs(scaledSoftVelocityKey.attackTime - 0.050f) < 1.0e-6f);
    assert(std::abs(scaledSoftVelocityKey.decay.stages[0].timeSeconds -
                    scaledSoftVelocityKey.attackTime) < 1.0e-6f);
    velocityManager.setAttackScale(1.0f);

    // Multi-microphone playback must preserve each microphone's measured
    // velocity Take instead of blending only the static per-key best profile.
    KeyProfile& closeMicAnchor =
        measuredTakeProfile.getMicKey(MicSlot::Close, 60);
    closeMicAnchor.fundamentalHz = midiNoteToHz(60);
    closeMicAnchor.inharmonicityB = 0.001f;
    closeMicAnchor.partials = {
        {1.0f, 1.0f, 0.0f, 0.01f, 0.0f, 1.0f},
        {7.0f, 0.6f, 0.0f, 0.01f, 0.0f, 1.0f}
    };
    auto& closeTakeSet =
        measuredTakeProfile.micKeyVelocityTakes[0][60 - kMidiNoteMin];
    VelocityTakeProfile closeQuietLayer = quietLayer;
    closeQuietLayer.attackTime = 0.015f;
    closeQuietLayer.attackDelayMs = 7.0f;
    closeQuietLayer.partials = {
        {1.0f, 1.0f, 0.0f, 0.01f, 0.0f, 1.0f},
        {4.0f, 0.7f, 0.0f, 0.01f, 0.0f, 1.0f}
    };
    VelocityTakeProfile closeStrongLayer = closeQuietLayer;
    closeStrongLayer.midiVelocityMin = 64;
    closeStrongLayer.midiVelocityMax = 127;
    closeStrongLayer.attackTime = 0.006f;
    closeStrongLayer.attackDelayMs = 11.0f;
    closeStrongLayer.rmsLevel = 0.014f;
    closeStrongLayer.partials = {
        {1.0f, 1.0f, 0.0f, 0.01f, 0.0f, 1.0f},
        {5.0f, 0.9f, 0.0f, 0.01f, 0.0f, 1.0f}
    };
    closeTakeSet.takes = {closeQuietLayer, closeStrongLayer};
    closeTakeSet.midiVelocityMap.resize(127);
    closeTakeSet.midiVelocityMeasured.assign(127, 0);
    for (int velocity = 1; velocity <= 127; ++velocity) {
        const size_t index = velocity <= 63 ? 0 : 1;
        closeTakeSet.midiVelocityMap[static_cast<size_t>(velocity - 1)]
            .push_back(static_cast<uint16_t>(index));
        closeTakeSet.midiVelocityMeasured[static_cast<size_t>(velocity - 1)] = 1;
    }
    measuredTakeProfile.defaultMicBlend = {0.5f, 0.5f, 0.0f, 0.0f};
    velocityManager.setProfile(&measuredTakeProfile);

    const KeyProfile multiMicSoft = velocityManager.blendedKey(60, 32);
    const KeyProfile multiMicHard = velocityManager.blendedKey(60, 112);
    const auto hasPartialRatio = [](const KeyProfile& key, float ratio) {
        return std::any_of(
            key.partials.begin(), key.partials.end(),
            [ratio](const Partial& partial) {
                return std::abs(partial.frequencyRatio - ratio) < 1.0e-4f;
            });
    };
    assert(multiMicSoft.hasMeasuredVelocityTake);
    assert(multiMicHard.hasMeasuredVelocityTake);
    assert(multiMicSoft.partials.size() == 3);
    assert(multiMicHard.partials.size() == 3);
    assert(hasPartialRatio(multiMicSoft, 2.0f)); // Player soft Take
    assert(hasPartialRatio(multiMicSoft, 4.0f)); // Close soft Take
    assert(hasPartialRatio(multiMicHard, 3.0f)); // Player forte Take
    assert(hasPartialRatio(multiMicHard, 5.0f)); // Close forte Take
    assert(std::abs(multiMicSoft.onsetDelayMs - 6.0f) < 1.0e-5f);
    assert(std::abs(multiMicHard.onsetDelayMs - 10.0f) < 1.0e-5f);
    assert(std::abs(multiMicSoft.attackTime - 0.020f) < 1.0e-5f);
    assert(std::abs(multiMicHard.attackTime - 0.005f) < 1.0e-5f);
    assert(multiMicSoft.hasMeasuredAttackTiming);
    assert(multiMicHard.hasMeasuredAttackTiming);

    // Static multi-mic fallback also needs to blend measured onset values
    // and retain provenance only when every participating mic was measured.
    InstrumentProfile staticMicProfile;
    staticMicProfile.numKeys = kNumKeys;
    staticMicProfile.lowestMidiNote = kMidiNoteMin;
    staticMicProfile.hasMicProfiles = true;
    staticMicProfile.defaultMicBlend = {0.25f, 0.75f, 0.0f, 0.0f};
    KeyProfile& staticClose =
        staticMicProfile.getMicKey(MicSlot::Close, 60);
    staticClose.fundamentalHz = midiNoteToHz(60);
    staticClose.onsetDelayMs = 4.0f;
    staticClose.attackTime = 0.020f;
    staticClose.hasMeasuredAttackTiming = true;
    staticClose.decay.numStages = 1;
    staticClose.decay.stages[0] = {0.020f, 1.5f};
    staticClose.partials = {
        {1.0f, 1.0f, 0.0f, 0.01f, 0.0f, 1.0f},
        {7.0f, 0.6f, 0.2f, 0.02f, 0.0f, 0.9f}
    };
    staticClose.bodyModes = {{1500.0f, 0.3f, 22.0f, 4.0f}};
    KeyProfile& staticPlayer =
        staticMicProfile.getMicKey(MicSlot::Player, 60);
    staticPlayer.fundamentalHz = midiNoteToHz(60);
    staticPlayer.onsetDelayMs = 8.0f;
    staticPlayer.attackTime = 0.040f;
    staticPlayer.hasMeasuredAttackTiming = true;
    staticPlayer.decay.numStages = 1;
    staticPlayer.decay.stages[0] = {0.040f, 2.5f};
    // Reverse the partial ordering and include a distinct 4th partial.
    staticPlayer.partials = {
        {4.0f, 0.7f, -0.2f, 0.03f, 0.0f, 0.85f},
        {1.0f, 0.8f, 0.5f, 0.01f, 0.0f, 0.95f}
    };
    staticPlayer.bodyModes = {{2200.0f, 0.2f, 18.0f, 3.0f}};
    VoiceManager staticMicManager;
    staticMicManager.prepare(48000.0f, 8);
    staticMicManager.setProfile(&staticMicProfile);
    const KeyProfile fullyMeasuredStaticBlend =
        staticMicManager.blendedKey(60, 64);
    assert(fullyMeasuredStaticBlend.hasMeasuredAttackTiming);
    assert(std::abs(fullyMeasuredStaticBlend.onsetDelayMs - 7.0f) < 1.0e-5f);
    assert(std::abs(fullyMeasuredStaticBlend.attackTime - 0.035f) < 1.0e-5f);
    assert(std::abs(fullyMeasuredStaticBlend.decay.stages[0].timeSeconds -
                    fullyMeasuredStaticBlend.attackTime) < 1.0e-5f);
    const auto hasStaticPartialRatio =
        [](const KeyProfile& key, float expectedRatio) {
            return std::any_of(
                key.partials.begin(), key.partials.end(),
                [expectedRatio](const Partial& partial) {
                    return std::abs(partial.frequencyRatio - expectedRatio) <
                           1.0e-4f;
                });
        };
    assert(fullyMeasuredStaticBlend.partials.size() == 3);
    assert(hasStaticPartialRatio(fullyMeasuredStaticBlend, 1.0f));
    assert(hasStaticPartialRatio(fullyMeasuredStaticBlend, 4.0f));
    assert(hasStaticPartialRatio(fullyMeasuredStaticBlend, 7.0f));
    assert(fullyMeasuredStaticBlend.bodyModes.size() == 2);
    assert(std::any_of(
        fullyMeasuredStaticBlend.partials.begin(),
        fullyMeasuredStaticBlend.partials.end(),
        [](const Partial& partial) {
            return partial.frequencyRatio == 1.0f &&
                   partial.amplitude > 0.0f &&
                   partial.phase > 0.05f && partial.phase < 0.5f;
        }));

    staticPlayer.hasMeasuredAttackTiming = false;
    staticMicManager.setProfile(&staticMicProfile);
    const KeyProfile partlyUnmeasuredStaticBlend =
        staticMicManager.blendedKey(60, 64);
    assert(!partlyUnmeasuredStaticBlend.hasMeasuredAttackTiming);

    // The playback path must not multiply velocity on top of the sample's
    // already measured RMS layer. A pianissimo Take remains audible, while
    // forte is louder but stays within a plausible acoustic dynamic range.
    const auto renderVelocityRms = [&](float velocity) {
        velocityManager.allNotesOff();
        NoteOnEvent note;
        note.midiNote = 60;
        note.velocity = velocity;
        velocityManager.noteOn(note);
        double energy = 0.0;
        size_t frames = 0;
        for (size_t block = 0; block < 32; ++block) {
            velocityManager.processBlock(left.data(), right.data(), 128);
            for (size_t frame = 0; frame < 128; ++frame) {
                energy += 0.5 *
                    (static_cast<double>(left[frame]) * left[frame] +
                     static_cast<double>(right[frame]) * right[frame]);
                ++frames;
            }
        }
        velocityManager.allNotesOff();
        return std::sqrt(energy / static_cast<double>(frames));
    };
    const double softRenderRms = renderVelocityRms(32.0f / 127.0f);
    const double hardRenderRms = renderVelocityRms(112.0f / 127.0f);
    assert(softRenderRms > 1.0e-5);
    assert(hardRenderRms > softRenderRms * 1.25);
    assert(hardRenderRms < softRenderRms * 12.0);

    // Rendering two velocities that select the same low/forte layer must
    // still produce a clear continuous loudness change, not only a decay
    // timbre change.
    const double softLayerLowRms = renderVelocityRms(16.0f / 127.0f);
    const double softLayerHighRms = renderVelocityRms(48.0f / 127.0f);
    const double hardLayerLowRms = renderVelocityRms(80.0f / 127.0f);
    const double hardLayerHighRms = renderVelocityRms(112.0f / 127.0f);
    assert(softLayerLowRms > 1.0e-5);
    assert(softLayerHighRms > softLayerLowRms * 1.4);
    assert(hardLayerHighRms > hardLayerLowRms * 1.4);

    // The measured attackTime is the 10%-to-90% amplitude rise interval.
    // currentEnergy() exposes the active envelope level (velocity is 1 here).
    KeyProfile calibratedAttackKey = softVelocityKey;
    calibratedAttackKey.onsetDelayMs = 0.0f;
    calibratedAttackKey.attackTime = 0.025f;
    Voice calibratedAttackVoice;
    calibratedAttackVoice.prepare(48000.0f);
    calibratedAttackVoice.setMechanicalNoiseGain(0.0f);
    calibratedAttackVoice.setResonanceScale(0.0f);
    NoteOnEvent calibratedAttackNote;
    calibratedAttackNote.midiNote = 60;
    calibratedAttackNote.velocity = 1.0f;
    calibratedAttackVoice.noteOn(calibratedAttackNote, calibratedAttackKey, {});
    std::array<float, 1200> calibratedAttackL{}, calibratedAttackR{};
    calibratedAttackVoice.processBlock(
        calibratedAttackL.data(), calibratedAttackR.data(),
        calibratedAttackL.size());
    assert(std::abs(calibratedAttackVoice.currentEnergy() - 0.9f) < 0.001f);

    // A procedural/default key has no measured 10% acoustic onset threshold.
    // Keep its legacy smooth 0%-start envelope instead of introducing a 10%
    // amplitude step at MIDI Note On.
    KeyProfile measuredStaticAttackKey;
    measuredStaticAttackKey.fundamentalHz = midiNoteToHz(60);
    measuredStaticAttackKey.attackTime = 0.025f;
    measuredStaticAttackKey.hasMeasuredAttackTiming = true;
    measuredStaticAttackKey.hasMeasuredVelocityTake = false;
    Voice measuredStaticAttackVoice;
    measuredStaticAttackVoice.prepare(48000.0f);
    measuredStaticAttackVoice.noteOn(
        calibratedAttackNote, measuredStaticAttackKey, {});
    assert(std::abs(measuredStaticAttackVoice.currentEnergy() - 0.1f) < 1e-6f);

    KeyProfile proceduralAttackKey;
    proceduralAttackKey.fundamentalHz = midiNoteToHz(60);
    proceduralAttackKey.attackTime = 0.025f;
    proceduralAttackKey.hasMeasuredAttackTiming = false;
    proceduralAttackKey.hasMeasuredVelocityTake = false;
    Voice proceduralAttackVoice;
    proceduralAttackVoice.prepare(48000.0f);
    proceduralAttackVoice.noteOn(calibratedAttackNote, proceduralAttackKey, {});
    assert(proceduralAttackVoice.currentEnergy() == 0.0f);
    std::array<float, 1200> proceduralAttackL{}, proceduralAttackR{};
    proceduralAttackVoice.processBlock(
        proceduralAttackL.data(), proceduralAttackR.data(),
        proceduralAttackL.size());
    assert(proceduralAttackVoice.currentEnergy() > 0.85f);
    assert(proceduralAttackVoice.currentEnergy() < 0.95f);

    // The selected Take's onset delay is applied before any sample, envelope,
    // resonator or key-on noise clock advances. Once the delay expires, its
    // output must exactly match the same Take with zero onset delay.
    Voice delayedOnsetVoice;
    delayedOnsetVoice.prepare(48000.0f);
    delayedOnsetVoice.setStereoWidth(0.0f);
    delayedOnsetVoice.setMechanicalNoiseGain(0.0f);
    delayedOnsetVoice.setResonanceScale(0.0f);
    NoteOnEvent delayedOnsetNote;
    delayedOnsetNote.midiNote = 60;
    delayedOnsetNote.velocity = 32.0f / 127.0f;
    delayedOnsetVoice.noteOn(delayedOnsetNote, softVelocityKey, {});

    KeyProfile immediateOnsetKey = softVelocityKey;
    immediateOnsetKey.onsetDelayMs = 0.0f;
    Voice immediateOnsetVoice;
    immediateOnsetVoice.prepare(48000.0f);
    immediateOnsetVoice.setStereoWidth(0.0f);
    immediateOnsetVoice.setMechanicalNoiseGain(0.0f);
    immediateOnsetVoice.setResonanceScale(0.0f);
    immediateOnsetVoice.noteOn(delayedOnsetNote, immediateOnsetKey, {});

    constexpr size_t measuredDelayFrames = 240; // 5 ms at 48 kHz
    std::array<float, measuredDelayFrames> delayedSilenceL{};
    std::array<float, measuredDelayFrames> delayedSilenceR{};
    delayedOnsetVoice.processBlock(
        delayedSilenceL.data(), delayedSilenceR.data(), measuredDelayFrames);
    for (size_t frame = 0; frame < measuredDelayFrames; ++frame) {
        assert(delayedSilenceL[frame] == 0.0f);
        assert(delayedSilenceR[frame] == 0.0f);
    }

    assert(delayedOnsetVoice.currentEnergy() == 0.0f);
    float delayedFirstL = 0.0f, delayedFirstR = 0.0f;
    float immediateFirstL = 0.0f, immediateFirstR = 0.0f;
    delayedOnsetVoice.processBlock(&delayedFirstL, &delayedFirstR, 1);
    immediateOnsetVoice.processBlock(&immediateFirstL, &immediateFirstR, 1);
    assert(std::abs(delayedOnsetVoice.currentEnergy() -
                    0.1f * delayedOnsetNote.velocity) < 0.002f);
    assert(std::abs(delayedFirstL - immediateFirstL) < 1e-7f);
    assert(std::abs(delayedFirstR - immediateFirstR) < 1e-7f);

    std::array<float, 95> delayedSignalL{}, delayedSignalR{};
    std::array<float, 95> immediateSignalL{}, immediateSignalR{};
    delayedOnsetVoice.processBlock(
        delayedSignalL.data(), delayedSignalR.data(), delayedSignalL.size());
    immediateOnsetVoice.processBlock(
        immediateSignalL.data(), immediateSignalR.data(), immediateSignalR.size());
    bool delayedSignalAudible = std::abs(delayedFirstL) > 1e-8f ||
                                std::abs(delayedFirstR) > 1e-8f;
    for (size_t frame = 0; frame < delayedSignalL.size(); ++frame) {
        assert(std::abs(delayedSignalL[frame] - immediateSignalL[frame]) < 1e-7f);
        assert(std::abs(delayedSignalR[frame] - immediateSignalR[frame]) < 1e-7f);
        delayedSignalAudible = delayedSignalAudible ||
            std::abs(delayedSignalL[frame]) > 1e-8f ||
            std::abs(delayedSignalR[frame]) > 1e-8f;
    }
    assert(delayedSignalAudible);

    // A very short MIDI note released before the recorded onset must not
    // emerge later as a phantom delayed note.
    Voice cancelledOnsetVoice;
    cancelledOnsetVoice.prepare(48000.0f);
    cancelledOnsetVoice.setMechanicalNoiseGain(0.0f);
    cancelledOnsetVoice.noteOn(delayedOnsetNote, softVelocityKey, {});
    cancelledOnsetVoice.noteOff();
    assert(!cancelledOnsetVoice.isActive());
    std::array<float, 64> cancelledL{}, cancelledR{};
    cancelledOnsetVoice.processBlock(
        cancelledL.data(), cancelledR.data(), cancelledL.size());
    for (float sample : cancelledL) assert(sample == 0.0f);
    for (float sample : cancelledR) assert(sample == 0.0f);

    // A Note Off on the exact frame boundary where the delay expires must
    // cancel the still-pending trigger too; no delayed hammer transient may
    // appear on the following render call.
    Voice boundaryCancelledVoice;
    boundaryCancelledVoice.prepare(48000.0f);
    boundaryCancelledVoice.setMechanicalNoiseGain(0.0f);
    boundaryCancelledVoice.noteOn(delayedOnsetNote, softVelocityKey, {});
    std::array<float, measuredDelayFrames> boundaryDelayL{};
    std::array<float, measuredDelayFrames> boundaryDelayR{};
    boundaryCancelledVoice.processBlock(
        boundaryDelayL.data(), boundaryDelayR.data(), measuredDelayFrames);
    boundaryCancelledVoice.noteOff();
    assert(!boundaryCancelledVoice.isActive());
    boundaryCancelledVoice.processBlock(
        cancelledL.data(), cancelledR.data(), cancelledL.size());
    for (float sample : cancelledL) assert(sample == 0.0f);
    for (float sample : cancelledR) assert(sample == 0.0f);

    // MIDI notes between sparse recorded anchors transpose the nearest
    // instrument-specific profile rather than falling back to the generic
    // default piano frequency and spectrum.
    const KeyProfile transposedNeighbor = velocityManager.blendedKey(61, 112);
    assert(std::abs(transposedNeighbor.fundamentalHz / midiNoteToHz(61) - 1.0f) <
           1e-4f);
    // Once the two microphone Takes are blended, partials are combined and
    // sorted by the synthesis bank. Validate the preserved spectral components
    // by ratio, not by assuming a particular vector slot remains the third harmonic.
    assert(hasPartialRatio(transposedNeighbor, 3.0f));
    assert(hasPartialRatio(transposedNeighbor, 5.0f));

    // The selected multi-stage envelope must measurably shape a rendered note.
    KeyProfile stronglyDecayingKey = hardVelocityKey;
    stronglyDecayingKey.attackTime = 0.001f;
    stronglyDecayingKey.decay.numStages = 1;
    stronglyDecayingKey.decay.stages[0] = {0.0f, 30.0f};
    stronglyDecayingKey.residual.energy = 0.0f;
    stronglyDecayingKey.keyOffNoiseGain = 0.0f;
    auto decayVoiceStorage = std::make_unique<Voice>();
    auto& decayVoice = *decayVoiceStorage;
    decayVoice.prepare(48000.0f);
    decayVoice.setStereoWidth(0.0f);
    decayVoice.setResonanceScale(0.0f);
    decayVoice.setMechanicalNoiseGain(0.0f);
    NoteOnEvent decayNote;
    decayNote.midiNote = 60;
    decayNote.velocity = 1.0f;
    decayVoice.noteOn(decayNote, stronglyDecayingKey, {});
    std::array<float, 8192> decayLeft{}, decayRight{};
    decayVoice.processBlock(decayLeft.data(), decayRight.data(), decayLeft.size());
    double earlyEnergy = 0.0;
    double lateEnergy = 0.0;
    for (size_t frame = 1000; frame < 2000; ++frame)
        earlyEnergy += static_cast<double>(decayLeft[frame]) * decayLeft[frame];
    for (size_t frame = 7000; frame < 8000; ++frame)
        lateEnergy += static_cast<double>(decayLeft[frame]) * decayLeft[frame];
    const double earlyRms = std::sqrt(earlyEnergy / 1000.0);
    const double lateRms = std::sqrt(lateEnergy / 1000.0);
    assert(earlyRms > 1e-4);
    assert(lateRms < earlyRms * 0.03);

    // Broadband HPSS residual is a measured attack transient. It must decay
    // to silence instead of becoming a continuous synthetic noise floor.
    KeyProfile transientResidualKey;
    transientResidualKey.fundamentalHz = 440.0f;
    transientResidualKey.partials.clear();
    transientResidualKey.decay.numStages = 1;
    transientResidualKey.decay.stages[0] = {0.0f, 0.0f};
    transientResidualKey.residual.energy = 0.25f;
    transientResidualKey.residual.attackMs = 1.0f;
    transientResidualKey.residual.decayRate = 80.0f;
    transientResidualKey.residual.bandEnergy = {
        1.0f, 0.85f, 0.70f, 0.55f,
        0.40f, 0.25f, 0.15f, 0.08f
    };
    auto residualVoiceStorage = std::make_unique<Voice>();
    auto& residualVoice = *residualVoiceStorage;
    residualVoice.prepare(48000.0f);
    residualVoice.setStereoWidth(0.0f);
    residualVoice.setResonanceScale(0.0f);
    residualVoice.setMechanicalNoiseGain(0.0f);
    NoteOnEvent residualNote;
    residualNote.midiNote = 60;
    residualNote.velocity = 1.0f;
    residualVoice.noteOn(residualNote, transientResidualKey, {});

    constexpr size_t kResidualTestFrames = 48000;
    constexpr size_t kResidualBlockFrames = 256;
    std::vector<float> residualLeft(kResidualBlockFrames, 0.0f);
    std::vector<float> residualRight(kResidualBlockFrames, 0.0f);
    double residualEarlyEnergy = 0.0;
    double residualLateEnergy = 0.0;
    for (size_t blockStart = 0; blockStart < kResidualTestFrames;
         blockStart += kResidualBlockFrames) {
        std::fill(residualLeft.begin(), residualLeft.end(), 0.0f);
        std::fill(residualRight.begin(), residualRight.end(), 0.0f);
        const size_t blockSize = std::min(
            kResidualBlockFrames, kResidualTestFrames - blockStart);
        residualVoice.processBlock(
            residualLeft.data(), residualRight.data(), blockSize);
        for (size_t frame = 0; frame < blockSize; ++frame) {
            const size_t absoluteFrame = blockStart + frame;
            const double sample = residualLeft[frame];
            if (absoluteFrame >= 512 && absoluteFrame < 2560)
                residualEarlyEnergy += sample * sample;
            if (absoluteFrame >= 24000 && absoluteFrame < 26048)
                residualLateEnergy += sample * sample;
        }
    }
    const double residualEarlyRms =
        std::sqrt(residualEarlyEnergy / 2048.0);
    const double residualLateRms =
        std::sqrt(residualLateEnergy / 2048.0);
    assert(residualEarlyRms > 1.0e-5);
    assert(residualLateRms < residualEarlyRms * 1.0e-4);

    // A profile with no measured percussive residual must not synthesize one.
    KeyProfile silentResidualKey = transientResidualKey;
    silentResidualKey.residual.energy = 0.0f;
    auto silentResidualVoiceStorage = std::make_unique<Voice>();
    auto& silentResidualVoice = *silentResidualVoiceStorage;
    silentResidualVoice.prepare(48000.0f);
    silentResidualVoice.setStereoWidth(0.0f);
    silentResidualVoice.setResonanceScale(0.0f);
    silentResidualVoice.setMechanicalNoiseGain(0.0f);
    silentResidualVoice.noteOn(residualNote, silentResidualKey, {});
    std::vector<float> silentResidualLeft(1024, 0.0f);
    std::vector<float> silentResidualRight(1024, 0.0f);
    silentResidualVoice.processBlock(
        silentResidualLeft.data(), silentResidualRight.data(),
        silentResidualLeft.size());
    for (const float sample : silentResidualLeft)
        assert(std::abs(sample) < 1.0e-12f);

    // Standalone performance controls must transform the per-note model.
    const KeyProfile baselineKey = p.getKey(60);
    manager.setAttackScale(2.0f);
    manager.setDecayTimeScale(2.0f);
    manager.setReleaseScale(0.5f);
    manager.setInharmonicityScale(1.5f);
    manager.setDetuneCents(7.5f);
    const KeyProfile tunedKey = manager.blendedKey(60);
    assert(std::abs(tunedKey.attackTime - baselineKey.attackTime * 2.0f) < 1e-5f);
    assert(std::abs(tunedKey.releaseTime - baselineKey.releaseTime * 0.5f) < 1e-5f);
    assert(std::abs(tunedKey.inharmonicityB - baselineKey.inharmonicityB * 1.5f) < 1e-6f);
    assert(std::abs(tunedKey.partials.front().decayRate -
                    baselineKey.partials.front().decayRate * 0.5f) < 1e-5f);
    const float partialRatio = baselineKey.partials.front().frequencyRatio;
    const int harmonic = std::max(1, static_cast<int>(std::lround(partialRatio)));
    const float harmonicSquared = static_cast<float>(harmonic * harmonic);
    const float expectedInharmonicFactor = std::sqrt(
        (1.0f + baselineKey.inharmonicityB * 1.5f * harmonicSquared) /
        (1.0f + baselineKey.inharmonicityB * harmonicSquared));
    assert(std::abs(tunedKey.partials.front().frequencyRatio /
                    partialRatio - expectedInharmonicFactor) < 1e-5f);
    assert(std::abs(manager.detuneCents() - 7.5f) < 1e-6f);

    // Equal-power stereo perspective: bass keys are left, treble keys right,
    // and zero width is exactly centred.
    auto lowVoiceStorage = std::make_unique<Voice>();
    auto& lowVoice = *lowVoiceStorage;
    lowVoice.prepare(48000.0f);
    lowVoice.setStereoWidth(1.0f);
    NoteOnEvent lowOn;
    lowOn.midiNote = 21;
    lowOn.velocity = 0.8f;
    lowVoice.noteOn(lowOn, p.getKey(21), p.soundboardModes);
    std::array<float, 256> lowLeft{}, lowRight{};
    lowVoice.processBlock(lowLeft.data(), lowRight.data(), lowLeft.size());
    float lowLeftEnergy = 0.0f, lowRightEnergy = 0.0f;
    for (size_t i = 0; i < lowLeft.size(); ++i) {
        lowLeftEnergy += lowLeft[i] * lowLeft[i];
        lowRightEnergy += lowRight[i] * lowRight[i];
    }
    assert(lowLeftEnergy > lowRightEnergy * 4.0f);

    auto highVoiceStorage = std::make_unique<Voice>();
    auto& highVoice = *highVoiceStorage;
    highVoice.prepare(48000.0f);
    highVoice.setStereoWidth(1.0f);
    NoteOnEvent highOn;
    highOn.midiNote = 108;
    highOn.velocity = 0.8f;
    highVoice.noteOn(highOn, p.getKey(108), p.soundboardModes);
    std::array<float, 256> highLeft{}, highRight{};
    highVoice.processBlock(highLeft.data(), highRight.data(), highLeft.size());
    float highLeftEnergy = 0.0f, highRightEnergy = 0.0f;
    for (size_t i = 0; i < highLeft.size(); ++i) {
        highLeftEnergy += highLeft[i] * highLeft[i];
        highRightEnergy += highRight[i] * highRight[i];
    }
    assert(highRightEnergy > highLeftEnergy * 4.0f);

    // A full algorithmic preset render must not emit near-Nyquist spikes,
    // unstable resonator values, or high-frequency ringing from invalid modes.
    {
        KeyProfile presetKey;
        presetKey.fundamentalHz = 261.6256f;
        presetKey.hasMeasuredAttackTiming = true;
        presetKey.hasMeasuredVelocityTake = true;
        presetKey.attackTime = 0.012f;
        presetKey.releaseTime = 0.35f;
        presetKey.decay.numStages = 2;
        presetKey.decay.stages[0] = {0.012f, 0.8f};
        presetKey.decay.stages[1] = {0.20f, 1.6f};
        presetKey.partials = {
            {1.0f, 0.40f, 0.1f, 1.2f, 0.0f, 1.0f},
            {2.0002f, 0.23f, 0.3f, 1.8f, 0.0f, 0.9f},
            {3.0010f, 0.12f, 0.6f, 2.4f, 0.0f, 0.8f},
            {4.0005f, 0.07f, 0.9f, 3.0f, 0.0f, 0.8f},
            {28.0f, 0.95f, 0.0f, 0.0f, 0.0f, 0.01f}, // invalid ultrasonic spur
            {std::numeric_limits<float>::quiet_NaN(),
             0.8f, 0.0f, 0.1f, 0.0f, 0.0f}
        };
        presetKey.bodyModes = {
            {1600.0f, 0.20f, 18.0f, 2.0f},
            {4100.0f, 0.95f, 110.0f, 0.0f},
            {9000.0f, 0.85f, 40.0f, 0.1f}
        };
        Voice safePresetVoice;
        safePresetVoice.prepare(48000.0f);
        NoteOnEvent presetNote;
        presetNote.midiNote = 60;
        presetNote.velocity = 0.85f;
        safePresetVoice.noteOn(presetNote, presetKey, {});
        std::array<float, 8192> presetLeft{}, presetRight{};
        safePresetVoice.processBlock(
            presetLeft.data(), presetRight.data(), presetLeft.size());
        float peak = 0.0f;
        double totalEnergy = 0.0;
        for (size_t i = 0; i < presetLeft.size(); ++i) {
            assert(std::isfinite(presetLeft[i]));
            assert(std::isfinite(presetRight[i]));
            peak = std::max(peak,
                std::max(std::abs(presetLeft[i]), std::abs(presetRight[i])));
            totalEnergy += static_cast<double>(presetLeft[i]) * presetLeft[i] +
                           static_cast<double>(presetRight[i]) * presetRight[i];
        }
        assert(peak < 0.95f);
        assert(totalEnergy > 1.0e-5);
        // Bound average stereo power rather than raw accumulated energy:
        // the latter changes with render length and rejected this valid,
        // non-clipping four-partial preset solely because it rendered 8192 frames.
        const double meanStereoEnergy =
            totalEnergy / static_cast<double>(presetLeft.size());
        assert(meanStereoEnergy < 0.08);
    }

    // Full 384-slot allocation/voice-start/render stress path. Repeated notes
    // exercise fixed per-voice storage without requiring external sample data.
    manager.setMaxVoices(kMaxPolyphony);
    assert(manager.maxVoices() == kMaxPolyphony);
    NoteOnEvent stressOn;
    stressOn.midiNote = 60;
    stressOn.velocity = 0.65f;
    for (size_t voice = 0; voice < kMaxPolyphony; ++voice)
        manager.noteOn(stressOn);
    assert(manager.activeVoices() == kMaxPolyphony);
    // Exercise maximum polyphony using a shorter slice to keep Debug runs bounded.
    std::array<float, 64> stressLeft{}, stressRight{};
    manager.processBlock(stressLeft.data(), stressRight.data(),
                         stressLeft.size());
    bool stressSignal = false;
    float stressPeak = 0.0f;
    for (size_t frame = 0; frame < stressLeft.size(); ++frame) {
        assert(std::isfinite(stressLeft[frame]));
        assert(std::isfinite(stressRight[frame]));
        stressSignal = stressSignal ||
            std::abs(stressLeft[frame]) > 1e-8f ||
            std::abs(stressRight[frame]) > 1e-8f;
        stressPeak = std::max(stressPeak, std::max(
            std::abs(stressLeft[frame]), std::abs(stressRight[frame])));
    }
    assert(stressSignal);
    // 384 simultaneous voices must be reduced below the linked -1 dBFS
    // ceiling by gain reduction, not saturated by the former soft clipper.
    assert(stressPeak <= 0.8915f);
    manager.allNotesOff();
    assert(manager.activeVoices() == 0);
    reportTestStage("completed: voice manager and 384-voice stress");

    // Host-independent VST engine adapter: variable and oversized host blocks,
    // mono downmix, parameter updates, note dispatch and serialized state.
    reportTestStage("starting: cold VST engine construction");
    auto coldPluginEngineStorage = std::make_unique<PluginProcessor>();
    reportTestStage("completed: cold VST engine construction");
    auto& coldPluginEngine = *coldPluginEngineStorage;
    coldPluginEngine.setParameter(PluginProcessor::kMasterVolume, 0.55f);
    reportTestStage("completed: cold VST parameter update");
    coldPluginEngine.reset(); // Safe before setupProcessing.
    reportTestStage("completed: cold VST reset");
    std::array<float, 33> coldOutput;
    coldOutput.fill(1.0f);
    float* coldOutputs[] = {coldOutput.data()};
    coldPluginEngine.process(coldOutputs, 1, static_cast<int>(coldOutput.size()));
    reportTestStage("completed: cold VST unprepared process");
    for (float sample : coldOutput) assert(sample == 0.0f);
    assert(!coldPluginEngine.isPrepared());

    reportTestStage("starting: VST engine adapter tests");
    auto pluginEngineStorage = std::make_unique<PluginProcessor>();
    auto& pluginEngine = *pluginEngineStorage;
    pluginEngine.prepare(44100.0, 1024);
    assert(pluginEngine.isPrepared());
    pluginEngine.setParameter(PluginProcessor::kMasterVolume, 0.6f);
    pluginEngine.setParameter(PluginProcessor::kBrightness, 0.7f);
    pluginEngine.setParameter(PluginProcessor::kReverb, 0.2f);
    pluginEngine.setParameter(PluginProcessor::kSympathetic, 0.4f);
    pluginEngine.setParameter(PluginProcessor::kAttackScale, 0.6f);
    pluginEngine.setParameter(PluginProcessor::kDecayScale, 0.7f);
    pluginEngine.setParameter(PluginProcessor::kReleaseScale, 0.8f);
    pluginEngine.setParameter(PluginProcessor::kInharmonicity, 0.4f);
    pluginEngine.setParameter(PluginProcessor::kDetune, 0.7f);
    pluginEngine.setParameter(PluginProcessor::kResonance, 0.35f);
    pluginEngine.setParameter(PluginProcessor::kHammerNoise, 0.25f);
    pluginEngine.setParameter(PluginProcessor::kMechanicalNoise, 0.15f);
    pluginEngine.setParameter(PluginProcessor::kStereoWidth, 0.9f);
    assert(std::abs(pluginEngine.getParameter(PluginProcessor::kBrightness) - 0.7f) < 1e-6f);
    assert(std::abs(pluginEngine.getParameter(PluginProcessor::kDetune) - 0.7f) < 1e-6f);
    assert(std::abs(pluginEngine.getParameter(PluginProcessor::kStereoWidth) - 0.9f) < 1e-6f);
    pluginEngine.setParameter(PluginProcessor::kBrightness,
                              std::numeric_limits<float>::quiet_NaN());
    assert(std::abs(pluginEngine.getParameter(PluginProcessor::kBrightness) - 0.7f) < 1e-6f);

    std::array<float, 777> pluginMono{};
    float* pluginMonoOutputs[] = {pluginMono.data()};
    pluginEngine.handleNoteOn(60, 0.82f);
    pluginEngine.process(pluginMonoOutputs, 1, static_cast<int>(pluginMono.size()));
    bool pluginHasSignal = false;
    for (float sample : pluginMono) {
        assert(std::isfinite(sample));
        pluginHasSignal = pluginHasSignal || std::abs(sample) > 1e-8f;
    }
    assert(pluginHasSignal);

    std::vector<uint8_t> pluginState;
    pluginEngine.getState(pluginState);
    assert(pluginState.size() ==
           sizeof(float) * static_cast<size_t>(PluginProcessor::kNumParams));
    auto restoredEngineStorage = std::make_unique<PluginProcessor>();
    auto& restoredEngine = *restoredEngineStorage;
    restoredEngine.setState(pluginState.data(), pluginState.size());
    assert(std::abs(restoredEngine.getParameter(PluginProcessor::kMasterVolume) - 0.6f) < 1e-6f);
    assert(std::abs(restoredEngine.getParameter(PluginProcessor::kAttackScale) - 0.6f) < 1e-6f);
    assert(std::abs(restoredEngine.getParameter(PluginProcessor::kDecayScale) - 0.7f) < 1e-6f);
    assert(std::abs(restoredEngine.getParameter(PluginProcessor::kReleaseScale) - 0.8f) < 1e-6f);
    assert(std::abs(restoredEngine.getParameter(PluginProcessor::kInharmonicity) - 0.4f) < 1e-6f);
    assert(std::abs(restoredEngine.getParameter(PluginProcessor::kMechanicalNoise) - 0.15f) < 1e-6f);
    std::array<float, PluginProcessor::kNumParams> invalidPluginState{};
    invalidPluginState.fill(0.2f);
    invalidPluginState[0] = std::numeric_limits<float>::quiet_NaN();
    restoredEngine.setState(
        reinterpret_cast<const uint8_t*>(invalidPluginState.data()),
        sizeof(invalidPluginState));
    assert(std::abs(restoredEngine.getParameter(PluginProcessor::kMasterVolume) - 0.6f) < 1e-6f);
    std::array<float, 33> restoredSilence;
    restoredSilence.fill(0.5f);
    float* restoredOutputs[] = {restoredSilence.data()};
    restoredEngine.process(restoredOutputs, 1, static_cast<int>(restoredSilence.size()));
    for (float sample : restoredSilence) assert(sample == 0.0f);
    restoredEngine.reset();

    // Sessions serialized by the original four-parameter adapter still load;
    // the expanded DSP controls retain their safe defaults.
    const std::array<float, 4> legacyPluginState{0.25f, 0.65f, 0.1f, 0.2f};
    auto legacyRestoredEngineStorage = std::make_unique<PluginProcessor>();
    auto& legacyRestoredEngine = *legacyRestoredEngineStorage;
    legacyRestoredEngine.setParameter(PluginProcessor::kStereoWidth, 0.1f);
    legacyRestoredEngine.setParameter(PluginProcessor::kAttackScale, 0.9f);
    legacyRestoredEngine.setState(
        reinterpret_cast<const uint8_t*>(legacyPluginState.data()),
        sizeof(legacyPluginState));
    assert(std::abs(legacyRestoredEngine.getParameter(
        PluginProcessor::kMasterVolume) - 0.25f) < 1e-6f);
    assert(std::abs(legacyRestoredEngine.getParameter(
        PluginProcessor::kAttackScale) - 0.04040404f) < 1e-6f);
    assert(std::abs(legacyRestoredEngine.getParameter(
        PluginProcessor::kDetune) - 0.575f) < 1e-6f);
    assert(std::abs(legacyRestoredEngine.getParameter(
        PluginProcessor::kStereoWidth) - 0.75f) < 1e-6f);

    pluginEngine.handleNoteOff(60, 0.4f);
    pluginEngine.reset();

    reportTestStage("completed: all test sections");
    std::cout << "All core, MIDI, voice and plug-in engine smoke tests passed.\n";
    return 0;
}
