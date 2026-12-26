#pragma once

#include "Core/Types.hpp"
#include "Core/ThreadPool.hpp"
#include "Core/AlignedBuffer.hpp"
#include "AnalysisPipeline.hpp"
#include "WavLoader.hpp"
#include "KontaktMapper.hpp"
#include <vector>
#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <limits>

namespace sfs {

struct ParallelNoteJob {
    int midiNote = 60;
    MicSlot mic = MicSlot::Close;
    std::string path;
    float velocityCenter = 0.75f;
    float pitchTuneCents = 0.0f;
    int midiVelocityMin = 1;
    int midiVelocityMax = 127;
    int roundRobinIndex = 0;
    int groupId = 0;
    bool velocityRangeKnown = false;
    bool hasExplicitVelocityMapping = false;
    bool hasVelocityHint = false;
    float explicitMicDelayMs = 0.0f;
    float micAzimuthDegrees = 0.0f;
    float micElevationDegrees = 0.0f;
    bool micDirectionMeasured = false;
    std::string takeId;
    std::string micName;
};

// Convert an SFZ tuning/transpose offset to the frequency multiplier used
// by the algorithmic profile. Invalid metadata is ignored, not guessed.
inline float sfzPitchAdjustmentRatio(float tuneCents) noexcept {
    if (!std::isfinite(tuneCents))
        return 1.0f;
    const float boundedCents = std::clamp(tuneCents, -2400.0f, 2400.0f);
    return std::exp2(boundedCents / 1200.0f);
}

enum class ParallelAnalysisFailure : uint8_t {
    None = 0,
    Cancelled,
    DecodeFailed,
    TooShort,
    NoPartials,
    LowConfidence,
    Exception
};

struct ParallelNoteResult {
    int midiNote = 60;
    MicSlot mic = MicSlot::Close;
    KeyProfile key;
    VelocityTakeProfile take;
    float score = 0.0f;
    float analysisConfidence = 0.0f;
    size_t decodedSamples = 0;
    size_t partialCount = 0;
    ParallelAnalysisFailure failure = ParallelAnalysisFailure::Cancelled;
    std::string failureDetail;
    std::string sourcePath;
    bool analysisAttempted = false;
    bool ok = false;
};

// Run analysis jobs in parallel. Results order is not guaranteed.
inline std::vector<ParallelNoteResult>
runParallelAnalysis(const std::vector<ParallelNoteJob>& jobs,
                    ThreadPool& pool,
                    std::atomic<bool>* cancel = nullptr,
                    std::function<void(size_t, size_t, size_t,
                                       const ParallelNoteJob*)> progress = nullptr) {
    std::vector<ParallelNoteResult> results(jobs.size());
    std::atomic<size_t> done{0};
    std::atomic<size_t> activeWorkers{0};
    std::atomic<size_t> lastStartedIndex{jobs.size()};
    const size_t total = jobs.size();
    if (total == 0) return results;

    try {
        for (size_t i = 0; i < total; ++i) {
            pool.enqueue([&, i]() noexcept {
                lastStartedIndex.store(i, std::memory_order_release);
                activeWorkers.fetch_add(1, std::memory_order_acq_rel);
                ParallelNoteResult result;
                result.midiNote = jobs[i].midiNote;
                result.mic = jobs[i].mic;
                result.sourcePath = jobs[i].path;

                // Every job increments the completion counter, including jobs
                // skipped due to cancellation or failed decoding. This keeps the
                // caller-side progress pump and ThreadPool::wait() deterministic.
                try {
                    if (!cancel || !cancel->load(std::memory_order_acquire)) {
                        auto wav = WavLoader::load(jobs[i].path);
                        result.decodedSamples = wav.samples.size();
                        if (!wav.valid) {
                            result.failure = ParallelAnalysisFailure::DecodeFailed;
                            result.failureDetail = wav.error;
                        } else if (wav.samples.size() < 1024) {
                            result.failure = ParallelAnalysisFailure::TooShort;
                            result.failureDetail = "Decoded audio is shorter than 1024 mono samples.";
                        } else {
                            result.analysisAttempted = true;
                            const float expectedF0 = midiNoteToHz(jobs[i].midiNote);
                            const float* left = wav.leftSamples.size() == wav.samples.size()
                                ? wav.leftSamples.data() : nullptr;
                            const float* right = wav.rightSamples.size() == wav.samples.size()
                                ? wav.rightSamples.data() : nullptr;
                            auto analysis = AnalysisPipeline::analyze(
                                wav.samples.data(), wav.samples.size(),
                                static_cast<float>(wav.sampleRate), expectedF0,
                                left, right);
                            const float mappingPitchRatio =
                                sfzPitchAdjustmentRatio(jobs[i].pitchTuneCents);

                            KeyProfile key;
                            key.fundamentalHz =
                                analysis.fundamentalHz * mappingPitchRatio;
                            key.inharmonicityB = analysis.inharmonicityB;
                            key.partials = analysis.partials;
                            key.unisonPartials = analysis.unisonPartials;
                            key.partialEnvelopes = analysis.partialEnvelopes;
                            key.bodyModes = analysis.bodyModes;
                            for (auto& mode : key.bodyModes)
                                mode.frequency *= mappingPitchRatio;
                            key.decay = analysis.decay;
                            key.residual = analysis.residual;
                            key.onsetDelayMs = analysis.onsetDelayMs;
                            key.attackTime = analysis.attackTime;
                            key.hasMeasuredAttackTiming = true;
                            key.confidence = analysis.confidence;
                            key.releaseTime = analysis.releaseTime;
                            key.keyOffNoiseGain =
                                0.03f + 0.02f * analysis.percussiveEnergy;
                            key.numStrings = analysis.numStrings;
                            key.stringDetuneCents = analysis.stringDetuneCents;

                            result.key = std::move(key);

                            auto& take = result.take;
                            take.midiVelocityMin = std::clamp(
                                jobs[i].midiVelocityMin, 1, 127);
                            take.midiVelocityMax = std::clamp(
                                jobs[i].midiVelocityMax, take.midiVelocityMin, 127);
                            take.hasExplicitVelocityMapping =
                                jobs[i].hasExplicitVelocityMapping;
                            take.hasVelocityHint = jobs[i].hasVelocityHint;
                            take.midiVelocity =
                                (take.hasExplicitVelocityMapping || take.hasVelocityHint)
                                    ? (take.midiVelocityMin + take.midiVelocityMax) / 2
                                    : 0;
                            take.roundRobinIndex = jobs[i].roundRobinIndex;
                            take.groupId = jobs[i].groupId;
                            take.takeId = jobs[i].takeId;
                            take.samplePath = jobs[i].path;
                            take.micName = jobs[i].micName;
                            take.micSlot = static_cast<int>(jobs[i].mic);
                            take.micAzimuthDegrees = jobs[i].micAzimuthDegrees;
                            take.micElevationDegrees = jobs[i].micElevationDegrees;
                            take.micDirectionMeasured = jobs[i].micDirectionMeasured;
                            take.velocityRangeKnown = jobs[i].velocityRangeKnown;
                            take.fundamentalHz =
                                analysis.fundamentalHz * mappingPitchRatio;
                            take.inharmonicityB = analysis.inharmonicityB;
                            take.attackDelayMs = analysis.onsetDelayMs;
                            take.attackTime = analysis.attackTime;
                            take.releaseTime = analysis.releaseTime;
                            take.rmsLevel = analysis.rmsLevel;
                            take.spectralCentroidHz = analysis.spectralCentroidHz;
                            take.stereoPan = analysis.stereoPan;
                            take.stereoWidth = analysis.stereoWidth;
                            take.interChannelDelayMs = analysis.interChannelDelayMs;
                            take.channelCorrelation = analysis.channelCorrelation;
                            take.stereoMeasured = analysis.stereoMeasured;
                            take.explicitMicDelayMs = jobs[i].explicitMicDelayMs;
                            take.bandDecayRates = analysis.bandDecayRates;
                            take.spectralBandEnergy = analysis.spectralBandEnergy;
                            take.partials = result.key.partials;
                            take.unisonPartials = result.key.unisonPartials;
                            take.partialEnvelopes = result.key.partialEnvelopes;
                            take.bodyModes = analysis.bodyModes;
                            for (auto& mode : take.bodyModes)
                                mode.frequency *= mappingPitchRatio;
                            take.decay = analysis.decay;
                            take.residual = analysis.residual;
                            take.confidence = analysis.confidence;
                            take.measured = true;

                            result.partialCount = result.key.partials.size();
                            result.analysisConfidence = result.key.confidence;
                            result.score = result.key.confidence *
                                (0.35f + 0.65f * jobs[i].velocityCenter);
                            if (result.partialCount == 0) {
                                result.failure = ParallelAnalysisFailure::NoPartials;
                                result.failureDetail = "Pitch analysis returned no partials.";
                            } else if (!std::isfinite(result.key.confidence) ||
                                       result.key.confidence <= 0.05f) {
                                result.failure = ParallelAnalysisFailure::LowConfidence;
                                result.failureDetail = "Pitch analysis confidence was at or below 0.05.";
                            } else {
                                result.failure = ParallelAnalysisFailure::None;
                                result.ok = true;
                            }
                        }
                    }
                } catch (const std::exception& error) {
                    // Corrupt samples and per-file allocation failures should
                    // reject only this job, not terminate a worker or lose the
                    // completion signal for the entire analysis batch.
                    result.ok = false;
                    result.score = 0.0f;
                    result.failure = ParallelAnalysisFailure::Exception;
                    result.failureDetail = error.what();
                } catch (...) {
                    result.ok = false;
                    result.score = 0.0f;
                    result.failure = ParallelAnalysisFailure::Exception;
                    result.failureDetail = "Unknown per-sample analysis exception.";
                }

                results[i] = std::move(result);
                activeWorkers.fetch_sub(1, std::memory_order_acq_rel);
                done.fetch_add(1, std::memory_order_release);
            });
        }
    } catch (...) {
        // Earlier jobs capture references to this function's result storage.
        // Join every successfully submitted job before propagating a queue
        // allocation/conversion failure, otherwise their references would
        // outlive the stack frame.
        pool.wait();
        throw;
    }

    // The progress callback belongs to the thread that invoked measurement,
    // not to arbitrary pool workers. This preserves the single-producer
    // contract of the measurement-to-UI SPSC queue. A UI notification failure
    // must never unwind while pool jobs still reference the result vector.
    const auto notifyProgress = [&](size_t completed) noexcept {
        if (!progress) return;
        try {
            const size_t lastIndex =
                lastStartedIndex.load(std::memory_order_acquire);
            const ParallelNoteJob* latest = lastIndex < total
                ? &jobs[lastIndex] : nullptr;
            progress(completed, total,
                     activeWorkers.load(std::memory_order_acquire), latest);
        } catch (...) {
            // Progress is advisory; analysis results remain authoritative.
        }
    };
    size_t lastReported = std::numeric_limits<size_t>::max();
    auto lastReportTime = std::chrono::steady_clock::now();
    while (done.load(std::memory_order_acquire) < total) {
        const size_t completed = done.load(std::memory_order_acquire);
        const auto now = std::chrono::steady_clock::now();
        // Emit a heartbeat even while workers are busy decoding or analyzing
        // one long sample and the completed counter has not advanced.
        if (progress &&
            (completed != lastReported ||
             now - lastReportTime >= std::chrono::milliseconds(250))) {
            notifyProgress(completed);
            lastReported = completed;
            lastReportTime = now;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(75));
    }

    pool.wait();
    const size_t completed = done.load(std::memory_order_acquire);
    if (progress) {
        notifyProgress(completed);
    }
    return results;
}
} // namespace sfs
