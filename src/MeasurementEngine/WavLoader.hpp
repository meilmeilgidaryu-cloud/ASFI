#pragma once

#include "Core/Types.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace sfs {

struct WavData {
    std::vector<float> samples; // Mono fold-down used by spectral analysis.
    std::vector<float> leftSamples;
    std::vector<float> rightSamples;
    bool hasStereoChannels = false;
    int sampleRate = 44100;
    int numChannels = 1;
    int bitsPerSample = 16;
    size_t numFrames = 0;
    bool valid = false;
    std::string error;

    // Populate stereo metadata only when the decoder preserved front L/R.
    void applyStereoFeatures(KeyProfile& key) const noexcept {
        if (!hasStereoChannels || leftSamples.size() != samples.size() ||
            rightSamples.size() != samples.size() || samples.empty())
            return;
        double leftEnergy = 0.0, rightEnergy = 0.0;
        double midEnergy = 0.0, sideEnergy = 0.0;
        for (size_t i = 0; i < samples.size(); ++i) {
            const double left = leftSamples[i];
            const double right = rightSamples[i];
            const double mid = 0.5 * (left + right);
            const double side = 0.5 * (right - left);
            leftEnergy += left * left;
            rightEnergy += right * right;
            midEnergy += mid * mid;
            sideEnergy += side * side;
        }
        const double totalEnergy = leftEnergy + rightEnergy;
        if (!std::isfinite(totalEnergy) || totalEnergy < 1.0e-12)
            return;
        key.stereoPosition = static_cast<float>(
            std::clamp((rightEnergy - leftEnergy) / totalEnergy, -1.0, 1.0));
        const double stereoEnergy = midEnergy + sideEnergy;
        key.stereoWidth = stereoEnergy > 1.0e-12
            ? static_cast<float>(std::clamp(
                std::sqrt(sideEnergy / stereoEnergy), 0.0, 1.0))
            : 0.0f;
        key.hasStereoMeasurement = true;
    }
};

WavData loadFlacAudio(const std::string& path);
bool initializeMediaFoundation() noexcept;
void shutdownMediaFoundation() noexcept;
WavData loadMediaFoundationAudio(const std::string& path);

