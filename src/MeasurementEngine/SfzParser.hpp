#pragma once

#include "KontaktMapper.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

namespace sfs {

// SFZ reader focused on the mapping opcodes required by measurement. It
// accepts normal multi-opcode lines and applies <control>/<global>/<group>
// inheritance to each <region>, rather than assuming one opcode per line.
class SfzParser {
public:
    // SFZ note opcodes accept either an integer MIDI note or a musical pitch
    // token such as A0, A#0, Db4, or C8. MIDI note 21 is A0 and 108 is C8.
    static bool parseMidiNoteValue(const std::string& text,
                                   int& midiNote) noexcept {
        size_t begin = 0;
        size_t end = text.size();
        while (begin < end &&
               std::isspace(static_cast<unsigned char>(text[begin])))
            ++begin;
        while (end > begin &&
               std::isspace(static_cast<unsigned char>(text[end - 1])))
            --end;
        if (begin == end)
            return false;

        const char* first = text.data() + begin;
        const char* last = text.data() + end;
        int numeric = -1;
        const auto integer = std::from_chars(first, last, numeric);
        if (integer.ec == std::errc{} && integer.ptr == last &&
            numeric >= 0 && numeric <= 127) {
            midiNote = numeric;
            return true;
        }

        const char letter = static_cast<char>(
            std::tolower(static_cast<unsigned char>(*first++)));
        int semitone = 0;
        switch (letter) {
            case 'c': semitone = 0; break;
            case 'd': semitone = 2; break;
            case 'e': semitone = 4; break;
            case 'f': semitone = 5; break;
            case 'g': semitone = 7; break;
            case 'a': semitone = 9; break;
            case 'b': semitone = 11; break;
            default: return false;
        }

        if (first < last && (*first == '#' || *first == 'b')) {
            semitone += *first == '#' ? 1 : -1;
            ++first;
        }
        if (first == last)
            return false;

        int octave = 0;
        const auto parsedOctave = std::from_chars(first, last, octave);
        if (parsedOctave.ec != std::errc{} || parsedOctave.ptr != last)
            return false;

        const int value = (octave + 1) * 12 + semitone;
        if (value < 0 || value > 127)
            return false;
        midiNote = value;
        return true;
    }

