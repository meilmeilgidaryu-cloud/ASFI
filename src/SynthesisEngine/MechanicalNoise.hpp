#pragma once

#include "Core/Types.hpp"
#include "DSP/Noise.hpp"
#include "DSP/ParallelFilterBank.hpp"
#include "Core/Math.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>

namespace sfs {

// Convert one retained event measurement into the numeric controls used by
// the procedural transient renderer. The source recording is never retained
// or rendered; only its measured RMS, decay and normalized spectral shape are
// copied. Category-level values provide a conservative fallback for fields
// that the event analyzer does not measure directly (for example, rise time).
inline NoiseStatistics makeNoiseStatisticsFromEvent(
    const AcousticEventProfile& event,
    const NoiseStatistics& categoryFallback) noexcept {
    if (!event.measured || !std::isfinite(event.rmsLevel) ||
        event.rmsLevel <= 1.0e-8f)
        return categoryFallback;

    NoiseStatistics result = categoryFallback;
    result.energy = std::clamp(event.rmsLevel, 0.0f, 1.0f);

    if (std::isfinite(event.decayRate) && event.decayRate > 0.1f)
        result.decayRate = std::clamp(event.decayRate, 0.1f, 100.0f);

    if (std::isfinite(event.transientness))
        result.roughness = std::clamp(event.transientness, 0.0f, 1.0f);

    float maximumBandEnergy = 0.0f;
    for (const float value : event.bandEnergy) {
        if (std::isfinite(value) && value > 0.0f)
            maximumBandEnergy = std::max(maximumBandEnergy, value);
    }
    if (maximumBandEnergy > 1.0e-12f) {
        const float inverseMaximum = 1.0f / maximumBandEnergy;
        for (size_t band = 0; band < result.bandEnergy.size(); ++band) {
            const float value = event.bandEnergy[band];
            result.bandEnergy[band] = std::isfinite(value)
                ? std::clamp(value * inverseMaximum, 0.0f, 1.0f) : 0.0f;
        }
    }

    return result;
}

// Procedural mechanical transients are deliberately silent until a matching
// category has been measured. A generic noise burst is not a substitute for
// missing hammer, key-release, or pedal measurements.
class MechanicalNoise {
private:
    struct NoiseFilters {
        ParallelBiquadBank hammer;
        ParallelBiquadBank keyOff;
        ParallelBiquadBank pedal;
    };

public:
    void prepare(float sampleRate, uint64_t seed = 0xC0FFEEu) {
        sampleRate_ = std::isfinite(sampleRate)
            ? std::clamp(sampleRate, 8000.0f, 384000.0f) : 48000.0f;
        hammerNoise_ = PinkNoise(seed ^ 0x9E3779B97F4A7C15ULL);
        keyOffNoise_ = PinkNoise(seed ^ 0xD1B54A32D192ED03ULL);
        pedalNoise_ = PinkNoise(seed ^ 0x94D049BB133111EBULL);
        filters_ = std::make_unique<NoiseFilters>();
        prepareFilter_(filters_->hammer, hammerBandEnergy_);
        prepareFilter_(filters_->keyOff, keyOffBandEnergy_);
        prepareFilter_(filters_->pedal, pedalBandEnergy_);
        reset();
    }

    void setHammerGainScale(float gain) noexcept {
        hammerGainScale_ = std::isfinite(gain)
            ? clamp(gain, 0.0f, 3.0f) : 0.0f;
    }

    void setHammerStats(const NoiseStatistics& ns) noexcept {
        hammerEnergy_ = safeEnergy_(ns.energy);
        hammerAttackMs_ = safeAttack_(ns.attackMs);
        hammerDecay_ = safeDecay_(ns.decayRate, 40.0f);
        const auto bands = safeBands_(ns.bandEnergy);
        const bool bandsChanged = bands != hammerBandEnergy_;
        hammerBandEnergy_ = bands;
        if (bandsChanged)
            if (filters_) configureFilter_(filters_->hammer, hammerBandEnergy_);
    }

