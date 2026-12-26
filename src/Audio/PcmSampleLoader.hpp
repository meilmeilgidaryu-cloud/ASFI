#pragma once

#include "Core/Types.hpp"
#include "MeasurementEngine/WavLoader.hpp"

#include <algorithm>
#include <cmath>
#include <cctype>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace sfs {

struct PcmSampleLoadReport {
    size_t takeReferences = 0;
    size_t loadedTakeReferences = 0;
    size_t missingTakeReferences = 0;
    size_t uniqueFiles = 0;
    size_t loadedFiles = 0;
    size_t decodedBytes = 0;
    std::vector<std::string> errors;

    bool hasSampleReferences() const noexcept {
        return takeReferences != 0;
    }

    bool complete() const noexcept {
        return missingTakeReferences == 0 &&
               loadedTakeReferences == takeReferences;
    }
};

// Loads source WAVs before a profile is published to the audio thread.
// The audio callback only sees immutable PcmAudio pointers and performs no
// filesystem operations, decoding, allocation, or reference-count changes.
class PcmSampleLoader {
public:
    using Progress = std::function<void(size_t completed, size_t total,
                                        const std::string& path)>;

    static PcmSampleLoadReport attach(
        InstrumentProfile& profile,
        const std::vector<std::filesystem::path>& searchRoots,
        Progress progress = {},
        size_t maximumDecodedBytes = size_t{1024} * 1024 * 1024) {
        PcmSampleLoadReport report;
        profile.runtimePcmAssets.clear();

        using AssetPtr = std::shared_ptr<PcmAudio>;
        std::unordered_map<std::string, AssetPtr> loaded;
        std::unordered_map<std::string, bool> failed;
        loaded.reserve(256);
        failed.reserve(64);

        const auto normalizeKey = [](const std::filesystem::path& path) {
            std::error_code error;
            auto normalized = std::filesystem::weakly_canonical(path, error);
            if (error)
                normalized = path.lexically_normal();
            const auto utf8 = normalized.generic_u8string();
            std::string key(reinterpret_cast<const char*>(utf8.data()),
                            utf8.size());
            std::transform(key.begin(), key.end(), key.begin(),
                [](unsigned char ch) {
                    if (ch == '\\') return '/';
                    return static_cast<char>(std::tolower(ch));
                });
            return key;
        };

        const auto resolvePath = [&](const std::string& storedPath)
            -> std::filesystem::path {
            if (storedPath.empty())
                return {};
            namespace fs = std::filesystem;
            const fs::path stored = fs::u8path(storedPath);
            std::error_code error;
            if (stored.is_absolute() &&
                fs::is_regular_file(stored, error))
                return stored;

            for (const auto& root : searchRoots) {
                if (root.empty())
                    continue;
                const fs::path candidate = root / stored;
                error.clear();
                if (fs::is_regular_file(candidate, error))
                    return candidate;
            }

            // Old profiles can contain absolute build-machine paths. If that
            // path no longer exists, still try its filename under the explicit
            // content roots, without silently resolving outside those roots.
            if (stored.is_absolute()) {
                const fs::path leaf = stored.filename();
                for (const auto& root : searchRoots) {
                    if (root.empty())
                        continue;
                    const fs::path candidate = root / leaf;
                    error.clear();
                    if (fs::is_regular_file(candidate, error))
                        return candidate;
                }
            }
            return {};
        };

        const auto loadTake = [&](VelocityTakeProfile& take) {
            take.runtimePcmAudio = nullptr;
            ++report.takeReferences;
            if (take.samplePath.empty()) {
                ++report.missingTakeReferences;
                return;
            }

            const std::filesystem::path resolved = resolvePath(take.samplePath);
            if (resolved.empty()) {
                ++report.missingTakeReferences;
                if (report.errors.size() < 8)
                    report.errors.push_back("Missing sample: " + take.samplePath);
                return;
            }

            const std::string key = normalizeKey(resolved);
            const auto prior = loaded.find(key);
            if (prior != loaded.end()) {
                take.runtimePcmAudio = prior->second.get();
                ++report.loadedTakeReferences;
                return;
            }
            if (failed.find(key) != failed.end()) {
                ++report.missingTakeReferences;
                return;
            }

            ++report.uniqueFiles;
            const auto resolvedUtf8 = resolved.u8string();
            const std::string resolvedPath(
                reinterpret_cast<const char*>(resolvedUtf8.data()),
                resolvedUtf8.size());
            WavData source = WavLoader::load(resolvedPath);
            if (!source.valid || source.sampleRate < 8000 ||
                source.sampleRate > 384000) {
                failed.emplace(key, true);
                ++report.missingTakeReferences;
                if (report.errors.size() < 8)
                    report.errors.push_back("Decode failed: " + take.samplePath +
                        (source.error.empty() ? std::string{} :
                            " (" + source.error + ")"));
                return;
            }

            const size_t frames = source.numFrames > 0
                ? source.numFrames : source.samples.size();
            const bool stereo = source.numChannels >= 2 &&
                source.leftSamples.size() >= frames &&
                source.rightSamples.size() >= frames;
            const bool monoAvailable = source.samples.size() >= frames;
            if (frames < 4 || (!stereo && !monoAvailable)) {
                failed.emplace(key, true);
                ++report.missingTakeReferences;
                if (report.errors.size() < 8)
                    report.errors.push_back("Invalid decoded audio: " +
                                             take.samplePath);
                return;
            }

            const size_t channels = stereo ? 2u : 1u;
            if (frames > std::numeric_limits<size_t>::max() / channels /
                         sizeof(float)) {
                failed.emplace(key, true);
                ++report.missingTakeReferences;
                if (report.errors.size() < 8)
                    report.errors.push_back("Sample is too large: " +
                                             take.samplePath);
                return;
            }
            const size_t bytes = frames * channels * sizeof(int16_t);
            if (bytes > maximumDecodedBytes -
                    std::min(maximumDecodedBytes, report.decodedBytes)) {
                failed.emplace(key, true);
                ++report.missingTakeReferences;
                if (report.errors.size() < 8)
                    report.errors.push_back(
                        "PCM memory limit reached while loading: " +
                        take.samplePath);
                return;
            }

            auto pcm = std::make_shared<PcmAudio>();
            pcm->sampleRate = static_cast<uint32_t>(source.sampleRate);
            pcm->channels = static_cast<uint8_t>(channels);
            pcm->interleaved.resize(frames * channels);

            // Keep the decoded source at float precision. This preserves
            // 24-bit/32-bit source detail instead of quantizing the library
            // back to 16-bit PCM during import.
            const auto finiteSample = [](float value) noexcept {
                return std::isfinite(value) ? value : 0.0f;
            };
            for (size_t frame = 0; frame < frames; ++frame) {
                if (stereo) {
                    pcm->interleaved[frame * 2] =
                        finiteSample(source.leftSamples[frame]);
                    pcm->interleaved[frame * 2 + 1] =
                        finiteSample(source.rightSamples[frame]);
                } else {
                    pcm->interleaved[frame] =
                        finiteSample(source.samples[frame]);
                }
            }

            if (!pcm->valid()) {
                failed.emplace(key, true);
                ++report.missingTakeReferences;
                if (report.errors.size() < 8)
                    report.errors.push_back("PCM validation failed: " +
                                             take.samplePath);
                return;
            }

            report.decodedBytes += bytes;
            ++report.loadedFiles;
            take.runtimePcmAudio = pcm.get();
            profile.runtimePcmAssets.push_back(pcm);
            loaded.emplace(key, std::move(pcm));
            ++report.loadedTakeReferences;
        };

        for (int key = 0; key < profile.numKeys; ++key) {
            auto& primary = profile.keyVelocityTakes[static_cast<size_t>(key)];
            for (auto& take : primary.takes)
                loadTake(take);
        }
        for (size_t mic = 0; mic < kMaxMicSlots; ++mic) {
            for (int key = 0; key < profile.numKeys; ++key) {
                auto& takeSet = profile.micKeyVelocityTakes[mic]
                    [static_cast<size_t>(key)];
                for (auto& take : takeSet.takes)
                    loadTake(take);
            }
        }

        if (progress)
            progress(report.takeReferences, report.takeReferences, {});

        return report;
    }
};

} // namespace sfs
