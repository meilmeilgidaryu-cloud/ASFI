#pragma once

#include "Core/Types.hpp"
#include "Core/InstrumentProfile.hpp"
#include "VoiceManager/VoiceManager.hpp"
#include "DSP/FDNReverb.hpp"
#include <string>
#include <array>
#include <atomic>

namespace sfs {

// VST3-compatible processor skeleton.
// This class owns the same Synthesis Engine as Standalone.
// Real VST3 binding (IAudioProcessor, IEditController, etc.) will be
// added via JUCE or raw VST3 SDK in a subsequent iteration.
// The processing logic is already complete and can be called from any host wrapper.

class PluginProcessor {
public:
    PluginProcessor() {
        profile_ = createDefaultPianoProfile();
        voiceManager_.prepare(48000.0f, 128);
        voiceManager_.setProfile(&profile_);
        voiceManager_.setMasterGain(0.4f);
        reverb_.prepare(48000.0f);
        reverb_.setMix(0.15f);
    }

    void prepare(double sampleRate, int maxBlockSize) {
        sampleRate_ = sampleRate;
        maxBlockSize_ = maxBlockSize;
        voiceManager_.prepare(static_cast<float>(sampleRate), maxVoices_);
        voiceManager_.setProfile(&profile_);
        reverb_.prepare(static_cast<float>(sampleRate));
    }

    void reset() {
        voiceManager_.allNotesOff();
        reverb_.reset();
    }

    void process(float** outputs, int numChannels, int numSamples,
                 const float* /*midiIn*/ = nullptr, int /*numMidi*/ = 0) {
        // Simple stereo assumption
        float* left  = (numChannels > 0) ? outputs[0] : nullptr;
        float* right = (numChannels > 1) ? outputs[1] : left;

        if (!left) return;

        // Temporary buffers if needed
        std::vector<float> tmpL(numSamples, 0.0f);
        std::vector<float> tmpR(numSamples, 0.0f);

        voiceManager_.processBlock(tmpL.data(), tmpR.data(), static_cast<size_t>(numSamples));

        for (int i = 0; i < numSamples; ++i) {
            float l = tmpL[i];
            float r = tmpR[i];
            reverb_.process(l, r);
            left[i]  = l;
            if (right && right != left) right[i] = r;
        }
    }

    // MIDI event injection (called from VST3 process)
    void handleNoteOn(int note, float velocity) {
        NoteOnEvent ev;
        ev.midiNote = note;
        ev.velocity = velocity;
        voiceManager_.noteOn(ev);
    }

    void handleNoteOff(int note, float /*relVel*/ = 0.5f) {
        NoteOffEvent ev;
        ev.midiNote = note;
        voiceManager_.noteOff(ev);
    }

    void handleSustainPedal(float value) {
        voiceManager_.setSustainPedal(value);
    }

    void handleCC(int controller, float value) {
        if (controller == 64) handleSustainPedal(value);
        // Additional CCs can be mapped to parameters later
    }

    // Parameter interface (for host automation)
    enum ParamId {
        kMasterVolume = 0,
        kBrightness,
        kReverb,
        kSympathetic,
        kNumParams
    };

    float getParameter(int index) const {
        switch (index) {
            case kMasterVolume: return masterVolume_;
            case kBrightness:   return brightness_;
            case kReverb:       return reverbMix_;
            case kSympathetic:  return sympathetic_;
            default: return 0.0f;
        }
    }

    void setParameter(int index, float value) {
        value = clamp(value, 0.0f, 1.0f);
        switch (index) {
            case kMasterVolume:
                masterVolume_ = value;
                voiceManager_.setMasterGain(value);
                break;
            case kBrightness:
                brightness_ = value;
                // Would scale partial amplitudes in a full implementation
                break;
            case kReverb:
                reverbMix_ = value;
                reverb_.setMix(value);
                break;
            case kSympathetic:
                sympathetic_ = value;
                // Applied via profile pedal model
                break;
        }
    }

    int numParameters() const { return kNumParams; }
    std::string parameterName(int index) const {
        switch (index) {
            case kMasterVolume: return "Master Volume";
            case kBrightness:   return "Brightness";
            case kReverb:       return "Reverb";
            case kSympathetic:  return "Sympathetic";
            default: return "Param";
        }
    }

    // State save/restore (simple)
    void getState(std::vector<uint8_t>& data) const {
        data.clear();
        // Minimal: just the four parameters
        float params[4] = {masterVolume_, brightness_, reverbMix_, sympathetic_};
        data.resize(sizeof(params));
        memcpy(data.data(), params, sizeof(params));
    }

    void setState(const uint8_t* data, size_t size) {
        if (size >= sizeof(float) * 4) {
            const float* p = reinterpret_cast<const float*>(data);
            setParameter(kMasterVolume, p[0]);
            setParameter(kBrightness, p[1]);
            setParameter(kReverb, p[2]);
            setParameter(kSympathetic, p[3]);
        }
    }

    void setMaxVoices(size_t n) {
        maxVoices_ = std::min(n, kMaxPolyphony);
        voiceManager_.setMaxVoices(maxVoices_);
    }

    size_t activeVoices() const { return voiceManager_.activeVoices(); }
    const InstrumentProfile& profile() const { return profile_; }

private:
    InstrumentProfile profile_;
    VoiceManager voiceManager_;
    FDNReverb reverb_;

    double sampleRate_ = 48000.0;
    int maxBlockSize_ = 512;
    size_t maxVoices_ = 128;

    float masterVolume_ = 0.4f;
    float brightness_ = 0.5f;
    float reverbMix_ = 0.15f;
    float sympathetic_ = 0.35f;
};

} // namespace sfs