    void setKeyOffStats(const NoiseStatistics& ns) noexcept {
        keyOffEnergy_ = safeEnergy_(ns.energy);
        keyOffAttackMs_ = safeAttack_(ns.attackMs);
        keyOffDecayRate_ = safeDecay_(ns.decayRate, 25.0f);
        const auto bands = safeBands_(ns.bandEnergy);
        const bool bandsChanged = bands != keyOffBandEnergy_;
        keyOffBandEnergy_ = bands;
        if (bandsChanged)
            if (filters_) configureFilter_(filters_->keyOff, keyOffBandEnergy_);
    }

    void setPedalStats(const NoiseStatistics& ns) noexcept {
        pedalEnergy_ = safeEnergy_(ns.energy);
        pedalAttackMs_ = safeAttack_(ns.attackMs);
        pedalDecayRate_ = safeDecay_(ns.decayRate, 15.0f);
        const auto bands = safeBands_(ns.bandEnergy);
        const bool bandsChanged = bands != pedalBandEnergy_;
        pedalBandEnergy_ = bands;
        if (bandsChanged)
            if (filters_) configureFilter_(filters_->pedal, pedalBandEnergy_);
    }

    // The hammer burst uses its own measured energy; key-off gain must never
    // be reused here because it describes a different physical event.
    void triggerKeyOn(float velocity) noexcept {
        if (hammerEnergy_ <= 1.0e-6f || !std::isfinite(velocity))
            return;
        const float amount = clamp(velocity, 0.0f, 1.0f);
        hammerEnvelope_.trigger(
            amount * hammerEnergy_ * 1.2f,
            hammerAttackMs_, hammerDecay_ + 30.0f * amount, sampleRate_);
    }

    void triggerKeyOff(float gain) noexcept {
        if (keyOffEnergy_ <= 1.0e-6f || !std::isfinite(gain))
            return;
        const float amount = clamp(gain, 0.0f, 0.25f);
        keyOffEnvelope_.trigger(
            amount * keyOffEnergy_, keyOffAttackMs_,
            keyOffDecayRate_, sampleRate_);
    }

    void triggerPedal(float amount) noexcept {
        if (pedalEnergy_ <= 1.0e-6f || !std::isfinite(amount))
            return;
        pedalEnvelope_.trigger(
            clamp(amount, 0.0f, 1.0f) * pedalEnergy_,
            pedalAttackMs_, pedalDecayRate_, sampleRate_);
    }

    float process() noexcept {
        if (!filters_)
            return 0.0f;
        float out = 0.0f;
        const bool hammerWasActive = hammerEnvelope_.isActive();
        const float hammerGain = hammerEnvelope_.next();
        if (hammerGain > 0.0f) {
            const float shaped = filters_->hammer.processCascade(
                hammerNoise_.process());
            out += shaped * hammerGain * hammerGainScale_;
        } else if (hammerWasActive) {
            filters_->hammer.reset();
        }
        const bool keyOffWasActive = keyOffEnvelope_.isActive();
        const float keyOffGain = keyOffEnvelope_.next();
        if (keyOffGain > 0.0f) {
            const float shaped = filters_->keyOff.processCascade(
                keyOffNoise_.process());
            out += shaped * keyOffGain * 0.7f;
        } else if (keyOffWasActive) {
            filters_->keyOff.reset();
        }
        const bool pedalWasActive = pedalEnvelope_.isActive();
        const float pedalGain = pedalEnvelope_.next();
        if (pedalGain > 0.0f) {
            const float shaped = filters_->pedal.processCascade(
                pedalNoise_.process());
            out += shaped * pedalGain;
        } else if (pedalWasActive) {
            filters_->pedal.reset();
        }
        return std::isfinite(out) ? out : 0.0f;
    }

    void reset() noexcept {
        hammerEnvelope_.reset();
        keyOffEnvelope_.reset();
        pedalEnvelope_.reset();
        if (filters_) {
            filters_->hammer.reset();
            filters_->keyOff.reset();
            filters_->pedal.reset();
        }
    }

private:
    struct BurstEnvelope {
        void trigger(float amplitude, float attackMs,
                     float decayRate, float sampleRate) noexcept {
            if (!std::isfinite(amplitude) || amplitude <= 1.0e-7f ||
                !std::isfinite(sampleRate) || sampleRate <= 0.0f) {
                reset();
                return;
            }
            constexpr float kLogTen = 2.302585092994046f;
            const float attackSeconds = std::clamp(
                std::isfinite(attackMs) ? attackMs * 0.001f : 0.005f,
                0.0001f, 0.1f);
            const float safeDecay = std::clamp(
                std::isfinite(decayRate) ? decayRate : 20.0f,
                0.1f, 100.0f);
            amplitude_ = std::clamp(amplitude, 0.0f, 1.0f);
            attackCoefficient_ = clamp(
                -std::expm1(-kLogTen / (attackSeconds * sampleRate)),
                0.0f, 1.0f);
            decayCoefficient_ = decayFactor(safeDecay, sampleRate);
            attack_ = 0.0f;
            decay_ = 1.0f;
            active_ = amplitude_ > 1.0e-7f;
        }

