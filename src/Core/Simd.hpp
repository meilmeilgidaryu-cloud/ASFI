#pragma once

#include "Types.hpp"
#include "SimdAlign.hpp"
#include <cstring>
#include <cstdint>

#if defined(_MSC_VER)
    #include <intrin.h>
#elif defined(__i386__) || defined(__x86_64__)
    #include <cpuid.h>
#endif

#if defined(__AVX2__) || (defined(_MSC_VER) && defined(__AVX2__))
    #define SFS_HAS_AVX2 1
    #include <immintrin.h>
#else
    #define SFS_HAS_AVX2 0
#endif

#if defined(__FMA__) || (defined(_MSC_VER) && defined(__AVX2__))
    #define SFS_HAS_FMA 1
#else
    #define SFS_HAS_FMA 0
#endif

namespace sfs {

// ---------------------------------------------------------------------------
// Runtime CPU feature detection
// ---------------------------------------------------------------------------
struct CpuFeatures {
    bool sse2   = false;
    bool sse41  = false;
    bool avx    = false;
    bool avx2   = false;
    bool fma    = false;
    bool avx512 = false;

    static CpuFeatures detect() noexcept {
        CpuFeatures features{};
#if defined(_MSC_VER) && (defined(_M_IX86) || defined(_M_X64))
        int info[4] = {};
        __cpuid(info, 0);
        const int maxBasicLeaf = info[0];
        bool osxsave = false;
        bool hasAvx = false;
        bool hasFma = false;
        uint64_t xcr0 = 0;

        if (maxBasicLeaf >= 1) {
            __cpuidex(info, 1, 0);
            features.sse2 = (info[3] & (1 << 26)) != 0;
            features.sse41 = (info[2] & (1 << 19)) != 0;
            osxsave = (info[2] & (1 << 27)) != 0;
            hasAvx = (info[2] & (1 << 28)) != 0;
            hasFma = (info[2] & (1 << 12)) != 0;
        }

        // AVX requires both CPU support and OS-managed XMM/YMM state.
        if (osxsave)
            xcr0 = _xgetbv(0);
        const bool ymmState = (xcr0 & 0x6u) == 0x6u;
        features.avx = hasAvx && osxsave && ymmState;
        features.fma = hasFma && features.avx;

        if (maxBasicLeaf >= 7) {
            __cpuidex(info, 7, 0);
            features.avx2 = features.avx && (info[1] & (1 << 5)) != 0;
            const bool zmmState = (xcr0 & 0xE6u) == 0xE6u;
            features.avx512 = features.avx && zmmState &&
                              (info[1] & (1 << 16)) != 0;
        }
#elif (defined(__i386__) || defined(__x86_64__)) &&       (defined(__GNUC__) || defined(__clang__))
        unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
        const unsigned int maxBasicLeaf = __get_cpuid_max(0, nullptr);
        bool osxsave = false;
        bool hasAvx = false;
        bool hasFma = false;
        uint64_t xcr0 = 0;

        if (maxBasicLeaf >= 1 &&
            __get_cpuid(1, &eax, &ebx, &ecx, &edx)) {
            features.sse2 = (edx & bit_SSE2) != 0;
            features.sse41 = (ecx & bit_SSE4_1) != 0;
            osxsave = (ecx & bit_OSXSAVE) != 0;
            hasAvx = (ecx & bit_AVX) != 0;
            hasFma = (ecx & bit_FMA) != 0;
        }

        if (osxsave) {
            unsigned int xcr0Low = 0, xcr0High = 0;
            // XGETBV is guarded by OSXSAVE. Use the opcode directly so this
            // baseline translation unit does not require -mxsave.
            __asm__ volatile(".byte 0x0f, 0x01, 0xd0"
                             : "=a"(xcr0Low), "=d"(xcr0High) : "c"(0));
            xcr0 = (static_cast<uint64_t>(xcr0High) << 32) | xcr0Low;
        }

        const bool ymmState = (xcr0 & 0x6u) == 0x6u;
        features.avx = hasAvx && osxsave && ymmState;
        features.fma = hasFma && features.avx;

        if (maxBasicLeaf >= 7 &&
            __get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx)) {
            features.avx2 = features.avx && (ebx & bit_AVX2) != 0;
            const bool zmmState = (xcr0 & 0xE6u) == 0xE6u;
            features.avx512 = features.avx && zmmState &&
                              (ebx & bit_AVX512F) != 0;
        }
#endif
        return features;
    }

