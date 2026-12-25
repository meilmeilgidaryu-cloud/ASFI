#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"
#include <cmath>
#include <algorithm>

namespace sfs {

// ---------------------------------------------------------------------------
// One-pole lowpass / highpass (cheap, stable)
// ---------------------------------------------------------------------------
class OnePoleFilter {
public:
    void setLowpass(float cutoffHz, float sampleRate) noexcept {
        const float x = std::exp(-kTwoPi * cutoffHz / sampleRate);
        a_ = x;
        b_ = 1.0f - x;
        mode_ = Mode::Lowpass;
    }

    void setHighpass(float cutoffHz, float sampleRate) noexcept {
        const float x = std::exp(-kTwoPi * cutoffHz / sampleRate);
        a_ = x;
        b_ = 1.0f - x;
        mode_ = Mode::Highpass;
    }

    float process(float in) noexcept {
        if (mode_ == Mode::Lowpass) {
            z_ = in * b_ + z_ * a_;
            return flushDenormal(z_);
        }
        // Highpass: in - lowpass(in)
        z_ = in * b_ + z_ * a_;
        return flushDenormal(in - z_);
    }

    void reset() noexcept { z_ = 0.0f; }

private:
    enum class Mode { Lowpass, Highpass };
    Mode mode_ = Mode::Lowpass;
    float a_ = 0.0f, b_ = 1.0f, z_ = 0.0f;
};

// ---------------------------------------------------------------------------
// Transposed Direct Form II Biquad
// ---------------------------------------------------------------------------
class BiquadFilter {
public:
    enum class Type {
        Lowpass,
        Highpass,
        Bandpass,
        Notch,
        Peaking,
        LowShelf,
        HighShelf
    };

    void setLowpass(float cutoffHz, float q, float sampleRate) noexcept {
        setCoefficients(Type::Lowpass, cutoffHz, q, 0.0f, sampleRate);
    }
    void setHighpass(float cutoffHz, float q, float sampleRate) noexcept {
        setCoefficients(Type::Highpass, cutoffHz, q, 0.0f, sampleRate);
    }
    void setBandpass(float cutoffHz, float q, float sampleRate) noexcept {
        setCoefficients(Type::Bandpass, cutoffHz, q, 0.0f, sampleRate);
    }
    void setNotch(float cutoffHz, float q, float sampleRate) noexcept {
        setCoefficients(Type::Notch, cutoffHz, q, 0.0f, sampleRate);
    }
    void setPeaking(float cutoffHz, float q, float gainDb, float sampleRate) noexcept {
        setCoefficients(Type::Peaking, cutoffHz, q, gainDb, sampleRate);
    }
    void setLowShelf(float cutoffHz, float q, float gainDb, float sampleRate) noexcept {
        setCoefficients(Type::LowShelf, cutoffHz, q, gainDb, sampleRate);
    }
    void setHighShelf(float cutoffHz, float q, float gainDb, float sampleRate) noexcept {
        setCoefficients(Type::HighShelf, cutoffHz, q, gainDb, sampleRate);
    }

