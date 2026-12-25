#pragma once

#include "Core/Types.hpp"
#include "Core/InstrumentProfile.hpp"
#include "AnalysisPipeline.hpp"
#include "WavLoader.hpp"
#include "KontaktMapper.hpp"
#include "SfzParser.hpp"
#include "ParallelAnalysis.hpp"
#include "Core/ThreadPool.hpp"
#include <string>
#include <vector>
#include <functional>
#include <memory>
#include <utility>
#include <atomic>
#include <map>
#include <set>
#include <stdexcept>
#include <thread>
#include <tuple>

namespace sfs {

inline MicSlot kontaktMicToSlot(KontaktMicPosition m) {
    switch (m) {
        case KontaktMicPosition::Close: return MicSlot::Close;
        case KontaktMicPosition::Player: return MicSlot::Player;
        case KontaktMicPosition::Room: return MicSlot::Room;
        case KontaktMicPosition::Ambient: return MicSlot::Ambient;
        case KontaktMicPosition::Medium: return MicSlot::Room;
        default: return MicSlot::Close;
    }
}

inline std::string measurementMicIdentity(const KontaktSampleRef& sample) {
    std::string identity = !sample.micName.empty()
        ? sample.micName
        : (!sample.micType.empty() ? sample.micType
            : (!sample.micPositionName.empty()
                ? sample.micPositionName : "Unidentified microphone"));
    if (!sample.micPositionName.empty())
        identity += " | position=" + sample.micPositionName;
    if (!sample.micOrientation.empty())
        identity += " | orientation=" + sample.micOrientation;
    if (sample.micDistanceMeters > 0.0f)
        identity += " | distance-m=" + std::to_string(sample.micDistanceMeters);
    if (sample.micDirectionMeasured) {
        identity += " | azimuth=" + std::to_string(sample.micAzimuthDegrees);
        identity += " | elevation=" + std::to_string(sample.micElevationDegrees);
    }
    return identity;
}

class MeasurementEngine {
public:
    using ProgressCallback = std::function<void(float, const std::string&, int)>;

    void setProgressCallback(ProgressCallback cb) { progressCb_ = std::move(cb); }
    // Reset before starting a new asynchronous measurement. The worker
    // method deliberately does not clear this flag on entry so a shutdown or
    // cancel request made just before the worker starts cannot be lost.
    void requestCancel() { cancel_.store(true, std::memory_order_release); }
    void resetCancel() { cancel_.store(false, std::memory_order_release); }
    bool cancellationRequested() const noexcept {
        return cancel_.load(std::memory_order_acquire);
    }
    std::string lastReport() const { return lastReport_; }

    KeyProfile analyzeNote(const float* samples, size_t numSamples,
                           float sampleRate, int midiNote) {
        float expectedF0 = midiNoteToHz(midiNote);
        auto result = AnalysisPipeline::analyze(samples, numSamples, sampleRate, expectedF0);
        KeyProfile key;
        key.fundamentalHz = result.fundamentalHz;
        key.inharmonicityB = result.inharmonicityB;
        key.partials = std::move(result.partials);
        key.decay = result.decay;
        key.residual = result.residual;
        key.attackTime = result.attackTime;
        key.confidence = result.confidence;
        key.releaseTime = 0.08f + 0.05f * (1.0f - static_cast<float>(midiNote - 21) / 87.0f);
        key.keyOffNoiseGain = 0.03f + 0.02f * result.percussiveEnergy;
        if (midiNote < 30) key.numStrings = 1;
        else if (midiNote < 50) key.numStrings = 2;
        else key.numStrings = 3;
        return key;
    }

    // Learn NoiseStatistics from a set of noise/release WAVs
    static MicBlendSettings defaultMicBlendForAvailability(
        bool hasClose, bool hasPlayer, bool hasRoom, bool hasAmbient) noexcept {
        MicBlendSettings blend{
            hasClose ? 0.65f : 0.0f,
            hasPlayer ? 0.15f : 0.0f,
            hasRoom ? 0.15f : 0.0f,
            hasAmbient ? 0.05f : 0.0f
        };
        if (blend.close + blend.player + blend.room + blend.ambient <= 1.0e-6f)
            blend = {1.0f, 0.0f, 0.0f, 0.0f};
        blend.normalize();
        return blend;
    }

