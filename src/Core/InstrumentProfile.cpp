#include "InstrumentProfile.hpp"
#include "Math.hpp"
#include <fstream>
#include <random>
#include <algorithm>
#include <memory>
#include <filesystem>

namespace sfs {

static constexpr uint32_t kProfileMagic = 0x53465350; // "SFSP"
static constexpr uint32_t kProfileFormatVersion = 6;
static constexpr uint32_t kMaximumProfileStringBytes = 1u << 20;
static constexpr uint32_t kMaximumVelocityTakesPerKey = 16384;
static constexpr uint32_t kMaximumMicrophoneProfiles = 128;

bool saveInstrumentProfile(const InstrumentProfile& profile,
                           const std::string& path) {
    std::ofstream out(std::filesystem::u8path(path), std::ios::binary);
    if (!out)
        return false;

    const auto writePod = [&](const auto& value) {
        out.write(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    const auto writeString = [&](const std::string& value) {
        if (value.size() > kMaximumProfileStringBytes)
            return false;
        const uint32_t length = static_cast<uint32_t>(value.size());
        writePod(length);
        if (length != 0)
            out.write(value.data(), static_cast<std::streamsize>(length));
        return out.good();
    };

    const uint32_t magic = kProfileMagic;
    const uint32_t version = kProfileFormatVersion;
    writePod(magic);
    writePod(version);

    if (!writeString(profile.name) ||
        !writeString(profile.manufacturer) ||
        !writeString(profile.model) ||
        !writeString(profile.measurementEngineVersion) ||
        !writeString("6.0"))
        return false;

    writePod(profile.profileId);
    writePod(profile.sampleRateUsed);
    const int numKeys = std::clamp(profile.numKeys, 1,
                                   static_cast<int>(kNumKeys));
    writePod(numKeys);
    writePod(profile.lowestMidiNote);
    writePod(profile.overallConfidence);
    writePod(profile.isValidated);
    writePod(profile.pedal);
    writePod(profile.stereoWidth);
    writePod(profile.roomSize);

    for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
        const auto& key = profile.keys[static_cast<size_t>(keyIndex)];
        writePod(key.fundamentalHz);
        writePod(key.inharmonicityB);
        writePod(key.numStrings);
        out.write(reinterpret_cast<const char*>(key.stringDetuneCents.data()),
                  sizeof(float) * key.stringDetuneCents.size());

        const uint32_t partialCount = static_cast<uint32_t>(
            std::min(key.partials.size(), size_t(kMaxPartialsPerVoice)));
        writePod(partialCount);
        for (uint32_t partialIndex = 0; partialIndex < partialCount; ++partialIndex)
            writePod(key.partials[partialIndex]);

        writePod(key.decay);
        writePod(key.residual);
        writePod(key.hammer);
        writePod(key.attackTime);
        writePod(key.releaseTime);
        writePod(key.keyOffNoiseGain);
        writePod(key.confidence);
    }

    // Version 2 extension: all analysis data remains versioned and appended
    // after the version-1 key payload so existing profiles remain readable.
    writePod(profile.hasMicProfiles);
    writePod(profile.defaultMicBlend);

    const uint32_t microphoneCount = static_cast<uint32_t>(
        std::min(profile.microphones.size(),
                 static_cast<size_t>(kMaximumMicrophoneProfiles)));
    writePod(microphoneCount);
    for (uint32_t index = 0; index < microphoneCount; ++index) {
        const auto& mic = profile.microphones[index];
        if (!writeString(mic.name) ||
            !writeString(mic.microphoneType) ||
            !writeString(mic.position) ||
            !writeString(mic.orientation))
            return false;
        writePod(mic.azimuthDegrees);
        writePod(mic.elevationDegrees);
        writePod(mic.directionMeasured);
        writePod(mic.distanceMeters);
        writePod(mic.relativeDelayMs);
        writePod(mic.stereoPan);
        writePod(mic.stereoWidth);
        writePod(mic.channelCorrelation);
        out.write(reinterpret_cast<const char*>(mic.frequencyResponseDb.data()),
                  sizeof(float) * mic.frequencyResponseDb.size());
        writePod(mic.frequencyResponseMeasured);
        writePod(mic.relativeDelayMeasured);
    }

    for (const auto& event : profile.eventProfiles)
        writePod(event);

    for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
        const auto& key = profile.keys[static_cast<size_t>(keyIndex)];
        const uint32_t modeCount = static_cast<uint32_t>(
            std::min(key.bodyModes.size(), static_cast<size_t>(kMaxModes)));
        writePod(modeCount);
        for (uint32_t modeIndex = 0; modeIndex < modeCount; ++modeIndex)
            writePod(key.bodyModes[modeIndex]);
    }

    // Version 2 retains the independent tonal model for every microphone slot,
    // not just the blended/primary key profile.
    for (size_t micIndex = 0; micIndex < kMaxMicSlots; ++micIndex) {
        for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
            const auto& key = profile.micKeys[micIndex]
                [static_cast<size_t>(keyIndex)];
            writePod(key.fundamentalHz);
            writePod(key.inharmonicityB);
            writePod(key.numStrings);
            out.write(reinterpret_cast<const char*>(key.stringDetuneCents.data()),
                      sizeof(float) * key.stringDetuneCents.size());
            const uint32_t partialCount = static_cast<uint32_t>(
                std::min(key.partials.size(), size_t(kMaxPartialsPerVoice)));
            writePod(partialCount);
            for (uint32_t partialIndex = 0; partialIndex < partialCount;
                 ++partialIndex)
                writePod(key.partials[partialIndex]);
            writePod(key.decay);
            writePod(key.residual);
            writePod(key.hammer);
            writePod(key.attackTime);
            writePod(key.releaseTime);
            writePod(key.keyOffNoiseGain);
            writePod(key.confidence);
            const uint32_t modeCount = static_cast<uint32_t>(
                std::min(key.bodyModes.size(), static_cast<size_t>(kMaxModes)));
            writePod(modeCount);
            for (uint32_t modeIndex = 0; modeIndex < modeCount; ++modeIndex)
                writePod(key.bodyModes[modeIndex]);
        }
    }

