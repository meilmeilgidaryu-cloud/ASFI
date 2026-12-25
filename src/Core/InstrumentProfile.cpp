#include "InstrumentProfile.hpp"
#include "Math.hpp"

#include <algorithm>
#include <fstream>
#include <random>
#include <limits>
#include <type_traits>

namespace sfs {
namespace {

constexpr uint32_t kProfileMagic = 0x53465350; // "SFSP"
constexpr uint32_t kProfileFormatVersion = 2;
constexpr uint32_t kExtensionMagic = 0x32585445; // "ETX2"
constexpr uint32_t kMaxSerializedStringBytes = 1024 * 1024;
constexpr uint32_t kMaxTakesPerKey = 16384;
constexpr uint32_t kMaxEventProfiles = 100000;

template <typename T>
bool writePod(std::ostream& out, const T& value) {
    static_assert(std::is_trivially_copyable_v<T>);
    out.write(reinterpret_cast<const char*>(&value), sizeof(T));
    return out.good();
}

template <typename T>
bool readPod(std::istream& in, T& value) {
    static_assert(std::is_trivially_copyable_v<T>);
    in.read(reinterpret_cast<char*>(&value), sizeof(T));
    return in.good();
}

bool writeString(std::ostream& out, const std::string& value) {
    if (value.size() > kMaxSerializedStringBytes)
        return false;
    const uint32_t length = static_cast<uint32_t>(value.size());
    if (!writePod(out, length))
        return false;
    if (length != 0)
        out.write(value.data(), static_cast<std::streamsize>(length));
    return out.good();
}

bool readString(std::istream& in, std::string& value) {
    uint32_t length = 0;
    if (!readPod(in, length) || length > kMaxSerializedStringBytes)
        return false;
    value.resize(length);
    if (length != 0)
        in.read(value.data(), static_cast<std::streamsize>(length));
    return in.good();
}

bool writeNoise(std::ostream& out, const NoiseStatistics& noise) {
    if (!writePod(out, noise.energy) ||
        !writePod(out, noise.spectralTilt) ||
        !writePod(out, noise.roughness) ||
        !writePod(out, noise.attackMs) ||
        !writePod(out, noise.decayRate))
        return false;
    for (float value : noise.bandEnergy)
        if (!writePod(out, value))
            return false;
    return true;
}

bool readNoise(std::istream& in, NoiseStatistics& noise) {
    if (!readPod(in, noise.energy) ||
        !readPod(in, noise.spectralTilt) ||
        !readPod(in, noise.roughness) ||
        !readPod(in, noise.attackMs) ||
        !readPod(in, noise.decayRate))
        return false;
    for (float& value : noise.bandEnergy)
        if (!readPod(in, value))
            return false;
    return true;
}

bool writeDecay(std::ostream& out, const MultiStageDecay& decay) {
    if (!writePod(out, decay.numStages))
        return false;
    for (const auto& stage : decay.stages)
        if (!writePod(out, stage.timeSeconds) || !writePod(out, stage.rate))
            return false;
    return true;
}

bool readDecay(std::istream& in, MultiStageDecay& decay) {
    if (!readPod(in, decay.numStages) ||
        decay.numStages < 0 ||
        decay.numStages > static_cast<int>(decay.stages.size()))
        return false;
    for (auto& stage : decay.stages)
        if (!readPod(in, stage.timeSeconds) || !readPod(in, stage.rate))
            return false;
    return true;
}

bool writeKeyProfile(std::ostream& out, const KeyProfile& key) {
    if (!writePod(out, key.fundamentalHz) ||
        !writePod(out, key.inharmonicityB) ||
        !writePod(out, key.numStrings))
        return false;
    for (float value : key.stringDetuneCents)
        if (!writePod(out, value))
            return false;

    const uint32_t partialCount = static_cast<uint32_t>(
        std::min(key.partials.size(), kMaxPartialsPerVoice));
    if (!writePod(out, partialCount))
        return false;
    for (uint32_t i = 0; i < partialCount; ++i) {
        const auto& partial = key.partials[i];
        if (!writePod(out, partial.frequencyRatio) ||
            !writePod(out, partial.amplitude) ||
            !writePod(out, partial.phase) ||
            !writePod(out, partial.decayRate) ||
            !writePod(out, partial.bandwidth) ||
            !writePod(out, partial.confidence))
            return false;
    }

    if (!writeDecay(out, key.decay) || !writeNoise(out, key.residual) ||
        !writePod(out, key.hammer.hardness) ||
        !writePod(out, key.hammer.mass) ||
        !writePod(out, key.hammer.contactTime) ||
        !writePod(out, key.hammer.velocityCurve) ||
        !writePod(out, key.hammer.hysteresis))
        return false;

    const uint32_t modeCount = static_cast<uint32_t>(
        std::min(key.bodyModes.size(), kMaxModes));
    if (!writePod(out, modeCount))
        return false;
    for (uint32_t i = 0; i < modeCount; ++i) {
        const auto& mode = key.bodyModes[i];
        if (!writePod(out, mode.frequency) ||
            !writePod(out, mode.gain) ||
            !writePod(out, mode.q) ||
            !writePod(out, mode.decay))
            return false;
    }

    if (!writePod(out, key.attackTime) ||
        !writePod(out, key.attackDelaySeconds) ||
        !writePod(out, key.stereoPosition) ||
        !writePod(out, key.stereoWidth) ||
        !writePod(out, key.hasStereoMeasurement))
        return false;
    for (float rate : key.frequencyBandDecayRates)
        if (!writePod(out, rate))
            return false;
    return writePod(out, key.releaseTime) &&
        writePod(out, key.keyOffNoiseGain) &&
        writePod(out, key.confidence);
}

bool readKeyProfile(std::istream& in, KeyProfile& key) {
    if (!readPod(in, key.fundamentalHz) ||
        !readPod(in, key.inharmonicityB) ||
        !readPod(in, key.numStrings))
        return false;
    for (float& value : key.stringDetuneCents)
        if (!readPod(in, value))
            return false;

    uint32_t partialCount = 0;
    if (!readPod(in, partialCount) || partialCount > kMaxPartialsPerVoice)
        return false;
    key.partials.resize(partialCount);
    for (auto& partial : key.partials) {
        if (!readPod(in, partial.frequencyRatio) ||
            !readPod(in, partial.amplitude) ||
            !readPod(in, partial.phase) ||
            !readPod(in, partial.decayRate) ||
            !readPod(in, partial.bandwidth) ||
            !readPod(in, partial.confidence))
            return false;
    }

    if (!readDecay(in, key.decay) || !readNoise(in, key.residual) ||
        !readPod(in, key.hammer.hardness) ||
        !readPod(in, key.hammer.mass) ||
        !readPod(in, key.hammer.contactTime) ||
        !readPod(in, key.hammer.velocityCurve) ||
        !readPod(in, key.hammer.hysteresis))
        return false;

    uint32_t modeCount = 0;
    if (!readPod(in, modeCount) || modeCount > kMaxModes)
        return false;
    key.bodyModes.resize(modeCount);
    for (auto& mode : key.bodyModes) {
        if (!readPod(in, mode.frequency) ||
            !readPod(in, mode.gain) ||
            !readPod(in, mode.q) ||
            !readPod(in, mode.decay))
            return false;
    }

    if (!readPod(in, key.attackTime) ||
        !readPod(in, key.attackDelaySeconds) ||
        !readPod(in, key.stereoPosition) ||
        !readPod(in, key.stereoWidth) ||
        !readPod(in, key.hasStereoMeasurement))
        return false;
    for (float& rate : key.frequencyBandDecayRates)
        if (!readPod(in, rate))
            return false;
    return readPod(in, key.releaseTime) &&
        readPod(in, key.keyOffNoiseGain) &&
        readPod(in, key.confidence);
}

// Preserve the exact version-1 key payload for backwards compatibility.
bool writeLegacyKey(std::ostream& out, const KeyProfile& key) {
    out.write(reinterpret_cast<const char*>(&key.fundamentalHz), sizeof(float));
    out.write(reinterpret_cast<const char*>(&key.inharmonicityB), sizeof(float));
    out.write(reinterpret_cast<const char*>(&key.numStrings), sizeof(int));
    out.write(reinterpret_cast<const char*>(key.stringDetuneCents.data()),
              sizeof(float) * 3);
    const uint32_t partialCount = static_cast<uint32_t>(
        std::min(key.partials.size(), size_t(kMaxPartialsPerVoice)));
    out.write(reinterpret_cast<const char*>(&partialCount), sizeof(partialCount));
    for (uint32_t i = 0; i < partialCount; ++i)
        out.write(reinterpret_cast<const char*>(&key.partials[i]), sizeof(Partial));
    out.write(reinterpret_cast<const char*>(&key.decay), sizeof(MultiStageDecay));
    out.write(reinterpret_cast<const char*>(&key.residual), sizeof(NoiseStatistics));
    out.write(reinterpret_cast<const char*>(&key.hammer), sizeof(HammerModel));
    out.write(reinterpret_cast<const char*>(&key.attackTime), sizeof(float));
    out.write(reinterpret_cast<const char*>(&key.releaseTime), sizeof(float));
    out.write(reinterpret_cast<const char*>(&key.keyOffNoiseGain), sizeof(float));
    out.write(reinterpret_cast<const char*>(&key.confidence), sizeof(float));
    return out.good();
}

bool readLegacyKey(std::istream& in, KeyProfile& key) {
    in.read(reinterpret_cast<char*>(&key.fundamentalHz), sizeof(float));
    in.read(reinterpret_cast<char*>(&key.inharmonicityB), sizeof(float));
    in.read(reinterpret_cast<char*>(&key.numStrings), sizeof(int));
    in.read(reinterpret_cast<char*>(key.stringDetuneCents.data()), sizeof(float) * 3);
    uint32_t partialCount = 0;
    in.read(reinterpret_cast<char*>(&partialCount), sizeof(partialCount));
    if (!in.good() || partialCount > kMaxPartialsPerVoice)
        return false;
    key.partials.resize(partialCount);
    for (uint32_t i = 0; i < partialCount; ++i)
        in.read(reinterpret_cast<char*>(&key.partials[i]), sizeof(Partial));
    in.read(reinterpret_cast<char*>(&key.decay), sizeof(MultiStageDecay));
    in.read(reinterpret_cast<char*>(&key.residual), sizeof(NoiseStatistics));
    in.read(reinterpret_cast<char*>(&key.hammer), sizeof(HammerModel));
    in.read(reinterpret_cast<char*>(&key.attackTime), sizeof(float));
    in.read(reinterpret_cast<char*>(&key.releaseTime), sizeof(float));
    in.read(reinterpret_cast<char*>(&key.keyOffNoiseGain), sizeof(float));
    in.read(reinterpret_cast<char*>(&key.confidence), sizeof(float));
    return in.good();
}

bool writeExtension(std::ostream& out, const InstrumentProfile& profile) {
    if (!writePod(out, kExtensionMagic))
        return false;

    // Re-serialize complete key data so new analysis fields are not lost.
    for (int i = 0; i < profile.numKeys; ++i)
        if (!writeKeyProfile(out, profile.keys[static_cast<size_t>(i)]))
            return false;

    const uint8_t hasMics = profile.hasMicProfiles ? 1 : 0;
    if (!writePod(out, hasMics) ||
        !writePod(out, profile.defaultMicBlend.close) ||
        !writePod(out, profile.defaultMicBlend.player) ||
        !writePod(out, profile.defaultMicBlend.room) ||
        !writePod(out, profile.defaultMicBlend.ambient))
        return false;

    if (profile.hasMicProfiles) {
        for (size_t mic = 0; mic < kMaxMicSlots; ++mic) {
            for (int key = 0; key < profile.numKeys; ++key) {
                if (!writeKeyProfile(out,
                    profile.micKeys[mic][static_cast<size_t>(key)]))
                    return false;
            }
        }
    }

    for (int key = 0; key < profile.numKeys; ++key) {
        const auto& takes = profile.velocityTakes[static_cast<size_t>(key)];
        if (takes.size() > kMaxTakesPerKey)
            return false;
        const uint32_t takeCount = static_cast<uint32_t>(takes.size());
        if (!writePod(out, takeCount))
            return false;
        for (const auto& take : takes) {
            const uint8_t mic = static_cast<uint8_t>(take.microphone);
            if (!writePod(out, take.velocityMin) ||
                !writePod(out, take.velocityMax) ||
                !writePod(out, take.measuredVelocity) ||
                !writePod(out, take.hasExplicitVelocityMapping) ||
                !writePod(out, take.hasVelocityHint) ||
                !writePod(out, take.takeIndex) ||
                !writePod(out, take.roundRobinIndex) ||
                !writePod(out, take.groupId) ||
                !writePod(out, mic) ||
                !writePod(out, take.hasMicrophoneMapping) ||
                !writeString(out, take.sourcePath) ||
                !writeKeyProfile(out, take.parameters))
                return false;
        }
    }

    if (profile.eventProfiles.size() > kMaxEventProfiles)
        return false;
    const uint32_t eventCount =
        static_cast<uint32_t>(profile.eventProfiles.size());
    if (!writePod(out, eventCount))
        return false;
    for (const auto& event : profile.eventProfiles) {
        const uint8_t type = static_cast<uint8_t>(event.eventType);
        if (!writePod(out, type) ||
            !writePod(out, event.midiNote) ||
            !writePod(out, event.velocityMin) ||
            !writePod(out, event.velocityMax) ||
            !writePod(out, event.measuredVelocity) ||
            !writePod(out, event.hasExplicitVelocityMapping) ||
            !writePod(out, event.hasVelocityHint) ||
            !writePod(out, event.takeIndex) ||
            !writePod(out, event.roundRobinIndex) ||
            !writePod(out, event.groupId) ||
            !writePod(out, static_cast<uint8_t>(event.microphone)) ||
            !writePod(out, event.hasMicrophoneMapping) ||
            !writeString(out, event.sourcePath) ||
            !writeNoise(out, event.audioFeatures) ||
            !writePod(out, event.hasTonalFeatures))
            return false;
        if (event.hasTonalFeatures &&
            !writeKeyProfile(out, event.tonalFeatures))
            return false;
    }

    const uint8_t hasNoise = profile.hasLearnedNoise ? 1 : 0;
    if (!writePod(out, hasNoise) ||
        !writeNoise(out, profile.hammerNoise) ||
        !writeNoise(out, profile.pedalNoise) ||
        !writeNoise(out, profile.keyOffNoise) ||
        !writeNoise(out, profile.generalMechNoise))
        return false;

    const uint32_t modeCount = static_cast<uint32_t>(
        std::min(profile.soundboardModes.size(), kMaxModes));
    if (!writePod(out, modeCount))
        return false;
    for (uint32_t i = 0; i < modeCount; ++i) {
        const auto& mode = profile.soundboardModes[i];
        if (!writePod(out, mode.frequency) ||
            !writePod(out, mode.gain) ||
            !writePod(out, mode.q) ||
            !writePod(out, mode.decay))
            return false;
    }
    return out.good();
}

bool readExtension(std::istream& in, InstrumentProfile& profile) {
    uint32_t marker = 0;
    if (!readPod(in, marker) || marker != kExtensionMagic)
        return false;

    for (int i = 0; i < profile.numKeys; ++i)
        if (!readKeyProfile(in, profile.keys[static_cast<size_t>(i)]))
            return false;

    uint8_t hasMics = 0;
    if (!readPod(in, hasMics) ||
        !readPod(in, profile.defaultMicBlend.close) ||
        !readPod(in, profile.defaultMicBlend.player) ||
        !readPod(in, profile.defaultMicBlend.room) ||
        !readPod(in, profile.defaultMicBlend.ambient))
        return false;
    profile.hasMicProfiles = hasMics != 0;

    if (profile.hasMicProfiles) {
        for (size_t mic = 0; mic < kMaxMicSlots; ++mic) {
            for (int key = 0; key < profile.numKeys; ++key) {
                if (!readKeyProfile(in,
                    profile.micKeys[mic][static_cast<size_t>(key)]))
                    return false;
            }
        }
    }

    for (int key = 0; key < profile.numKeys; ++key) {
        uint32_t takeCount = 0;
        if (!readPod(in, takeCount) || takeCount > kMaxTakesPerKey)
            return false;
        auto& takes = profile.velocityTakes[static_cast<size_t>(key)];
        takes.resize(takeCount);
        for (auto& take : takes) {
            uint8_t mic = 0;
            if (!readPod(in, take.velocityMin) ||
                !readPod(in, take.velocityMax) ||
                !readPod(in, take.measuredVelocity) ||
                !readPod(in, take.hasExplicitVelocityMapping) ||
                !readPod(in, take.hasVelocityHint) ||
                !readPod(in, take.takeIndex) ||
                !readPod(in, take.roundRobinIndex) ||
                !readPod(in, take.groupId) ||
                !readPod(in, mic) ||
                !readPod(in, take.hasMicrophoneMapping) ||
                mic >= kMaxMicSlots ||
                !readString(in, take.sourcePath) ||
                !readKeyProfile(in, take.parameters))
                return false;
            take.microphone = static_cast<MicSlot>(mic);
            if (take.velocityMin < 1 || take.velocityMax > 127 ||
                take.velocityMin > take.velocityMax ||
                ((take.hasExplicitVelocityMapping || take.hasVelocityHint) &&
                 (take.measuredVelocity < 1 || take.measuredVelocity > 127)) ||
                (!take.hasExplicitVelocityMapping && !take.hasVelocityHint &&
                 take.measuredVelocity != 0))
                return false;
        }
    }

    uint32_t eventCount = 0;
    if (!readPod(in, eventCount) || eventCount > kMaxEventProfiles)
        return false;
    profile.eventProfiles.resize(eventCount);
    for (auto& event : profile.eventProfiles) {
        uint8_t type = 0;
        uint8_t mic = 0;
        if (!readPod(in, type) ||
            type > static_cast<uint8_t>(SampleEventType::Unknown) ||
            !readPod(in, event.midiNote) ||
            !readPod(in, event.velocityMin) ||
            !readPod(in, event.velocityMax) ||
            !readPod(in, event.measuredVelocity) ||
            !readPod(in, event.hasExplicitVelocityMapping) ||
            !readPod(in, event.hasVelocityHint) ||
            !readPod(in, event.takeIndex) ||
            !readPod(in, event.roundRobinIndex) ||
            !readPod(in, event.groupId) ||
            !readPod(in, mic) || mic >= kMaxMicSlots ||
            !readPod(in, event.hasMicrophoneMapping) ||
            !readString(in, event.sourcePath) ||
            !readNoise(in, event.audioFeatures) ||
            !readPod(in, event.hasTonalFeatures))
            return false;
        if (event.hasTonalFeatures &&
            !readKeyProfile(in, event.tonalFeatures))
            return false;
        if (event.midiNote < -1 || event.midiNote > 127 ||
            event.velocityMin > event.velocityMax ||
            event.velocityMax > 127 ||
            (event.hasExplicitVelocityMapping &&
             (event.velocityMin < 1 || event.measuredVelocity < 1 ||
              event.measuredVelocity > 127)))
            return false;
        event.microphone = static_cast<MicSlot>(mic);
        event.eventType = static_cast<SampleEventType>(type);
    }

    uint8_t hasNoise = 0;
    if (!readPod(in, hasNoise) ||
        !readNoise(in, profile.hammerNoise) ||
        !readNoise(in, profile.pedalNoise) ||
        !readNoise(in, profile.keyOffNoise) ||
        !readNoise(in, profile.generalMechNoise))
        return false;
    profile.hasLearnedNoise = hasNoise != 0;

    uint32_t modeCount = 0;
    if (!readPod(in, modeCount) || modeCount > kMaxModes)
        return false;
    profile.soundboardModes.resize(modeCount);
    for (auto& mode : profile.soundboardModes) {
        if (!readPod(in, mode.frequency) ||
            !readPod(in, mode.gain) ||
            !readPod(in, mode.q) ||
            !readPod(in, mode.decay))
            return false;
    }
    return in.good();
}

} // namespace

bool saveInstrumentProfile(const InstrumentProfile& profile,
                           const std::string& path) {
    if (profile.numKeys <= 0 ||
        profile.numKeys > static_cast<int>(kNumKeys))
        return false;

    std::ofstream out(path, std::ios::binary);
    if (!out)
        return false;

    if (!writePod(out, kProfileMagic) ||
        !writePod(out, kProfileFormatVersion) ||
        !writeString(out, profile.name) ||
        !writeString(out, profile.manufacturer) ||
        !writeString(out, profile.model) ||
        !writeString(out, profile.measurementEngineVersion) ||
        !writeString(out, profile.formatVersion) ||
        !writePod(out, profile.profileId) ||
        !writePod(out, profile.sampleRateUsed) ||
        !writePod(out, profile.numKeys) ||
        !writePod(out, profile.lowestMidiNote) ||
        !writePod(out, profile.overallConfidence) ||
        !writePod(out, profile.isValidated) ||
        !writePod(out, profile.pedal) ||
        !writePod(out, profile.stereoWidth) ||
        !writePod(out, profile.roomSize))
        return false;

    for (int key = 0; key < profile.numKeys; ++key)
        if (!writeLegacyKey(out, profile.keys[static_cast<size_t>(key)]))
            return false;

    return writeExtension(out, profile);
}

bool loadInstrumentProfile(InstrumentProfile& profile,
                           const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;

    uint32_t magic = 0;
    uint32_t version = 0;
    if (!readPod(in, magic) || !readPod(in, version) ||
        magic != kProfileMagic ||
        (version != 1 && version != kProfileFormatVersion))
        return false;

    InstrumentProfile loaded;
    if (!readString(in, loaded.name) ||
        !readString(in, loaded.manufacturer) ||
        !readString(in, loaded.model) ||
        !readString(in, loaded.measurementEngineVersion) ||
        !readString(in, loaded.formatVersion) ||
        !readPod(in, loaded.profileId) ||
        !readPod(in, loaded.sampleRateUsed) ||
        !readPod(in, loaded.numKeys) ||
        !readPod(in, loaded.lowestMidiNote) ||
        !readPod(in, loaded.overallConfidence) ||
        !readPod(in, loaded.isValidated) ||
        !readPod(in, loaded.pedal) ||
        !readPod(in, loaded.stereoWidth) ||
        !readPod(in, loaded.roomSize))
        return false;

    if (loaded.numKeys <= 0 ||
        loaded.numKeys > static_cast<int>(kNumKeys) ||
        loaded.lowestMidiNote < 0 ||
        loaded.lowestMidiNote > 127 ||
        loaded.lowestMidiNote + loaded.numKeys > 128)
        return false;

    for (int key = 0; key < loaded.numKeys; ++key)
        if (!readLegacyKey(in, loaded.keys[static_cast<size_t>(key)]))
            return false;

    if (version >= 2 && !readExtension(in, loaded))
        return false;

    profile = std::move(loaded);
    return true;
}

InstrumentProfile createDefaultPianoProfile() {
    InstrumentProfile p;
    p.name = "Default Acoustic Piano (Procedural)";
    p.manufacturer = "SampleFreeSynth";
    p.model = "Procedural v0.1";
    p.numKeys = kNumKeys;
    p.lowestMidiNote = kMidiNoteMin;
    p.overallConfidence = 0.6f;

    std::mt19937 rng(12345);
    std::uniform_real_distribution<float> detuneDist(-3.0f, 3.0f);

    for (int i = 0; i < kNumKeys; ++i) {
        const int midi = kMidiNoteMin + i;
        auto& key = p.keys[static_cast<size_t>(i)];

        key.fundamentalHz = midiNoteToHz(midi);
        const float t = static_cast<float>(i) / (kNumKeys - 1);
        key.inharmonicityB = 0.0004f * std::exp(-3.5f * t) + 0.00002f;

        if (midi < 30) key.numStrings = 1;
        else if (midi < 50) key.numStrings = 2;
        else key.numStrings = 3;

        for (int string = 0; string < key.numStrings; ++string) {
            key.stringDetuneCents[string] =
                (string == 0) ? 0.0f : detuneDist(rng);
        }

        const int partialCount = (midi < 60) ? 32 : 24;
        key.partials.resize(static_cast<size_t>(partialCount));
        for (int harmonic = 1; harmonic <= partialCount; ++harmonic) {
            Partial& partial = key.partials[static_cast<size_t>(harmonic - 1)];
            partial.frequencyRatio =
                inharmonicPartialFreq(1.0f, key.inharmonicityB, harmonic);
            const float brightness = 1.0f - 0.4f * t;
            partial.amplitude = (1.0f / static_cast<float>(harmonic)) *
                brightness * (0.8f + 0.2f * std::sin(harmonic * 0.7f));
            partial.phase = 0.0f;
            partial.decayRate = 0.8f + 0.15f * harmonic + 2.0f * t;
            partial.confidence = 0.7f;
        }

        key.decay.numStages = 3;
        key.decay.stages[0] = {0.0f, 4.0f + 8.0f * t};
        key.decay.stages[1] = {0.15f, 1.2f + 1.5f * t};
        key.decay.stages[2] = {1.5f, 0.4f + 0.3f * t};

        key.attackTime = 0.003f + 0.004f * (1.0f - t);
        key.releaseTime = 0.08f + 0.1f * (1.0f - t);
        key.keyOffNoiseGain = 0.04f;
        key.confidence = 0.65f;

        key.residual.energy = 0.02f + 0.03f * (1.0f - t);
        key.residual.spectralTilt = -4.0f - 2.0f * t;

        key.hammer.hardness = 0.4f + 0.4f * t;
        key.hammer.contactTime = 0.003f - 0.0015f * t;
    }

    p.soundboardModes = {
        {85.0f, 0.15f, 12.0f, 0.8f},
        {180.0f, 0.10f, 15.0f, 1.2f},
        {320.0f, 0.08f, 18.0f, 1.5f},
        {480.0f, 0.05f, 20.0f, 2.0f}
    };

    p.pedal.sympatheticGain = 0.35f;
    p.stereoWidth = 0.75f;
    p.roomSize = 0.25f;
    return p;
}

} // namespace sfs