    static std::vector<KontaktSampleRef> parse(const std::string& sfzPath,
                                               const std::string& baseDir = "") {
        std::vector<KontaktSampleRef> result;
        std::ifstream input(std::filesystem::u8path(sfzPath));
        if (!input)
            return result;

        namespace fs = std::filesystem;
        const fs::path sourcePath = fs::u8path(sfzPath);
        fs::path sourceDirectory = sourcePath.parent_path();
        if (sourceDirectory.empty() && !baseDir.empty())
            sourceDirectory = fs::u8path(baseDir);
        if (sourceDirectory.empty())
            sourceDirectory = fs::path(".");

        using OpcodeMap = std::unordered_map<std::string, std::string>;
        OpcodeMap control;
        OpcodeMap global;
        OpcodeMap group;
        OpcodeMap region;
        enum class Scope { None, Control, Global, Group, Region };
        Scope scope = Scope::Control;
        bool inRegion = false;

        const auto parseInteger = [](const std::string& text, int& value) noexcept {
            if (text.empty())
                return false;
            const char* begin = text.data();
            const char* end = begin + text.size();
            const auto parsed = std::from_chars(begin, end, value);
            return parsed.ec == std::errc{} && parsed.ptr == end;
        };

        const auto parseFiniteFloat = [](const std::string& text,
                                         float& value) noexcept {
            if (text.empty())
                return false;
            const char* begin = text.c_str();
            char* end = nullptr;
            const float parsed = std::strtof(begin, &end);
            if (end == begin || end != begin + text.size() ||
                !std::isfinite(parsed))
                return false;
            value = parsed;
            return true;
        };

        const auto lower = [](std::string value) {
            std::transform(value.begin(), value.end(), value.begin(),
                [](unsigned char ch) {
                    return static_cast<char>(std::tolower(ch));
                });
            return value;
        };

        const auto isAbsolutePath = [](const std::string& value) {
            if (value.empty())
                return false;
            if (value.front() == '/' || value.front() == '\\')
                return true;
            return value.size() >= 3 &&
                std::isalpha(static_cast<unsigned char>(value[0])) &&
                value[1] == ':' &&
                (value[2] == '/' || value[2] == '\\');
        };

        const auto trim = [](std::string value) {
            const auto notSpace = [](unsigned char ch) {
                return !std::isspace(ch);
            };
            value.erase(value.begin(),
                std::find_if(value.begin(), value.end(), notSpace));
            value.erase(std::find_if(value.rbegin(), value.rend(), notSpace).base(),
                        value.end());
            return value;
        };

        const auto flushRegion = [&]() {
            if (!inRegion) {
                region.clear();
                return;
            }

            OpcodeMap effective = control;
            for (const auto& entry : global)
                effective[entry.first] = entry.second;
            for (const auto& entry : group)
                effective[entry.first] = entry.second;
            for (const auto& entry : region)
                effective[entry.first] = entry.second;

            const auto get = [&](const char* key) -> std::string {
                const auto found = effective.find(key);
                return found == effective.end() ? std::string{} : found->second;
            };

            std::string sampleName = trim(get("sample"));
            if (!sampleName.empty()) {
                if (sampleName.size() >= 2 &&
                    ((sampleName.front() == '"' && sampleName.back() == '"') ||
                     (sampleName.front() == '\'' && sampleName.back() == '\''))) {
                    sampleName = sampleName.substr(1, sampleName.size() - 2);
                }
                std::replace(sampleName.begin(), sampleName.end(), '\\', '/');

                std::string defaultPath = trim(get("default_path"));
                if (defaultPath.size() >= 2 &&
                    ((defaultPath.front() == '"' && defaultPath.back() == '"') ||
                     (defaultPath.front() == '\'' && defaultPath.back() == '\''))) {
                    defaultPath = defaultPath.substr(1, defaultPath.size() - 2);
                }
                std::replace(defaultPath.begin(), defaultPath.end(), '\\', '/');

                fs::path resolved;
                if (isAbsolutePath(sampleName)) {
                    resolved = fs::u8path(sampleName);
                } else {
                    fs::path root = sourceDirectory;
                    if (!defaultPath.empty()) {
                        if (isAbsolutePath(defaultPath))
                            root = fs::u8path(defaultPath);
                        else
                            root /= fs::u8path(defaultPath);
                    }
                    resolved = root / fs::u8path(sampleName);
                }
                resolved = resolved.lexically_normal();
                const auto resolved8 = resolved.u8string();

                KontaktSampleRef ref;
                ref.path.assign(reinterpret_cast<const char*>(resolved8.data()),
                                resolved8.size());
                ref.rawName = sampleName;
                ref.valid = true;

                int parsed = -1;
                if (parseMidiNoteValue(get("key"), parsed)) {
                    ref.midiNote = parsed;
                } else if (parseMidiNoteValue(get("pitch_keycenter"), parsed) ||
                           parseMidiNoteValue(get("pitchkeycenter"), parsed)) {
                    ref.midiNote = parsed;
                } else {
                    int low = -1;
                    int high = -1;
                    const bool haveLow = parseMidiNoteValue(get("lokey"), low);
                    const bool haveHigh = parseMidiNoteValue(get("hikey"), high);
                    if (haveLow && haveHigh && low <= high)
                        ref.midiNote = (low + high) / 2;
                    else if (haveLow)
                        ref.midiNote = low;
                    else if (haveHigh)
                        ref.midiNote = high;
                }

                int velocityLow = 0;
                int velocityHigh = 127;
                const bool hasVelocityLow = parseInteger(get("lovel"), parsed);
                if (hasVelocityLow)
                    velocityLow = std::clamp(parsed, 0, 127);
                const bool hasVelocityHigh = parseInteger(get("hivel"), parsed);
                if (hasVelocityHigh)
                    velocityHigh = std::clamp(parsed, 0, 127);
                float tuneCents = 0.0f;
                float transposeSemitones = 0.0f;
                const bool hasTune = parseFiniteFloat(get("tune"), tuneCents) &&
                    std::abs(tuneCents) <= 2400.0f;
                const bool hasTranspose =
                    parseFiniteFloat(get("transpose"), transposeSemitones) &&
                    std::abs(transposeSemitones) <= 96.0f;
                if (hasTune)
                    ref.pitchTuneCents += tuneCents;
                if (hasTranspose)
                    ref.pitchTuneCents += transposeSemitones * 100.0f;

                ref.velocityMin = velocityLow / 127.0f;
                ref.velocityMax = velocityHigh / 127.0f;
                // SFZ specifies lovel=0 and hivel=127 when omitted. Preserve
                // that default as a full-range mapping, while keeping the
                // explicit flag false so diagnostics distinguish authored
                // velocity layers from a single region covering all velocities.
                ref.velocityRangeKnown = true;
                ref.hasExplicitVelocityMapping =
                    hasVelocityLow || hasVelocityHigh;
                ref.hasVelocityHint = false;
                ref.midiVelocityMin = velocityLow == 0 ? 1 : velocityLow;
                ref.midiVelocityMax = velocityHigh;
                if (ref.midiVelocityMax < ref.midiVelocityMin)
                    std::swap(ref.midiVelocityMin, ref.midiVelocityMax);
                if (ref.velocityMax < ref.velocityMin)
                    std::swap(ref.velocityMin, ref.velocityMax);

                if (parseInteger(get("seq_position"), parsed))
                    ref.roundRobin = parsed;
                if (parseInteger(get("group"), parsed))
                    ref.groupId = parsed;
                ref.takeId = sampleName + "#group" +
                    std::to_string(ref.groupId) + "#rr" +
                    std::to_string(ref.roundRobin) + "#vel" +
                    std::to_string(ref.midiVelocityMin) + "-" +
                    std::to_string(ref.midiVelocityMax);
                if (std::abs(ref.pitchTuneCents) > 1.0e-6f)
                    ref.takeId += "#tuneCents=" +
                        std::to_string(ref.pitchTuneCents);

                ref.micName = get("mic_name");
                ref.micType = get("mic_type");
                ref.micPositionName = get("mic_position");
                ref.micOrientation = get("mic_orientation");
                const auto parseAngle = [&](const char* opcode,
                                            const char* suffix,
                                            float minimum,
                                            float maximum,
                                            float& destination) {
                    std::string value = trim(get(opcode));
                    if (value.empty())
                        return false;
                    if (value.size() >= std::char_traits<char>::length(suffix) &&
                        lower(value.substr(value.size() -
                            std::char_traits<char>::length(suffix))) == suffix) {
                        value.resize(value.size() -
                            std::char_traits<char>::length(suffix));
                    }
                    try {
                        size_t consumed = 0;
                        const float angle = std::stof(value, &consumed);
                        if (consumed != value.size() || !std::isfinite(angle) ||
                            angle < minimum || angle > maximum)
                            return false;
                        destination = angle;
                        return true;
                    } catch (...) {
                        return false;
                    }
                };
                const bool explicitAzimuth =
                    parseAngle("mic_azimuth_deg", "deg", -360.0f, 360.0f,
                               ref.micAzimuthDegrees) ||
                    parseAngle("mic_azimuth", "deg", -360.0f, 360.0f,
                               ref.micAzimuthDegrees) ||
                    parseAngle("mic_az", "deg", -360.0f, 360.0f,
                               ref.micAzimuthDegrees);
                const bool explicitElevation =
                    parseAngle("mic_elevation_deg", "deg", -90.0f, 90.0f,
                               ref.micElevationDegrees) ||
                    parseAngle("mic_elevation", "deg", -90.0f, 90.0f,
                               ref.micElevationDegrees) ||
                    parseAngle("mic_elev", "deg", -90.0f, 90.0f,
                               ref.micElevationDegrees);
                ref.micDirectionMeasured =
                    explicitAzimuth || explicitElevation;
                const auto parseDistance = [&](const char* opcode,
                                                float unitScale) {
                    const std::string value = trim(get(opcode));
                    if (value.empty())
                        return false;
                    try {
                        size_t consumed = 0;
                        const float distance = std::stof(value, &consumed);
                        if (consumed != value.size() ||
                            !std::isfinite(distance) || distance <= 0.0f)
                            return false;
                        const float meters = distance * unitScale;
                        if (!std::isfinite(meters) || meters > 100.0f)
                            return false;
                        ref.micDistanceMeters = meters;
                        return true;
                    } catch (...) {
                        return false;
                    }
                };
                if (!parseDistance("mic_distance_mm", 0.001f) &&
                    !parseDistance("mic_distance_cm", 0.01f))
                    parseDistance("mic_distance_m", 1.0f);
                std::string micDelay = get("micdelay");
                if (micDelay.empty())
                    micDelay = get("mic_delay");
                if (micDelay.empty())
                    micDelay = get("mic_delay_ms");
                if (!micDelay.empty() &&
                    lower(micDelay).find("ms") == std::string::npos)
                    micDelay += "ms";
                const std::string micContext =
                    get("mic") + " " + get("mic_name") + " " +
                    get("mic_type") + " " + get("mic_position") + " " +
                    get("mic_orientation") + " micdelay=" + micDelay +
                    " azimuth=" + get("mic_azimuth_deg") + "deg elevation=" +
                    get("mic_elevation_deg") + "deg " + sampleName;
                KontaktMapper::inferMicMetadata(ref, micContext);

                const std::string trigger = lower(get("trigger"));
                const std::string label = lower(get("sw_label") + " " + get("label"));
                ref.hasArticulationMapping =
                    !trigger.empty() || !label.empty();
                if (trigger.find("release") != std::string::npos ||
                    label.find("release") != std::string::npos) {
                    ref.articulation = KontaktArticulation::KeyRelease;
                } else if (label.find("keypress") != std::string::npos) {
                    // SFZ trigger=attack is the ordinary note-on trigger for
                    // sustained instrument regions, not a mechanical key
                    // action recording. Only explicit event labels classify
                    // a region as a separate key-press recording.
                    ref.articulation = KontaktArticulation::KeyPress;
                } else if (label.find("hammer") != std::string::npos) {
                    ref.articulation = KontaktArticulation::Hammer;
                } else if (label.find("action") != std::string::npos) {
                    ref.articulation = KontaktArticulation::Action;
                } else if (label.find("damper") != std::string::npos) {
                    ref.articulation = KontaktArticulation::Damper;
                } else if (label.find("pedal_down") != std::string::npos) {
                    ref.articulation = KontaktArticulation::PedalDown;
                } else if (label.find("pedal_up") != std::string::npos) {
                    ref.articulation = KontaktArticulation::PedalUp;
                } else if (label.find("pedal") != std::string::npos) {
                    ref.articulation = KontaktArticulation::Pedal;
                } else if (label.find("stacc") != std::string::npos) {
                    ref.articulation = KontaktArticulation::Staccato;
                } else {
                    ref.articulation = KontaktArticulation::Sustain;
                }

                const bool hasPitchedNote =
                    ref.midiNote >= 21 && ref.midiNote <= 108;
                const bool hasStandaloneEvent =
                    ref.articulation != KontaktArticulation::Unknown &&
                    ref.articulation != KontaktArticulation::Sustain;
                if (hasPitchedNote || hasStandaloneEvent)
                    result.push_back(std::move(ref));
            }

            region.clear();
            inRegion = false;
        };

        const auto beginTag = [&](const std::string& tagText) {
            const std::string tag = lower(trim(tagText));
            if (tag == "control") {
                flushRegion();
                control.clear();
                scope = Scope::Control;
            } else if (tag == "global") {
                flushRegion();
                global.clear();
                group.clear();
                scope = Scope::Global;
            } else if (tag == "group") {
                flushRegion();
                group.clear();
                scope = Scope::Group;
            } else if (tag == "region") {
                flushRegion();
                region.clear();
                inRegion = true;
                scope = Scope::Region;
            } else {
                // Non-mapping SFZ sections (curve, effect, master, ...) are
                // ignored without accidentally attaching their opcodes to a
                // preceding region.
                flushRegion();
                scope = Scope::None;
            }
        };

        std::string line;
        while (std::getline(input, line)) {
            // SFZ comments are removed only outside quoted sample/path values.
            bool quoted = false;
            char quote = '\0';
            size_t commentAt = std::string::npos;
            for (size_t i = 0; i + 1 < line.size(); ++i) {
                const char ch = line[i];
                if (quoted) {
                    if (ch == quote && (i == 0 || line[i - 1] != '\\'))
                        quoted = false;
                } else if (ch == '"' || ch == '\'') {
                    quoted = true;
                    quote = ch;
                } else if (ch == '/' && line[i + 1] == '/') {
                    commentAt = i;
                    break;
                }
            }
            if (commentAt != std::string::npos)
                line.resize(commentAt);

            size_t position = 0;
            while (position < line.size()) {
                while (position < line.size() &&
                       std::isspace(static_cast<unsigned char>(line[position])))
                    ++position;
                if (position >= line.size())
                    break;

                if (line[position] == '<') {
                    const size_t close = line.find('>', position + 1);
                    if (close == std::string::npos)
                        break;
                    beginTag(line.substr(position + 1, close - position - 1));
                    position = close + 1;
                    continue;
                }

                const size_t keyStart = position;
                while (position < line.size() && line[position] != '=' &&
                       line[position] != '<' &&
                       !std::isspace(static_cast<unsigned char>(line[position])))
                    ++position;
                if (position == keyStart) {
                    ++position;
                    continue;
                }

                std::string key = lower(line.substr(keyStart, position - keyStart));
                while (position < line.size() &&
                       std::isspace(static_cast<unsigned char>(line[position])))
                    ++position;
                if (position >= line.size() || line[position] != '=') {
                    while (position < line.size() && line[position] != '<' &&
                           !std::isspace(static_cast<unsigned char>(line[position])))
                        ++position;
                    continue;
                }
                ++position;
                while (position < line.size() &&
                       std::isspace(static_cast<unsigned char>(line[position])))
                    ++position;

                std::string value;
                if (position < line.size() &&
                    (line[position] == '"' || line[position] == '\'')) {
                    const char valueQuote = line[position++];
                    while (position < line.size()) {
                        const char ch = line[position++];
                        if (ch == valueQuote)
                            break;
                        if (ch == '\\' && position < line.size() &&
                            line[position] == valueQuote) {
                            value.push_back(valueQuote);
                            ++position;
                        } else {
                            value.push_back(ch);
                        }
                    }
                } else if (key == "sample" || key == "default_path") {
                    // Some SFZ banks (including the VCSL Kawai Grand) use
                    // unquoted file paths with spaces. Keep consuming spaces
                    // until the next token is clearly another opcode (name=).
                    const size_t valueStart = position;
                    while (position < line.size() && line[position] != '<') {
                        if (std::isspace(static_cast<unsigned char>(line[position]))) {
                            size_t nextToken = position;
                            while (nextToken < line.size() &&
                                   std::isspace(static_cast<unsigned char>(line[nextToken])))
                                ++nextToken;

                            size_t tokenEnd = nextToken;
                            while (tokenEnd < line.size() && line[tokenEnd] != '<' &&
                                   line[tokenEnd] != '=' &&
                                   !std::isspace(static_cast<unsigned char>(line[tokenEnd])))
                                ++tokenEnd;

                            if (tokenEnd < line.size() && line[tokenEnd] == '=') {
                                position = nextToken;
                                break;
                            }
                        }
                        ++position;
                    }
                    value = trim(line.substr(valueStart, position - valueStart));
                } else {
                    const size_t valueStart = position;
                    while (position < line.size() && line[position] != '<' &&
                           !std::isspace(static_cast<unsigned char>(line[position])))
                        ++position;
                    value = line.substr(valueStart, position - valueStart);
                }

                switch (scope) {
                    case Scope::Control: control[key] = value; break;
                    case Scope::Global: global[key] = value; break;
                    case Scope::Group: group[key] = value; break;
                    case Scope::Region:
                        if (inRegion) region[key] = value;
                        break;
                    case Scope::None: break;
                }
            }
        }

        flushRegion();
        return result;
    }

