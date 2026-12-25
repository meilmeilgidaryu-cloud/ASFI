#pragma once

#include "Core/Types.hpp"
#include "Core/InstrumentProfile.hpp"
#include "Core/Simd.hpp"
#include "Core/SimdAdvanced.hpp"
#include "Core/ThreadPool.hpp"
#include "Core/AlignedBuffer.hpp"
#include "Core/SpscQueue.hpp"
#include "Core/ParallelRenderer.hpp"
#include "SynthesisEngine/Voice.hpp"
#include "SynthesisEngine/SympatheticResonance.hpp"
#include <array>
#include <vector>
#include <set>
#include <memory>
#include <algorithm>

namespace sfs {

class VoiceManager {
public:
    static constexpr size_t kMaxBlock = 512;

    void prepare(float sampleRate, size_t maxVoices = kDefaultPolyphony) {
        sampleRate_ = sampleRate;
        maxVoices_ = std::max<size_t>(1, std::min(maxVoices, kMaxPolyphony));

        // Each voice contains sizeable resonator/filter state. Keep this
        // fixed-capacity storage on the heap rather than inflating the
        // VoiceManager stack footprint (the default Windows stack is small).
        voices_ = std::make_unique<Voice[]>(kMaxPolyphony);
        voiceKeys_ = std::make_unique<KeyProfile[]>(kMaxPolyphony);
        for (size_t i = 0; i < maxVoices_; ++i)
            voices_[i].prepare(sampleRate);
        sympathetic_.prepare(sampleRate);
        activeCount_ = 0;
        sustainPedal_ = 0.0f;

        ensureRenderer_();
    }

    void setProfile(const InstrumentProfile* profile) {
        profile_ = profile;
        if (profile_) {
            micBlend_ = profile_->defaultMicBlend;
            micBlend_.normalize();
            if (profile_->hasLearnedNoise) {
                for (size_t i = 0; i < maxVoices_; ++i)
                    voices_[i].setNoiseStats(profile_->hammerNoise,
                                             profile_->keyOffNoise,
                                             profile_->pedalNoise);
            }
            updateSympatheticFromProfile();
        }
    }

    void setMicBlend(const MicBlendSettings& b) {
        micBlend_ = b;
        micBlend_.normalize();
    }
    MicBlendSettings micBlend() const { return micBlend_; }

    void setMaxVoices(size_t n) {
        const size_t requested = std::max<size_t>(1, std::min(n, kMaxPolyphony));
        if (voices_) {
            if (requested < maxVoices_) {
                for (size_t i = requested; i < maxVoices_; ++i)
                    voices_[i].forceOff();
            } else {
                for (size_t i = maxVoices_; i < requested; ++i)
                    voices_[i].prepare(sampleRate_);
            }
        }
        maxVoices_ = requested;
        ensureRenderer_();
    }
    size_t maxVoices() const noexcept { return maxVoices_; }
    size_t activeVoices() const noexcept { return activeCount_; }

    void setSustainPedal(float amount) {
        sustainPedal_ = clamp(amount, 0.0f, 1.0f);
        sympathetic_.setPedalAmount(sustainPedal_);
    }

    KeyProfile blendedKey(int midiNote) const {
        if (!profile_) return KeyProfile{};
        if (!profile_->hasMicProfiles)
            return profile_->getKey(midiNote);

        KeyProfile out;
        float wsum = 0.0f;
        const MicSlot slots[4] = { MicSlot::Close, MicSlot::Player, MicSlot::Room, MicSlot::Ambient };
        for (MicSlot s : slots) {
            float w = micBlend_.weight(s);
            if (w < 1e-4f) continue;
            const auto& mk = profile_->getMicKey(s, midiNote);
            if (mk.partials.empty()) continue;
            if (out.partials.empty()) {
                out = mk;
                for (auto& p : out.partials) p.amplitude *= w;
                wsum = w;
            } else {
                out.inharmonicityB = (out.inharmonicityB * wsum + mk.inharmonicityB * w) / (wsum + w);
                out.attackTime = (out.attackTime * wsum + mk.attackTime * w) / (wsum + w);
                size_t n = std::min(out.partials.size(), mk.partials.size());
                for (size_t i = 0; i < n; ++i)
                    out.partials[i].amplitude += mk.partials[i].amplitude * w;
                if (mk.partials.size() > out.partials.size()) {
                    for (size_t i = out.partials.size(); i < mk.partials.size(); ++i) {
                        Partial p = mk.partials[i];
                        p.amplitude *= w;
                        out.partials.push_back(p);
                    }
                }
                out.residual.energy = (out.residual.energy * wsum + mk.residual.energy * w) / (wsum + w);
                wsum += w;
            }
        }
        if (out.partials.empty())
            return profile_->getKey(midiNote);
        float maxA = 0.0f;
        for (auto& pr : out.partials) maxA = std::max(maxA, pr.amplitude);
        if (maxA > 1e-9f)
            for (auto& pr : out.partials) pr.amplitude /= maxA;
        return out;
    }

