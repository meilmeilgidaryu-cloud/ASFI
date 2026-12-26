#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

namespace sfs {

// Transiently estimates the split frequencies of piano unison strings from
// a sustained upper partial. Only compact tuning parameters are returned.
class UnisonDetuneEstimator {
public:
    struct Result {
        std::array<float, 3> detuneCents{0.0f, 0.0f, 0.0f};
        int stringCount = 1;
        float confidence = 0.0f;
        bool measured = false;
    };

    static Result estimate(const float* samples, size_t numSamples,
                           float sampleRate, float centerFrequencyHz,
                           int expectedStrings, float onsetDelayMs,
                           float attackTimeSeconds) {
        Result result;
        result.stringCount = std::clamp(expectedStrings, 1, 3);
        if (result.stringCount <= 1 || !samples || numSamples < 4096 ||
            !std::isfinite(sampleRate) || sampleRate < 8000.0f ||
            !std::isfinite(centerFrequencyHz) || centerFrequencyHz < 80.0f ||
            centerFrequencyHz >= sampleRate * 0.40f ||
            !std::isfinite(onsetDelayMs) || !std::isfinite(attackTimeSeconds))
            return result;

        const double startSeconds =
            std::max(0.0, static_cast<double>(onsetDelayMs) * 0.001) +
            std::clamp(static_cast<double>(attackTimeSeconds) * 0.65, 0.0, 0.20) +
            0.025;
        const size_t start = std::min(numSamples - 1,
            static_cast<size_t>(startSeconds * sampleRate));
        const size_t windowFrames = std::min<size_t>(
            numSamples - start, static_cast<size_t>(sampleRate * 2.0));
        if (windowFrames < static_cast<size_t>(sampleRate * 0.75))
            return result;

        const double maxOffsetHz = std::max(1.0,
            static_cast<double>(centerFrequencyHz) *
                (std::exp2(8.0 / 1200.0) - 1.0));
        constexpr size_t kDecimation = 128;
        const double cutoffHz = std::clamp(maxOffsetHz * 2.5, 18.0, 32.0);
        const double alpha = 1.0 - std::exp(
            -2.0 * 3.14159265358979323846 * cutoffHz / sampleRate);

        std::vector<double> baseReal, baseImag;
        baseReal.reserve(windowFrames / kDecimation + 1);
        baseImag.reserve(windowFrames / kDecimation + 1);

        const double omega = 2.0 * 3.14159265358979323846 *
            centerFrequencyHz / sampleRate;
        const double stepReal = std::cos(omega);
        const double stepImag = std::sin(omega);
        double oscillatorReal = 1.0, oscillatorImag = 0.0;
        double filteredReal = 0.0, filteredImag = 0.0;

        for (size_t frame = 0; frame < windowFrames; ++frame) {
            const float input = samples[start + frame];
            if (!std::isfinite(input))
                return result;

            const double mixedReal = static_cast<double>(input) * oscillatorReal;
            const double mixedImag = -static_cast<double>(input) * oscillatorImag;
            filteredReal += alpha * (mixedReal - filteredReal);
            filteredImag += alpha * (mixedImag - filteredImag);
            if (frame % kDecimation == 0) {
                baseReal.push_back(filteredReal);
                baseImag.push_back(filteredImag);
            }

            const double nextReal =
                oscillatorReal * stepReal - oscillatorImag * stepImag;
            oscillatorImag =
                oscillatorReal * stepImag + oscillatorImag * stepReal;
            oscillatorReal = nextReal;
            if ((frame & 1023u) == 1023u) {
                const double magnitude = std::hypot(oscillatorReal, oscillatorImag);
                if (magnitude > 1.0e-12) {
                    oscillatorReal /= magnitude;
                    oscillatorImag /= magnitude;
                }
            }
        }

        if (baseReal.size() < 128)
            return result;
        const double decimatedRate = sampleRate / kDecimation;
        const double duration = (baseReal.size() - 1) / decimatedRate;
        const double frequencyStep = std::max(0.10, 0.45 / duration);
        const size_t bins = static_cast<size_t>(
            std::ceil(2.0 * maxOffsetHz / frequencyStep)) + 1;
        if (bins < 5 || bins > 1024)
            return result;

        std::vector<double> power(bins, 0.0);
        const size_t count = baseReal.size();
        std::vector<double> hannWindow(count, 1.0);
        for (size_t frame = 0; frame < count; ++frame) {
            hannWindow[frame] = 0.5 - 0.5 * std::cos(
                2.0 * 3.14159265358979323846 * frame / (count - 1));
        }
        for (size_t bin = 0; bin < bins; ++bin) {
            const double deltaHz = -maxOffsetHz + bin * frequencyStep;
            const double phaseStep = 2.0 * 3.14159265358979323846 *
                deltaHz / decimatedRate;
            const double rotReal = std::cos(phaseStep);
            const double rotImag = -std::sin(phaseStep);
            double oscReal = 1.0, oscImag = 0.0;
            double sumReal = 0.0, sumImag = 0.0;
            for (size_t frame = 0; frame < count; ++frame) {
                const double hann = hannWindow[frame];
                const double x = baseReal[frame], y = baseImag[frame];
                sumReal += hann * (x * oscReal - y * oscImag);
                sumImag += hann * (x * oscImag + y * oscReal);
                const double nextReal =
                    oscReal * rotReal - oscImag * rotImag;
                oscImag = oscReal * rotImag + oscImag * rotReal;
                oscReal = nextReal;
            }
            power[bin] = sumReal * sumReal + sumImag * sumImag;
        }

        const double maximumPower = *std::max_element(power.begin(), power.end());
        if (!std::isfinite(maximumPower) || maximumPower <= 1.0e-18)
            return result;

        struct Peak { double offsetHz; double power; };
        std::vector<Peak> candidates;
        for (size_t bin = 1; bin + 1 < bins; ++bin) {
            if (power[bin] < maximumPower * 0.015 ||
                power[bin] < power[bin - 1] || power[bin] <= power[bin + 1])
                continue;
            const double left = std::log(std::max(power[bin - 1], 1.0e-24));
            const double center = std::log(std::max(power[bin], 1.0e-24));
            const double right = std::log(std::max(power[bin + 1], 1.0e-24));
            const double curvature = left - 2.0 * center + right;
            const double fraction = std::abs(curvature) > 1.0e-10
                ? std::clamp(0.5 * (left - right) / curvature, -0.5, 0.5)
                : 0.0;
            candidates.push_back({
                -maxOffsetHz + (bin + fraction) * frequencyStep, power[bin]
            });
        }
        std::sort(candidates.begin(), candidates.end(),
            [](const Peak& a, const Peak& b) { return a.power > b.power; });

        std::vector<Peak> selected;
        const double minSeparation = std::max(0.35, 1.25 / duration);
        for (const auto& peak : candidates) {
            if (peak.power < maximumPower * 0.025)
                continue;
            const bool separated = std::all_of(selected.begin(), selected.end(),
                [&](const Peak& other) {
                    return std::abs(other.offsetHz - peak.offsetHz) >= minSeparation;
                });
            if (!separated)
                continue;
            selected.push_back(peak);
            if (selected.size() == static_cast<size_t>(result.stringCount))
                break;
        }
        if (selected.size() != static_cast<size_t>(result.stringCount))
            return result;

        std::sort(selected.begin(), selected.end(),
            [](const Peak& a, const Peak& b) { return a.offsetHz < b.offsetHz; });
        double meanLogFrequency = 0.0;
        double minimumPower = maximumPower;
        for (const auto& peak : selected) {
            meanLogFrequency += std::log(
                static_cast<double>(centerFrequencyHz) + peak.offsetHz);
            minimumPower = std::min(minimumPower, peak.power);
        }
        const double referenceHz = std::exp(
            meanLogFrequency / static_cast<double>(selected.size()));
        double spread = 0.0;
        for (size_t i = 0; i < selected.size(); ++i) {
            const double frequency = centerFrequencyHz + selected[i].offsetHz;
            const double cents = 1200.0 * std::log2(frequency / referenceHz);
            if (!std::isfinite(cents) || std::abs(cents) > 8.5)
                return result;
            result.detuneCents[i] = static_cast<float>(cents);
            spread = std::max(spread, std::abs(cents));
        }
        if (spread < 0.12)
            return result;

        result.confidence = static_cast<float>(
            std::clamp(minimumPower / maximumPower, 0.0, 1.0));
        result.measured = result.confidence >= 0.025f;
        if (!result.measured)
            result.detuneCents = {0.0f, 0.0f, 0.0f};
        return result;
    }