    const auto writeTakeSet = [&](const KeyVelocityTakes& takeSet) {
        const uint32_t takeCount = static_cast<uint32_t>(
            std::min(takeSet.takes.size(),
                     static_cast<size_t>(kMaximumVelocityTakesPerKey)));
        writePod(takeCount);
        for (uint32_t takeIndex = 0; takeIndex < takeCount; ++takeIndex) {
            const auto& take = takeSet.takes[takeIndex];
            writePod(take.midiVelocity);
            writePod(take.midiVelocityMin);
            writePod(take.midiVelocityMax);
            writePod(take.roundRobinIndex);
            writePod(take.groupId);
            if (!writeString(take.takeId) ||
                !writeString(take.samplePath) ||
                !writeString(take.micName))
                return false;
            writePod(take.micSlot);
            writePod(take.micAzimuthDegrees);
            writePod(take.micElevationDegrees);
            writePod(take.micDirectionMeasured);
            writePod(take.velocityRangeKnown);
            writePod(take.fundamentalHz);
            writePod(take.inharmonicityB);
            writePod(take.attackDelayMs);
            writePod(take.attackTime);
            writePod(take.releaseTime);
            writePod(take.rmsLevel);
            writePod(take.spectralCentroidHz);
            writePod(take.stereoPan);
            writePod(take.stereoWidth);
            writePod(take.interChannelDelayMs);
            writePod(take.channelCorrelation);
            writePod(take.stereoMeasured);
            writePod(take.explicitMicDelayMs);
            out.write(reinterpret_cast<const char*>(take.bandDecayRates.data()),
                      sizeof(float) * take.bandDecayRates.size());
            out.write(reinterpret_cast<const char*>(take.spectralBandEnergy.data()),
                      sizeof(float) * take.spectralBandEnergy.size());

            const uint32_t partialCount = static_cast<uint32_t>(
                std::min(take.partials.size(), size_t(kMaxPartialsPerVoice)));
            writePod(partialCount);
            for (uint32_t partialIndex = 0; partialIndex < partialCount;
                 ++partialIndex)
                writePod(take.partials[partialIndex]);

            const uint32_t modeCount = static_cast<uint32_t>(
                std::min(take.bodyModes.size(), static_cast<size_t>(kMaxModes)));
            writePod(modeCount);
            for (uint32_t modeIndex = 0; modeIndex < modeCount; ++modeIndex)
                writePod(take.bodyModes[modeIndex]);

            writePod(take.decay);
            writePod(take.residual);
            writePod(take.confidence);
            writePod(take.measured);
        }

        for (size_t velocityIndex = 0; velocityIndex < 127;
             ++velocityIndex) {
            const std::vector<uint16_t>* mappedTakes =
                velocityIndex < takeSet.midiVelocityMap.size()
                    ? &takeSet.midiVelocityMap[velocityIndex] : nullptr;
            const uint32_t mappedCount = mappedTakes
                ? static_cast<uint32_t>(std::min(
                    mappedTakes->size(), static_cast<size_t>(takeCount))) : 0;
            writePod(mappedCount);
            for (uint32_t index = 0; index < mappedCount; ++index) {
                const uint16_t takeIndex = (*mappedTakes)[index];
                if (takeIndex >= takeCount)
                    return false;
                writePod(takeIndex);
            }
        }
        for (size_t velocityIndex = 0; velocityIndex < 127; ++velocityIndex) {
            const uint8_t measured =
                takeSet.midiVelocityMeasured.size() == 127
                    ? takeSet.midiVelocityMeasured[velocityIndex] : 0;
            writePod(measured);
        }
        return out.good();
    };

