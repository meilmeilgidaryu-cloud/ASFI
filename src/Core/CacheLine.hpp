#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace sfs {

// =============================================================================
// Cache-line false sharing mitigations
// =============================================================================

// Keep the layout deterministic across compiler flags and standard libraries.
constexpr size_t kCacheLineSize = 64; // x86-64 / typical ARM cache line

// Wrap T so each instance occupies (at least) one full cache line.
template <typename T>
struct alignas(kCacheLineSize) CacheLinePadded {
    T value{};

    CacheLinePadded() = default;
    explicit CacheLinePadded(const T& v) : value(v) {}
    CacheLinePadded& operator=(const T& v) { value = v; return *this; }

    T& get() noexcept { return value; }
    const T& get() const noexcept { return value; }
};

// Per-worker exclusive data — adjacent workers won't share a line
template <typename T>
struct alignas(kCacheLineSize) WorkerSlot {
    T data{};
};

using PaddedAtomicU64 = CacheLinePadded<std::atomic<uint64_t>>;
using PaddedAtomicSize = CacheLinePadded<std::atomic<size_t>>;

} // namespace sfs