    // Resolve runtime instruction support exactly once. Call cached() from
    // device/voice prepare so the one-time CPU probe and its C++ static guard
    // never run on the real-time audio callback.
    static const CpuFeatures& cached() noexcept {
        static const CpuFeatures features = detect();
        return features;
    }
};

// ---------------------------------------------------------------------------
// Alignment helpers
// ---------------------------------------------------------------------------
constexpr size_t kSimdAlign = kAlignAVX; // AVX

// ---------------------------------------------------------------------------
// Scalar fallbacks (always available)
// ---------------------------------------------------------------------------
inline void scaleAdd_scalar(float* dst, const float* src, float gain, size_t n) noexcept {
    for (size_t i = 0; i < n; ++i)
        dst[i] += src[i] * gain;
}

inline void clear_scalar(float* dst, size_t n) noexcept {
    for (size_t i = 0; i < n; ++i) dst[i] = 0.0f;
}

inline void mul_scalar(float* dst, const float* a, const float* b, size_t n) noexcept {
    for (size_t i = 0; i < n; ++i) dst[i] = a[i] * b[i];
}

inline float sumSquares_scalar(const float* src, size_t n) noexcept {
    float s = 0.0f;
    for (size_t i = 0; i < n; ++i) s += src[i] * src[i];
    return s;
}

inline void softClip_scalar(float* data, size_t n) noexcept {
    for (size_t i = 0; i < n; ++i) {
        float x = data[i];
        float x2 = x * x;
        data[i] = x * (27.0f + x2) / (27.0f + 9.0f * x2);
    }
}

// ---------------------------------------------------------------------------
// AVX2 kernels (8-wide float)
// ---------------------------------------------------------------------------
#if SFS_HAS_AVX2

inline void scaleAdd_avx2(float* dst, const float* src, float gain, size_t n) noexcept {
    const __m256 g = _mm256_set1_ps(gain);
    size_t i = 0;
    // aligned fast path when both aligned
    if (isAligned32(dst) && isAligned32(src)) {
        for (; i + 8 <= n; i += 8) {
            __m256 d = _mm256_load_ps(dst + i);
            __m256 s = _mm256_load_ps(src + i);
#if SFS_HAS_FMA
            d = _mm256_fmadd_ps(s, g, d);
#else
            d = _mm256_add_ps(d, _mm256_mul_ps(s, g));
#endif
            _mm256_store_ps(dst + i, d);
        }
    } else {
        for (; i + 8 <= n; i += 8) {
            __m256 d = _mm256_loadu_ps(dst + i);
            __m256 s = _mm256_loadu_ps(src + i);
#if SFS_HAS_FMA
            d = _mm256_fmadd_ps(s, g, d);
#else
            d = _mm256_add_ps(d, _mm256_mul_ps(s, g));
#endif
            _mm256_storeu_ps(dst + i, d);
        }
    }
    for (; i < n; ++i) dst[i] += src[i] * gain;
}

inline void clear_avx2(float* dst, size_t n) noexcept {
    const __m256 z = _mm256_setzero_ps();
    size_t i = 0;
    if (isAligned32(dst)) {
        for (; i + 8 <= n; i += 8)
            _mm256_store_ps(dst + i, z);
    } else {
        for (; i + 8 <= n; i += 8)
            _mm256_storeu_ps(dst + i, z);
    }
    for (; i < n; ++i) dst[i] = 0.0f;
}

