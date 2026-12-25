#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace sfs {

// =============================================================================
// Cache-line false sharing mitigations
// =============================================================================

#if defined(__cpp_lib_hardware_interference_size)
  // Prefer standard constant when available (C++17)
  #include <new>
  constexpr size_t kCacheLineSize = std::hardware_destructive_interference_size;
#else
  constexpr size_t kCacheLineSize = 64; // x86-64 / typical ARM
#endif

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
