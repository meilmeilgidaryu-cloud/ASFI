#pragma once

#include "Core/Types.hpp"
#include "WavLoader.hpp"
#include <string>
#include <vector>
#include <map>
#include <set>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <iterator>
#include <filesystem>
#include <unordered_map>
#include <functional>
#include <cstdint>
#include <limits>
#include <fstream>
#include <cstring>
#include <array>

namespace sfs {

enum class KontaktArticulation {
    Sustain,
    Release,
    Staccato,
    Pedal,
    SoftPedal,
    Harmonic,
    KeyPress,
    KeyRelease,
    Hammer,
    Action,
    Damper,
    PedalDown,
    PedalUp,
    Noise,       // dedicated mechanical / hammer / pedal noise samples
    Unknown
};

enum class KontaktMicPosition {
    Close,
    Medium,
    Room,
    Ambient,
    Player,
    Mixed,
    Unknown
};

enum class KontaktPresetFormat : uint8_t {
    Unknown,
    NKSv1,
    NKSv2,
    NKSv42,
    NISound
};

struct KontaktPresetHeaderInfo {
    std::string fileName;
    KontaktPresetFormat format = KontaktPresetFormat::Unknown;
    bool validHeader = false;
    bool monolithFlagKnown = false;
    bool isMonolith = false;
    uint16_t headerVersion = 0;
    uint16_t patchType = 0xFFFF;
    uint16_t numberOfZones = 0;
    uint16_t numberOfGroups = 0;
    uint16_t numberOfInstruments = 0;
    uint32_t embeddedAudioBytes = 0;
    uint32_t compressedPresetBytes = 0;
    std::string error;
};

struct KontaktAssetInventory {
    size_t ncwFiles = 0;
    size_t nkiInstruments = 0;
    size_t nkmMultis = 0;
    size_t nkbBanks = 0;
    size_t nkpPresets = 0;
    size_t nkxMonoliths = 0;
    size_t nkcCaches = 0;
    size_t nkrResources = 0;
    size_t nicntManifests = 0;
    std::uintmax_t ncwBytes = 0;
    std::uintmax_t nkxBytes = 0;
    std::vector<std::string> ncwExamples;
    std::vector<std::string> nkiExamples;
    std::vector<std::string> nkxExamples;
    std::vector<KontaktPresetHeaderInfo> nkiHeaderInfo;
};

struct KontaktSampleRef {
    std::string path;
    int midiNote = -1;
    float velocityMin = 0.0f;
    float velocityMax = 1.0f;
    // SFZ region tuning offset; applies to this sample after its physical
    // frequency/inharmonicity has been measured.
    float pitchTuneCents = 0.0f;
    int roundRobin = 0;
    int groupId = 0;
    int midiVelocityMin = 1;
    int midiVelocityMax = 127;
    bool velocityRangeKnown = false;
    bool hasExplicitVelocityMapping = false;
    bool hasVelocityHint = false;
    bool hasArticulationMapping = false;
    KontaktArticulation articulation = KontaktArticulation::Sustain;
    KontaktMicPosition mic = KontaktMicPosition::Unknown;
    std::string takeId;
    std::string micName;
    std::string micType;
    std::string micPositionName;
    std::string micOrientation;
    float micAzimuthDegrees = 0.0f;
    float micElevationDegrees = 0.0f;
    bool micDirectionMeasured = false;
    float micDistanceMeters = -1.0f;
    float explicitMicDelayMs = 0.0f;
    std::string rawName;
    bool valid = false;
};

class KontaktMapper {
public:
    // Read only the small, public outer header of a Kontakt preset.
    // No preset payload is decompressed, no NKX data is opened, and no
    // license/encryption field is modified or used to gain access.
    static KontaktPresetHeaderInfo inspectKontaktNkiHeader(
        const std::filesystem::path& path) {
        KontaktPresetHeaderInfo info;
        const auto name8 = path.filename().u8string();
        info.fileName.assign(
            reinterpret_cast<const char*>(name8.data()), name8.size());

        std::error_code sizeError;
        const std::uintmax_t fileSize = std::filesystem::file_size(path, sizeError);
        if (sizeError || fileSize < 40) {
            info.error = sizeError ? "Cannot read preset file size"
                                   : "Preset header is truncated";
            return info;
        }

        std::array<uint8_t, 222> bytes{};
        std::ifstream input(path, std::ios::binary);
        if (!input) {
            info.error = "Cannot open preset file";
            return info;
        }
        const size_t bytesToRead = static_cast<size_t>(
            std::min<std::uintmax_t>(fileSize, bytes.size()));
        input.read(reinterpret_cast<char*>(bytes.data()),
                   static_cast<std::streamsize>(bytesToRead));
        const auto bytesRead = input.gcount();
        if (bytesRead < 40) {
            info.error = "Preset header is truncated";
            return info;
        }

        const auto readU16 = [](const uint8_t* p) -> uint16_t {
            return static_cast<uint16_t>(p[0]) |
                   static_cast<uint16_t>(p[1] << 8);
        };
        const auto readU32 = [](const uint8_t* p) -> uint32_t {
            return static_cast<uint32_t>(p[0]) |
                   (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) |
                   (static_cast<uint32_t>(p[3]) << 24);
        };
        const auto readU64 = [](const uint8_t* p) -> uint64_t {
            return static_cast<uint64_t>(p[0]) |
                   (static_cast<uint64_t>(p[1]) << 8) |
                   (static_cast<uint64_t>(p[2]) << 16) |
                   (static_cast<uint64_t>(p[3]) << 24) |
                   (static_cast<uint64_t>(p[4]) << 32) |
                   (static_cast<uint64_t>(p[5]) << 40) |
                   (static_cast<uint64_t>(p[6]) << 48) |
                   (static_cast<uint64_t>(p[7]) << 56);
        };

        // NISound starts with an "hsin" item header, followed by a bounded
        // item-data header. Confirm only the outer structure and stop there.
        if (bytesRead >= 64 && readU32(bytes.data() + 8) == 1 &&
            std::memcmp(bytes.data() + 12, "hsin", 4) == 0) {
            const uint64_t rootLength = readU64(bytes.data());
            const uint64_t itemDataLength = readU64(bytes.data() + 40);
            const uint32_t itemDataVersion = readU32(bytes.data() + 56);
            const uint32_t itemId = readU32(bytes.data() + 52);
            const uint32_t itemPayloadVersion = readU32(bytes.data() + 60);
            const bool rootBoundsValid =
                rootLength <= fileSize && rootLength >= 72 &&
                itemDataLength >= 24 && itemDataLength <= rootLength - 48 &&
                40u + itemDataLength <= rootLength - 8;
            const bool rootItemValid =
                std::memcmp(bytes.data() + 48, "DSIN", 4) == 0 &&
                itemId == 0x76u && itemDataVersion == 1 &&
                itemPayloadVersion == 1;
            if (rootBoundsValid && rootItemValid) {
                // The child-list header follows the complete ItemData block.
                // Validate it when it fits inside this fixed-size prefix, but
                // do not read child objects or traverse nested preset payloads.
                const uint64_t childListOffset = 40u + itemDataLength;
                if (childListOffset <= bytesRead &&
                    bytesRead - static_cast<std::streamsize>(childListOffset) >= 8) {
                    const size_t offset = static_cast<size_t>(childListOffset);
                    if (readU32(bytes.data() + offset) != 1 ||
                        readU32(bytes.data() + offset + 4) > 100000u) {
                        info.error = "NISound child-list header is malformed";
                        return info;
                    }
                }
                info.format = KontaktPresetFormat::NISound;
                info.validHeader = true;
                return info;
            }
            info.error = "NISound item header is malformed or truncated";
            return info;
        }

        const uint32_t magic = readU32(bytes.data());
        const bool knownNksMagic =
            magic == 0xB36EE55Eu || magic == 0x7FA89012u ||
            magic == 0x10874353u || magic == 0xA4D6E55Au ||
            magic == 0xAB85EF01u || magic == 0x74B5A69Bu;
        if (!knownNksMagic) {
            info.error = "Unrecognized Kontakt NKI/NKS header";
            return info;
        }

        if (bytesRead < 10) {
            info.error = "NKS header is truncated";
            return info;
        }

        info.compressedPresetBytes = readU32(bytes.data() + 4);
        info.headerVersion = readU16(bytes.data() + 8);
        if (info.headerVersion <= 255) {
            if (fileSize < 36) {
                info.error = "Kontakt NKS v1 header is truncated";
                return info;
            }
            info.format = KontaktPresetFormat::NKSv1;
            info.validHeader = true;
            return info;
        }

        const bool version42 = info.headerVersion >= 272;
        const size_t expectedHeaderSize = version42 ? 222u : 170u;
        if (fileSize < expectedHeaderSize ||
            bytesRead < static_cast<std::streamsize>(expectedHeaderSize)) {
            info.error = "Kontakt NKS preset header is truncated";
            return info;
        }

        const uint32_t innerMagic = readU32(bytes.data() + 10);
        const uint32_t expectedInnerMagic =
            version42 ? 0xEA37631Au : 0x3E012A72u;
        if (innerMagic != expectedInnerMagic) {
            info.error = "Kontakt NKS header signature does not match its version";
            return info;
        }
        if (info.compressedPresetBytes != 0 &&
            info.compressedPresetBytes > fileSize - expectedHeaderSize) {
            info.error = "Declared preset payload length exceeds file bounds";
            return info;
        }

        const uint32_t monolithValue = readU32(bytes.data() + 42);
        if (monolithValue > 1) {
            info.error = "Kontakt NKS monolith flag has an unsupported value";
            return info;
        }

        info.format = version42 ? KontaktPresetFormat::NKSv42
                                : KontaktPresetFormat::NKSv2;
        info.patchType = readU16(bytes.data() + 14);
        info.numberOfZones = readU16(bytes.data() + 32);
        info.numberOfGroups = readU16(bytes.data() + 34);
        info.numberOfInstruments = readU16(bytes.data() + 36);
        info.embeddedAudioBytes = readU32(bytes.data() + 38);
        info.isMonolith = monolithValue == 1;
        info.monolithFlagKnown = true;
        info.validHeader = true;
        return info;
    }