inline void mul_avx2(float* dst, const float* a, const float* b, size_t n) noexcept {
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256 va = _mm256_loadu_ps(a + i);
        __m256 vb = _mm256_loadu_ps(b + i);
        _mm256_storeu_ps(dst + i, _mm256_mul_ps(va, vb));
    }
    for (; i < n; ++i) dst[i] = a[i] * b[i];
}

inline float sumSquares_avx2(const float* src, size_t n) noexcept {
    __m256 acc = _mm256_setzero_ps();
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256 v = _mm256_loadu_ps(src + i);
#if SFS_HAS_FMA
        acc = _mm256_fmadd_ps(v, v, acc);
#else
        acc = _mm256_add_ps(acc, _mm256_mul_ps(v, v));
#endif
    }
    // horizontal sum
    __m128 lo = _mm256_castps256_ps128(acc);
    __m128 hi = _mm256_extractf128_ps(acc, 1);
    lo = _mm_add_ps(lo, hi);
    lo = _mm_hadd_ps(lo, lo);
    lo = _mm_hadd_ps(lo, lo);
    float sum = _mm_cvtss_f32(lo);
    for (; i < n; ++i) sum += src[i] * src[i];
    return sum;
}

// Soft-clip rational approximation, 8-wide
inline void softClip_avx2(float* data, size_t n) noexcept {
    const __m256 c27 = _mm256_set1_ps(27.0f);
    const __m256 c9  = _mm256_set1_ps(9.0f);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256 x  = _mm256_loadu_ps(data + i);
        __m256 x2 = _mm256_mul_ps(x, x);
        __m256 num = _mm256_mul_ps(x, _mm256_add_ps(c27, x2));
        __m256 den = _mm256_add_ps(c27, _mm256_mul_ps(c9, x2));
        _mm256_storeu_ps(data + i, _mm256_div_ps(num, den));
    }
    for (; i < n; ++i) {
        float x = data[i];
        float x2 = x * x;
        data[i] = x * (27.0f + x2) / (27.0f + 9.0f * x2);
    }
}

// Interleaved stereo mix: outL[i] += in[i]*gL; outR[i] += in[i]*gR
inline void mixMonoToStereo_avx2(float* outL, float* outR, const float* in,
                                  float gL, float gR, size_t n) noexcept {
    const __m256 gl = _mm256_set1_ps(gL);
    const __m256 gr = _mm256_set1_ps(gR);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256 s = _mm256_loadu_ps(in + i);
        __m256 l = _mm256_loadu_ps(outL + i);
        __m256 r = _mm256_loadu_ps(outR + i);
#if SFS_HAS_FMA
        l = _mm256_fmadd_ps(s, gl, l);
        r = _mm256_fmadd_ps(s, gr, r);
#else
        l = _mm256_add_ps(l, _mm256_mul_ps(s, gl));
        r = _mm256_add_ps(r, _mm256_mul_ps(s, gr));
#endif
        _mm256_storeu_ps(outL + i, l);
        _mm256_storeu_ps(outR + i, r);
    }
    for (; i < n; ++i) {
        outL[i] += in[i] * gL;
        outR[i] += in[i] * gR;
    }
}

// Parallel complex resonator step for 4 resonators (re/im SoA)
// re' = re*cosW - im*sinW
// im' = re*sinW + im*cosW
inline void resonatorStep4_avx(float* re, float* im,
                               const float* cosW, const float* sinW) noexcept {
    // process 4 with SSE (natural width for 4 resonators)
    __m128 r = _mm_loadu_ps(re);
    __m128 m = _mm_loadu_ps(im);
    __m128 c = _mm_loadu_ps(cosW);
    __m128 s = _mm_loadu_ps(sinW);
    __m128 newR = _mm_sub_ps(_mm_mul_ps(r, c), _mm_mul_ps(m, s));
    __m128 newI = _mm_add_ps(_mm_mul_ps(r, s), _mm_mul_ps(m, c));
    _mm_storeu_ps(re, newR);
    _mm_storeu_ps(im, newI);
}

