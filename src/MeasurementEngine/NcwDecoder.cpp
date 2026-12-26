#include "MeasurementEngine/WavLoader.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <new>
#include <string>
#include <vector>

namespace sfs {
namespace {

constexpr size_t kNcwHeaderBytes = 120;
constexpr size_t kNcwBlockFrames = 512;
constexpr size_t kNcwBlockHeaderBytes = 16;
constexpr std::array<uint8_t, 4> kNcwFileMagic{
    0x01, 0xA8, 0x9E, 0xD6
};

uint16_t readU16Le(const uint8_t* bytes) noexcept {
    return static_cast<uint16_t>(bytes[0]) |
           static_cast<uint16_t>(static_cast<uint16_t>(bytes[1]) << 8);
}

uint32_t readU32Le(const uint8_t* bytes) noexcept {
    return static_cast<uint32_t>(bytes[0]) |
           (static_cast<uint32_t>(bytes[1]) << 8) |
           (static_cast<uint32_t>(bytes[2]) << 16) |
           (static_cast<uint32_t>(bytes[3]) << 24);
}

int32_t signExtend(uint32_t value, unsigned int bits) noexcept {
    if (bits >= 32)
        return std::bit_cast<int32_t>(value);

    const uint32_t mask = (uint32_t{1} << bits) - 1u;
    value &= mask;
    const uint32_t sign = uint32_t{1} << (bits - 1u);
    if ((value & sign) != 0)
        value |= ~mask;
    return std::bit_cast<int32_t>(value);
}

int32_t wrappingAdd(int32_t left, int32_t right) noexcept {
    const uint32_t sum = static_cast<uint32_t>(left) +
                         static_cast<uint32_t>(right);
    return std::bit_cast<int32_t>(sum);
}

struct NcwChannelBlock {
    std::array<int32_t, kNcwBlockFrames> samples{};
    bool isFloat = false;
    bool midSide = false;
};

bool decodeNcwChannelBlock(std::ifstream& input,
                           uint64_t groupEnd,
                           NcwChannelBlock& output,
                           std::string& error) {
    std::array<uint8_t, kNcwBlockHeaderBytes> headerBytes{};
    const std::streamoff headerPosition =
        static_cast<std::streamoff>(input.tellg());
    if (headerPosition < 0 ||
        static_cast<uint64_t>(headerPosition) + headerBytes.size() > groupEnd) {
        error = "NCW channel block header exceeds its block boundary";
        return false;
    }

    input.read(reinterpret_cast<char*>(headerBytes.data()),
               static_cast<std::streamsize>(headerBytes.size()));
    if (!input) {
        error = "Truncated NCW channel block header";
        return false;
    }

    if (headerBytes[0] != 0x16 || headerBytes[1] != 0x0C ||
        headerBytes[2] != 0x9A || headerBytes[3] != 0x3E) {
        error = "Invalid NCW channel block signature";
        return false;
    }

    const int32_t baseValue = std::bit_cast<int32_t>(
        readU32Le(headerBytes.data() + 4));
    const int16_t encodedBits = std::bit_cast<int16_t>(
        readU16Le(headerBytes.data() + 8));
    const uint16_t flags = readU16Le(headerBytes.data() + 10);

    // Only bits 0 and 1 are currently defined (mid/side and float).
    // Preserve forward compatibility by ignoring reserved flag bits, as the
    // NCW reader does; unknown bits must not make an otherwise valid block
    // unreadable.
    if (encodedBits == 0) {
        error = "NCW channel block uses the unsupported legacy zero-width encoding";
        return false;
    }

    const unsigned int width = static_cast<unsigned int>(
        encodedBits < 0 ? -static_cast<int>(encodedBits)
                        : static_cast<int>(encodedBits));
    if (width < 1 || width > 32) {
        error = "NCW channel block bit width is outside the supported 1..32 range";
        return false;
    }

    const size_t payloadBytes =
        (kNcwBlockFrames * static_cast<size_t>(width)) / 8u;
    const std::streamoff payloadPosition =
        static_cast<std::streamoff>(input.tellg());
    if (payloadPosition < 0 ||
        static_cast<uint64_t>(payloadPosition) + payloadBytes > groupEnd) {
        error = "NCW channel block payload exceeds its block boundary";
        return false;
    }

    std::vector<uint8_t> payload;
    try {
        payload.resize(payloadBytes);
    } catch (const std::bad_alloc&) {
        error = "Not enough memory for an NCW channel block";
        return false;
    }
    input.read(reinterpret_cast<char*>(payload.data()),
               static_cast<std::streamsize>(payload.size()));
    if (!input) {
        error = "Truncated NCW channel block payload";
        return false;
    }

    const uint64_t mask = (uint64_t{1} << width) - 1u;
    uint64_t accumulator = 0;
    unsigned int availableBits = 0;
    size_t byteIndex = 0;
    int32_t current = baseValue;

    for (size_t sampleIndex = 0; sampleIndex < kNcwBlockFrames;
         ++sampleIndex) {
        while (availableBits < width) {
            if (byteIndex >= payload.size()) {
                error = "NCW packed sample data ended before 512 frames";
                return false;
            }
            accumulator |=
                static_cast<uint64_t>(payload[byteIndex++]) << availableBits;
            availableBits += 8;
        }

        const uint32_t packed =
            static_cast<uint32_t>(accumulator & mask);
        const int32_t decoded = signExtend(packed, width);
        accumulator >>= width;
        availableBits -= width;

        if (encodedBits > 0) {
            output.samples[sampleIndex] = current;
            current = wrappingAdd(current, decoded);
        } else {
            output.samples[sampleIndex] = decoded;
        }
    }

    output.isFloat = (flags & 0x0002u) != 0;
    output.midSide = (flags & 0x0001u) != 0;
    return true;
}

void decodeMidSide(NcwChannelBlock& mid,
                   NcwChannelBlock& side,
                   bool isFloat) noexcept {
    for (size_t frame = 0; frame < kNcwBlockFrames; ++frame) {
        if (isFloat) {
            const float m = std::bit_cast<float>(
                static_cast<uint32_t>(mid.samples[frame]));
            const float s = std::bit_cast<float>(
                static_cast<uint32_t>(side.samples[frame]));
            mid.samples[frame] = std::bit_cast<int32_t>(m + s);
            side.samples[frame] = std::bit_cast<int32_t>(m - s);
        } else {
            const int32_t left = wrappingAdd(
                mid.samples[frame], side.samples[frame]);
            const uint32_t rightBits =
                static_cast<uint32_t>(mid.samples[frame]) -
                static_cast<uint32_t>(side.samples[frame]);
            mid.samples[frame] = left;
            side.samples[frame] = std::bit_cast<int32_t>(rightBits);
        }
    }
}

float toNormalizedSample(int32_t sample,
                         unsigned int bitsPerSample,
                         bool isFloat) noexcept {
    if (isFloat) {
        const float value = std::bit_cast<float>(
            static_cast<uint32_t>(sample));
        return std::isfinite(value) ? value : 0.0f;
    }

    const double scale = std::ldexp(
        1.0, static_cast<int>(bitsPerSample) - 1);
    const float value = static_cast<float>(
        static_cast<double>(sample) / scale);
    return std::isfinite(value) ? value : 0.0f;
}

} // namespace

WavData loadNcwAudio(const std::string& path) {
    WavData audio;
    const std::u8string utf8Path(
        reinterpret_cast<const char8_t*>(path.data()), path.size());
    std::ifstream input(std::filesystem::path(utf8Path), std::ios::binary);
    if (!input) {
        audio.error = "Cannot open NCW file: " + path;
        return audio;
    }

    input.seekg(0, std::ios::end);
    const std::streamoff fileLength = input.tellg();
    if (fileLength < static_cast<std::streamoff>(kNcwHeaderBytes)) {
        audio.error = "Truncated NCW file header";
        return audio;
    }
    input.seekg(0, std::ios::beg);

    std::array<uint8_t, kNcwHeaderBytes> fileHeader{};
    input.read(reinterpret_cast<char*>(fileHeader.data()),
               static_cast<std::streamsize>(fileHeader.size()));
    if (!input) {
        audio.error = "Unable to read NCW file header";
        return audio;
    }

    if (std::memcmp(fileHeader.data(), kNcwFileMagic.data(),
                    kNcwFileMagic.size()) != 0 ||
        (fileHeader[4] != 0x31 && fileHeader[4] != 0x30) ||
        fileHeader[5] != 0x01 || fileHeader[6] != 0x00 ||
        fileHeader[7] != 0x00) {
        audio.error = "Invalid NCW file signature";
        return audio;
    }

    const uint16_t channels = readU16Le(fileHeader.data() + 8);
    const uint16_t bitsPerSample = readU16Le(fileHeader.data() + 10);
    const uint32_t sampleRate = readU32Le(fileHeader.data() + 12);
    const uint32_t frameCount = readU32Le(fileHeader.data() + 16);
    const uint32_t blocksOffset = readU32Le(fileHeader.data() + 20);
    const uint32_t dataOffset = readU32Le(fileHeader.data() + 24);
    const uint32_t dataSize = readU32Le(fileHeader.data() + 28);

    if (channels == 0 || channels > 2) {
        audio.error = "NCW currently supports mono and stereo files only";
        return audio;
    }
    if (bitsPerSample != 8 && bitsPerSample != 16 &&
        bitsPerSample != 24 && bitsPerSample != 32) {
        audio.error = "NCW uses an unsupported sample bit depth";
        return audio;
    }
    if (sampleRate == 0 ||
        sampleRate > static_cast<uint32_t>(
            std::numeric_limits<int>::max())) {
        audio.error = "NCW sample rate is invalid";
        return audio;
    }
    if (frameCount == 0) {
        audio.error = "NCW contains no audio frames";
        return audio;
    }
    if (blocksOffset < kNcwHeaderBytes || dataOffset < blocksOffset) {
        audio.error = "NCW block table offsets are invalid";
        return audio;
    }

    const uint64_t blockCount =
        (static_cast<uint64_t>(frameCount) + kNcwBlockFrames - 1u) /
        kNcwBlockFrames;
    const uint64_t expectedTableBytes = (blockCount + 1u) * 4u;
    if (static_cast<uint64_t>(dataOffset) - blocksOffset !=
        expectedTableBytes) {
        audio.error = "NCW block offset table length does not match its frame count";
        return audio;
    }

    const uint64_t dataEnd =
        static_cast<uint64_t>(dataOffset) + dataSize;
    if (dataEnd > static_cast<uint64_t>(fileLength)) {
        audio.error = "NCW audio data extends beyond the file";
        return audio;
    }

    if (expectedTableBytes >
        static_cast<uint64_t>(fileLength) - blocksOffset) {
        audio.error = "NCW block offset table extends beyond the file";
        return audio;
    }

    std::vector<uint32_t> blockOffsets;
    if (blockCount + 1u >
        static_cast<uint64_t>(blockOffsets.max_size())) {
        audio.error = "NCW block count exceeds available address space";
        return audio;
    }

    try {
        blockOffsets.reserve(static_cast<size_t>(blockCount + 1u));
    } catch (const std::bad_alloc&) {
        audio.error = "Not enough memory for the NCW block offset table";
        return audio;
    }

    input.seekg(static_cast<std::streamoff>(blocksOffset), std::ios::beg);
    if (!input) {
        audio.error = "Unable to seek to the NCW block offset table";
        return audio;
    }

    std::array<uint8_t, 4> offsetBytes{};
    for (uint64_t index = 0; index <= blockCount; ++index) {
        input.read(reinterpret_cast<char*>(offsetBytes.data()),
                   static_cast<std::streamsize>(offsetBytes.size()));
        if (!input) {
            audio.error = "Truncated NCW block offset table";
            return audio;
        }
        blockOffsets.push_back(readU32Le(offsetBytes.data()));
    }

    if (blockOffsets.empty() || blockOffsets.front() != 0 ||
        blockOffsets.back() != dataSize) {
        audio.error = "NCW block offsets do not match the audio data size";
        return audio;
    }

    const uint64_t minimumGroupBytes =
        static_cast<uint64_t>(channels) * 80u;
    for (size_t index = 0; index < blockOffsets.size() - 1; ++index) {
        const uint32_t start = blockOffsets[index];
        const uint32_t end = blockOffsets[index + 1];
        if (end <= start || end > dataSize ||
            static_cast<uint64_t>(end - start) < minimumGroupBytes) {
            audio.error = "NCW block offsets are not strictly increasing or are too small";
            return audio;
        }
    }

    const size_t frames = static_cast<size_t>(frameCount);
    if (frames > audio.samples.max_size() ||
        (channels == 2 &&
         (frames > audio.leftSamples.max_size() ||
          frames > audio.rightSamples.max_size()))) {
        audio.error = "NCW decoded audio exceeds available address space";
        return audio;
    }

    audio.sampleRate = static_cast<int>(sampleRate);
    audio.numChannels = static_cast<int>(channels);
    audio.bitsPerSample = static_cast<int>(bitsPerSample);
    audio.numFrames = frames;

    try {
        audio.samples.reserve(frames);
        if (channels == 2) {
            audio.leftSamples.reserve(frames);
            audio.rightSamples.reserve(frames);
        }
    } catch (const std::bad_alloc&) {
        audio.error = "Not enough memory to decode NCW audio";
        audio.samples.clear();
        audio.leftSamples.clear();
        audio.rightSamples.clear();
        audio.numFrames = 0;
        return audio;
    }

    bool haveFileSampleFormat = false;
    bool fileIsFloat = false;

    for (size_t blockIndex = 0; blockIndex < blockCount; ++blockIndex) {
        const uint32_t relativeStart = blockOffsets[blockIndex];
        const uint32_t relativeEnd = blockOffsets[blockIndex + 1];
        const uint64_t groupStart =
            static_cast<uint64_t>(dataOffset) + relativeStart;
        const uint64_t groupEnd =
            static_cast<uint64_t>(dataOffset) + relativeEnd;

        input.clear();
        input.seekg(static_cast<std::streamoff>(groupStart), std::ios::beg);
        if (!input) {
            audio.error = "Unable to seek to an NCW audio block";
            audio.numFrames = 0;
            return audio;
        }

        std::array<NcwChannelBlock, 2> decodedChannels{};
        bool blockMidSide = false;

        for (uint16_t channelIndex = 0; channelIndex < channels;
             ++channelIndex) {
            NcwChannelBlock& channel = decodedChannels[channelIndex];
            if (!decodeNcwChannelBlock(input, groupEnd, channel, audio.error)) {
                audio.numFrames = 0;
                audio.samples.clear();
                audio.leftSamples.clear();
                audio.rightSamples.clear();
                return audio;
            }

            if (!haveFileSampleFormat) {
                fileIsFloat = channel.isFloat;
                haveFileSampleFormat = true;
            } else if (channel.isFloat != fileIsFloat) {
                audio.error = "NCW sample format changes between channel blocks";
                audio.numFrames = 0;
                audio.samples.clear();
                audio.leftSamples.clear();
                audio.rightSamples.clear();
                return audio;
            }

            if (channelIndex == 0)
                blockMidSide = channel.midSide;
        }

        if (blockMidSide && channels != 2) {
            audio.error = "NCW mid/side encoding requires exactly two channels";
            audio.numFrames = 0;
            audio.samples.clear();
            return audio;
        }

        const std::streamoff groupPosition =
            static_cast<std::streamoff>(input.tellg());
        if (groupPosition < 0 ||
            static_cast<uint64_t>(groupPosition) != groupEnd) {
            audio.error = "NCW block contains unexpected trailing or unconsumed bytes";
            audio.numFrames = 0;
            audio.samples.clear();
            audio.leftSamples.clear();
            audio.rightSamples.clear();
            return audio;
        }

        if (blockMidSide)
            decodeMidSide(decodedChannels[0], decodedChannels[1], fileIsFloat);

        if (fileIsFloat && bitsPerSample != 32) {
            audio.error = "NCW floating-point audio must use 32-bit samples";
            audio.numFrames = 0;
            audio.samples.clear();
            audio.leftSamples.clear();
            audio.rightSamples.clear();
            return audio;
        }

        const size_t frameStart = blockIndex * kNcwBlockFrames;
        const size_t framesThisBlock =
            std::min(kNcwBlockFrames, frames - frameStart);

        for (size_t frame = 0; frame < framesThisBlock; ++frame) {
            const float left = toNormalizedSample(
                decodedChannels[0].samples[frame], bitsPerSample, fileIsFloat);
            float mono = left;

            if (channels == 2) {
                const float right = toNormalizedSample(
                    decodedChannels[1].samples[frame], bitsPerSample, fileIsFloat);
                audio.leftSamples.push_back(left);
                audio.rightSamples.push_back(right);
                mono = 0.5f * (left + right);
            }

            audio.samples.push_back(
                std::isfinite(mono) ? mono : 0.0f);
        }
    }

    if (audio.samples.size() != frames ||
        (channels == 2 &&
         (audio.leftSamples.size() != frames ||
          audio.rightSamples.size() != frames))) {
        audio.error = "NCW decoded frame count does not match its header";
        audio.numFrames = 0;
        audio.samples.clear();
        audio.leftSamples.clear();
        audio.rightSamples.clear();
        return audio;
    }

    audio.valid = true;
    return audio;
}

} // namespace sfs
