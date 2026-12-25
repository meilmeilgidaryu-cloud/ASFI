// Basic smoke tests – can be expanded with a real framework later
// Keep assert() active in every configuration: test fixtures intentionally
// combine setup and validation in assertion expressions.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "Core/Types.hpp"
#include "Core/ParallelRenderer.hpp"
#include "Core/InstrumentProfile.hpp"
#include "DSP/ComplexResonator.hpp"
#include "DSP/DigitalWaveguide.hpp"
#include "MeasurementEngine/InharmonicityEstimator.hpp"
#include "MeasurementEngine/MeasurementEngine.hpp"
#include "MeasurementEngine/ParallelAnalysis.hpp"
#include "MeasurementEngine/WavLoader.hpp"
#include "MeasurementEngine/SfzParser.hpp"
#include "VoiceManager/VoiceManager.hpp"
#include "MIDI/MidiHandler.hpp"
#include "Audio/WasapiDevice.hpp"
#include "VST3/PluginProcessor.hpp"
#include <algorithm>
#include <iostream>
#include <cmath>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <thread>
#include <stdexcept>

int main() {
    using namespace sfs;

    auto reportTestStage = [](const char* stage) {
        std::cerr << "[ASFI test] " << stage << std::endl;
    };
    reportTestStage("begin: profile and audio fixtures");

    // Media Foundation is initialized on the test's main thread and
    // explicitly shut down after decoder fallback checks.
    reportTestStage("before: Media Foundation initialization");
    const bool mediaFoundationAvailable = initializeMediaFoundation();
    reportTestStage(mediaFoundationAvailable
        ? "after: Media Foundation initialized"
        : "after: Media Foundation unavailable");

    // Profile
    // InstrumentProfile owns hundreds of vector-bearing key records. Keep
    // the fixture on the heap so Debug stack instrumentation cannot exhaust
    // the single test runner's main-thread stack when later engines are created.
    reportTestStage("before: default piano profile creation");
    auto profileStorage =
        std::make_unique<InstrumentProfile>(createDefaultPianoProfile());
    reportTestStage("after: default piano profile creation");
    auto& p = *profileStorage;
    assert(p.numKeys == 88);
    assert(p.keys[0].fundamentalHz > 20.0f);
    assert(!p.keys[40].partials.empty());
    reportTestStage("passed: default profile assertions");

    // Profile v2 round-trip retains per-velocity takes, take identity,
    // frequency-band decay, and pitch-bearing release events.
    reportTestStage("before: v2 source profile creation");
    auto profileV2Source = std::make_unique<InstrumentProfile>(
        createDefaultPianoProfile());
    reportTestStage("after: v2 source profile creation");
    profileV2Source->name = "Velocity take round-trip";
    profileV2Source->hasMicProfiles = true;
    profileV2Source->defaultMicBlend = {0.7f, 0.2f, 0.1f, 0.0f};
    profileV2Source->keys[39].attackDelaySeconds = 0.0125f;
    profileV2Source->keys[39].stereoPosition = -0.25f;
    profileV2Source->keys[39].stereoWidth = 0.4f;
    profileV2Source->keys[39].hasStereoMeasurement = true;
    profileV2Source->keys[39].frequencyBandDecayRates[3] = 6.75f;
    profileV2Source->micKeys[1][39] = profileV2Source->keys[39];

    VelocityTakeProfile retainedTake;
    retainedTake.velocityMin = 12;
    retainedTake.velocityMax = 45;
    retainedTake.measuredVelocity = 28;
    retainedTake.hasExplicitVelocityMapping = true;
    retainedTake.hasVelocityHint = false;
    retainedTake.takeIndex = 3;
    retainedTake.roundRobinIndex = 2;
    retainedTake.groupId = 456;
    retainedTake.microphone = MicSlot::Player;
    retainedTake.hasMicrophoneMapping = true;
    retainedTake.sourcePath = "Samples\\Piano C4 RR3.wav";
    retainedTake.parameters = profileV2Source->keys[39];
    profileV2Source->velocityTakes[39].push_back(retainedTake);
    VelocityTakeProfile filenameHintTake = retainedTake;
    filenameHintTake.velocityMin = 58;
    filenameHintTake.velocityMax = 72;
    filenameHintTake.measuredVelocity = 64;
    filenameHintTake.hasExplicitVelocityMapping = false;
    filenameHintTake.hasVelocityHint = true;
    filenameHintTake.takeIndex = 4;
    filenameHintTake.sourcePath = "Samples\\Piano C4 vel64 take4.wav";
    profileV2Source->velocityTakes[39].push_back(filenameHintTake);
    VelocityTakeProfile unknownVelocityTake = retainedTake;
    unknownVelocityTake.velocityMin = 1;
    unknownVelocityTake.velocityMax = 127;
    unknownVelocityTake.measuredVelocity = 0;
    unknownVelocityTake.hasExplicitVelocityMapping = false;
    unknownVelocityTake.hasVelocityHint = false;
    unknownVelocityTake.takeIndex = 5;
    unknownVelocityTake.sourcePath = "Samples\\Piano C4 unknown-velocity.wav";
    profileV2Source->velocityTakes[39].push_back(unknownVelocityTake);

    SampleEventProfile releaseEvent;
    releaseEvent.eventType = SampleEventType::NoteRelease;
    releaseEvent.midiNote = 60;
    releaseEvent.velocityMin = 1;
    releaseEvent.velocityMax = 127;
    releaseEvent.measuredVelocity = 0;
    releaseEvent.takeIndex = 1;
    releaseEvent.groupId = 789;
    releaseEvent.microphone = MicSlot::Room;
    releaseEvent.hasMicrophoneMapping = true;
    releaseEvent.hasExplicitVelocityMapping = false;
    releaseEvent.hasVelocityHint = false;
    releaseEvent.sourcePath = "Samples\\Release C4.wav";
    releaseEvent.audioFeatures.energy = 0.125f;
    releaseEvent.hasTonalFeatures = true;
    releaseEvent.tonalFeatures = profileV2Source->keys[39];
    profileV2Source->eventProfiles.push_back(releaseEvent);
    reportTestStage("after: v2 take and event fixture population");

    const auto profileV2Path =
        std::filesystem::temp_directory_path() / "ASFI-profile-v2-roundtrip.sfsp";
    reportTestStage("before: v2 profile save");
    assert(saveInstrumentProfile(*profileV2Source, profileV2Path.string()));
    reportTestStage("after: v2 profile save");
    auto profileV2Loaded = std::make_unique<InstrumentProfile>();
    reportTestStage("before: v2 profile load");
    assert(loadInstrumentProfile(*profileV2Loaded, profileV2Path.string()));
    reportTestStage("after: v2 profile load");
    assert(profileV2Loaded->name == profileV2Source->name);
    assert(std::abs(profileV2Loaded->keys[39].attackDelaySeconds - 0.0125f) < 1.0e-6f);
    assert(std::abs(profileV2Loaded->keys[39].frequencyBandDecayRates[3] - 6.75f) < 1.0e-6f);
    assert(profileV2Loaded->keys[39].hasStereoMeasurement);
    assert(profileV2Loaded->hasMicProfiles);
    assert(profileV2Loaded->velocityTakes[39].size() == 3);
    const auto loadedTakeIt = std::find_if(
        profileV2Loaded->velocityTakes[39].begin(),
        profileV2Loaded->velocityTakes[39].end(),
        [&](const VelocityTakeProfile& take) {
            return take.sourcePath == retainedTake.sourcePath;
        });
    assert(loadedTakeIt != profileV2Loaded->velocityTakes[39].end());
    const auto& loadedTake = *loadedTakeIt;
    assert(loadedTake.velocityMin == 12 && loadedTake.velocityMax == 45);
    assert(loadedTake.measuredVelocity == 28 && loadedTake.takeIndex == 3);
    assert(loadedTake.roundRobinIndex == 2 && loadedTake.groupId == 456);
    assert(loadedTake.microphone == MicSlot::Player);
    assert(loadedTake.hasMicrophoneMapping);
    assert(loadedTake.sourcePath == retainedTake.sourcePath);
    assert(loadedTake.hasExplicitVelocityMapping && !loadedTake.hasVelocityHint);
    const auto loadedHintIt = std::find_if(
        profileV2Loaded->velocityTakes[39].begin(),
        profileV2Loaded->velocityTakes[39].end(),
        [&](const VelocityTakeProfile& take) {
            return take.sourcePath == filenameHintTake.sourcePath;
        });
    assert(loadedHintIt != profileV2Loaded->velocityTakes[39].end());
    const auto& loadedHintTake = *loadedHintIt;
    assert(!loadedHintTake.hasExplicitVelocityMapping && loadedHintTake.hasVelocityHint);
    assert(loadedHintTake.measuredVelocity == 64);
    assert(loadedHintTake.sourcePath == filenameHintTake.sourcePath);
    const auto loadedUnknownIt = std::find_if(
        profileV2Loaded->velocityTakes[39].begin(),
        profileV2Loaded->velocityTakes[39].end(),
        [&](const VelocityTakeProfile& take) {
            return take.sourcePath == unknownVelocityTake.sourcePath;
        });
    assert(loadedUnknownIt != profileV2Loaded->velocityTakes[39].end());
    assert(loadedUnknownIt->measuredVelocity == 0);
    assert(!loadedUnknownIt->hasExplicitVelocityMapping &&
           !loadedUnknownIt->hasVelocityHint);
    assert(loadedUnknownIt->velocityMin == 1 &&
           loadedUnknownIt->velocityMax == 127);
    assert(profileV2Loaded->eventProfiles.size() == 1);
    assert(profileV2Loaded->eventProfiles.front().eventType ==
           SampleEventType::NoteRelease);
    assert(profileV2Loaded->eventProfiles.front().microphone == MicSlot::Room);
    assert(profileV2Loaded->eventProfiles.front().hasMicrophoneMapping);
    assert(profileV2Loaded->eventProfiles.front().hasTonalFeatures);
    assert(std::abs(profileV2Loaded->eventProfiles.front().audioFeatures.energy -
                    0.125f) < 1.0e-6f);
    std::filesystem::remove(profileV2Path);
    reportTestStage("passed: v2 profile round-trip assertions");

    // The v2 loader must continue to read the original v1 on-disk layout.
    reportTestStage("before: v1 compatibility fixture path");
    const auto profileV1Path =
        std::filesystem::temp_directory_path() / "ASFI-profile-v1-compat.sfsp";
    reportTestStage("after: v1 compatibility fixture path");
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

        reportTestStage("before: v1 legacy key copy");
        const KeyProfile legacyKey = p.keys[39];
        reportTestStage("after: v1 legacy key copy");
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
        reportTestStage("after: v1 compatibility fixture write");
    }
    reportTestStage("before: v1 profile heap allocation");
    auto profileV1Loaded = std::make_unique<InstrumentProfile>();
    reportTestStage("after: v1 profile heap allocation");
    reportTestStage("before: v1 profile load");
    assert(loadInstrumentProfile(*profileV1Loaded, profileV1Path.string()));
    reportTestStage("after: v1 profile load");
    assert(profileV1Loaded->name == "Legacy v1 profile");
    assert(profileV1Loaded->formatVersion == "1.1");
    assert(profileV1Loaded->numKeys == 1);
    assert(profileV1Loaded->lowestMidiNote == 60);
    assert(std::abs(profileV1Loaded->sampleRateUsed - 44100.0f) < 1.0e-6f);
    assert(std::abs(profileV1Loaded->keys[0].fundamentalHz -
                    p.keys[39].fundamentalHz) < 1.0e-6f);
    assert(!profileV1Loaded->hasMicProfiles);
    assert(profileV1Loaded->velocityTakes[0].empty());
    assert(profileV1Loaded->eventProfiles.empty());
    reportTestStage("passed: v1 compatibility assertions");
    std::filesystem::remove(profileV1Path);

    // A synthetic piano note with a non-harmonic low resonance verifies that
    // resonance extraction does not simply relabel integer string partials.
    {
        constexpr float sampleRate = 44100.0f;
        constexpr float durationSeconds = 2.0f;
        constexpr float silenceSeconds = 0.15f;
        const size_t sampleCount =
            static_cast<size_t>(sampleRate * durationSeconds);
        reportTestStage("before: synthetic resonance fixture allocation");
        std::vector<float> resonanceFixture(sampleCount, 0.0f);
        reportTestStage("after: synthetic resonance fixture allocation");
        for (size_t i = static_cast<size_t>(sampleRate * silenceSeconds);
             i < sampleCount; ++i) {
            const float time = static_cast<float>(i) / sampleRate -
                               silenceSeconds;
            const float stringTone = 0.65f * std::sin(
                2.0f * 3.14159265358979323846f * 440.0f * time) *
                std::exp(-1.2f * time);
            const float bodyResonance = 0.20f * std::sin(
                2.0f * 3.14159265358979323846f * 172.0f * time) *
                std::exp(-2.0f * time);
            resonanceFixture[i] = stringTone + bodyResonance;
        }
        reportTestStage("before: synthetic resonance analysis");
        const auto analysis = AnalysisPipeline::analyze(
            resonanceFixture.data(), resonanceFixture.size(), sampleRate, 440.0f);
        reportTestStage("after: synthetic resonance analysis");
        std::cerr << "[ASFI test] resonance result: confidence="
                  << analysis.confidence << " onsetDelay="
                  << analysis.onsetDelaySeconds << " modes="
                  << analysis.resonanceModes.size() << std::endl;
        for (const auto& mode : analysis.resonanceModes) {
            std::cerr << "[ASFI test] mode: frequency=" << mode.frequency
                      << " q=" << mode.q << " decay=" << mode.decay
                      << " gain=" << mode.gain << std::endl;
        }
        assert(analysis.confidence > 0.05f);
        reportTestStage("passed: synthetic confidence assertion");
        assert(analysis.onsetDelaySeconds > 0.10f);
        assert(analysis.onsetDelaySeconds < 0.20f);
        reportTestStage("passed: synthetic onset-delay assertions");
        const bool foundBodyMode = std::any_of(
            analysis.resonanceModes.begin(), analysis.resonanceModes.end(),
            [](const ModalResonatorParams& mode) {
                return std::abs(mode.frequency - 172.0f) < 12.0f &&
                       mode.q >= 2.0f && mode.decay > 0.0f;
            });
        assert(foundBodyMode);
        reportTestStage("passed: synthetic resonance assertions");
    }
    reportTestStage("begin: WAV loader fixtures");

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
    reportTestStage("WAV fixtures: directory ready");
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
    reportTestStage("WAV fixtures: stereo WAV written");
    const WavData stereoWav = WavLoader::load(wavPath.string());
    reportTestStage("WAV fixtures: stereo WAV decoded");
    assert(stereoWav.valid);
    assert(stereoWav.sampleRate == 44100);
    assert(stereoWav.numChannels == 2);
    assert(stereoWav.numFrames == 2);
    assert(stereoWav.samples.size() == 2);
    assert(std::abs(stereoWav.samples[0]) < 1e-7f);
    assert(std::abs(stereoWav.samples[1] + 1.0f / 65536.0f) < 1e-7f);
    assert(stereoWav.hasStereoChannels);
    assert(stereoWav.stereoLeftEnergy > 0.0);
    assert(stereoWav.stereoRightEnergy > 0.0);
    assert(stereoWav.stereoMidEnergy < 1.0e-8);
    assert(stereoWav.stereoSideEnergy > 1.0);
    KeyProfile stereoFeatures;
    stereoWav.applyStereoFeatures(stereoFeatures);
    assert(stereoFeatures.hasStereoMeasurement);
    // 16-bit PCM positive full scale is 32767 while negative full scale is 32768.
    assert(std::abs(stereoFeatures.stereoPosition) < 5e-5f);
    assert(stereoFeatures.stereoWidth > 0.99f);
    const auto discoveredWavs = WavLoader::findWavFiles(wavTestDir.string());
    assert(discoveredWavs.size() == 1);
    reportTestStage("WAV fixtures: stereo assertions and file scan passed");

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
    reportTestStage("WAV fixtures: AIFF fixture written");
    const WavData aiffAudio = WavLoader::load(aiffPath.string());
    reportTestStage("WAV fixtures: AIFF decoded");
    assert(aiffAudio.valid);
    assert(aiffAudio.sampleRate == 44100);
    assert(aiffAudio.numChannels == 1);
    assert(!aiffAudio.hasStereoChannels);
    assert(aiffAudio.stereoLeftEnergy == 0.0 &&
           aiffAudio.stereoRightEnergy == 0.0);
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
    reportTestStage("WAV fixtures: AIFC fixture written");
    const WavData aifcAudio = WavLoader::load(aifcPath.string());
    reportTestStage("WAV fixtures: AIFC decoded");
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
    reportTestStage("WAV fixtures: FLAC fixture written");
    if (mediaFoundationAvailable) {
        const auto invalidCompressedPath =
            wavTestDir / "invalid-media-source.unsupported";
        {
            std::ofstream out(invalidCompressedPath, std::ios::binary);
            out.write("not an audio stream", 19);
            assert(out.good());
        }
        reportTestStage("WAV fixtures: invalid compressed fixture written");
        const WavData invalidCompressed =
            WavLoader::load(invalidCompressedPath.string());
        reportTestStage("WAV fixtures: invalid compressed fixture decoded");
        assert(!invalidCompressed.valid);
        assert(!invalidCompressed.error.empty());
    }

    reportTestStage("WAV fixtures: begin FLAC decode");
    const WavData flacAudio = WavLoader::load(flacPath.string());
    reportTestStage("WAV fixtures: FLAC decoded");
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
    reportTestStage("WAV fixtures: truncated WAV fixture written");
    const WavData truncatedWav = WavLoader::load(truncatedPath.string());
    reportTestStage("WAV fixtures: truncated WAV decoded");
    assert(!truncatedWav.valid);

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
    reportTestStage("WAV fixtures: extensible WAV fixture written");
    const WavData extensibleWav = WavLoader::load(extensiblePath.string());
    reportTestStage("WAV fixtures: extensible WAV decoded");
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
    reportTestStage("WAV fixtures: RF64 fixture written");
    const WavData rf64Audio = WavLoader::load(rf64Path.string());
    reportTestStage("WAV fixtures: RF64 decoded");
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
    reportTestStage("WAV fixtures: RIFX fixture written");
    const WavData rifxAudio = WavLoader::load(rifxPath.string());
    reportTestStage("WAV fixtures: RIFX decoded");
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
    reportTestStage("WAV fixtures: RIFX float fixture written");
    const WavData rifxFloatAudio = WavLoader::load(rifxFloatPath.string());
    reportTestStage("WAV fixtures: RIFX float decoded");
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
    reportTestStage("WAV fixtures: surround fixture written");
    const WavData surroundAudio = WavLoader::load(surroundPath.string());
    reportTestStage("WAV fixtures: surround decoded");
    assert(surroundAudio.valid);
    assert(surroundAudio.numChannels == 6);
    assert(surroundAudio.numFrames == 1);
    assert(std::abs(surroundAudio.samples[0]) < 1e-7f);

    // The discovered fixtures include WAV, RF64, RIFX, AIFF, AIFC, FLAC,
    // WAVE_FORMAT_EXTENSIBLE, and a deliberately truncated WAV.
    const auto discoveredAudio = WavLoader::findAudioFiles(wavTestDir.string());
    assert(discoveredAudio.size() == 10);
    reportTestStage("WAV fixtures: all audio formats and recursive scan passed");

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
               "lovel=20\n"
               "hivel=120\n"
               "<region>\n"
               "sample=samples/bad.wav\n"
               "key=not-a-number\n";
    }
    const auto parsedRegions = SfzParser::parse(sfzPath.string(), sfzDir.string());
    assert(parsedRegions.size() == 1);
    assert(parsedRegions[0].midiNote == 60);
    assert(std::abs(parsedRegions[0].velocityMin - 20.0f / 127.0f) < 1e-6f);
    assert(std::filesystem::path(parsedRegions[0].path) ==
           sfzDir / "samples" / "C4 close.wav");

    // Real-world SFZ libraries commonly put several opcodes and even several
    // section tags on one line. Control/global/group opcodes are inherited by
    // regions, quoted sample paths may contain spaces, and note ranges map to
    // their midpoint when no explicit pitch center is supplied.
    const auto layeredSfzPath = sfzDir / "layered-piano.sfz";
    {
        std::ofstream out(layeredSfzPath);
        assert(out.good());
        out << "<control> default_path=\"alternate samples\"\n"
               "<global> lovel=12 hivel=96\n"
               "<group> group=17 seq_length=3\n"
               "<region> sample=\"Grand Piano/Sample C4.wav\" key=60 seq_position=2\n"
               "<region> sample=\"Grand Piano/Range D4.wav\" lokey=61 hikey=64 seq_position=3\n"
               "<group> group=18 lovel=30 hivel=80 "
               "<region> sample=E4.wav pitch_keycenter=65 trigger=release // trailing comment\n"
               "<region> sample=fx/damper.wav label=\"Damper Action\"\n";
    }
    const auto filenameHintDir = sfzDir / "alternate samples" / "Grand Piano";
    std::filesystem::create_directories(filenameHintDir);
    const auto filenameHintWav = filenameHintDir / "Sample C4 vel64 close.wav";
    std::filesystem::copy_file(
        wavPath, filenameHintWav,
        std::filesystem::copy_options::overwrite_existing);
    {
        std::ofstream out(layeredSfzPath, std::ios::app);
        assert(out.good());
        out << "<group> group=19\n"
               "<region> sample=\"Grand Piano/Sample C4 vel64 close.wav\" key=60\n"
               "<region> sample=\"Grand Piano/Sample C4 vel64 close.wav\" key=61\n";
    }
    const auto layeredRegions =
        SfzParser::parse(layeredSfzPath.string(), sfzDir.string());
    assert(layeredRegions.size() == 6);
    assert(layeredRegions[0].midiNote == 60);
    assert(layeredRegions[0].groupId == 17);
    assert(layeredRegions[0].roundRobin == 2);
    assert(std::abs(layeredRegions[0].velocityMin - 12.0f / 127.0f) < 1e-6f);
    assert(std::abs(layeredRegions[0].velocityMax - 96.0f / 127.0f) < 1e-6f);
    assert(std::filesystem::path(layeredRegions[0].path) ==
           sfzDir / "alternate samples" / "Grand Piano" / "Sample C4.wav");
    assert(layeredRegions[1].midiNote == 62);
    assert(layeredRegions[1].groupId == 17);
    assert(layeredRegions[1].roundRobin == 3);
    assert(layeredRegions[2].midiNote == 65);
    assert(layeredRegions[2].groupId == 18);
    assert(layeredRegions[2].articulation == KontaktArticulation::Release);
    assert(std::abs(layeredRegions[2].velocityMin - 30.0f / 127.0f) < 1e-6f);
    assert(std::abs(layeredRegions[2].velocityMax - 80.0f / 127.0f) < 1e-6f);
    assert(layeredRegions[3].midiNote == -1);
    assert(layeredRegions[3].articulation == KontaktArticulation::Noise);
    assert(layeredRegions[3].rawName.find("Damper Action") != std::string::npos);

    // SFZ bounds take precedence, while filename tags fill missing velocity
    // and microphone metadata without being mislabeled as exact mappings.
    auto mergedRegions = layeredRegions;
    const auto filenameReferences =
        KontaktMapper::scanLibrary(wavTestDir.string());
    KontaktMapper::mergeFilenameMetadata(mergedRegions, filenameReferences);
    assert(mergedRegions[4].hasVelocityMapping);
    assert(!mergedRegions[4].hasExplicitVelocityMapping);
    assert(mergedRegions[4].mic == KontaktMicPosition::Close);
    assert(mergedRegions[4].midiNote == 60);
    assert(std::abs(0.5f * (mergedRegions[4].velocityMin +
                            mergedRegions[4].velocityMax) -
                    64.0f / 127.0f) < 1.0e-4f);
    assert(mergedRegions[0].hasExplicitVelocityMapping);
    // The region inherits lovel=12 from the SFZ <global> section; filename
    // metadata must not replace an explicit SFZ velocity mapping.
    assert(std::abs(mergedRegions[0].velocityMin - 12.0f / 127.0f) < 1.0e-6f);
    assert(mergedRegions[5].midiNote == 61);
    assert(mergedRegions[5].hasVelocityMapping);
    assert(!mergedRegions[5].hasExplicitVelocityMapping);
    assert(mergedRegions[5].mic == KontaktMicPosition::Close);
    const auto discoveredSfz = SfzParser::findSfzFiles(wavTestDir.string());
    assert(discoveredSfz.size() == 2);
    std::filesystem::remove_all(wavTestDir);
    shutdownMediaFoundation();
    reportTestStage("completed: expanded audio formats, Media Foundation fallback and SFZ fixtures");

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

    MeasurementEngine emptyLibraryEngine;
    emptyLibraryEngine.setProgressCallback(
        [](float, const std::string& status, int) {
            std::cerr << "[ASFI empty-library progress] " << status << std::endl;
        });
    bool emptyLibraryRejected = false;
    reportTestStage("empty-library: starting no-sample scan");
    try {
        (void)emptyLibraryEngine.measureLibrary(emptyLibraryDir.string());
    } catch (const std::runtime_error&) {
        emptyLibraryRejected = true;
    }
    assert(emptyLibraryRejected);
    reportTestStage("empty-library: first scan rejected");

    // Progress notification failures during the initial scan are advisory and
    // must not replace the real empty-library diagnostic.
    MeasurementEngine throwingScanProgressEngine;
    throwingScanProgressEngine.setProgressCallback(
        [](float, const std::string&, int) {
            throw std::runtime_error("simulated scan UI notification failure");
        });
    bool emptyLibraryStillRejected = false;
    try {
        (void)throwingScanProgressEngine.measureLibrary(emptyLibraryDir.string());
    } catch (const std::runtime_error& error) {
        emptyLibraryStillRejected =
            std::string(error.what()).find("No usable WAV samples") != std::string::npos;
    }
    assert(emptyLibraryStillRejected);
    reportTestStage("empty-library: throwing progress callback rejected");

    MeasurementEngine cancelledLibraryEngine;
    cancelledLibraryEngine.requestCancel();
    bool cancelledBeforeScan = false;
    try {
        (void)cancelledLibraryEngine.measureLibrary(emptyLibraryDir.string());
    } catch (const std::runtime_error&) {
        cancelledBeforeScan = true;
    }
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
        [&](float, const std::string&) {
            progressCallbackCalled = true;
            progressOnCallerThread =
                progressOnCallerThread &&
                std::this_thread::get_id() == progressCaller;
        });
    assert(rejectedJobs.size() == progressJobs.size());
    assert(progressCallbackCalled);
    assert(progressOnCallerThread);
    reportTestStage("completed: scan and caller-thread progress");
    for (const auto& job : rejectedJobs)
        assert(!job.ok);

    // A progress callback is advisory: if client/UI notification throws,
    // analysis must still finish, join every worker, and return its results.
    ThreadPool throwingProgressPool(2);
    bool throwingProgressCallbackCalled = false;
    const auto resultsAfterProgressFailure = runParallelAnalysis(
        progressJobs, throwingProgressPool, nullptr,
        [&](float, const std::string&) {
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
    for (size_t frame = 0; frame < stressLeft.size(); ++frame) {
        assert(std::isfinite(stressLeft[frame]));
        assert(std::isfinite(stressRight[frame]));
        stressSignal = stressSignal ||
            std::abs(stressLeft[frame]) > 1e-8f ||
            std::abs(stressRight[frame]) > 1e-8f;
    }
    assert(stressSignal);
    manager.allNotesOff();
    assert(manager.activeVoices() == 0);
    reportTestStage("completed: voice manager and 384-voice stress");

    // Host-independent VST engine adapter: variable and oversized host blocks,
    // mono downmix, parameter updates, note dispatch and serialized state.
    auto coldPluginEngineStorage = std::make_unique<PluginProcessor>();
    auto& coldPluginEngine = *coldPluginEngineStorage;
    coldPluginEngine.setParameter(PluginProcessor::kMasterVolume, 0.55f);
    coldPluginEngine.reset(); // Safe before setupProcessing.
    std::array<float, 33> coldOutput;
    coldOutput.fill(1.0f);
    float* coldOutputs[] = {coldOutput.data()};
    coldPluginEngine.process(coldOutputs, 1, static_cast<int>(coldOutput.size()));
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
