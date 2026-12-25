#include "WasapiDevice.hpp"
#include <iostream>
#include <vector>
#include <chrono>
#include <cstring>

namespace sfs {

std::vector<AudioDeviceInfo> WasapiDevice::enumerateDevices() {
    std::vector<AudioDeviceInfo> devices;
#ifdef _WIN32
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool comInit = SUCCEEDED(hr) || hr == S_FALSE;

    IMMDeviceEnumerator* enumerator = nullptr;
    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                          __uuidof(IMMDeviceEnumerator), (void**)&enumerator);
    if (FAILED(hr) || !enumerator) {
        if (comInit) CoUninitialize();
        AudioDeviceInfo dummy;
        dummy.id = "default";
        dummy.name = "Default Output (enumeration failed)";
        dummy.isDefault = true;
        dummy.supportedSampleRates = {44100, 48000, 96000};
        dummy.supportedBufferSizes = {128, 256, 512, 1024};
        devices.push_back(dummy);
        return devices;
    }

    IMMDeviceCollection* collection = nullptr;
    hr = enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection);
    if (SUCCEEDED(hr) && collection) {
        UINT count = 0;
        collection->GetCount(&count);
        for (UINT i = 0; i < count; ++i) {
            IMMDevice* dev = nullptr;
            if (FAILED(collection->Item(i, &dev)) || !dev) continue;

            LPWSTR idStr = nullptr;
            dev->GetId(&idStr);
            IPropertyStore* props = nullptr;
            std::string name = "Unknown Device";
            if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && props) {
                PROPVARIANT var;
                PropVariantInit(&var);
                if (SUCCEEDED(props->GetValue(PKEY_Device_FriendlyName, &var))) {
                    if (var.vt == VT_LPWSTR && var.pwszVal) {
                        char buf[256] = {};
                        WideCharToMultiByte(CP_UTF8, 0, var.pwszVal, -1, buf, sizeof(buf), nullptr, nullptr);
                        name = buf;
                    }
                    PropVariantClear(&var);
                }
                props->Release();
            }

            AudioDeviceInfo info;
            if (idStr) {
                char idBuf[512] = {};
                WideCharToMultiByte(CP_UTF8, 0, idStr, -1, idBuf, sizeof(idBuf), nullptr, nullptr);
                info.id = idBuf;
                CoTaskMemFree(idStr);
            }
            info.name = name;
            info.supportedSampleRates = {44100, 48000, 88200, 96000};
            info.supportedBufferSizes = {64, 128, 256, 512, 1024, 2048};
            devices.push_back(info);
            dev->Release();
        }
        collection->Release();
    }

    IMMDevice* defaultDev = nullptr;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &defaultDev)) && defaultDev) {
        LPWSTR defId = nullptr;
        if (SUCCEEDED(defaultDev->GetId(&defId)) && defId) {
            char idBuf[512] = {};
            WideCharToMultiByte(CP_UTF8, 0, defId, -1, idBuf, sizeof(idBuf), nullptr, nullptr);
            std::string defIdStr = idBuf;
            for (auto& d : devices) if (d.id == defIdStr) d.isDefault = true;
            CoTaskMemFree(defId);
        }
        defaultDev->Release();
    }
    enumerator->Release();
    if (comInit) CoUninitialize();
#else
    AudioDeviceInfo dummy;
    dummy.id = "default";
    dummy.name = "Default Output";
    dummy.isDefault = true;
    dummy.supportedSampleRates = {48000};
    dummy.supportedBufferSizes = {256};
    devices.push_back(dummy);
#endif
    if (devices.empty()) {
        AudioDeviceInfo dummy;
        dummy.id = "default";
        dummy.name = "Fallback Device";
        dummy.isDefault = true;
        dummy.supportedSampleRates = {48000};
        dummy.supportedBufferSizes = {256};
        devices.push_back(dummy);
    }
    return devices;
}

bool WasapiDevice::initialize(const AudioSettings& settings, AudioCallback callback) {
    shutdown();
    settings_ = settings;
    callback_ = std::move(callback);
    actualSampleRate_ = settings.sampleRate;
    actualBufferSize_ = settings.bufferSize;

#ifdef _WIN32
    if (startSharedMode(settings)) {
        running_ = true;
        stopEvent_ = CreateEvent(nullptr, TRUE, FALSE, nullptr);
        audioThreadHandle_ = CreateThread(nullptr, 0, audioThreadProc, this, 0, nullptr);
        if (!audioThreadHandle_) {
            shutdown();
            return false;
        }
        return true;
    }
    // Fall back to offline-only mode
    std::cerr << "[Wasapi] Shared mode start failed – using offline path only\n";
    running_ = true;
    return true;
#else
    running_ = true;
    return true;
#endif
}

void WasapiDevice::shutdown() {
    running_ = false;
#ifdef _WIN32
    if (stopEvent_) SetEvent(stopEvent_);
    if (audioThreadHandle_) {
        WaitForSingleObject(audioThreadHandle_, 3000);
        CloseHandle(audioThreadHandle_);
        audioThreadHandle_ = nullptr;
    }
    if (renderClient_) { renderClient_->Release(); renderClient_ = nullptr; }
    if (client_) {
        client_->Stop();
        client_->Release();
        client_ = nullptr;
    }
    if (mixFormat_) { CoTaskMemFree(mixFormat_); mixFormat_ = nullptr; }
    if (device_) { device_->Release(); device_ = nullptr; }
    if (enumerator_) { enumerator_->Release(); enumerator_ = nullptr; }
    if (stopEvent_) { CloseHandle(stopEvent_); stopEvent_ = nullptr; }
#endif
    callback_ = nullptr;
}

