#pragma once

#include "Types.hpp"
#include "Simd.hpp"
#include "SimdAvx512.hpp"
#include "SimdAdvanced.hpp"
#include "AlignedBuffer.hpp"
#include "ThreadPool.hpp"
#include "CacheLine.hpp"
#include <atomic>
#include <vector>
#include <functional>
#include <algorithm>
#include <thread>
#include <chrono>
#include <stdexcept>
#include <type_traits>
#include <memory>

namespace sfs {

// =============================================================================
// Real-time SIMD × multithread audio renderer
//
// Offline measurement retains ThreadPool. Audio uses fixed workers,
// preallocated buffers, and atomic generation handoff. No mutex, condition-
// variable queue, std::function construction, or per-block allocation runs
// on the audio callback.
//
// The callback renders one partition itself while workers render the others.
// =============================================================================

struct ParallelRenderConfig {
    size_t minVoicesForParallel = 12;
    size_t maxWorkers = 0;              // 0 = hardware_concurrency - 1
    bool   usePrefetchMix = true;
    bool   useParallelReduce = true;
    bool   useParallel = true;
};

struct ParallelRenderTimingSnapshot {
    uint64_t dispatchCount = 0;
    uint64_t lastWorkerWaitNanoseconds = 0;
    uint64_t maxWorkerWaitNanoseconds = 0;
    uint64_t lastDispatchNanoseconds = 0;
    uint64_t maxDispatchNanoseconds = 0;
    size_t workerCount = 0;
};

class ParallelVoiceRenderer {
public:
    explicit ParallelVoiceRenderer(ParallelRenderConfig cfg = {})
        : cfg_(cfg) {
        if (!cfg_.useParallel)
            return;

        size_t count = cfg_.maxWorkers;
        if (count == 0) {
            count = std::thread::hardware_concurrency();
            if (count == 0) count = 4;
            if (count > 1) --count;
            // The callback thread is also a renderer. Bound the default pool
            // to avoid oversubscribing machines with large logical CPU counts.
            count = std::min<size_t>(count, 4);
        }
        count = std::max<size_t>(1, count);

        ensureWorkers_(count);
        workerThreads_.reserve(count);
        try {
            for (size_t worker = 0; worker < count; ++worker)
                workerThreads_.emplace_back(
                    [this, worker] { workerLoop_(worker); });
        } catch (...) {
            stopWorkers_();
            throw;
        }
    }

    ~ParallelVoiceRenderer() {
        stopWorkers_();
    }

    ParallelVoiceRenderer(const ParallelVoiceRenderer&) = delete;
    ParallelVoiceRenderer& operator=(const ParallelVoiceRenderer&) = delete;

    size_t workerCount() const noexcept { return workerThreads_.size(); }
    ParallelRenderTimingSnapshot timingSnapshot() const noexcept {
        ParallelRenderTimingSnapshot snapshot;
        snapshot.dispatchCount = dispatchCount_.load(std::memory_order_relaxed);
        snapshot.lastWorkerWaitNanoseconds =
            lastWorkerWaitNanoseconds_.load(std::memory_order_relaxed);
        snapshot.maxWorkerWaitNanoseconds =
            maxWorkerWaitNanoseconds_.load(std::memory_order_relaxed);
        snapshot.lastDispatchNanoseconds =
            lastDispatchNanoseconds_.load(std::memory_order_relaxed);
        snapshot.maxDispatchNanoseconds =
            maxDispatchNanoseconds_.load(std::memory_order_relaxed);
        snapshot.workerCount = workerThreads_.size();
        return snapshot;
    }

