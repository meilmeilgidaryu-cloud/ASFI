#define DR_FLAC_IMPLEMENTATION
#include "dr_flac.h"

#include "MeasurementEngine/WavLoader.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace sfs {

WavData loadFlacAudio(const std::string& path) {
    WavData audio;
    drflac* rawDecoder = nullptr;

#ifdef _WIN32
    // dr_flac provides a wide-character Windows entry point; use it so UTF-8
    // paths from the measurement UI work for non-ASCII library directories.
    const std::wstring widePath = std::filesystem::u8path(path).wstring();
    rawDecoder = drflac_open_file_w(widePath.c_str(), nullptr);
#else
    rawDecoder = drflac_open_file(path.c_str(), nullptr);
#endif

    if (!rawDecoder) {
        audio.error = "Cannot open or decode FLAC file: " + path;
        return audio;
    }

    const auto closeDecoder = [](drflac* decoder) noexcept {
        if (decoder) drflac_close(decoder);
    };
    std::unique_ptr<drflac, decltype(closeDecoder)> decoder(
        rawDecoder, closeDecoder);

    const uint32_t sampleRate = decoder->sampleRate;
    const uint32_t channels = decoder->channels;
    const drflac_uint64 totalFrames = decoder->totalPCMFrameCount;
    if (sampleRate < 8000 || sampleRate > 384000 ||
        channels == 0 || channels > 32 || totalFrames == 0 ||
        totalFrames > static_cast<drflac_uint64>(
            std::numeric_limits<size_t>::max())) {
        audio.error = "Invalid FLAC stream metadata";
        return audio;
    }

    const size_t frames = static_cast<size_t>(totalFrames);
    if (frames > audio.samples.max_size()) {
        audio.error = "FLAC stream is too large";
        return audio;
    }

    try {
        audio.samples.resize(frames);
        if (channels >= 2) {
            audio.leftSamples.resize(frames);
            audio.rightSamples.resize(frames);
        }
        constexpr size_t kFramesPerRead = 4096;
        const size_t bufferFrames = std::min(frames, kFramesPerRead);
        if (bufferFrames > std::numeric_limits<size_t>::max() / channels) {
            audio.samples.clear();
            audio.error = "FLAC channel buffer size overflow";
            return audio;
        }
        std::vector<float> interleaved(bufferFrames * channels);

        size_t frameOffset = 0;
        while (frameOffset < frames) {
            const size_t framesThisRead =
                std::min(bufferFrames, frames - frameOffset);
            const drflac_uint64 framesRead = drflac_read_pcm_frames_f32(
                decoder.get(), static_cast<drflac_uint64>(framesThisRead),
                interleaved.data());
            if (framesRead != static_cast<drflac_uint64>(framesThisRead)) {
                audio.samples.clear();
                audio.numFrames = 0;
                audio.error = "Truncated or corrupt FLAC sample stream";
                return audio;
            }

            for (size_t frame = 0; frame < framesThisRead; ++frame) {
                double sum = 0.0;
                for (size_t channel = 0; channel < channels; ++channel) {
                    float sample = interleaved[frame * channels + channel];
                    if (!std::isfinite(sample))
                        sample = 0.0f;
                    if (channels >= 2 && channel == 0)
                        audio.leftSamples[frameOffset + frame] = sample;
                    else if (channels >= 2 && channel == 1)
                        audio.rightSamples[frameOffset + frame] = sample;
                    sum += sample;
                }
                const float mono = static_cast<float>(
                    sum / static_cast<double>(channels));
                audio.samples[frameOffset + frame] =
                    std::isfinite(mono) ? mono : 0.0f;
            }
            frameOffset += framesThisRead;
        }
    } catch (const std::bad_alloc&) {
        audio.samples.clear();
        audio.numFrames = 0;
        audio.error = "Not enough memory to decode FLAC file";
        return audio;
    }

    audio.sampleRate = static_cast<int>(sampleRate);
    audio.numChannels = static_cast<int>(channels);
    audio.bitsPerSample = decoder->bitsPerSample;
    audio.numFrames = frames;
    audio.valid = true;
    return audio;
}

} // namespace sfs
