#pragma once

#include "Types.hpp"
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#include <type_traits>

#if defined(__AVX2__) || (defined(_MSC_VER) && defined(__AVX2__))
  #include <immintrin.h>
#endif

#if defined(_MSC_VER)
  #include <malloc.h>
#endif

namespace sfs {

// =============================================================================
// SIMD memory alignment
//
// AVX2 natural alignment = 32 bytes (256-bit)
// SSE                    = 16 bytes
// Cache line (typical)   = 64 bytes  (false-sharing / NT store friendly)
// =============================================================================

constexpr size_t kAlignSSE   = 16;
constexpr size_t kAlignAVX   = 32;
constexpr size_t kAlignAVX512 = 64;
constexpr size_t kAlignCache = 64;

constexpr size_t kSimdAlignment = kAlignAVX; // project default

// ---------------------------------------------------------------------------
// Runtime checks
// ---------------------------------------------------------------------------
inline bool isAligned(const void* p, size_t alignment) noexcept {
    return (reinterpret_cast<uintptr_t>(p) & (alignment - 1)) == 0;
}

inline bool isAligned32(const void* p) noexcept { return isAligned(p, 32); }
inline bool isAligned64(const void* p) noexcept { return isAligned(p, 64); }

// Round size up so that an array of `count` floats ends on an alignment boundary
inline size_t alignFloatCount(size_t count, size_t alignmentBytes = 32) noexcept {
    const size_t elems = alignmentBytes / sizeof(float); // 8 for 32-byte
    return (count + elems - 1) & ~(elems - 1);
}

// ---------------------------------------------------------------------------
// Aligned allocation (cross-platform)
// ---------------------------------------------------------------------------
inline void* alignedAlloc(size_t bytes, size_t alignment = kSimdAlignment) {
    if (bytes == 0) return nullptr;
#if defined(_MSC_VER)
    void* p = _aligned_malloc(bytes, alignment);
    if (!p) throw std::bad_alloc();
    return p;
#else
    void* p = nullptr;
    if (posix_memalign(&p, alignment, bytes) != 0 || !p)
        throw std::bad_alloc();
    return p;
#endif
}

inline void alignedFree(void* p) noexcept {
    if (!p) return;
#if defined(_MSC_VER)
    _aligned_free(p);
#else
    std::free(p);
#endif
}

template <typename T>
T* alignedAllocT(size_t count, size_t alignment = kSimdAlignment) {
    static_assert(std::is_trivially_destructible_v<T>);
    return static_cast<T*>(alignedAlloc(count * sizeof(T), alignment));
}

// ---------------------------------------------------------------------------
// Stack / member alignment helpers
// ---------------------------------------------------------------------------
// Use: alignas(32) float buf[512];
// Or:  SIMD_ALIGN float buf[512];
#define SFS_SIMD_ALIGN alignas(sfs::kSimdAlignment)
#define SFS_CACHE_ALIGN alignas(sfs::kAlignCache)

// ---------------------------------------------------------------------------
// AlignedArray<T, N> — fixed-size, 32-byte aligned storage
// ---------------------------------------------------------------------------
template <typename T, size_t N, size_t Align = kSimdAlignment>
struct alignas(Align) AlignedArray {
    T data[N];

    T* begin() noexcept { return data; }
    T* end() noexcept { return data + N; }
    const T* begin() const noexcept { return data; }
    const T* end() const noexcept { return data + N; }
    T& operator[](size_t i) noexcept { return data[i]; }
    const T& operator[](size_t i) const noexcept { return data[i]; }
    T* ptr() noexcept { return data; }
    const T* ptr() const noexcept { return data; }
    static constexpr size_t size() noexcept { return N; }
    bool aligned() const noexcept { return isAligned(data, Align); }
};

// ---------------------------------------------------------------------------
// Choose load/store intrinsic based on alignment
// ---------------------------------------------------------------------------
#if defined(__AVX2__) || (defined(_MSC_VER) && defined(__AVX2__))
inline __m256 load_ps_auto(const float* p) noexcept {
    if (isAligned32(p))
        return _mm256_load_ps(p);
    return _mm256_loadu_ps(p);
}

inline void store_ps_auto(float* p, __m256 v) noexcept {
    if (isAligned32(p))
        _mm256_store_ps(p, v);
    else
        _mm256_storeu_ps(p, v);
}

// Non-temporal store — requires 32-byte alignment
inline void stream_ps_aligned(float* p, __m256 v) noexcept {
    // caller must guarantee alignment
    _mm256_stream_ps(p, v);
}
#endif

// ---------------------------------------------------------------------------
// Over-aligned new for heap objects that contain AVX buffers
// ---------------------------------------------------------------------------
// Example:
//   auto* v = OverAligned<Voice>::create();
//   OverAligned<Voice>::destroy(v);
template <typename T, size_t Align = kSimdAlignment>
struct OverAligned {
    static T* create() {
        void* mem = alignedAlloc(sizeof(T), Align);
        return new (mem) T();
    }
    template <typename... Args>
    static T* create(Args&&... args) {
        void* mem = alignedAlloc(sizeof(T), Align);
        return new (mem) T(std::forward<Args>(args)...);
    }
    static void destroy(T* p) noexcept {
        if (!p) return;
        p->~T();
        alignedFree(p);
    }
};

} // namespace sfs