    static const char* kontaktPresetFormatName(
        KontaktPresetFormat format) noexcept {
        switch (format) {
            case KontaktPresetFormat::NKSv1: return "NKS v1";
            case KontaktPresetFormat::NKSv2: return "NKS v2";
            case KontaktPresetFormat::NKSv42: return "NKS v4.2+";
            case KontaktPresetFormat::NISound: return "NISound";
            default: return "unknown";
        }
    }

    static const char* kontaktPatchTypeName(uint16_t patchType) noexcept {
        switch (patchType) {
            case 0: return "NKM";
            case 1: return "NKI";
            case 2: return "NKB";
            case 3: return "NKP";
            case 4: return "NKG";
            case 5: return "NKZ";
            default: return "unknown";
        }
    }

    // Summarize Kontakt-specific containers when ordinary sample discovery
    // returns no playable regions. NKI/NKX are metadata/container files, not
    // standalone audio streams; NCW is the actual compressed audio format.
    static KontaktAssetInventory inspectKontaktAssets(
        const std::string& rootDir) {
        KontaktAssetInventory inventory;
        std::error_code error;
        const auto root = std::filesystem::u8path(rootDir);
        // The diagnostic is only needed when a library scan found no audio
        // regions. Avoid constructing a recursive iterator for a genuinely
        // empty root; on Windows this path is commonly under %TEMP%, whose
        // ancestors can contain many unrelated application directories.
        std::filesystem::directory_iterator direct(
            root, std::filesystem::directory_options::skip_permission_denied,
            error);
        const std::filesystem::directory_iterator directEnd;
        if (error || direct == directEnd)
            return inventory;

        std::filesystem::recursive_directory_iterator it(
            root, std::filesystem::directory_options::skip_permission_denied,
            error);
        const std::filesystem::recursive_directory_iterator end;
        const auto rememberExample = [](std::vector<std::string>& examples,
                                        const std::filesystem::path& path) {
            constexpr size_t kMaxExamples = 8;
            if (examples.size() >= kMaxExamples)
                return;
            const auto name8 = path.filename().u8string();
            examples.emplace_back(
                reinterpret_cast<const char*>(name8.data()), name8.size());
        };
        const auto addFileBytes = [](std::uintmax_t& total,
                                     const std::filesystem::path& path) {
            std::error_code sizeError;
            const std::uintmax_t bytes =
                std::filesystem::file_size(path, sizeError);
            if (!sizeError && bytes <=
                    std::numeric_limits<std::uintmax_t>::max() - total)
                total += bytes;
        };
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
                if (extension == ".ncw") {
                    ++inventory.ncwFiles;
                    addFileBytes(inventory.ncwBytes, it->path());
                    rememberExample(inventory.ncwExamples, it->path());
                } else if (extension == ".nki") {
                    ++inventory.nkiInstruments;
                    rememberExample(inventory.nkiExamples, it->path());
                    if (inventory.nkiHeaderInfo.size() < 8)
                        inventory.nkiHeaderInfo.push_back(
                            inspectKontaktNkiHeader(it->path()));
                } else if (extension == ".nkm") {
                    ++inventory.nkmMultis;
                } else if (extension == ".nkb") {
                    ++inventory.nkbBanks;
                } else if (extension == ".nkp") {
                    ++inventory.nkpPresets;
                } else if (extension == ".nkx") {
                    ++inventory.nkxMonoliths;
                    addFileBytes(inventory.nkxBytes, it->path());
                    rememberExample(inventory.nkxExamples, it->path());
                } else if (extension == ".nkc") {
                    ++inventory.nkcCaches;
                } else if (extension == ".nkr") {
                    ++inventory.nkrResources;
                } else if (extension == ".nicnt") {
                    ++inventory.nicntManifests;
                }
            }
            it.increment(error);
            if (error)
                error.clear();
        }
        return inventory;
    }

    // Parse one sample path without scanning a directory. This is also
    // useful to importers that already have a manifest of audio files.
    static KontaktSampleRef parseSamplePath(const std::string& path) {
        return parsePath(path);
    }

    static std::vector<KontaktSampleRef> scanLibrary(
        const std::string& rootDir,
        const std::function<void(size_t, size_t, const std::string&)>& discoveryProgress = {},
        const std::function<void(size_t, size_t, const std::string&)>& parseProgress = {}) {
        std::vector<KontaktSampleRef> result;
        auto wavs = WavLoader::findAudioFiles(rootDir, discoveryProgress);
        auto lastParseProgressAt = std::chrono::steady_clock::now();
        for (size_t index = 0; index < wavs.size(); ++index) {
            const auto& path = wavs[index];
            auto ref = parsePath(path);
            if (ref.valid) result.push_back(ref);

            const size_t completed = index + 1;
            const auto now = std::chrono::steady_clock::now();
            if (parseProgress && (completed == 1 || completed == wavs.size() ||
                now - lastParseProgressAt >= std::chrono::milliseconds(250))) {
                parseProgress(completed, wavs.size(), path);
                lastParseProgressAt = now;
            }
        }
        std::sort(result.begin(), result.end(), [](const KontaktSampleRef& a, const KontaktSampleRef& b) {
            if (a.midiNote != b.midiNote) return a.midiNote < b.midiNote;
            if (a.articulation != b.articulation) return static_cast<int>(a.articulation) < static_cast<int>(b.articulation);
            if (a.velocityMin != b.velocityMin) return a.velocityMin < b.velocityMin;
            if (a.mic != b.mic) return static_cast<int>(a.mic) < static_cast<int>(b.mic);
            return a.roundRobin < b.roundRobin;
        });
        return result;
    }

    static std::map<int, std::vector<KontaktSampleRef>> groupByNote(
        const std::vector<KontaktSampleRef>& samples,
        bool sustainOnly = true)
    {
        std::map<int, std::vector<KontaktSampleRef>> groups;
        for (const auto& s : samples) {
            if (s.midiNote < 21 || s.midiNote > 108) continue;
            if (sustainOnly && s.articulation != KontaktArticulation::Sustain &&
                s.articulation != KontaktArticulation::Unknown)
                continue;
            groups[s.midiNote].push_back(s);
        }
        return groups;
    }

    static void mergeFilenameMetadata(
        std::vector<KontaktSampleRef>& mappedSamples,
        const std::vector<KontaktSampleRef>& filenameSamples,
        const std::function<void(size_t, size_t, const std::string&)>& progress = {}) {
        const auto pathKey = [](const std::string& value) {
            std::error_code error;
            auto normalized = std::filesystem::weakly_canonical(
                std::filesystem::u8path(value), error);
            if (error)
                normalized = std::filesystem::u8path(value).lexically_normal();
            const auto path8 = normalized.generic_u8string();
            std::string key(reinterpret_cast<const char*>(path8.data()),
                            path8.size());
            for (char& ch : key) {
                if (ch == '\\')
                    ch = '/';
                ch = static_cast<char>(
                    std::tolower(static_cast<unsigned char>(ch)));
            }
            return key;
        };

        // A single sample path may be referenced by many SFZ regions. Apply
        // filename annotations to every matching region without collapsing
        // distinct keys, velocity zones, groups, or round-robin Takes.
        std::unordered_map<std::string, std::vector<size_t>> mappedByPath;
        mappedByPath.reserve(mappedSamples.size() + filenameSamples.size());
        const size_t total = mappedSamples.size() + filenameSamples.size();
        size_t processed = 0;
        for (size_t i = 0; i < mappedSamples.size(); ++i) {
            mappedByPath[pathKey(mappedSamples[i].path)].push_back(i);
            ++processed;
            if (progress)
                progress(processed, total, mappedSamples[i].path);
        }

        for (const auto& filename : filenameSamples) {
            const std::string key = pathKey(filename.path);
            ++processed;
            if (progress)
                progress(processed, total, filename.path);
            const auto found = mappedByPath.find(key);
            if (found == mappedByPath.end()) {
                const size_t newIndex = mappedSamples.size();
                mappedSamples.push_back(filename);
                mappedByPath[key].push_back(newIndex);
                continue;
            }

            for (const size_t index : found->second) {
                auto& mapped = mappedSamples[index];
                if (!mapped.hasExplicitVelocityMapping &&
                    !mapped.hasVelocityHint && filename.hasVelocityHint) {
                    mapped.velocityMin = filename.velocityMin;
                    mapped.velocityMax = filename.velocityMax;
                    mapped.midiVelocityMin = filename.midiVelocityMin;
                    mapped.midiVelocityMax = filename.midiVelocityMax;
                    mapped.velocityRangeKnown = filename.velocityRangeKnown;
                    mapped.hasVelocityHint = true;
                }
                if (mapped.mic == KontaktMicPosition::Unknown &&
                    filename.mic != KontaktMicPosition::Unknown)
                    mapped.mic = filename.mic;
                if (mapped.micName.empty()) mapped.micName = filename.micName;
                if (mapped.micType.empty()) mapped.micType = filename.micType;
                if (mapped.micPositionName.empty())
                    mapped.micPositionName = filename.micPositionName;
                if (mapped.micOrientation.empty())
                    mapped.micOrientation = filename.micOrientation;
                if (mapped.micDistanceMeters <= 0.0f &&
                    filename.micDistanceMeters > 0.0f)
                    mapped.micDistanceMeters = filename.micDistanceMeters;
                if (!mapped.micDirectionMeasured &&
                    filename.micDirectionMeasured) {
                    mapped.micAzimuthDegrees = filename.micAzimuthDegrees;
                    mapped.micElevationDegrees = filename.micElevationDegrees;
                    mapped.micDirectionMeasured = true;
                }
                if (std::abs(mapped.explicitMicDelayMs) <= 1.0e-6f)
                    mapped.explicitMicDelayMs = filename.explicitMicDelayMs;
                if (!mapped.hasArticulationMapping &&
                    filename.articulation != KontaktArticulation::Unknown &&
                    filename.articulation != KontaktArticulation::Sustain)
                    mapped.articulation = filename.articulation;
                if (!filename.rawName.empty() &&
                    mapped.rawName.find(filename.rawName) == std::string::npos)
                    mapped.rawName += " " + filename.rawName;
                if (mapped.takeId.empty())
                    mapped.takeId = filename.takeId;
            }
        }
    }

    // Prefer Close/Player mic for analysis when multiple mics exist
    static std::vector<KontaktSampleRef> preferPrimaryMic(
        const std::vector<KontaktSampleRef>& noteSamples)
    {
        std::vector<KontaktSampleRef> close, player, other;
        for (const auto& s : noteSamples) {
            if (s.mic == KontaktMicPosition::Close) close.push_back(s);
            else if (s.mic == KontaktMicPosition::Player) player.push_back(s);
            else other.push_back(s);
        }
        if (!close.empty()) return close;
        if (!player.empty()) return player;
        return noteSamples;
    }

    static void normalizeVelocityLayers(std::vector<KontaktSampleRef>& noteSamples) {
        if (noteSamples.size() <= 1) return;
        std::vector<float> centers;
        for (const auto& s : noteSamples)
            centers.push_back(0.5f * (s.velocityMin + s.velocityMax));
        std::sort(centers.begin(), centers.end());
        centers.erase(std::unique(centers.begin(), centers.end(),
            [](float a, float b) { return std::abs(a - b) < 0.015f; }), centers.end());
        if (centers.size() <= 1) return;

        for (auto& s : noteSamples) {
            float c = 0.5f * (s.velocityMin + s.velocityMax);
            size_t idx = 0;
            float best = 1e9f;
            for (size_t i = 0; i < centers.size(); ++i) {
                float d = std::abs(centers[i] - c);
                if (d < best) { best = d; idx = i; }
            }
            float lo = (idx == 0) ? 0.0f : 0.5f * (centers[idx - 1] + centers[idx]);
            float hi = (idx + 1 >= centers.size()) ? 1.0f : 0.5f * (centers[idx] + centers[idx + 1]);
            s.velocityMin = lo;
            s.velocityMax = hi;
        }
    }

    // Parse microphone annotations from a SFZ opcode set or a filename/folder.
    // Tokens are deliberately conservative: unknown values stay blank instead
    // of being converted into fabricated mic-placement metadata.
    static bool isTokenSeparator(unsigned char c) noexcept {
        return !std::isalnum(c);
    }

    static bool parseNumberAfter(const std::string& text,
                                 size_t position,
                                 const char* suffix,
                                 float minimum,
                                 float maximum,
                                 float& output,
                                 bool allowNegative = false) {
        while (position < text.size() &&
               (text[position] == '_' || text[position] == '=' ||
                text[position] == ' ' ||
                (!allowNegative && text[position] == '-')))
            ++position;
        if (position >= text.size())
            return false;

        const char* begin = text.c_str() + position;
        char* end = nullptr;
        const float value = std::strtof(begin, &end);
        if (end == begin || !std::isfinite(value) ||
            value < minimum || value > maximum)
            return false;

        size_t suffixPosition = static_cast<size_t>(end - text.c_str());
        while (suffixPosition < text.size() && text[suffixPosition] == ' ')
            ++suffixPosition;
        const size_t suffixLength = std::char_traits<char>::length(suffix);
        if (suffixPosition + suffixLength > text.size() ||
            text.compare(suffixPosition, suffixLength, suffix) != 0)
            return false;
        const size_t afterSuffix = suffixPosition + suffixLength;
        if (afterSuffix < text.size() &&
            !isTokenSeparator(static_cast<unsigned char>(text[afterSuffix])))
            return false;
        output = value;
        return true;
    }

    static bool findAnnotatedFloat(const std::string& text,
                                   const char* const* prefixes,
                                   size_t prefixCount,
                                   const char* suffix,
                                   float minimum,
                                   float maximum,
                                   float& output,
                                   bool allowNegative = false) {
        for (size_t prefixIndex = 0; prefixIndex < prefixCount; ++prefixIndex) {
            const std::string prefix = prefixes[prefixIndex];
            size_t position = 0;
            while ((position = text.find(prefix, position)) != std::string::npos) {
                const bool leftBoundary = position == 0 ||
                    isTokenSeparator(static_cast<unsigned char>(text[position - 1]));
                if (leftBoundary &&
                    parseNumberAfter(text, position + prefix.size(), suffix,
                                     minimum, maximum, output, allowNegative))
                    return true;
                ++position;
            }
        }
        return false;
    }

    static bool parseUnsignedAt(const std::string& text,
                                size_t position,
                                size_t maximumDigits,
                                int& value,
                                size_t& endPosition) {
        while (position < text.size() &&
               (text[position] == '_' || text[position] == '-' ||
                text[position] == '=' || text[position] == ' '))
            ++position;
        const size_t start = position;
        unsigned int parsed = 0;
        while (position < text.size() &&
               std::isdigit(static_cast<unsigned char>(text[position])) &&
               position - start < maximumDigits) {
            parsed = parsed * 10u +
                static_cast<unsigned int>(text[position] - '0');
            ++position;
        }
        if (position == start ||
            (position < text.size() &&
             std::isdigit(static_cast<unsigned char>(text[position]))))
            return false;
        if (position < text.size() &&
            !isTokenSeparator(static_cast<unsigned char>(text[position])))
            return false;
        value = static_cast<int>(parsed);
        endPosition = position;
        return true;
    }

    static bool findNamedInteger(const std::string& text,
                                 const char* const* prefixes,
                                 size_t prefixCount,
                                 size_t maximumDigits,
                                 int& value) {
        for (size_t prefixIndex = 0; prefixIndex < prefixCount; ++prefixIndex) {
            const std::string prefix = prefixes[prefixIndex];
            size_t position = 0;
            while ((position = text.find(prefix, position)) != std::string::npos) {
                const bool leftBoundary = position == 0 ||
                    isTokenSeparator(static_cast<unsigned char>(text[position - 1]));
                size_t end = 0;
                if (leftBoundary &&
                    parseUnsignedAt(text, position + prefix.size(),
                                    maximumDigits, value, end))
                    return true;
                ++position;
            }
        }
        return false;
    }

    static void inferMicMetadata(KontaktSampleRef& ref,
                                 const std::string& context) {
        const std::string low = toLower(context);
        const auto has = [&](const char* token) {
            return low.find(token) != std::string::npos;
        };

        if (ref.mic == KontaktMicPosition::Unknown) {
            if (has("close") || has("spot") || has("near")) {
                ref.mic = KontaktMicPosition::Close;
                if (ref.micPositionName.empty()) ref.micPositionName = "Close";
            } else if (has("player") || has("performer") || has("bench")) {
                ref.mic = KontaktMicPosition::Player;
                if (ref.micPositionName.empty()) ref.micPositionName = "Player";
            } else if (has("ambient") || has("far") || has("overhead")) {
                ref.mic = KontaktMicPosition::Ambient;
                if (ref.micPositionName.empty()) ref.micPositionName = "Ambient";
            } else if (has("room") || has("hall") || has("space")) {
                ref.mic = KontaktMicPosition::Room;
                if (ref.micPositionName.empty()) ref.micPositionName = "Room";
            } else if (has("mid") || has("medium")) {
                ref.mic = KontaktMicPosition::Medium;
                if (ref.micPositionName.empty()) ref.micPositionName = "Medium";
            }
        }

        static constexpr const char* micTypes[] = {
            "neumann", "schoeps", "dpa", "earthworks", "akg",
            "sennheiser", "shure", "telefunken", "lewy", "ribbon",
            "condenser", "dynamic", "electret", "tube", "contact"
        };
        if (ref.micType.empty()) {
            for (const char* type : micTypes) {
                if (has(type)) {
                    ref.micType = type;
                    break;
                }
            }
        }

        // "up"/"down" alone are excluded to avoid confusing pedal event labels
        // with microphone orientation. Use upward/downward or explicit angles.
        static constexpr const char* orientations[] = {
            "omni", "supercardioid", "hypercardioid", "cardioid",
            "figure8", "fig-8", "fig8", "bidirectional",
            "front", "rear", "upward", "downward"
        };
        if (ref.micOrientation.empty()) {
            for (const char* orientation : orientations) {
                if (has(orientation)) {
                    ref.micOrientation = orientation;
                    break;
                }
            }
        }

        float annotated = 0.0f;
        static constexpr const char* distancePrefixes[] = {
            "micdist", "distance", "dist"
        };
        if (ref.micDistanceMeters <= 0.0f) {
            if (findAnnotatedFloat(low, distancePrefixes,
                    std::size(distancePrefixes), "mm", 0.001f, 100000.0f, annotated))
                ref.micDistanceMeters = annotated * 0.001f;
            else if (findAnnotatedFloat(low, distancePrefixes,
                    std::size(distancePrefixes), "cm", 0.001f, 10000.0f, annotated))
                ref.micDistanceMeters = annotated * 0.01f;
            else if (findAnnotatedFloat(low, distancePrefixes,
                    std::size(distancePrefixes), "m", 0.001f, 100.0f, annotated))
                ref.micDistanceMeters = annotated;
        }

        static constexpr const char* delayPrefixes[] = {"micdelay", "delay"};
        if (std::abs(ref.explicitMicDelayMs) <= 1.0e-6f &&
            findAnnotatedFloat(low, delayPrefixes, std::size(delayPrefixes),
                               "ms", -500.0f, 500.0f, annotated, true))
            ref.explicitMicDelayMs = annotated;

        static constexpr const char* azimuthPrefixes[] = {
            "azimuth", "az", "angle"
        };
        static constexpr const char* elevationPrefixes[] = {
            "elevation", "elev", "el"
        };
        bool directionMeasured = ref.micDirectionMeasured;
        if (findAnnotatedFloat(low, azimuthPrefixes,
                               std::size(azimuthPrefixes), "deg",
                               -360.0f, 360.0f, annotated, true)) {
            ref.micAzimuthDegrees = annotated;
            directionMeasured = true;
        }
        if (findAnnotatedFloat(low, elevationPrefixes,
                               std::size(elevationPrefixes), "deg",
                               -90.0f, 90.0f, annotated, true)) {
            ref.micElevationDegrees = annotated;
            directionMeasured = true;
        }
        ref.micDirectionMeasured = directionMeasured;

        if (ref.micName.empty() && !ref.micType.empty()) {
            ref.micName = ref.micPositionName.empty()
                ? ref.micType : ref.micPositionName + " " + ref.micType;
        }
    }

    static void setMidiVelocityRange(KontaktSampleRef& ref) noexcept {
        ref.midiVelocityMin = std::clamp(
            static_cast<int>(std::lround(ref.velocityMin * 127.0f)), 1, 127);
        ref.midiVelocityMax = std::clamp(
            static_cast<int>(std::lround(ref.velocityMax * 127.0f)), 1, 127);
        if (ref.midiVelocityMax < ref.midiVelocityMin)
            std::swap(ref.midiVelocityMin, ref.midiVelocityMax);
    }

    // Collect release / pedal samples separately for future mechanical noise modeling
    static std::vector<KontaktSampleRef> filterArticulation(
        const std::vector<KontaktSampleRef>& samples,
        KontaktArticulation art)
    {
        std::vector<KontaktSampleRef> out;
        for (const auto& s : samples)
            if (s.articulation == art) out.push_back(s);
        return out;
    }

