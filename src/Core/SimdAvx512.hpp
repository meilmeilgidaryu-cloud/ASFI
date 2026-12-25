#pragma once

#include "Simd.hpp"
#include "SimdAlign.hpp"
#include <cstdint>

// =============================================================================
// AVX-512 extensions (optional)
//
// 512-bit registers → 16× float per instruction.
// Requires both compile-time support and runtime CPU detection.
// Fallback: existing AVX2 / scalar paths in Simd.hpp.
// =============================================================================

#if defined(__AVX512F__)
  #define SFS_HAS_AVX512_COMPILE 1
  #include <immintrin.h>
#else
  #define SFS_HAS_AVX512_COMPILE 0
#endif

namespace sfs {

inline bool cpuHasAvx512F() noexcept {
    static const bool v = []() {
        CpuFeatures f = CpuFeatures::detect();
        return f.avx512;
    }();
    return v;
}

#if SFS_HAS_AVX512_COMPILE

// ---------------------------------------------------------------------------
// Clear / scaleAdd / sumSquares — 16-wide
// ---------------------------------------------------------------------------
inline void clear_avx512(float* dst, size_t n) noexcept {
    const __m512 z = _mm512_setzero_ps();
    size_t i = 0;
    if (isAligned(dst, 64)) {
        for (; i + 16 <= n; i += 16)
            _mm512_store_ps(dst + i, z);
    } else {
        for (; i + 16 <= n; i += 16)
            _mm512_storeu_ps(dst + i, z);
    }
    for (; i < n; ++i) dst[i] = 0.0f;
}

inline void scaleAdd_avx512(float* dst, const float* src, float gain, size_t n) noexcept {
    const __m512 g = _mm512_set1_ps(gain);
    size_t i = 0;
    const bool al = isAligned(dst, 64) && isAligned(src, 64);
    for (; i + 16 <= n; i += 16) {
        __m512 d = al ? _mm512_load_ps(dst + i) : _mm512_loadu_ps(dst + i);
        __m512 s = al ? _mm512_load_ps(src + i) : _mm512_loadu_ps(src + i);
        d = _mm512_fmadd_ps(s, g, d);
        if (al) _mm512_store_ps(dst + i, d);
        else    _mm512_storeu_ps(dst + i, d);
    }
    for (; i < n; ++i) dst[i] += src[i] * gain;
}

inline float sumSquares_avx512(const float* src, size_t n) noexcept {
    __m512 acc = _mm512_setzero_ps();
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m512 v = _mm512_loadu_ps(src + i);
        acc = _mm512_fmadd_ps(v, v, acc);
    }
    // reduce 16 floats
    float sum = _mm512_reduce_add_ps(acc);
    for (; i < n; ++i) sum += src[i] * src[i];
    return sum;
}

inline void softClip_avx512(float* data, size_t n) noexcept {
    const __m512 one = _mm512_set1_ps(1.0f);
    const __m512 sign_mask = _mm512_set1_ps(-0.0f);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m512 x = _mm512_loadu_ps(data + i);
        __m512 ax = _mm512_andnot_ps(sign_mask, x);
        __m512 y = _mm512_div_ps(x, _mm512_add_ps(one, ax));
        _mm512_storeu_ps(data + i, y);
    }
    for (; i < n; ++i) {
        float x = data[i];
        data[i] = x / (1.0f + (x >= 0 ? x : -x));
    }
}

// ---------------------------------------------------------------------------
// 16-wide resonator step (one ZMM = 16 partials)
// ---------------------------------------------------------------------------
inline void resonatorStep16_avx512(float* re, float* im,
                                   const float* cosW, const float* sinW) noexcept {
    __m512 r = _mm512_loadu_ps(re);
    __m512 m = _mm512_loadu_ps(im);
    __m512 c = _mm512_loadu_ps(cosW);
    __m512 s = _mm512_loadu_ps(sinW);
    __m512 nr = _mm512_fmsub_ps(r, c, _mm512_mul_ps(m, s)); // r*c - m*s
    __m512 ni = _mm512_fmadd_ps(r, s, _mm512_mul_ps(m, c)); // r*s + m*c
    _mm512_storeu_ps(re, nr);
    _mm512_storeu_ps(im, ni);
}

