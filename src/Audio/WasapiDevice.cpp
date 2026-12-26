#include "WasapiDevice.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <avrt.h>
#include <ksmedia.h>
#include <propvarutil.h>
#endif

namespace sfs {

void WasapiDevice::resetPerformanceStats_() noexcept {
    callbackCount_.store(0, std::memory_order_relaxed);
    callbackExceptions_.store(0, std::memory_order_relaxed);
    renderDeadlineMisses_.store(0, std::memory_order_relaxed);
    callbackDeadlineMisses_.store(0, std::memory_order_relaxed);
    noFramesAvailableWakeups_.store(0, std::memory_order_relaxed);
    getBufferFailures_.store(0, std::memory_order_relaxed);
    releaseBufferFailures_.store(0, std::memory_order_relaxed);
    lastFramesAvailable_.store(0, std::memory_order_relaxed);
    lastPaddingFrames_.store(0, std::memory_order_relaxed);
    lastBudgetMs_.store(0.0f, std::memory_order_relaxed);
    lastRenderMs_.store(0.0f, std::memory_order_relaxed);
    maxRenderMs_.store(0.0f, std::memory_order_relaxed);
    lastCallbackMs_.store(0.0f, std::memory_order_relaxed);
    maxCallbackMs_.store(0.0f, std::memory_order_relaxed);
    lastRenderLoad_.store(0.0f, std::memory_order_relaxed);
    maxRenderLoad_.store(0.0f, std::memory_order_relaxed);
    lastCallbackLoad_.store(0.0f, std::memory_order_relaxed);
    maxCallbackLoad_.store(0.0f, std::memory_order_relaxed);
    cpuLoad_.store(0.0f, std::memory_order_relaxed);
}

void WasapiDevice::updateMaximum_(std::atomic<float>& target,
                                  float value) noexcept {
    float observed = target.load(std::memory_order_relaxed);
    while (observed < value &&
           !target.compare_exchange_weak(
               observed, value, std::memory_order_relaxed,
               std::memory_order_relaxed)) {
    }
}

#ifdef _WIN32
namespace {

std::wstring utf8ToWide(const std::string& value) {
    if (value.empty()) return {};
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                          value.c_str(), -1, nullptr, 0);
    if (count <= 0) return {};
    std::wstring result(static_cast<size_t>(count), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                            value.c_str(), -1, result.data(), count) <= 0)
        return {};
    if (!result.empty() && result.back() == L'\0') result.pop_back();
    return result;
}

std::string wideToUtf8(const wchar_t* value) {
    if (!value || !*value) return {};
    const int count = WideCharToMultiByte(CP_UTF8, 0, value, -1,
                                          nullptr, 0, nullptr, nullptr);
    if (count <= 0) return {};
    std::string result(static_cast<size_t>(count), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, value, -1,
                            result.data(), count, nullptr, nullptr) <= 0)
        return {};
    if (!result.empty() && result.back() == '\0') result.pop_back();
    return result;
}

bool isExtensibleFormat(const WAVEFORMATEX* format) noexcept {
    return format && format->wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
           format->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
}

bool isSupportedOutputFormat(const WAVEFORMATEX* format) noexcept {
    if (!format || format->nSamplesPerSec == 0 ||
        format->nChannels == 0 || format->nBlockAlign == 0)
        return false;

    const bool extensible = isExtensibleFormat(format);
    const auto* extended = extensible
        ? reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(format) : nullptr;
    const bool floatFormat =
        format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
        (extended && IsEqualGUID(extended->SubFormat,
                                 KSDATAFORMAT_SUBTYPE_IEEE_FLOAT));
    const bool pcmFormat =
        format->wFormatTag == WAVE_FORMAT_PCM ||
        (extended && IsEqualGUID(extended->SubFormat,
                                 KSDATAFORMAT_SUBTYPE_PCM));
    const int bits = static_cast<int>(format->wBitsPerSample);
    const bool supportedFloat = floatFormat && bits == 32;
    const bool supportedPcm =
        pcmFormat && (bits == 16 || bits == 24 || bits == 32);
    const size_t expectedBlockAlign =
        static_cast<size_t>(format->nChannels) * (bits / 8);
    if ((!supportedFloat && !supportedPcm) ||
        expectedBlockAlign != format->nBlockAlign)
        return false;
    if (extended && extended->Samples.wValidBitsPerSample != 0 &&
        extended->Samples.wValidBitsPerSample > bits)
        return false;
    return true;
}

