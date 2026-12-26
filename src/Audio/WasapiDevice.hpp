#pragma once

#include "Core/Types.hpp"
#include <string>
#include <vector>
#include <functional>
#include <atomic>
#include <mutex>
#include <algorithm>
#include <cstdint>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <functiondiscoverykeys_devpkey.h>
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "winmm.lib")
#endif

namespace sfs {

struct AudioDeviceInfo {
    std::string id;
    std::string name;
    bool isDefault = false;
    int maxChannels = 2;
    // Exact endpoint format support, probed separately for each WASAPI mode.
    // The settings menu must not offer rates that the selected endpoint/mode
    // will reject in WasapiDevice::startAudioStream().
    std::vector<int> supportedSampleRates;
    std::vector<int> supportedSharedSampleRates;
    std::vector<int> supportedExclusiveSampleRates;
    std::vector<int> supportedBufferSizes;

    const std::vector<int>& sampleRatesForMode(
        bool exclusiveMode) const noexcept {
        return exclusiveMode
            ? supportedExclusiveSampleRates
            : supportedSharedSampleRates;
    }

    bool supportsSampleRate(int rate, bool exclusiveMode) const noexcept {
        const auto& rates = sampleRatesForMode(exclusiveMode);
        return std::find(rates.begin(), rates.end(), rate) != rates.end();
    }
};

struct AudioSettings {
    std::string deviceId;
    int sampleRate = 48000;
    int bufferSize = 256;
    int numChannels = 2;
    // false: WASAPI shared mode (Windows audio engine).
    // true: WASAPI exclusive mode (endpoint format/period requested directly).
    bool exclusiveMode = false;
};

// IAudioClient3 accepts only periods aligned to the endpoint's shared-mode
// fundamental period. Map a user's requested frame count to the nearest
// supported period without exceeding the advertised range.
inline uint32_t resolveWasapiSharedPeriodFrames(
    uint32_t requestedFrames, uint32_t fundamentalFrames,
    uint32_t minimumFrames, uint32_t maximumFrames) noexcept {
    if (fundamentalFrames == 0 || minimumFrames == 0 ||
        maximumFrames < minimumFrames)
        return 0;

    // IAudioClient3 requires PeriodInFrames to be an integer multiple of the
    // fundamental period. The minimum period is a lower bound, not an offset.
    const uint64_t minMultiple =
        (static_cast<uint64_t>(minimumFrames) + fundamentalFrames - 1u) /
        fundamentalFrames;
    const uint64_t maxMultiple = maximumFrames / fundamentalFrames;
    if (minMultiple > maxMultiple)
        return 0;

    const uint64_t roundedMultiple =
        (static_cast<uint64_t>(requestedFrames) + fundamentalFrames / 2u) /
        fundamentalFrames;
    const uint64_t selectedMultiple = std::min(
        maxMultiple, std::max(minMultiple, roundedMultiple));
    return static_cast<uint32_t>(selectedMultiple * fundamentalFrames);
}

// Lock-free snapshot of the most recent WASAPI render activity. Deadline
// overruns measure processing time against the available frame budget; they
// are diagnostic indicators and are not a direct hardware-underrun counter.
struct AudioPerformanceSnapshot {
    uint64_t callbackCount = 0;
    uint64_t callbackExceptions = 0;
    uint64_t renderDeadlineMisses = 0;
    uint64_t callbackDeadlineMisses = 0;
    uint64_t noFramesAvailableWakeups = 0;
    uint64_t getBufferFailures = 0;
    uint64_t releaseBufferFailures = 0;
    uint32_t lastFramesAvailable = 0;
    uint32_t lastPaddingFrames = 0;
    float lastBudgetMs = 0.0f;
    float lastRenderMs = 0.0f;
    float maxRenderMs = 0.0f;
    float lastCallbackMs = 0.0f;
    float maxCallbackMs = 0.0f;
    float lastRenderLoad = 0.0f;
    float maxRenderLoad = 0.0f;
    float lastCallbackLoad = 0.0f;
    float maxCallbackLoad = 0.0f;
};

using AudioCallback = std::function<void(float*, float*, size_t)>;
using AudioFormatCallback = std::function<void(int sampleRate, int bufferFrames)>;

class WasapiDevice {
public:
    WasapiDevice() = default;
    ~WasapiDevice() { shutdown(); }

    std::vector<AudioDeviceInfo> enumerateDevices();
    bool initialize(const AudioSettings& settings, AudioCallback callback,
                    AudioFormatCallback formatCallback = {});
    void shutdown();