    for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
        if (!writeTakeSet(profile.keyVelocityTakes[static_cast<size_t>(keyIndex)]))
            return false;
    }
    for (size_t micIndex = 0; micIndex < kMaxMicSlots; ++micIndex) {
        for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
            if (!writeTakeSet(profile.micKeyVelocityTakes[micIndex]
                [static_cast<size_t>(keyIndex)]))
                return false;
        }
    }

    // V3 append-only extension: retain every dedicated event recording
    // without changing the established v1/v2 payload layout.
    if (profile.sampleEventTakes.size() > 100000)
        return false;
    const uint32_t sampleEventCount =
        static_cast<uint32_t>(profile.sampleEventTakes.size());
    writePod(sampleEventCount);
    const auto writeEventTonalKey = [&](const KeyProfile& key) {
        writePod(key.fundamentalHz);
        writePod(key.inharmonicityB);
        writePod(key.numStrings);
        out.write(reinterpret_cast<const char*>(key.stringDetuneCents.data()),
                  sizeof(float) * key.stringDetuneCents.size());
        const uint32_t partialCount = static_cast<uint32_t>(
            std::min(key.partials.size(), size_t(kMaxPartialsPerVoice)));
        writePod(partialCount);
        for (uint32_t i = 0; i < partialCount; ++i)
            writePod(key.partials[i]);
        writePod(key.decay);
        writePod(key.residual);
        writePod(key.hammer);
        writePod(key.attackTime);
        writePod(key.releaseTime);
        writePod(key.keyOffNoiseGain);
        writePod(key.confidence);
        const uint32_t modeCount = static_cast<uint32_t>(
            std::min(key.bodyModes.size(), static_cast<size_t>(kMaxModes)));
        writePod(modeCount);
        for (uint32_t i = 0; i < modeCount; ++i)
            writePod(key.bodyModes[i]);
        return out.good();
    };
    for (const auto& event : profile.sampleEventTakes) {
        const uint8_t eventType = static_cast<uint8_t>(event.eventType);
        const uint8_t microphone = static_cast<uint8_t>(event.microphone);
        if (eventType > static_cast<uint8_t>(SampleEventType::Unknown) ||
            microphone >= kMaxMicSlots ||
            event.midiNote < -1 || event.midiNote > 127 ||
            event.velocityMin < 1 || event.velocityMax > 127 ||
            event.velocityMin > event.velocityMax)
            return false;
        writePod(eventType);
        writePod(event.midiNote);
        writePod(event.velocityMin);
        writePod(event.velocityMax);
        writePod(event.measuredVelocity);
        writePod(event.hasExplicitVelocityMapping);
        writePod(event.hasVelocityHint);
        writePod(event.takeIndex);
        writePod(event.roundRobinIndex);
        writePod(event.groupId);
        writePod(microphone);
        writePod(event.hasMicrophoneMapping);
        if (!writeString(event.sourcePath))
            return false;
        writePod(event.audioFeatures);
        writePod(event.hasAudioFeatures);
        writePod(event.stereoPan);
        writePod(event.stereoWidth);
        writePod(event.interChannelDelayMs);
        writePod(event.channelCorrelation);
        writePod(event.hasStereoFeatures);
        writePod(event.hasTonalFeatures);
        if (event.hasTonalFeatures && !writeEventTonalKey(event.tonalFeatures))
            return false;
    }

    // V3 provenance sidecar for the existing Take arrays. This preserves
    // the exact SFZ-vs-filename distinction without changing the v2 records.
    const auto writeTakeProvenance = [&](const KeyVelocityTakes& takeSet) {
        const uint32_t count = static_cast<uint32_t>(
            std::min(takeSet.takes.size(),
                     static_cast<size_t>(kMaximumVelocityTakesPerKey)));
        writePod(count);
        for (uint32_t i = 0; i < count; ++i) {
            const auto& take = takeSet.takes[i];
            writePod(take.hasExplicitVelocityMapping);
            writePod(take.hasVelocityHint);
        }
        return out.good();
    };
    for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
        if (!writeTakeProvenance(
                profile.keyVelocityTakes[static_cast<size_t>(keyIndex)]))
            return false;
    }
    for (size_t micIndex = 0; micIndex < kMaxMicSlots; ++micIndex) {
        for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
            if (!writeTakeProvenance(profile.micKeyVelocityTakes[micIndex]
                    [static_cast<size_t>(keyIndex)]))
                return false;
        }
    }

    // V4 append-only sidecar: persist whether each tonal profile's attack
    // timings came from AnalysisPipeline without changing v1-v3 key records.
    const auto writeAttackTimingFlag = [&](const KeyProfile& key) {
        writePod(key.onsetDelayMs);
        writePod(key.hasMeasuredAttackTiming);
        return out.good();
    };
    for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
        if (!writeAttackTimingFlag(profile.keys[static_cast<size_t>(keyIndex)]))
            return false;
    }
    for (size_t micIndex = 0; micIndex < kMaxMicSlots; ++micIndex) {
        for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
            if (!writeAttackTimingFlag(
                    profile.micKeys[micIndex][static_cast<size_t>(keyIndex)]))
                return false;
        }
    }
    for (const auto& event : profile.sampleEventTakes) {
        const float onsetDelayMs = event.hasTonalFeatures
            ? event.tonalFeatures.onsetDelayMs : 0.0f;
        const bool measuredAttack = event.hasTonalFeatures &&
            event.tonalFeatures.hasMeasuredAttackTiming;
        writePod(onsetDelayMs);
        writePod(measuredAttack);
    }

    // V5 append-only sidecar: preserve independently measured complex string
    // phasors without changing the established v1-v4 binary record layouts.
    const auto writeUnisonPhasors = [&](const std::vector<UnisonPartialPhasors>& values,
                                        size_t expectedPartials) {
        if (values.size() > kMaxPartialsPerVoice ||
            (!values.empty() && values.size() != expectedPartials))
            return false;
        const uint32_t count = static_cast<uint32_t>(values.size());
        writePod(count);
        for (const auto& value : values) {
            writePod(value.stringCount);
            writePod(value.confidence);
            writePod(value.measured);
            out.write(reinterpret_cast<const char*>(value.frequencyRatios.data()),
                      sizeof(float) * value.frequencyRatios.size());
            out.write(reinterpret_cast<const char*>(value.amplitudeWeights.data()),
                      sizeof(float) * value.amplitudeWeights.size());
            out.write(reinterpret_cast<const char*>(value.phaseRadians.data()),
                      sizeof(float) * value.phaseRadians.size());
            if (!out.good())
                return false;
        }
        return out.good();
    };
    for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
        const auto& key = profile.keys[static_cast<size_t>(keyIndex)];
        if (!writeUnisonPhasors(key.unisonPartials, key.partials.size()))
            return false;
    }
    for (size_t micIndex = 0; micIndex < kMaxMicSlots; ++micIndex) {
        for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
            const auto& key = profile.micKeys[micIndex]
                [static_cast<size_t>(keyIndex)];
            if (!writeUnisonPhasors(key.unisonPartials, key.partials.size()))
                return false;
        }
    }
    const auto writeTakeSetUnison = [&](const KeyVelocityTakes& takeSet) {
        const size_t count = std::min(
            takeSet.takes.size(),
            static_cast<size_t>(kMaximumVelocityTakesPerKey));
        for (size_t index = 0; index < count; ++index) {
            const auto& take = takeSet.takes[index];
            if (!writeUnisonPhasors(take.unisonPartials, take.partials.size()))
                return false;
        }
        return true;
    };
    for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
        if (!writeTakeSetUnison(
                profile.keyVelocityTakes[static_cast<size_t>(keyIndex)]))
            return false;
    }
    for (size_t micIndex = 0; micIndex < kMaxMicSlots; ++micIndex) {
        for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
            if (!writeTakeSetUnison(profile.micKeyVelocityTakes[micIndex]
                    [static_cast<size_t>(keyIndex)]))
                return false;
        }
    }
    const std::vector<UnisonPartialPhasors> noUnisonPhasors;
    for (const auto& event : profile.sampleEventTakes) {
        if (event.hasTonalFeatures) {
            if (!writeUnisonPhasors(event.tonalFeatures.unisonPartials,
                                    event.tonalFeatures.partials.size()))
                return false;
        } else if (!writeUnisonPhasors(noUnisonPhasors, 0)) {
            return false;
        }
    }

    // V6 append-only sidecar stores residual partial envelopes independently
    // for the primary, microphone, velocity/RR and tonal event profiles.
    const auto writePartialEnvelopes = [&](
        const std::vector<PartialAmplitudeEnvelope>& values,
        size_t expectedPartials) {
        if (values.size() > kMaxPartialsPerVoice ||
            (!values.empty() && values.size() != expectedPartials))
            return false;
        const uint32_t count = static_cast<uint32_t>(values.size());
        writePod(count);
        for (const auto& value : values) {
            if (value.validKnots > PartialAmplitudeEnvelope::kKnotCount ||
                !std::isfinite(value.confidence) ||
                value.confidence < 0.0f || value.confidence > 1.0f ||
                (value.measured && value.validKnots < 5) ||
                (!value.measured && value.validKnots != 0))
                return false;
            for (const float scale : value.residualScale) {
                if (!std::isfinite(scale) || scale < 0.25f || scale > 4.0f)
                    return false;
            }
            writePod(value.validKnots);
            writePod(value.confidence);
            writePod(value.measured);
            out.write(reinterpret_cast<const char*>(value.residualScale.data()),
                      sizeof(float) * value.residualScale.size());
            if (!out.good())
                return false;
        }
        return out.good();
    };
    for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
        const auto& key = profile.keys[static_cast<size_t>(keyIndex)];
        if (!writePartialEnvelopes(key.partialEnvelopes, key.partials.size()))
            return false;
    }
    for (size_t micIndex = 0; micIndex < kMaxMicSlots; ++micIndex) {
        for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
            const auto& key = profile.micKeys[micIndex]
                [static_cast<size_t>(keyIndex)];
            if (!writePartialEnvelopes(key.partialEnvelopes, key.partials.size()))
                return false;
        }
    }
    const auto writeTakeSetEnvelopes = [&](const KeyVelocityTakes& takeSet) {
        const size_t count = std::min(
            takeSet.takes.size(),
            static_cast<size_t>(kMaximumVelocityTakesPerKey));
        for (size_t index = 0; index < count; ++index) {
            const auto& take = takeSet.takes[index];
            if (!writePartialEnvelopes(
                    take.partialEnvelopes, take.partials.size()))
                return false;
        }
        return true;
    };
    for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
        if (!writeTakeSetEnvelopes(
                profile.keyVelocityTakes[static_cast<size_t>(keyIndex)]))
            return false;
    }
    for (size_t micIndex = 0; micIndex < kMaxMicSlots; ++micIndex) {
        for (int keyIndex = 0; keyIndex < numKeys; ++keyIndex) {
            if (!writeTakeSetEnvelopes(profile.micKeyVelocityTakes[micIndex]
                    [static_cast<size_t>(keyIndex)]))
                return false;
        }
    }
    const std::vector<PartialAmplitudeEnvelope> noPartialEnvelopes;
    for (const auto& event : profile.sampleEventTakes) {
        if (event.hasTonalFeatures) {
            if (!writePartialEnvelopes(event.tonalFeatures.partialEnvelopes,
                                       event.tonalFeatures.partials.size()))
                return false;
        } else if (!writePartialEnvelopes(noPartialEnvelopes, 0)) {
            return false;
        }
    }

    return out.good();
}

