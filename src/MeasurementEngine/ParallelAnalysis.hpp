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

namespace sfs {

struct ParallelNoteJob {
    int midiNote = 60;
    MicSlot mic = MicSlot::Close;
    std::string path;
    float velocityCenter = 0.75f;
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

struct ParallelNoteResult {
    int midiNote = 60;
    MicSlot mic = MicSlot::Close;
    KeyProfile key;
    VelocityTakeProfile take;
    float score = 0.0f;
    bool ok = false;
};

// Run analysis jobs in parallel. Results order is not guaranteed.
inline std::vector<ParallelNoteResult>
runParallelAnalysis(const std::vector<ParallelNoteJob>& jobs,
                    ThreadPool& pool,
                    std::atomic<bool>* cancel = nullptr,
                    std::function<void(float, const std::string&)> progress = nullptr) {
    std::vector<ParallelNoteResult> results(jobs.size());
    std::atomic<size_t> done{0};
    const size_t total = jobs.size();
    if (total == 0) return results;

    try {
        for (size_t i = 0; i < total; ++i) {
            pool.enqueue([&, i]() noexcept {
                ParallelNoteResult result;
                result.midiNote = jobs[i].midiNote;
                result.mic = jobs[i].mic;

                // Every job increments the completion counter, including jobs
                // skipped due to cancellation or failed decoding. This keeps the
                // caller-side progress pump and ThreadPool::wait() deterministic.
                try {
                    if (!cancel || !cancel->load(std::memory_order_acquire)) {
                        auto wav = WavLoader::load(jobs[i].path);
                        if (wav.valid && wav.samples.size() >= 256) {
                            const float expectedF0 = midiNoteToHz(jobs[i].midiNote);
                            const float* left = wav.leftSamples.size() == wav.samples.size()
                                ? wav.leftSamples.data() : nullptr;
                            const float* right = wav.rightSamples.size() == wav.samples.size()
                                ? wav.rightSamples.data() : nullptr;
                            auto analysis = AnalysisPipeline::analyze(
                                wav.samples.data(), wav.samples.size(),
                                static_cast<float>(wav.sampleRate), expectedF0,
                                left, right);

                            KeyProfile key;
                            key.fundamentalHz = analysis.fundamentalHz;
                            key.inharmonicityB = analysis.inharmonicityB;
                            key.partials = analysis.partials;
                            key.bodyModes = analysis.bodyModes;
                            key.decay = analysis.decay;
                            key.residual = analysis.residual;
                            key.attackTime = analysis.attackTime;
                            key.confidence = analysis.confidence;
                            key.releaseTime = analysis.releaseTime;
                            key.keyOffNoiseGain =
                                0.03f + 0.02f * analysis.percussiveEnergy;
                            if (jobs[i].midiNote < 30) key.numStrings = 1;
                            else if (jobs[i].midiNote < 50) key.numStrings = 2;
                            else key.numStrings = 3;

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
                            take.fundamentalHz = analysis.fundamentalHz;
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
                            take.bodyModes = analysis.bodyModes;
                            take.decay = analysis.decay;
                            take.residual = analysis.residual;
                            take.confidence = analysis.confidence;
                            take.measured = true;

                            result.score = result.key.confidence *
                                (0.35f + 0.65f * jobs[i].velocityCenter);
                            result.ok = !result.key.partials.empty() &&
                                std::isfinite(result.key.confidence) &&
                                result.key.confidence > 0.05f;
                        }
                    }
                } catch (...) {
                    // Corrupt samples and per-file allocation failures should
                    // reject only this job, not terminate a worker or lose the
                    // completion signal for the entire analysis batch.
                    result.ok = false;
                    result.score = 0.0f;
                }

                results[i] = std::move(result);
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
            progress(static_cast<float>(completed) / static_cast<float>(total),
                     "Parallel analyze " + std::to_string(completed) +
                         "/" + std::to_string(total));
        } catch (...) {
            // Progress is advisory; analysis results remain authoritative.
        }
    };
    size_t lastReported = 0;
    auto lastReportTime = std::chrono::steady_clock::now();
    while (done.load(std::memory_order_acquire) < total) {
        const size_t completed = done.load(std::memory_order_acquire);
        const auto now = std::chrono::steady_clock::now();
        if (progress && completed > lastReported &&
            now - lastReportTime >= std::chrono::milliseconds(100)) {
            notifyProgress(completed);
            lastReported = completed;
            lastReportTime = now;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }

    pool.wait();
    const size_t completed = done.load(std::memory_order_acquire);
    if (progress && completed > lastReported) {
        notifyProgress(completed);
    }
    return results;
}
} // namespace sfs