    bool isRunning() const noexcept { return running_.load(std::memory_order_acquire); }
    bool isHardwareActive() const noexcept { return hardwareActive_.load(std::memory_order_acquire); }
    // Offline processing may take over only after a failed/stopped WASAPI
    // render thread has fully exited; hardwareActive_ is cleared earlier.
    bool canProcessOffline() const noexcept {
        return !isHardwareActive() &&
               audioThreadExited_.load(std::memory_order_acquire);
    }
    float getCpuLoad() const noexcept { return cpuLoad_.load(std::memory_order_relaxed); }
    AudioPerformanceSnapshot getPerformanceSnapshot() const noexcept {
        AudioPerformanceSnapshot snapshot;
        snapshot.callbackCount = callbackCount_.load(std::memory_order_relaxed);
        snapshot.callbackExceptions =
            callbackExceptions_.load(std::memory_order_relaxed);
        snapshot.renderDeadlineMisses =
            renderDeadlineMisses_.load(std::memory_order_relaxed);
        snapshot.callbackDeadlineMisses =
            callbackDeadlineMisses_.load(std::memory_order_relaxed);
        snapshot.noFramesAvailableWakeups =
            noFramesAvailableWakeups_.load(std::memory_order_relaxed);
        snapshot.getBufferFailures =
            getBufferFailures_.load(std::memory_order_relaxed);
        snapshot.releaseBufferFailures =
            releaseBufferFailures_.load(std::memory_order_relaxed);
        snapshot.lastFramesAvailable =
            lastFramesAvailable_.load(std::memory_order_relaxed);
        snapshot.lastPaddingFrames =
            lastPaddingFrames_.load(std::memory_order_relaxed);
        snapshot.lastBudgetMs = lastBudgetMs_.load(std::memory_order_relaxed);
        snapshot.lastRenderMs = lastRenderMs_.load(std::memory_order_relaxed);
        snapshot.maxRenderMs = maxRenderMs_.load(std::memory_order_relaxed);
        snapshot.lastCallbackMs = lastCallbackMs_.load(std::memory_order_relaxed);
        snapshot.maxCallbackMs = maxCallbackMs_.load(std::memory_order_relaxed);
        snapshot.lastRenderLoad = lastRenderLoad_.load(std::memory_order_relaxed);
        snapshot.maxRenderLoad = maxRenderLoad_.load(std::memory_order_relaxed);
        snapshot.lastCallbackLoad =
            lastCallbackLoad_.load(std::memory_order_relaxed);
        snapshot.maxCallbackLoad = maxCallbackLoad_.load(std::memory_order_relaxed);
        return snapshot;
    }
    int getActualSampleRate() const noexcept { return actualSampleRate_; }
    int getActualBufferSize() const noexcept { return actualBufferSize_; }

    void processOffline(float* left, float* right, size_t numFrames) {
        if (callback_ && canProcessOffline())
            callback_(left, right, numFrames);
    }

private:
    void resetPerformanceStats_() noexcept;
    static void updateMaximum_(std::atomic<float>& target, float value) noexcept;

#ifdef _WIN32
    bool startAudioStream(const AudioSettings& settings);
    void audioThreadFunc();
    static DWORD WINAPI audioThreadProc(LPVOID param);

    IMMDeviceEnumerator* enumerator_ = nullptr;
    IMMDevice* device_ = nullptr;
    IAudioClient* client_ = nullptr;
    IAudioRenderClient* renderClient_ = nullptr;
    HANDLE audioThreadHandle_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    HANDLE bufferEvent_ = nullptr;
    bool comInitialized_ = false;
    UINT32 bufferFrameCount_ = 0;
    WAVEFORMATEX* mixFormat_ = nullptr;
    std::vector<float> scratchLeft_;
    std::vector<float> scratchRight_;
#endif

    AudioCallback callback_;
    std::atomic<bool> running_{false};
    std::atomic<bool> hardwareActive_{false};
    // False from CreateThread until audioThreadFunc's final cleanup has run.
    std::atomic<bool> audioThreadExited_{true};
    std::atomic<float> cpuLoad_{0.0f};
    std::atomic<uint64_t> callbackCount_{0};
    std::atomic<uint64_t> callbackExceptions_{0};
    std::atomic<uint64_t> renderDeadlineMisses_{0};
    std::atomic<uint64_t> callbackDeadlineMisses_{0};
    std::atomic<uint64_t> noFramesAvailableWakeups_{0};
    std::atomic<uint64_t> getBufferFailures_{0};
    std::atomic<uint64_t> releaseBufferFailures_{0};
    std::atomic<uint32_t> lastFramesAvailable_{0};
    std::atomic<uint32_t> lastPaddingFrames_{0};
    std::atomic<float> lastBudgetMs_{0.0f};
    std::atomic<float> lastRenderMs_{0.0f};
    std::atomic<float> maxRenderMs_{0.0f};
    std::atomic<float> lastCallbackMs_{0.0f};
    std::atomic<float> maxCallbackMs_{0.0f};
    std::atomic<float> lastRenderLoad_{0.0f};
    std::atomic<float> maxRenderLoad_{0.0f};
    std::atomic<float> lastCallbackLoad_{0.0f};
    std::atomic<float> maxCallbackLoad_{0.0f};
    int actualSampleRate_ = 48000;
    int actualBufferSize_ = 256;
    AudioSettings settings_;
};

} // namespace sfs