    // Render active voices into left/right (already cleared by the caller).
    // processVoiceBlock must fill both scratch buffers for one voice.
    template <typename ProcessFn>
    void render(const size_t* activeIdx, size_t nActive,
                float* left, float* right, size_t nFrames,
                ProcessFn&& processVoiceBlock) {
        if (!activeIdx || !left || !right || nActive == 0 || nFrames == 0)
            return;

        const size_t frames = std::min(nFrames, size_t(512));
        if (nActive < cfg_.minVoicesForParallel ||
            nActive < 2 || workerThreads_.empty()) {
            renderSerial_(activeIdx, nActive, left, right, frames,
                          processVoiceBlock);
            return;
        }

        // One chunk runs on the callback thread; the remaining non-empty
        // chunks run on persistent workers.
        const size_t participants = workerThreads_.size() + 1;
        const size_t chunk = (nActive + participants - 1) / participants;
        const size_t totalChunks = (nActive + chunk - 1) / chunk;
        const size_t activeWorkers = std::min(
            workerThreads_.size(), totalChunks > 0 ? totalChunks - 1 : 0);
        if (activeWorkers == 0) {
            renderSerial_(activeIdx, nActive, left, right, frames,
                          processVoiceBlock);
            return;
        }

        const auto dispatchBegin = std::chrono::steady_clock::now();
        using Callable = std::remove_reference_t<ProcessFn>;
        dispatchActiveIdx_ = activeIdx;
        dispatchActiveCount_ = nActive;
        dispatchFrames_ = frames;
        dispatchChunk_ = chunk;
        dispatchWorkerCount_ = activeWorkers;
        dispatchFunction_ = &invokeProcess_<Callable>;
        dispatchContext_ = const_cast<void*>(
            static_cast<const void*>(std::addressof(processVoiceBlock)));
        workerFailed_.store(false, std::memory_order_relaxed);
        completedWorkers_.store(0, std::memory_order_relaxed);

        // Release publishes the entire immutable job snapshot to the workers.
        dispatchGeneration_.fetch_add(1, std::memory_order_release);
        dispatchGeneration_.notify_all();

        alignas(32) float mainL[512]{};
        alignas(32) float mainR[512]{};
        alignas(32) float voiceL[512];
        alignas(32) float voiceR[512];
        bool mainFailed = false;
        const size_t mainEnd = std::min(chunk, nActive);
        try {
            for (size_t index = 0; index < mainEnd; ++index) {
                processVoiceBlock(activeIdx[index], voiceL, voiceR, frames);
                SimdWide::scaleAdd(mainL, voiceL, 1.0f, frames);
                SimdWide::scaleAdd(mainR, voiceR, 1.0f, frames);
            }
        } catch (...) {
            mainFailed = true;
            Simd::clear(mainL, frames);
            Simd::clear(mainR, frames);
        }

        // Wait for all fixed workers, not just workers assigned non-empty
        // ranges. No worker may still be observing this generation when the
        // callback reuses the shared job snapshot for the next audio block.
        const size_t completionTarget = workerThreads_.size();
        const auto workerWaitBegin = std::chrono::steady_clock::now();
        size_t completed = completedWorkers_.load(std::memory_order_acquire);
        while (completed < completionTarget) {
            completedWorkers_.wait(completed, std::memory_order_acquire);
            completed = completedWorkers_.load(std::memory_order_acquire);
        }
        const auto workerWaitEnd = std::chrono::steady_clock::now();
        const uint64_t workerWaitNs = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                workerWaitEnd - workerWaitBegin).count());
        lastWorkerWaitNanoseconds_.store(workerWaitNs, std::memory_order_relaxed);
        updateMaximum_(maxWorkerWaitNanoseconds_, workerWaitNs);

        if (mainFailed || workerFailed_.load(std::memory_order_acquire)) {
            recordDispatchDuration_(dispatchBegin);
            throw std::runtime_error("Parallel voice-render worker failed");
        }

        SimdWide::scaleAdd(left, mainL, 1.0f, frames);
        SimdWide::scaleAdd(right, mainR, 1.0f, frames);

        if (cfg_.useParallelReduce && activeWorkers >= 4) {
            parallelReduce_(left, right, frames, activeWorkers);
        } else {
            for (size_t worker = 0; worker < activeWorkers; ++worker) {
#if SFS_HAS_AVX2
                if (cfg_.usePrefetchMix) {
                    scaleAdd_prefetch(left, workerL_[worker].data(), 1.0f, frames);
                    scaleAdd_prefetch(right, workerR_[worker].data(), 1.0f, frames);
                } else
#endif
                {
                    SimdWide::scaleAdd(left, workerL_[worker].data(), 1.0f, frames);
                    SimdWide::scaleAdd(right, workerR_[worker].data(), 1.0f, frames);
                }
            }
        }
        recordDispatchDuration_(dispatchBegin);
    }

