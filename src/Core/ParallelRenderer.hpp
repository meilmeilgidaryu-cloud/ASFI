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
#include <stdexcept>

namespace sfs {

// =============================================================================
// SIMD × Multithread parallel audio renderer
//
// Strategy:
//   1. Partition active voices into contiguous chunks (one chunk per worker)
//   2. Each worker: Voice::processBlock (internal AVX2 partials) → private
//      aligned L/R buffers
//   3. Main thread: SIMD scaleAdd reduction of worker buffers
//   4. Optional: parallel reduction tree when worker count is high
//
// No shared mutable DSP state between workers (voices are exclusive).
// =============================================================================

struct ParallelRenderConfig {
    size_t minVoicesForParallel = 12;   // below this, serial is faster
    size_t maxWorkers = 0;              // 0 = hardware_concurrency - 1
    bool   usePrefetchMix = true;
    bool   useParallelReduce = true;    // tree-reduce worker buffers
    bool   useParallel = true;          // false keeps only the allocation-free serial path
};

class ParallelVoiceRenderer {
public:
    explicit ParallelVoiceRenderer(ParallelRenderConfig cfg = {})
        : cfg_(cfg) {
        // Some realtime clients intentionally use only the serial renderer.
        // Do not create idle worker threads for those instances.
        if (!cfg_.useParallel)
            return;

        size_t n = cfg_.maxWorkers;
        if (n == 0) {
            n = std::thread::hardware_concurrency();
            if (n == 0) n = 4;
            if (n > 1) --n;
        }
        n = std::max<size_t>(1, n);
        pool_ = std::make_unique<ThreadPool>(n);
        ensureWorkers(n);
    }

    size_t workerCount() const noexcept { return workerL_.size(); }

    // Render active voices into left/right (already cleared by caller).
    // processVoiceBlock(voiceIndex, float* L, float* R, nFrames) must fill L/R.
    template <typename ProcessFn>
    void render(const size_t* activeIdx, size_t nActive,
                float* left, float* right, size_t nFrames,
                ProcessFn&& processVoiceBlock) {
        if (nActive == 0 || nFrames == 0) return;

        if (nActive < cfg_.minVoicesForParallel || workerL_.empty()) {
            // Serial SIMD path
            alignas(32) float tL[512];
            alignas(32) float tR[512];
            size_t n = std::min(nFrames, size_t(512));
            for (size_t a = 0; a < nActive; ++a) {
                processVoiceBlock(activeIdx[a], tL, tR, n);
#if SFS_HAS_AVX2
                if (cfg_.usePrefetchMix) {
                    scaleAdd_prefetch(left, tL, 1.0f, n);
                    scaleAdd_prefetch(right, tR, 1.0f, n);
                } else
#endif
                {
                    SimdWide::scaleAdd(left, tL, 1.0f, n);
                    SimdWide::scaleAdd(right, tR, 1.0f, n);
                }
            }
            return;
        }

        const size_t nWorkers = workerL_.size();
        const size_t chunk = (nActive + nWorkers - 1) / nWorkers;
        const size_t n = std::min(nFrames, size_t(512));

        const size_t failedJobsBefore = pool_->failedJobs();
        try {
            for (size_t w = 0; w < nWorkers; ++w) {
                const size_t begin = w * chunk;
                if (begin >= nActive) {
                    // clear unused
                    if (workerL_[w].size() < n) workerL_[w].resize(n);
                    if (workerR_[w].size() < n) workerR_[w].resize(n);
                    Simd::clear(workerL_[w].data(), n);
                    Simd::clear(workerR_[w].data(), n);
                    continue;
                }
                const size_t end = std::min(begin + chunk, nActive);

                pool_->enqueue([this, w, begin, end, n, activeIdx, &processVoiceBlock]() {
                    if (workerL_[w].size() < n) workerL_[w].resize(n);
                    if (workerR_[w].size() < n) workerR_[w].resize(n);
                    Simd::clear(workerL_[w].data(), n);
                    Simd::clear(workerR_[w].data(), n);

                    alignas(32) float localL[512];
                    alignas(32) float localR[512];

                    for (size_t a = begin; a < end; ++a) {
                        processVoiceBlock(activeIdx[a], localL, localR, n);
#if SFS_HAS_AVX2
                        scaleAdd_prefetch(workerL_[w].data(), localL, 1.0f, n);
                        scaleAdd_prefetch(workerR_[w].data(), localR, 1.0f, n);
#else
                        SimdWide::scaleAdd(workerL_[w].data(), localL, 1.0f, n);
                        SimdWide::scaleAdd(workerR_[w].data(), localR, 1.0f, n);
#endif
                    }
                    workerStats_[w].value.fetch_add(end - begin, std::memory_order_relaxed);
                });
            }
        } catch (...) {
            // Some earlier jobs may already hold a reference to
            // processVoiceBlock. Join them before this stack frame unwinds.
            pool_->wait();
            throw;
        }
        pool_->wait();
        if (pool_->failedJobs() != failedJobsBefore)
            throw std::runtime_error("Parallel voice-render worker failed");

        // Reduce worker buffers → master
        if (cfg_.useParallelReduce && nWorkers >= 4) {
            parallelReduce(left, right, n, nWorkers);
        } else {
            for (size_t w = 0; w < nWorkers; ++w) {
                if (w * chunk >= nActive) continue;
#if SFS_HAS_AVX2
                if (cfg_.usePrefetchMix) {
                    scaleAdd_prefetch(left, workerL_[w].data(), 1.0f, n);
                    scaleAdd_prefetch(right, workerR_[w].data(), 1.0f, n);
                } else
#endif
                {
                    SimdWide::scaleAdd(left, workerL_[w].data(), 1.0f, n);
                    SimdWide::scaleAdd(right, workerR_[w].data(), 1.0f, n);
                }
            }
        }
    }

private:
    void ensureWorkers(size_t n) {
        workerL_.resize(n);
        workerR_.resize(n);
        workerStats_ = std::make_unique<PaddedAtomicU64[]>(n);
        for (size_t i = 0; i < n; ++i) {
            workerL_[i].resize(512);
            workerR_[i].resize(512);
            workerStats_[i].value.store(0, std::memory_order_relaxed);
        }
    }

    // Tree reduction: pair workers, SIMD add, then into master
    void parallelReduce(float* left, float* right, size_t n, size_t nWorkers) {
        // First level: pairwise add into even workers (serial on main — buffers small)
        size_t step = 1;
        while (step < nWorkers) {
            for (size_t w = 0; w + step < nWorkers; w += 2 * step) {
                SimdWide::scaleAdd(workerL_[w].data(), workerL_[w + step].data(), 1.0f, n);
                SimdWide::scaleAdd(workerR_[w].data(), workerR_[w + step].data(), 1.0f, n);
            }
            step *= 2;
        }
        SimdWide::scaleAdd(left, workerL_[0].data(), 1.0f, n);
        SimdWide::scaleAdd(right, workerR_[0].data(), 1.0f, n);
    }

    ParallelRenderConfig cfg_;
    std::unique_ptr<ThreadPool> pool_;
    std::vector<AlignedFloatBuffer> workerL_;
    std::vector<AlignedFloatBuffer> workerR_;
    // Per-worker touch counters (debug/profile) — each on own cache line
    std::unique_ptr<PaddedAtomicU64[]> workerStats_;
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
