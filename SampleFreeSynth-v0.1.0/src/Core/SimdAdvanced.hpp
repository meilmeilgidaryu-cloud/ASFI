#pragma once

#include "Simd.hpp"
#include <cmath>

namespace sfs {

// =============================================================================
// Advanced AVX2 techniques for real-time audio
// =============================================================================

#if SFS_HAS_AVX2

// ---------------------------------------------------------------------------
// 1. Fast horizontal sum (tree reduction, fewer dependency stalls)
// ---------------------------------------------------------------------------
inline float hsum256(__m256 v) noexcept {
    // [a b c d e f g h]
    __m128 lo = _mm256_castps256_ps128(v);       // a b c d
    __m128 hi = _mm256_extractf128_ps(v, 1);     // e f g h
    lo = _mm_add_ps(lo, hi);                     // a+e  b+f  c+g  d+h
    __m128 shuf = _mm_movehdup_ps(lo);           // b+f  b+f  d+h  d+h
    lo = _mm_add_ps(lo, shuf);                   // a+e+b+f  …  c+g+d+h …
    shuf = _mm_movehl_ps(shuf, lo);              // c+g+d+h  …
    lo = _mm_add_ss(lo, shuf);
    return _mm_cvtss_f32(lo);
}

// ---------------------------------------------------------------------------
// 2. Dual-accumulator FMA (break dependency chain for higher ILP)
//    sumSquares of two interleaved streams or long buffers
// ---------------------------------------------------------------------------
inline float sumSquares_dualAcc(const float* src, size_t n) noexcept {
    __m256 acc0 = _mm256_setzero_ps();
    __m256 acc1 = _mm256_setzero_ps();
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m256 v0 = _mm256_loadu_ps(src + i);
        __m256 v1 = _mm256_loadu_ps(src + i + 8);
#if SFS_HAS_FMA
        acc0 = _mm256_fmadd_ps(v0, v0, acc0);
        acc1 = _mm256_fmadd_ps(v1, v1, acc1);
#else
        acc0 = _mm256_add_ps(acc0, _mm256_mul_ps(v0, v0));
        acc1 = _mm256_add_ps(acc1, _mm256_mul_ps(v1, v1));
#endif
    }
    __m256 acc = _mm256_add_ps(acc0, acc1);
    for (; i + 8 <= n; i += 8) {
        __m256 v = _mm256_loadu_ps(src + i);
#if SFS_HAS_FMA
        acc = _mm256_fmadd_ps(v, v, acc);
#else
        acc = _mm256_add_ps(acc, _mm256_mul_ps(v, v));
#endif
    }
    float sum = hsum256(acc);
    for (; i < n; ++i) sum += src[i] * src[i];
    return sum;
}

// ---------------------------------------------------------------------------
// 3. Software prefetch for streaming mix (hint next cache line)
// ---------------------------------------------------------------------------
inline void scaleAdd_prefetch(float* dst, const float* src, float gain, size_t n) noexcept {
    const __m256 g = _mm256_set1_ps(gain);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        if (i + 64 < n) {
            _mm_prefetch(reinterpret_cast<const char*>(src + i + 64), _MM_HINT_T0);
            _mm_prefetch(reinterpret_cast<const char*>(dst + i + 64), _MM_HINT_T0);
        }
        __m256 d = _mm256_loadu_ps(dst + i);
        __m256 s = _mm256_loadu_ps(src + i);
#if SFS_HAS_FMA
        d = _mm256_fmadd_ps(s, g, d);
#else
        d = _mm256_add_ps(d, _mm256_mul_ps(s, g));
#endif
        _mm256_storeu_ps(dst + i, d);
    }
    for (; i < n; ++i) dst[i] += src[i] * gain;
}