#ifdef _WIN32
bool WasapiDevice::startSharedMode(const AudioSettings& settings) {
    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    // ignore S_FALSE

    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                          __uuidof(IMMDeviceEnumerator), (void**)&enumerator_);
    if (FAILED(hr)) return false;

    if (!settings.deviceId.empty() && settings.deviceId != "default") {
        // Try specific device – simplified: fall back to default
        hr = enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &device_);
    } else {
        hr = enumerator_->GetDefaultAudioEndpoint(eRender, eConsole, &device_);
    }
    if (FAILED(hr) || !device_) return false;

    hr = device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&client_);
    if (FAILED(hr)) return false;

    hr = client_->GetMixFormat(&mixFormat_);
    if (FAILED(hr) || !mixFormat_) return false;

    // Request shared mode with event-driven buffering
    REFERENCE_TIME hnsBuffer = static_cast<REFERENCE_TIME>(
        10000000.0 * settings.bufferSize / settings.sampleRate * 3); // ~3 buffers

    hr = client_->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
        hnsBuffer, 0, mixFormat_, nullptr);
    if (FAILED(hr)) {
        // Retry without event flag
        hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, hnsBuffer, 0, mixFormat_, nullptr);
        if (FAILED(hr)) return false;
    }

    hr = client_->GetBufferSize(&bufferFrameCount_);
    if (FAILED(hr)) return false;

    actualSampleRate_ = static_cast<int>(mixFormat_->nSamplesPerSec);
    actualBufferSize_ = static_cast<int>(bufferFrameCount_);

    hr = client_->GetService(__uuidof(IAudioRenderClient), (void**)&renderClient_);
    if (FAILED(hr)) return false;

    hr = client_->Start();
    if (FAILED(hr)) return false;

    return true;
}

DWORD WINAPI WasapiDevice::audioThreadProc(LPVOID param) {
    auto* self = static_cast<WasapiDevice*>(param);
    self->audioThreadFunc();
    return 0;
}

void WasapiDevice::audioThreadFunc() {
    // Raise thread priority
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

    std::vector<float> left(4096), right(4096);
    auto lastTime = std::chrono::steady_clock::now();

    while (running_.load()) {
        if (stopEvent_ && WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0)
            break;

        if (!client_ || !renderClient_ || !mixFormat_) {
            Sleep(10);
            continue;
        }

        UINT32 padding = 0;
        HRESULT hr = client_->GetCurrentPadding(&padding);
        if (FAILED(hr)) {
            Sleep(5);
            continue;
        }

        UINT32 framesAvailable = bufferFrameCount_ - padding;
        if (framesAvailable < 32) {
            Sleep(1);
            continue;
        }

        framesAvailable = std::min(framesAvailable, 4096u);

        BYTE* data = nullptr;
        hr = renderClient_->GetBuffer(framesAvailable, &data);
        if (FAILED(hr) || !data) {
            Sleep(1);
            continue;
        }

        // Generate audio
        auto t0 = std::chrono::steady_clock::now();
        if (callback_) {
            if (left.size() < framesAvailable) {
                left.resize(framesAvailable);
                right.resize(framesAvailable);
            }
            callback_(left.data(), right.data(), framesAvailable);
        } else {
            std::fill(left.begin(), left.begin() + framesAvailable, 0.0f);
            std::fill(right.begin(), right.begin() + framesAvailable, 0.0f);
        }
        auto t1 = std::chrono::steady_clock::now();
        float blockMs = std::chrono::duration<float, std::milli>(t1 - t0).count();
        float budgetMs = 1000.0f * framesAvailable / actualSampleRate_;
        cpuLoad_ = budgetMs > 0.0f ? clamp(blockMs / budgetMs, 0.0f, 2.0f) : 0.0f;

        // Convert float to device format
        const int channels = mixFormat_->nChannels;
        const int bits = mixFormat_->wBitsPerSample;

        if (bits == 32 && mixFormat_->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
            float* out = reinterpret_cast<float*>(data);
            for (UINT32 i = 0; i < framesAvailable; ++i) {
                out[i * channels + 0] = left[i];
                if (channels > 1) out[i * channels + 1] = right[i];
                for (int c = 2; c < channels; ++c) out[i * channels + c] = 0.0f;
            }
        } else if (bits == 16) {
            int16_t* out = reinterpret_cast<int16_t*>(data);
            for (UINT32 i = 0; i < framesAvailable; ++i) {
                float l = clamp(left[i], -1.0f, 1.0f);
                float r = clamp(right[i], -1.0f, 1.0f);
                out[i * channels + 0] = static_cast<int16_t>(l * 32767.0f);
                if (channels > 1) out[i * channels + 1] = static_cast<int16_t>(r * 32767.0f);
            }
        } else {
            // Fallback silence
            std::memset(data, 0, framesAvailable * mixFormat_->nBlockAlign);
        }

        renderClient_->ReleaseBuffer(framesAvailable, 0);
    }
}
#endif

} // namespace sfs
