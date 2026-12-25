#include "MeasurementEngine/WavLoader.hpp"

#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>
#include <string>
#include <vector>
#include <atomic>

namespace sfs {
namespace {

using Microsoft::WRL::ComPtr;

class ComApartment final {
public:
    ComApartment() noexcept : result_(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
    ~ComApartment() {
        if (SUCCEEDED(result_))
            CoUninitialize();
    }

    HRESULT result() const noexcept { return result_; }
    bool usable() const noexcept {
        return SUCCEEDED(result_) || result_ == RPC_E_CHANGED_MODE;
    }

private:
    HRESULT result_;
};

std::mutex gMediaFoundationMutex;
std::atomic<bool> gMediaFoundationStarted{false};
size_t gMediaFoundationUsers = 0;

std::string hresultText(const char* operation, HRESULT result) {
    return std::string(operation) + " failed (HRESULT " +
        std::to_string(static_cast<unsigned long>(result)) + ")";
}

double channelWeightForMask(uint32_t mask, size_t channel,
                           size_t channelCount) noexcept {
    if (mask == 0 ||
        static_cast<size_t>(std::popcount(mask)) != channelCount)
        return 1.0;

    size_t ordinal = 0;
    int speakerBit = -1;
    for (int bit = 0; bit < 32; ++bit) {
        if ((mask & (uint32_t{1} << bit)) != 0) {
            if (ordinal == channel) {
                speakerBit = bit;
                break;
            }
            ++ordinal;
        }
    }

    switch (speakerBit) {
        case 3: return 0.0; // LFE
        case 2: case 4: case 5: case 6: case 7:
        case 8: case 9: case 10:
            return 0.7071067811865476;
        default:
            return 1.0;
    }
}

} // namespace

bool initializeMediaFoundation() noexcept {
    // MF startup/shutdown is owned by the application's main lifecycle, not
    // by measurement worker threads or static destructors.
    const ComApartment apartment;
    if (!apartment.usable())
        return false;
    std::lock_guard<std::mutex> lock(gMediaFoundationMutex);
    if (gMediaFoundationUsers != 0) {
        ++gMediaFoundationUsers;
        return true;
    }
    const HRESULT result = MFStartup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(result))
        return false;
    gMediaFoundationUsers = 1;
    gMediaFoundationStarted.store(true, std::memory_order_release);
    return true;
}

void shutdownMediaFoundation() noexcept {
    const ComApartment apartment;
    if (!apartment.usable())
        return;
    std::lock_guard<std::mutex> lock(gMediaFoundationMutex);
    if (gMediaFoundationUsers == 0)
        return;
    --gMediaFoundationUsers;
    if (gMediaFoundationUsers == 0) {
        gMediaFoundationStarted.store(false, std::memory_order_release);
        (void)MFShutdown();
    }
}

WavData loadMediaFoundationAudio(const std::string& path) {
    WavData audio;
    if (!gMediaFoundationStarted.load(std::memory_order_acquire)) {
        audio.error = "Media Foundation fallback is not initialized by the host application";
        return audio;
    }
    const ComApartment apartment;
    if (!apartment.usable()) {
        audio.error = hresultText("COM initialization", apartment.result());
        return audio;
    }


    try {
        const std::wstring widePath = std::filesystem::u8path(path).wstring();
        ComPtr<IMFAttributes> attributes;
        HRESULT hr = MFCreateAttributes(&attributes, 2);
        if (FAILED(hr)) {
            audio.error = hresultText("MFCreateAttributes", hr);
            return audio;
        }

        hr = attributes->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, FALSE);
        if (FAILED(hr)) {
            audio.error = hresultText("Enable audio format conversion", hr);
            return audio;
        }

        ComPtr<IMFSourceReader> reader;
        hr = MFCreateSourceReaderFromURL(widePath.c_str(), attributes.Get(),
                                         &reader);
        if (FAILED(hr)) {
            audio.error = hresultText("Open audio source", hr);
            return audio;
        }

        hr = reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
        if (FAILED(hr)) {
            audio.error = hresultText("Disable non-audio streams", hr);
            return audio;
        }
        hr = reader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
        if (FAILED(hr)) {
            audio.error = hresultText("Select audio stream", hr);
            return audio;
        }

        ComPtr<IMFMediaType> outputType;
        hr = MFCreateMediaType(&outputType);
        if (FAILED(hr)) {
            audio.error = hresultText("Create decoded audio type", hr);
            return audio;
        }
        hr = outputType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        if (SUCCEEDED(hr))
            hr = outputType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
        if (FAILED(hr)) {
            audio.error = hresultText("Configure float audio output", hr);
            return audio;
        }

        hr = reader->SetCurrentMediaType(
            MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, outputType.Get());
        if (FAILED(hr)) {
            audio.error = hresultText("Negotiate decoded audio format", hr);
            return audio;
        }

        ComPtr<IMFMediaType> currentType;
        hr = reader->GetCurrentMediaType(
            MF_SOURCE_READER_FIRST_AUDIO_STREAM, &currentType);
        if (FAILED(hr)) {
            audio.error = hresultText("Read decoded audio format", hr);
            return audio;
        }

        UINT32 channels = 0;
        UINT32 sampleRate = 0;
        UINT32 bitsPerSample = 0;
        UINT32 channelMask = 0;
        if (FAILED(currentType->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels)) ||
            FAILED(currentType->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND,
                                          &sampleRate)) ||
            FAILED(currentType->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE,
                                          &bitsPerSample))) {
            audio.error = "Decoded audio stream is missing channel/rate metadata";
            return audio;
        }
        (void)currentType->GetUINT32(MF_MT_AUDIO_CHANNEL_MASK, &channelMask);

        if (channels == 0 || channels > 32 ||
            sampleRate < 8000 || sampleRate > 384000 ||
            bitsPerSample != 32) {
            audio.error = "Decoded audio format has unsupported channel count, sample rate, or precision";
            return audio;
        }

        const size_t channelCount = static_cast<size_t>(channels);
        const size_t frameBytes = channelCount * sizeof(float);
        audio.sampleRate = static_cast<int>(sampleRate);
        audio.numChannels = static_cast<int>(channels);
        audio.bitsPerSample = 32;
        if (channels >= 2) {
            // Reserve a common estimate up front; vectors still grow safely
            // when a compressed source exposes a longer-than-advertised stream.
            audio.leftSamples.reserve(1u << 20);
            audio.rightSamples.reserve(1u << 20);
        }

        for (;;) {
            DWORD streamFlags = 0;
            LONGLONG timestamp = 0;
            ComPtr<IMFSample> sample;
            hr = reader->ReadSample(
                MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr,
                &streamFlags, &timestamp, &sample);
            if (FAILED(hr)) {
                audio.samples.clear();
                audio.numFrames = 0;
                audio.error = hresultText("Decode audio sample", hr);
                return audio;
            }
            if ((streamFlags & MF_SOURCE_READERF_ENDOFSTREAM) != 0)
                break;
            if (!sample)
                continue;

            ComPtr<IMFMediaBuffer> buffer;
            hr = sample->ConvertToContiguousBuffer(&buffer);
            if (FAILED(hr)) {
                audio.samples.clear();
                audio.numFrames = 0;
                audio.error = hresultText("Read decoded audio buffer", hr);
                return audio;
            }

            BYTE* bytes = nullptr;
            DWORD maxLength = 0;
            DWORD currentLength = 0;
            hr = buffer->Lock(&bytes, &maxLength, &currentLength);
            if (FAILED(hr)) {
                audio.samples.clear();
                audio.numFrames = 0;
                audio.error = hresultText("Lock decoded audio buffer", hr);
                return audio;
            }

            const bool aligned = currentLength % frameBytes == 0;
            const bool withinBuffer = currentLength <= maxLength;
            const size_t frames = aligned && withinBuffer
                ? static_cast<size_t>(currentLength / frameBytes) : 0;
            if (!aligned || !withinBuffer ||
                frames > audio.samples.max_size() - audio.samples.size()) {
                (void)buffer->Unlock();
                audio.samples.clear();
                audio.numFrames = 0;
                audio.error = "Decoded audio buffer has invalid frame alignment or size";
                return audio;
            }

            try {
                const size_t required = audio.samples.size() + frames;
                if (required > audio.samples.capacity()) {
                    const size_t maximum = audio.samples.max_size();
                    size_t grown = audio.samples.capacity();
                    if (grown == 0)
                        grown = 4096;
                    else if (grown <= maximum / 2)
                        grown *= 2;
                    const size_t targetCapacity = std::max(required, grown);
                    audio.samples.reserve(targetCapacity);
                }
                for (size_t frame = 0; frame < frames; ++frame) {
                    double sum = 0.0;
                    double weightSum = 0.0;
                    std::array<float, 2> firstStereoChannels{};
                    const BYTE* frameData = bytes + frame * frameBytes;
                    for (size_t channel = 0; channel < channelCount; ++channel) {
                        float value = 0.0f;
                        std::memcpy(&value,
                            frameData + channel * sizeof(float), sizeof(float));
                        if (!std::isfinite(value))
                            value = 0.0f;
                        if (channel < 2)
                            firstStereoChannels[channel] = value;
                        const double weight = channelWeightForMask(
                            channelMask, channel, channelCount);
                        sum += static_cast<double>(value) * weight;
                        weightSum += weight;
                    }
                    const double mono = weightSum > 1.0e-12
                        ? sum / weightSum : 0.0;
                    const float output = static_cast<float>(mono);
                    audio.samples.push_back(
                        std::isfinite(output) ? output : 0.0f);
                    if (channelCount >= 2) {
                        audio.leftSamples.push_back(firstStereoChannels[0]);
                        audio.rightSamples.push_back(firstStereoChannels[1]);
                    }
                }
            } catch (...) {
                (void)buffer->Unlock();
                audio.samples.clear();
                audio.numFrames = 0;
                audio.error = "Not enough memory to decode audio stream";
                return audio;
            }

            hr = buffer->Unlock();
            if (FAILED(hr)) {
                audio.samples.clear();
                audio.numFrames = 0;
                audio.error = hresultText("Unlock decoded audio buffer", hr);
                return audio;
            }
        }

        if (audio.samples.empty()) {
            audio.error = "Audio source contains no decodable samples";
            return audio;
        }

        audio.numFrames = audio.samples.size();
        audio.valid = true;
        return audio;
    } catch (const std::bad_alloc&) {
        audio.samples.clear();
        audio.numFrames = 0;
        audio.error = "Not enough memory to decode audio source";
        return audio;
    } catch (const std::filesystem::filesystem_error&) {
        audio.samples.clear();
        audio.numFrames = 0;
        audio.error = "Invalid or inaccessible audio file path";
        return audio;
    } catch (...) {
        audio.samples.clear();
        audio.numFrames = 0;
        audio.error = "Unexpected Media Foundation decoder failure";
        return audio;
    }
}

} // namespace sfs