    void noteOn(const NoteOnEvent& ev) {
        if (!profile_) return;
        size_t idx = findFreeVoice();
        if (idx == size_t(-1)) idx = stealVoice(ev.midiNote);
        if (idx == size_t(-1)) return;

        voiceKeys_[idx] = blendedKey(ev.midiNote);
        voices_[idx].setBrightness(brightness_);
        voices_[idx].noteOn(ev, voiceKeys_[idx], profile_->soundboardModes, masterGain_);
        heldNotes_.insert(ev.midiNote);
        ++activeCount_;
        updateSympatheticFromProfile();
    }

    void noteOff(const NoteOffEvent& ev) {
        heldNotes_.erase(ev.midiNote);
        for (size_t i = 0; i < maxVoices_; ++i) {
            if (voices_[i].isActive() && voices_[i].midiNote() == ev.midiNote) {
                if (sustainPedal_ < 0.1f)
                    voices_[i].noteOff(ev.releaseVelocity);
            }
        }
        updateSympatheticFromProfile();
    }

    void allNotesOff() {
        for (size_t i = 0; i < maxVoices_; ++i)
            if (voices_[i].isActive()) voices_[i].forceOff();
        heldNotes_.clear();
        activeCount_ = 0;
        sympathetic_.reset();
    }

    void setMasterGain(float g) noexcept { masterGain_ = g; }

    void setBrightness(float b) noexcept {
        brightness_ = clamp(b, 0.0f, 1.0f);
        for (size_t i = 0; i < maxVoices_; ++i)
            voices_[i].setBrightness(brightness_);
    }

    // Block render: SIMD clear + optional parallel voice chunks + scaleAdd mix
    void processBlock(float* left, float* right, size_t nFrames) {
        if (nFrames == 0) return;
        if (nFrames > kMaxBlock) nFrames = kMaxBlock;

        Simd::clear(left, nFrames);
        Simd::clear(right, nFrames);

        activeIdx_.clear();
        for (size_t v = 0; v < maxVoices_; ++v)
            if (voices_[v].isActive()) activeIdx_.push_back(v);
        const size_t nActive = activeIdx_.size();
        activeCount_ = nActive;

        if (nActive == 0) {
            for (size_t f = 0; f < nFrames; ++f) {
                float sym = sympathetic_.process();
                left[f] += sym * 0.5f;
                right[f] += sym * 0.5f;
            }
            return;
        }

        // SIMD × multithread via ParallelVoiceRenderer
        ensureRenderer_();
        renderer_->render(
            activeIdx_.data(), nActive, left, right, nFrames,
            [this](size_t voiceIndex, float* L, float* R, size_t n) {
                voices_[voiceIndex].processBlock(L, R, n);
            });

        float energy = 0.0f;
        for (size_t ai = 0; ai < nActive; ++ai)
            energy += voices_[activeIdx_[ai]].currentEnergy();
        sympathetic_.inject(energy * 0.01f / static_cast<float>(std::max<size_t>(1, nActive)));

        for (size_t f = 0; f < nFrames; ++f) {
            float sym = sympathetic_.process();
            left[f] += sym * 0.5f;
            right[f] += sym * 0.5f;
        }
#if SFS_HAS_AVX2
        softClip_fast(left, nFrames);
        softClip_fast(right, nFrames);
#else
        Simd::softClip(left, nFrames);
        Simd::softClip(right, nFrames);
#endif

        size_t still = 0;
        for (size_t v = 0; v < maxVoices_; ++v)
            if (voices_[v].isActive()) ++still;
        activeCount_ = still;
    }

private:
    void ensureRenderer_() {
        if (renderer_) return;
        ParallelRenderConfig config;
        const size_t hardware = std::max<size_t>(1, std::thread::hardware_concurrency());
        config.maxWorkers = std::min<size_t>(8, hardware > 1 ? hardware - 1 : 1);
        renderer_ = std::make_unique<ParallelVoiceRenderer>(config);
    }

    size_t findFreeVoice() const {
        for (size_t i = 0; i < maxVoices_; ++i)
            if (!voices_[i].isActive()) return i;
        return size_t(-1);
    }
    size_t stealVoice(int) {
        size_t q = 0; float minE = 1e9f;
        for (size_t i = 0; i < maxVoices_; ++i)
            if (voices_[i].isActive()) {
                float e = voices_[i].currentEnergy();
                if (e < minE) { minE = e; q = i; }
            }
        voices_[q].forceOff();
        return q;
    }
    void updateSympatheticFromProfile() {
        if (!profile_) return;
        std::vector<float> freqs;
        for (int note : heldNotes_)
            freqs.push_back(profile_->getKey(note).fundamentalHz);
        sympathetic_.setPedalAmount(sustainPedal_);
        sympathetic_.updateOpenStrings(freqs, profile_->pedal.sympatheticGain);
    }

    std::unique_ptr<Voice[]> voices_;
    std::unique_ptr<KeyProfile[]> voiceKeys_;
    SympatheticResonance sympathetic_;
    const InstrumentProfile* profile_ = nullptr;
    MicBlendSettings micBlend_{};
    std::set<int> heldNotes_;
    float sampleRate_ = 48000.0f;
    size_t maxVoices_ = kDefaultPolyphony;
    size_t activeCount_ = 0;
    float masterGain_ = 0.5f;
    float brightness_ = 0.5f;
    float sustainPedal_ = 0.0f;

    std::vector<size_t> activeIdx_;
    std::unique_ptr<ParallelVoiceRenderer> renderer_;
};

} // namespace sfs