struct AudioThreadExitGuard {
    std::atomic<bool>& exited;
    ~AudioThreadExitGuard() noexcept {
        exited.store(true, std::memory_order_release);
    }
};

} // namespace
#endif

std::vector<AudioDeviceInfo> WasapiDevice::enumerateDevices() {
    std::vector<AudioDeviceInfo> devices;
#ifdef _WIN32
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool shouldUninitialize = SUCCEEDED(comHr);

    IMMDeviceEnumerator* enumerator = nullptr;
    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator),
                                  reinterpret_cast<void**>(&enumerator));
    if (FAILED(hr) || !enumerator) {
        if (shouldUninitialize) CoUninitialize();
        return devices;
    }

    IMMDeviceCollection* collection = nullptr;
    hr = enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection);
    if (SUCCEEDED(hr) && collection) {
        UINT count = 0;
        if (SUCCEEDED(collection->GetCount(&count))) {
            for (UINT i = 0; i < count; ++i) {
                IMMDevice* device = nullptr;
                if (FAILED(collection->Item(i, &device)) || !device)
                    continue;

                LPWSTR id = nullptr;
                if (FAILED(device->GetId(&id))) id = nullptr;

                std::string name = "Unknown Device";
                IPropertyStore* properties = nullptr;
                if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &properties)) &&
                    properties) {
                    PROPVARIANT value;
                    PropVariantInit(&value);
                    if (SUCCEEDED(properties->GetValue(PKEY_Device_FriendlyName,
                                                       &value)) &&
                        value.vt == VT_LPWSTR) {
                        const std::string converted = wideToUtf8(value.pwszVal);
                        if (!converted.empty()) name = converted;
                    }
                    PropVariantClear(&value);
                    properties->Release();
                }

                AudioDeviceInfo info;
                if (id) {
                    info.id = wideToUtf8(id);
                    CoTaskMemFree(id);
                }
                info.name = std::move(name);
                info.maxChannels = 2;
                info.supportedBufferSizes = {
                    64, 128, 256, 512, 1024, 2048, 4096, 6912
                };

                // Probe the endpoint itself instead of advertising a global
                // list of rates. The stream initializer requires an exact
                // format match in both Shared and Exclusive modes, so mirror
                // that exact S_OK check here before presenting a menu choice.
                IAudioClient* formatProbe = nullptr;
                WAVEFORMATEX* endpointFormat = nullptr;
                if (SUCCEEDED(device->Activate(
                        __uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                        reinterpret_cast<void**>(&formatProbe))) &&
                    formatProbe &&
                    SUCCEEDED(formatProbe->GetMixFormat(&endpointFormat)) &&
                    isSupportedOutputFormat(endpointFormat) &&
                    endpointFormat->cbSize <= 1024) {
                    const size_t formatBytes =
                        sizeof(WAVEFORMATEX) + endpointFormat->cbSize;
                    std::vector<BYTE> candidateStorage(formatBytes);
                    std::memcpy(candidateStorage.data(), endpointFormat,
                                formatBytes);
                    auto* candidateFormat =
                        reinterpret_cast<WAVEFORMATEX*>(candidateStorage.data());

                    std::vector<int> candidateRates{
                        32000, 44100, 48000, 88200, 96000, 176400, 192000
                    };
                    const int mixRate =
                        static_cast<int>(endpointFormat->nSamplesPerSec);
                    if (mixRate >= 8000 && mixRate <= 384000 &&
                        std::find(candidateRates.begin(), candidateRates.end(),
                                  mixRate) == candidateRates.end())
                        candidateRates.push_back(mixRate);
                    for (const int rate : candidateRates) {
                        candidateFormat->nSamplesPerSec =
                            static_cast<DWORD>(rate);
                        const uint64_t bytesPerSecond =
                            static_cast<uint64_t>(rate) *
                            endpointFormat->nBlockAlign;
                        if (bytesPerSecond >
                            std::numeric_limits<DWORD>::max())
                            continue;
                        candidateFormat->nAvgBytesPerSec =
                            static_cast<DWORD>(bytesPerSecond);

                        WAVEFORMATEX* closestSharedFormat = nullptr;
                        const HRESULT sharedResult =
                            formatProbe->IsFormatSupported(
                                AUDCLNT_SHAREMODE_SHARED,
                                candidateFormat, &closestSharedFormat);
                        if (closestSharedFormat)
                            CoTaskMemFree(closestSharedFormat);
                        if (sharedResult == S_OK)
                            info.supportedSharedSampleRates.push_back(rate);

                        const HRESULT exclusiveResult =
                            formatProbe->IsFormatSupported(
                                AUDCLNT_SHAREMODE_EXCLUSIVE,
                                candidateFormat, nullptr);
                        if (exclusiveResult == S_OK)
                            info.supportedExclusiveSampleRates.push_back(rate);
                    }

                    // GetMixFormat is, by definition, a valid shared-mode
                    // client format. Preserve unusual endpoint-native rates
                    // that are not in the standard candidate list above.
                    if (mixRate >= 8000 && mixRate <= 384000 &&
                        std::find(info.supportedSharedSampleRates.begin(),
                                  info.supportedSharedSampleRates.end(),
                                  mixRate) ==
                            info.supportedSharedSampleRates.end()) {
                        info.supportedSharedSampleRates.push_back(mixRate);
                    }
                }
                if (endpointFormat)
                    CoTaskMemFree(endpointFormat);
                if (formatProbe)
                    formatProbe->Release();

                info.supportedSampleRates = info.supportedSharedSampleRates;
                for (const int rate : info.supportedExclusiveSampleRates) {
                    if (std::find(info.supportedSampleRates.begin(),
                                  info.supportedSampleRates.end(), rate) ==
                        info.supportedSampleRates.end())
                        info.supportedSampleRates.push_back(rate);
                }
                std::sort(info.supportedSharedSampleRates.begin(),
                          info.supportedSharedSampleRates.end());
                std::sort(info.supportedExclusiveSampleRates.begin(),
                          info.supportedExclusiveSampleRates.end());
                std::sort(info.supportedSampleRates.begin(),
                          info.supportedSampleRates.end());

                devices.push_back(std::move(info));
                device->Release();
            }
        }
        collection->Release();
    }

    IMMDevice* defaultDevice = nullptr;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole,
                                                       &defaultDevice)) &&
        defaultDevice) {
        LPWSTR id = nullptr;
        if (SUCCEEDED(defaultDevice->GetId(&id)) && id) {
            const std::string defaultId = wideToUtf8(id);
            for (auto& device : devices)
                if (device.id == defaultId) device.isDefault = true;
            CoTaskMemFree(id);
        }
        defaultDevice->Release();
    }

    enumerator->Release();
    if (shouldUninitialize) CoUninitialize();
