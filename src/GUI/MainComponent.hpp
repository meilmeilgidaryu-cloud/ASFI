#pragma once

#include "Core/Types.hpp"
#include "Core/InstrumentProfile.hpp"
#include <string>
#include <vector>
#include <array>
#include <functional>
#include <iostream>
#include <chrono>

namespace sfs {

// ---------------------------------------------------------------------------
// Parameter & Meter model
// ---------------------------------------------------------------------------
struct GuiParameter {
    std::string id;
    std::string name;
    float minValue = 0.0f;
    float maxValue = 1.0f;
    float defaultValue = 0.5f;
    float currentValue = 0.5f;
    std::string unit;
    bool isDiscrete = false;
};

struct GuiMeter {
    std::string id;
    float levelL = 0.0f;
    float levelR = 0.0f;
    float peakL = 0.0f;
    float peakR = 0.0f;
};

struct GuiDeviceOption {
    std::string id;
    std::string name;
    bool isDefault = false;
};

struct GuiKeyboardState {
    std::array<bool, 128> noteOn{};
    std::array<float, 128> velocity{};
};

// ---------------------------------------------------------------------------
// Measurement Studio state
// ---------------------------------------------------------------------------
struct MeasurementStudioState {
    enum class Phase {
        Idle,
        SelectingLibrary,
        Mapping,
        Analyzing,
        Reviewing,
        SavingProfile,
        Done,
        Cancelled,
        Error
    };

    Phase phase = Phase::Idle;
    std::string libraryPath;
    // Destination for the measured .sfsp profile and companion text report.
    std::string resultDirectory;
    std::string statusMessage = "Ready to measure";
    std::string stageMessage = "Ready";
    std::string detailMessage;
    float progress = 0.0f;          // overall 0..1
    size_t stageCompleted = 0;
    size_t stageTotal = 0;
    size_t activeWorkers = 0;
    int filesFound = 0;
    int filesAnalyzed = 0;
    int keysCompleted = 0;
    float overallConfidence = 0.0f;
    int lastProgressLogBucket = -1;
    std::string lastProgressLogStage;
    std::chrono::steady_clock::time_point lastProgressAt{};
    std::chrono::steady_clock::time_point lastProgressLogAt{};
    std::chrono::steady_clock::time_point lastProgressWatchdogLogAt{};
    bool hasProgressTimestamp = false;
    bool hasProgressLogTimestamp = false;
    std::vector<std::string> logLines;
    bool cancelRequested = false;

    // Preserve the complete measurement history; the GUI log viewport
    // provides scrolling instead of silently dropping older entries.
    void addLog(const std::string& line) {
        logLines.push_back(line);
    }

    // Return every stored entry in Windows-friendly text form for clipboard
    // export. The UI's scroll position never limits the exported history.
    std::string joinedLogText() const {
        std::string result;
        for (size_t i = 0; i < logLines.size(); ++i) {
            if (i != 0)
                result += "\r\n";
            result += logLines[i];
        }
        return result;
    }

    // Preserve stage transitions and 10% milestones, while exposing
    // per-file progress during long stages without flooding the log.
    bool shouldAppendProgressLog(
        const std::string& stage, float overallProgress,
        std::chrono::steady_clock::time_point now) {
        const float boundedProgress = std::clamp(overallProgress, 0.0f, 1.0f);
        const int progressBucket =
            static_cast<int>(boundedProgress * 10.0f);
        const bool stageChanged = stage != lastProgressLogStage;
        const bool milestoneReached =
            progressBucket > lastProgressLogBucket;
        const bool heartbeatDue = hasProgressLogTimestamp &&
            now - lastProgressLogAt >= std::chrono::seconds(3);
        if (!stageChanged && !milestoneReached && !heartbeatDue)
            return false;

        lastProgressLogStage = stage;
        lastProgressLogBucket = progressBucket;
        lastProgressLogAt = now;
        hasProgressLogTimestamp = true;
        return true;
    }
};

// ---------------------------------------------------------------------------
// Preset Browser state
// ---------------------------------------------------------------------------
struct PresetEntry {
    std::string name;
    std::string category;
    std::string path;
    bool favorite = false;
    bool isBuiltin = false;
};

inline bool isPresetDeletable(const PresetEntry& entry) noexcept {
    return !entry.isBuiltin && !entry.path.empty();
}

struct PresetBrowserState {
    std::vector<PresetEntry> presets;
    std::string searchQuery;
    std::string selectedCategory = "All";
    int selectedIndex = 0;
    std::string statusMessage = "No saved presets";
};

// ---------------------------------------------------------------------------
// Main Component – full data model for Standalone / future JUCE UI
// ---------------------------------------------------------------------------
class MainComponent {
public:
    MainComponent() {
        initParameters();
        meters_ = {
            {"output", 0.f, 0.f, 0.f, 0.f},
            {"cpu", 0.f, 0.f, 0.f, 0.f}
        };
        measurement_.addLog("Measurement Studio ready");
    }