bool loadInstrumentProfile(InstrumentProfile& profile,
                           const std::string& path) {
    std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
    if (!in)
        return false;

    const auto readPod = [&](auto& value) {
        in.read(reinterpret_cast<char*>(&value), sizeof(value));
        return in.good();
    };
    const auto readString = [&](std::string& value) {
        uint32_t length = 0;
        if (!readPod(length) || length > kMaximumProfileStringBytes)
            return false;
        value.resize(length);
        if (length != 0)
            in.read(value.data(), static_cast<std::streamsize>(length));
        return in.good();
    };

    uint32_t magic = 0;
    uint32_t version = 0;
    if (!readPod(magic) || !readPod(version) ||
        magic != kProfileMagic || version < 1 || version > kProfileFormatVersion)
        return false;

    if (!readString(profile.name) ||
        !readString(profile.manufacturer) ||
        !readString(profile.model) ||
        !readString(profile.measurementEngineVersion) ||
        !readString(profile.formatVersion))
        return false;

    if (!readPod(profile.profileId) ||
        !readPod(profile.sampleRateUsed) ||
        !readPod(profile.numKeys) ||
        !readPod(profile.lowestMidiNote) ||
        !readPod(profile.overallConfidence) ||
        !readPod(profile.isValidated) ||
        !readPod(profile.pedal) ||
        !readPod(profile.stereoWidth) ||
        !readPod(profile.roomSize))
        return false;
    if (profile.numKeys < 1 || profile.numKeys > static_cast<int>(kNumKeys))
        return false;

    for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
        auto& key = profile.keys[static_cast<size_t>(keyIndex)];
        key.onsetDelayMs = 0.0f;
        key.hasMeasuredAttackTiming = false;
        if (!readPod(key.fundamentalHz) ||
            !readPod(key.inharmonicityB) ||
            !readPod(key.numStrings))
            return false;
        in.read(reinterpret_cast<char*>(key.stringDetuneCents.data()),
                sizeof(float) * key.stringDetuneCents.size());

        uint32_t partialCount = 0;
        if (!in.good() || !readPod(partialCount) ||
            partialCount > kMaxPartialsPerVoice)
            return false;
        key.partials.resize(partialCount);
        for (uint32_t partialIndex = 0; partialIndex < partialCount; ++partialIndex) {
            if (!readPod(key.partials[partialIndex]))
                return false;
        }

        if (!readPod(key.decay) ||
            !readPod(key.residual) ||
            !readPod(key.hammer) ||
            !readPod(key.attackTime) ||
            !readPod(key.releaseTime) ||
            !readPod(key.keyOffNoiseGain) ||
            !readPod(key.confidence))
            return false;
        key.bodyModes.clear();
    }

    profile.hasMicProfiles = false;
    profile.defaultMicBlend = {};

    // Avoid value-initializing a temporary 4 x 88 KeyProfile array on the
    // Windows test/host stack. KeyProfile contains multiple std::vectors and
    // strings; resetting one element at a time keeps stack use bounded while
    // preserving the same default state for every microphone/key slot.
    for (auto& microphoneKeys : profile.micKeys) {
        for (auto& key : microphoneKeys)
            key = KeyProfile{};
    }
    profile.microphones.clear();
    for (auto& event : profile.eventProfiles)
        event = AcousticEventProfile{};
    profile.sampleEventTakes.clear();
    const auto clearTakeSet = [](KeyVelocityTakes& takeSet) {
        takeSet.takes.clear();
        takeSet.midiVelocityMap.clear();
        takeSet.midiVelocityMeasured.clear();
    };
    for (auto& takeSet : profile.keyVelocityTakes)
        clearTakeSet(takeSet);
    for (auto& micTakes : profile.micKeyVelocityTakes) {
        for (auto& takeSet : micTakes)
            clearTakeSet(takeSet);
    }
    if (version >= 2) {
        if (!readPod(profile.hasMicProfiles) ||
            !readPod(profile.defaultMicBlend))
            return false;

        uint32_t microphoneCount = 0;
        if (!readPod(microphoneCount) ||
            microphoneCount > kMaximumMicrophoneProfiles)
            return false;
        profile.microphones.resize(microphoneCount);
        for (auto& mic : profile.microphones) {
            if (!readString(mic.name) ||
                !readString(mic.microphoneType) ||
                !readString(mic.position) ||
                !readString(mic.orientation) ||
                !readPod(mic.azimuthDegrees) ||
                !readPod(mic.elevationDegrees) ||
                !readPod(mic.directionMeasured) ||
                !readPod(mic.distanceMeters) ||
                !readPod(mic.relativeDelayMs) ||
                !readPod(mic.stereoPan) ||
                !readPod(mic.stereoWidth) ||
                !readPod(mic.channelCorrelation))
                return false;
            in.read(reinterpret_cast<char*>(mic.frequencyResponseDb.data()),
                    sizeof(float) * mic.frequencyResponseDb.size());
            if (!in.good() ||
                !readPod(mic.frequencyResponseMeasured) ||
                !readPod(mic.relativeDelayMeasured))
                return false;
        }

        for (auto& event : profile.eventProfiles) {
            if (!readPod(event))
                return false;
        }

        for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
            auto& key = profile.keys[static_cast<size_t>(keyIndex)];
            uint32_t modeCount = 0;
            if (!readPod(modeCount) || modeCount > kMaxModes)
                return false;
            key.bodyModes.resize(modeCount);
            for (auto& mode : key.bodyModes) {
                if (!readPod(mode))
                    return false;
            }
        }

        for (auto& micKeys : profile.micKeys) {
            for (auto& key : micKeys) {
                key.onsetDelayMs = 0.0f;
                key.hasMeasuredAttackTiming = false;
                if (!readPod(key.fundamentalHz) ||
                    !readPod(key.inharmonicityB) ||
                    !readPod(key.numStrings))
                    return false;
                in.read(reinterpret_cast<char*>(key.stringDetuneCents.data()),
                        sizeof(float) * key.stringDetuneCents.size());
                uint32_t partialCount = 0;
                if (!in.good() || !readPod(partialCount) ||
                    partialCount > kMaxPartialsPerVoice)
                    return false;
                key.partials.resize(partialCount);
                for (auto& partial : key.partials) {
                    if (!readPod(partial))
                        return false;
                }
                if (!readPod(key.decay) ||
                    !readPod(key.residual) ||
                    !readPod(key.hammer) ||
                    !readPod(key.attackTime) ||
                    !readPod(key.releaseTime) ||
                    !readPod(key.keyOffNoiseGain) ||
                    !readPod(key.confidence))
                    return false;
                uint32_t modeCount = 0;
                if (!readPod(modeCount) || modeCount > kMaxModes)
                    return false;
                key.bodyModes.resize(modeCount);
                for (auto& mode : key.bodyModes) {
                    if (!readPod(mode))
                        return false;
                }
            }
        }

        const auto readTakeSet = [&](KeyVelocityTakes& takeSet) {
            uint32_t takeCount = 0;
            if (!readPod(takeCount) ||
                takeCount > kMaximumVelocityTakesPerKey)
                return false;
            takeSet.takes.resize(takeCount);
            for (auto& take : takeSet.takes) {
                if (!readPod(take.midiVelocity) ||
                    !readPod(take.midiVelocityMin) ||
                    !readPod(take.midiVelocityMax) ||
                    !readPod(take.roundRobinIndex) ||
                    !readPod(take.groupId) ||
                    !readString(take.takeId) ||
                    !readString(take.samplePath) ||
                    !readString(take.micName) ||
                    !readPod(take.micSlot) ||
                    !readPod(take.micAzimuthDegrees) ||
                    !readPod(take.micElevationDegrees) ||
                    !readPod(take.micDirectionMeasured) ||
                    !readPod(take.velocityRangeKnown) ||
                    !readPod(take.fundamentalHz) ||
                    !readPod(take.inharmonicityB) ||
                    !readPod(take.attackDelayMs) ||
                    !readPod(take.attackTime) ||
                    !readPod(take.releaseTime) ||
                    !readPod(take.rmsLevel) ||
                    !readPod(take.spectralCentroidHz) ||
                    !readPod(take.stereoPan) ||
                    !readPod(take.stereoWidth) ||
                    !readPod(take.interChannelDelayMs) ||
                    !readPod(take.channelCorrelation) ||
                    !readPod(take.stereoMeasured) ||
                    !readPod(take.explicitMicDelayMs))
                    return false;
                in.read(reinterpret_cast<char*>(take.bandDecayRates.data()),
                        sizeof(float) * take.bandDecayRates.size());
                in.read(reinterpret_cast<char*>(take.spectralBandEnergy.data()),
                        sizeof(float) * take.spectralBandEnergy.size());
                if (!in.good())
                    return false;

                uint32_t partialCount = 0;
                if (!readPod(partialCount) ||
                    partialCount > kMaxPartialsPerVoice)
                    return false;
                take.partials.resize(partialCount);
                for (auto& partial : take.partials) {
                    if (!readPod(partial))
                        return false;
                }
                uint32_t modeCount = 0;
                if (!readPod(modeCount) || modeCount > kMaxModes)
                    return false;
                take.bodyModes.resize(modeCount);
                for (auto& mode : take.bodyModes) {
                    if (!readPod(mode))
                        return false;
                }
                if (!readPod(take.decay) ||
                    !readPod(take.residual) ||
                    !readPod(take.confidence) ||
                    !readPod(take.measured))
                    return false;
                if (take.midiVelocity > 0)
                    take.midiVelocity = std::clamp(take.midiVelocity, 1, 127);
                take.midiVelocityMin = std::clamp(take.midiVelocityMin, 1, 127);
                take.midiVelocityMax = std::clamp(
                    take.midiVelocityMax, take.midiVelocityMin, 127);
            }

            // The 127 vector objects are temporary decoding state. Keep
            // them on the heap rather than adding several KiB to the already
            // deep profile-loader call stack on Windows Debug builds.
            std::vector<std::vector<uint16_t>> serializedVelocityMap(127);
            bool hasMappedVelocity = false;
            for (auto& mappedTakes : serializedVelocityMap) {
                uint32_t mappedCount = 0;
                if (!readPod(mappedCount) || mappedCount > takeCount)
                    return false;
                mappedTakes.resize(mappedCount);
                if (mappedCount != 0)
                    hasMappedVelocity = true;
                for (auto& takeIndex : mappedTakes) {
                    if (!readPod(takeIndex) || takeIndex >= takeCount)
                        return false;
                }
            }
            if (hasMappedVelocity) {
                takeSet.midiVelocityMap.resize(127);
                for (size_t velocityIndex = 0; velocityIndex < 127;
                     ++velocityIndex)
                    takeSet.midiVelocityMap[velocityIndex] =
                        std::move(serializedVelocityMap[velocityIndex]);
            } else {
                takeSet.midiVelocityMap.clear();
            }
            std::vector<uint8_t> measuredFlags(127, 0);
            for (auto& measured : measuredFlags) {
                if (!readPod(measured))
                    return false;
            }
            if (std::any_of(measuredFlags.begin(), measuredFlags.end(),
                            [](uint8_t measured) { return measured != 0; }))
                takeSet.midiVelocityMeasured = std::move(measuredFlags);
            else
                takeSet.midiVelocityMeasured.clear();
            return in.good();
        };

        for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
            if (!readTakeSet(profile.keyVelocityTakes[static_cast<size_t>(keyIndex)]))
                return false;
        }
        for (size_t micIndex = 0; micIndex < kMaxMicSlots; ++micIndex) {
            for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
                if (!readTakeSet(profile.micKeyVelocityTakes[micIndex]
                    [static_cast<size_t>(keyIndex)]))
                    return false;
            }
        }
    }

    if (version >= 3) {
        uint32_t sampleEventCount = 0;
        if (!readPod(sampleEventCount) || sampleEventCount > 100000)
            return false;
        profile.sampleEventTakes.resize(sampleEventCount);
        const auto readEventTonalKey = [&](KeyProfile& key) {
            key.onsetDelayMs = 0.0f;
            key.hasMeasuredAttackTiming = false;
            if (!readPod(key.fundamentalHz) ||
                !readPod(key.inharmonicityB) ||
                !readPod(key.numStrings))
                return false;
            in.read(reinterpret_cast<char*>(key.stringDetuneCents.data()),
                    sizeof(float) * key.stringDetuneCents.size());
            uint32_t partialCount = 0;
            if (!in.good() || !readPod(partialCount) ||
                partialCount > kMaxPartialsPerVoice)
                return false;
            key.partials.resize(partialCount);
            for (auto& partial : key.partials)
                if (!readPod(partial))
                    return false;
            if (!readPod(key.decay) ||
                !readPod(key.residual) ||
                !readPod(key.hammer) ||
                !readPod(key.attackTime) ||
                !readPod(key.releaseTime) ||
                !readPod(key.keyOffNoiseGain) ||
                !readPod(key.confidence))
                return false;
            uint32_t modeCount = 0;
            if (!readPod(modeCount) || modeCount > kMaxModes)
                return false;
            key.bodyModes.resize(modeCount);
            for (auto& mode : key.bodyModes)
                if (!readPod(mode))
                    return false;
            return in.good();
        };
        for (auto& event : profile.sampleEventTakes) {
            uint8_t eventType = 0;
            uint8_t microphone = 0;
            if (!readPod(eventType) ||
                eventType > static_cast<uint8_t>(SampleEventType::Unknown) ||
                !readPod(event.midiNote) ||
                !readPod(event.velocityMin) ||
                !readPod(event.velocityMax) ||
                !readPod(event.measuredVelocity) ||
                !readPod(event.hasExplicitVelocityMapping) ||
                !readPod(event.hasVelocityHint) ||
                !readPod(event.takeIndex) ||
                !readPod(event.roundRobinIndex) ||
                !readPod(event.groupId) ||
                !readPod(microphone) || microphone >= kMaxMicSlots ||
                !readPod(event.hasMicrophoneMapping) ||
                !readString(event.sourcePath) ||
                !readPod(event.audioFeatures) ||
                !readPod(event.hasAudioFeatures) ||
                !readPod(event.stereoPan) ||
                !readPod(event.stereoWidth) ||
                !readPod(event.interChannelDelayMs) ||
                !readPod(event.channelCorrelation) ||
                !readPod(event.hasStereoFeatures) ||
                !readPod(event.hasTonalFeatures))
                return false;
            if (event.midiNote < -1 || event.midiNote > 127 ||
                event.velocityMin < 1 ||
                event.velocityMax > 127 ||
                event.velocityMin > event.velocityMax ||
                (event.hasExplicitVelocityMapping &&
                 (event.measuredVelocity < 1 || event.measuredVelocity > 127)) ||
                (!event.hasExplicitVelocityMapping && !event.hasVelocityHint &&
                 event.measuredVelocity != 0) ||
                ((event.hasExplicitVelocityMapping || event.hasVelocityHint) &&
                 (event.measuredVelocity < 1 || event.measuredVelocity > 127)))
                return false;
            event.eventType = static_cast<SampleEventType>(eventType);
            event.microphone = static_cast<MicSlot>(microphone);
            if (event.hasTonalFeatures &&
                !readEventTonalKey(event.tonalFeatures))
                return false;
        }

        const auto readTakeProvenance = [&](KeyVelocityTakes& takeSet) {
            uint32_t count = 0;
            if (!readPod(count) || count != takeSet.takes.size())
                return false;
            for (auto& take : takeSet.takes) {
                if (!readPod(take.hasExplicitVelocityMapping) ||
                    !readPod(take.hasVelocityHint))
                    return false;
                if (take.hasExplicitVelocityMapping && !take.velocityRangeKnown)
                    return false;
                if (take.hasExplicitVelocityMapping || take.hasVelocityHint) {
                    if (take.midiVelocity < 1 || take.midiVelocity > 127)
                        return false;
                } else if (take.midiVelocity != 0) {
                    return false;
                }
            }
            return in.good();
        };
        for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
            if (!readTakeProvenance(
                    profile.keyVelocityTakes[static_cast<size_t>(keyIndex)]))
                return false;
        }
        for (size_t micIndex = 0; micIndex < kMaxMicSlots; ++micIndex) {
            for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
                if (!readTakeProvenance(profile.micKeyVelocityTakes[micIndex]
                        [static_cast<size_t>(keyIndex)]))
                    return false;
            }
        }
    }

    if (version >= 4) {
        const auto readAttackTimingFlag = [&](KeyProfile& key) {
            if (!readPod(key.onsetDelayMs) ||
                !readPod(key.hasMeasuredAttackTiming))
                return false;
            if (!std::isfinite(key.onsetDelayMs) ||
                key.onsetDelayMs < 0.0f || key.onsetDelayMs > 250.0f)
                return false;
            return true;
        };
        for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
            if (!readAttackTimingFlag(profile.keys[static_cast<size_t>(keyIndex)]))
                return false;
        }
        for (size_t micIndex = 0; micIndex < kMaxMicSlots; ++micIndex) {
            for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
                if (!readAttackTimingFlag(
                        profile.micKeys[micIndex][static_cast<size_t>(keyIndex)]))
                    return false;
            }
        }
        for (auto& event : profile.sampleEventTakes) {
            float onsetDelayMs = 0.0f;
            bool measuredAttack = false;
            if (!readPod(onsetDelayMs) || !readPod(measuredAttack) ||
                !std::isfinite(onsetDelayMs) || onsetDelayMs < 0.0f ||
                onsetDelayMs > 250.0f ||
                (measuredAttack && !event.hasTonalFeatures))
                return false;
            if (event.hasTonalFeatures) {
                event.tonalFeatures.onsetDelayMs = onsetDelayMs;
                event.tonalFeatures.hasMeasuredAttackTiming = measuredAttack;
            }
        }
    }

    if (version >= 5) {
        const auto readUnisonPhasors = [&](
            std::vector<UnisonPartialPhasors>& values,
            size_t expectedPartials) {
            uint32_t count = 0;
            if (!readPod(count) || count > kMaxPartialsPerVoice ||
                (count != 0 && count != expectedPartials))
                return false;
            values.resize(count);
            for (auto& value : values) {
                if (!readPod(value.stringCount) ||
                    !readPod(value.confidence) ||
                    !readPod(value.measured))
                    return false;
                in.read(reinterpret_cast<char*>(value.frequencyRatios.data()),
                        sizeof(float) * value.frequencyRatios.size());
                in.read(reinterpret_cast<char*>(value.amplitudeWeights.data()),
                        sizeof(float) * value.amplitudeWeights.size());
                in.read(reinterpret_cast<char*>(value.phaseRadians.data()),
                        sizeof(float) * value.phaseRadians.size());
                if (!in.good() || value.stringCount < 1 ||
                    value.stringCount > 3 ||
                    !std::isfinite(value.confidence) ||
                    value.confidence < 0.0f || value.confidence > 1.0f)
                    return false;
                for (size_t index = 0; index < 3; ++index) {
                    if (!std::isfinite(value.frequencyRatios[index]) ||
                        !std::isfinite(value.amplitudeWeights[index]) ||
                        !std::isfinite(value.phaseRadians[index]) ||
                        value.amplitudeWeights[index] < 0.0f ||
                        value.amplitudeWeights[index] > 1.0f ||
                        std::abs(value.phaseRadians[index]) > 3.1426f)
                        return false;
                }
                if (value.measured) {
                    if (value.stringCount < 2 || value.confidence < 0.68f)
                        return false;
                    float weightEnergy = 0.0f;
                    for (size_t index = 0; index < value.stringCount; ++index) {
                        if (value.frequencyRatios[index] < 0.98f ||
                            value.frequencyRatios[index] > 1.02f ||
                            value.amplitudeWeights[index] <= 0.0f)
                            return false;
                        weightEnergy += value.amplitudeWeights[index] *
                                        value.amplitudeWeights[index];
                    }
                    if (std::abs(weightEnergy - 1.0f) > 0.02f)
                        return false;
                }
            }
            return in.good();
        };

        for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
            auto& key = profile.keys[static_cast<size_t>(keyIndex)];
            if (!readUnisonPhasors(key.unisonPartials, key.partials.size()))
                return false;
        }
        for (size_t micIndex = 0; micIndex < kMaxMicSlots; ++micIndex) {
            for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
                auto& key = profile.micKeys[micIndex][static_cast<size_t>(keyIndex)];
                if (!readUnisonPhasors(key.unisonPartials, key.partials.size()))
                    return false;
            }
        }
        const auto readTakeSetUnison = [&](KeyVelocityTakes& takeSet) {
            const size_t count = std::min(
                takeSet.takes.size(),
                static_cast<size_t>(kMaximumVelocityTakesPerKey));
            for (size_t index = 0; index < count; ++index) {
                auto& take = takeSet.takes[index];
                if (!readUnisonPhasors(
                        take.unisonPartials, take.partials.size()))
                    return false;
            }
            return true;
        };
        for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
            if (!readTakeSetUnison(
                    profile.keyVelocityTakes[static_cast<size_t>(keyIndex)]))
                return false;
        }
        for (size_t micIndex = 0; micIndex < kMaxMicSlots; ++micIndex) {
            for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
                if (!readTakeSetUnison(profile.micKeyVelocityTakes[micIndex]
                        [static_cast<size_t>(keyIndex)]))
                    return false;
            }
        }
        for (auto& event : profile.sampleEventTakes) {
            if (event.hasTonalFeatures) {
                if (!readUnisonPhasors(event.tonalFeatures.unisonPartials,
                                       event.tonalFeatures.partials.size()))
                    return false;
            } else {
                std::vector<UnisonPartialPhasors> discarded;
                if (!readUnisonPhasors(discarded, 0))
                    return false;
            }
        }
    }

    if (version >= 6) {
        const auto readPartialEnvelopes = [&](
            std::vector<PartialAmplitudeEnvelope>& values,
            size_t expectedPartials) {
            uint32_t count = 0;
            if (!readPod(count) || count > kMaxPartialsPerVoice ||
                (count != 0 && count != expectedPartials))
                return false;
            values.resize(count);
            for (auto& value : values) {
                if (!readPod(value.validKnots) ||
                    !readPod(value.confidence) ||
                    !readPod(value.measured))
                    return false;
                in.read(reinterpret_cast<char*>(value.residualScale.data()),
                        sizeof(float) * value.residualScale.size());
                if (!in.good() ||
                    value.validKnots > PartialAmplitudeEnvelope::kKnotCount ||
                    !std::isfinite(value.confidence) ||
                    value.confidence < 0.0f || value.confidence > 1.0f ||
                    (value.measured && value.validKnots < 5))
                    return false;
                for (const float scale : value.residualScale) {
                    if (!std::isfinite(scale) || scale < 0.25f || scale > 4.0f)
                        return false;
                }
                if (!value.measured && value.validKnots != 0)
                    return false;
            }
            return in.good();
        };
        for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
            auto& key = profile.keys[static_cast<size_t>(keyIndex)];
            if (!readPartialEnvelopes(key.partialEnvelopes, key.partials.size()))
                return false;
        }
        for (size_t micIndex = 0; micIndex < kMaxMicSlots; ++micIndex) {
            for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
                auto& key = profile.micKeys[micIndex]
                    [static_cast<size_t>(keyIndex)];
                if (!readPartialEnvelopes(
                        key.partialEnvelopes, key.partials.size()))
                    return false;
            }
        }
        const auto readTakeSetEnvelopes = [&](KeyVelocityTakes& takeSet) {
            const size_t count = std::min(
                takeSet.takes.size(),
                static_cast<size_t>(kMaximumVelocityTakesPerKey));
            for (size_t index = 0; index < count; ++index) {
                auto& take = takeSet.takes[index];
                if (!readPartialEnvelopes(
                        take.partialEnvelopes, take.partials.size()))
                    return false;
            }
            return true;
        };
        for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
            if (!readTakeSetEnvelopes(
                    profile.keyVelocityTakes[static_cast<size_t>(keyIndex)]))
                return false;
        }
        for (size_t micIndex = 0; micIndex < kMaxMicSlots; ++micIndex) {
            for (int keyIndex = 0; keyIndex < profile.numKeys; ++keyIndex) {
                if (!readTakeSetEnvelopes(profile.micKeyVelocityTakes[micIndex]
                        [static_cast<size_t>(keyIndex)]))
                    return false;
            }
        }
        for (auto& event : profile.sampleEventTakes) {
            if (event.hasTonalFeatures) {
                if (!readPartialEnvelopes(
                        event.tonalFeatures.partialEnvelopes,
                        event.tonalFeatures.partials.size()))
                    return false;
            } else {
                std::vector<PartialAmplitudeEnvelope> discarded;
                if (!readPartialEnvelopes(discarded, 0))
                    return false;
            }
        }
    }

    return in.good();
}