#else
    AudioDeviceInfo dummy;
    dummy.id = "default";
    dummy.name = "Offline Render";
    dummy.isDefault = true;
    dummy.supportedSampleRates = {48000};
    dummy.supportedSharedSampleRates = {48000};
    dummy.supportedBufferSizes = {256};
    devices.push_back(std::move(dummy));
#endif
    return devices;
}

bool WasapiDevice::initialize(const AudioSettings& settings,
                              AudioCallback callback,
                              AudioFormatCallback formatCallback) {
    shutdown();

    if (!callback || settings.sampleRate < 8000 ||
        settings.sampleRate > 384000 || settings.bufferSize < 16 ||
        settings.bufferSize > 65536)
        return false;

    settings_ = settings;
    callback_ = callback;
    actualSampleRate_ = settings.sampleRate;
    actualBufferSize_ = settings.bufferSize;
    resetPerformanceStats_();

#ifdef _WIN32
    // The render loop is event driven. Create both handles before initializing
    // IAudioClient because EVENTCALLBACK requires SetEventHandle before Start.
    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bufferEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    if (stopEvent_ && bufferEvent_ && startAudioStream(settings)) {
        bool scratchReady = false;
        try {
            const size_t capacity = std::max<size_t>(bufferFrameCount_, 256);
            // Allocate before the endpoint starts so the render thread never
            // allocates memory while servicing the device event.
            scratchLeft_.assign(capacity, 0.0f);
            scratchRight_.assign(capacity, 0.0f);
            scratchReady = true;
        } catch (...) {
            scratchLeft_.clear();
            scratchRight_.clear();
        }

        if (scratchReady) {
            running_.store(true, std::memory_order_release);
            if (formatCallback)
                formatCallback(actualSampleRate_, actualBufferSize_);

            // Start the endpoint only after both the DSP graph and all render
            // storage have been prepared using the endpoint's actual format.
            if (SUCCEEDED(client_->Start())) {
                hardwareActive_.store(true, std::memory_order_release);
                audioThreadExited_.store(false, std::memory_order_release);
                audioThreadHandle_ = CreateThread(nullptr, 0, audioThreadProc,
                                                  this, 0, nullptr);
                if (audioThreadHandle_)
                    return true;
                audioThreadExited_.store(true, std::memory_order_release);
            }
        }

        shutdown();
    } else {
        // Clean up partial COM/WASAPI initialization before enabling the
        // portable offline callback path.
        shutdown();
    }

    settings_ = settings;
    callback_ = std::move(callback);
    actualSampleRate_ = settings.sampleRate;
    actualBufferSize_ = settings.bufferSize;
    hardwareActive_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    if (formatCallback)
        formatCallback(actualSampleRate_, actualBufferSize_);
    std::cerr << "[Wasapi] Output device unavailable; offline rendering enabled.\n";
    return true;
#else
    running_.store(true, std::memory_order_release);
    if (formatCallback)
        formatCallback(actualSampleRate_, actualBufferSize_);
    return true;
#endif
}