    static NoiseStatistics learnNoiseFromSamples(const std::vector<KontaktSampleRef>& refs) {
        NoiseStatistics ns;
        if (refs.empty()) return ns;
        float eSum = 0, tiltSum = 0, atkSum = 0, decSum = 0;
        int n = 0;
        std::array<float, 8> bands{};
        for (const auto& r : refs) {
            auto wav = WavLoader::load(r.path);
            if (!wav.valid || wav.samples.size() < 64) continue;
            // RMS
            float e = 0;
            for (float s : wav.samples) e += s * s;
            e = std::sqrt(e / wav.samples.size());
            eSum += e;
            // crude attack: time to 90% peak
            float peak = 0;
            for (float s : wav.samples) peak = std::max(peak, std::abs(s));
            size_t atk = 0;
            for (; atk < wav.samples.size(); ++atk)
                if (std::abs(wav.samples[atk]) >= peak * 0.9f) break;
            atkSum += 1000.0f * atk / wav.sampleRate;
            // crude decay from second half energy ratio
            size_t mid = wav.samples.size() / 2;
            float e1 = 0, e2 = 0;
            for (size_t i = 0; i < mid; ++i) e1 += wav.samples[i] * wav.samples[i];
            for (size_t i = mid; i < wav.samples.size(); ++i) e2 += wav.samples[i] * wav.samples[i];
            e1 = std::sqrt(e1 / mid + 1e-12f);
            e2 = std::sqrt(e2 / (wav.samples.size() - mid) + 1e-12f);
            float dur = 0.5f * wav.samples.size() / wav.sampleRate;
            float rate = (e2 > 1e-8f && e1 > 1e-8f) ? -std::log(e2 / e1) / dur : 15.0f;
            decSum += clamp(rate, 1.0f, 80.0f);
            // very rough spectral tilt via zero-crossing density
            int zc = 0;
            for (size_t i = 1; i < wav.samples.size(); ++i)
                if ((wav.samples[i] >= 0) != (wav.samples[i-1] >= 0)) ++zc;
            float zcRate = static_cast<float>(zc) * wav.sampleRate / wav.samples.size();
            tiltSum += clamp(-1.0f - zcRate / 2000.0f, -8.0f, 0.0f);
            ++n;
        }
        if (n == 0) return ns;
        ns.energy = eSum / n;
        ns.spectralTilt = tiltSum / n;
        ns.attackMs = atkSum / n;
        ns.decayRate = decSum / n;
        ns.roughness = clamp(ns.energy * 2.0f, 0.0f, 1.0f);
        return ns;
    }

    static AcousticEventProfile learnEventFromSamples(
        const std::vector<KontaktSampleRef>& refs) {
        AcousticEventProfile aggregate;
        std::array<double, 8> bandSum{};
        std::array<double, 8> bandDecaySum{};
        size_t bandDecayCount = 0;
        double onset = 0.0;
        double duration = 0.0;
        double peak = 0.0;
        double rms = 0.0;
        double centroid = 0.0;
        double decay = 0.0;
        double transientness = 0.0;
        size_t measuredCount = 0;
        for (const auto& ref : refs) {
            const WavData audio = WavLoader::load(ref.path);
            if (!audio.valid || audio.samples.size() < 128)
                continue;
            const auto event = AnalysisPipeline::analyzeEvent(
                audio.samples.data(), audio.samples.size(),
                static_cast<float>(audio.sampleRate));
            if (!event.measured)
                continue;
            onset += event.onsetDelayMs;
            duration += event.durationMs;
            peak += event.peakLevel;
            rms += event.rmsLevel;
            centroid += event.spectralCentroidHz;
            decay += event.decayRate;
            transientness += event.transientness;
            for (size_t band = 0; band < bandSum.size(); ++band)
                bandSum[band] += event.bandEnergy[band];
            if (event.bandDecayMeasured) {
                for (size_t band = 0; band < bandDecaySum.size(); ++band)
                    bandDecaySum[band] += event.bandDecayRates[band];
                ++bandDecayCount;
            }
            ++measuredCount;
        }
        if (measuredCount == 0)
            return aggregate;
        const double inv = 1.0 / static_cast<double>(measuredCount);
        aggregate.measured = true;
        aggregate.onsetDelayMs = static_cast<float>(onset * inv);
        aggregate.durationMs = static_cast<float>(duration * inv);
        aggregate.peakLevel = static_cast<float>(peak * inv);
        aggregate.rmsLevel = static_cast<float>(rms * inv);
        aggregate.spectralCentroidHz = static_cast<float>(centroid * inv);
        aggregate.decayRate = static_cast<float>(decay * inv);
        aggregate.transientness = static_cast<float>(transientness * inv);
        for (size_t band = 0; band < bandSum.size(); ++band)
            aggregate.bandEnergy[band] =
                static_cast<float>(bandSum[band] * inv);
        if (bandDecayCount > 0) {
            const double inverseDecayCount = 1.0 /
                static_cast<double>(bandDecayCount);
            for (size_t band = 0; band < bandDecaySum.size(); ++band)
                aggregate.bandDecayRates[band] =
                    static_cast<float>(bandDecaySum[band] * inverseDecayCount);
            aggregate.bandDecayMeasured = true;
        }
        return aggregate;
    }

    static void appendVelocityTake(KeyVelocityTakes& key,
                                   const VelocityTakeProfile& take) {
        if (key.takes.size() >=
            static_cast<size_t>(std::numeric_limits<uint16_t>::max()))
            return;
        const auto index = static_cast<uint16_t>(key.takes.size());
        key.takes.push_back(take);
        if (!take.hasExplicitVelocityMapping)
            return;
        key.midiVelocityMap.resize(127);
        if (key.midiVelocityMap.size() != 127)
            key.midiVelocityMap.resize(127);
        if (key.midiVelocityMeasured.size() != 127)
            key.midiVelocityMeasured.assign(127, 0);
        const int low = std::clamp(take.midiVelocityMin, 1, 127);
        const int high = std::clamp(take.midiVelocityMax, low, 127);
        for (int velocity = low; velocity <= high; ++velocity) {
            auto& indices =
                key.midiVelocityMap[static_cast<size_t>(velocity - 1)];
            if (std::find(indices.begin(), indices.end(), index) == indices.end())
                indices.push_back(index);
            key.midiVelocityMeasured[static_cast<size_t>(velocity - 1)] = 1;
        }
    }

    static const char* micSlotName(MicSlot slot) noexcept {
        switch (slot) {
            case MicSlot::Close: return "Close";
            case MicSlot::Player: return "Player";
            case MicSlot::Room: return "Room";
            case MicSlot::Ambient: return "Ambient";
        }
        return "Unknown";
    }

