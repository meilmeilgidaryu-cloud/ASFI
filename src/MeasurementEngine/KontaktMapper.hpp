#pragma once

#include "Core/Types.hpp"
#include "WavLoader.hpp"
#include <string>
#include <vector>
#include <map>
#include <set>
#include <regex>
#include <algorithm>
#include <cctype>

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

struct KontaktSampleRef {
    std::string path;
    int midiNote = -1;
    float velocityMin = 0.0f;
    float velocityMax = 1.0f;
    int roundRobin = 0;
    int groupId = 0;
    int midiVelocityMin = 1;
    int midiVelocityMax = 127;
    bool velocityRangeKnown = false;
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
    // Parse one sample path without scanning a directory. This is also
    // useful to importers that already have a manifest of audio files.
    static KontaktSampleRef parseSamplePath(const std::string& path) {
        return parsePath(path);
    }

    static std::vector<KontaktSampleRef> scanLibrary(const std::string& rootDir) {
        std::vector<KontaktSampleRef> result;
        auto wavs = collectWavsRecursive(rootDir);
        for (const auto& path : wavs) {
            auto ref = parsePath(path);
            if (ref.valid) result.push_back(ref);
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
    static void inferMicMetadata(KontaktSampleRef& ref,
                                 const std::string& context) {
        const std::string low = toLower(context);
        const auto has = [&](const char* token) {
            return low.find(token) != std::string::npos;
        };

        if (has("close") || has("spot") || has("near")) {
            ref.mic = KontaktMicPosition::Close;
            if (ref.micPositionName.empty())
                ref.micPositionName = "Close";
        } else if (has("player") || has("performer") || has("bench")) {
            ref.mic = KontaktMicPosition::Player;
            if (ref.micPositionName.empty())
                ref.micPositionName = "Player";
        } else if (has("ambient") || has("far") || has("overhead")) {
            ref.mic = KontaktMicPosition::Ambient;
            if (ref.micPositionName.empty())
                ref.micPositionName = "Ambient";
        } else if (has("room") || has("hall") || has("space")) {
            ref.mic = KontaktMicPosition::Room;
            if (ref.micPositionName.empty())
                ref.micPositionName = "Room";
        } else if (has("mid") || has("medium")) {
            ref.mic = KontaktMicPosition::Medium;
            if (ref.micPositionName.empty())
                ref.micPositionName = "Medium";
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

        static constexpr const char* orientations[] = {
            "omni", "supercardioid", "hypercardioid", "cardioid",
            "figure8", "fig-8", "fig8", "bidirectional",
            "front", "rear", "upward", "downward", "up", "down"
        };
        if (ref.micOrientation.empty()) {
            for (const char* orientation : orientations) {
                if (has(orientation)) {
                    ref.micOrientation = orientation;
                    break;
                }
            }
        }

        // Distance annotations such as dist_25cm, distance-1.2m or
        // micdist=450mm. No distance is inferred from a vague "close/room".
        static const std::regex distanceRegex(
            R"((?:micdist|distance|dist)[_\-= ]?(\d+(?:\.\d+)?)(mm|cm|m))",
            std::regex::icase);
        std::smatch distanceMatch;
        if (ref.micDistanceMeters <= 0.0f &&
            std::regex_search(low, distanceMatch, distanceRegex)) {
            try {
                float distance = std::stof(distanceMatch[1].str());
                const std::string unit = distanceMatch[2].str();
                if (unit == "mm") distance *= 0.001f;
                else if (unit == "cm") distance *= 0.01f;
                if (std::isfinite(distance) && distance > 0.0f &&
                    distance <= 100.0f)
                    ref.micDistanceMeters = distance;
            } catch (...) {
                ref.micDistanceMeters = -1.0f;
            }
        }

        static const std::regex delayRegex(
            R"((?:micdelay|delay)[_\-= ]?(-?\d+(?:\.\d+)?)ms)",
            std::regex::icase);
        std::smatch delayMatch;
        if (std::abs(ref.explicitMicDelayMs) <= 1.0e-6f &&
            std::regex_search(low, delayMatch, delayRegex)) {
            try {
                const float delay = std::stof(delayMatch[1].str());
                if (std::isfinite(delay) && std::abs(delay) <= 500.0f)
                    ref.explicitMicDelayMs = delay;
            } catch (...) {
                ref.explicitMicDelayMs = 0.0f;
            }
        }

        static const std::regex azimuthRegex(
            R"((?:mic)?(?:azimuth|az|angle)[_\-= ]?(-?\d+(?:\.\d+)?)deg)",
            std::regex::icase);
        std::smatch azimuthMatch;
        if (!ref.micDirectionMeasured &&
            std::regex_search(low, azimuthMatch, azimuthRegex)) {
            try {
                const float angle = std::stof(azimuthMatch[1].str());
                if (std::isfinite(angle) && std::abs(angle) <= 360.0f) {
                    ref.micAzimuthDegrees = angle;
                    ref.micDirectionMeasured = true;
                }
            } catch (...) {
                ref.micAzimuthDegrees = 0.0f;
            }
        }

        static const std::regex elevationRegex(
            R"((?:mic)?(?:elevation|elev|el)[_\-= ]?(-?\d+(?:\.\d+)?)deg)",
            std::regex::icase);
        std::smatch elevationMatch;
        if (!ref.micDirectionMeasured &&
            std::regex_search(low, elevationMatch, elevationRegex)) {
            try {
                const float angle = std::stof(elevationMatch[1].str());
                if (std::isfinite(angle) && std::abs(angle) <= 90.0f) {
                    ref.micElevationDegrees = angle;
                    ref.micDirectionMeasured = true;
                }
            } catch (...) {
                ref.micElevationDegrees = 0.0f;
            }
        }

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

        size_t slash = path.find_last_of("/\\");
        std::string name = (slash == std::string::npos) ? path : path.substr(slash + 1);
        ref.rawName = name;
        size_t dot = name.find_last_of('.');
        if (dot != std::string::npos) name = name.substr(0, dot);

        std::string lowerName = toLower(name);
        std::string lowerPath = toLower(path);

        // ---- Articulation ----
        ref.articulation = detectArticulation(lowerName, lowerPath);

        // ---- Microphone identity / geometry annotations ----
        inferMicMetadata(ref, lowerPath);

        // ---- MIDI / Note ----
        ref.midiNote = detectMidiNote(name, path);

        // ---- Velocity ----
        detectVelocity(lowerName, ref);
        setMidiVelocityRange(ref);

        // ---- Round robin ----
        {
            std::regex re(R"((?:rr|round|take|alt|cycle)[_\-]?(\d{1,2})", std::regex::icase);
            std::smatch m;
            if (std::regex_search(name, m, re))
                ref.roundRobin = std::stoi(m[1].str());
        }
        {
            static const std::regex groupRegex(
                R"((?:group|grp)[_\-]?(\d{1,3}))", std::regex::icase);
            std::smatch groupMatch;
            if (std::regex_search(name, groupMatch, groupRegex)) {
                try {
                    ref.groupId = std::clamp(
                        std::stoi(groupMatch[1].str()), 0, 999);
                } catch (...) {
                    ref.groupId = 0;
                }
            }
        }
        ref.takeId = name + "#group" + std::to_string(ref.groupId) +
            "#rr" + std::to_string(ref.roundRobin) + "#vel" +
            std::to_string(ref.midiVelocityMin) + "-" +
            std::to_string(ref.midiVelocityMax);

        // ---- Event articulation ----

        // Folder note fallback
        if (ref.midiNote < 0 && slash != std::string::npos) {
            std::string parent = path.substr(0, slash);
            size_t s2 = parent.find_last_of("/\\");
            std::string folder = (s2 == std::string::npos) ? parent : parent.substr(s2 + 1);
            int n = detectMidiNote(folder, folder);
            if (n >= 21) ref.midiNote = n;
        }

        const bool hasPitchedNote =
            ref.midiNote >= 21 && ref.midiNote <= 108;
        const bool hasStandaloneEvent =
            ref.articulation != KontaktArticulation::Unknown &&
            ref.articulation != KontaktArticulation::Sustain;
        ref.valid = hasPitchedNote || hasStandaloneEvent;
        return ref;
    }

    static int detectMidiNote(const std::string& name,
                              const std::string& /*fullPath*/) {
        // A musical note token is more specific than the many other numbers
        // in common sample names (velocity, RR index, mic distance, etc.).
        {
            static const std::regex noteRegex(R"(([A-Ga-g])([#b]?)(-?[0-9]))");
            std::smatch match;
            if (std::regex_search(name, match, noteRegex)) {
                const char note = static_cast<char>(
                    std::toupper(static_cast<unsigned char>(match[1].str()[0])));
                const std::string accidental = match[2].str();
                const int octave = std::stoi(match[3].str());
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
                if (accidental == "#") ++semitone;
                if (accidental == "b") --semitone;
                const int midi = (octave + 1) * 12 + semitone;
                if (midi >= 21 && midi <= 108)
                    return midi;
            }
        }

        // Explicit key_XX tokens are MIDI numbers and should be preferred
        // to unlabelled numeric fields such as RR, velocity and mic distance.
        {
            static const std::regex keyRegex(
                R"(key[_\-]?(\d{1,3}))", std::regex::icase);
            std::smatch match;
            if (std::regex_search(name, match, keyRegex)) {
                const int midi = std::stoi(match[1].str());
                if (midi >= 21 && midi <= 108)
                    return midi;
            }
        }

        // Last-resort numeric note label for libraries whose naming convention
        // contains only a MIDI number and no musical note spelling.
        {
            static const std::regex midiRegex(
                R"((?:^|[^0-9])(0?(?:10[0-8]|[2-9][0-9]|1[0-9]{2}))(?:[^0-9]|$))");
            std::smatch match;
            if (std::regex_search(name, match, midiRegex)) {
                const int midi = std::stoi(match[1].str());
                if (midi >= 21 && midi <= 108)
                    return midi;
            }
        }
        return -1;
    }

    static void detectVelocity(const std::string& lowerName, KontaktSampleRef& ref) {
        ref.velocityRangeKnown = false;
        ref.velocityMin = 0.0f;
        ref.velocityMax = 1.0f;
        ref.midiVelocityMin = 1;
        ref.midiVelocityMax = 127;

        // An explicit SFZ-like filename range is authoritative:
        // vel_1-32, velocity01_032, or velo-40-72.
        {
            static const std::regex rangeRegex(
                R"((?:velocity|velo|vel)[_\-]?(\d{1,3})[_\-](\d{1,3}))");
            std::smatch match;
            if (std::regex_search(lowerName, match, rangeRegex)) {
                const int low = std::stoi(match[1].str());
                const int high = std::stoi(match[2].str());
                if (low >= 1 && high >= low && high <= 127) {
                    ref.midiVelocityMin = low;
                    ref.midiVelocityMax = high;
                    ref.velocityMin = low / 127.0f;
                    ref.velocityMax = high / 127.0f;
                    ref.velocityRangeKnown = true;
                    return;
                }
            }
        }

        // A numbered vel/velocity tag is an exact recorded MIDI velocity.
        // Keep it as one bucket; do not widen it to a guessed neighboring range.
        {
            static const std::regex exactRegex(
                R"((?:velocity|velo|vel)[_\-]?(\d{1,3})(?:[^0-9]|$))");
            std::smatch match;
            if (std::regex_search(lowerName, match, exactRegex)) {
                const int velocity = std::stoi(match[1].str());
                if (velocity >= 1 && velocity <= 127) {
                    ref.midiVelocityMin = velocity;
                    ref.midiVelocityMax = velocity;
                    ref.velocityMin = velocity / 127.0f;
                    ref.velocityMax = ref.velocityMin;
                    ref.velocityRangeKnown = true;
                    return;
                }
            }
        }

        // Short vNN tokens are common in sample libraries. Treat values
        // 17..127 as explicit MIDI velocities; v01..v16 remain legacy layer
        // labels unless zero-padded to three digits (v001..v016), which is
        // unambiguous and therefore also an exact MIDI velocity.
        {
            static const std::regex compactVelocityRegex(
                R"((?:^|[_\-\s])v(\d{1,3})(?:[_\-\s]|$))",
                std::regex::icase);
            std::smatch match;
            if (std::regex_search(lowerName, match, compactVelocityRegex)) {
                const std::string digits = match[1].str();
                const int velocity = std::stoi(digits);
                const bool zeroPaddedExact = digits.size() == 3 &&
                                             digits[0] == '0';
                if (velocity >= 1 && velocity <= 127 &&
                    (velocity >= 17 || zeroPaddedExact)) {
                    ref.midiVelocityMin = velocity;
                    ref.midiVelocityMax = velocity;
                    ref.velocityMin = velocity / 127.0f;
                    ref.velocityMax = ref.velocityMin;
                    ref.velocityRangeKnown = true;
                    return;
                }
            }
        }

        // Legacy v01..v16 and layer_NN labels are retained as descriptive sample
        // hints only. Their actual MIDI bounds depend on the library mapping,
        // so they must not be advertised as measured 1..127 coverage.
        {
            static const std::regex layerRegex(
                R"((?:^|[^a-z])v[_\-]?(\d{1,2})(?:[^0-9]|$))");
            std::smatch match;
            if (std::regex_search(lowerName, match, layerRegex)) {
                const int layer = std::stoi(match[1].str());
                if (layer >= 1 && layer <= 16) {
                    constexpr int layerCount = 8;
                    const float step = 1.0f / layerCount;
                    const int bounded = std::min(layer, layerCount);
                    ref.velocityMin = (bounded - 1) * step;
                    ref.velocityMax = bounded * step;
                }
            }
        }

        struct DynamicRange { const char* tag; float low; float high; };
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
            if (lowerName.find(dynamic.tag) != std::string::npos) {
                ref.velocityMin = dynamic.low;
                ref.velocityMax = dynamic.high;
                return;
            }
        }

        {
            static const std::regex layerRegex(R"(layer[_\-]?(\d{1,2}))");
            std::smatch match;
            if (std::regex_search(lowerName, match, layerRegex)) {
                const int layer = std::stoi(match[1].str());
                constexpr float step = 1.0f / 8.0f;
                if (layer >= 1 && layer <= 8) {
                    ref.velocityMin = (layer - 1) * step;
                    ref.velocityMax = layer * step;
                }
            }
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
