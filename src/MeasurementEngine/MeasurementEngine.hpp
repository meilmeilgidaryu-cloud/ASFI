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
        key.attackDelaySeconds = result.onsetDelaySeconds;
        key.frequencyBandDecayRates = result.frequencyBandDecayRates;
        key.bodyModes = result.resonanceModes;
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
        if (allSamples.empty()) allSamples = named;
        else {
            std::set<std::string> have;
            for (const auto& s : allSamples) have.insert(s.path);
            for (const auto& s : named)
                if (!have.count(s.path)) allSamples.push_back(s);
        }
        if (allSamples.empty()) {
            report("No usable WAV or SFZ regions found");
            throw std::runtime_error(
                "No usable WAV samples or SFZ regions were found in the selected library.");
        }

        // Separate noise / release / pedal dedicated samples
        std::vector<KontaktSampleRef> noiseRefs, releaseRefs, pedalRefs, hammerNoiseRefs;
        for (const auto& s : allSamples) {
            if (cancellationRequested())
                throw std::runtime_error("Measurement cancelled");
            if (s.articulation == KontaktArticulation::Noise) {
                std::string low = s.rawName;
                for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (low.find("hammer") != std::string::npos || low.find("knock") != std::string::npos)
                    hammerNoiseRefs.push_back(s);
                else if (low.find("pedal") != std::string::npos)
                    pedalRefs.push_back(s);
                else
                    noiseRefs.push_back(s);
            } else if (s.articulation == KontaktArticulation::Release)
                releaseRefs.push_back(s);
            else if (s.articulation == KontaktArticulation::Pedal ||
                     s.articulation == KontaktArticulation::SoftPedal)
                pedalRefs.push_back(s);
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

        // Keep every non-sustain event as an independent measurement record.
        // The source audio is analyzed to features only; PCM is not retained.
        const auto eventTypeFor = [](const KontaktSampleRef& sample) {
            if (sample.articulation == KontaktArticulation::Release)
                return SampleEventType::NoteRelease;
            if (sample.articulation == KontaktArticulation::Pedal) {
                std::string label = sample.rawName;
                for (char& c : label)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (label.find("damper") != std::string::npos)
                    return SampleEventType::DamperAction;
                return SampleEventType::SustainPedal;
            }
            if (sample.articulation == KontaktArticulation::SoftPedal)
                return SampleEventType::SoftPedal;
            if (sample.articulation == KontaktArticulation::Staccato)
                return SampleEventType::Staccato;
            if (sample.articulation == KontaktArticulation::Harmonic)
                return SampleEventType::Harmonic;
            if (sample.articulation == KontaktArticulation::Noise) {
                std::string label = sample.rawName;
                for (char& c : label)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (label.find("hammer") != std::string::npos ||
                    label.find("knock") != std::string::npos)
                    return SampleEventType::HammerAction;
                if (label.find("damper") != std::string::npos)
                    return SampleEventType::DamperAction;
                if (label.find("pedal") != std::string::npos ||
                    label.find("sustain") != std::string::npos)
                    return SampleEventType::SustainPedal;
                return SampleEventType::MechanicalNoise;
            }
            return SampleEventType::Unknown;
        };
        const auto toMidiVelocity = [](float normalized) {
            const int value = static_cast<int>(
                std::lround(clamp(normalized, 0.0f, 1.0f) * 127.0f));
            return static_cast<uint8_t>(std::clamp(value, 1, 127));
        };
        std::map<std::tuple<int, int, int, int>, uint16_t> eventTakeCounters;
        for (const auto& sample : allSamples) {
            if (cancellationRequested())
                throw std::runtime_error("Measurement cancelled");
            const SampleEventType eventType = eventTypeFor(sample);
            if (eventType == SampleEventType::Unknown)
                continue;

            SampleEventProfile event;
            event.eventType = eventType;
            event.midiNote = static_cast<int16_t>(sample.midiNote);
            event.velocityMin = sample.hasVelocityMapping
                ? toMidiVelocity(sample.velocityMin) : 1;
            event.velocityMax = sample.hasVelocityMapping
                ? toMidiVelocity(sample.velocityMax) : 127;
            if (event.velocityMax < event.velocityMin)
                std::swap(event.velocityMin, event.velocityMax);
            event.measuredVelocity = sample.hasVelocityMapping
                ? toMidiVelocity(0.5f * (sample.velocityMin + sample.velocityMax))
                : 0;
            event.hasExplicitVelocityMapping = sample.hasExplicitVelocityMapping;
            event.hasVelocityHint = sample.hasVelocityMapping &&
                                    !sample.hasExplicitVelocityMapping;
            event.microphone = kontaktMicToSlot(sample.mic);
            event.hasMicrophoneMapping = sample.mic != KontaktMicPosition::Unknown;
            const auto eventKey = std::make_tuple(
                static_cast<int>(eventType), sample.midiNote,
                static_cast<int>(event.measuredVelocity),
                static_cast<int>(kontaktMicToSlot(sample.mic)));
            event.takeIndex = eventTakeCounters[eventKey]++;
            event.roundRobinIndex = static_cast<uint16_t>(
                std::clamp(sample.roundRobin, 0, 65535));
            event.groupId = static_cast<uint32_t>(
                std::max(sample.groupId, 0));
            event.sourcePath = sample.path;
            event.audioFeatures = learnNoiseFromSamples(
                std::vector<KontaktSampleRef>{sample});
            if (sample.midiNote >= 21 && sample.midiNote <= 108) {
                const WavData eventAudio = WavLoader::load(sample.path);
                if (eventAudio.valid && eventAudio.samples.size() >= 1024) {
                    const auto analysis = AnalysisPipeline::analyze(
                        eventAudio.samples.data(), eventAudio.samples.size(),
                        static_cast<float>(eventAudio.sampleRate),
                        midiNoteToHz(sample.midiNote));
                    if (analysis.confidence > 0.05f &&
                        !analysis.partials.empty()) {
                        event.hasTonalFeatures = true;
                        auto& tonal = event.tonalFeatures;
                        tonal.fundamentalHz = analysis.fundamentalHz;
                        tonal.inharmonicityB = analysis.inharmonicityB;
                        tonal.partials = analysis.partials;
                        tonal.decay = analysis.decay;
                        tonal.residual = analysis.residual;
                        tonal.attackTime = analysis.attackTime;
                        tonal.attackDelaySeconds = analysis.onsetDelaySeconds;
                        tonal.frequencyBandDecayRates =
                            analysis.frequencyBandDecayRates;
                        tonal.bodyModes = analysis.resonanceModes;
                        eventAudio.applyStereoFeatures(tonal);
                        tonal.confidence = analysis.confidence;
                        if (sample.midiNote < 30) tonal.numStrings = 1;
                        else if (sample.midiNote < 50) tonal.numStrings = 2;
                        else tonal.numStrings = 3;
                    }
                }
            }
            p.eventProfiles.push_back(std::move(event));
        }
        if (!p.eventProfiles.empty()) {
            report("Retained event measurements: " +
                   std::to_string(p.eventProfiles.size()));
        }

        // Group sustain samples by note AND mic
        // map: midi -> micSlot -> samples
        std::map<int, std::map<MicSlot, std::vector<KontaktSampleRef>>> byNoteMic;
        for (const auto& s : allSamples) {
            if (cancellationRequested())
                throw std::runtime_error("Measurement cancelled");
            if (s.midiNote < 21 || s.midiNote > 108) continue;
            if (s.articulation == KontaktArticulation::Noise) continue;
            if (s.articulation == KontaktArticulation::Release) continue;
            if (s.articulation == KontaktArticulation::Pedal) continue;
            if (s.articulation == KontaktArticulation::SoftPedal) continue;
            if (s.articulation == KontaktArticulation::Staccato) continue;
            MicSlot slot = kontaktMicToSlot(s.mic);
            byNoteMic[s.midiNote][slot].push_back(s);
        }

        // ---- Parallel analysis jobs ----
        std::vector<ParallelNoteJob> jobs;
        jobs.reserve(256);
        std::map<std::tuple<int, int, int>, uint16_t> takeCounters;
        for (auto& [midi, mics] : byNoteMic) {
            for (auto& [slot, vec] : mics) {
                // Do not rewrite source-provided lovel/hivel bounds. A filename-derived
                // center remains a hint; the original per-file bounds are retained.
                for (const auto& ref : vec) {
                    ParallelNoteJob j;
                    j.midiNote = midi;
                    j.mic = slot;
                    j.hasMicrophoneMapping = ref.mic != KontaktMicPosition::Unknown;
                    j.path = ref.path;
                    j.velocityCenter = 0.5f * (ref.velocityMin + ref.velocityMax);
                    j.velocityMin = ref.hasVelocityMapping
                        ? toMidiVelocity(ref.velocityMin) : 1;
                    j.velocityMax = ref.hasVelocityMapping
                        ? toMidiVelocity(ref.velocityMax) : 127;
                    if (j.velocityMax < j.velocityMin)
                        std::swap(j.velocityMin, j.velocityMax);
                    j.measuredVelocity = ref.hasVelocityMapping
                        ? toMidiVelocity(j.velocityCenter) : 0;
                    if (ref.hasVelocityMapping) {
                        j.measuredVelocity = static_cast<uint8_t>(std::clamp(
                            static_cast<int>(j.measuredVelocity),
                            static_cast<int>(j.velocityMin),
                            static_cast<int>(j.velocityMax)));
                    }
                    j.hasExplicitVelocityMapping = ref.hasExplicitVelocityMapping;
                    j.hasVelocityHint = ref.hasVelocityMapping &&
                                        !ref.hasExplicitVelocityMapping;
                    j.roundRobinIndex = static_cast<uint16_t>(
                        std::clamp(ref.roundRobin, 0, 65535));
                    j.groupId = static_cast<uint32_t>(std::max(ref.groupId, 0));
                    const auto takeKey = std::make_tuple(
                        midi, static_cast<int>(slot),
                        static_cast<int>(j.measuredVelocity));
                    j.takeIndex = takeCounters[takeKey]++;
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
        struct ResonanceObservation {
            ModalResonatorParams mode;
            uint32_t observations = 0;
        };
        std::vector<ResonanceObservation> resonanceObservations;
        std::array<double, kNumKeys> stereoPositionSums{};
        std::array<double, kNumKeys> stereoWidthSums{};
        std::array<uint32_t, kNumKeys> stereoCounts{};
        double totalStereoWidth = 0.0;
        uint32_t totalStereoCount = 0;

        for (auto& r : results) {
            if (!r.ok) continue;

            const int stereoKeyIndex = r.midiNote - p.lowestMidiNote;
            if (r.key.hasStereoMeasurement &&
                stereoKeyIndex >= 0 && stereoKeyIndex < p.numKeys) {
                stereoPositionSums[static_cast<size_t>(stereoKeyIndex)] +=
                    r.key.stereoPosition;
                stereoWidthSums[static_cast<size_t>(stereoKeyIndex)] +=
                    r.key.stereoWidth;
                ++stereoCounts[static_cast<size_t>(stereoKeyIndex)];
                totalStereoWidth += r.key.stereoWidth;
                ++totalStereoCount;
            }

            for (const auto& mode : r.key.bodyModes) {
                auto found = std::find_if(
                    resonanceObservations.begin(), resonanceObservations.end(),
                    [&](const ResonanceObservation& observation) {
                        return std::abs(observation.mode.frequency - mode.frequency) /
                            std::max(observation.mode.frequency, 1.0f) < 0.035f;
                    });
                if (found == resonanceObservations.end()) {
                    if (resonanceObservations.size() < 64)
                        resonanceObservations.push_back({mode, 1});
                } else {
                    const float count = static_cast<float>(found->observations);
                    const float nextCount = count + 1.0f;
                    found->mode.frequency =
                        (found->mode.frequency * count + mode.frequency) / nextCount;
                    found->mode.gain =
                        (found->mode.gain * count + mode.gain) / nextCount;
                    found->mode.q =
                        (found->mode.q * count + mode.q) / nextCount;
                    found->mode.decay =
                        (found->mode.decay * count + mode.decay) / nextCount;
                    ++found->observations;
                }
            }

            // Preserve each measured take at its actual MIDI velocity instead
            // of reducing all layers/takes to the legacy per-key summary.
            const int takeKeyIndex = r.midiNote - p.lowestMidiNote;
            if (takeKeyIndex >= 0 && takeKeyIndex < p.numKeys) {
                VelocityTakeProfile take;
                take.velocityMin = r.velocityMin;
                take.velocityMax = r.velocityMax;
                take.measuredVelocity = r.measuredVelocity;
                take.hasExplicitVelocityMapping = r.hasExplicitVelocityMapping;
                take.hasVelocityHint = r.hasVelocityHint;
                take.takeIndex = r.takeIndex;
                take.roundRobinIndex = r.roundRobinIndex;
                take.groupId = r.groupId;
                take.microphone = r.mic;
                take.hasMicrophoneMapping = r.hasMicrophoneMapping;
                take.sourcePath = r.sourcePath;
                take.parameters = r.key;
                p.velocityTakes[static_cast<size_t>(takeKeyIndex)].push_back(
                    std::move(take));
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
                    if (best.partials.size() > blended.partials.size())
                        blended.partials = best.partials;
                    else {
                        for (auto& pr : blended.partials)
                            pr.amplitude = pr.amplitude * 0.85f + 0.15f * w;
                    }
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

        if (confCount == 0) {
            report("No audio samples produced a valid pitch/partial analysis");
            throw std::runtime_error(
                "The selected library was scanned, but no valid note analyses could be produced.");
        }
        // Only promote resonances seen in multiple independent note/take
        // analyses to the instrument-level soundboard model.
        std::sort(resonanceObservations.begin(), resonanceObservations.end(),
            [](const ResonanceObservation& a, const ResonanceObservation& b) {
                if (a.observations != b.observations)
                    return a.observations > b.observations;
                return a.mode.gain > b.mode.gain;
            });
        for (const auto& observation : resonanceObservations) {
            if (observation.observations < 2 || p.soundboardModes.size() >= 16)
                continue;
            p.soundboardModes.push_back(observation.mode);
        }

        for (int i = 0; i < p.numKeys; ++i) {
            const size_t index = static_cast<size_t>(i);
            if (stereoCounts[index] == 0)
                continue;
            const double count = static_cast<double>(stereoCounts[index]);
            p.keys[index].stereoPosition =
                static_cast<float>(stereoPositionSums[index] / count);
            p.keys[index].stereoWidth =
                static_cast<float>(stereoWidthSums[index] / count);
            p.keys[index].hasStereoMeasurement = true;
        }
        if (totalStereoCount > 0)
            p.stereoWidth = static_cast<float>(
                totalStereoWidth / static_cast<double>(totalStereoCount));

        p.overallConfidence = confSum / static_cast<float>(confCount);
        size_t retainedTakeCount = 0;
        for (auto& keyTakes : p.velocityTakes) {
            std::sort(keyTakes.begin(), keyTakes.end(),
                [](const VelocityTakeProfile& a, const VelocityTakeProfile& b) {
                    if (a.measuredVelocity != b.measuredVelocity)
                        return a.measuredVelocity < b.measuredVelocity;
                    if (a.microphone != b.microphone)
                        return static_cast<int>(a.microphone) <
                               static_cast<int>(b.microphone);
                    if (a.roundRobinIndex != b.roundRobinIndex)
                        return a.roundRobinIndex < b.roundRobinIndex;
                    return a.takeIndex < b.takeIndex;
                });
            retainedTakeCount += keyTakes.size();
        }
        report("Retained independent velocity takes: " +
               std::to_string(retainedTakeCount));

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

        auto def = createDefaultPianoProfile();
        for (int i = 0; i < kNumKeys; ++i) {
            if (p.keys[static_cast<size_t>(i)].partials.empty()) {
                p.keys[static_cast<size_t>(i)] = def.keys[static_cast<size_t>(i)];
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
