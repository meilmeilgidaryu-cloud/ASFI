#pragma once

#include "Core/Types.hpp"
#include "Core/Simd.hpp"
#include "Core/Math.hpp"
#include <cmath>
#include <array>
#include <algorithm>

namespace sfs {

// =============================================================================
// Band-parallel biquad bank
//
// Time-axis IIR is sequential, but N independent bands can run side-by-side.
// We store coefficients and state as SoA and process 8 bands per AVX2 step.
// =============================================================================

static constexpr size_t kMaxFilterBands = 16;

struct BiquadCoeffs {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
};

inline BiquadCoeffs makePeakCoeffs(float cutoffHz, float q, float gainDb, float sampleRate) noexcept {
    cutoffHz = clamp(cutoffHz, 20.0f, sampleRate * 0.49f);
    q = std::max(q, 0.05f);
    const float A = std::pow(10.0f, gainDb / 40.0f);
    const float w0 = kTwoPi * cutoffHz / sampleRate;
    const float cosw = std::cos(w0);
    const float sinw = std::sin(w0);
    const float alpha = sinw / (2.0f * q);
    BiquadCoeffs c;
    float a0 = 1.0f + alpha / A;
    c.b0 = (1.0f + alpha * A) / a0;
    c.b1 = (-2.0f * cosw) / a0;
    c.b2 = (1.0f - alpha * A) / a0;
    c.a1 = (-2.0f * cosw) / a0;
    c.a2 = (1.0f - alpha / A) / a0;
    return c;
}

inline BiquadCoeffs makeLowpassCoeffs(float cutoffHz, float q, float sampleRate) noexcept {
    cutoffHz = clamp(cutoffHz, 20.0f, sampleRate * 0.49f);
    q = std::max(q, 0.05f);
    const float w0 = kTwoPi * cutoffHz / sampleRate;
    const float cosw = std::cos(w0);
    const float sinw = std::sin(w0);
    const float alpha = sinw / (2.0f * q);
    BiquadCoeffs c;
    float a0 = 1.0f + alpha;
    c.b0 = ((1.0f - cosw) * 0.5f) / a0;
    c.b1 = (1.0f - cosw) / a0;
    c.b2 = ((1.0f - cosw) * 0.5f) / a0;
    c.a1 = (-2.0f * cosw) / a0;
    c.a2 = (1.0f - alpha) / a0;
    return c;
}

inline BiquadCoeffs makeHighShelfCoeffs(float cutoffHz, float q, float gainDb, float sampleRate) noexcept {
    cutoffHz = clamp(cutoffHz, 20.0f, sampleRate * 0.49f);
    q = std::max(q, 0.05f);
    const float A = std::pow(10.0f, gainDb / 40.0f);
    const float w0 = kTwoPi * cutoffHz / sampleRate;
    const float cosw = std::cos(w0);
    const float sinw = std::sin(w0);
    const float alpha = sinw / (2.0f * q);
    const float twoSqrtAAlpha = 2.0f * std::sqrt(A) * alpha;
    BiquadCoeffs c;
    float a0 = (A + 1.0f) - (A - 1.0f) * cosw + twoSqrtAAlpha;
    c.b0 = (A * ((A + 1.0f) + (A - 1.0f) * cosw + twoSqrtAAlpha)) / a0;
    c.b1 = (-2.0f * A * ((A - 1.0f) + (A + 1.0f) * cosw)) / a0;
    c.b2 = (A * ((A + 1.0f) + (A - 1.0f) * cosw - twoSqrtAAlpha)) / a0;
    c.a1 = (2.0f * ((A - 1.0f) - (A + 1.0f) * cosw)) / a0;
    c.a2 = ((A + 1.0f) - (A - 1.0f) * cosw - twoSqrtAAlpha) / a0;
    return c;
}

// SoA state for up to kMaxFilterBands independent biquads
class ParallelBiquadBank {
public:
    void setBand(size_t index, const BiquadCoeffs& c, float bandGain = 1.0f) noexcept {
        if (index >= kMaxFilterBands) return;
        b0_[index] = c.b0; b1_[index] = c.b1; b2_[index] = c.b2;
        a1_[index] = c.a1; a2_[index] = c.a2;
        gain_[index] = bandGain;
        if (index + 1 > count_) count_ = index + 1;
    }

    void setCount(size_t n) noexcept {
        count_ = std::min(n, kMaxFilterBands);
    }

    size_t count() const noexcept { return count_; }

    void reset() noexcept {
        for (size_t i = 0; i < kMaxFilterBands; ++i)
            z1_[i] = z2_[i] = 0.0f;
    }

