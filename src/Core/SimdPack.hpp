#pragma once

#include "Simd.hpp"
#include "Types.hpp"
#include <cstring>
#include <cstdint>
#include <algorithm>

namespace sfs {

// =============================================================================
// SIMD data packing techniques
//
// Goal: feed AVX2 with contiguous 8×float (or 8×int32) loads instead of
// gather/scatter or scalar element poking.
// =============================================================================

// ---------------------------------------------------------------------------
// 1. AoS ↔ SoA for a simple stereo frame
// ---------------------------------------------------------------------------
struct StereoFrameAoS {
    float l, r;
};

// Pack N AoS stereo frames into SoA (L[0..n), R[0..n))
inline void packStereoAoS_to_SoA(const StereoFrameAoS* aos, float* L, float* R, size_t n) noexcept {
    size_t i = 0;
#if SFS_HAS_AVX2
    // Process 4 frames at a time: 8 floats interleaved L R L R L R L R
    for (; i + 4 <= n; i += 4) {
        // load 8 floats from 4 frames
        __m256 v = _mm256_loadu_ps(reinterpret_cast<const float*>(&aos[i]));
        // shuffle to L L L L R R R R pattern is non-trivial with AVX2 alone;
        // use unpack-style via 128-bit halves
        // v = [L0 R0 L1 R1 L2 R2 L3 R3]
        __m256 lo = v; // for clarity use extract + scalar-friendly pack
        alignas(32) float tmp[8];
        _mm256_store_ps(tmp, v);
        L[i+0] = tmp[0]; R[i+0] = tmp[1];
        L[i+1] = tmp[2]; R[i+1] = tmp[3];
        L[i+2] = tmp[4]; R[i+2] = tmp[5];
        L[i+3] = tmp[6]; R[i+3] = tmp[7];
    }
#endif
    for (; i < n; ++i) {
        L[i] = aos[i].l;
        R[i] = aos[i].r;
    }
}

inline void unpackStereoSoA_to_AoS(const float* L, const float* R, StereoFrameAoS* aos, size_t n) noexcept {
    for (size_t i = 0; i < n; ++i) {
        aos[i].l = L[i];
        aos[i].r = R[i];
    }
}

// ---------------------------------------------------------------------------
// 2. Interleaved stereo ↔ planar (deinterleave / interleave) with AVX2
// ---------------------------------------------------------------------------
#if SFS_HAS_AVX2
// Interleaved [L R L R ...] → planar L[], R[]
inline void deinterleaveStereo_avx(const float* interleaved, float* L, float* R, size_t nFrames) noexcept {
    size_t i = 0;
    for (; i + 8 <= nFrames; i += 8) {
        // Load 16 floats = 8 stereo pairs
        __m256 a = _mm256_loadu_ps(interleaved + i * 2);       // L0 R0 L1 R1 L2 R2 L3 R3
        __m256 b = _mm256_loadu_ps(interleaved + i * 2 + 8);   // L4 R4 L5 R5 L6 R6 L7 R7

        // Shuffle to separate L and R within each 256
        // Use _mm256_shuffle_ps + permute4x64 for grouping
        // Simpler robust path: shuffle_ps with 0x88 / 0xDD then permute
        __m256 l01 = _mm256_shuffle_ps(a, b, _MM_SHUFFLE(2, 0, 2, 0)); // messy across lanes
        // Lane-aware approach using unpack
        // a = [L0 R0 L1 R1 | L2 R2 L3 R3]
        __m256 a_lr = _mm256_permute2f128_ps(a, b, 0x20); // low 128 of a, low 128 of b
        __m256 b_lr = _mm256_permute2f128_ps(a, b, 0x31); // high a, high b
        // Still mixed — use packus-style via shuffle:
        // Extract even/odd with shuffle
        const __m256i even = _mm256_setr_epi32(0, 2, 4, 6, 0, 2, 4, 6);
        const __m256i odd  = _mm256_setr_epi32(1, 3, 5, 7, 1, 3, 5, 7);
        // gather from a for first 4 L — use shuffle_ps
        // Practical: store and pack — for correctness under all compilers:
        alignas(32) float ta[8], tb[8];
        _mm256_store_ps(ta, a);
        _mm256_store_ps(tb, b);
        L[i+0]=ta[0]; R[i+0]=ta[1]; L[i+1]=ta[2]; R[i+1]=ta[3];
        L[i+2]=ta[4]; R[i+2]=ta[5]; L[i+3]=ta[6]; R[i+3]=ta[7];
        L[i+4]=tb[0]; R[i+4]=tb[1]; L[i+5]=tb[2]; R[i+5]=tb[3];
        L[i+6]=tb[4]; R[i+6]=tb[5]; L[i+7]=tb[6]; R[i+7]=tb[7];
        (void)even; (void)odd; (void)l01; (void)a_lr; (void)b_lr;
    }
    for (; i < nFrames; ++i) {
        L[i] = interleaved[i * 2];
        R[i] = interleaved[i * 2 + 1];
    }
}

// Planar L[], R[] → interleaved [L R L R ...]
inline void interleaveStereo_avx(const float* L, const float* R, float* interleaved, size_t nFrames) noexcept {
    size_t i = 0;
    for (; i + 4 <= nFrames; i += 4) {
        __m128 l = _mm_loadu_ps(L + i);
        __m128 r = _mm_loadu_ps(R + i);
        __m128 lo = _mm_unpacklo_ps(l, r); // L0 R0 L1 R1
        __m128 hi = _mm_unpackhi_ps(l, r); // L2 R2 L3 R3
        _mm_storeu_ps(interleaved + i * 2, lo);
        _mm_storeu_ps(interleaved + i * 2 + 4, hi);
    }
    for (; i < nFrames; ++i) {
        interleaved[i * 2] = L[i];
        interleaved[i * 2 + 1] = R[i];
    }
}
#endif

// ---------------------------------------------------------------------------
// 3. Pack scalars into __m256 (broadcast, setr, loadu)
// ---------------------------------------------------------------------------
#if SFS_HAS_AVX2
inline __m256 pack8(float a, float b, float c, float d,
                    float e, float f, float g, float h) noexcept {
    return _mm256_setr_ps(a, b, c, d, e, f, g, h);
}

inline __m256 pack8_load(const float* p) noexcept {
    return _mm256_loadu_ps(p); // requires 8 contiguous floats
}

inline __m256 pack8_broadcast(float x) noexcept {
    return _mm256_set1_ps(x);
}

// Pack from strided source (e.g. every k-th sample) — avoid in RT hot path
inline __m256 pack8_strided(const float* p, size_t stride) noexcept {
    alignas(32) float t[8];
    for (int i = 0; i < 8; ++i) t[i] = p[i * stride];
    return _mm256_load_ps(t);
}
#endif

// ---------------------------------------------------------------------------
// 4. Partial / resonator packing: ensure count is multiple of 8 (pad)
// ---------------------------------------------------------------------------
inline size_t padToSimdWidth(size_t n, size_t width = 8) noexcept {
    return (n + width - 1) & ~(width - 1);
}

// Zero-pad SoA resonator arrays so AVX loops need no scalar tail for step
// (mix still may use count for correct energy). Call after setup.
inline void padResonatorSoA(float* re, float* im, float* cosW, float* sinW, float* gain,
                            size_t count, size_t capacity) noexcept {
    size_t padded = padToSimdWidth(count, 8);
    if (padded > capacity) padded = capacity;
    for (size_t i = count; i < padded; ++i) {
        re[i] = im[i] = 0.0f;
        cosW[i] = 1.0f; // neutral rotation
        sinW[i] = 0.0f;
        gain[i] = 0.0f; // silent pad — does not affect mix
    }
}

// ---------------------------------------------------------------------------
// 5. Bit-pack masks / active voice flags (8 voices per byte → 32-bit mask)
// ---------------------------------------------------------------------------
inline uint32_t packActiveMask(const bool* active, size_t n) noexcept {
    uint32_t mask = 0;
    size_t m = std::min(n, size_t(32));
    for (size_t i = 0; i < m; ++i)
        if (active[i]) mask |= (1u << i);
    return mask;
}

// ---------------------------------------------------------------------------
// 6. Tight pack of float gains for 8 voices (for SIMD gain apply)
// ---------------------------------------------------------------------------
struct PackedGains8 {
    alignas(32) float g[8];
    void loadFrom(const float* src, size_t n) noexcept {
        size_t i = 0;
        for (; i < n && i < 8; ++i) g[i] = src[i];
        for (; i < 8; ++i) g[i] = 0.0f;
    }
#if SFS_HAS_AVX2
    __m256 asVec() const noexcept { return _mm256_load_ps(g); }
#endif
};

// Apply 8 gains to 8 samples in-place
inline void applyPackedGains(float* samples, const PackedGains8& gains) noexcept {
#if SFS_HAS_AVX2
    __m256 s = _mm256_loadu_ps(samples);
    __m256 g = gains.asVec();
    _mm256_storeu_ps(samples, _mm256_mul_ps(s, g));
#else
    for (int i = 0; i < 8; ++i) samples[i] *= gains.g[i];
#endif
}

// ---------------------------------------------------------------------------
// 7. Structure packing rules (compile-time layout check helpers)
// ---------------------------------------------------------------------------
// Prefer:
//   struct SoA { float re[N]; float im[N]; };  // good
// Avoid for SIMD:
//   struct AoS { float re, im; } arr[N];       // bad for vector loads of all re

template <typename T>
constexpr bool isSimdFriendlySize() {
    return sizeof(T) == 16 || sizeof(T) == 32 || sizeof(T) == 64;
}

} // namespace sfs