    // ---- Parameters ----
    const std::vector<GuiParameter>& parameters() const { return parameters_; }
    GuiParameter* findParameter(const std::string& id) {
        for (auto& p : parameters_) if (p.id == id) return &p;
        return nullptr;
    }
    void setParameter(const std::string& id, float value) {
        auto* p = findParameter(id);
        if (!p) return;
        p->currentValue = clamp(value, p->minValue, p->maxValue);
        if (paramChangedCb_) paramChangedCb_(id, p->currentValue);
    }
    float getParameter(const std::string& id) const {
        for (const auto& p : parameters_) if (p.id == id) return p.currentValue;
        return 0.0f;
    }

    // ---- Meters ----
    std::vector<GuiMeter>& meters() { return meters_; }
    void updateOutputMeter(float l, float r) {
        auto& m = meters_[0];
        m.levelL = l; m.levelR = r;
        m.peakL = std::max(m.peakL * 0.995f, std::abs(l));
        m.peakR = std::max(m.peakR * 0.995f, std::abs(r));
    }
    void updateCpuMeter(float usage) {
        meters_[1].levelL = usage;
        meters_[1].peakL = std::max(meters_[1].peakL * 0.99f, usage);
    }

    // ---- Keyboard ----
    GuiKeyboardState& keyboard() { return keyboard_; }
    void noteOnVisual(int note, float vel) {
        if (note >= 0 && note < 128) {
            keyboard_.noteOn[note] = true;
            keyboard_.velocity[note] = vel;
        }
    }
    void noteOffVisual(int note) {
        if (note >= 0 && note < 128) {
            keyboard_.noteOn[note] = false;
            keyboard_.velocity[note] = 0.0f;
        }
    }

    void allNotesOffVisual() noexcept {
        keyboard_.noteOn.fill(false);
        keyboard_.velocity.fill(0.0f);
    }

    // ---- Profile / Status ----
    void setCurrentProfileName(const std::string& name) { profileName_ = name; }
    const std::string& currentProfileName() const { return profileName_; }

    std::string statusText = "Ready";
    std::string audioDeviceName = "Default";
    std::string midiDeviceName = "Virtual";
    std::vector<GuiDeviceOption> audioDeviceChoices;
    std::vector<GuiDeviceOption> audioDriverChoices;
    std::vector<GuiDeviceOption> audioSampleRateChoices;
    std::vector<GuiDeviceOption> audioBufferSizeChoices;
    std::vector<GuiDeviceOption> midiDeviceChoices;
    std::string selectedAudioDeviceId = "default";
    std::string selectedAudioDriverId = "shared";
    std::string selectedAudioSampleRateId = "48000";
    std::string selectedAudioBufferSizeId = "256";
    std::string audioDriverName = "WASAPI Shared";
    std::string audioSampleRateName = "48 kHz";
    std::string audioBufferSizeName = "256 frames";
    std::string audioConfigurationStatus = "Waiting for audio endpoint";
    std::string selectedMidiDeviceId = "virtual";
    int activeVoices = 0;
    float cpuUsage = 0.0f;
    int polyphonySetting = 128;