private:
    using ProcessFunction = void (*)(void*, size_t, float*, float*, size_t);

    template <typename Callable>
    static void invokeProcess_(void* context, size_t voiceIndex,
                               float* left, float* right,
                               size_t frames) {
        (*static_cast<Callable*>(context))(
            voiceIndex, left, right, frames);
    }

    template <typename ProcessFn>
    void renderSerial_(const size_t* activeIdx, size_t nActive,
                       float* left, float* right, size_t frames,
                       ProcessFn&& processVoiceBlock) {
        alignas(32) float voiceL[512];
        alignas(32) float voiceR[512];
        for (size_t index = 0; index < nActive; ++index) {
            processVoiceBlock(activeIdx[index], voiceL, voiceR, frames);
#if SFS_HAS_AVX2
            if (cfg_.usePrefetchMix) {
                scaleAdd_prefetch(left, voiceL, 1.0f, frames);
                scaleAdd_prefetch(right, voiceR, 1.0f, frames);
            } else
#endif
            {
                SimdWide::scaleAdd(left, voiceL, 1.0f, frames);
                SimdWide::scaleAdd(right, voiceR, 1.0f, frames);
            }
        }
    }

    static void updateMaximum_(std::atomic<uint64_t>& target,
                               uint64_t value) noexcept {
        uint64_t observed = target.load(std::memory_order_relaxed);
        while (observed < value &&
               !target.compare_exchange_weak(
                   observed, value, std::memory_order_relaxed,
                   std::memory_order_relaxed)) {
        }
    }

    void recordDispatchDuration_(
        std::chrono::steady_clock::time_point begin) noexcept {
        const auto end = std::chrono::steady_clock::now();
        const uint64_t elapsed = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                end - begin).count());
        lastDispatchNanoseconds_.store(elapsed, std::memory_order_relaxed);
        updateMaximum_(maxDispatchNanoseconds_, elapsed);
        dispatchCount_.fetch_add(1, std::memory_order_relaxed);
    }

    void ensureWorkers_(size_t count) {
        workerL_.resize(count);
        workerR_.resize(count);
        workerStats_ = std::make_unique<PaddedAtomicU64[]>(count);
        for (size_t worker = 0; worker < count; ++worker) {
            workerL_[worker].resize(512);
            workerR_[worker].resize(512);
            workerStats_[worker].value.store(0, std::memory_order_relaxed);
        }
    }

    void stopWorkers_() noexcept {
        if (workerThreads_.empty())
            return;
        stopping_.store(true, std::memory_order_release);
        dispatchGeneration_.fetch_add(1, std::memory_order_release);
        dispatchGeneration_.notify_all();
        for (auto& worker : workerThreads_)
            if (worker.joinable())
                worker.join();
        workerThreads_.clear();
    }

    void workerLoop_(size_t workerIndex) noexcept {
        uint64_t observedGeneration = 0;
        for (;;) {
            const uint64_t generation =
                dispatchGeneration_.load(std::memory_order_acquire);
            if (generation == observedGeneration) {
                dispatchGeneration_.wait(
                    observedGeneration, std::memory_order_acquire);
                continue;
            }
            observedGeneration = generation;

            if (stopping_.load(std::memory_order_acquire))
                return;
            if (workerIndex < dispatchWorkerCount_) {
                const size_t begin = (workerIndex + 1) * dispatchChunk_;
                const size_t end = std::min(
                    begin + dispatchChunk_, dispatchActiveCount_);
                float* const outL = workerL_[workerIndex].data();
                float* const outR = workerR_[workerIndex].data();
                Simd::clear(outL, dispatchFrames_);
                Simd::clear(outR, dispatchFrames_);

                alignas(32) float voiceL[512];
                alignas(32) float voiceR[512];
                try {
                    for (size_t index = begin; index < end; ++index) {
                        dispatchFunction_(
                            dispatchContext_, dispatchActiveIdx_[index],
                            voiceL, voiceR, dispatchFrames_);
    #if SFS_HAS_AVX2
                        scaleAdd_prefetch(
                            outL, voiceL, 1.0f, dispatchFrames_);
                        scaleAdd_prefetch(
                            outR, voiceR, 1.0f, dispatchFrames_);
    #else
                        SimdWide::scaleAdd(
                            outL, voiceL, 1.0f, dispatchFrames_);
                        SimdWide::scaleAdd(
                            outR, voiceR, 1.0f, dispatchFrames_);
    #endif
                    }
                    workerStats_[workerIndex].value.fetch_add(
                        end - begin, std::memory_order_relaxed);
                } catch (...) {
                    workerFailed_.store(true, std::memory_order_release);
                    Simd::clear(outL, dispatchFrames_);
                    Simd::clear(outR, dispatchFrames_);
                }

            }

            // Every worker acknowledges every generation, including inactive
            // slots. This prevents a slow no-op worker from observing a later
            // block's context after the callback has reused the job snapshot.
            // Use an acquire-release RMW chain so the callback's final acquire
            // observes writes from every worker, not just the final worker.
            completedWorkers_.fetch_add(1, std::memory_order_acq_rel);
            completedWorkers_.notify_one();
        }
    }

    void parallelReduce_(float* left, float* right,
                         size_t frames, size_t workers) noexcept {
        size_t step = 1;
        while (step < workers) {
            for (size_t worker = 0; worker + step < workers;
                 worker += 2 * step) {
                SimdWide::scaleAdd(
                    workerL_[worker].data(),
                    workerL_[worker + step].data(), 1.0f, frames);
                SimdWide::scaleAdd(
                    workerR_[worker].data(),
                    workerR_[worker + step].data(), 1.0f, frames);
            }
            step *= 2;
        }
        SimdWide::scaleAdd(left, workerL_[0].data(), 1.0f, frames);
        SimdWide::scaleAdd(right, workerR_[0].data(), 1.0f, frames);
    }

    ParallelRenderConfig cfg_;
    std::vector<std::thread> workerThreads_;
    std::vector<AlignedFloatBuffer> workerL_;
    std::vector<AlignedFloatBuffer> workerR_;
    std::unique_ptr<PaddedAtomicU64[]> workerStats_;

    // One render call at a time is expected for each audio engine instance.
    // Generation release/acquire publishes this callback-owned job snapshot.
    std::atomic<uint64_t> dispatchGeneration_{0};
    std::atomic<size_t> completedWorkers_{0};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> workerFailed_{false};
    std::atomic<uint64_t> dispatchCount_{0};
    std::atomic<uint64_t> lastWorkerWaitNanoseconds_{0};
    std::atomic<uint64_t> maxWorkerWaitNanoseconds_{0};
    std::atomic<uint64_t> lastDispatchNanoseconds_{0};
    std::atomic<uint64_t> maxDispatchNanoseconds_{0};
    const size_t* dispatchActiveIdx_ = nullptr;
    size_t dispatchActiveCount_ = 0;
    size_t dispatchFrames_ = 0;
    size_t dispatchChunk_ = 0;
    size_t dispatchWorkerCount_ = 0;
    ProcessFunction dispatchFunction_ = nullptr;
    void* dispatchContext_ = nullptr;
};

// Parallel for-loop helper for offline measurement (index space)
inline void parallelFor(size_t begin, size_t end, ThreadPool& pool,
                        const std::function<void(size_t)>& fn) {
    // Treat reversed and empty half-open ranges as no work; subtracting
    // unsigned indices before this check would otherwise wrap to a huge size.
    if (end <= begin) return;
    const size_t n = end - begin;
    const size_t workers = std::max<size_t>(1, pool.size());
    const size_t chunk = (n + workers - 1) / workers;
    try {
        for (size_t w = 0; w < workers; ++w) {
            size_t b = begin + w * chunk;
            if (b >= end) break;
            size_t e = std::min(b + chunk, end);
            pool.enqueue([&fn, b, e]() {
                for (size_t i = b; i < e; ++i) fn(i);
            });
        }
    } catch (...) {
        // Submitted jobs capture fn by reference. Join them before unwinding
        // so a later queue-allocation failure cannot leave dangling captures.
        pool.wait();
        throw;
    }
    pool.wait();
}

} // namespace sfs
