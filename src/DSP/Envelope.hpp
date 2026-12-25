#pragma once
#include "Core/Types.hpp"
#include "Core/Math.hpp"

namespace sfs {

class ADEnvelope {
public:
    void setAttackRelease(float attackSec, float releaseSec, float sampleRate) noexcept {
        attackInc_ = (attackSec > 1e-5f) ? (1.0f / (attackSec * sampleRate)) : 1.0f;
        releaseMul_ = decayFactor(1.0f / std::max(releaseSec, 0.001f), sampleRate);
    }
    void noteOn() noexcept { stage_ = Stage::Attack; }
    void noteOff() noexcept { stage_ = Stage::Release; }
    float process() noexcept {
        switch (stage_) {
        case Stage::Attack:
            level_ += attackInc_;
            if (level_ >= 1.0f) { level_ = 1.0f; stage_ = Stage::Sustain; }
            break;
        case Stage::Sustain: break;
        case Stage::Release:
            level_ *= releaseMul_;
            if (level_ < 1e-5f) { level_ = 0.0f; stage_ = Stage::Idle; }
            break;
        case Stage::Idle: level_ = 0.0f; break;
        }
        return level_;
    }
    bool isActive() const noexcept { return stage_ != Stage::Idle; }
    void reset() noexcept { level_ = 0; stage_ = Stage::Idle; }
private:
    enum class Stage { Idle, Attack, Sustain, Release };
    Stage stage_ = Stage::Idle;
    float level_ = 0, attackInc_ = 0.01f, releaseMul_ = 0.99f;
};

} // namespace sfs
