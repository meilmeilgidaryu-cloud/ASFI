#pragma once

#include "Types.hpp"
#include <cmath>
#include <algorithm>

namespace sfs {

// ---------------------------------------------------------------------------
// Fast approximations & helpers (scalar + will be SIMD later)
// ---------------------------------------------------------------------------

inline float fastTanh(float x) noexcept {
    // Rational approximation
    const float x2 = x * x;
    return x * (27.0f + x2) / (27.0f + 9.0f * x2);
}

inline float softClip(float x) noexcept {
    return fastTanh(x);
}

inline float clamp(float x, float lo, float hi) noexcept {
    return std::max(lo, std::min(hi, x));
}

inline float lerp(float a, float b, float t) noexcept {
    return a + (b - a) * t;
}

// One-pole lowpass coefficient from cutoff
inline float onePoleCoeff(float cutoffHz, float sampleRate) noexcept {
    const float w = kTwoPi * cutoffHz / sampleRate;
    return std::exp(-w);
}

// Denormal prevention
inline float flushDenormal(float x) noexcept {
    return (std::abs(x) < 1e-15f) ? 0.0f : x;
}

// Stable exponential decay factor per sample
inline float decayFactor(float ratePerSecond, float sampleRate) noexcept {
    return std::exp(-ratePerSecond / sampleRate);
}

// Inharmonicity: frequency of partial n
// f_n = n * f0 * sqrt(1 + B * n^2)
inline float inharmonicPartialFreq(float f0, float B, int n) noexcept {
    const float n2 = static_cast<float>(n * n);
    return static_cast<float>(n) * f0 * std::sqrt(1.0f + B * n2);
}

// Simple Hann window
inline float hann(size_t i, size_t N) noexcept {
    if (N <= 1) return 1.0f;
    return 0.5f * (1.0f - std::cos(kTwoPi * static_cast<float>(i) / static_cast<float>(N - 1)));
}

} // namespace sfs