    InstrumentProfile measureLibrary(const std::string& directory,
                                     const std::string& profileName = "Measured Multi-Mic") {
        lastReport_.clear();
        auto profileStorage = std::make_unique<InstrumentProfile>();
        InstrumentProfile& p = *profileStorage;
        p.name = profileName;
        p.manufacturer = "Measured (Kontakt multi-mic)";
        p.model = directory;
        p.numKeys = kNumKeys;
        p.lowestMidiNote = kMidiNoteMin;
        p.hasMicProfiles = true;
        p.formatVersion = "3.0";
        p.defaultMicBlend = {1.0f, 0.0f, 0.0f, 0.0f};

        report("Scan: " + directory);
        emitProgress_(0.0f, "Scanning...", 0);

        std::vector<KontaktSampleRef> allSamples;
        emitProgress_(0.01f, "Scanning SFZ mappings...", 0);
        auto sfzFiles = SfzParser::findSfzFiles(directory);
        emitProgress_(0.02f, "SFZ scan complete; scanning sample filenames...", 0);
        for (const auto& sfz : sfzFiles) {
            if (cancellationRequested())
                throw std::runtime_error("Measurement cancelled");
            auto regions = SfzParser::parse(sfz, directory);
            allSamples.insert(allSamples.end(), regions.begin(), regions.end());
            report("SFZ " + sfz + " → " + std::to_string(regions.size()));
        }
        if (cancellationRequested())
            throw std::runtime_error("Measurement cancelled");
        emitProgress_(0.03f, "Scanning sample filenames...", 0);
        auto named = KontaktMapper::scanLibrary(directory);
        emitProgress_(0.04f, "Sample filename scan complete.", 0);
        report("Filename scan → " + std::to_string(named.size()));
        if (allSamples.empty())
            allSamples = named;
        else
            KontaktMapper::mergeFilenameMetadata(allSamples, named);
        if (allSamples.empty()) {
            report("No usable WAV or SFZ regions found");
            throw std::runtime_error(
                "No usable WAV samples or SFZ regions were found in the selected library.");
        }

        // Separate dedicated event recordings from pitched sustain samples.
        std::vector<KontaktSampleRef> noiseRefs, releaseRefs, pedalRefs, hammerNoiseRefs;
        std::array<std::vector<KontaktSampleRef>, kNumAcousticEvents> eventRefs;
        for (const auto& sample : allSamples) {
            if (cancellationRequested())
                throw std::runtime_error("Measurement cancelled");
            const size_t keyPress = static_cast<size_t>(AcousticEventKind::KeyPress);
            const size_t keyRelease = static_cast<size_t>(AcousticEventKind::KeyRelease);
            const size_t hammer = static_cast<size_t>(AcousticEventKind::Hammer);
            const size_t action = static_cast<size_t>(AcousticEventKind::Action);
            const size_t damper = static_cast<size_t>(AcousticEventKind::Damper);
            const size_t pedalDown = static_cast<size_t>(AcousticEventKind::PedalDown);
            const size_t pedalUp = static_cast<size_t>(AcousticEventKind::PedalUp);
            const size_t mechanical = static_cast<size_t>(AcousticEventKind::Mechanical);
            switch (sample.articulation) {
                case KontaktArticulation::KeyPress:
                    eventRefs[keyPress].push_back(sample);
                    break;
                case KontaktArticulation::KeyRelease:
                case KontaktArticulation::Release:
                    eventRefs[keyRelease].push_back(sample);
                    releaseRefs.push_back(sample);
                    break;
                case KontaktArticulation::Hammer:
                    eventRefs[hammer].push_back(sample);
                    hammerNoiseRefs.push_back(sample);
                    break;
                case KontaktArticulation::Action:
                    eventRefs[action].push_back(sample);
                    break;
                case KontaktArticulation::Damper:
                    eventRefs[damper].push_back(sample);
                    pedalRefs.push_back(sample);
                    break;
                case KontaktArticulation::PedalDown:
                    eventRefs[pedalDown].push_back(sample);
                    pedalRefs.push_back(sample);
                    break;
                case KontaktArticulation::PedalUp:
                    eventRefs[pedalUp].push_back(sample);
                    pedalRefs.push_back(sample);
                    break;
                case KontaktArticulation::Pedal:
                case KontaktArticulation::SoftPedal:
                    eventRefs[pedalDown].push_back(sample);
                    pedalRefs.push_back(sample);
                    break;
                case KontaktArticulation::Noise: {
                    std::string low = sample.rawName;
                    for (char& c : low)
                        c = static_cast<char>(std::tolower(
                            static_cast<unsigned char>(c)));
                    if (low.find("hammer") != std::string::npos ||
                        low.find("knock") != std::string::npos) {
                        hammerNoiseRefs.push_back(sample);
                        eventRefs[hammer].push_back(sample);
                    } else if (low.find("pedal") != std::string::npos ||
                               low.find("damper") != std::string::npos) {
                        pedalRefs.push_back(sample);
                        eventRefs[mechanical].push_back(sample);
                    } else {
                        noiseRefs.push_back(sample);
                        eventRefs[mechanical].push_back(sample);
                    }
                    break;
                }
                default:
                    break;
            }
        }

        for (size_t eventIndex = 0; eventIndex < kNumAcousticEvents;
             ++eventIndex) {
            p.eventProfiles[eventIndex] =
                learnEventFromSamples(eventRefs[eventIndex]);
        }

        // Preserve every non-sustain recording as its own event Take. The
        // aggregate eventProfiles above remains useful to the renderer, while
        // this list retains source identity, exact mapping provenance and
        // optional pitched-tone features for later reconstruction.
        const auto eventTypeFor = [](const KontaktSampleRef& sample) {
            switch (sample.articulation) {
                case KontaktArticulation::KeyPress:
                    return SampleEventType::KeyPress;
                case KontaktArticulation::KeyRelease:
                case KontaktArticulation::Release:
                    return SampleEventType::KeyRelease;
                case KontaktArticulation::Hammer:
                    return SampleEventType::HammerAction;
                case KontaktArticulation::Action:
                    return SampleEventType::Action;
                case KontaktArticulation::Damper:
                    return SampleEventType::DamperAction;
                case KontaktArticulation::PedalDown:
                    return SampleEventType::PedalDown;
                case KontaktArticulation::PedalUp:
                    return SampleEventType::PedalUp;
                case KontaktArticulation::Pedal:
                    return SampleEventType::SustainPedal;
                case KontaktArticulation::SoftPedal:
                    return SampleEventType::SoftPedal;
                case KontaktArticulation::Staccato:
                    return SampleEventType::Staccato;
                case KontaktArticulation::Harmonic:
                    return SampleEventType::Harmonic;
                case KontaktArticulation::Noise: {
                    std::string label = sample.rawName;
                    for (char& c : label)
                        c = static_cast<char>(std::tolower(
                            static_cast<unsigned char>(c)));
                    if (label.find("hammer") != std::string::npos)
                        return SampleEventType::HammerAction;
                    if (label.find("damper") != std::string::npos)
                        return SampleEventType::DamperAction;
                    if (label.find("action") != std::string::npos)
                        return SampleEventType::Action;
                    if (label.find("pedal") != std::string::npos)
                        return SampleEventType::SustainPedal;
                    return SampleEventType::MechanicalNoise;
                }
                default:
                    return SampleEventType::Unknown;
            }
        };
        std::map<SampleEventType, uint32_t> eventTakeCounters;
        for (const auto& sample : allSamples) {
            if (cancellationRequested())
                throw std::runtime_error("Measurement cancelled");
            const SampleEventType eventType = eventTypeFor(sample);
            if (eventType == SampleEventType::Unknown)
                continue;

            SampleEventProfile event;
            event.eventType = eventType;
            event.midiNote = sample.midiNote >= 21 && sample.midiNote <= 108
                ? static_cast<int16_t>(sample.midiNote) : int16_t{-1};
            event.velocityMin = sample.velocityRangeKnown
                ? static_cast<uint8_t>(std::clamp(sample.midiVelocityMin, 1, 127))
                : uint8_t{1};
            event.velocityMax = sample.velocityRangeKnown
                ? static_cast<uint8_t>(std::clamp(sample.midiVelocityMax,
                    static_cast<int>(event.velocityMin), 127))
                : uint8_t{127};
            event.hasExplicitVelocityMapping =
                sample.hasExplicitVelocityMapping;
            event.hasVelocityHint = sample.hasVelocityHint;
            event.measuredVelocity =
                sample.velocityRangeKnown &&
                (sample.hasExplicitVelocityMapping || sample.hasVelocityHint)
                ? static_cast<uint8_t>(
                    (static_cast<int>(event.velocityMin) +
                     static_cast<int>(event.velocityMax)) / 2)
                : uint8_t{0};
            uint32_t& takeCounter = eventTakeCounters[eventType];
            event.takeIndex = static_cast<uint16_t>(
                std::min<uint32_t>(takeCounter++, 65535));
            event.roundRobinIndex = static_cast<uint16_t>(
                std::clamp(sample.roundRobin, 0, 65535));
            event.groupId = static_cast<uint32_t>(
                std::max(0, sample.groupId));
            event.microphone = kontaktMicToSlot(sample.mic);
            event.hasMicrophoneMapping =
                sample.mic != KontaktMicPosition::Unknown ||
                !sample.micName.empty() || !sample.micType.empty() ||
                !sample.micPositionName.empty() ||
                sample.micDirectionMeasured ||
                sample.micDistanceMeters > 0.0f;
            event.sourcePath = sample.path;

            const WavData wav = WavLoader::load(sample.path);
            if (wav.valid && wav.samples.size() >= 128) {
                event.audioFeatures = AnalysisPipeline::analyzeEvent(
                    wav.samples.data(), wav.samples.size(),
                    static_cast<float>(wav.sampleRate));
                event.hasAudioFeatures = event.audioFeatures.measured;
            }

            if (wav.valid && wav.samples.size() >= 1024 &&
                event.midiNote >= 21 && event.midiNote <= 108) {
                const float* left = wav.leftSamples.size() == wav.samples.size()
                    ? wav.leftSamples.data() : nullptr;
                const float* right = wav.rightSamples.size() == wav.samples.size()
                    ? wav.rightSamples.data() : nullptr;
                const auto tonal = AnalysisPipeline::analyze(
                    wav.samples.data(), wav.samples.size(),
                    static_cast<float>(wav.sampleRate),
                    midiNoteToHz(event.midiNote), left, right);
                if (!tonal.partials.empty() && tonal.confidence > 0.05f) {
                    auto& key = event.tonalFeatures;
                    key.fundamentalHz = tonal.fundamentalHz;
                    key.inharmonicityB = tonal.inharmonicityB;
                    key.partials = tonal.partials;
                    key.bodyModes = tonal.bodyModes;
                    key.decay = tonal.decay;
                    key.residual = tonal.residual;
                    key.attackTime = tonal.attackTime;
                    key.attackDelaySeconds = tonal.onsetDelayMs / 1000.0f;
                    key.frequencyBandDecayRates = tonal.bandDecayRates;
                    key.stereoPosition = tonal.stereoPan;
                    key.stereoWidth = tonal.stereoWidth;
                    key.hasStereoMeasurement = tonal.stereoMeasured;
                    key.releaseTime = tonal.releaseTime;
                    key.keyOffNoiseGain = 0.03f + 0.02f * tonal.percussiveEnergy;
                    key.confidence = tonal.confidence;
                    key.numStrings = event.midiNote < 30 ? 1
                        : (event.midiNote < 50 ? 2 : 3);
                    event.hasTonalFeatures = true;
                }
            }
            p.sampleEventTakes.push_back(std::move(event));
        }

        // Collect metadata declared by sample names/folders or SFZ opcodes.
        std::map<std::string, MicrophoneProfile> microphoneDescriptors;
        for (const auto& sample : allSamples) {
            const bool hasMicEvidence =
                sample.mic != KontaktMicPosition::Unknown ||
                !sample.micName.empty() || !sample.micType.empty() ||
                !sample.micPositionName.empty() ||
                !sample.micOrientation.empty() ||
                sample.micDistanceMeters > 0.0f ||
                sample.micDirectionMeasured;
            if (!hasMicEvidence)
                continue;
            const MicSlot slot = kontaktMicToSlot(sample.mic);
            const std::string identity = measurementMicIdentity(sample);
            auto& descriptor = microphoneDescriptors[identity];
            descriptor.name = identity;
            if (descriptor.microphoneType.empty())
                descriptor.microphoneType = sample.micType;
            if (descriptor.position.empty()) {
                if (!sample.micPositionName.empty())
                    descriptor.position = sample.micPositionName;
                else if (sample.mic != KontaktMicPosition::Unknown)
                    descriptor.position = micSlotName(slot);
            }
            if (descriptor.orientation.empty())
                descriptor.orientation = sample.micOrientation;
            if (descriptor.distanceMeters <= 0.0f &&
                sample.micDistanceMeters > 0.0f)
                descriptor.distanceMeters = sample.micDistanceMeters;
            if (sample.micDirectionMeasured &&
                !descriptor.directionMeasured) {
                descriptor.azimuthDegrees = sample.micAzimuthDegrees;
                descriptor.elevationDegrees = sample.micElevationDegrees;
                descriptor.directionMeasured = true;
            }
        }

        // Learn noise models
        if (!hammerNoiseRefs.empty()) {
            p.hammerNoise = learnNoiseFromSamples(hammerNoiseRefs);
            report("Learned hammer noise from " + std::to_string(hammerNoiseRefs.size()) + " samples");
            p.hasLearnedNoise = true;
        }
        if (!pedalRefs.empty()) {
            p.pedalNoise = learnNoiseFromSamples(pedalRefs);
            report("Learned pedal noise from " + std::to_string(pedalRefs.size()) + " samples");
            p.hasLearnedNoise = true;
        }
        if (!releaseRefs.empty()) {
            p.keyOffNoise = learnNoiseFromSamples(releaseRefs);
            report("Learned key-off noise from " + std::to_string(releaseRefs.size()) + " samples");
            p.hasLearnedNoise = true;
        }
        if (!noiseRefs.empty()) {
            p.generalMechNoise = learnNoiseFromSamples(noiseRefs);
            report("Learned general mech noise from " + std::to_string(noiseRefs.size()) + " samples");
            p.hasLearnedNoise = true;
        }

        // Group sustain samples by note AND mic
        // map: midi -> micSlot -> samples
        std::map<int, std::map<MicSlot, std::vector<KontaktSampleRef>>> byNoteMic;
        for (const auto& s : allSamples) {
            if (cancellationRequested())
                throw std::runtime_error("Measurement cancelled");
            if (s.midiNote < 21 || s.midiNote > 108) continue;
            if (s.articulation == KontaktArticulation::Noise ||
                s.articulation == KontaktArticulation::Release ||
                s.articulation == KontaktArticulation::KeyPress ||
                s.articulation == KontaktArticulation::KeyRelease ||
                s.articulation == KontaktArticulation::Hammer ||
                s.articulation == KontaktArticulation::Action ||
                s.articulation == KontaktArticulation::Damper ||
                s.articulation == KontaktArticulation::PedalDown ||
                s.articulation == KontaktArticulation::PedalUp ||
                s.articulation == KontaktArticulation::Pedal ||
                s.articulation == KontaktArticulation::SoftPedal ||
                s.articulation == KontaktArticulation::Staccato)
                continue;
            MicSlot slot = kontaktMicToSlot(s.mic);
            byNoteMic[s.midiNote][slot].push_back(s);
        }

        // ---- Parallel analysis jobs ----
        std::vector<ParallelNoteJob> jobs;
        jobs.reserve(256);
        for (auto& [midi, mics] : byNoteMic) {
            for (auto& [slot, vec] : mics) {
                for (const auto& ref : vec) {
                    ParallelNoteJob j;
                    j.midiNote = midi;
                    j.mic = slot;
                    j.path = ref.path;
                    j.midiVelocityMin = ref.midiVelocityMin;
                    j.midiVelocityMax = ref.midiVelocityMax;
                    j.velocityRangeKnown = ref.velocityRangeKnown;
                    j.hasExplicitVelocityMapping = ref.hasExplicitVelocityMapping;
                    j.hasVelocityHint = ref.hasVelocityHint;
                    j.roundRobinIndex = ref.roundRobin;
                    j.groupId = ref.groupId;
                    j.takeId = !ref.takeId.empty() ? ref.takeId : ref.rawName;
                    j.micName = (
                        !ref.micName.empty() || !ref.micType.empty() ||
                        !ref.micPositionName.empty() || !ref.micOrientation.empty() ||
                        ref.micDistanceMeters > 0.0f || ref.micDirectionMeasured)
                        ? measurementMicIdentity(ref) : std::string{};
                    j.explicitMicDelayMs = ref.explicitMicDelayMs;
                    j.micAzimuthDegrees = ref.micAzimuthDegrees;
                    j.micElevationDegrees = ref.micElevationDegrees;
                    j.micDirectionMeasured = ref.micDirectionMeasured;
                    if (j.micName.empty() && ref.micDirectionMeasured)
                        j.micName = "Unidentified microphone";
                    j.velocityCenter = j.velocityRangeKnown
                        ? 0.5f * static_cast<float>(
                            j.midiVelocityMin + j.midiVelocityMax) / 127.0f
                        : clamp(0.5f * (ref.velocityMin + ref.velocityMax),
                                0.0f, 1.0f);
                    jobs.push_back(std::move(j));
                }
            }
        }
        if (jobs.empty()) {
            report("No playable sustain samples with valid MIDI mappings");
            throw std::runtime_error(
                "No playable sustain samples with valid MIDI note mappings were found.");
        }

        report("Parallel jobs: " + std::to_string(jobs.size()));
        const size_t hardwareThreads = std::max<size_t>(
            1, std::thread::hardware_concurrency());
        // Bound analysis fan-out: some workstations report hundreds of
        // hardware threads, but decoding and spectral transforms are memory
        // bandwidth bound and do not benefit from spawning one worker per core.
        const size_t analysisWorkers = std::min<size_t>(
            8, hardwareThreads > 1 ? hardwareThreads - 1 : 1);
        ThreadPool analysisPool(analysisWorkers);
        auto results = runParallelAnalysis(jobs, analysisPool, &cancel_,
            [this](float frac, const std::string& msg) {
                emitProgress_(0.05f + 0.9f * frac, msg, 0);
            });
        if (cancellationRequested()) {
            report("Measurement cancelled by user");
            throw std::runtime_error("Measurement cancelled");
        }

        // Aggregate: best score per (midi, mic), then blend mics into primary keys
        // map key: midi * 10 + micSlot
        std::map<int, std::map<MicSlot, KeyProfile>> bestPerNoteMic;
        std::map<int, std::map<MicSlot, float>> scorePer;
        std::map<int, std::map<MicSlot, int>> layerCount;

        struct MicAccum {
            double stereoPan = 0.0;
            double stereoWidth = 0.0;
            double channelCorrelation = 0.0;
            size_t stereoCount = 0;
            int slot = 0;
        };
        struct MatchedMicSample {
            std::array<double, 16> spectralEnergy{};
            double onsetDelayMs = 0.0;
            double explicitDelayMs = 0.0;
            size_t onsetCount = 0;
            size_t explicitDelayCount = 0;
            int slot = 0;
        };
        using TakeMatchKey = std::tuple<int, int, int, int, int>;
        std::map<std::string, MicAccum> micAccum;
        std::map<TakeMatchKey, std::map<std::string, MatchedMicSample>>
            matchedMicGroups;

        for (auto& r : results) {
            // An unidentified source can still provide its per-Take stereo
            // metrics, but must not become a fabricated "Close" microphone.
            if (!r.ok)
                continue;
            if (!r.take.micName.empty()) {
                const std::string micIdentity = r.take.micName;

                // Compare microphone coloration and relative timing only between
                // matching key/velocity/RR/group recordings. This prevents one
                // mic's low-note energy from being misread as frequency response.
                const TakeMatchKey matchKey{
                    r.midiNote,
                    r.take.midiVelocityMin,
                    r.take.midiVelocityMax,
                    r.take.roundRobinIndex,
                    r.take.groupId
                };
                auto& matched = matchedMicGroups[matchKey][micIdentity];
                matched.slot = static_cast<int>(r.mic);
                matched.onsetDelayMs += r.take.attackDelayMs;
                ++matched.onsetCount;
                if (std::abs(r.take.explicitMicDelayMs) > 1.0e-6f) {
                    matched.explicitDelayMs += r.take.explicitMicDelayMs;
                    ++matched.explicitDelayCount;
                }
                for (size_t band = 0; band < matched.spectralEnergy.size(); ++band)
                    matched.spectralEnergy[band] +=
                        std::max(0.0f, r.take.spectralBandEnergy[band]);
    
                auto& mic = micAccum[micIdentity];
                mic.slot = static_cast<int>(r.mic);
                if (r.take.stereoMeasured) {
                    mic.stereoPan += r.take.stereoPan;
                    mic.stereoWidth += r.take.stereoWidth;
                    mic.channelCorrelation += r.take.channelCorrelation;
                    ++mic.stereoCount;
                }
                }
            auto& cur = bestPerNoteMic[r.midiNote][r.mic];
            auto& sc = scorePer[r.midiNote][r.mic];
            auto& lc = layerCount[r.midiNote][r.mic];
            if (r.score > sc || cur.partials.empty()) {
                // average B/attack across layers later
                if (!cur.partials.empty()) {
                    cur.inharmonicityB = 0.5f * (cur.inharmonicityB + r.key.inharmonicityB);
                    cur.attackTime = 0.5f * (cur.attackTime + r.key.attackTime);
                    if (r.key.partials.size() > cur.partials.size())
                        cur.partials = r.key.partials;
                    if (r.key.bodyModes.size() > cur.bodyModes.size())
                        cur.bodyModes = r.key.bodyModes;
                    cur.confidence = std::max(cur.confidence, r.key.confidence);
                } else {
                    cur = r.key;
                }
                sc = r.score;
            } else {
                cur.inharmonicityB = 0.5f * (cur.inharmonicityB + r.key.inharmonicityB);
                cur.attackTime = 0.5f * (cur.attackTime + r.key.attackTime);
                cur.confidence = std::min(0.98f, cur.confidence + 0.02f);
            }
            ++lc;
            if (p.hasLearnedNoise)
                cur.keyOffNoiseGain = std::max(cur.keyOffNoiseGain, p.keyOffNoise.energy * 0.5f);
        }

        float confSum = 0;
        int confCount = 0;

        for (auto& [midi, mics] : bestPerNoteMic) {
            KeyProfile blended;
            blended.confidence = 0;
            float blendWeightSum = 0;
            for (auto& [slot, best] : mics) {
                if (best.confidence <= 0.05f) continue;
                p.getMicKey(slot, midi) = best;

                float w = 0.25f;
                if (slot == MicSlot::Close) w = 1.0f;
                else if (slot == MicSlot::Player) w = 0.6f;
                else if (slot == MicSlot::Room) w = 0.35f;
                else w = 0.2f;

                if (blended.partials.empty()) {
                    blended = best;
                    blendWeightSum = w;
                } else {
                    blended.inharmonicityB =
                        (blended.inharmonicityB * blendWeightSum + best.inharmonicityB * w)
                        / (blendWeightSum + w);
                    if (best.partials.size() > blended.partials.size()) {
                        blended.partials = best.partials;
                    } else {
                        for (auto& pr : blended.partials)
                            pr.amplitude = pr.amplitude * 0.85f + 0.15f * w;
                    }
                    if (best.bodyModes.size() > blended.bodyModes.size())
                        blended.bodyModes = best.bodyModes;
                    blended.confidence = std::max(blended.confidence, best.confidence);
                    blendWeightSum += w;
                }
            }
            if (blended.confidence > 0.05f) {
                int idx = midi - kMidiNoteMin;
                if (idx >= 0 && idx < kNumKeys) {
                    p.keys[static_cast<size_t>(idx)] = blended;
                    confSum += blended.confidence;
                    ++confCount;
                }
            }
        }

        // Preserve each independent sample take and build a complete
        // 1..127 lookup map only where the source library actually declares
        // its MIDI velocity region. Round robins remain separate indices.
        for (const auto& result : results) {
            if (!result.ok)
                continue;
            const size_t keyIndex =
                static_cast<size_t>(result.midiNote - kMidiNoteMin);
            const size_t micIndex = static_cast<size_t>(result.mic);
            if (keyIndex >= kNumKeys || micIndex >= kMaxMicSlots)
                continue;
            appendVelocityTake(p.micKeyVelocityTakes[micIndex][keyIndex],
                               result.take);
            appendVelocityTake(p.keyVelocityTakes[keyIndex], result.take);
        }
        // Explicit sample mappings cover their integer MIDI range. Any holes
        // resolve to the nearest measured layer, while the measured flags stay
        // false so downstream tools can distinguish fallback from coverage.
        for (auto& takeSet : p.keyVelocityTakes)
            takeSet.completeMissingVelocities();
        for (auto& micTakes : p.micKeyVelocityTakes) {
            for (auto& takeSet : micTakes)
                takeSet.completeMissingVelocities();
        }

        // Publish measured microphone geometry and relative response. Only
        // explicit metadata identifies mic make, orientation or distance;
        // spectral response and latency are paired estimates from matching
        // recordings, not an anechoic calibration.
        for (auto& [name, descriptor] : microphoneDescriptors) {
            const auto micInfo = micAccum.find(name);
            if (micInfo != micAccum.end() && micInfo->second.stereoCount > 0) {
                const auto& mic = micInfo->second;
                const double inverseCount = 1.0 / mic.stereoCount;
                descriptor.stereoPan =
                    static_cast<float>(mic.stereoPan * inverseCount);
                descriptor.stereoWidth =
                    static_cast<float>(mic.stereoWidth * inverseCount);
                descriptor.channelCorrelation =
                    static_cast<float>(mic.channelCorrelation * inverseCount);
            }

            std::array<double, 16> responseDbSum{};
            size_t responseGroupCount = 0;
            double relativeDelaySum = 0.0;
            size_t relativeDelayCount = 0;

            for (const auto& [matchKey, group] : matchedMicGroups) {
                const auto target = group.find(name);
                if (target == group.end() || group.empty())
                    continue;

                auto reference = group.begin();
                for (auto candidate = group.begin(); candidate != group.end();
                     ++candidate) {
                    if (candidate->second.slot ==
                        static_cast<int>(MicSlot::Close)) {
                        reference = candidate;
                        break;
                    }
                }
                const auto& targetSample = target->second;
                const auto& referenceSample = reference->second;
                // A relative offset/response cannot be calibrated from a
                // lone microphone. Leave its measurement flags false.
                if (group.size() < 2 ||
                    targetSample.onsetCount == 0 ||
                    referenceSample.onsetCount == 0)
                    continue;

                const double targetOnset =
                    targetSample.onsetDelayMs / targetSample.onsetCount;
                const double referenceOnset =
                    referenceSample.onsetDelayMs / referenceSample.onsetCount;
                double targetDelay = targetOnset;
                double referenceDelay = referenceOnset;
                if (targetSample.explicitDelayCount > 0 &&
                    referenceSample.explicitDelayCount > 0) {
                    targetDelay = targetSample.explicitDelayMs /
                                  targetSample.explicitDelayCount;
                    referenceDelay = referenceSample.explicitDelayMs /
                                     referenceSample.explicitDelayCount;
                }
                relativeDelaySum += targetDelay - referenceDelay;
                ++relativeDelayCount;

                if (target != reference) {
                    double targetTotal = 0.0;
                    double referenceTotal = 0.0;
                    for (size_t band = 0; band < responseDbSum.size(); ++band) {
                        targetTotal += targetSample.spectralEnergy[band];
                        referenceTotal += referenceSample.spectralEnergy[band];
                    }
                    if (targetTotal > 1.0e-18 && referenceTotal > 1.0e-18) {
                        for (size_t band = 0; band < responseDbSum.size(); ++band) {
                            const double targetNormalized =
                                targetSample.spectralEnergy[band] / targetTotal;
                            const double referenceNormalized =
                                referenceSample.spectralEnergy[band] / referenceTotal;
                            const double ratio = (targetNormalized + 1.0e-12) /
                                                 (referenceNormalized + 1.0e-12);
                            responseDbSum[band] +=
                                10.0 * std::log10(ratio);
                        }
                        ++responseGroupCount;
                    }
                } else if (targetSample.slot ==
                               static_cast<int>(MicSlot::Close) &&
                           group.size() > 1) {
                    // The reference channel is defined as 0 dB relative only
                    // when another microphone from the same take exists.
                    ++responseGroupCount;
                }
            }

            if (relativeDelayCount > 0) {
                descriptor.relativeDelayMs = static_cast<float>(
                    relativeDelaySum / relativeDelayCount);
                descriptor.relativeDelayMeasured = true;
            }
            if (responseGroupCount > 0) {
                for (size_t band = 0; band < responseDbSum.size(); ++band) {
                    descriptor.frequencyResponseDb[band] = clamp(
                        static_cast<float>(responseDbSum[band] /
                                           responseGroupCount),
                        -80.0f, 24.0f);
                }
                descriptor.frequencyResponseMeasured = true;
            }
            p.microphones.push_back(descriptor);
        }

        if (confCount == 0) {
            report("No audio samples produced a valid pitch/partial analysis");
            throw std::runtime_error(
                "The selected library was scanned, but no valid note analyses could be produced.");
        }
        p.overallConfidence = confSum / static_cast<float>(confCount);

        // Auto default blend based on which mics exist
        bool hasClose = false, hasRoom = false, hasPlayer = false, hasAmb = false;
        for (int i = 0; i < kNumKeys; ++i) {
            if (!p.micKeys[0][i].partials.empty()) hasClose = true;
            if (!p.micKeys[1][i].partials.empty()) hasPlayer = true;
            if (!p.micKeys[2][i].partials.empty()) hasRoom = true;
            if (!p.micKeys[3][i].partials.empty()) hasAmb = true;
        }
        p.defaultMicBlend =
            defaultMicBlendForAvailability(hasClose, hasPlayer, hasRoom, hasAmb);

        auto def = createDefaultPianoProfileStorage();
        for (int i = 0; i < kNumKeys; ++i) {
            if (p.keys[static_cast<size_t>(i)].partials.empty()) {
                p.keys[static_cast<size_t>(i)] = def->keys[static_cast<size_t>(i)];
                p.keys[static_cast<size_t>(i)].confidence *= 0.3f;
            }
        }

        report("Keys: " + std::to_string(confCount) +
               " mics C/P/R/A: " + std::to_string(hasClose) + "/" +
               std::to_string(hasPlayer) + "/" + std::to_string(hasRoom) + "/" +
               std::to_string(hasAmb) +
               " learnedNoise=" + std::to_string(p.hasLearnedNoise));
        if (cancellationRequested())
            throw std::runtime_error("Measurement cancelled");
        emitProgress_(1.0f, "Done – multi-mic profile", confCount);
        return std::move(p);
    }

private:
    // UI progress is advisory and must never change measurement success,
    // cancellation, or result ownership semantics.
    void emitProgress_(float progress, const std::string& status,
                       int keysCompleted) noexcept {
        if (!progressCb_) return;
        try {
            progressCb_(progress, status, keysCompleted);
        } catch (...) {
            // Keep all callback sites (scan, parallel analysis, completion)
            // consistent: caller notification failures are non-fatal.
        }
    }

    void report(const std::string& line) {
        lastReport_ += line + "\n";
        if (lastReport_.size() > 10000)
            lastReport_ = lastReport_.substr(lastReport_.size() - 7000);
    }
    ProgressCallback progressCb_;
    std::atomic<bool> cancel_{false};
    std::string lastReport_;
};

} // namespace sfs
