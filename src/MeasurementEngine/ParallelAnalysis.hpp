#pragma once

#include "Core/Types.hpp"
#include "Core/ThreadPool.hpp"
#include "Core/AlignedBuffer.hpp"
#include "AnalysisPipeline.hpp"
#include "WavLoader.hpp"
#include "KontaktMapper.hpp"
#include <vector>
#include <atomic>
#include <mutex>
#include <string>

namespace sfs {

struct ParallelNoteJob {
    int midiNote = 60;
    MicSlot mic = MicSlot::Close;
    std::string path;
    float velocityCenter = 0.75f;
};

struct ParallelNoteResult {
    int midiNote = 60;
    MicSlot mic = MicSlot::Close;
    KeyProfile key;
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

    std::mutex progressMutex;

    for (size_t i = 0; i < total; ++i) {
        pool.enqueue([&, i]() {
            if (cancel && cancel->load(std::memory_order_relaxed)) return;

            ParallelNoteResult r;
            r.midiNote = jobs[i].midiNote;
            r.mic = jobs[i].mic;

            auto wav = WavLoader::load(jobs[i].path);
            if (!wav.valid || wav.samples.size() < 256) {
                results[i] = r;
                done.fetch_add(1, std::memory_order_relaxed);
                return;
            }

            float expectedF0 = midiNoteToHz(jobs[i].midiNote);
            auto ar = AnalysisPipeline::analyze(wav.samples.data(), wav.samples.size(),
                                                static_cast<float>(wav.sampleRate), expectedF0);
            KeyProfile key;
            key.fundamentalHz = ar.fundamentalHz;
            key.inharmonicityB = ar.inharmonicityB;
            key.partials = std::move(ar.partials);
            key.decay = ar.decay;
            key.residual = ar.residual;
            key.attackTime = ar.attackTime;
            key.confidence = ar.confidence;
            key.releaseTime = 0.08f + 0.05f * (1.0f - static_cast<float>(jobs[i].midiNote - 21) / 87.0f);
            key.keyOffNoiseGain = 0.03f + 0.02f * ar.percussiveEnergy;
            if (jobs[i].midiNote < 30) key.numStrings = 1;
            else if (jobs[i].midiNote < 50) key.numStrings = 2;
            else key.numStrings = 3;

            r.key = std::move(key);
            r.score = r.key.confidence * (0.35f + 0.65f * jobs[i].velocityCenter);
            r.ok = !r.key.partials.empty() &&
                   std::isfinite(r.key.confidence) &&
                   r.key.confidence > 0.05f;
            results[i] = std::move(r);

            size_t d = done.fetch_add(1, std::memory_order_relaxed) + 1;
            if (progress) {
                std::lock_guard<std::mutex> lock(progressMutex);
                progress(static_cast<float>(d) / static_cast<float>(total),
                         "Parallel analyze " + std::to_string(d) + "/" + std::to_string(total));
            }
        });
    }

    pool.wait();
    return results;
}

} // namespace sfs