std::unique_ptr<InstrumentProfile> createDefaultPianoProfileStorage() {
    // Keep the full per-key/per-mic profile object off the Windows stack.
    // The profile now carries separate measurement Take stores as well as
    // per-microphone key models, so its inline footprint is intentionally larger.
    auto storage = std::make_unique<InstrumentProfile>();
    InstrumentProfile& p = *storage;
    p.name = "Default Acoustic Piano (Procedural)";
    p.manufacturer = "SampleFreeSynth";
    p.model = "Procedural v0.1";
    p.numKeys = kNumKeys;
    p.lowestMidiNote = kMidiNoteMin;
    p.overallConfidence = 0.6f;

    std::mt19937 rng(12345);
    std::uniform_real_distribution<float> detuneDist(-3.0f, 3.0f);

    for (int i = 0; i < kNumKeys; ++i) {
        int midi = kMidiNoteMin + i;
        auto& key = p.keys[static_cast<size_t>(i)];

        key.fundamentalHz = midiNoteToHz(midi);
        float t = static_cast<float>(i) / (kNumKeys - 1);
        key.inharmonicityB = 0.0004f * std::exp(-3.5f * t) + 0.00002f;

        if (midi < 30) key.numStrings = 1;
        else if (midi < 50) key.numStrings = 2;
        else key.numStrings = 3;

        for (int s = 0; s < key.numStrings; ++s) {
            key.stringDetuneCents[s] = (s == 0) ? 0.0f : detuneDist(rng);
        }

        const int nPartials = (midi < 60) ? 32 : 24;
        key.partials.resize(static_cast<size_t>(nPartials));
        for (int n = 1; n <= nPartials; ++n) {
            Partial& pr = key.partials[static_cast<size_t>(n - 1)];
            pr.frequencyRatio = inharmonicPartialFreq(1.0f, key.inharmonicityB, n);
            const float harmonic = static_cast<float>(n);
            const float brightness = 1.0f - 0.4f * t;
            // A 1/n spectrum with every partial starting at zero phase is
            // strongly buzzy and resembles an electronic organ more than a
            // piano. Use a steeper spectral slope, progressive high-partial
            // roll-off, and deterministic phase dispersion for this explicitly
            // procedural fallback. Measured presets continue to use measured
            // amplitudes, phases, and damping without this approximation.
            const float spectralShape =
                std::pow(harmonic, -1.30f) *
                std::exp(-0.030f * (harmonic - 1.0f) *
                         (0.55f + 0.70f * t));
            pr.amplitude = brightness * spectralShape *
                (0.92f + 0.08f * std::sin(harmonic * 0.73f + t));
            pr.phase = std::remainder(
                0.17f * harmonic * harmonic +
                0.013f * static_cast<float>(midi) * harmonic,
                kTwoPi);
            pr.decayRate = 0.8f +
                (0.18f + 0.10f * t) * harmonic + 1.5f * t;
            pr.confidence = 0.7f;
        }

        key.decay.numStages = 3;
        key.decay.stages[0] = {0.0f,  4.0f + 8.0f * t};
        key.decay.stages[1] = {0.15f, 1.2f + 1.5f * t};
        key.decay.stages[2] = {1.5f,  0.4f + 0.3f * t};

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
        {85.0f,  0.15f, 12.0f, 0.8f},
        {180.0f, 0.10f, 15.0f, 1.2f},
        {320.0f, 0.08f, 18.0f, 1.5f},
        {480.0f, 0.05f, 20.0f, 2.0f}
    };

    p.pedal.sympatheticGain = 0.35f;
    p.stereoWidth = 0.75f;
    p.roomSize = 0.25f;

    return storage;
}

InstrumentProfile createDefaultPianoProfile() {
    auto storage = createDefaultPianoProfileStorage();
    return std::move(*storage);
}

} // namespace sfs