    void setCoefficients(Type type, float cutoffHz, float q, float gainDb, float sampleRate) noexcept {
        cutoffHz = clamp(cutoffHz, 20.0f, sampleRate * 0.49f);
        q = std::max(q, 0.05f);
        const float A = std::pow(10.0f, gainDb / 40.0f);
        const float w0 = kTwoPi * cutoffHz / sampleRate;
        const float cosw = std::cos(w0);
        const float sinw = std::sin(w0);
        const float alpha = sinw / (2.0f * q);
        const float sqrtA = std::sqrt(A);

        float b0 = 1, b1 = 0, b2 = 0, a0 = 1, a1 = 0, a2 = 0;

        switch (type) {
        case Type::Lowpass:
            b0 = (1.0f - cosw) * 0.5f;
            b1 = 1.0f - cosw;
            b2 = (1.0f - cosw) * 0.5f;
            a0 = 1.0f + alpha;
            a1 = -2.0f * cosw;
            a2 = 1.0f - alpha;
            break;
        case Type::Highpass:
            b0 = (1.0f + cosw) * 0.5f;
            b1 = -(1.0f + cosw);
            b2 = (1.0f + cosw) * 0.5f;
            a0 = 1.0f + alpha;
            a1 = -2.0f * cosw;
            a2 = 1.0f - alpha;
            break;
        case Type::Bandpass: // constant skirt gain
            b0 = alpha;
            b1 = 0.0f;
            b2 = -alpha;
            a0 = 1.0f + alpha;
            a1 = -2.0f * cosw;
            a2 = 1.0f - alpha;
            break;
        case Type::Notch:
            b0 = 1.0f;
            b1 = -2.0f * cosw;
            b2 = 1.0f;
            a0 = 1.0f + alpha;
            a1 = -2.0f * cosw;
            a2 = 1.0f - alpha;
            break;
        case Type::Peaking:
            b0 = 1.0f + alpha * A;
            b1 = -2.0f * cosw;
            b2 = 1.0f - alpha * A;
            a0 = 1.0f + alpha / A;
            a1 = -2.0f * cosw;
            a2 = 1.0f - alpha / A;
            break;
        case Type::LowShelf: {
            const float twoSqrtAAlpha = 2.0f * sqrtA * alpha;
            b0 = A * ((A + 1.0f) - (A - 1.0f) * cosw + twoSqrtAAlpha);
            b1 = 2.0f * A * ((A - 1.0f) - (A + 1.0f) * cosw);
            b2 = A * ((A + 1.0f) - (A - 1.0f) * cosw - twoSqrtAAlpha);
            a0 = (A + 1.0f) + (A - 1.0f) * cosw + twoSqrtAAlpha;
            a1 = -2.0f * ((A - 1.0f) + (A + 1.0f) * cosw);
            a2 = (A + 1.0f) + (A - 1.0f) * cosw - twoSqrtAAlpha;
            break;
        }
        case Type::HighShelf: {
            const float twoSqrtAAlpha = 2.0f * sqrtA * alpha;
            b0 = A * ((A + 1.0f) + (A - 1.0f) * cosw + twoSqrtAAlpha);
            b1 = -2.0f * A * ((A - 1.0f) + (A + 1.0f) * cosw);
            b2 = A * ((A + 1.0f) + (A - 1.0f) * cosw - twoSqrtAAlpha);
            a0 = (A + 1.0f) - (A - 1.0f) * cosw + twoSqrtAAlpha;
            a1 = 2.0f * ((A - 1.0f) - (A + 1.0f) * cosw);
            a2 = (A + 1.0f) - (A - 1.0f) * cosw - twoSqrtAAlpha;
            break;
        }
        }

        // Normalize by a0
        b0_ = b0 / a0;
        b1_ = b1 / a0;
        b2_ = b2 / a0;
        a1_ = a1 / a0;
        a2_ = a2 / a0;
    }

    float process(float in) noexcept {
        // Transposed Direct Form II
        const float out = b0_ * in + z1_;
        z1_ = b1_ * in - a1_ * out + z2_;
        z2_ = b2_ * in - a2_ * out;
        z1_ = flushDenormal(z1_);
        z2_ = flushDenormal(z2_);
        return out;
    }

    void processBlock(float* data, size_t n) noexcept {
        for (size_t i = 0; i < n; ++i)
            data[i] = process(data[i]);
    }

    void reset() noexcept { z1_ = z2_ = 0.0f; }

private:
    float b0_ = 1, b1_ = 0, b2_ = 0, a1_ = 0, a2_ = 0;
    float z1_ = 0, z2_ = 0;
};

// ---------------------------------------------------------------------------
// Cascaded biquad (e.g. 4-pole = 2 biquads)
// ---------------------------------------------------------------------------
template <int N>
class CascadedBiquad {
public:
    void setLowpass(float cutoffHz, float q, float sampleRate) noexcept {
        for (int i = 0; i < N; ++i)
            stages_[i].setLowpass(cutoffHz, q, sampleRate);
    }

    float process(float in) noexcept {
        float x = in;
        for (int i = 0; i < N; ++i)
            x = stages_[i].process(x);
        return x;
    }

    void reset() noexcept {
        for (int i = 0; i < N; ++i)
            stages_[i].reset();
    }

private:
    BiquadFilter stages_[N];
};

// ---------------------------------------------------------------------------
// Simple DC blocker
// ---------------------------------------------------------------------------
class DCBlocker {
public:
    float process(float in) noexcept {
        const float out = in - x1_ + 0.995f * y1_;
        x1_ = in;
        y1_ = flushDenormal(out);
        return y1_;
    }
    void reset() noexcept { x1_ = y1_ = 0.0f; }
private:
    float x1_ = 0, y1_ = 0;
};

// ---------------------------------------------------------------------------
// First-order smoother for filter coefficient modulation (avoid zipper)
// ---------------------------------------------------------------------------
class ParamSmoother {
public:
    void setTimeMs(float ms, float sampleRate) noexcept {
        const float tau = std::max(ms, 0.1f) * 0.001f;
        coeff_ = std::exp(-1.0f / (tau * sampleRate));
    }

    float process(float target) noexcept {
        z_ = target + (z_ - target) * coeff_;
        return z_;
    }

    void setImmediate(float v) noexcept { z_ = v; }
    float current() const noexcept { return z_; }

private:
    float z_ = 0.0f;
    float coeff_ = 0.0f;
};

} // namespace sfs