// ---------------------------------------------------------------------------
// 4. Non-temporal store for large clears (bypass cache when dst won't be
//    re-read soon — e.g. cold output buffer). Use carefully in RT audio.
// ---------------------------------------------------------------------------
inline void clear_streaming(float* dst, size_t n) noexcept {
    const __m256 z = _mm256_setzero_ps();
    size_t i = 0;
    // align to 32
    while (i < n && (reinterpret_cast<uintptr_t>(dst + i) & 31u)) {
        dst[i++] = 0.0f;
    }
    for (; i + 8 <= n; i += 8) {
        _mm256_stream_ps(dst + i, z);
    }
    _mm_sfence(); // ensure visibility before subsequent loads
    for (; i < n; ++i) dst[i] = 0.0f;
}

// ---------------------------------------------------------------------------
// 5. Resonator step with dual 8-wide (16 partials) — higher ILP
// ---------------------------------------------------------------------------
inline void resonatorStep16_avx2(float* re, float* im,
                                 const float* cosW, const float* sinW) noexcept {
    __m256 r0 = _mm256_loadu_ps(re);
    __m256 m0 = _mm256_loadu_ps(im);
    __m256 c0 = _mm256_loadu_ps(cosW);
    __m256 s0 = _mm256_loadu_ps(sinW);
    __m256 r1 = _mm256_loadu_ps(re + 8);
    __m256 m1 = _mm256_loadu_ps(im + 8);
    __m256 c1 = _mm256_loadu_ps(cosW + 8);
    __m256 s1 = _mm256_loadu_ps(sinW + 8);

    // Independent chains → CPU can issue in parallel
    __m256 nr0 = _mm256_sub_ps(_mm256_mul_ps(r0, c0), _mm256_mul_ps(m0, s0));
    __m256 ni0 = _mm256_add_ps(_mm256_mul_ps(r0, s0), _mm256_mul_ps(m0, c0));
    __m256 nr1 = _mm256_sub_ps(_mm256_mul_ps(r1, c1), _mm256_mul_ps(m1, s1));
    __m256 ni1 = _mm256_add_ps(_mm256_mul_ps(r1, s1), _mm256_mul_ps(m1, c1));

    _mm256_storeu_ps(re, nr0);
    _mm256_storeu_ps(im, ni0);
    _mm256_storeu_ps(re + 8, nr1);
    _mm256_storeu_ps(im + 8, ni1);
}

// ---------------------------------------------------------------------------
// 6. Mix + gain with FMA dual accumulate (re*gain summed in two accs)
// ---------------------------------------------------------------------------
inline float mixPartials_dual(const float* re, const float* gain, size_t count) noexcept {
    __m256 acc0 = _mm256_setzero_ps();
    __m256 acc1 = _mm256_setzero_ps();
    size_t i = 0;
    for (; i + 16 <= count; i += 16) {
        __m256 r0 = _mm256_loadu_ps(re + i);
        __m256 g0 = _mm256_loadu_ps(gain + i);
        __m256 r1 = _mm256_loadu_ps(re + i + 8);
        __m256 g1 = _mm256_loadu_ps(gain + i + 8);
#if SFS_HAS_FMA
        acc0 = _mm256_fmadd_ps(r0, g0, acc0);
        acc1 = _mm256_fmadd_ps(r1, g1, acc1);
#else
        acc0 = _mm256_add_ps(acc0, _mm256_mul_ps(r0, g0));
        acc1 = _mm256_add_ps(acc1, _mm256_mul_ps(r1, g1));
#endif
    }
    __m256 acc = _mm256_add_ps(acc0, acc1);
    for (; i + 8 <= count; i += 8) {
        __m256 r = _mm256_loadu_ps(re + i);
        __m256 g = _mm256_loadu_ps(gain + i);
#if SFS_HAS_FMA
        acc = _mm256_fmadd_ps(r, g, acc);
#else
        acc = _mm256_add_ps(acc, _mm256_mul_ps(r, g));
#endif
    }
    float sum = hsum256(acc);
    for (; i < count; ++i) sum += re[i] * gain[i];
    return sum;
}