inline void resonatorStep16_avx512_aligned(float* re, float* im,
                                           const float* cosW, const float* sinW) noexcept {
    __m512 r = _mm512_load_ps(re);
    __m512 m = _mm512_load_ps(im);
    __m512 c = _mm512_load_ps(cosW);
    __m512 s = _mm512_load_ps(sinW);
    __m512 nr = _mm512_fmsub_ps(r, c, _mm512_mul_ps(m, s));
    __m512 ni = _mm512_fmadd_ps(r, s, _mm512_mul_ps(m, c));
    _mm512_store_ps(re, nr);
    _mm512_store_ps(im, ni);
}

inline float mixPartials16_avx512(const float* re, const float* gain, size_t count) noexcept {
    __m512 acc = _mm512_setzero_ps();
    size_t i = 0;
    for (; i + 16 <= count; i += 16) {
        __m512 r = _mm512_loadu_ps(re + i);
        __m512 g = _mm512_loadu_ps(gain + i);
        acc = _mm512_fmadd_ps(r, g, acc);
    }
    float sum = _mm512_reduce_add_ps(acc);
    for (; i < count; ++i) sum += re[i] * gain[i];
    return sum;
}

// ---------------------------------------------------------------------------
// Masked tail (AVX-512 specialty): process remainder without scalar loop
// ---------------------------------------------------------------------------
inline void scaleAdd_avx512_masked(float* dst, const float* src, float gain, size_t n) noexcept {
    const __m512 g = _mm512_set1_ps(gain);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m512 d = _mm512_loadu_ps(dst + i);
        __m512 s = _mm512_loadu_ps(src + i);
        _mm512_storeu_ps(dst + i, _mm512_fmadd_ps(s, g, d));
    }
    const size_t rem = n - i;
    if (rem) {
        __mmask16 mask = static_cast<__mmask16>((1u << rem) - 1u);
        __m512 d = _mm512_maskz_loadu_ps(mask, dst + i);
        __m512 s = _mm512_maskz_loadu_ps(mask, src + i);
        d = _mm512_fmadd_ps(s, g, d);
        _mm512_mask_storeu_ps(dst + i, mask, d);
    }
}

#endif // SFS_HAS_AVX512_COMPILE

// ---------------------------------------------------------------------------
// Unified dispatch: AVX-512 → AVX2 → scalar
// ---------------------------------------------------------------------------
struct SimdWide {
    static void clear(float* dst, size_t n) noexcept {
#if SFS_HAS_AVX512_COMPILE
        if (cpuHasAvx512F()) { clear_avx512(dst, n); return; }
#endif
        Simd::clear(dst, n);
    }

    static void scaleAdd(float* dst, const float* src, float gain, size_t n) noexcept {
#if SFS_HAS_AVX512_COMPILE
        if (cpuHasAvx512F()) {
            scaleAdd_avx512_masked(dst, src, gain, n);
            return;
        }
#endif
        Simd::scaleAdd(dst, src, gain, n);
    }

    static float sumSquares(const float* src, size_t n) noexcept {
#if SFS_HAS_AVX512_COMPILE
        if (cpuHasAvx512F()) return sumSquares_avx512(src, n);
#endif
        return Simd::sumSquares(src, n);
    }

    static void softClip(float* data, size_t n) noexcept {
#if SFS_HAS_AVX512_COMPILE
        if (cpuHasAvx512F()) { softClip_avx512(data, n); return; }
#endif
#if SFS_HAS_AVX2
        if (CpuFeatures::detect().avx2) {
            // from SimdAdvanced
        }
#endif
        Simd::softClip(data, n);
    }
};

} // namespace sfs
