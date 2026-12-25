#pragma once

#include "Core/Types.hpp"
#include <string>
#include <vector>
#include <functional>
#include <atomic>
#include <mutex>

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
    std::vector<int> supportedSampleRates;
    std::vector<int> supportedBufferSizes;
};

struct AudioSettings {
    std::string deviceId;
    int sampleRate = 48000;
    int bufferSize = 256;
    int numChannels = 2;
    bool exclusiveMode = false;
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
    int getActualSampleRate() const noexcept { return actualSampleRate_; }
    int getActualBufferSize() const noexcept { return actualBufferSize_; }

    void processOffline(float* left, float* right, size_t numFrames) {
        if (callback_ && canProcessOffline())
            callback_(left, right, numFrames);
    }

private:
#ifdef _WIN32
    bool startSharedMode(const AudioSettings& settings);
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
    int actualSampleRate_ = 48000;
    int actualBufferSize_ = 256;
    AudioSettings settings_;
};

} // namespace sfs