// 8 resonators with AVX
inline void resonatorStep8_avx2(float* re, float* im,
                                const float* cosW, const float* sinW) noexcept {
    __m256 r = _mm256_loadu_ps(re);
    __m256 m = _mm256_loadu_ps(im);
    __m256 c = _mm256_loadu_ps(cosW);
    __m256 s = _mm256_loadu_ps(sinW);
    __m256 newR = _mm256_sub_ps(_mm256_mul_ps(r, c), _mm256_mul_ps(m, s));
    __m256 newI = _mm256_add_ps(_mm256_mul_ps(r, s), _mm256_mul_ps(m, c));
    _mm256_storeu_ps(re, newR);
    _mm256_storeu_ps(im, newI);
}

#endif // SFS_HAS_AVX2


#if SFS_HAS_AVX2
// Aligned-only fast path (caller guarantees 32-byte alignment + count multiple of 8).
inline void scaleAdd_aligned_avx2(float* dst, const float* src, float gain, size_t n) noexcept {
    const __m256 g = _mm256_set1_ps(gain);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        __m256 d = _mm256_load_ps(dst + i);
        __m256 s = _mm256_load_ps(src + i);
#if SFS_HAS_FMA
        d = _mm256_fmadd_ps(s, g, d);
#else
        d = _mm256_add_ps(d, _mm256_mul_ps(s, g));
#endif
        _mm256_store_ps(dst + i, d);
    }
    for (; i < n; ++i) dst[i] += src[i] * gain;
}

inline void clear_aligned_avx2(float* dst, size_t n) noexcept {
    const __m256 z = _mm256_setzero_ps();
    size_t i = 0;
    for (; i + 8 <= n; i += 8)
        _mm256_store_ps(dst + i, z);
    for (; i < n; ++i) dst[i] = 0.0f;
}
#endif // SFS_HAS_AVX2

// ---------------------------------------------------------------------------
// Dispatch layer – pick AVX2 at runtime when available
// ---------------------------------------------------------------------------
struct Simd {
    static void scaleAdd(float* dst, const float* src, float gain, size_t n) noexcept {
#if SFS_HAS_AVX2
        const bool use = CpuFeatures::cached().avx2;
        if (use) {
            if (isAligned32(dst) && isAligned32(src))
                scaleAdd_aligned_avx2(dst, src, gain, n);
            else
                scaleAdd_avx2(dst, src, gain, n);
            return;
        }
#endif
        scaleAdd_scalar(dst, src, gain, n);
    }

    static void clear(float* dst, size_t n) noexcept {
#if SFS_HAS_AVX2
        const bool use = CpuFeatures::cached().avx2;
        if (use) {
            if (isAligned32(dst))
                clear_aligned_avx2(dst, n);
            else
                clear_avx2(dst, n);
            return;
        }
#endif
        clear_scalar(dst, n);
    }

    static void mul(float* dst, const float* a, const float* b, size_t n) noexcept {
#if SFS_HAS_AVX2
        const bool use = CpuFeatures::cached().avx2;
        if (use) { mul_avx2(dst, a, b, n); return; }
#endif
        mul_scalar(dst, a, b, n);
    }

    static float sumSquares(const float* src, size_t n) noexcept {
#if SFS_HAS_AVX2
        const bool use = CpuFeatures::cached().avx2;
        if (use) return sumSquares_avx2(src, n);
#endif
        return sumSquares_scalar(src, n);
    }

    static void softClip(float* data, size_t n) noexcept {
#if SFS_HAS_AVX2
        const bool use = CpuFeatures::cached().avx2;
        if (use) { softClip_avx2(data, n); return; }
#endif
        softClip_scalar(data, n);
    }
};

// ---------------------------------------------------------------------------
// SoA resonator bank state for SIMD-friendly partial synthesis
// ---------------------------------------------------------------------------
struct ResonatorSoA {
    // Each measured partial can be excited by up to three unison piano strings.
    static constexpr size_t kMax = kMaxPartialsPerVoice * 3;
    alignas(32) float re[kMax]{};
    alignas(32) float im[kMax]{};
    alignas(32) float cosW[kMax]{};
    alignas(32) float sinW[kMax]{};
    alignas(32) float gain[kMax]{};
    alignas(32) float baseFreqHz[kMax]{};
    alignas(32) float decayRatePerSecond[kMax]{};
    size_t count = 0;
    float sampleRate_ = 48000.0f;