    // Audio diagnostics are copied from atomic snapshots on the UI thread.
    // Deadline overruns indicate processing time beyond the current buffer
    // budget; they are not claimed to be hardware underrun notifications.
    uint64_t audioCallbackCount = 0;
    uint64_t audioCallbackExceptions = 0;
    uint64_t audioRenderDeadlineMisses = 0;
    uint64_t audioCallbackDeadlineMisses = 0;
    uint64_t audioNoFramesWakeups = 0;
    uint64_t audioGetBufferFailures = 0;
    uint64_t audioReleaseBufferFailures = 0;
    uint32_t audioFramesAvailable = 0;
    uint32_t audioPaddingFrames = 0;
    int audioSampleRate = 0;
    int audioBufferSize = 0;
    float audioBudgetMs = 0.0f;
    float audioRenderMs = 0.0f;
    float audioMaxRenderMs = 0.0f;
    float audioCallbackMs = 0.0f;
    float audioMaxCallbackMs = 0.0f;
    float audioRenderLoad = 0.0f;
    float audioCallbackLoad = 0.0f;
    uint64_t audioParallelDispatchCount = 0;
    uint64_t audioParallelLastWaitNs = 0;
    uint64_t audioParallelMaxWaitNs = 0;
    uint64_t audioParallelLastDispatchNs = 0;
    uint64_t audioParallelMaxDispatchNs = 0;
    size_t audioParallelWorkerCount = 0;
    std::string audioDiagnosticsFile = "AudioDiagnostics.csv";

    // ---- Measurement Studio ----
    MeasurementStudioState& measurement() { return measurement_; }
    const MeasurementStudioState& measurement() const { return measurement_; }

    void startMeasurement(const std::string& libraryPath) {
        measurement_.phase = MeasurementStudioState::Phase::SelectingLibrary;
        measurement_.libraryPath = libraryPath;
        measurement_.progress = 0.0f;
        measurement_.stageMessage = "Preparing measurement";
        measurement_.detailMessage.clear();
        measurement_.stageCompleted = 0;
        measurement_.stageTotal = 0;
        measurement_.activeWorkers = 0;
        measurement_.hasProgressTimestamp = false;
        measurement_.lastProgressAt = {};
        measurement_.lastProgressLogAt = {};
        measurement_.lastProgressWatchdogLogAt = {};
        measurement_.hasProgressLogTimestamp = false;
        measurement_.lastProgressLogBucket = -1;
        measurement_.lastProgressLogStage.clear();
        measurement_.filesFound = 0;
        measurement_.filesAnalyzed = 0;
        measurement_.keysCompleted = 0;
        measurement_.cancelRequested = false;
        measurement_.statusMessage = "Scanning library...";
        measurement_.addLog("Library: " + libraryPath);
    }

    void cancelMeasurement() {
        measurement_.cancelRequested = true;
        measurement_.statusMessage = "Cancel requested";
        measurement_.addLog("User cancelled measurement");
    }

    // ---- Preset Browser ----
    PresetBrowserState& presets() { return presets_; }
    const PresetBrowserState& presets() const { return presets_; }
    void addPreset(const PresetEntry& e) { presets_.presets.push_back(e); }
    void clearPresets() {
        presets_.presets.clear();
        presets_.selectedIndex = -1;
    }
    void setPresetStatus(const std::string& status) {
        presets_.statusMessage = status;
    }

    // ---- Callbacks ----
    using ParamChangedFn = std::function<void(const std::string&, float)>;
    void setParameterChangedCallback(ParamChangedFn cb) { paramChangedCb_ = std::move(cb); }