class WavLoader {
public:
    static WavData load(const std::string& path) {
        WavData wav;
        std::ifstream input(std::filesystem::u8path(path), std::ios::binary);
        if (!input) {
            wav.error = "Cannot open file: " + path;
            return wav;
        }

        input.seekg(0, std::ios::end);
        const std::streamoff fileLength = input.tellg();
        input.seekg(0, std::ios::beg);
        if (fileLength < 12) {
            wav.error = "Truncated RIFF header";
            return wav;
        }

        char riff[4]{};
        char wave[4]{};
        uint32_t riffSize = 0;
        input.read(riff, sizeof(riff));
        if (!input) {
            wav.error = "Truncated container signature";
            return wav;
        }
        if (std::memcmp(riff, "FORM", 4) == 0)
            return loadAiff(path);
        if (std::memcmp(riff, "fLaC", 4) == 0)
            return loadFlacAudio(path);

        const bool bigEndian = std::memcmp(riff, "RIFX", 4) == 0;
        const bool rf64 = std::memcmp(riff, "RF64", 4) == 0;
        if (std::memcmp(riff, "RIFF", 4) != 0 && !bigEndian && !rf64)
            return loadMediaFoundationAudio(path);
        if (bigEndian) {
            if (!readBEU32(input, riffSize)) {
                wav.error = "Truncated RIFX size";
                return wav;
            }
        } else if (!readU32(input, riffSize)) {
            wav.error = "Truncated RIFF size";
            return wav;
        }
        input.read(wave, sizeof(wave));
        if (!input || std::memcmp(wave, "WAVE", 4) != 0) {
            wav.error = "Not a WAVE file";
            return wav;
        }

        uint64_t rf64DataSize = 0;
        std::vector<std::pair<std::array<char, 4>, uint64_t>> rf64ChunkSizes;
        uint64_t riffEndUnsigned = uint64_t{8} + riffSize;
        if (rf64) {
            // RF64 requires ds64 immediately after the WAVE signature. Its
            // 64-bit sizes replace the 0xFFFFFFFF placeholders in RIFF.
            char ds64Id[4]{};
            uint32_t ds64Size = 0;
            input.read(ds64Id, sizeof(ds64Id));
            if (!input || !readU32(input, ds64Size) ||
                std::memcmp(ds64Id, "ds64", 4) != 0 || ds64Size < 28) {
                wav.error = "RF64 is missing a valid ds64 chunk";
                return wav;
            }
            // Keep the payload start separately: the parser consumes the
            // fixed header and table before seeking to the chunk's padded end.
            const std::streamoff ds64ChunkDataStart = input.tellg();
            if (ds64ChunkDataStart < 0) {
                wav.error = "Invalid RF64 ds64 chunk position";
                return wav;
            }
            std::array<uint8_t, 28> ds64{};
            input.read(reinterpret_cast<char*>(ds64.data()),
                       static_cast<std::streamsize>(ds64.size()));
            if (!input) {
                wav.error = "Truncated RF64 ds64 chunk";
                return wav;
            }
            const uint64_t rf64RiffSize = readU64(ds64.data());
            rf64DataSize = readU64(ds64.data() + 8);
            const uint32_t tableLength = readU32(ds64.data() + 24);
            if (tableLength > (ds64Size - 28u) / 12u ||
                rf64RiffSize > std::numeric_limits<uint64_t>::max() - 8u) {
                wav.error = "Invalid RF64 ds64 size table";
                return wav;
            }
            rf64ChunkSizes.reserve(tableLength);
            for (uint32_t entryIndex = 0; entryIndex < tableLength;
                 ++entryIndex) {
                std::array<uint8_t, 12> entry{};
                input.read(reinterpret_cast<char*>(entry.data()),
                           static_cast<std::streamsize>(entry.size()));
                if (!input) {
                    wav.error = "Truncated RF64 ds64 size table";
                    return wav;
                }
                std::array<char, 4> chunkId{};
                std::memcpy(chunkId.data(), entry.data(), chunkId.size());
                rf64ChunkSizes.emplace_back(chunkId, readU64(entry.data() + 4));
            }
            riffEndUnsigned = uint64_t{8} + rf64RiffSize;
            const uint64_t ds64Advance =
                uint64_t{ds64Size} + (ds64Size & 1u);
            if (ds64Advance > static_cast<uint64_t>(
                    std::numeric_limits<std::streamoff>::max()) ||
                static_cast<uint64_t>(ds64ChunkDataStart) + ds64Advance >
                    static_cast<uint64_t>(fileLength)) {
                wav.error = "RF64 ds64 chunk exceeds file bounds";
                return wav;
            }
            input.seekg(ds64ChunkDataStart +
                        static_cast<std::streamoff>(ds64Advance),
                        std::ios::beg);
            if (!input) {
                wav.error = "Unable to seek past RF64 ds64 chunk";
                return wav;
            }
        } else if (riffSize == 0xFFFFFFFFu) {
            wav.error = "RF64 size marker found in a non-RF64 WAVE file";
            return wav;
        }

        if (riffEndUnsigned < 12 ||
            riffEndUnsigned > static_cast<uint64_t>(fileLength) ||
            riffEndUnsigned > static_cast<uint64_t>(
                std::numeric_limits<std::streamoff>::max())) {
            wav.error = "RIFF size exceeds file bounds";
            return wav;
        }
        const std::streamoff riffEnd =
            static_cast<std::streamoff>(riffEndUnsigned);

        const auto read16 = [bigEndian](const uint8_t* bytes) noexcept {
            return bigEndian ? readBEU16(bytes) : readU16(bytes);
        };
        const auto read32 = [bigEndian](const uint8_t* bytes) noexcept {
            return bigEndian ? readBEU32(bytes) : readU32(bytes);
        };

        uint16_t formatTag = 0;
        uint16_t channels = 0;
        uint16_t containerBits = 0;
        uint16_t validBits = 0;
        uint16_t blockAlign = 0;
        uint32_t sampleRate = 0;
        uint32_t channelMask = 0;
        uint64_t dataSize = 0;
        std::streamoff dataPosition = -1;
        bool haveFormat = false;

        while (input) {
            const std::streamoff chunkHeaderPosition = input.tellg();
            if (chunkHeaderPosition < 0 ||
                riffEnd - chunkHeaderPosition < 8)
                break;

            char chunkId[4]{};
            uint32_t chunkSize = 0;
            input.read(chunkId, sizeof(chunkId));
            if (!input ||
                (bigEndian ? !readBEU32(input, chunkSize)
                           : !readU32(input, chunkSize))) {
                wav.error = "Truncated chunk header";
                return wav;
            }

            uint64_t chunkSize64 = chunkSize;
            if (rf64 && chunkSize == 0xFFFFFFFFu &&
                std::memcmp(chunkId, "data", 4) == 0) {
                chunkSize64 = rf64DataSize;
            } else if (rf64 && chunkSize == 0xFFFFFFFFu) {
                std::array<char, 4> wantedId{};
                std::memcpy(wantedId.data(), chunkId, wantedId.size());
                const auto sizeEntry = std::find_if(
                    rf64ChunkSizes.begin(), rf64ChunkSizes.end(),
                    [&](const auto& entry) { return entry.first == wantedId; });
                if (sizeEntry == rf64ChunkSizes.end()) {
                    wav.error = "RF64 chunk size is missing from ds64 table";
                    return wav;
                }
                chunkSize64 = sizeEntry->second;
                rf64ChunkSizes.erase(sizeEntry);
            }

            const std::streamoff chunkDataPosition = input.tellg();
            if (chunkDataPosition < 0 ||
                chunkSize64 > static_cast<uint64_t>(riffEnd - chunkDataPosition)) {
                wav.error = "Chunk exceeds RIFF bounds";
                return wav;
            }

            if (std::memcmp(chunkId, "fmt ", 4) == 0) {
                if (chunkSize64 < 16) {
                    wav.error = "Invalid fmt chunk";
                    return wav;
                }

                std::array<uint8_t, 16> baseFormat{};
                input.read(reinterpret_cast<char*>(baseFormat.data()),
                           static_cast<std::streamsize>(baseFormat.size()));
                if (!input) {
                    wav.error = "Truncated fmt chunk";
                    return wav;
                }

                formatTag = read16(baseFormat.data());
                channels = read16(baseFormat.data() + 2);
                sampleRate = read32(baseFormat.data() + 4);
                blockAlign = read16(baseFormat.data() + 12);
                containerBits = read16(baseFormat.data() + 14);
                validBits = containerBits;

                if (formatTag == 0xFFFE) { // WAVE_FORMAT_EXTENSIBLE
                    if (chunkSize64 < 40 || bigEndian) {
                        wav.error = "Truncated WAVE_FORMAT_EXTENSIBLE fmt chunk";
                        return wav;
                    }

                    std::array<uint8_t, 24> extension{};
                    input.read(reinterpret_cast<char*>(extension.data()),
                               static_cast<std::streamsize>(extension.size()));
                    if (!input) {
                        wav.error = "Truncated WAVE_FORMAT_EXTENSIBLE data";
                        return wav;
                    }

                    const uint16_t extensionSize = read16(extension.data());
                    const uint16_t advertisedValidBits =
                        read16(extension.data() + 2);
                    channelMask = read32(extension.data() + 4);
                    validBits = advertisedValidBits == 0
                        ? containerBits : advertisedValidBits;
                    static constexpr uint8_t guidTail[12] = {
                        0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
                        0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71
                    };
                    if (extensionSize < 22 ||
                        std::memcmp(extension.data() + 12, guidTail,
                                    sizeof(guidTail)) != 0) {
                        wav.error = "Unsupported WAVE_FORMAT_EXTENSIBLE subtype";
                        return wav;
                    }

                    const uint32_t subFormat = read32(extension.data() + 8);
                    if (subFormat != 1 && subFormat != 3) {
                        wav.error = "Unsupported WAVE_FORMAT_EXTENSIBLE encoding";
                        return wav;
                    }
                    formatTag = static_cast<uint16_t>(subFormat);
                }

                haveFormat = true;
            } else if (std::memcmp(chunkId, "data", 4) == 0 &&
                       dataPosition < 0) {
                dataSize = chunkSize64;
                dataPosition = chunkDataPosition;
            }

            // RIFF chunks are word-aligned. Skip the pad byte after odd sizes.
            const uint64_t advance = chunkSize64 + (chunkSize64 & 1u);
            const std::streamoff afterChunk = input.tellg();
            if (afterChunk < 0) {
                wav.error = "Invalid chunk position";
                return wav;
            }
            const std::streamoff consumed =
                afterChunk - chunkDataPosition;
            if (consumed < 0 ||
                static_cast<uint64_t>(consumed) > advance) {
                wav.error = "Invalid chunk length";
                return wav;
            }
            const uint64_t remaining = advance -
                static_cast<uint64_t>(consumed);
            if (remaining > static_cast<uint64_t>(
                    std::numeric_limits<std::streamoff>::max()) ||
                static_cast<uint64_t>(afterChunk) + remaining >
                    static_cast<uint64_t>(riffEnd)) {
                wav.error = "Chunk padding exceeds RIFF bounds";
                return wav;
            }
            input.seekg(afterChunk + static_cast<std::streamoff>(remaining),
                        std::ios::beg);
            if (!input) {
                wav.error = "Unable to seek to next RIFF chunk";
                return wav;
            }
        }

        if (!haveFormat || dataPosition < 0 || dataSize == 0) {
            wav.error = "Missing fmt or data chunk";
            return wav;
        }
        if (channels == 0 || channels > 32 ||
            sampleRate < 8000 || sampleRate > 384000) {
            wav.error = "Invalid channel count or sample rate";
            return wav;
        }
        if (validBits == 0 || validBits > containerBits ||
            (containerBits % 8) != 0) {
            wav.error = "Invalid sample bit depth";
            return wav;
        }

        const bool pcm = formatTag == 1;
        const bool ieeeFloat = formatTag == 3;
        if (!pcm && !ieeeFloat)
            return loadMediaFoundationAudio(path);
        if ((pcm && containerBits != 8 && containerBits != 16 &&
             containerBits != 24 && containerBits != 32) ||
            (ieeeFloat && containerBits != 32 && containerBits != 64)) {
            return loadMediaFoundationAudio(path);
        }
        if (ieeeFloat && validBits != containerBits) {
            wav.error = "IEEE float valid bits must match container bits";
            return wav;
        }

        const size_t bytesPerSample = containerBits / 8;
        const size_t expectedBlockAlign =
            static_cast<size_t>(channels) * bytesPerSample;
        if (blockAlign != expectedBlockAlign || blockAlign == 0 ||
            dataSize % blockAlign != 0) {
            wav.error = "Inconsistent WAV block alignment or data size";
            return wav;
        }

        const size_t frames =
            static_cast<size_t>(dataSize / blockAlign);
        if (frames == 0 || frames > wav.samples.max_size()) {
            wav.error = "WAV data is empty or too large";
            return wav;
        }

        wav.sampleRate = static_cast<int>(sampleRate);
        wav.numChannels = static_cast<int>(channels);
        wav.bitsPerSample = static_cast<int>(containerBits);
        wav.numFrames = frames;

        wav.samples.resize(frames);
        bool hasFrontLeftRight = channels >= 2;
        if (channelMask != 0) {
            hasFrontLeftRight =
                (channelMask & (uint32_t{1} << 0)) != 0 &&
                (channelMask & (uint32_t{1} << 1)) != 0;
        }
        if (hasFrontLeftRight) {
            wav.leftSamples.resize(frames);
            wav.rightSamples.resize(frames);
            wav.hasStereoChannels = true;
        }
        input.clear();
        input.seekg(dataPosition, std::ios::beg);
        if (!input) {
            wav.samples.clear();
            wav.error = "Unable to seek to WAV sample data";
            return wav;
        }

        constexpr size_t kFramesPerRead = 4096;
        const size_t bufferFrames = std::min(frames, kFramesPerRead);
        std::vector<uint8_t> raw(bufferFrames * blockAlign);
        const double integerScale =
            static_cast<double>(uint64_t{1} << (validBits - 1));

        size_t frameOffset = 0;
        while (frameOffset < frames) {
            const size_t framesThisRead =
                std::min(bufferFrames, frames - frameOffset);
            const size_t bytesThisRead = framesThisRead * blockAlign;
            input.read(reinterpret_cast<char*>(raw.data()),
                       static_cast<std::streamsize>(bytesThisRead));
            if (input.gcount() != static_cast<std::streamsize>(bytesThisRead)) {
                wav.samples.clear();
                wav.numFrames = 0;
                wav.error = "Truncated WAV sample data";
                return wav;
            }

            for (size_t frame = 0; frame < framesThisRead; ++frame) {
                const uint8_t* frameData =
                    raw.data() + frame * static_cast<size_t>(blockAlign);
                double sum = 0.0;
                double weightSum = 0.0;
                double leftSample = 0.0;
                double rightSample = 0.0;

                for (size_t channel = 0; channel < channels; ++channel) {
                    const uint8_t* sampleData =
                        frameData + channel * bytesPerSample;
                    double sample = 0.0;

                    if (ieeeFloat && containerBits == 32) {
                        const uint32_t rawBits = read32(sampleData);
                        float value = 0.0f;
                        std::memcpy(&value, &rawBits, sizeof(value));
                        sample = std::isfinite(value) ? value : 0.0;
                    } else if (ieeeFloat && containerBits == 64) {
                        const uint64_t rawBits = bigEndian
                            ? readBEU64(sampleData) : readU64(sampleData);
                        double value = 0.0;
                        std::memcpy(&value, &rawBits, sizeof(value));
                        sample = std::isfinite(value) ? value : 0.0;
                    } else if (pcm && containerBits == 8) {
                        uint32_t value = sampleData[0];
                        value >>= (containerBits - validBits);
                        const int32_t midpoint =
                            static_cast<int32_t>(uint32_t{1} << (validBits - 1));
                        sample = static_cast<double>(
                            static_cast<int32_t>(value) - midpoint) /
                            integerScale;
                    } else {
                        int64_t signedValue = 0;
                        if (containerBits == 16) {
                            const uint16_t rawValue = read16(sampleData);
                            int16_t value = 0;
                            std::memcpy(&value, &rawValue, sizeof(value));
                            signedValue = value;
                        } else if (containerBits == 24) {
                            int32_t value = bigEndian
                                ? ((static_cast<int32_t>(sampleData[0]) << 16) |
                                   (static_cast<int32_t>(sampleData[1]) << 8) |
                                   static_cast<int32_t>(sampleData[2]))
                                : (static_cast<int32_t>(sampleData[0]) |
                                   (static_cast<int32_t>(sampleData[1]) << 8) |
                                   (static_cast<int32_t>(sampleData[2]) << 16));
                            if ((value & 0x800000) != 0)
                                value |= static_cast<int32_t>(0xFF000000u);
                            signedValue = value;
                        } else { // PCM32
                            const uint32_t rawValue = read32(sampleData);
                            int32_t value = 0;
                            std::memcpy(&value, &rawValue, sizeof(value));
                            signedValue = value;
                        }

                        const int shift = containerBits - validBits;
                        if (shift > 0)
                            signedValue >>= shift;
                        sample = static_cast<double>(signedValue) /
                                 integerScale;
                    }

                    int speakerBit = -1;
                    if (channelMask == 0) {
                        if (channel == 0) leftSample = sample;
                        else if (channel == 1) rightSample = sample;
                    } else {
                        unsigned int ordinal = 0;
                        for (int bit = 0; bit < 32; ++bit) {
                            if ((channelMask & (uint32_t{1} << bit)) != 0) {
                                if (ordinal == channel) {
                                    speakerBit = bit;
                                    break;
                                }
                                ++ordinal;
                            }
                        }
                        if (speakerBit == 0) leftSample = sample;
                        else if (speakerBit == 1) rightSample = sample;
                    }

                    double channelWeight = 1.0;
                    if (channelMask != 0) {
                        // WAVE extensible channel order follows the ascending
                        // speaker-mask bits. Ignore LFE during tonal analysis
                        // and attenuate center/surround channels before a
                        // normalized mono fold-down.
                        switch (speakerBit) {
                            case 3: channelWeight = 0.0; break; // LFE
                            case 2: case 4: case 5: case 6: case 7:
                            case 8: case 9: case 10:
                                channelWeight = 0.7071067811865476; break;
                            case -1: channelWeight = 1.0; break;
                            default: channelWeight = 1.0; break;
                        }
                    }
                    sum += sample * channelWeight;
                    weightSum += channelWeight;
                }

                const double mono = weightSum > 1.0e-12
                    ? sum / weightSum
                    : sum / static_cast<double>(channels);
                const float output = static_cast<float>(mono);
                wav.samples[frameOffset + frame] =
                    std::isfinite(output) ? output : 0.0f;
                if (wav.hasStereoChannels) {
                    const float left = static_cast<float>(leftSample);
                    const float right = static_cast<float>(rightSample);
                    wav.leftSamples[frameOffset + frame] =
                        std::isfinite(left) ? left : 0.0f;
                    wav.rightSamples[frameOffset + frame] =
                        std::isfinite(right) ? right : 0.0f;
                }
            }

            frameOffset += framesThisRead;
        }

        wav.valid = true;
        return wav;
    }

