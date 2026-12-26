#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <cstddef>
#include <limits>
#include <vector>

namespace sfs {

// Decomposes one measured piano partial into its independently tuned string
// phasors. Source samples are read transiently and are never retained.
class UnisonPartialPhasorEstimator {
public:
    struct Result {
        std::array<float, 3> amplitudeWeights{1.0f, 0.0f, 0.0f};
        std::array<float, 3> phaseRadians{0.0f, 0.0f, 0.0f};
        std::array<float, 3> frequencyRatios{1.0f, 1.0f, 1.0f};
        int stringCount = 1;
        float confidence = 0.0f;
        bool measured = false;
    };

    static Result estimate(
        const float* samples, size_t numSamples, float sampleRate,
        float centerFrequencyHz, int expectedStrings,
        const std::array<float, 3>& detuneCents,
        float onsetDelayMs, float attackTimeSeconds,
        float decayRate = 0.0f) {
        Result result;
        result.stringCount = std::clamp(expectedStrings, 1, 3);
        if (result.stringCount <= 1 || !samples || numSamples < 4096 ||
            !std::isfinite(sampleRate) || sampleRate < 8000.0f ||
            sampleRate > 384000.0f ||
            !std::isfinite(centerFrequencyHz) || centerFrequencyHz < 80.0f ||
            centerFrequencyHz >= sampleRate * 0.40f ||
            !std::isfinite(onsetDelayMs) || onsetDelayMs < 0.0f ||
            !std::isfinite(attackTimeSeconds) || attackTimeSeconds < 0.0f)
            return result;

        const size_t onset = std::min(
            numSamples - 1,
            static_cast<size_t>(static_cast<double>(onsetDelayMs) *
                                0.001 * sampleRate));
        if (numSamples - onset < static_cast<size_t>(sampleRate * 0.80))
            return result;

        const size_t stringCount = static_cast<size_t>(result.stringCount);
        std::array<double, 3> offsetsHz{};
        double maximumOffsetHz = 0.0;
        for (size_t stringIndex = 0; stringIndex < stringCount; ++stringIndex) {
            const float cents = detuneCents[stringIndex];
            if (!std::isfinite(cents) || std::abs(cents) > 8.5f)
                return result;
            const double ratio = std::exp2(static_cast<double>(cents) / 1200.0);
            result.frequencyRatios[stringIndex] = static_cast<float>(ratio);
            offsetsHz[stringIndex] =
                static_cast<double>(centerFrequencyHz) * (ratio - 1.0);
            maximumOffsetHz = std::max(
                maximumOffsetHz, std::abs(offsetsHz[stringIndex]));
        }
        if (maximumOffsetHz < 0.03)
            return result;

        // Four cascaded complex one-pole filters isolate the selected partial
        // while preserving enough phase information for a calibrated fit.
        const double cutoffHz = std::clamp(
            maximumOffsetHz * 3.5 + 8.0, 18.0, 40.0);
        const double alpha = 1.0 - std::exp(
            -2.0 * 3.14159265358979323846 * cutoffHz / sampleRate);
        const double baseOmega = 2.0 * 3.14159265358979323846 *
                                 centerFrequencyHz / sampleRate;
        const double stepReal = std::cos(baseOmega);
        const double stepImag = -std::sin(baseOmega);
        double oscillatorReal = 1.0;
        double oscillatorImag = 0.0;
        std::array<std::complex<double>, 4> lowpass{};

        const double fitStartSeconds = std::max(
            0.060, static_cast<double>(attackTimeSeconds) * 0.65 + 0.035);
        constexpr double kFitDurationSeconds = 1.25;
        const double availableSeconds =
            static_cast<double>(numSamples - onset) / sampleRate;
        const double fitEndSeconds = std::min(
            availableSeconds, fitStartSeconds + kFitDurationSeconds);
        if (fitEndSeconds - fitStartSeconds < 0.70)
            return result;

        struct Observation {
            double timeSeconds = 0.0;
            std::complex<double> value{};
            double weight = 0.0;
        };
        std::vector<Observation> observations;
        constexpr size_t kDecimation = 64;
        const size_t endFrame = std::min(
            numSamples - onset,
            static_cast<size_t>(fitEndSeconds * sampleRate));
        observations.reserve(endFrame / kDecimation + 1);

        for (size_t frame = 0; frame < endFrame; ++frame) {
            const float input = samples[onset + frame];
            if (!std::isfinite(input))
                return result;
            const double mixedReal = 2.0 * static_cast<double>(input) *
                                     oscillatorReal;
            const double mixedImag = 2.0 * static_cast<double>(input) *
                                     oscillatorImag;
            std::complex<double> filtered(mixedReal, mixedImag);
            for (auto& stage : lowpass) {
                stage += alpha * (filtered - stage);
                filtered = stage;
            }

            const double elapsed = static_cast<double>(frame) / sampleRate;
            if (frame % kDecimation == 0 &&
                elapsed >= fitStartSeconds && elapsed <= fitEndSeconds) {
                const double position = (elapsed - fitStartSeconds) /
                    (fitEndSeconds - fitStartSeconds);
                const double window = 0.5 - 0.5 * std::cos(
                    2.0 * 3.14159265358979323846 * position);
                observations.push_back({elapsed, filtered, window});
            }

            const double nextReal =
                oscillatorReal * stepReal - oscillatorImag * stepImag;
            oscillatorImag =
                oscillatorReal * stepImag + oscillatorImag * stepReal;
            oscillatorReal = nextReal;
            if ((frame & 1023u) == 1023u) {
                const double magnitude =
                    std::hypot(oscillatorReal, oscillatorImag);
                if (magnitude > 1.0e-12) {
                    oscillatorReal /= magnitude;
                    oscillatorImag /= magnitude;
                }
            }
        }
        if (observations.size() < 256)
            return result;

        const double safeDecay = std::isfinite(decayRate)
            ? std::clamp(static_cast<double>(decayRate), 0.0, 20.0)
            : 0.0;
        std::array<std::complex<double>, 3> coefficients{};
        std::array<std::array<std::complex<double>, 4>, 3> matrix{};
        double totalEnergy = 0.0;
        for (const auto& observation : observations) {
            if (observation.weight <= 0.0)
                continue;
            const double envelope = std::exp(
                -safeDecay * observation.timeSeconds);
            std::array<std::complex<double>, 3> basis{};
            for (size_t stringIndex = 0; stringIndex < stringCount;
                 ++stringIndex) {
                const double phase = 2.0 * 3.14159265358979323846 *
                    offsetsHz[stringIndex] * observation.timeSeconds;
                basis[stringIndex] = envelope *
                    std::complex<double>(std::cos(phase), std::sin(phase));
            }
            const double weight = observation.weight;
            totalEnergy += weight * std::norm(observation.value);
            for (size_t row = 0; row < stringCount; ++row) {
                const auto conjugate = std::conj(basis[row]);
                matrix[row][stringCount] +=
                    weight * conjugate * observation.value;
                for (size_t column = 0; column < stringCount; ++column)
                    matrix[row][column] +=
                        weight * conjugate * basis[column];
            }
        }
        if (!std::isfinite(totalEnergy) || totalEnergy <= 1.0e-14)
            return result;

        double largestDiagonal = 0.0;
        for (size_t i = 0; i < stringCount; ++i)
            largestDiagonal = std::max(
                largestDiagonal, std::abs(matrix[i][i]));
        if (!std::isfinite(largestDiagonal) || largestDiagonal <= 1.0e-12)
            return result;

        // Solve the tiny (at most 3x3) complex normal system with partial
        // pivoting. Poorly separated frequencies are rejected, not guessed.
        double smallestPivot = largestDiagonal;
        for (size_t column = 0; column < stringCount; ++column) {
            size_t pivotRow = column;
            double pivotMagnitude = std::abs(matrix[column][column]);
            for (size_t row = column + 1; row < stringCount; ++row) {
                const double candidate = std::abs(matrix[row][column]);
                if (candidate > pivotMagnitude) {
                    pivotMagnitude = candidate;
                    pivotRow = row;
                }
            }
            smallestPivot = std::min(smallestPivot, pivotMagnitude);
            if (!std::isfinite(pivotMagnitude) ||
                pivotMagnitude <= largestDiagonal * 1.0e-5)
                return result;
            if (pivotRow != column)
                std::swap(matrix[pivotRow], matrix[column]);

            const auto pivot = matrix[column][column];
            for (size_t item = column; item <= stringCount; ++item)
                matrix[column][item] /= pivot;
            for (size_t row = 0; row < stringCount; ++row) {
                if (row == column)
                    continue;
                const auto factor = matrix[row][column];
                for (size_t item = column; item <= stringCount; ++item)
                    matrix[row][item] -= factor * matrix[column][item];
            }
        }
        const double conditioning = smallestPivot / largestDiagonal;
        if (!std::isfinite(conditioning) || conditioning < 1.0e-4)
            return result;
        for (size_t i = 0; i < stringCount; ++i)
            coefficients[i] = matrix[i][stringCount];

        // Correct the known four-pole low-pass transfer function at each
        // measured string offset so magnitude and phase refer to the onset.
        std::array<double, 3> componentAmplitudes{};
        std::array<std::complex<double>, 3> filterResponses{};
        double amplitudeEnergy = 0.0;
        double minimumAmplitude = std::numeric_limits<double>::max();
        double maximumAmplitude = 0.0;
        for (size_t stringIndex = 0; stringIndex < stringCount; ++stringIndex) {
            const double phase = 2.0 * 3.14159265358979323846 *
                                 offsetsHz[stringIndex] / sampleRate;
            const std::complex<double> rotation(std::cos(phase), -std::sin(phase));
            const std::complex<double> response =
                alpha / (1.0 - (1.0 - alpha) * rotation);
            const std::complex<double> totalResponse =
                response * response * response * response;
            if (std::abs(totalResponse) <= 1.0e-9)
                return result;
            filterResponses[stringIndex] = totalResponse;
            coefficients[stringIndex] /= totalResponse;
            componentAmplitudes[stringIndex] =
                2.0 * std::abs(coefficients[stringIndex]);
            if (!std::isfinite(componentAmplitudes[stringIndex]) ||
                componentAmplitudes[stringIndex] <= 1.0e-8)
                return result;
            amplitudeEnergy += componentAmplitudes[stringIndex] *
                               componentAmplitudes[stringIndex];
            minimumAmplitude = std::min(
                minimumAmplitude, componentAmplitudes[stringIndex]);
            maximumAmplitude = std::max(
                maximumAmplitude, componentAmplitudes[stringIndex]);
        }
        const double amplitudeNorm = std::sqrt(amplitudeEnergy);
        if (!std::isfinite(amplitudeNorm) || amplitudeNorm <= 1.0e-8 ||
            minimumAmplitude / maximumAmplitude < 0.025)
            return result;

        double residualEnergy = 0.0;
        for (const auto& observation : observations) {
            const double envelope = std::exp(
                -safeDecay * observation.timeSeconds);
            std::complex<double> fitted{};
            for (size_t stringIndex = 0; stringIndex < stringCount;
                 ++stringIndex) {
                const double phase = 2.0 * 3.14159265358979323846 *
                    offsetsHz[stringIndex] * observation.timeSeconds;
                fitted += coefficients[stringIndex] *
                    filterResponses[stringIndex] * envelope *
                    std::complex<double>(std::cos(phase), std::sin(phase));
            }
            residualEnergy += observation.weight *
                std::norm(observation.value - fitted);
        }
        const double explained = std::clamp(
            1.0 - residualEnergy / totalEnergy, 0.0, 1.0);
        const double balance = std::clamp(
            (minimumAmplitude / maximumAmplitude) / 0.08, 0.0, 1.0);
        const double fitCondition = std::clamp(conditioning / 0.02, 0.0, 1.0);
        const double confidence = explained * balance * fitCondition;
        if (!std::isfinite(confidence) || confidence < 0.68)
            return result;

        for (size_t stringIndex = 0; stringIndex < stringCount; ++stringIndex) {
            result.amplitudeWeights[stringIndex] = static_cast<float>(
                componentAmplitudes[stringIndex] / amplitudeNorm);
            result.phaseRadians[stringIndex] = static_cast<float>(
                std::arg(coefficients[stringIndex]));
            if (!std::isfinite(result.phaseRadians[stringIndex]))
                return Result{};
        }
        result.confidence = static_cast<float>(confidence);
        result.measured = true;
        return result;
    }
};

} // namespace sfs