    // Combine independent velocity / round-robin Take estimates for one
    // note and microphone. A noisy Take must not win merely because it was
    // processed first: use a per-string median, reject estimates that disagree
    // with that consensus, then average the inliers and re-center the offsets.
    static bool aggregateDetunings(
        const std::vector<std::array<float, 3>>& measurements,
        int expectedStrings,
        std::array<float, 3>& detuningsCents) {
        detuningsCents.fill(0.0f);
        const size_t count = static_cast<size_t>(
            std::clamp(expectedStrings, 1, 3));
        if (count <= 1 || measurements.empty())
            return false;

        std::vector<std::array<float, 3>> valid;
        valid.reserve(measurements.size());
        for (const auto& measurement : measurements) {
            std::array<float, 3> centered{};
            float mean = 0.0f;
            bool finite = true;
            for (size_t index = 0; index < count; ++index) {
                const float value = measurement[index];
                if (!std::isfinite(value) || std::abs(value) > 8.5f) {
                    finite = false;
                    break;
                }
                mean += value;
                centered[index] = value;
            }
            if (!finite)
                continue;
            mean /= static_cast<float>(count);
            if (std::abs(mean) > 0.75f)
                continue;
            for (size_t index = 0; index < count; ++index)
                centered[index] -= mean;
            valid.push_back(centered);
        }
        if (valid.empty())
            return false;

        std::array<float, 3> median{};
        for (size_t stringIndex = 0; stringIndex < count; ++stringIndex) {
            std::vector<float> values;
            values.reserve(valid.size());
            for (const auto& measurement : valid)
                values.push_back(measurement[stringIndex]);
            const size_t middle = values.size() / 2;
            std::nth_element(values.begin(), values.begin() +
                static_cast<std::ptrdiff_t>(middle), values.end());
            median[stringIndex] = values[middle];
            if ((values.size() & 1u) == 0u) {
                const float lower = *std::max_element(
                    values.begin(), values.begin() +
                        static_cast<std::ptrdiff_t>(middle));
                median[stringIndex] = 0.5f * (lower + median[stringIndex]);
            }
        }

        std::array<double, 3> sum{};
        size_t inlierCount = 0;
        constexpr float kMaximumTakeMismatchCents = 1.5f;
        for (const auto& measurement : valid) {
            float maximumDifference = 0.0f;
            for (size_t index = 0; index < count; ++index) {
                maximumDifference = std::max(
                    maximumDifference,
                    std::abs(measurement[index] - median[index]));
            }
            if (maximumDifference > kMaximumTakeMismatchCents)
                continue;
            for (size_t index = 0; index < count; ++index)
                sum[index] += measurement[index];
            ++inlierCount;
        }
        if (inlierCount == 0)
            return false;

        float mean = 0.0f;
        for (size_t index = 0; index < count; ++index) {
            detuningsCents[index] = static_cast<float>(
                sum[index] / static_cast<double>(inlierCount));
            mean += detuningsCents[index];
        }
        mean /= static_cast<float>(count);
        for (size_t index = 0; index < count; ++index)
            detuningsCents[index] -= mean;

        const auto bounds = std::minmax_element(
            detuningsCents.begin(),
            detuningsCents.begin() + static_cast<std::ptrdiff_t>(count));
        if (*bounds.second - *bounds.first < 0.12f) {
            detuningsCents.fill(0.0f);
            return false;
        }
        return true;
    }
};

} // namespace sfs