    // ---- Console rendering (for headless / first ZIP) ----
    void printFullStatus() const {
        std::cout << "\n========== SampleFreeSynth ==========\n";
        std::cout << "Profile : " << profileName_ << "\n";
        std::cout << "Status  : " << statusText << "\n";
        std::cout << "Audio   : " << audioDeviceName << "\n";
        std::cout << "MIDI    : " << midiDeviceName << "\n";
        std::cout << "Voices  : " << activeVoices << " / " << polyphonySetting << "\n";
        std::cout << "CPU     : " << (cpuUsage * 100.0f) << " %\n";
        std::cout << "--- Parameters ---\n";
        for (const auto& p : parameters_) {
            std::cout << "  " << p.name << " = " << p.currentValue;
            if (!p.unit.empty()) std::cout << " " << p.unit;
            std::cout << "\n";
        }
        std::cout << "--- Measurement Studio ---\n";
        std::cout << "  Phase   : " << phaseToString(measurement_.phase) << "\n";
        std::cout << "  Progress: " << (measurement_.progress * 100.0f) << " %\n";
        std::cout << "  Message : " << measurement_.statusMessage << "\n";
        std::cout << "  Keys    : " << measurement_.keysCompleted << " / 88\n";
        if (!measurement_.logLines.empty()) {
            std::cout << "  Last log: " << measurement_.logLines.back() << "\n";
        }
        std::cout << "=====================================\n";
    }

private:
    void initParameters() {
        parameters_ = {
            {"master_volume",   "Master Volume",    0.0f, 1.0f, 0.35f, 0.35f, ""},
            {"brightness",      "Brightness",       0.0f, 1.0f, 0.5f,  0.5f,  ""},
            {"attack",          "Attack",           0.001f, 0.1f, 0.005f, 0.005f, "s"},
            {"decay",           "Decay",            0.1f, 10.0f, 2.0f, 2.0f, "s"},
            {"release",         "Release",          0.01f, 2.0f, 0.12f, 0.12f, "s"},
            {"inharmonicity",   "Inharmonicity",    0.0f, 2.0f, 1.0f, 1.0f, "x"},
            {"detune",          "Tuning Offset",    -20.0f, 20.0f, 0.0f, 0.0f, "cents"},
            {"resonance",       "Resonance",        0.0f, 1.0f, 0.35f, 0.35f, ""},
            {"sympathetic",     "Sympathetic",      0.0f, 1.0f, 0.35f, 0.35f, ""},
            {"hammer_noise",    "Hammer Noise",     0.0f, 1.0f, 0.4f, 0.4f, ""},
            {"mech_noise",      "Mechanical Noise", 0.0f, 1.0f, 0.3f, 0.3f, ""},
            {"reverb",          "Reverb",           0.0f, 1.0f, 0.18f, 0.18f, ""},
            {"stereo_width",    "Stereo Width",     0.0f, 1.0f, 0.75f, 0.75f, ""},
            {"mic_close",       "Mic Close",        0.0f, 1.0f, 0.70f, 0.70f, ""},
            {"mic_player",      "Mic Player",       0.0f, 1.0f, 0.15f, 0.15f, ""},
            {"mic_room",        "Mic Room",         0.0f, 1.0f, 0.15f, 0.15f, ""},
            {"mic_ambient",     "Mic Ambient",      0.0f, 1.0f, 0.00f, 0.00f, ""},
            {"polyphony",       "Polyphony",        64.0f, 384.0f, 128.0f, 128.0f, "voices", true},
        };
    }

    static const char* phaseToString(MeasurementStudioState::Phase p) {
        switch (p) {
            case MeasurementStudioState::Phase::Idle: return "Idle";
            case MeasurementStudioState::Phase::SelectingLibrary: return "Selecting Library";
            case MeasurementStudioState::Phase::Mapping: return "Mapping";
            case MeasurementStudioState::Phase::Analyzing: return "Analyzing";
            case MeasurementStudioState::Phase::Reviewing: return "Reviewing";
            case MeasurementStudioState::Phase::SavingProfile: return "Saving Profile";
            case MeasurementStudioState::Phase::Done: return "Done";
            case MeasurementStudioState::Phase::Cancelled: return "Cancelled";
            case MeasurementStudioState::Phase::Error: return "Error";
        }
        return "Unknown";
    }

    std::vector<GuiParameter> parameters_;
    std::vector<GuiMeter> meters_;
    GuiKeyboardState keyboard_;
    MeasurementStudioState measurement_;
    PresetBrowserState presets_;
    std::string profileName_ = "Default Acoustic Piano";
    ParamChangedFn paramChangedCb_;
};

} // namespace sfs
