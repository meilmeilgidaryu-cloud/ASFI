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
#include <vector>

namespace sfs {

struct WavData {
    std::vector<float> samples; // Mono float samples.
    int sampleRate = 44100;
    int numChannels = 1;
    int bitsPerSample = 16;
    size_t numFrames = 0;
    bool valid = false;
    std::string error;
};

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
        if (!input || std::memcmp(riff, "RIFF", 4) != 0) {
            wav.error = "Not a little-endian RIFF file";
            return wav;
        }
        if (!readU32(input, riffSize)) {
            wav.error = "Truncated RIFF size";
            return wav;
        }
        input.read(wave, sizeof(wave));
        if (!input || std::memcmp(wave, "WAVE", 4) != 0) {
            wav.error = "Not a WAVE file";
            return wav;
        }

        const uint64_t riffEndUnsigned = uint64_t{8} + riffSize;
        if (riffEndUnsigned < 12 ||
            riffEndUnsigned > static_cast<uint64_t>(fileLength)) {
            wav.error = "RIFF size exceeds file bounds";
            return wav;
        }
        const std::streamoff riffEnd =
            static_cast<std::streamoff>(riffEndUnsigned);

        uint16_t formatTag = 0;
        uint16_t channels = 0;
        uint16_t containerBits = 0;
        uint16_t validBits = 0;
        uint16_t blockAlign = 0;
        uint32_t sampleRate = 0;
        uint32_t dataSize = 0;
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
            if (!input || !readU32(input, chunkSize)) {
                wav.error = "Truncated chunk header";
                return wav;
            }

            const std::streamoff chunkDataPosition = input.tellg();
            if (chunkDataPosition < 0 ||
                static_cast<uint64_t>(chunkSize) >
                    static_cast<uint64_t>(riffEnd - chunkDataPosition)) {
                wav.error = "Chunk exceeds RIFF bounds";
                return wav;
            }

            if (std::memcmp(chunkId, "fmt ", 4) == 0) {
                if (chunkSize < 16) {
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

                formatTag = readU16(baseFormat.data());
                channels = readU16(baseFormat.data() + 2);
                sampleRate = readU32(baseFormat.data() + 4);
                blockAlign = readU16(baseFormat.data() + 12);
                containerBits = readU16(baseFormat.data() + 14);
                validBits = containerBits;

                if (formatTag == 0xFFFE) { // WAVE_FORMAT_EXTENSIBLE
                    if (chunkSize < 40) {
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

                    const uint16_t extensionSize = readU16(extension.data());
                    const uint16_t advertisedValidBits =
                        readU16(extension.data() + 2);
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

                    const uint32_t subFormat = readU32(extension.data() + 8);
                    if (subFormat != 1 && subFormat != 3) {
                        wav.error = "Unsupported WAVE_FORMAT_EXTENSIBLE encoding";
                        return wav;
                    }
                    formatTag = static_cast<uint16_t>(subFormat);
                }

                haveFormat = true;
            } else if (std::memcmp(chunkId, "data", 4) == 0 &&
                       dataPosition < 0) {
                dataSize = chunkSize;
                dataPosition = chunkDataPosition;
            }

            // RIFF chunks are word-aligned. Skip the pad byte after odd sizes.
            const uint64_t advance = uint64_t{chunkSize} + (chunkSize & 1u);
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
        if (!pcm && !ieeeFloat) {
            wav.error = "Unsupported WAV encoding";
            return wav;
        }
        if ((pcm && containerBits != 8 && containerBits != 16 &&
             containerBits != 24 && containerBits != 32) ||
            (ieeeFloat && containerBits != 32 && containerBits != 64)) {
            wav.error = "Unsupported PCM/float bit depth";
            return wav;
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

                for (size_t channel = 0; channel < channels; ++channel) {
                    const uint8_t* sampleData =
                        frameData + channel * bytesPerSample;
                    double sample = 0.0;

                    if (ieeeFloat && containerBits == 32) {
                        float value = 0.0f;
                        std::memcpy(&value, sampleData, sizeof(value));
                        sample = std::isfinite(value) ? value : 0.0;
                    } else if (ieeeFloat && containerBits == 64) {
                        double value = 0.0;
                        std::memcpy(&value, sampleData, sizeof(value));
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
                            const uint16_t rawValue = readU16(sampleData);
                            int16_t value = 0;
                            std::memcpy(&value, &rawValue, sizeof(value));
                            signedValue = value;
                        } else if (containerBits == 24) {
                            int32_t value =
                                static_cast<int32_t>(sampleData[0]) |
                                (static_cast<int32_t>(sampleData[1]) << 8) |
                                (static_cast<int32_t>(sampleData[2]) << 16);
                            if ((value & 0x800000) != 0)
                                value |= static_cast<int32_t>(0xFF000000u);
                            signedValue = value;
                        } else { // PCM32
                            const uint32_t rawValue = readU32(sampleData);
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

                    sum += sample;
                }

                const double mono = sum / static_cast<double>(channels);
                const float output = static_cast<float>(mono);
                wav.samples[frameOffset + frame] =
                    std::isfinite(output) ? output : 0.0f;
            }

            frameOffset += framesThisRead;
        }

        wav.valid = true;
        return wav;
    }

    static std::vector<std::string> findWavFiles(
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
                if (extension == ".wav") {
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

private:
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
};

} // namespace sfs