    static std::vector<std::string> findAudioFiles(
        const std::string& directory) {
        std::vector<std::string> files;
        std::error_code error;
        const auto root = std::filesystem::u8path(directory);
        std::filesystem::recursive_directory_iterator it(
            root, std::filesystem::directory_options::skip_permission_denied,
            error);
        const std::filesystem::recursive_directory_iterator end;

        while (!error && it != end) {
            std::error_code entryError;
            if (it->is_regular_file(entryError) && !entryError) {
                auto extension8 = it->path().extension().u8string();
                std::string extension(
                    reinterpret_cast<const char*>(extension8.data()),
                    extension8.size());
                std::transform(extension.begin(), extension.end(),
                               extension.begin(), [](unsigned char ch) {
                                   return static_cast<char>(std::tolower(ch));
                               });
                if (extension == ".wav" || extension == ".wave" ||
                    extension == ".rf64" || extension == ".aiff" ||
                    extension == ".aif" || extension == ".aifc" ||
                    extension == ".flac" || extension == ".mp3" ||
                    extension == ".m4a" || extension == ".aac" ||
                    extension == ".wma" || extension == ".mp4") {
                    const auto path8 = it->path().u8string();
                    files.emplace_back(
                        reinterpret_cast<const char*>(path8.data()),
                        path8.size());
                }
            }

            it.increment(error);
            if (error)
                error.clear();
        }

        std::sort(files.begin(), files.end());
        return files;
    }