private:
    static std::vector<std::string> collectWavsRecursive(const std::string& root) {
        // Keep Windows and POSIX discovery identical and UTF-8 safe. The
        // shared loader returns only formats that it can actually decode.
        return WavLoader::findAudioFiles(root);
    }

    static bool endsWith(const std::string& s, const std::string& suffix) {
        return s.size() >= suffix.size() &&
               s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
    }

    static std::string toLower(std::string s) {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }

    static KontaktSampleRef parsePath(const std::string& path) {
        KontaktSampleRef ref;
        ref.path = path;
        const size_t slash = path.find_last_of("/\\");
        std::string name = slash == std::string::npos
            ? path : path.substr(slash + 1);
        ref.rawName = name;
        const size_t dot = name.find_last_of('.');
        if (dot != std::string::npos)
            name.resize(dot);

        const std::string lowerName = toLower(name);
        const std::string lowerPath = toLower(path);
        ref.midiNote = detectMidiNote(name, path);
        ref.articulation = detectArticulation(lowerName, lowerPath);
        // In piano sample libraries, PedalOff / PedalOn commonly identifies
        // the sustain-pedal condition under which a note was recorded. It is
        // not a standalone pedal movement when the same file has a pitched
        // key mapping. Keep that sample in the playable sustain map.
        if (ref.midiNote >= 21 && ref.midiNote <= 108 &&
            (lowerPath.find("pedaloff") != std::string::npos ||
             lowerPath.find("pedalon") != std::string::npos) &&
            (ref.articulation == KontaktArticulation::Pedal ||
             ref.articulation == KontaktArticulation::PedalDown ||
             ref.articulation == KontaktArticulation::PedalUp)) {
            ref.articulation = KontaktArticulation::Unknown;
        }
        inferMicMetadata(ref, lowerPath);
        detectVelocity(lowerName, ref);
        setMidiVelocityRange(ref);

        static constexpr const char* rrPrefixes[] = {
            "roundrobin", "round", "cycle", "take", "alt", "rr"
        };
        int parsed = 0;
        if (findNamedInteger(lowerName, rrPrefixes,
                             std::size(rrPrefixes), 2, parsed))
            ref.roundRobin = std::clamp(parsed, 0, 99);

        static constexpr const char* groupPrefixes[] = {"group", "grp"};
        if (findNamedInteger(lowerName, groupPrefixes,
                             std::size(groupPrefixes), 3, parsed))
            ref.groupId = std::clamp(parsed, 0, 999);

        ref.takeId = name + "#group" + std::to_string(ref.groupId) +
            "#rr" + std::to_string(ref.roundRobin) + "#vel" +
            std::to_string(ref.midiVelocityMin) + "-" +
            std::to_string(ref.midiVelocityMax);

        if (ref.midiNote < 0 && slash != std::string::npos) {
            const std::string parent = path.substr(0, slash);
            const size_t parentSlash = parent.find_last_of("/\\");
            const std::string folder = parentSlash == std::string::npos
                ? parent : parent.substr(parentSlash + 1);
            const int folderNote = detectMidiNote(folder, folder);
            if (folderNote >= 21)
                ref.midiNote = folderNote;
        }

        const bool pitched = ref.midiNote >= 21 && ref.midiNote <= 108;
        const bool event = ref.articulation != KontaktArticulation::Unknown &&
                           ref.articulation != KontaktArticulation::Sustain;
        ref.valid = pitched || event;
        return ref;
    }

    static int detectMidiNote(const std::string& name,
                              const std::string& fullPath) {
        // Parse an actual musical note token before considering standalone
        // numeric MIDI labels. Underscores and punctuation delimit tokens.
        for (size_t i = 0; i < name.size(); ++i) {
            const unsigned char c = static_cast<unsigned char>(name[i]);
            if (!std::isalpha(c))
                continue;
            const char note = static_cast<char>(std::toupper(c));
            if (note < 'A' || note > 'G')
                continue;
            if (i > 0 && std::isalnum(
                    static_cast<unsigned char>(name[i - 1])))
                continue;

            size_t position = i + 1;
            char accidental = '\0';
            if (position < name.size() &&
                (name[position] == '#' || name[position] == 'b'))
                accidental = name[position++];
            bool negativeOctave = false;
            if (position < name.size() && name[position] == '-') {
                negativeOctave = true;
                ++position;
            }
            if (position >= name.size() ||
                !std::isdigit(static_cast<unsigned char>(name[position])))
                continue;
            const int octaveDigit = name[position++] - '0';
            if (position < name.size() &&
                std::isdigit(static_cast<unsigned char>(name[position])))
                continue;
            if (position < name.size() &&
                std::isalnum(static_cast<unsigned char>(name[position])))
                continue;

            const int octave = negativeOctave ? -octaveDigit : octaveDigit;
            int semitone = 0;
            switch (note) {
                case 'C': semitone = 0; break;
                case 'D': semitone = 2; break;
                case 'E': semitone = 4; break;
                case 'F': semitone = 5; break;
                case 'G': semitone = 7; break;
                case 'A': semitone = 9; break;
                case 'B': semitone = 11; break;
            }
            if (accidental == '#') ++semitone;
            if (accidental == 'b') --semitone;
            const int midi = (octave + 1) * 12 + semitone;
            if (midi >= 21 && midi <= 108)
                return midi;
        }

        static constexpr const char* keyPrefixes[] = {"key"};
        int midi = 0;
        if (findNamedInteger(name, keyPrefixes, std::size(keyPrefixes),
                             3, midi) &&
            midi >= 21 && midi <= 108)
            return midi;

        // Some piano libraries use a one-based key index in filenames
        // instead of a pitch token or MIDI number: 01=A0, ..., 88=C8.
        // Accept that convention only when the containing path identifies a
        // piano library, and only for a numeric prefix followed by a delimiter.
        const std::string lowerFullPath = toLower(fullPath);
        if (lowerFullPath.find("piano") != std::string::npos) {
            size_t prefixEnd = 0;
            while (prefixEnd < name.size() &&
                   std::isdigit(static_cast<unsigned char>(name[prefixEnd])))
                ++prefixEnd;
            const bool delimitedPrefix = prefixEnd > 0 &&
                prefixEnd <= 2 && prefixEnd < name.size() &&
                (name[prefixEnd] == '-' || name[prefixEnd] == '_' ||
                 std::isspace(static_cast<unsigned char>(name[prefixEnd])));
            if (delimitedPrefix) {
                int keyIndex = 0;
                const auto parsedIndex = std::from_chars(
                    name.data(), name.data() + prefixEnd, keyIndex);
                if (parsedIndex.ec == std::errc{} &&
                    parsedIndex.ptr == name.data() + prefixEnd &&
                    keyIndex >= 1 && keyIndex <= 88)
                    return 20 + keyIndex;
            }
        }

        static constexpr const char* ignoredPrefixes[] = {
            "velocity", "velo", "vel", "round", "rr", "take", "alt",
            "cycle", "group", "grp", "dist", "distance", "micdist",
            "azimuth", "elevation", "az", "el", "delay"
        };
        for (size_t i = 0; i < name.size();) {
            if (!std::isdigit(static_cast<unsigned char>(name[i]))) {
                ++i;
                continue;
            }
            const size_t begin = i;
            while (i < name.size() &&
                   std::isdigit(static_cast<unsigned char>(name[i])))
                ++i;
            const size_t digits = i - begin;
            const bool leftBoundary = begin == 0 ||
                isTokenSeparator(static_cast<unsigned char>(name[begin - 1]));
            const bool rightBoundary = i == name.size() ||
                isTokenSeparator(static_cast<unsigned char>(name[i]));
            if (!leftBoundary || !rightBoundary || digits < 2 || digits > 3)
                continue;

            const size_t contextStart = begin > 16 ? begin - 16 : 0;
            const std::string context = toLower(
                name.substr(contextStart, begin - contextStart));
            bool ignored = false;
            for (const char* prefix : ignoredPrefixes) {
                if (context.find(prefix) != std::string::npos) {
                    ignored = true;
                    break;
                }
            }
            if (ignored)
                continue;

            try {
                const int value = std::stoi(name.substr(begin, digits));
                if (value >= 21 && value <= 108)
                    return value;
            } catch (...) {
                // Keep scanning other delimited numeric tokens.
            }
        }
        return -1;
    }

    static void detectVelocity(const std::string& lowerName,
                                KontaktSampleRef& ref) {
        ref.velocityRangeKnown = false;
        ref.hasVelocityHint = false;
        ref.velocityMin = 0.0f;
        ref.velocityMax = 1.0f;
        ref.midiVelocityMin = 1;
        ref.midiVelocityMax = 127;

        static constexpr const char* velocityPrefixes[] = {
            "velocity", "velo", "vel"
        };
        for (const char* prefix : velocityPrefixes) {
            size_t position = 0;
            const std::string tag = prefix;
            while ((position = lowerName.find(tag, position)) != std::string::npos) {
                const bool leftBoundary = position == 0 ||
                    isTokenSeparator(static_cast<unsigned char>(lowerName[position - 1]));
                int first = 0;
                size_t end = 0;
                if (leftBoundary && parseUnsignedAt(
                        lowerName, position + tag.size(), 3, first, end) &&
                    first >= 1 && first <= 127) {
                    size_t rangePosition = end;
                    while (rangePosition < lowerName.size() &&
                           (lowerName[rangePosition] == '_' ||
                            lowerName[rangePosition] == '-'))
                        ++rangePosition;
                    if (rangePosition > end) {
                        int second = 0;
                        size_t rangeEnd = 0;
                        if (parseUnsignedAt(lowerName, rangePosition, 3,
                                            second, rangeEnd) &&
                            second >= first && second <= 127) {
                            ref.midiVelocityMin = first;
                            ref.midiVelocityMax = second;
                            ref.velocityMin = first / 127.0f;
                            ref.velocityMax = second / 127.0f;
                            ref.velocityRangeKnown = true;
                            ref.hasVelocityHint = true;
                            return;
                        }
                    }
                    ref.midiVelocityMin = first;
                    ref.midiVelocityMax = first;
                    ref.velocityMin = first / 127.0f;
                    ref.velocityMax = ref.velocityMin;
                    ref.velocityRangeKnown = true;
                    ref.hasVelocityHint = true;
                    return;
                }
                ++position;
            }
        }

        // Compact vNN tags are unambiguous for 17..127; v01..v16 are kept as
        // descriptive legacy layers unless written as v001..v016.
        size_t position = 0;
        while ((position = lowerName.find('v', position)) != std::string::npos) {
            const bool leftBoundary = position == 0 ||
                isTokenSeparator(static_cast<unsigned char>(lowerName[position - 1]));
            int velocity = 0;
            size_t end = 0;
            if (leftBoundary && parseUnsignedAt(lowerName, position + 1,
                                                3, velocity, end) &&
                velocity >= 1 && velocity <= 127) {
                size_t digitsStart = position + 1;
                while (digitsStart < lowerName.size() &&
                       (lowerName[digitsStart] == '_' ||
                        lowerName[digitsStart] == '-'))
                    ++digitsStart;
                size_t actualEnd = digitsStart;
                while (actualEnd < lowerName.size() &&
                       std::isdigit(static_cast<unsigned char>(lowerName[actualEnd])))
                    ++actualEnd;
                const size_t digitCount = actualEnd - digitsStart;
                const bool exact = velocity >= 17 ||
                    (digitCount == 3 && lowerName[digitsStart] == '0');
                if (exact) {
                    ref.midiVelocityMin = velocity;
                    ref.midiVelocityMax = velocity;
                    ref.velocityMin = velocity / 127.0f;
                    ref.velocityMax = ref.velocityMin;
                    ref.velocityRangeKnown = true;
                    ref.hasVelocityHint = true;
                    return;
                }
                constexpr int legacyLayerCount = 8;
                const int layer = std::min(velocity, legacyLayerCount);
                ref.velocityMin = static_cast<float>(layer - 1) /
                                  legacyLayerCount;
                ref.velocityMax = static_cast<float>(layer) /
                                  legacyLayerCount;
                return;
            }
            ++position;
        }

        struct DynamicRange {
            const char* tag;
            float low;
            float high;
        };
        static constexpr DynamicRange dynamics[] = {
            {"pppp", 0.00f, 0.10f}, {"ppp", 0.00f, 0.18f},
            {"pp", 0.08f, 0.28f}, {"mp", 0.30f, 0.55f},
            {"mf", 0.45f, 0.70f}, {"fff", 0.85f, 1.00f},
            {"ff", 0.75f, 0.95f}, {"f", 0.60f, 0.85f},
            {"p", 0.15f, 0.40f}, {"softest", 0.00f, 0.12f},
            {"soft", 0.00f, 0.30f}, {"medium", 0.35f, 0.65f},
            {"med", 0.35f, 0.65f}, {"hard", 0.70f, 1.00f},
            {"loud", 0.70f, 1.00f}
        };
        for (const auto& dynamic : dynamics) {
            const std::string tag = dynamic.tag;
            size_t found = lowerName.find(tag);
            while (found != std::string::npos) {
                const bool leftBoundary = found == 0 ||
                    isTokenSeparator(static_cast<unsigned char>(lowerName[found - 1]));
                const size_t after = found + tag.size();
                const bool rightBoundary = after == lowerName.size() ||
                    isTokenSeparator(static_cast<unsigned char>(lowerName[after]));
                if (leftBoundary && rightBoundary) {
                    ref.velocityMin = dynamic.low;
                    ref.velocityMax = dynamic.high;
                    return;
                }
                found = lowerName.find(tag, found + 1);
            }
        }

        // Legacy layer_NN metadata affects only the analysis weighting, never
        // the integer MIDI coverage map.
        static constexpr const char* layerPrefixes[] = {"layer"};
        int layer = 0;
        if (findNamedInteger(lowerName, layerPrefixes,
                             std::size(layerPrefixes), 2, layer) &&
            layer >= 1 && layer <= 8) {
            constexpr float step = 1.0f / 8.0f;
            ref.velocityMin = (layer - 1) * step;
            ref.velocityMax = layer * step;
        }
    }

    static KontaktArticulation detectArticulation(const std::string& lowerName, const std::string& lowerPath) {
        auto has = [&](const char* t) {
            return lowerName.find(t) != std::string::npos || lowerPath.find(t) != std::string::npos;
        };
        if (has("pedal_down") || has("pedaldown") || has("pedal_on"))
            return KontaktArticulation::PedalDown;
        if (has("pedal_up") || has("pedalup") || has("pedal_off"))
            return KontaktArticulation::PedalUp;
        if (has("damper") || has("sustain_pedal") || has("damp"))
            return KontaktArticulation::Damper;
        if (has("hammer") || has("mallet"))
            return KontaktArticulation::Hammer;
        if (has("action") || has("escapement") || has("let_off"))
            return KontaktArticulation::Action;
        if (has("keypress") || has("key_press") || has("key-down") ||
            has("keydown") || has("noteon"))
            return KontaktArticulation::KeyPress;
        if (has("keyrelease") || has("key_release") || has("key-up") ||
            has("keyup") || has("noteoff"))
            return KontaktArticulation::KeyRelease;
        if (has("release") || has("keyoff") || has("key-off") || has("rel_"))
            return KontaktArticulation::Release;
        if (has("staccato") || has("stacc") || has("short"))
            return KontaktArticulation::Staccato;
        if (has("softpedal") || has("una_corda") || has("unacorda"))
            return KontaktArticulation::SoftPedal;
        if (has("pedal") || has("sustain_pedal") || has("damper"))
            return KontaktArticulation::Pedal;
        if (has("harmonic") || has("harmonics"))
            return KontaktArticulation::Harmonic;
        if (has("noise") || has("mech") || has("mechanical") || has("hammer_noise")
            || has("action") || has("thump") || has("knock"))
            return KontaktArticulation::Noise;
        if (has("sustain") || has("sus_") || has("long"))
            return KontaktArticulation::Sustain;
        return KontaktArticulation::Unknown;
    }

    static KontaktMicPosition detectMic(const std::string& lowerName, const std::string& lowerPath) {
        auto has = [&](const char* t) {
            return lowerName.find(t) != std::string::npos || lowerPath.find(t) != std::string::npos;
        };
        if (has("close") || has("spot") || has("ab_close") || has("mics_close"))
            return KontaktMicPosition::Close;
        if (has("player") || has("performer"))
            return KontaktMicPosition::Player;
        if (has("medium") || has("mid_") || has("midmic"))
            return KontaktMicPosition::Medium;
        if (has("room") || has("hall") || has("space"))
            return KontaktMicPosition::Room;
        if (has("ambient") || has("amb_") || has("far"))
            return KontaktMicPosition::Ambient;
        return KontaktMicPosition::Unknown;
    }
};

} // namespace sfs