void WasapiDevice::shutdown() {
    running_.store(false, std::memory_order_release);
    hardwareActive_.store(false, std::memory_order_release);
#ifdef _WIN32
    if (stopEvent_)
        SetEvent(stopEvent_);

    if (audioThreadHandle_) {
        WaitForSingleObject(audioThreadHandle_, INFINITE);
        CloseHandle(audioThreadHandle_);
        audioThreadHandle_ = nullptr;
    }
    // A missing handle means no render thread is alive; otherwise the wait
    // above joins it before offline callbacks are allowed to take over.
    audioThreadExited_.store(true, std::memory_order_release);

    if (client_)
        client_->Stop();
    if (renderClient_) {
        renderClient_->Release();
        renderClient_ = nullptr;
    }
    if (client_) {
        client_->Release();
        client_ = nullptr;
    }
    if (mixFormat_) {
        CoTaskMemFree(mixFormat_);
        mixFormat_ = nullptr;
    }
    if (device_) {
        device_->Release();
        device_ = nullptr;
    }
    if (enumerator_) {
        enumerator_->Release();
        enumerator_ = nullptr;
    }
    if (bufferEvent_) {
        CloseHandle(bufferEvent_);
        bufferEvent_ = nullptr;
    }
    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    if (comInitialized_) {
        CoUninitialize();
        comInitialized_ = false;
    }
    scratchLeft_.clear();
    scratchRight_.clear();
#endif
    callback_ = nullptr;
    cpuLoad_.store(0.0f, std::memory_order_relaxed);
}