    // Backwards-compatible name for callers that previously scanned WAV-only
    // libraries. The loader now returns all supported uncompressed audio files.
    static std::vector<std::string> findWavFiles(
        const std::string& directory) {
        return findAudioFiles(directory);
    }

private:
    static WavData loadAiff(const std::string& path) {
        WavData audio;
        std::ifstream input(std::filesystem::u8path(path), std::ios::binary);
        if (!input) {
            audio.error = "Cannot open AIFF file: " + path;
            return audio;
        }

        input.seekg(0, std::ios::end);
        const std::streamoff fileLength = input.tellg();
        input.seekg(0, std::ios::beg);
        if (fileLength < 12) {
            audio.error = "Truncated FORM header";
            return audio;
        }

        char form[4]{};
        char type[4]{};
        uint32_t formSize = 0;
        input.read(form, 4);
        if (!input || std::memcmp(form, "FORM", 4) != 0 ||
            !readBEU32(input, formSize)) {
            audio.error = "Invalid AIFF FORM header";
            return audio;
        }
        input.read(type, 4);
        if (!input || (std::memcmp(type, "AIFF", 4) != 0 &&
                       std::memcmp(type, "AIFC", 4) != 0)) {
            audio.error = "Unsupported FORM type (expected AIFF/AIFC)";
            return audio;
        }
        const bool aifc = std::memcmp(type, "AIFC", 4) == 0;
        const uint64_t formEndUnsigned = uint64_t{8} + formSize;
        if (formEndUnsigned < 12 ||
            formEndUnsigned > static_cast<uint64_t>(fileLength)) {
            audio.error = "FORM size exceeds file bounds";
            return audio;
        }
        const std::streamoff formEnd =
            static_cast<std::streamoff>(formEndUnsigned);

        uint16_t channels = 0;
        uint32_t frames = 0;
        uint16_t sampleBits = 0;
        uint32_t compression = 0x4E4F4E45u; // "NONE": big-endian PCM.
        bool haveComm = false;
        bool haveSsnd = false;
        std::streamoff samplePosition = -1;
        uint32_t sampleDataBytes = 0;

        while (input) {
            const std::streamoff chunkHeaderPosition = input.tellg();
            if (chunkHeaderPosition < 0 || formEnd - chunkHeaderPosition < 8)
                break;

            char chunkId[4]{};
            uint32_t chunkSize = 0;
            input.read(chunkId, 4);
            if (!input || !readBEU32(input, chunkSize)) {
                audio.error = "Truncated AIFF chunk header";
                return audio;
            }
            const std::streamoff chunkDataPosition = input.tellg();
            if (chunkDataPosition < 0 ||
                static_cast<uint64_t>(chunkSize) >
                    static_cast<uint64_t>(formEnd - chunkDataPosition)) {
                audio.error = "AIFF chunk exceeds FORM bounds";
                return audio;
            }

            if (std::memcmp(chunkId, "COMM", 4) == 0) {
                if (chunkSize < (aifc ? 22u : 18u)) {
                    audio.error = "Invalid AIFF COMM chunk";
                    return audio;
                }
                std::array<uint8_t, 18> comm{};
                input.read(reinterpret_cast<char*>(comm.data()),
                           static_cast<std::streamsize>(comm.size()));
                if (!input) {
                    audio.error = "Truncated AIFF COMM chunk";
                    return audio;
                }
                channels = readBEU16(comm.data());
                frames = readBEU32(comm.data() + 2);
                sampleBits = readBEU16(comm.data() + 6);
                const double rate = extended80ToDouble(comm.data() + 8);
                if (!std::isfinite(rate) || rate < 8000.0 ||
                    rate > 384000.0 || std::floor(rate) != rate) {
                    audio.error = "Invalid AIFF sample rate";
                    return audio;
                }
                audio.sampleRate = static_cast<int>(rate);

                if (aifc) {
                    std::array<uint8_t, 4> compressionCode{};
                    input.read(reinterpret_cast<char*>(compressionCode.data()), 4);
                    if (!input) {
                        audio.error = "Truncated AIFC compression code";
                        return audio;
                    }
                    compression = readBEU32(compressionCode.data());
                }
                haveComm = true;
            } else if (std::memcmp(chunkId, "SSND", 4) == 0) {
                if (chunkSize < 8) {
                    audio.error = "Invalid AIFF SSND chunk";
                    return audio;
                }
                std::array<uint8_t, 8> soundHeader{};
                input.read(reinterpret_cast<char*>(soundHeader.data()), 8);
                if (!input) {
                    audio.error = "Truncated AIFF SSND header";
                    return audio;
                }
                const uint32_t offset = readBEU32(soundHeader.data());
                if (offset > chunkSize - 8) {
                    audio.error = "Invalid AIFF sound-data offset";
                    return audio;
                }
                samplePosition = chunkDataPosition + 8 +
                                 static_cast<std::streamoff>(offset);
                sampleDataBytes = chunkSize - 8 - offset;
                haveSsnd = true;
            }

            const uint64_t advance =
                uint64_t{chunkSize} + (chunkSize & 1u);
            const std::streamoff afterChunk = input.tellg();
            if (afterChunk < 0) {
                audio.error = "Invalid AIFF chunk position";
                return audio;
            }
            const std::streamoff nextChunk =
                chunkDataPosition + static_cast<std::streamoff>(advance);
            if (nextChunk < afterChunk || nextChunk > formEnd) {
                audio.error = "AIFF chunk padding exceeds FORM bounds";
                return audio;
            }
            input.seekg(nextChunk, std::ios::beg);
            if (!input) {
                audio.error = "Unable to seek to next AIFF chunk";
                return audio;
            }
        }

        if (!haveComm || !haveSsnd || channels == 0 || channels > 32 ||
            frames == 0 || sampleBits == 0 || (sampleBits % 8) != 0) {
            audio.error = "Missing or invalid AIFF COMM/SSND metadata";
            return audio;
        }

        const bool littleEndianPcm = compression == 0x736F7774u; // "sowt"
        const bool bigEndianPcm = !aifc || compression == 0x4E4F4E45u ||
                                  compression == 0x74776F73u; // NONE/twos
        const bool float32 = compression == 0x666C3332u ||
                             compression == 0x464C3332u; // fl32/FL32
        const bool float64 = compression == 0x666C3634u ||
                             compression == 0x464C3634u; // fl64/FL64
        const bool pcm = bigEndianPcm || littleEndianPcm;
        if (!pcm && !float32 && !float64) {
            audio.error = "Unsupported AIFC compression type";
            return audio;
        }
        if ((pcm && sampleBits != 8 && sampleBits != 16 &&
             sampleBits != 24 && sampleBits != 32) ||
            (float32 && sampleBits != 32) ||
            (float64 && sampleBits != 64)) {
            audio.error = "Unsupported AIFF sample bit depth";
            return audio;
        }

        const size_t bytesPerSample = sampleBits / 8;
        const size_t blockAlign =
            static_cast<size_t>(channels) * bytesPerSample;
        if (blockAlign == 0 ||
            static_cast<uint64_t>(frames) >
                std::numeric_limits<size_t>::max() / blockAlign ||
            static_cast<size_t>(frames) * blockAlign > sampleDataBytes) {
            audio.error = "AIFF sound data is shorter than the declared frame count";
            return audio;
        }

        audio.numChannels = channels;
        audio.bitsPerSample = sampleBits;
        audio.numFrames = frames;
        audio.samples.resize(frames);
        if (channels >= 2) {
            audio.leftSamples.resize(frames);
            audio.rightSamples.resize(frames);
            audio.hasStereoChannels = true;
        }
        input.clear();
        input.seekg(samplePosition, std::ios::beg);
        if (!input) {
            audio.samples.clear();
            audio.error = "Unable to seek to AIFF sample data";
            return audio;
        }

        constexpr size_t kFramesPerRead = 4096;
        const size_t bufferFrames = std::min<size_t>(frames, kFramesPerRead);
        std::vector<uint8_t> raw(bufferFrames * blockAlign);
        const double integerScale =
            std::ldexp(1.0, static_cast<int>(sampleBits) - 1);
        size_t frameOffset = 0;
        while (frameOffset < frames) {
            const size_t framesThisRead =
                std::min(bufferFrames, static_cast<size_t>(frames) - frameOffset);
            const size_t bytesThisRead = framesThisRead * blockAlign;
            input.read(reinterpret_cast<char*>(raw.data()),
                       static_cast<std::streamsize>(bytesThisRead));
            if (input.gcount() != static_cast<std::streamsize>(bytesThisRead)) {
                audio.samples.clear();
                audio.numFrames = 0;
                audio.error = "Truncated AIFF sample data";
                return audio;
            }

            for (size_t frame = 0; frame < framesThisRead; ++frame) {
                const uint8_t* frameData = raw.data() + frame * blockAlign;
                double sum = 0.0;
                double leftSample = 0.0;
                double rightSample = 0.0;
                for (size_t channel = 0; channel < channels; ++channel) {
                    const uint8_t* source = frameData + channel * bytesPerSample;
                    double sample = 0.0;
                    if (float32 || float64) {
                        uint64_t rawBits = 0;
                        for (size_t byte = 0; byte < bytesPerSample; ++byte) {
                            const size_t sourceByte = littleEndianPcm
                                ? byte : bytesPerSample - 1 - byte;
                            rawBits |= static_cast<uint64_t>(source[sourceByte])
                                       << (byte * 8);
                        }
                        if (float32) {
                            const uint32_t bits = static_cast<uint32_t>(rawBits);
                            float value = 0.0f;
                            std::memcpy(&value, &bits, sizeof(value));
                            sample = std::isfinite(value) ? value : 0.0;
                        } else {
                            double value = 0.0;
                            std::memcpy(&value, &rawBits, sizeof(value));
                            sample = std::isfinite(value) ? value : 0.0;
                        }
                    } else if (sampleBits == 8) {
                        const int8_t value = static_cast<int8_t>(source[0]);
                        sample = static_cast<double>(value) / integerScale;
                    } else {
                        uint64_t rawBits = 0;
                        for (size_t byte = 0; byte < bytesPerSample; ++byte) {
                            const size_t sourceByte = littleEndianPcm
                                ? byte : bytesPerSample - 1 - byte;
                            rawBits |= static_cast<uint64_t>(source[sourceByte])
                                       << (byte * 8);
                        }
                        int64_t signedValue = 0;
                        if (sampleBits == 16) {
                            const uint16_t value = static_cast<uint16_t>(rawBits);
                            int16_t signed16 = 0;
                            std::memcpy(&signed16, &value, sizeof(signed16));
                            signedValue = signed16;
                        } else if (sampleBits == 24) {
                            uint32_t value = static_cast<uint32_t>(rawBits);
                            if ((value & 0x800000u) != 0)
                                value |= 0xFF000000u;
                            int32_t signed24 = 0;
                            std::memcpy(&signed24, &value, sizeof(signed24));
                            signedValue = signed24;
                        } else {
                            const uint32_t value = static_cast<uint32_t>(rawBits);
                            int32_t signed32 = 0;
                            std::memcpy(&signed32, &value, sizeof(signed32));
                            signedValue = signed32;
                        }
                        sample = static_cast<double>(signedValue) / integerScale;
                    }
                    if (channel == 0) leftSample = sample;
                    else if (channel == 1) rightSample = sample;
                    sum += sample;
                }
                const float mono = static_cast<float>(
                    sum / static_cast<double>(channels));
                audio.samples[frameOffset + frame] =
                    std::isfinite(mono) ? mono : 0.0f;
                if (audio.hasStereoChannels) {
                    const float left = static_cast<float>(leftSample);
                    const float right = static_cast<float>(rightSample);
                    audio.leftSamples[frameOffset + frame] =
                        std::isfinite(left) ? left : 0.0f;
                    audio.rightSamples[frameOffset + frame] =
                        std::isfinite(right) ? right : 0.0f;
                }
            }
            frameOffset += framesThisRead;
        }

        audio.valid = true;
        return audio;
    }