    // Process one input sample through all bands in parallel.
    // mode Sum:   return sum of band outputs (parallel EQ / residual bands)
    // mode Serial cascade is NOT done here — bands are independent.
    float processSum(float in) noexcept {
        float sum = 0.0f;
        size_t i = 0;
#if SFS_HAS_AVX2
        const bool useAvx = CpuFeatures::cached().avx2;
        if (useAvx) {
            const __m256 vin = _mm256_set1_ps(in);
            __m256 acc = _mm256_setzero_ps();
            for (; i + 8 <= count_; i += 8) {
                // SoA arrays are alignas(32); i is multiple of 8
                __m256 b0 = _mm256_load_ps(b0_ + i);
                __m256 z1 = _mm256_load_ps(z1_ + i);
#if SFS_HAS_FMA
                __m256 out = _mm256_fmadd_ps(b0, vin, z1);
#else
                __m256 out = _mm256_add_ps(_mm256_mul_ps(b0, vin), z1);
#endif
                __m256 b1 = _mm256_load_ps(b1_ + i);
                __m256 a1 = _mm256_load_ps(a1_ + i);
                __m256 z2 = _mm256_load_ps(z2_ + i);
#if SFS_HAS_FMA
                __m256 z1n = _mm256_fmadd_ps(b1, vin, z2);
                z1n = _mm256_fnmadd_ps(a1, out, z1n);
#else
                __m256 z1n = _mm256_sub_ps(_mm256_add_ps(_mm256_mul_ps(b1, vin), z2),
                                           _mm256_mul_ps(a1, out));
#endif
                __m256 b2 = _mm256_load_ps(b2_ + i);
                __m256 a2 = _mm256_load_ps(a2_ + i);
#if SFS_HAS_FMA
                __m256 z2n = _mm256_fmsub_ps(b2, vin, _mm256_mul_ps(a2, out));
#else
                __m256 z2n = _mm256_sub_ps(_mm256_mul_ps(b2, vin), _mm256_mul_ps(a2, out));
#endif
                _mm256_store_ps(z1_ + i, z1n);
                _mm256_store_ps(z2_ + i, z2n);

                __m256 g = _mm256_load_ps(gain_ + i);
#if SFS_HAS_FMA
                acc = _mm256_fmadd_ps(out, g, acc);
#else
                acc = _mm256_add_ps(acc, _mm256_mul_ps(out, g));
#endif
            }
            // horizontal sum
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
        for (; i < count_; ++i) {
            float out = b0_[i] * in + z1_[i];
            z1_[i] = b1_[i] * in - a1_[i] * out + z2_[i];
            z2_[i] = b2_[i] * in - a2_[i] * out;
            sum += out * gain_[i];
        }
        return sum;
    }

    // Apply the configured peaking-EQ bands in series. Each peaking filter
    // has a unity-gain passband, so summing their independent outputs would
    // sum several copies of the dry signal and multiply the overall level.
    // Cascading preserves the unity reference while applying each measured
    // band correction exactly once.
    float processCascade(float in) noexcept {
        for (size_t i = 0; i < count_; ++i) {
            const float stageInput = in;
            const float out = b0_[i] * stageInput + z1_[i];
            z1_[i] = b1_[i] * stageInput - a1_[i] * out + z2_[i];
            z2_[i] = b2_[i] * stageInput - a2_[i] * out;
            in = out;
        }
        return in;
    }

    // Parallel bands as residual shaper: dry + wet * sum(bands)
    float processParallelMix(float in, float wet) noexcept {
        float band = processSum(in);
        return in + wet * (band - in * static_cast<float>(count_) * 0.0f);
        // processSum already returns weighted band outputs; for peak EQ banks
        // typical use: return in * dry + processSum(in) when bands are additive peaks
    }

    // Fill per-band outputs (for analysis / multiband metering)
    void processBands(float in, float* bandOut) noexcept {
        size_t i = 0;
#if SFS_HAS_AVX2
        const bool useAvx = CpuFeatures::cached().avx2;
        if (useAvx) {
            const __m256 vin = _mm256_set1_ps(in);
            for (; i + 8 <= count_; i += 8) {
                __m256 b0 = _mm256_loadu_ps(b0_ + i);
                __m256 z1 = _mm256_loadu_ps(z1_ + i);
#if SFS_HAS_FMA
                __m256 out = _mm256_fmadd_ps(b0, vin, z1);
#else
                __m256 out = _mm256_add_ps(_mm256_mul_ps(b0, vin), z1);
#endif
                __m256 b1 = _mm256_loadu_ps(b1_ + i);
                __m256 a1 = _mm256_loadu_ps(a1_ + i);
                __m256 z2 = _mm256_loadu_ps(z2_ + i);
#if SFS_HAS_FMA
                __m256 z1n = _mm256_fmadd_ps(b1, vin, z2);
                z1n = _mm256_fnmadd_ps(a1, out, z1n);
#else
                __m256 z1n = _mm256_sub_ps(_mm256_add_ps(_mm256_mul_ps(b1, vin), z2),
                                           _mm256_mul_ps(a1, out));
#endif
                __m256 b2 = _mm256_loadu_ps(b2_ + i);
                __m256 a2 = _mm256_loadu_ps(a2_ + i);
                __m256 z2n = _mm256_sub_ps(_mm256_mul_ps(b2, vin), _mm256_mul_ps(a2, out));
                _mm256_storeu_ps(z1_ + i, z1n);
                _mm256_storeu_ps(z2_ + i, z2n);
                __m256 g = _mm256_loadu_ps(gain_ + i);
                _mm256_storeu_ps(bandOut + i, _mm256_mul_ps(out, g));
            }
        }
#endif
        for (; i < count_; ++i) {
            float out = b0_[i] * in + z1_[i];
            z1_[i] = b1_[i] * in - a1_[i] * out + z2_[i];
            z2_[i] = b2_[i] * in - a2_[i] * out;
            bandOut[i] = out * gain_[i];
        }
    }

    // Block: same input stream, accumulate parallel band sum into out[n]
    void processBlockSum(const float* in, float* out, size_t n) noexcept {
        for (size_t f = 0; f < n; ++f)
            out[f] = processSum(in[f]);
    }

    // Setup 8 octave-ish residual bands for piano residual shaping
    void setupResidualBands(float sampleRate) noexcept {
        reset();
        // Frequencies roughly 100, 200, 400, 800, 1600, 3200, 6400, 10000
        const float freqs[8] = {100.f, 200.f, 400.f, 800.f, 1600.f, 3200.f, 6400.f, 10000.f};
        for (int i = 0; i < 8; ++i) {
            auto c = makePeakCoeffs(freqs[i], 1.2f, 0.0f, sampleRate);
            setBand(static_cast<size_t>(i), c, 1.0f);
        }
        setCount(8);
    }

    // Apply NoiseStatistics 8-band energy as peak gains (dB-ish)
    void applyBandEnergy(const std::array<float, 8>& bandEnergy, float sampleRate) noexcept {
        const float freqs[8] = {100.f, 200.f, 400.f, 800.f, 1600.f, 3200.f, 6400.f, 10000.f};
        float maxE = 1e-8f;
        for (float e : bandEnergy) maxE = std::max(maxE, e);
        for (int i = 0; i < 8; ++i) {
            float rel = bandEnergy[static_cast<size_t>(i)] / maxE;
            float db = 20.0f * std::log10(std::max(rel, 1e-4f)); // 0..-80
            // mild emphasis: map to -6..+6 dB around flat
            float gainDb = clamp(db * 0.15f, -6.0f, 6.0f);
            auto c = makePeakCoeffs(freqs[i], 1.0f, gainDb, sampleRate);
            setBand(static_cast<size_t>(i), c, 1.0f);
        }
        setCount(8);
    }

private:
    size_t count_ = 0;
    alignas(32) float b0_[kMaxFilterBands]{};
    alignas(32) float b1_[kMaxFilterBands]{};
    alignas(32) float b2_[kMaxFilterBands]{};
    alignas(32) float a1_[kMaxFilterBands]{};
    alignas(32) float a2_[kMaxFilterBands]{};
    alignas(32) float z1_[kMaxFilterBands]{};
    alignas(32) float z2_[kMaxFilterBands]{};
    alignas(32) float gain_[kMaxFilterBands]{};
};

// Parallel first-order shelves for cheap residual tilt (2–4 bands)
class ParallelOnePoleBank {
public:
    void setup(size_t n, const float* cutoffsHz, float sampleRate) noexcept {
        count_ = std::min(n, size_t(8));
        for (size_t i = 0; i < count_; ++i) {
            float x = std::exp(-kTwoPi * cutoffsHz[i] / sampleRate);
            a_[i] = x;
            b_[i] = 1.0f - x;
            z_[i] = 0.0f;
            gain_[i] = 1.0f;
        }
    }