    static std::vector<std::string> findSfzFiles(
        const std::string& directory) {
        std::vector<std::string> files;
        std::error_code error;
        const auto root = std::filesystem::u8path(directory);
        // Avoid constructing a recursive iterator for a known-empty folder.
        // Besides saving work, this keeps empty-library diagnostics isolated
        // from unrelated parent-directory traversal on Windows.
        std::filesystem::directory_iterator direct(
            root, std::filesystem::directory_options::skip_permission_denied,
            error);
        const std::filesystem::directory_iterator directEnd;
        if (error || direct == directEnd)
            return files;

        std::filesystem::recursive_directory_iterator it(
            root, std::filesystem::directory_options::skip_permission_denied,
            error);
        const std::filesystem::recursive_directory_iterator end;

        while (!error && it != end) {
            std::error_code entryError;
            if (it->is_regular_file(entryError) && !entryError) {
                const auto extension8 = it->path().extension().u8string();
                std::string extension(
                    reinterpret_cast<const char*>(extension8.data()),
                    extension8.size());
                std::transform(extension.begin(), extension.end(),
                               extension.begin(), [](unsigned char ch) {
                                   return static_cast<char>(std::tolower(ch));
                               });
                if (extension == ".sfz") {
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

    // A user commonly selects the sample subfolder rather than the folder
    // containing its SFZ definition. Search the selected folder and up to two
    // ancestors, but accept only SFZs whose resolved sample files actually
    // exist inside the selected sample root. This avoids importing unrelated
    // sibling instruments when the parent contains several definitions.
    static std::vector<std::string> findSfzFilesForSampleDirectory(
        const std::string& sampleDirectory,
        size_t maxAncestorLevels = 2) {
        namespace fs = std::filesystem;
        std::error_code error;
        const fs::path selectedRootInput = fs::u8path(sampleDirectory);
        fs::path selectedRoot = fs::weakly_canonical(selectedRootInput, error);
        if (error) {
            error.clear();
            selectedRoot = fs::absolute(selectedRootInput, error)
                               .lexically_normal();
            if (error)
                selectedRoot = selectedRootInput.lexically_normal();
        }

        const auto isWithinSelectedRoot = [&](const fs::path& candidate) {
            const fs::path relative = candidate.lexically_relative(selectedRoot);
            if (relative.empty())
                return candidate == selectedRoot;
            if (relative.is_absolute())
                return false;
            const auto first = relative.begin();
            return first == relative.end() || *first != fs::path("..");
        };

        // Parent-folder SFZ recovery is only useful when the selected
        // sample root already contains at least one supported audio source.
        // Without this guard, an empty folder in %TEMP% caused the search to
        // recursively walk its parent and grandparent (often all of AppData),
        // creating an unbounded, unrelated filesystem scan during an empty
        // library check. A valid mapping must resolve at least one sample
        // inside selectedRoot, so an empty audio root cannot produce a match.
        const auto hasSupportedAudioInSelectedRoot = [&]() {
            std::error_code scanError;
            fs::recursive_directory_iterator it(
                selectedRoot,
                fs::directory_options::skip_permission_denied,
                scanError);
            const fs::recursive_directory_iterator end;
            while (!scanError && it != end) {
                std::error_code entryError;
                if (it->is_regular_file(entryError) && !entryError) {
                    const auto extension8 = it->path().extension().u8string();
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
                        extension == ".flac" || extension == ".ncw" ||
                        extension == ".mp3" || extension == ".m4a" ||
                        extension == ".aac" || extension == ".wma" ||
                        extension == ".mp4")
                        return true;
                }
                it.increment(scanError);
                if (scanError)
                    scanError.clear();
            }
            return false;
        };
        if (!hasSupportedAudioInSelectedRoot())
            return {};

        fs::path searchRoot = selectedRoot;
        for (size_t depth = 0; depth <= maxAncestorLevels; ++depth) {
            const auto searchRoot8 = searchRoot.u8string();
            const std::string searchRootUtf8(
                reinterpret_cast<const char*>(searchRoot8.data()),
                searchRoot8.size());
            const auto candidates = findSfzFiles(searchRootUtf8);
            std::vector<std::string> matching;
            for (const auto& sfzPath : candidates) {
                const auto regions = parse(sfzPath);
                bool hasExistingSampleInSelectedRoot = false;
                for (const auto& region : regions) {
                    if (!region.valid || region.path.empty())
                        continue;
                    std::error_code sampleError;
                    fs::path samplePath = fs::weakly_canonical(
                        fs::u8path(region.path), sampleError);
                    if (sampleError) {
                        sampleError.clear();
                        samplePath = fs::u8path(region.path).lexically_normal();
                    }
                    if (!isWithinSelectedRoot(samplePath))
                        continue;
                    if (fs::is_regular_file(samplePath, sampleError) &&
                        !sampleError) {
                        hasExistingSampleInSelectedRoot = true;
                        break;
                    }
                }
                if (hasExistingSampleInSelectedRoot)
                    matching.push_back(sfzPath);
            }

            if (!matching.empty()) {
                std::sort(matching.begin(), matching.end());
                matching.erase(std::unique(matching.begin(), matching.end()),
                               matching.end());
                return matching;
            }

            const fs::path parent = searchRoot.parent_path();
            if (parent.empty() || parent == searchRoot)
                break;
            searchRoot = parent;
        }
        return {};
    }
};

} // namespace sfs