#ifdef _WIN32
bool WasapiDevice::startAudioStream(const AudioSettings& settings) {
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (SUCCEEDED(comHr))
        comInitialized_ = true;
    else if (comHr != RPC_E_CHANGED_MODE)
        return false;

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator),
                                  reinterpret_cast<void**>(&enumerator_));
    if (FAILED(hr) || !enumerator_)
        return false;

    if (!settings.deviceId.empty() && settings.deviceId != "default") {
        const std::wstring deviceId = utf8ToWide(settings.deviceId);
        if (deviceId.empty())
            return false;
        hr = enumerator_->GetDevice(deviceId.c_str(), &device_);
    } else {
        hr = enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &device_);
    }
    if (FAILED(hr) || !device_)
        return false;

    hr = device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                           reinterpret_cast<void**>(&client_));
    if (FAILED(hr) || !client_)
        return false;

    hr = client_->GetMixFormat(&mixFormat_);
    if (FAILED(hr) || !mixFormat_ || mixFormat_->nSamplesPerSec == 0 ||
        mixFormat_->nChannels == 0 || mixFormat_->nBlockAlign == 0)
        return false;

    const bool extensibleMix = isExtensibleFormat(mixFormat_);
    const auto* extendedMix = extensibleMix
        ? reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mixFormat_) : nullptr;
    const bool mixFloat =
        mixFormat_->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
        (extendedMix && IsEqualGUID(extendedMix->SubFormat,
                                    KSDATAFORMAT_SUBTYPE_IEEE_FLOAT));
    const bool mixPcm =
        mixFormat_->wFormatTag == WAVE_FORMAT_PCM ||
        (extendedMix && IsEqualGUID(extendedMix->SubFormat,
                                    KSDATAFORMAT_SUBTYPE_PCM));
    const int mixBits = static_cast<int>(mixFormat_->wBitsPerSample);
    const bool supportedFloat = mixFloat && mixBits == 32;
    const bool supportedPcm = mixPcm &&
        (mixBits == 16 || mixBits == 24 || mixBits == 32);
    const size_t expectedBlockAlign =
        static_cast<size_t>(mixFormat_->nChannels) * (mixBits / 8);
    if ((!supportedFloat && !supportedPcm) ||
        expectedBlockAlign != mixFormat_->nBlockAlign)
        return false;
    if (extendedMix && extendedMix->Samples.wValidBitsPerSample != 0 &&
        extendedMix->Samples.wValidBitsPerSample > mixBits)
        return false;

    // Preserve the endpoint's channel/sample representation while requesting
    // the selected rate. Windows must confirm this exact format before start.
    mixFormat_->nSamplesPerSec = static_cast<DWORD>(settings.sampleRate);
    mixFormat_->nAvgBytesPerSec =
        mixFormat_->nSamplesPerSec * mixFormat_->nBlockAlign;

    WAVEFORMATEX* closestMatch = nullptr;
    const AUDCLNT_SHAREMODE shareMode = settings.exclusiveMode
        ? AUDCLNT_SHAREMODE_EXCLUSIVE : AUDCLNT_SHAREMODE_SHARED;
    hr = client_->IsFormatSupported(
        shareMode, mixFormat_,
        settings.exclusiveMode ? nullptr : &closestMatch);
    if (closestMatch)
        CoTaskMemFree(closestMatch);
    if (hr != S_OK)
        return false;

    if (settings.exclusiveMode) {
        // Exclusive mode allows the application to request the endpoint period
        // directly. Some devices require the period to be frame-aligned; retry
        // once with the aligned frame count reported by IAudioClient.
        const auto durationForFrames = [&](uint32_t frames) -> REFERENCE_TIME {
            const uint64_t numerator =
                static_cast<uint64_t>(frames) * 10000000ULL +
                static_cast<uint64_t>(settings.sampleRate / 2);
            return static_cast<REFERENCE_TIME>(
                numerator / static_cast<uint64_t>(settings.sampleRate));
        };
        REFERENCE_TIME requestedDuration =
            durationForFrames(static_cast<uint32_t>(settings.bufferSize));
        hr = client_->Initialize(
            AUDCLNT_SHAREMODE_EXCLUSIVE,
            AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
            requestedDuration, requestedDuration, mixFormat_, nullptr);
        if (hr == AUDCLNT_E_BUFFER_SIZE_NOT_ALIGNED) {
            UINT32 alignedFrames = 0;
            if (SUCCEEDED(client_->GetBufferSize(&alignedFrames)) &&
                alignedFrames > 0) {
                requestedDuration = durationForFrames(alignedFrames);
                hr = client_->Initialize(
                    AUDCLNT_SHAREMODE_EXCLUSIVE,
                    AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                    requestedDuration, requestedDuration, mixFormat_, nullptr);
            }
        }
    } else {
        // On Windows 10+, IAudioClient3 can honour a requested shared-mode
        // period. Older endpoints fall back to the Windows engine period; the
        // actual frame count is always returned to the UI for transparency.
        bool initializedWithClient3 = false;
        IAudioClient3* client3 = nullptr;
        if (SUCCEEDED(client_->QueryInterface(
                __uuidof(IAudioClient3),
                reinterpret_cast<void**>(&client3))) && client3) {
            UINT32 defaultPeriod = 0;
            UINT32 fundamentalPeriod = 0;
            UINT32 minimumPeriod = 0;
            UINT32 maximumPeriod = 0;
            hr = client3->GetSharedModeEnginePeriod(
                mixFormat_, &defaultPeriod, &fundamentalPeriod,
                &minimumPeriod, &maximumPeriod);
            if (SUCCEEDED(hr)) {
                const uint32_t requestedPeriod =
                    resolveWasapiSharedPeriodFrames(
                        static_cast<uint32_t>(settings.bufferSize),
                        fundamentalPeriod, minimumPeriod, maximumPeriod);
                if (requestedPeriod != 0) {
                    hr = client3->InitializeSharedAudioStream(
                        AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                        requestedPeriod, mixFormat_, nullptr);
                    initializedWithClient3 = SUCCEEDED(hr);
                }
            }
            client3->Release();
        }

        if (!initializedWithClient3) {
            hr = client_->Initialize(
                AUDCLNT_SHAREMODE_SHARED,
                AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                0, 0, mixFormat_, nullptr);
        }
    }
    if (FAILED(hr))
        return false;

    hr = client_->SetEventHandle(bufferEvent_);
    if (FAILED(hr))
        return false;

    hr = client_->GetBufferSize(&bufferFrameCount_);
    if (FAILED(hr) || bufferFrameCount_ == 0)
        return false;

    actualSampleRate_ = static_cast<int>(mixFormat_->nSamplesPerSec);
    actualBufferSize_ = static_cast<int>(bufferFrameCount_);

    hr = client_->GetService(__uuidof(IAudioRenderClient),
                             reinterpret_cast<void**>(&renderClient_));
    if (FAILED(hr) || !renderClient_)
        return false;

    // The caller prepares the DSP using the active endpoint's actual format
    // before starting the client and its render thread.
    return true;
}

