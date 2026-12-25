#pragma once

#include "KontaktMapper.hpp"
#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include <regex>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <system_error>

namespace sfs {

// Minimal SFZ parser – useful as Kontakt export / companion mapping format
class SfzParser {
public:
    static std::vector<KontaktSampleRef> parse(const std::string& sfzPath,
                                               const std::string& baseDir = "") {
        std::vector<KontaktSampleRef> result;
        std::ifstream in(std::filesystem::u8path(sfzPath));
        if (!in) return result;

        std::string base = baseDir;
        if (base.empty()) {
            const auto sourcePath = std::filesystem::u8path(sfzPath);
            const auto parent = sourcePath.parent_path();
            const auto parent8 = parent.u8string();
            base.assign(reinterpret_cast<const char*>(parent8.data()),
                        parent8.size());
            if (base.empty()) base = ".";
        }
        for (char& ch : base)
            if (ch == '\\') ch = '/';

        auto parseInteger = [](const std::string& text, int& value) noexcept {
            if (text.empty()) return false;
            const char* begin = text.data();
            const char* end = begin + text.size();
            const auto result = std::from_chars(begin, end, value);
            return result.ec == std::errc{} && result.ptr == end;
        };

        std::string line;
        KontaktSampleRef cur;
        bool inRegion = false;
        int defaultLokey = 0, defaultHikey = 127;
        int defaultLovel = 0, defaultHivel = 127;
        std::string defaultPath;

        auto flush = [&]() {
            if (inRegion && cur.valid) {
                result.push_back(cur);
            }
            cur = KontaktSampleRef{};
            cur.velocityMin = defaultLovel / 127.0f;
            cur.velocityMax = defaultHivel / 127.0f;
            inRegion = false;
        };

        while (std::getline(in, line)) {
            // strip comments
            auto sc = line.find("//");
            if (sc != std::string::npos) line = line.substr(0, sc);
            // trim
            while (!line.empty() && std::isspace(static_cast<unsigned char>(line.front()))) line.erase(line.begin());
            while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.pop_back();
            if (line.empty()) continue;

            std::string lower = line;
            for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

            if (lower.find("<global>") != std::string::npos || lower.find("<group>") != std::string::npos) {
                flush();
                continue;
            }
            if (lower.find("<region>") != std::string::npos) {
                flush();
                inRegion = true;
                cur.velocityMin = defaultLovel / 127.0f;
                cur.velocityMax = defaultHivel / 127.0f;
                cur.articulation = KontaktArticulation::Sustain;
                continue;
            }

            // key=value opcodes
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string key = line.substr(0, eq);
            std::string val = line.substr(eq + 1);
            for (char& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            while (!key.empty() && std::isspace(static_cast<unsigned char>(key.back()))) key.pop_back();
            while (!val.empty() && std::isspace(static_cast<unsigned char>(val.front()))) val.erase(val.begin());
            while (!val.empty() && std::isspace(static_cast<unsigned char>(val.back()))) val.pop_back();

            if (key == "default_path") {
                defaultPath = val;
                const bool defaultPathQuoted =
                    defaultPath.size() >= 2 &&
                    ((defaultPath.front() == '"' && defaultPath.back() == '"') ||
                     (defaultPath.front() == '\'' && defaultPath.back() == '\''));
                if (defaultPathQuoted)
                    defaultPath = defaultPath.substr(1, defaultPath.size() - 2);
                for (char& ch : defaultPath)
                    if (ch == '\\') ch = '/';
            } else if (key == "sample") {
                std::string sampleName = val;
                const bool quoted =
                    sampleName.size() >= 2 &&
                    ((sampleName.front() == '"' && sampleName.back() == '"') ||
                     (sampleName.front() == '\'' && sampleName.back() == '\''));
                if (quoted)
                    sampleName = sampleName.substr(1, sampleName.size() - 2);

                for (char& ch : sampleName)
                    if (ch == '\\') ch = '/';

                // Forward slashes work on both Windows and POSIX and avoid
                // turning a relative SFZ path into a filename on Linux.
                if (sampleName.find(':') == std::string::npos &&
                    !sampleName.empty() && sampleName.front() != '/') {
                    if (!defaultPath.empty()) {
                        std::string root = defaultPath;
                        if (root.find(':') == std::string::npos &&
                            (root.empty() || root.front() != '/'))
                            root = base + "/" + root;
                        sampleName = root + "/" + sampleName;
                    } else {
                        sampleName = base + "/" + sampleName;
                    }
                }
                cur.path = sampleName;
                cur.rawName = val;
                cur.valid = true;
            } else if (key == "key" || key == "pitch_keycenter" || key == "pitchkeycenter") {
                int n = -1;
                if (parseInteger(val, n) && n >= 0 && n <= 127)
                    cur.midiNote = n;
            } else if (key == "lokey") {
                int n = -1;
                if (parseInteger(val, n) && cur.midiNote < 0 &&
                    n >= 0 && n <= 127)
                    cur.midiNote = n;
            } else if (key == "hikey") {
                // Keep an explicit key or pitch_keycenter when present.
            } else if (key == "lovel") {
                int n = 0;
                if (parseInteger(val, n))
                    cur.velocityMin = clamp(n / 127.0f, 0.0f, 1.0f);
            } else if (key == "hivel") {
                int n = 127;
                if (parseInteger(val, n))
                    cur.velocityMax = clamp(n / 127.0f, 0.0f, 1.0f);
            } else if (key == "seq_position" || key == "seq_length") {
                // Round-robin hint.
                int n = 0;
                if (parseInteger(val, n)) cur.roundRobin = n;
            } else if (key == "group") {
                int n = 0;
                if (parseInteger(val, n)) cur.groupId = n;
            } else if (key == "trigger") {
                if (val.find("release") != std::string::npos)
                    cur.articulation = KontaktArticulation::Release;
            } else if (key == "sw_label" || key == "label") {
                std::string lv = val;
                for (char& c : lv) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (lv.find("release") != std::string::npos) cur.articulation = KontaktArticulation::Release;
                if (lv.find("pedal") != std::string::npos) cur.articulation = KontaktArticulation::Pedal;
                if (lv.find("stacc") != std::string::npos) cur.articulation = KontaktArticulation::Staccato;
            }
        }
        flush();

        // If midiNote still missing, try filename
        for (auto& r : result) {
            if (r.midiNote < 21) {
                // leave invalid; KontaktMapper parse can be applied later if needed
            }
            if (r.midiNote >= 21 && r.midiNote <= 108) r.valid = true;
            else r.valid = false;
        }
        result.erase(std::remove_if(result.begin(), result.end(),
            [](const KontaktSampleRef& r) { return !r.valid; }), result.end());
        return result;
    }

    static std::vector<std::string> findSfzFiles(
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
            if (error) error.clear();
        }
        std::sort(files.begin(), files.end());
        return files;
    }
};

} // namespace sfs