    void setup(size_t index, float freqHz, float decayRate, float g, float sampleRate) noexcept {
        if (index >= kMax) return;
        sampleRate_ = sampleRate;
        baseFreqHz[index] = freqHz;
        decayRatePerSecond[index] = decayRate;
        const float w = kTwoPi * freqHz / sampleRate;
        const float r = std::exp(-decayRate / sampleRate);
        cosW[index] = r * std::cos(w);
        sinW[index] = r * std::sin(w);
        gain[index] = g;
        re[index] = 0.0f;
        im[index] = 0.0f;
        if (index + 1 > count) count = index + 1;
    }

    // Retune the active resonators without resetting their phase state.
    // baseFreqHz stores the unbent partial frequency for each lane.
    void setFrequencyRatio(float ratio) noexcept {
        ratio = std::max(0.1f, std::min(10.0f, ratio));
        const float invSampleRate = 1.0f / std::max(sampleRate_, 1.0f);
        for (size_t i = 0; i < count; ++i) {
            const float frequency = baseFreqHz[i] * ratio;
            if (frequency < 20.0f || frequency >= sampleRate_ * 0.49f) {
                cosW[i] = 0.0f;
                sinW[i] = 0.0f;
                continue;
            }
            const float w = kTwoPi * frequency * invSampleRate;
            const float radius = std::exp(-decayRatePerSecond[i] * invSampleRate);
            cosW[i] = radius * std::cos(w);
            sinW[i] = radius * std::sin(w);
        }
    }

    void excite(float impulse) noexcept {
        for (size_t i = 0; i < count; ++i)
            re[i] += impulse;
    }

    void excite(size_t index, float impulse) noexcept {
        if (index < count) re[index] += impulse;
    }

    // Initialize one partial with its phase measured from the source attack.
    // The old all-lanes impulse forced every harmonic to phase zero, which
    // produced a rigid, buzzy waveform even when its frequencies were right.
    void excite(size_t index, float impulse, float phaseRadians) noexcept {
        if (index >= count)
            return;
        const float phase = std::isfinite(phaseRadians)
            ? phaseRadians : 0.0f;
        re[index] += impulse * std::cos(phase);
        im[index] += impulse * std::sin(phase);
    }

    // Initialize a lane so its first step-before-mix output lands exactly at
    // the requested source phase. frequencyHz must be the actual render
    // frequency after detune and pitch bend.
    void exciteAtOutputPhase(size_t index, float impulse,
                             float phaseRadians, float frequencyHz) noexcept {
        if (index >= count || !std::isfinite(frequencyHz))
            return;
        const float phaseAdvance =
            kTwoPi * frequencyHz / std::max(sampleRate_, 1.0f);
        excite(index, impulse, phaseRadians - phaseAdvance);
    }

    // Process one sample: advance all resonators, return weighted sum of re
    float process() noexcept {
        stepAll_();
        return mix_();
    }

