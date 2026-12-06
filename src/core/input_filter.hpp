#pragma once

// Which files an add, update or sync takes from its inputs: wildcard patterns
// to leave out, and optionally patterns a file must match to be kept.
//
// A pattern without a slash matches an entry's name at any depth: "*.tmp",
// "node_modules". A pattern with a slash matches the entry's path inside the
// archive, starting at any folder boundary, so "src/build" and
// "proj/src/build" both match the folder proj/src/build. A trailing slash
// limits a pattern to folders. '*' matches any run of characters, '/'
// included, and '?' one character. Letters match in either case on Windows,
// whose file systems ignore case, and exactly elsewhere.
//
// An excluded folder is left out with everything in it. Include patterns
// apply to files: when any are given, only matching files are kept, with the
// folders that hold them.

#include "core/path_text.hpp"

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace axiom::core {

class InputFilter {
public:
    InputFilter() = default;
    InputFilter(const std::vector<std::string>& include, const std::vector<std::string>& exclude) {
        for (const auto& pattern : include) add(includes_, pattern);
        for (const auto& pattern : exclude) add(excludes_, pattern);
    }

    bool active() const noexcept { return !includes_.empty() || !excludes_.empty(); }
    bool has_includes() const noexcept { return !includes_.empty(); }

    // `path` is the entry's '/'-separated UTF-8 path inside the archive.
    bool excluded(std::string_view path, bool directory) const {
        return !excludes_.empty() && matches_any(excludes_, path, directory);
    }
    // Whether a file passes the include patterns (always, when there are none).
    bool included(std::string_view path) const {
        return includes_.empty() || matches_any(includes_, path, false);
    }

    // Wildcard match of a whole text, '*' crossing '/'. Public for the tests.
    template <typename Text>
    static bool wildcard(const Text& pattern, const Text& text) {
        std::size_t p = 0;
        std::size_t t = 0;
        std::size_t star = Text::npos;
        std::size_t retry = 0;
        while (t < text.size()) {
            if (p < pattern.size() && (pattern[p] == '?' || (pattern[p] != '*' && pattern[p] == text[t]))) {
                ++p;
                ++t;
            } else if (p < pattern.size() && pattern[p] == '*') {
                star = p++;
                retry = t;
            } else if (star != Text::npos) {
                p = star + 1;
                t = ++retry;
            } else {
                return false;
            }
        }
        while (p < pattern.size() && pattern[p] == '*') ++p;
        return p == pattern.size();
    }

private:
    using Text = std::filesystem::path::string_type;

    struct Pattern {
        Text text;
        bool name_only = false;       // no slash: matches the last part
        bool directory_only = false;  // written with a trailing slash
    };

    static Text fold(Text text) {
#if defined(_WIN32)
        // LCMapStringEx is in kernel32, which every target links; CharLowerBuffW
        // would pull user32 into the command line tool and the fuzzers.
        if (!text.empty()) {
            Text lowered(text.size(), Text::value_type{});
            const int written = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, text.data(),
                                              static_cast<int>(text.size()), lowered.data(),
                                              static_cast<int>(lowered.size()), nullptr, nullptr, 0);
            if (written == static_cast<int>(text.size())) text = std::move(lowered);
        }
#endif
        return text;
    }

    static Text normalized(std::string_view utf8) {
        Text text = path_from_utf8(std::string(utf8)).native();
        std::replace(text.begin(), text.end(), static_cast<Text::value_type>('\\'),
                     static_cast<Text::value_type>('/'));
        return fold(std::move(text));
    }

    static void add(std::vector<Pattern>& list, std::string_view raw) {
        while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) raw.remove_prefix(1);
        while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r')) {
            raw.remove_suffix(1);
        }
        if (raw.empty()) return;
        Pattern pattern;
        pattern.text = normalized(raw);
        const auto slash = static_cast<Text::value_type>('/');
        while (pattern.text.size() >= 2 && pattern.text[0] == '.' && pattern.text[1] == slash) {
            pattern.text.erase(0, 2);
        }
        while (!pattern.text.empty() && pattern.text.front() == slash) pattern.text.erase(0, 1);
        while (!pattern.text.empty() && pattern.text.back() == slash) {
            pattern.directory_only = true;
            pattern.text.pop_back();
        }
        if (pattern.text.empty()) return;
        pattern.name_only = pattern.text.find(slash) == Text::npos;
        list.push_back(std::move(pattern));
    }

    static bool matches_any(const std::vector<Pattern>& list, std::string_view path, bool directory) {
        const Text text = normalized(path);
        const auto slash = static_cast<Text::value_type>('/');
        const std::size_t last = text.find_last_of(slash);
        const Text name = last == Text::npos ? text : text.substr(last + 1);
        for (const auto& pattern : list) {
            if (pattern.directory_only && !directory) continue;
            if (pattern.name_only) {
                if (wildcard(pattern.text, name)) return true;
                continue;
            }
            // The whole path, then from each folder boundary on.
            for (std::size_t start = 0;;) {
                if (wildcard(pattern.text, text.substr(start))) return true;
                const std::size_t next = text.find(slash, start);
                if (next == Text::npos) break;
                start = next + 1;
            }
        }
        return false;
    }

    std::vector<Pattern> includes_;
    std::vector<Pattern> excludes_;
};

}  // namespace axiom::core