    static bool readBEU32(std::istream& input, uint32_t& value) {
        std::array<uint8_t, 4> bytes{};
        input.read(reinterpret_cast<char*>(bytes.data()), 4);
        if (!input) return false;
        value = readBEU32(bytes.data());
        return true;
    }

    static uint16_t readBEU16(const uint8_t* bytes) noexcept {
        return static_cast<uint16_t>(
            (static_cast<uint16_t>(bytes[0]) << 8) | bytes[1]);
    }

    static uint32_t readBEU32(const uint8_t* bytes) noexcept {
        return (static_cast<uint32_t>(bytes[0]) << 24) |
               (static_cast<uint32_t>(bytes[1]) << 16) |
               (static_cast<uint32_t>(bytes[2]) << 8) |
               static_cast<uint32_t>(bytes[3]);
    }

    static double extended80ToDouble(const uint8_t* bytes) noexcept {
        const uint16_t signExponent = readBEU16(bytes);
        const bool negative = (signExponent & 0x8000u) != 0;
        const uint16_t exponent = signExponent & 0x7FFFu;
        uint64_t mantissa = 0;
        for (size_t byte = 0; byte < 8; ++byte)
            mantissa = (mantissa << 8) | bytes[2 + byte];
        if (exponent == 0 && mantissa == 0)
            return 0.0;
        if (exponent == 0x7FFFu)
            return std::numeric_limits<double>::quiet_NaN();
        const double value = std::ldexp(
            static_cast<double>(mantissa),
            static_cast<int>(exponent) - 16383 - 63);
        return negative ? -value : value;
    }

    static bool readU32(std::istream& input, uint32_t& value) {
        std::array<uint8_t, 4> bytes{};
        input.read(reinterpret_cast<char*>(bytes.data()), 4);
        if (!input)
            return false;
        value = readU32(bytes.data());
        return true;
    }

    static uint16_t readU16(const uint8_t* bytes) noexcept {
        return static_cast<uint16_t>(bytes[0]) |
               static_cast<uint16_t>(static_cast<uint16_t>(bytes[1]) << 8);
    }

    static uint32_t readU32(const uint8_t* bytes) noexcept {
        return static_cast<uint32_t>(bytes[0]) |
               (static_cast<uint32_t>(bytes[1]) << 8) |
               (static_cast<uint32_t>(bytes[2]) << 16) |
               (static_cast<uint32_t>(bytes[3]) << 24);
    }

    static uint64_t readU64(const uint8_t* bytes) noexcept {
        return static_cast<uint64_t>(readU32(bytes)) |
               (static_cast<uint64_t>(readU32(bytes + 4)) << 32);
    }

    static uint64_t readBEU64(const uint8_t* bytes) noexcept {
        return (static_cast<uint64_t>(readBEU32(bytes)) << 32) |
               readBEU32(bytes + 4);
    }
};

} // namespace sfs
