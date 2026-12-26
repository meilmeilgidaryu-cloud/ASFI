#pragma once

#include "Core/Types.hpp"
#include "Core/Math.hpp"
#include <vector>
#include <cmath>
#include <algorithm>

namespace sfs {

class HPSS {
public:
    struct Result {
        std::vector<std::vector<float>> harmonic;
        std::vector<std::vector<float>> percussive;
    };

    static Result separate(const std::vector<std::vector<float>>& mag,
                           int harmFilterLen = 17,
                           int percFilterLen = 17) {
        Result result;
        if (mag.empty() || mag.front().empty())
            return result;

        const size_t frameCount = mag.size();
        const size_t binCount = mag.front().size();
        for (const auto& frame : mag)
            if (frame.size() != binCount)
                return result;

        const int harmonicWindow = std::clamp(harmFilterLen, 1, 255) | 1;
        const int percussiveWindow = std::clamp(percFilterLen, 1, 255) | 1;
        result.harmonic.assign(frameCount, std::vector<float>(binCount, 0.0f));
        result.percussive.assign(frameCount, std::vector<float>(binCount, 0.0f));

        // Reuse line and selection buffers. The old implementation allocated
        // a new vector for every output cell in both median-filter passes.
        std::vector<float> line;
        std::vector<float> filtered;
        std::vector<float> scratch;
        scratch.reserve(static_cast<size_t>(
            std::max(harmonicWindow, percussiveWindow)));

        line.resize(frameCount);
        for (size_t bin = 0; bin < binCount; ++bin) {
            for (size_t frame = 0; frame < frameCount; ++frame)
                line[frame] = mag[frame][bin];
            medianFilterLine(line, harmonicWindow, filtered, scratch);
            for (size_t frame = 0; frame < frameCount; ++frame)
                result.harmonic[frame][bin] = filtered[frame];
        }

        line.resize(binCount);
        for (size_t frame = 0; frame < frameCount; ++frame) {
            for (size_t bin = 0; bin < binCount; ++bin)
                line[bin] = mag[frame][bin];
            medianFilterLine(line, percussiveWindow, filtered, scratch);
            for (size_t bin = 0; bin < binCount; ++bin)
                result.percussive[frame][bin] = filtered[bin];
        }

        // Complementary soft masks retain the original magnitude exactly.
        for (size_t frame = 0; frame < frameCount; ++frame) {
            for (size_t bin = 0; bin < binCount; ++bin) {
                const float harmonic = result.harmonic[frame][bin];
                const float percussive = result.percussive[frame][bin];
                const float denominator = harmonic + percussive + 1.0e-12f;
                result.harmonic[frame][bin] =
                    mag[frame][bin] * harmonic / denominator;
                result.percussive[frame][bin] =
                    mag[frame][bin] * percussive / denominator;
            }
        }
        return result;
    }

private:
    static void medianFilterLine(const std::vector<float>& input,
                                 int windowLength,
                                 std::vector<float>& output,
                                 std::vector<float>& scratch) {
        output.resize(input.size());
        const size_t half = static_cast<size_t>(windowLength / 2);
        for (size_t center = 0; center < input.size(); ++center) {
            const size_t begin = center > half ? center - half : 0;
            const size_t end = std::min(input.size(), center + half + 1);
            scratch.clear();
            for (size_t index = begin; index < end; ++index) {
                const float value = input[index];
                scratch.push_back(std::isfinite(value) ? value : 0.0f);
            }
            const auto middle = scratch.begin() +
                static_cast<std::ptrdiff_t>(scratch.size() / 2);
            std::nth_element(scratch.begin(), middle, scratch.end());
            output[center] = scratch[scratch.size() / 2];
        }
    }
};

} // namespace sfs