    float processSum(float in) noexcept {
        float sum = 0.0f;
        size_t i = 0;
#if SFS_HAS_AVX2
        if (CpuFeatures::cached().avx2 && count_ >= 8) {
            // process 8
            __m256 vin = _mm256_set1_ps(in);
            __m256 a = _mm256_loadu_ps(a_);
            __m256 b = _mm256_loadu_ps(b_);
            __m256 z = _mm256_loadu_ps(z_);
            __m256 y = _mm256_add_ps(_mm256_mul_ps(vin, b), _mm256_mul_ps(z, a));
            _mm256_storeu_ps(z_, y);
            __m256 g = _mm256_loadu_ps(gain_);
            __m256 acc = _mm256_mul_ps(y, g);
            __m128 lo = _mm256_castps256_ps128(acc);
            __m128 hi = _mm256_extractf128_ps(acc, 1);
            lo = _mm_add_ps(lo, hi);
            lo = _mm_hadd_ps(lo, lo);
            lo = _mm_hadd_ps(lo, lo);
            return _mm_cvtss_f32(lo);
        }
#endif
        for (; i < count_; ++i) {
            z_[i] = in * b_[i] + z_[i] * a_[i];
            sum += z_[i] * gain_[i];
        }
        return sum;
    }

    void reset() noexcept {
        for (size_t i = 0; i < 8; ++i) z_[i] = 0.0f;
    }

private:
    size_t count_ = 0;
    alignas(32) float a_[8]{}, b_[8]{}, z_[8]{}, gain_[8]{};
};

} // namespace sfs
