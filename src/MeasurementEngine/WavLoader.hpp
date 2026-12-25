#pragma once

#include "Core/Types.hpp"
#include <string>
#include <vector>
#include <fstream>
#include <cstdint>
#include <cstring>
#include <algorithm>

namespace sfs {

struct WavData {
    std::vector<float> samples;   // interleaved or mono converted to mono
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
        WavData w;
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            w.error = "Cannot open file: " + path;
            return w;
        }

        // RIFF header
        char riff[4];
        in.read(riff, 4);
        if (std::strncmp(riff, "RIFF", 4) != 0) {
            w.error = "Not a RIFF file";
            return w;
        }
        uint32_t fileSize = 0;
        in.read(reinterpret_cast<char*>(&fileSize), 4);
        char wave[4];
        in.read(wave, 4);
        if (std::strncmp(wave, "WAVE", 4) != 0) {
            w.error = "Not a WAVE file";
            return w;
        }

        uint16_t audioFormat = 0;
        uint16_t numChannels = 0;
        uint32_t sampleRate = 0;
        uint16_t bitsPerSample = 0;
        uint32_t dataSize = 0;
        std::streampos dataPos = 0;

        // Chunk loop
        while (in && !in.eof()) {
            char chunkId[4];
            uint32_t chunkSize = 0;
            in.read(chunkId, 4);
            in.read(reinterpret_cast<char*>(&chunkSize), 4);
            if (!in) break;

            if (std::strncmp(chunkId, "fmt ", 4) == 0) {
                in.read(reinterpret_cast<char*>(&audioFormat), 2);
                in.read(reinterpret_cast<char*>(&numChannels), 2);
                in.read(reinterpret_cast<char*>(&sampleRate), 4);
                uint32_t byteRate;
                in.read(reinterpret_cast<char*>(&byteRate), 4);
                uint16_t blockAlign;
                in.read(reinterpret_cast<char*>(&blockAlign), 2);
                in.read(reinterpret_cast<char*>(&bitsPerSample), 2);
                // skip rest of fmt
                if (chunkSize > 16)
                    in.seekg(chunkSize - 16, std::ios::cur);
            } else if (std::strncmp(chunkId, "data", 4) == 0) {
                dataSize = chunkSize;
                dataPos = in.tellg();
                in.seekg(chunkSize, std::ios::cur);
            } else {
                in.seekg(chunkSize, std::ios::cur);
            }
        }

        if (dataSize == 0 || sampleRate == 0 || numChannels == 0) {
            w.error = "Missing fmt or data chunk";
            return w;
        }
        if (audioFormat != 1 && audioFormat != 3) { // PCM or IEEE float
            w.error = "Unsupported format (only PCM16/24/32 and float32)";
            return w;
        }

        in.clear();
        in.seekg(dataPos);

        w.sampleRate = static_cast<int>(sampleRate);
        w.numChannels = numChannels;
        w.bitsPerSample = bitsPerSample;
        size_t bytesPerSample = bitsPerSample / 8;
        size_t totalSamples = dataSize / bytesPerSample;
        w.numFrames = totalSamples / numChannels;

        std::vector<float> interleaved;
        interleaved.reserve(totalSamples);

        if (audioFormat == 3 && bitsPerSample == 32) {
            // float32
            for (size_t i = 0; i < totalSamples; ++i) {
                float s;
                in.read(reinterpret_cast<char*>(&s), 4);
                interleaved.push_back(s);
            }
        } else if (bitsPerSample == 16) {
            for (size_t i = 0; i < totalSamples; ++i) {
                int16_t s;
                in.read(reinterpret_cast<char*>(&s), 2);
                interleaved.push_back(s / 32768.0f);
            }
        } else if (bitsPerSample == 24) {
            for (size_t i = 0; i < totalSamples; ++i) {
                uint8_t b[3];
                in.read(reinterpret_cast<char*>(b), 3);
                int32_t s = (b[2] << 16) | (b[1] << 8) | b[0];
                if (s & 0x800000) s |= ~0xFFFFFF; // sign extend
                interleaved.push_back(s / 8388608.0f);
            }
        } else if (bitsPerSample == 32 && audioFormat == 1) {
            for (size_t i = 0; i < totalSamples; ++i) {
                int32_t s;
                in.read(reinterpret_cast<char*>(&s), 4);
                interleaved.push_back(s / 2147483648.0f);
            }
        } else {
            w.error = "Unsupported bit depth";
            return w;
        }

        // Convert to mono (average channels)
        w.samples.resize(w.numFrames);
        for (size_t f = 0; f < w.numFrames; ++f) {
            float sum = 0.0f;
            for (int c = 0; c < numChannels; ++c)
                sum += interleaved[f * numChannels + c];
            w.samples[f] = sum / numChannels;
        }

        w.valid = true;
        return w;
    }

    // Very simple directory scan for .wav files (Windows)
    static std::vector<std::string> findWavFiles(const std::string& directory) {
        std::vector<std::string> files;
#ifdef _WIN32
        std::string pattern = directory;
        if (!pattern.empty() && pattern.back() != '\\' && pattern.back() != '/')
            pattern += "\\";
        pattern += "*.wav";

        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(pattern.c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
                    std::string full = directory;
                    if (!full.empty() && full.back() != '\\' && full.back() != '/')
                        full += "\\";
                    full += fd.cFileName;
                    files.push_back(full);
                }
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        }
#endif
        return files;
    }
};

} // namespace sfs