// ---------------------------------------------------------------------------
// 7. Clamp / soft-saturate 8-wide without branches
// ---------------------------------------------------------------------------
inline __m256 clamp256(__m256 x, __m256 lo, __m256 hi) noexcept {
    return _mm256_min_ps(_mm256_max_ps(x, lo), hi);
}

inline void softClip_fast(float* data, size_t n) noexcept {
    // x / (1 + |x|)  — cheaper than rational 27/9 form, still soft
    const __m256 one = _mm256_set1_ps(1.0f);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256 x = _mm256_loadu_ps(data + i);
        __m256 ax = _mm256_andnot_ps(_mm256_set1_ps(-0.0f), x); // abs
        __m256 y = _mm256_div_ps(x, _mm256_add_ps(one, ax));
        _mm256_storeu_ps(data + i, y);
    }
    for (; i < n; ++i) {
        float x = data[i];
        data[i] = x / (1.0f + std::fabs(x));
    }
}

// ---------------------------------------------------------------------------
// 8. Interleave de-interleave stereo (for deinterleaved processing)
// ---------------------------------------------------------------------------
inline void deinterleaveStereo(const float* interleaved, float* L, float* R, size_t nFrames) noexcept {
    size_t i = 0;
    for (; i + 4 <= nFrames; i += 4) {
        // load 8 samples = 4 stereo pairs
        __m256 v = _mm256_loadu_ps(interleaved + i * 2);
        // shuffle to L L L L R R R R-ish then extract
        // simpler scalar-friendly AVX path:
        alignas(32) float tmp[8];
        _mm256_store_ps(tmp, v);
        L[i+0] = tmp[0]; R[i+0] = tmp[1];
        L[i+1] = tmp[2]; R[i+1] = tmp[3];
        L[i+2] = tmp[4]; R[i+2] = tmp[5];
        L[i+3] = tmp[6]; R[i+3] = tmp[7];
    }
    for (; i < nFrames; ++i) {
        L[i] = interleaved[i * 2];
        R[i] = interleaved[i * 2 + 1];
    }
}

#endif // SFS_HAS_AVX2

// ---------------------------------------------------------------------------
// ResonatorSoA v2 helpers used by process path
// ---------------------------------------------------------------------------
struct ResonatorSoAKernel {
    // Step + mix one sample using 16-wide dual issue when possible
    static float processOne(float* re, float* im, const float* cosW,
                            const float* sinW, const float* gain, size_t count) noexcept {
#if SFS_HAS_AVX2
        static const bool use = CpuFeatures::detect().avx2;
        if (use) {
            size_t i = 0;
            for (; i + 16 <= count; i += 16)
                resonatorStep16_avx2(re + i, im + i, cosW + i, sinW + i);
            for (; i + 8 <= count; i += 8)
                resonatorStep8_avx2(re + i, im + i, cosW + i, sinW + i);
            for (; i < count; ++i) {
                float nr = re[i] * cosW[i] - im[i] * sinW[i];
                float ni = re[i] * sinW[i] + im[i] * cosW[i];
                re[i] = nr; im[i] = ni;
            }
            return mixPartials_dual(re, gain, count);
        }
#endif
        float sum = 0.0f;
        for (size_t i = 0; i < count; ++i) {
            float nr = re[i] * cosW[i] - im[i] * sinW[i];
            float ni = re[i] * sinW[i] + im[i] * cosW[i];
            re[i] = nr; im[i] = ni;
            sum += re[i] * gain[i];
        }
        return sum;
    }

    static void processBlock(float* re, float* im, const float* cosW,
                             const float* sinW, const float* gain,
                             size_t count, float* out, size_t nFrames) noexcept {
        for (size_t f = 0; f < nFrames; ++f)
            out[f] = processOne(re, im, cosW, sinW, gain, count);
    }
};

} // namespace sfs
