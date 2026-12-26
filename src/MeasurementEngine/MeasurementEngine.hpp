#pragma once

#include "Core/Types.hpp"
#include "Core/InstrumentProfile.hpp"
#include "AnalysisPipeline.hpp"
#include "WavLoader.hpp"
#include "KontaktMapper.hpp"
#include "SfzParser.hpp"
#include "VelocityPitchDiagnostics.hpp"
#include "ParallelAnalysis.hpp"
#include "Core/ThreadPool.hpp"
#include <algorithm>
#include <string>
#include <vector>
#include <filesystem>
#include <functional>
#include <memory>
#include <utility>
#include <atomic>
#include <map>
#include <set>
#include <stdexcept>
#include <thread>
#include <chrono>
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
    using ProgressCallback = std::function<void(const MeasurementProgressInfo&)>;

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
        key.unisonPartials = std::move(result.unisonPartials);
        key.partialEnvelopes = std::move(result.partialEnvelopes);
        key.decay = result.decay;
        key.residual = result.residual;
        key.onsetDelayMs = result.onsetDelayMs;
        key.attackTime = result.attackTime;
        key.hasMeasuredAttackTiming = true;
        key.confidence = result.confidence;
        key.releaseTime = 0.08f + 0.05f * (1.0f - static_cast<float>(midiNote - 21) / 87.0f);
        key.keyOffNoiseGain = 0.03f + 0.02f * result.percussiveEnergy;
        key.numStrings = result.numStrings;
        key.stringDetuneCents = result.stringDetuneCents;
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

    static NoiseStatistics learnNoiseFromSamples(
        const std::vector<KontaktSampleRef>& refs,
        const std::function<void(size_t, size_t, const KontaktSampleRef&)>& progress = {}) {
        NoiseStatistics ns;
        if (refs.empty()) return ns;
        float eSum = 0, tiltSum = 0, atkSum = 0, decSum = 0;
        int n = 0;
        std::array<float, 8> bands{};
        size_t bandMeasurements = 0;
        size_t processed = 0;
        for (const auto& r : refs) {
            ++processed;
            if (progress) progress(processed, refs.size(), r);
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

            // Reuse the event analyzer's transient spectral measurement to
            // shape the procedural burst. Only the eight numeric band levels
            // are retained; the decoded source is discarded with this loop.
            if (wav.samples.size() >= 128) {
                const auto event = AnalysisPipeline::analyzeEvent(
                    wav.samples.data(), wav.samples.size(),
                    static_cast<float>(wav.sampleRate));
                if (event.measured) {
                    for (size_t band = 0; band < bands.size(); ++band)
                        bands[band] += std::max(0.0f, event.bandEnergy[band]);
                    ++bandMeasurements;
                }
            }
            ++n;
        }
        if (n == 0) return ns;
        ns.energy = eSum / n;
        ns.spectralTilt = tiltSum / n;
        ns.attackMs = atkSum / n;
        ns.decayRate = decSum / n;
        ns.roughness = clamp(ns.energy * 2.0f, 0.0f, 1.0f);
        if (bandMeasurements > 0) {
            const float inverseBandCount =
                1.0f / static_cast<float>(bandMeasurements);
            float maximumBandEnergy = 0.0f;
            for (size_t band = 0; band < ns.bandEnergy.size(); ++band) {
                const float value = bands[band] * inverseBandCount;
                ns.bandEnergy[band] = std::isfinite(value)
                    ? std::max(0.0f, value) : 0.0f;
                maximumBandEnergy = std::max(
                    maximumBandEnergy, ns.bandEnergy[band]);
            }
            // Store a normalized numeric spectral shape, not absolute FFT
            // scale. This preserves relative band balance across WAV formats
            // and keeps the persisted profile independent of source level.
            if (maximumBandEnergy > 1.0e-12f) {
                const float inverseMaximum = 1.0f / maximumBandEnergy;
                for (float& value : ns.bandEnergy)
                    value *= inverseMaximum;
            }
        }
        return ns;
    }

    static AcousticEventProfile learnEventFromSamples(
        const std::vector<KontaktSampleRef>& refs,
        const std::function<void(size_t, size_t, const KontaktSampleRef&)>& progress = {}) {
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
        size_t processed = 0;
        for (const auto& ref : refs) {
            ++processed;
            if (progress) progress(processed, refs.size(), ref);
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

    InstrumentProfile measureLibrary(
        const std::string& directory,
        const std::string& profileName = "Measured Multi-Mic",
        const std::string& selectedSfzFile = "") {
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
        emitProgress_(0.0f, "Preparing measurement",
                      "Initializing sample-library scan", 0, 0, 0);

        // A truly empty selected root cannot resolve an SFZ region or expose
        // any audio asset. Reject it before entering the large discovery path;
        // this also prevents Debug builds from descending into irrelevant
        // filesystem work when a user selects an empty temporary folder.
        if (cancellationRequested())
            throw std::runtime_error("Measurement cancelled");
        if (selectedSfzFile.empty()) {
            std::error_code rootEntriesError;
            const auto selectedRoot = std::filesystem::u8path(directory);
            const std::filesystem::directory_iterator rootEntries(
                selectedRoot,
                std::filesystem::directory_options::skip_permission_denied,
                rootEntriesError);
            const std::filesystem::directory_iterator rootEntriesEnd;
            if (rootEntriesError || rootEntries == rootEntriesEnd) {
                report("Scan stopped: selected sample folder is empty or unavailable");
                throw std::runtime_error(
                    "No usable WAV samples were found: selected sample folder is empty or unavailable.");
            }
        }

        std::vector<KontaktSampleRef> allSamples;
        if (!selectedSfzFile.empty() &&
            !std::filesystem::is_regular_file(
                std::filesystem::u8path(selectedSfzFile))) {
            throw std::runtime_error(
                "The selected SFZ instrument definition does not exist: " +
                selectedSfzFile);
        }
        emitProgress_(0.01f, "Discovering SFZ mappings",
                      "Searching for SFZ definition files", 0, 0, 0);
        // When the caller selects one SFZ instrument inside a larger
        // collection (for example VCSL's Kawai grand), measure only that
        // mapping. Filename metadata is scanned under 'directory', which is
        // expected to be the selected instrument's own sample folder.
        std::vector<std::string> sfzFiles;
        bool recoveredSfzFromParent = false;
        if (!selectedSfzFile.empty()) {
            sfzFiles.push_back(selectedSfzFile);
        } else {
            emitProgress_(0.011f, "Searching selected folder for SFZ definitions",
                          "Checking SFZ files in the selected sample root", 0, 0, 0);
            const auto directSfzFiles = SfzParser::findSfzFiles(directory);
            emitProgress_(0.015f, "Searching selected folder for SFZ definitions",
                          std::to_string(directSfzFiles.size()) +
                              " SFZ definition(s) found in the selected root",
                          directSfzFiles.size(), directSfzFiles.size(), 0);
            // Empty selected roots cannot resolve any SFZ sample path.
            // Avoid asking the parent-search helper to walk unrelated folders
            // above a truly empty %TEMP% / user-selected directory.
            std::error_code rootEntriesError;
            const std::filesystem::directory_iterator rootEntries(
                std::filesystem::u8path(directory),
                std::filesystem::directory_options::skip_permission_denied,
                rootEntriesError);
            const std::filesystem::directory_iterator rootEntriesEnd;
            const bool selectedRootHasEntries =
                !rootEntriesError && rootEntries != rootEntriesEnd;
            if (selectedRootHasEntries) {
                emitProgress_(0.016f, "Searching parent folders for matching SFZ definitions",
                              "Looking for mappings that resolve to existing audio under the selected root",
                              0, 0, 0);
                sfzFiles =
                    SfzParser::findSfzFilesForSampleDirectory(directory, 2);
            } else {
                sfzFiles = directSfzFiles;
                report("SFZ parent search skipped: selected sample folder is empty");
            }
            emitProgress_(0.018f, "Searching parent folders for matching SFZ definitions",
                          std::to_string(sfzFiles.size()) +
                              " SFZ definition(s) match existing samples under the selected root",
                          sfzFiles.size(), sfzFiles.size(), 0);
            recoveredSfzFromParent = !sfzFiles.empty() &&
                std::none_of(sfzFiles.begin(), sfzFiles.end(),
                    [&](const std::string& candidate) {
                        return std::find(directSfzFiles.begin(),
                                         directSfzFiles.end(),
                                         candidate) != directSfzFiles.end();
                    });
            if (directSfzFiles.empty()) {
                report("SFZ discovery: no definitions inside the selected sample folder; searching parent folders for mappings whose sample paths resolve inside it");
            }
            if (recoveredSfzFromParent) {
                report("SFZ discovery: recovered " +
                    std::to_string(sfzFiles.size()) +
                    " matching instrument definition(s) from a parent folder");
            }
        }
        std::string sfzDiscoveryDetail =
            std::to_string(sfzFiles.size()) + " SFZ files found";
        if (!selectedSfzFile.empty())
            sfzDiscoveryDetail += " (explicit instrument selection)";
        else if (recoveredSfzFromParent)
            sfzDiscoveryDetail += " (matched from parent folder by existing sample paths)";
        else if (!sfzFiles.empty())
            sfzDiscoveryDetail += " (sample paths verified)";
        else
            sfzDiscoveryDetail += " (filename metadata fallback)";
        emitProgress_(0.02f, "Parsing SFZ mappings",
                      sfzDiscoveryDetail,
                      0, sfzFiles.size(), 0);
        for (size_t sfzIndex = 0; sfzIndex < sfzFiles.size(); ++sfzIndex) {
            if (cancellationRequested())
                throw std::runtime_error("Measurement cancelled");
            const auto& sfz = sfzFiles[sfzIndex];
            emitProgress_(stageProgress_(0.02f, 0.04f, sfzIndex,
                                         sfzFiles.size()),
                          "Parsing SFZ definitions",
                          "Reading " + sampleFileName_(sfz),
                          sfzIndex, sfzFiles.size(), 0);
            auto regions = SfzParser::parse(sfz, directory);
            allSamples.insert(allSamples.end(), regions.begin(), regions.end());
            report("SFZ " + sfz + " → " + std::to_string(regions.size()));
            emitProgress_(stageProgress_(0.02f, 0.04f, sfzIndex + 1,
                                         sfzFiles.size()),
                          "SFZ mappings parsed",
                          sampleFileName_(sfz) + " → " +
                              std::to_string(regions.size()) + " regions",
                          sfzIndex + 1, sfzFiles.size(), 0);
        }
        if (cancellationRequested())
            throw std::runtime_error("Measurement cancelled");
        if (!selectedSfzFile.empty() && allSamples.empty()) {
            throw std::runtime_error(
                "The selected SFZ file contains no usable sample regions: " +
                selectedSfzFile);
        }
        emitProgress_(0.06f, "Scanning sample filenames",
                      "Discovering supported audio files and reading note, velocity, RR and mic hints",
                      0, 0, 0);
        auto filenameParseLastReport = std::chrono::steady_clock::now();
        size_t scannedFilesystemEntries = 0;
        size_t discoveredAudioFiles = 0;
        size_t filenamePathsParsed = 0;
        auto named = KontaktMapper::scanLibrary(
            directory,
            [this, &scannedFilesystemEntries, &discoveredAudioFiles](
                size_t discovered, size_t scanned, const std::string& path) {
                if (cancellationRequested())
                    throw std::runtime_error("Measurement cancelled");
                scannedFilesystemEntries = scanned;
                discoveredAudioFiles = discovered;
                // WavLoader already rate-limits discovery callbacks to 250 ms.
                // Forward each one so the final counters are never lost to a
                // second, independent throttle.
                emitProgress_(
                    0.06f, "Discovering audio files",
                    "Scanned " + std::to_string(scanned) +
                        " filesystem entries; found " +
                        std::to_string(discovered) +
                        " supported audio files | " + sampleFileName_(path),
                    scanned, 0, 0);
            },
            [this, &filenameParseLastReport, &filenamePathsParsed](
                size_t completed, size_t total, const std::string& path) {
                if (cancellationRequested())
                    throw std::runtime_error("Measurement cancelled");
                filenamePathsParsed = completed;
                if (!progressDue_(filenameParseLastReport, completed, total))
                    return;
                emitProgress_(
                    stageProgress_(0.06f, 0.02f, completed, total),
                    "Reading filename metadata",
                    sampleFileName_(path),
                    completed, total, 0);
            });
        emitProgress_(
            0.08f, "Sample filename scan complete",
            std::to_string(scannedFilesystemEntries) +
                " filesystem entries scanned | " +
                std::to_string(discoveredAudioFiles) +
                " supported audio files discovered | " +
                std::to_string(filenamePathsParsed) +
                " filenames parsed | " + std::to_string(named.size()) +
                " recognized instrument / event samples",
            scannedFilesystemEntries, scannedFilesystemEntries, 0);
        report("Filename scan → filesystem entries=" +
            std::to_string(scannedFilesystemEntries) +
            ", audio files=" + std::to_string(discoveredAudioFiles) +
            ", recognized samples=" + std::to_string(named.size()));
        if (allSamples.empty()) {
            allSamples = named;
        } else {
            const size_t mergeTotal = allSamples.size() + named.size();
            auto mergeLastReport = std::chrono::steady_clock::now();
            emitProgress_(0.08f, "Merging filename metadata into SFZ regions",
                          "Matching sample paths and enriching velocity, RR, articulation and microphone hints",
                          0, mergeTotal, 0);
            KontaktMapper::mergeFilenameMetadata(
                allSamples, named,
                [this, &mergeLastReport](size_t completed, size_t total,
                                         const std::string& path) {
                    if (cancellationRequested())
                        throw std::runtime_error("Measurement cancelled");
                    if (!progressDue_(mergeLastReport, completed, total))
                        return;
                    emitProgress_(stageProgress_(0.08f, 0.005f,
                                                 completed, total),
                                  "Merging SFZ / filename metadata",
                                  sampleFileName_(path),
                                  completed, total, 0);
                });
            emitProgress_(0.085f, "SFZ and filename metadata merged",
                          std::to_string(allSamples.size()) +
                              " mapped sample regions ready for analysis",
                          mergeTotal, mergeTotal, 0);
        }
        if (allSamples.empty()) {
            emitProgress_(0.085f, "Inspecting Kontakt assets",
                          "Checking Kontakt container metadata after audio discovery returned no playable source",
                          0, 0, 0);
            const KontaktAssetInventory kontaktAssets =
                KontaktMapper::inspectKontaktAssets(directory);
            emitProgress_(0.09f, "Kontakt asset inventory complete",
                          "Kontakt metadata scan completed", 1, 1, 0);
            const auto megabytes = [](std::uintmax_t bytes) {
                return static_cast<double>(bytes) / (1024.0 * 1024.0);
            };
            report("Kontakt asset inventory: NCW=" +
                std::to_string(kontaktAssets.ncwFiles) + " (" +
                std::to_string(megabytes(kontaktAssets.ncwBytes)) + " MiB), NKI=" +
                std::to_string(kontaktAssets.nkiInstruments) + ", NKM=" +
                std::to_string(kontaktAssets.nkmMultis) + ", NKB=" +
                std::to_string(kontaktAssets.nkbBanks) + ", NKP=" +
                std::to_string(kontaktAssets.nkpPresets) + ", NKX=" +
                std::to_string(kontaktAssets.nkxMonoliths) + " (" +
                std::to_string(megabytes(kontaktAssets.nkxBytes)) + " MiB), NKC=" +
                std::to_string(kontaktAssets.nkcCaches) + ", NKR=" +
                std::to_string(kontaktAssets.nkrResources) + ", NICNT=" +
                std::to_string(kontaktAssets.nicntManifests));
            const auto reportExamples = [this](
                const char* label, const std::vector<std::string>& examples) {
                if (examples.empty())
                    return;
                std::string detail;
                for (const auto& name : examples) {
                    if (!detail.empty())
                        detail += ", ";
                    detail += name;
                }
                report(std::string(label) + ": " + detail);
            };
            reportExamples("Kontakt NCW files", kontaktAssets.ncwExamples);
            reportExamples("Kontakt NKI instruments", kontaktAssets.nkiExamples);
            reportExamples("Kontakt NKX monoliths", kontaktAssets.nkxExamples);
            for (const auto& header : kontaktAssets.nkiHeaderInfo) {
                std::string detail = "Kontakt NKI header: " + header.fileName + " | ";
                if (!header.validHeader) {
                    detail += header.error.empty()
                        ? "unsupported header; no preset payload was read"
                        : header.error;
                } else if (header.format == KontaktPresetFormat::NISound) {
                    detail += "NISound outer item header recognized; nested preset data was not traversed";
                } else if (header.format == KontaktPresetFormat::NKSv1) {
                    detail += "legacy NKS v1 header recognized; detailed zone counts are not present in this header";
                } else {
                    detail += std::string(KontaktMapper::kontaktPresetFormatName(header.format)) +
                        " | patch=" + KontaktMapper::kontaktPatchTypeName(header.patchType) +
                        " | zones=" + std::to_string(header.numberOfZones) +
                        " | groups=" + std::to_string(header.numberOfGroups) +
                        " | instruments=" + std::to_string(header.numberOfInstruments) +
                        " | declared audio bytes=" + std::to_string(header.embeddedAudioBytes) +
                        " | compressed preset bytes=" + std::to_string(header.compressedPresetBytes) +
                        " | monolith flag=" + (header.isMonolith ? "true" : "false");
                    detail += " | public header only; key/velocity maps and audio payload were not decoded";
                }
                report(detail);
            }

            std::string failure;
            if (kontaktAssets.ncwFiles > 0) {
                failure = "Found " + std::to_string(kontaktAssets.ncwFiles) +
                    " Kontakt NCW audio files, but no SFZ regions or note-bearing sample filenames could map them to MIDI keys.";
                if (kontaktAssets.nkiInstruments > 0 ||
                    kontaktAssets.nkxMonoliths > 0) {
                    failure += " The library also contains " +
                        std::to_string(kontaktAssets.nkiInstruments) +
                        " NKI instrument definitions and " +
                        std::to_string(kontaktAssets.nkxMonoliths) +
                        " NKX monolith containers; their internal key, velocity and sample-zone mappings are not yet imported by ASFI.";
                }
                failure += " NCW audio decoding is supported, but audio alone does not identify the instrument's MIDI zone mapping. Provide an SFZ mapping with sample/key/velocity opcodes, or use Kontakt to export accessible samples and their zone map. Copy-protected Kontakt content may not permit batch conversion.";
            } else if (kontaktAssets.nkiInstruments > 0 ||
                       kontaktAssets.nkmMultis > 0 ||
                       kontaktAssets.nkbBanks > 0 ||
                       kontaktAssets.nkpPresets > 0 ||
                       kontaktAssets.nkxMonoliths > 0) {
                failure = "The selected folder contains Kontakt preset/container files (NKI=" +
                    std::to_string(kontaktAssets.nkiInstruments) +
                    ", NKM=" + std::to_string(kontaktAssets.nkmMultis) +
                    ", NKB=" + std::to_string(kontaktAssets.nkbBanks) +
                    ", NKP=" + std::to_string(kontaktAssets.nkpPresets) +
                    ", NKX=" + std::to_string(kontaktAssets.nkxMonoliths) +
                    "), but no supported external audio samples or SFZ mapping. These Kontakt presets and monoliths are not standalone WAV/NCW streams; their internal zones and embedded audio are not yet imported by ASFI. ASFI does not bypass Kontakt library copy protection. Measurement requires accessible external audio plus SFZ mapping, or an authorized unprotected export from Kontakt.";
            } else if (discoveredAudioFiles > 0) {
                failure = "Found " + std::to_string(discoveredAudioFiles) +
                    " supported audio files and parsed " +
                    std::to_string(filenamePathsParsed) +
                    " filenames, but none identified a playable MIDI note or supported acoustic event. Add an SFZ mapping with key/velocity/articulation opcodes, or use sample filenames that identify their note and event.";
            } else {
                // Retain the legacy phrase for callers and tests that
                // classify the no-audio condition by its diagnostic text.
                failure = "No usable WAV samples or other supported audio samples, NCW files, or SFZ sample regions were found in the selected library folder.";
            }

            report("Measurement stopped: " + failure);
            throw std::runtime_error(failure);
        }

        // Separate dedicated event recordings from pitched sustain samples.
        emitProgress_(0.085f, "Classifying sample recordings",
                      "Separating playable notes, release samples, pedals and mechanical events",
                      0, allSamples.size(), 0);
        std::vector<KontaktSampleRef> noiseRefs, releaseRefs, pedalRefs, hammerNoiseRefs;
        std::array<std::vector<KontaktSampleRef>, kNumAcousticEvents> eventRefs;
        auto classificationLastReport = std::chrono::steady_clock::now();
        size_t classifiedSamples = 0;
        for (const auto& sample : allSamples) {
            if (cancellationRequested())
                throw std::runtime_error("Measurement cancelled");
            ++classifiedSamples;
            if (progressDue_(classificationLastReport, classifiedSamples,
                             allSamples.size())) {
                emitProgress_(stageProgress_(0.085f, 0.025f, classifiedSamples,
                                             allSamples.size()),
                              "Classifying sample recordings",
                              sampleFileName_(sample.path),
                              classifiedSamples, allSamples.size(), 0);
            }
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

        emitProgress_(0.11f, "Measuring acoustic event profiles",
                      "Analyzing key, hammer, damper and pedal event recordings",
                      0, kNumAcousticEvents, 0);
        for (size_t eventIndex = 0; eventIndex < kNumAcousticEvents;
             ++eventIndex) {
            const auto& refs = eventRefs[eventIndex];
            auto eventLastReport = std::chrono::steady_clock::now();
            const std::string eventName = acousticEventName_(eventIndex);
            p.eventProfiles[eventIndex] = learnEventFromSamples(
                refs, [this, eventIndex, eventName, &eventLastReport](
                    size_t completed, size_t total,
                    const KontaktSampleRef& ref) {
                    if (cancellationRequested())
                        throw std::runtime_error("Measurement cancelled");
                    if (!progressDue_(eventLastReport, completed, total))
                        return;
                    const float fraction =
                        (static_cast<float>(eventIndex) +
                         (total > 0 ? static_cast<float>(completed) /
                                      static_cast<float>(total) : 1.0f)) /
                        static_cast<float>(kNumAcousticEvents);
                    emitProgress_(0.11f + 0.04f * fraction,
                                  "Measuring acoustic event profiles",
                                  eventName + " | " + sampleFileName_(ref.path),
                                  completed, total, 0);
                });
            emitProgress_(0.11f + 0.04f *
                              static_cast<float>(eventIndex + 1) /
                              static_cast<float>(kNumAcousticEvents),
                          "Acoustic event profile complete",
                          eventName + " (" + std::to_string(refs.size()) +
                              " source recordings)",
                          eventIndex + 1, kNumAcousticEvents, 0);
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
        const size_t eventTakeTotal = static_cast<size_t>(std::count_if(
            allSamples.begin(), allSamples.end(),
            [&](const KontaktSampleRef& sample) {
                return eventTypeFor(sample) != SampleEventType::Unknown;
            }));
        emitProgress_(0.15f, "Analyzing individual event Takes",
                      "Decoding each key, hammer, action, damper and pedal recording",
                      0, eventTakeTotal, 0);
        auto eventTakeLastReport = std::chrono::steady_clock::now();
        size_t eventSamplesCompleted = 0;
        for (const auto& sample : allSamples) {
            if (cancellationRequested())
                throw std::runtime_error("Measurement cancelled");
            const SampleEventType eventType = eventTypeFor(sample);
            if (eventType == SampleEventType::Unknown)
                continue;
            ++eventSamplesCompleted;
            if (progressDue_(eventTakeLastReport, eventSamplesCompleted,
                             eventTakeTotal)) {
                std::string detail = sampleFileName_(sample.path);
                if (sample.midiNote >= 0)
                    detail = midiNoteName_(sample.midiNote) + " | " + detail;
                detail += " | transient / tonal / stereo analysis";
                emitProgress_(stageProgress_(0.15f, 0.23f,
                                             eventSamplesCompleted,
                                             eventTakeTotal),
                              "Analyzing individual event Takes",
                              detail, eventSamplesCompleted,
                              eventTakeTotal, 0);
            }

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
                    key.unisonPartials = tonal.unisonPartials;
                    key.partialEnvelopes = tonal.partialEnvelopes;
                    key.bodyModes = tonal.bodyModes;
                    key.decay = tonal.decay;
                    key.residual = tonal.residual;
                    key.onsetDelayMs = tonal.onsetDelayMs;
                    key.attackTime = tonal.attackTime;
                    key.hasMeasuredAttackTiming = true;
                    key.releaseTime = tonal.releaseTime;
                    event.stereoPan = tonal.stereoPan;
                    event.stereoWidth = tonal.stereoWidth;
                    event.interChannelDelayMs = tonal.interChannelDelayMs;
                    event.channelCorrelation = tonal.channelCorrelation;
                    event.hasStereoFeatures = tonal.stereoMeasured;
                    key.keyOffNoiseGain = 0.03f + 0.02f * tonal.percussiveEnergy;
                    key.confidence = tonal.confidence;
                    key.numStrings = tonal.numStrings;
                    key.stringDetuneCents = tonal.stringDetuneCents;
                    event.hasTonalFeatures = true;
                }
            }
            p.sampleEventTakes.push_back(std::move(event));
        }

        // Collect metadata declared by sample names/folders or SFZ opcodes.
        emitProgress_(0.38f, "Collecting microphone metadata",
                      "Resolving microphone identity, position, orientation and distance",
                      0, allSamples.size(), 0);
        std::map<std::string, MicrophoneProfile> microphoneDescriptors;
        auto micMetadataLastReport = std::chrono::steady_clock::now();
        size_t micMetadataCompleted = 0;
        for (const auto& sample : allSamples) {
            if (cancellationRequested())
                throw std::runtime_error("Measurement cancelled");
            ++micMetadataCompleted;
            if (progressDue_(micMetadataLastReport, micMetadataCompleted,
                             allSamples.size())) {
                emitProgress_(stageProgress_(0.38f, 0.02f,
                                             micMetadataCompleted,
                                             allSamples.size()),
                              "Collecting microphone metadata",
                              sampleFileName_(sample.path),
                              micMetadataCompleted, allSamples.size(), 0);
            }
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

        // Learn noise models. Report each decoded event recording as it is read.
        emitProgress_(0.40f, "Learning mechanical noise models",
                      "Measuring hammer, pedal, key-release and general mechanical recordings",
                      0, hammerNoiseRefs.size() + pedalRefs.size() +
                             releaseRefs.size() + noiseRefs.size(), 0);
        size_t noiseOffset = 0;
        const size_t noiseTotal = hammerNoiseRefs.size() + pedalRefs.size() +
                                  releaseRefs.size() + noiseRefs.size();
        auto noiseLastReport = std::chrono::steady_clock::now();
        auto noiseProgress = [this, &noiseOffset, noiseTotal, &noiseLastReport](
            const std::string& category, size_t localCompleted,
            size_t, const KontaktSampleRef& ref) {
            if (cancellationRequested())
                throw std::runtime_error("Measurement cancelled");
            const size_t completed = noiseOffset + localCompleted;
            if (!progressDue_(noiseLastReport, completed, noiseTotal))
                return;
            emitProgress_(stageProgress_(0.40f, 0.04f, completed, noiseTotal),
                          "Learning mechanical noise models",
                          category + " | " + sampleFileName_(ref.path),
                          completed, noiseTotal, 0);
        };
        if (!hammerNoiseRefs.empty()) {
            p.hammerNoise = learnNoiseFromSamples(hammerNoiseRefs,
                [&](size_t done, size_t total, const KontaktSampleRef& ref) {
                    noiseProgress("Hammer noise", done, total, ref);
                });
            noiseOffset += hammerNoiseRefs.size();
            report("Learned hammer noise from " + std::to_string(hammerNoiseRefs.size()) + " samples");
            p.hasLearnedNoise = true;
        }
        if (!pedalRefs.empty()) {
            p.pedalNoise = learnNoiseFromSamples(pedalRefs,
                [&](size_t done, size_t total, const KontaktSampleRef& ref) {
                    noiseProgress("Pedal / damper noise", done, total, ref);
                });
            noiseOffset += pedalRefs.size();
            report("Learned pedal noise from " + std::to_string(pedalRefs.size()) + " samples");
            p.hasLearnedNoise = true;
        }
        if (!releaseRefs.empty()) {
            p.keyOffNoise = learnNoiseFromSamples(releaseRefs,
                [&](size_t done, size_t total, const KontaktSampleRef& ref) {
                    noiseProgress("Key-release noise", done, total, ref);
                });
            noiseOffset += releaseRefs.size();
            report("Learned key-off noise from " + std::to_string(releaseRefs.size()) + " samples");
            p.hasLearnedNoise = true;
        }
        if (!noiseRefs.empty()) {
            p.generalMechNoise = learnNoiseFromSamples(noiseRefs,
                [&](size_t done, size_t total, const KontaktSampleRef& ref) {
                    noiseProgress("Mechanical noise", done, total, ref);
                });
            noiseOffset += noiseRefs.size();
            report("Learned general mech noise from " + std::to_string(noiseRefs.size()) + " samples");
            p.hasLearnedNoise = true;
        }

        // Group sustain samples by note AND mic
        // map: midi -> micSlot -> samples
        emitProgress_(0.44f, "Building MIDI note / microphone map",
                      "Grouping sustain recordings by note, microphone, velocity, RR and group",
                      0, allSamples.size(), 0);
        std::map<int, std::map<MicSlot, std::vector<KontaktSampleRef>>> byNoteMic;
        auto mapLastReport = std::chrono::steady_clock::now();
        size_t mappedSamples = 0;
        for (const auto& s : allSamples) {
            if (cancellationRequested())
                throw std::runtime_error("Measurement cancelled");
            ++mappedSamples;
            if (progressDue_(mapLastReport, mappedSamples, allSamples.size())) {
                emitProgress_(stageProgress_(0.44f, 0.02f, mappedSamples,
                                             allSamples.size()),
                              "Building MIDI note / microphone map",
                              sampleFileName_(s.path),
                              mappedSamples, allSamples.size(), 0);
            }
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
        jobs.reserve(std::max<size_t>(
            256, std::min<size_t>(allSamples.size(), 4096)));
        size_t jobSourceCompleted = 0;
        auto jobBuildLastReport = std::chrono::steady_clock::now();
        for (auto& [midi, mics] : byNoteMic) {
            for (auto& [slot, vec] : mics) {
                for (const auto& ref : vec) {
                    ++jobSourceCompleted;
                    if (progressDue_(jobBuildLastReport, jobSourceCompleted,
                                     allSamples.size())) {
                        emitProgress_(stageProgress_(0.46f, 0.02f,
                                                     jobSourceCompleted,
                                                     allSamples.size()),
                                      "Preparing parallel analysis jobs",
                                      midiNoteName_(midi) + " | " +
                                          sampleFileName_(ref.path),
                                      jobSourceCompleted, allSamples.size(), 0);
                    }
                    ParallelNoteJob j;
                    j.midiNote = midi;
                    j.mic = slot;
                    j.path = ref.path;
                    j.pitchTuneCents = ref.pitchTuneCents;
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
        const int mappedKeyCount = static_cast<int>(byNoteMic.size());
        emitProgress_(0.48f, "Starting parallel sample analysis",
                      std::to_string(jobs.size()) +
                          " note / velocity / mic Takes queued",
                      0, jobs.size(), mappedKeyCount);
        const size_t hardwareThreads = std::max<size_t>(
            1, std::thread::hardware_concurrency());
        // Bound analysis fan-out: some workstations report hundreds of
        // hardware threads, but decoding and spectral transforms are memory
        // bandwidth bound and do not benefit from spawning one worker per core.
        const size_t analysisWorkers = std::min<size_t>(
            8, hardwareThreads > 1 ? hardwareThreads - 1 : 1);
        ThreadPool analysisPool(analysisWorkers);
        auto results = runParallelAnalysis(
            jobs, analysisPool, &cancel_,
            [this, mappedKeyCount](size_t completed, size_t total,
                   size_t activeWorkers,
                   const ParallelNoteJob* lastCompleted) {
                std::string detail = "Completed " +
                    std::to_string(completed) + " / " +
                    std::to_string(total) + " Takes";
                if (lastCompleted) {
                    detail += " | latest started: " + midiNoteName_(lastCompleted->midiNote) +
                        " / " + micSlotName(lastCompleted->mic) + " / " +
                        sampleFileName_(lastCompleted->path);
                }
                detail += " | active workers: " +
                    std::to_string(activeWorkers);
                emitProgress_(stageProgress_(0.48f, 0.42f, completed, total),
                              "Parallel note / velocity Take analysis",
                              detail, completed, total, mappedKeyCount,
                              activeWorkers);
            });
        if (cancellationRequested()) {
            report("Measurement cancelled by user");
            throw std::runtime_error("Measurement cancelled");
        }

        std::array<size_t, 7> analysisOutcomes{};
        std::map<int, size_t> failedNotes;
        size_t firstFailureDetails = 0;
        for (const auto& result : results) {
            const size_t failureIndex =
                static_cast<size_t>(result.failure);
            if (failureIndex < analysisOutcomes.size())
                ++analysisOutcomes[failureIndex];
            if (!result.ok) {
                ++failedNotes[result.midiNote];
                if (firstFailureDetails < 8) {
                    report("Rejected sample " + midiNoteName_(result.midiNote) +
                           " | " + sampleFileName_(result.sourcePath) +
                           " | reason=" + result.failureDetail +
                           " | decoded-samples=" +
                           std::to_string(result.decodedSamples) +
                           " | partials=" + std::to_string(result.partialCount) +
                           " | confidence=" +
                           std::to_string(result.analysisConfidence));
                    ++firstFailureDetails;
                }
            }
        }
        const size_t successfulAnalyses =
            analysisOutcomes[static_cast<size_t>(ParallelAnalysisFailure::None)];
        report("Parallel analysis outcomes: success=" +
               std::to_string(successfulAnalyses) +
               " cancelled=" +
               std::to_string(analysisOutcomes[static_cast<size_t>(ParallelAnalysisFailure::Cancelled)]) +
               " decode-failed=" +
               std::to_string(analysisOutcomes[static_cast<size_t>(ParallelAnalysisFailure::DecodeFailed)]) +
               " too-short=" +
               std::to_string(analysisOutcomes[static_cast<size_t>(ParallelAnalysisFailure::TooShort)]) +
               " no-partials=" +
               std::to_string(analysisOutcomes[static_cast<size_t>(ParallelAnalysisFailure::NoPartials)]) +
               " low-confidence=" +
               std::to_string(analysisOutcomes[static_cast<size_t>(ParallelAnalysisFailure::LowConfidence)]) +
               " exceptions=" +
               std::to_string(analysisOutcomes[static_cast<size_t>(ParallelAnalysisFailure::Exception)]));
        std::string failedNoteSummary = "Rejected note counts:";
        for (const auto& [note, count] : failedNotes)
            failedNoteSummary += " " + midiNoteName_(note) + "=" +
                                 std::to_string(count);
        report(failedNoteSummary);

        emitProgress_(0.90f, "Reviewing sample analysis",
                      "Successful Takes " + std::to_string(successfulAnalyses) +
                          " / " + std::to_string(results.size()) +
                          "; see diagnostic summary for rejected samples",
                      successfulAnalyses, results.size(), 0);

        // Aggregate: best score per (midi, mic), then blend mics into primary keys
        // map key: midi * 10 + micSlot
        const auto hasResolvedUnisonDetune = [](const KeyProfile& key) {
            if (key.numStrings <= 1)
                return false;
            float minimum = std::isfinite(key.stringDetuneCents[0])
                ? key.stringDetuneCents[0] : 0.0f;
            float maximum = minimum;
            const size_t count = static_cast<size_t>(
                std::clamp(key.numStrings, 1, 3));
            for (size_t index = 1; index < count; ++index) {
                const float detune = std::isfinite(key.stringDetuneCents[index])
                    ? key.stringDetuneCents[index] : 0.0f;
                minimum = std::min(minimum, detune);
                maximum = std::max(maximum, detune);
            }
            return maximum - minimum > 0.08f;
        };
        std::map<int, std::map<MicSlot, KeyProfile>> bestPerNoteMic;
        std::map<int, std::map<MicSlot, float>> scorePer;
        std::map<int, std::map<MicSlot, int>> layerCount;
        std::map<int, std::map<MicSlot,
            std::vector<std::array<float, 3>>>> unisonDetuneSamples;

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

        emitProgress_(0.90f, "Combining measured note profiles",
                      "Selecting the best take per note and microphone and calculating blend weights",
                      0, results.size(), 0);
        auto aggregateLastReport = std::chrono::steady_clock::now();
        size_t aggregatedResults = 0;
        for (auto& r : results) {
            ++aggregatedResults;
            if (progressDue_(aggregateLastReport, aggregatedResults,
                             results.size())) {
                emitProgress_(stageProgress_(0.90f, 0.04f,
                                             aggregatedResults,
                                             results.size()),
                              "Combining measured note profiles",
                              midiNoteName_(r.midiNote) + " | " +
                                  micSlotName(r.mic),
                              aggregatedResults, results.size(), 0);
            }
            // An unidentified source can still provide its per-Take stereo
            // metrics, but must not become a fabricated "Close" microphone.
            if (!r.ok)
                continue;
            if (hasResolvedUnisonDetune(r.key))
                unisonDetuneSamples[r.midiNote][r.mic].push_back(
                    r.key.stringDetuneCents);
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
                if (!cur.partials.empty()) {
                    cur.inharmonicityB = 0.5f * (cur.inharmonicityB + r.key.inharmonicityB);
                    if (r.key.partials.size() > cur.partials.size()) {
                        cur.partials = r.key.partials;
                        cur.unisonPartials = r.key.unisonPartials;
                        cur.partialEnvelopes = r.key.partialEnvelopes;
                    }
                    if (r.key.bodyModes.size() > cur.bodyModes.size())
                        cur.bodyModes = r.key.bodyModes;
                    cur.confidence = std::max(cur.confidence, r.key.confidence);
                } else {
                    cur = r.key;
                }
                sc = r.score;
            } else {
                cur.inharmonicityB = 0.5f * (cur.inharmonicityB + r.key.inharmonicityB);
                cur.confidence = std::min(0.98f, cur.confidence + 0.02f);
            }
            // Preserve a resolved unison split even when the strongest Take
            // for this note had insufficient duration to measure beating.
            if (hasResolvedUnisonDetune(r.key) &&
                !hasResolvedUnisonDetune(cur))
                cur.stringDetuneCents = r.key.stringDetuneCents;
            // The static fallback represents the full set of measured Takes
            // for this key/mic, so combine their timing with a true running
            // mean instead of keeping the first sample's onset offset.
            if (lc > 0) {
                const float previousCount = static_cast<float>(lc);
                const float combinedCount = previousCount + 1.0f;
                cur.onsetDelayMs =
                    (cur.onsetDelayMs * previousCount + r.key.onsetDelayMs) /
                    combinedCount;
                cur.attackTime =
                    (cur.attackTime * previousCount + r.key.attackTime) /
                    combinedCount;
                cur.hasMeasuredAttackTiming =
                    cur.hasMeasuredAttackTiming && r.key.hasMeasuredAttackTiming;
            }
            ++lc;
            if (p.hasLearnedNoise)
                cur.keyOffNoiseGain = std::max(cur.keyOffNoiseGain, p.keyOffNoise.energy * 0.5f);
        }

        // Static key profiles supply the resolved unison tuning to every
        // velocity Take. Use the consensus across all independent Takes for
        // this note/microphone, rather than whichever qualifying Take happened
        // to be encountered first. This makes the tuning stable against one
        // transient, noisy, or poorly resolved velocity recording.
        for (auto& [midi, mics] : bestPerNoteMic) {
            const auto noteMeasurements = unisonDetuneSamples.find(midi);
            if (noteMeasurements == unisonDetuneSamples.end())
                continue;
            for (auto& [slot, key] : mics) {
                const auto micMeasurements = noteMeasurements->second.find(slot);
                if (micMeasurements == noteMeasurements->second.end())
                    continue;
                std::array<float, 3> robustDetunes{};
                if (UnisonDetuneEstimator::aggregateDetunings(
                        micMeasurements->second, key.numStrings,
                        robustDetunes)) {
                    key.stringDetuneCents = robustDetunes;
                } else {
                    // Conflicting Take estimates mean the split is not
                    // repeatable for this note/mic. Keep the composite measured
                    // partial bank instead of retaining the first noisy split.
                    key.stringDetuneCents = {0.0f, 0.0f, 0.0f};
                }
            }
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
                    // Complex string phases and partial envelopes are
                    // microphone-position dependent; a multi-mic blend uses
                    // the aggregate envelope model instead.
                    blended.unisonPartials.clear();
                    blended.partialEnvelopes.clear();
                    const float combinedMicWeight = blendWeightSum + w;
                    blended.inharmonicityB =
                        (blended.inharmonicityB * blendWeightSum +
                         best.inharmonicityB * w) / combinedMicWeight;
                    blended.onsetDelayMs =
                        (blended.onsetDelayMs * blendWeightSum +
                         best.onsetDelayMs * w) / combinedMicWeight;
                    blended.attackTime =
                        (blended.attackTime * blendWeightSum +
                         best.attackTime * w) / combinedMicWeight;
                    blended.hasMeasuredAttackTiming =
                        blended.hasMeasuredAttackTiming &&
                        best.hasMeasuredAttackTiming;
                    if (best.partials.size() > blended.partials.size()) {
                        blended.partials = best.partials;
                    } else {
                        for (auto& pr : blended.partials)
                            pr.amplitude = pr.amplitude * 0.85f + 0.15f * w;
                    }
                    if (best.bodyModes.size() > blended.bodyModes.size())
                        blended.bodyModes = best.bodyModes;
                    if (hasResolvedUnisonDetune(best) &&
                        !hasResolvedUnisonDetune(blended))
                        blended.stringDetuneCents = best.stringDetuneCents;
                    blended.confidence = std::max(blended.confidence, best.confidence);
                    blendWeightSum = combinedMicWeight;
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
        emitProgress_(0.94f, "Building MIDI velocity Take maps",
                      "Preserving independent velocity layers and round-robin takes",
                      0, results.size(), confCount);
        auto velocityLastReport = std::chrono::steady_clock::now();
        size_t velocityProcessed = 0;
        for (const auto& result : results) {
            ++velocityProcessed;
            if (progressDue_(velocityLastReport, velocityProcessed,
                             results.size())) {
                emitProgress_(stageProgress_(0.94f, 0.02f,
                                             velocityProcessed,
                                             results.size()),
                              "Building MIDI velocity Take maps",
                              midiNoteName_(result.midiNote) + " | " +
                                  sampleFileName_(result.take.samplePath),
                              velocityProcessed, results.size(), confCount);
            }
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

        // Report velocity-layer pitch discontinuities while measurement
        // provenance is still available in each Take. This is diagnostic
        // only: the raw source tuning and authored SFZ tune/transpose values
        // remain unchanged in the profile and synthesis path.
        for (const auto& warning : VelocityPitchDiagnostics::collect(p))
            report(warning);

        // Publish measured microphone geometry and relative response. Only
        // explicit metadata identifies mic make, orientation or distance;
        // spectral response and latency are paired estimates from matching
        // recordings, not an anechoic calibration.
        const size_t microphoneWorkPerDescriptor =
            std::max<size_t>(1, matchedMicGroups.size());
        const size_t microphoneWorkTotal =
            microphoneDescriptors.size() * microphoneWorkPerDescriptor;
        emitProgress_(0.96f, "Calibrating microphone relationships",
                      "Comparing matched note / velocity / RR / group Takes for relative mic response and latency",
                      0, microphoneWorkTotal, confCount);
        size_t microphoneWorkCompleted = 0;
        auto microphoneLastReport = std::chrono::steady_clock::now();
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

            if (matchedMicGroups.empty()) {
                ++microphoneWorkCompleted;
                emitProgress_(stageProgress_(0.96f, 0.025f,
                                             microphoneWorkCompleted,
                                             microphoneWorkTotal),
                              "Calibrating microphone relationships",
                              name + " | no matched multi-mic Take groups",
                              microphoneWorkCompleted,
                              microphoneWorkTotal, confCount);
            }
            for (const auto& [matchKey, group] : matchedMicGroups) {
                if (cancellationRequested())
                    throw std::runtime_error("Measurement cancelled");
                ++microphoneWorkCompleted;
                if (progressDue_(microphoneLastReport,
                                 microphoneWorkCompleted,
                                 microphoneWorkTotal)) {
                    const std::string detail = name + " | " +
                        midiNoteName_(std::get<0>(matchKey)) +
                        " | velocity " + std::to_string(std::get<1>(matchKey)) +
                        "-" + std::to_string(std::get<2>(matchKey)) +
                        " | matching microphone Take group";
                    emitProgress_(stageProgress_(0.96f, 0.025f,
                                                 microphoneWorkCompleted,
                                                 microphoneWorkTotal),
                                  "Calibrating microphone relationships",
                                  detail, microphoneWorkCompleted,
                                  microphoneWorkTotal, confCount);
                }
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

        emitProgress_(0.985f, "Finalizing measured instrument profile",
                      "Filling unmeasured key fallback data and computing final confidence",
                      0, kNumKeys, confCount);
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
        emitProgress_(1.0f, "Measurement complete",
                      "All SFZ mappings, event Takes, velocity layers and microphone profiles have been processed",
                      1, 1, confCount);
        return std::move(p);
    }

private:
    static float stageProgress_(float base, float span,
                                size_t completed, size_t total) noexcept {
        const float fraction = total > 0
            ? clamp(static_cast<float>(completed) /
                        static_cast<float>(total), 0.0f, 1.0f)
            : 1.0f;
        return clamp(base + span * fraction, 0.0f, 1.0f);
    }

    static bool progressDue_(
        std::chrono::steady_clock::time_point& lastReport,
        size_t completed, size_t total) noexcept {
        const auto now = std::chrono::steady_clock::now();
        if (completed == 1 || completed >= total ||
            now - lastReport >= std::chrono::milliseconds(250)) {
            lastReport = now;
            return true;
        }
        return false;
    }

    static std::string sampleFileName_(const std::string& path) {
        const size_t slash = path.find_last_of("/\\");
        return slash == std::string::npos ? path : path.substr(slash + 1);
    }

    static std::string midiNoteName_(int note) {
        static constexpr const char* names[12] = {
            "C", "C#", "D", "D#", "E", "F",
            "F#", "G", "G#", "A", "A#", "B"
        };
        if (note < 0 || note > 127)
            return "Unpitched";
        return std::string(names[note % 12]) +
               std::to_string(note / 12 - 1) +
               " (MIDI " + std::to_string(note) + ")";
    }

    static std::string acousticEventName_(size_t index) {
        switch (static_cast<AcousticEventKind>(index)) {
            case AcousticEventKind::KeyPress: return "Key press";
            case AcousticEventKind::KeyRelease: return "Key release";
            case AcousticEventKind::Hammer: return "Hammer";
            case AcousticEventKind::Action: return "Action";
            case AcousticEventKind::Damper: return "Damper";
            case AcousticEventKind::PedalDown: return "Pedal down";
            case AcousticEventKind::PedalUp: return "Pedal up";
            case AcousticEventKind::Mechanical: return "Mechanical";
            case AcousticEventKind::Count: break;
        }
        return "Unknown event";
    }

    // UI progress is advisory and must never change measurement success,
    // cancellation, or result ownership semantics.
    void emitProgress_(float progress, const std::string& stage,
                       const std::string& detail, size_t completed,
                       size_t total, int keysCompleted,
                       size_t activeWorkers = 0) noexcept {
        if (!progressCb_) return;
        try {
            MeasurementProgressInfo update;
            update.overallProgress = clamp(progress, 0.0f, 1.0f);
            update.stage = stage;
            update.detail = detail;
            update.completed = completed;
            update.total = total;
            update.keysCompleted = keysCompleted;
            update.activeWorkers = activeWorkers;
            progressCb_(update);
        } catch (...) {
            // Progress notification failures must never abort analysis.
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