DWORD WINAPI WasapiDevice::audioThreadProc(LPVOID param) {
    auto* self = static_cast<WasapiDevice*>(param);
    self->audioThreadFunc();
    return 0;
}

void WasapiDevice::audioThreadFunc() {
    AudioThreadExitGuard exitGuard{audioThreadExited_};
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool shouldUninitialize = SUCCEEDED(comHr);
    if (FAILED(comHr) && comHr != RPC_E_CHANGED_MODE) {
        hardwareActive_.store(false, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        if (stopEvent_) SetEvent(stopEvent_);
        return;
    }

    // Register with MMCSS so the audio callback receives bounded,
    // multimedia-aware scheduling without assigning the process a global
    // TIME_CRITICAL thread priority.
    DWORD mmcssTaskIndex = 0;
    HANDLE mmcssHandle =
        AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcssTaskIndex);
    if (mmcssHandle) {
        AvSetMmThreadPriority(mmcssHandle, AVRT_PRIORITY_HIGH);
    } else {
        // Older or restricted Windows environments may not expose MMCSS.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    }

    float* const left = scratchLeft_.data();
    float* const right = scratchRight_.data();
    const size_t capacity = std::min(scratchLeft_.size(), scratchRight_.size());
    if (!left || !right || capacity == 0) {
        hardwareActive_.store(false, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        if (stopEvent_) SetEvent(stopEvent_);
        if (mmcssHandle) AvRevertMmThreadCharacteristics(mmcssHandle);
        if (shouldUninitialize) CoUninitialize();
        return;
    }
    HANDLE events[2] = {stopEvent_, bufferEvent_};
    const auto markDeviceUnavailable = [this]() noexcept {
        hardwareActive_.store(false, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        if (stopEvent_)
            SetEvent(stopEvent_);
    };

    while (running_.load(std::memory_order_acquire)) {
        const DWORD waitResult = WaitForMultipleObjects(2, events, FALSE, INFINITE);
        if (waitResult == WAIT_OBJECT_0 ||
            !running_.load(std::memory_order_acquire))
            break;
        if (waitResult != WAIT_OBJECT_0 + 1) {
            markDeviceUnavailable();
            break;
        }

        // Measure work after the event wake, separately from the synthesizer
        // callback. This includes WASAPI service calls and output conversion.
        const auto eventBegin = std::chrono::steady_clock::now();

        if (!client_ || !renderClient_ || !mixFormat_) {
            markDeviceUnavailable();
            break;
        }

        UINT32 padding = 0;
        HRESULT hr = client_->GetCurrentPadding(&padding);
        if (FAILED(hr) || padding > bufferFrameCount_) {
            // Device invalidation/service shutdown must switch the app into
            // offline mode instead of silently spinning forever.
            markDeviceUnavailable();
            break;
        }

        const UINT32 framesAvailable = bufferFrameCount_ - padding;
        if (framesAvailable == 0) {
            noFramesAvailableWakeups_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (framesAvailable > capacity) {
            noFramesAvailableWakeups_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        BYTE* data = nullptr;
        hr = renderClient_->GetBuffer(framesAvailable, &data);
        if (FAILED(hr) || !data) {
            getBufferFailures_.fetch_add(1, std::memory_order_relaxed);
            markDeviceUnavailable();
            break;
        }

        const auto begin = std::chrono::steady_clock::now();
        std::fill_n(left, framesAvailable, 0.0f);
        std::fill_n(right, framesAvailable, 0.0f);
        try {
            if (callback_)
                callback_(left, right, framesAvailable);
        } catch (...) {
            // Never unwind through the Win32 audio thread. Preserve the
            // failure count so a silent block can be distinguished from
            // a hardware buffer/endpoint failure in AudioDiagnostics.csv.
            callbackExceptions_.fetch_add(1, std::memory_order_relaxed);
            std::fill_n(left, framesAvailable, 0.0f);
            std::fill_n(right, framesAvailable, 0.0f);
        }
        const auto end = std::chrono::steady_clock::now();

        const float blockMs =
            std::chrono::duration<float, std::milli>(end - begin).count();
        const float budgetMs = actualSampleRate_ > 0
            ? 1000.0f * static_cast<float>(framesAvailable) /
              static_cast<float>(actualSampleRate_)
            : 0.0f;
        const float renderLoad = budgetMs > 0.0f
            ? clamp(blockMs / budgetMs, 0.0f, 2.0f) : 0.0f;
        cpuLoad_.store(renderLoad, std::memory_order_relaxed);
        lastFramesAvailable_.store(framesAvailable, std::memory_order_relaxed);
        lastPaddingFrames_.store(padding, std::memory_order_relaxed);
        lastBudgetMs_.store(budgetMs, std::memory_order_relaxed);
        lastRenderMs_.store(blockMs, std::memory_order_relaxed);
        lastRenderLoad_.store(renderLoad, std::memory_order_relaxed);
        updateMaximum_(maxRenderMs_, blockMs);
        updateMaximum_(maxRenderLoad_, renderLoad);
        if (budgetMs > 0.0f && blockMs > budgetMs)
            renderDeadlineMisses_.fetch_add(1, std::memory_order_relaxed);

        const WAVEFORMATEX* format = mixFormat_;
        const int channels = static_cast<int>(format->nChannels);
        const int containerBits = static_cast<int>(format->wBitsPerSample);
        const bool extensible = isExtensibleFormat(format);
        const auto* extended = extensible
            ? reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(format) : nullptr;

        const bool floatFormat =
            format->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
            (extended && IsEqualGUID(extended->SubFormat,
                                     KSDATAFORMAT_SUBTYPE_IEEE_FLOAT));
        const bool pcmFormat =
            format->wFormatTag == WAVE_FORMAT_PCM ||
            (extended && IsEqualGUID(extended->SubFormat,
                                     KSDATAFORMAT_SUBTYPE_PCM));

        if (floatFormat && containerBits == 32) {
            auto* output = reinterpret_cast<float*>(data);
            for (UINT32 frame = 0; frame < framesAvailable; ++frame) {
                const float mono = 0.5f * (left[frame] + right[frame]);
                for (int channel = 0; channel < channels; ++channel) {
                    const float sample = channels == 1 ? mono
                        : (channel == 0 ? left[frame]
                           : channel == 1 ? right[frame] : 0.0f);
                    output[static_cast<size_t>(frame) * channels + channel] = sample;
                }
            }
        } else if (pcmFormat &&
                   (containerBits == 16 || containerBits == 24 ||
                    containerBits == 32)) {
            int validBits = containerBits;
            if (extended && extended->Samples.wValidBitsPerSample != 0)
                validBits = std::min<int>(containerBits,
                                           extended->Samples.wValidBitsPerSample);
            const int64_t positiveMaximum =
                (static_cast<int64_t>(1) << (validBits - 1)) - 1;
            const int bytesPerSample = containerBits / 8;

            for (UINT32 frame = 0; frame < framesAvailable; ++frame) {
                const float mono = 0.5f * (left[frame] + right[frame]);
                for (int channel = 0; channel < channels; ++channel) {
                    const float sample = channels == 1 ? mono
                        : (channel == 0 ? left[frame]
                           : channel == 1 ? right[frame] : 0.0f);
                    int64_t quantized = static_cast<int64_t>(
                        std::llround(clamp(sample, -1.0f, 1.0f) *
                                     static_cast<double>(positiveMaximum)));
                    quantized *= (static_cast<int64_t>(1) <<
                                  (containerBits - validBits));

                    BYTE* destination = data +
                        (static_cast<size_t>(frame) * channels + channel) *
                        static_cast<size_t>(bytesPerSample);
                    for (int byte = 0; byte < bytesPerSample; ++byte)
                        destination[byte] = static_cast<BYTE>(
                            (static_cast<uint64_t>(quantized) >> (byte * 8)) & 0xffu);
                }
            }
        } else {
            std::memset(data, 0,
                        static_cast<size_t>(framesAvailable) * format->nBlockAlign);
        }

        hr = renderClient_->ReleaseBuffer(framesAvailable, 0);
        if (FAILED(hr)) {
            releaseBufferFailures_.fetch_add(1, std::memory_order_relaxed);
            markDeviceUnavailable();
            break;
        }

        const auto eventEnd = std::chrono::steady_clock::now();
        const float callbackMs =
            std::chrono::duration<float, std::milli>(
                eventEnd - eventBegin).count();
        const float callbackLoad = budgetMs > 0.0f
            ? clamp(callbackMs / budgetMs, 0.0f, 4.0f) : 0.0f;
        lastCallbackMs_.store(callbackMs, std::memory_order_relaxed);
        lastCallbackLoad_.store(callbackLoad, std::memory_order_relaxed);
        updateMaximum_(maxCallbackMs_, callbackMs);
        updateMaximum_(maxCallbackLoad_, callbackLoad);
        callbackCount_.fetch_add(1, std::memory_order_relaxed);
        if (budgetMs > 0.0f && callbackMs > budgetMs)
            callbackDeadlineMisses_.fetch_add(1, std::memory_order_relaxed);
    }

    if (mmcssHandle)
        AvRevertMmThreadCharacteristics(mmcssHandle);
    if (shouldUninitialize)
        CoUninitialize();
}
#endif

} // namespace sfs