    // Block render: better cache behavior — outer = time, inner = 8-wide partials
    void processBlock(float* out, size_t nFrames) noexcept {
        for (size_t f = 0; f < nFrames; ++f) {
            stepAll_();
            out[f] = mix_();
        }
    }

private:
    void stepAll_() noexcept {
        size_t i = 0;
#if defined(__AVX512F__)
        const bool use512 = CpuFeatures::cached().avx512;
        if (use512) {
            for (; i + 16 <= count; i += 16) {
                __m512 r = _mm512_load_ps(re + i);
                __m512 m = _mm512_load_ps(im + i);
                __m512 c = _mm512_load_ps(cosW + i);
                __m512 s = _mm512_load_ps(sinW + i);
                __m512 nr = _mm512_fmsub_ps(r, c, _mm512_mul_ps(m, s));
                __m512 ni = _mm512_fmadd_ps(r, s, _mm512_mul_ps(m, c));
                _mm512_store_ps(re + i, nr);
                _mm512_store_ps(im + i, ni);
            }
        }
#endif
#if SFS_HAS_AVX2
        const bool useAvx = CpuFeatures::cached().avx2;
        if (useAvx) {
            // 16-wide dual-issue AVX2 for higher ILP, then 8-wide, then scalar
            for (; i + 16 <= count; i += 16) {
                // re/im/cosW/sinW are alignas(32); index is multiple of 8 after pad
                __m256 r0 = _mm256_load_ps(re + i);
                __m256 m0 = _mm256_load_ps(im + i);
                __m256 c0 = _mm256_load_ps(cosW + i);
                __m256 s0 = _mm256_load_ps(sinW + i);
                __m256 r1 = _mm256_load_ps(re + i + 8);
                __m256 m1 = _mm256_load_ps(im + i + 8);
                __m256 c1 = _mm256_load_ps(cosW + i + 8);
                __m256 s1 = _mm256_load_ps(sinW + i + 8);
                __m256 nr0 = _mm256_sub_ps(_mm256_mul_ps(r0, c0), _mm256_mul_ps(m0, s0));
                __m256 ni0 = _mm256_add_ps(_mm256_mul_ps(r0, s0), _mm256_mul_ps(m0, c0));
                __m256 nr1 = _mm256_sub_ps(_mm256_mul_ps(r1, c1), _mm256_mul_ps(m1, s1));
                __m256 ni1 = _mm256_add_ps(_mm256_mul_ps(r1, s1), _mm256_mul_ps(m1, c1));
                _mm256_store_ps(re + i, nr0);
                _mm256_store_ps(im + i, ni0);
                _mm256_store_ps(re + i + 8, nr1);
                _mm256_store_ps(im + i + 8, ni1);
            }
            for (; i + 8 <= count; i += 8)
                resonatorStep8_avx2(re + i, im + i, cosW + i, sinW + i);
        }
#endif
        for (; i < count; ++i) {
            float nr = re[i] * cosW[i] - im[i] * sinW[i];
            float ni = re[i] * sinW[i] + im[i] * cosW[i];
            re[i] = nr;
            im[i] = ni;
        }
    }

    float mix_() noexcept {
        float sum = 0.0f;
        size_t i = 0;
#if SFS_HAS_AVX2
        if (CpuFeatures::cached().avx2) {
            // Dual accumulators → break FMA dependency chain (higher ILP)
            __m256 acc0 = _mm256_setzero_ps();
            __m256 acc1 = _mm256_setzero_ps();
            for (; i + 16 <= count; i += 16) {
                __m256 r0 = _mm256_load_ps(re + i);
                __m256 g0 = _mm256_load_ps(gain + i);
                __m256 r1 = _mm256_load_ps(re + i + 8);
                __m256 g1 = _mm256_load_ps(gain + i + 8);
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
                __m256 r = _mm256_load_ps(re + i);
                __m256 g = _mm256_load_ps(gain + i);
#if SFS_HAS_FMA
                acc = _mm256_fmadd_ps(r, g, acc);
#else
                acc = _mm256_add_ps(acc, _mm256_mul_ps(r, g));
#endif
            }
            // Fast horizontal sum (tree)
            __m128 lo = _mm256_castps256_ps128(acc);
            __m128 hi = _mm256_extractf128_ps(acc, 1);
            lo = _mm_add_ps(lo, hi);
            __m128 shuf = _mm_movehdup_ps(lo);
            lo = _mm_add_ps(lo, shuf);
            shuf = _mm_movehl_ps(shuf, lo);
            lo = _mm_add_ss(lo, shuf);
            sum = _mm_cvtss_f32(lo);
        }
#endif
        for (; i < count; ++i)
            sum += re[i] * gain[i];
        return sum;
    }

public:

    void reset() noexcept {
        for (size_t i = 0; i < count; ++i) {
            re[i] = im[i] = 0.0f;
        }
    }
};

} // namespace sfs
