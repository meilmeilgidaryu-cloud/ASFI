#pragma once

#include "Core/Types.hpp"
#include "ComplexResonator.hpp"
#include <array>
#include <vector>

namespace sfs {

// Modal resonator bank for soundboard / body resonance
class ModalBank {
public:
    static constexpr size_t kMaxModes = 32;

    void prepare(float sampleRate) {
        sampleRate_ = sampleRate;
        for (auto& r : resonators_) r.reset();
        numModes_ = 0;
    }

    void setModes(const std::vector<ModalResonatorParams>& modes) {
        numModes_ = std::min(modes.size(), kMaxModes);
        for (size_t i = 0; i < numModes_; ++i) {
            const auto& m = modes[i];
            resonators_[i].setup(m.frequency, m.decay, sampleRate_);
            resonators_[i].setGain(m.gain);
            q_[i] = m.q;
        }
    }

    void excite(float impulse) noexcept {
        for (size_t i = 0; i < numModes_; ++i) {
            resonators_[i].excite(impulse * (0.5f + 0.5f / (1.0f + q_[i] * 0.01f)));
        }
    }

    float process() noexcept {
        float sum = 0.0f;
        for (size_t i = 0; i < numModes_; ++i) {
            sum += resonators_[i].process();
        }
        return sum;
    }

    void reset() noexcept {
        for (size_t i = 0; i < numModes_; ++i) resonators_[i].reset();
    }

private:
    std::array<ComplexResonator, kMaxModes> resonators_{};
    std::array<float, kMaxModes> q_{};
    size_t numModes_ = 0;
    float sampleRate_ = 48000.0f;
};

} // namespace sfs