        float next() noexcept {
            if (!active_)
                return 0.0f;
            attack_ += (1.0f - attack_) * attackCoefficient_;
            decay_ *= decayCoefficient_;
            const float value = amplitude_ * attack_ * decay_;
            if (!std::isfinite(value) || decay_ < 1.0e-5f) {
                reset();
                return 0.0f;
            }
            return value;
        }

        bool isActive() const noexcept { return active_; }

        void reset() noexcept {
            amplitude_ = 0.0f;
            attack_ = 0.0f;
            decay_ = 1.0f;
            active_ = false;
        }

    private:
        float amplitude_ = 0.0f;
        float attack_ = 0.0f;
        float decay_ = 1.0f;
        float attackCoefficient_ = 1.0f;
        float decayCoefficient_ = 0.99f;
        bool active_ = false;
    };

    static float safeEnergy_(float value) noexcept {
        return std::isfinite(value)
            ? std::clamp(value, 0.0f, 1.0f) : 0.0f;
    }

    static float safeAttack_(float value) noexcept {
        return std::isfinite(value)
            ? std::clamp(value, 0.1f, 100.0f) : 5.0f;
    }

    static float safeDecay_(float value, float fallback) noexcept {
        return std::isfinite(value) && value > 0.1f
            ? std::clamp(value, 0.1f, 100.0f) : fallback;
    }

    static std::array<float, 8> safeBands_(
        const std::array<float, 8>& values) noexcept {
        std::array<float, 8> result{};
        for (size_t index = 0; index < result.size(); ++index) {
            const float value = values[index];
            result[index] = std::isfinite(value)
                ? std::clamp(value, 0.0f, 1.0f) : 0.0f;
        }
        return result;
    }

    static bool hasBandProfile_(
        const std::array<float, 8>& values) noexcept {
        for (const float value : values) {
            if (std::isfinite(value) && value > 1.0e-9f)
                return true;
        }
        return false;
    }

    void prepareFilter_(
        ParallelBiquadBank& filter,
        const std::array<float, 8>& bandEnergy) noexcept {
        filter.setupResidualBands(sampleRate_);
        if (hasBandProfile_(bandEnergy))
            filter.applyBandEnergy(bandEnergy, sampleRate_);
    }

    void configureFilter_(
        ParallelBiquadBank& filter,
        const std::array<float, 8>& bandEnergy) noexcept {
        prepareFilter_(filter, bandEnergy);
    }

    PinkNoise hammerNoise_{0xC0FFEEu};
    PinkNoise keyOffNoise_{0x12345678u};
    PinkNoise pedalNoise_{0x87654321u};
    std::unique_ptr<NoiseFilters> filters_;
    BurstEnvelope hammerEnvelope_;
    BurstEnvelope keyOffEnvelope_;
    BurstEnvelope pedalEnvelope_;
    std::array<float, 8> hammerBandEnergy_{};
    std::array<float, 8> keyOffBandEnergy_{};
    std::array<float, 8> pedalBandEnergy_{};
    float sampleRate_ = 48000.0f;
    float hammerEnergy_ = 0.0f;
    float hammerAttackMs_ = 5.0f;
    float hammerDecay_ = 40.0f;
    float keyOffEnergy_ = 0.0f;
    float keyOffAttackMs_ = 5.0f;
    float keyOffDecayRate_ = 25.0f;
    float pedalEnergy_ = 0.0f;
    float pedalAttackMs_ = 5.0f;
    float pedalDecayRate_ = 15.0f;
    float hammerGainScale_ = 1.0f;
};

} // namespace sfs
