#pragma once

// Where Explorer's "Extract here" and "Extract to its own folder" put each
// archive, and which of the selected files to extract at all.

#include "axiom/archive.hpp"
#include "core/path_text.hpp"

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace axiom::gui {

enum class ExtractBatchMode {
    here,        // into the archive's folder
    own_folder,  // into a folder named after the archive
};

namespace extract_batch_detail {

inline std::wstring lower(std::wstring text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](wchar_t value) { return static_cast<wchar_t>(std::towlower(value)); });
    return text;
}

inline bool all_digits(std::wstring_view text) {
    return !text.empty() &&
           std::all_of(text.begin(), text.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; });
}

inline bool ends_with(std::wstring_view text, std::wstring_view suffix) {
    return text.size() >= suffix.size() &&
           text.substr(text.size() - suffix.size()) == suffix;
}

// "name.part3.rar" -> ("name", 3); otherwise nothing.
inline std::optional<std::pair<std::wstring, unsigned long>> rar_part(std::wstring_view folded) {
    if (!ends_with(folded, L".rar")) return std::nullopt;
    const std::wstring_view stem = folded.substr(0, folded.size() - 4);
    const auto dot = stem.rfind(L".part");
    if (dot == std::wstring_view::npos) return std::nullopt;
    const std::wstring_view digits = stem.substr(dot + 5);
    if (!all_digits(digits) || digits.size() > 6) return std::nullopt;
    return std::pair{std::wstring(stem.substr(0, dot)), std::stoul(std::wstring(digits))};
}

// "name.7z.002" -> ("name.7z", 2); otherwise nothing.
inline std::optional<std::pair<std::wstring, unsigned long>> numbered_part(std::wstring_view folded) {
    const auto dot = folded.rfind(L'.');
    if (dot == std::wstring_view::npos) return std::nullopt;
    const std::wstring_view digits = folded.substr(dot + 1);
    if (digits.size() != 3 || !all_digits(digits)) return std::nullopt;
    return std::pair{std::wstring(folded.substr(0, dot)), std::stoul(std::wstring(digits))};
}

}  // namespace extract_batch_detail

// The name of the folder an archive extracts into: "photos.zip" -> "photos",
// "src.tar.gz" -> "src", "set.part1.rar" -> "set", "disk.7z.001" -> "disk".
inline std::wstring archive_folder_name(const std::filesystem::path& archive) {
    using namespace extract_batch_detail;
    std::wstring name = archive.filename().wstring();
    const std::wstring folded = lower(name);
    std::size_t cut = name.size();
    if (const auto part = rar_part(folded)) {
        cut = part->first.size();
    } else if (const auto numbered = numbered_part(folded)) {
        cut = numbered->first.size();
        const auto dot = folded.rfind(L'.', cut - 1);
        if (dot != std::wstring::npos && dot != 0) cut = dot;
    } else if (const auto dot = folded.rfind(L'.'); dot != std::wstring::npos && dot != 0) {
        cut = dot;
        // .tar.gz, .tar.xz and the like name the folder without ".tar".
        if (ends_with(std::wstring_view(folded).substr(0, cut), L".tar") && cut > 4) cut -= 4;
    }
    std::wstring result = name.substr(0, cut);
    while (!result.empty() && (result.back() == L' ' || result.back() == L'.')) result.pop_back();
    return result.empty() ? name : result;
}

// The selected archives worth extracting, in order: of a multi-volume set
// only the first volume, which reads the rest.
inline std::vector<std::filesystem::path> batch_archives(const std::vector<std::filesystem::path>& paths) {
    using namespace extract_batch_detail;
    std::vector<std::filesystem::path> result;
    for (const auto& path : paths) {
        const std::wstring folded = lower(path.wstring());
        const auto has = [&](const std::wstring& candidate) {
            return std::any_of(paths.begin(), paths.end(), [&](const std::filesystem::path& other) {
                return lower(other.wstring()) == candidate;
            });
        };
        bool later_volume = false;
        if (const auto part = rar_part(folded); part && part->second > 1) {
            // Any earlier part of the same set that was also selected reads this one.
            later_volume = std::any_of(paths.begin(), paths.end(), [&](const std::filesystem::path& other) {
                const auto other_part = rar_part(lower(other.wstring()));
                return other_part && other_part->first == part->first && other_part->second < part->second;
            });
        } else if (const auto numbered = numbered_part(folded); numbered && numbered->second > 1) {
            later_volume = has(numbered->first + L".001");
        } else if (folded.size() > 4 && folded[folded.size() - 4] == L'.' &&
                   (folded[folded.size() - 3] == L'r' || folded[folded.size() - 3] == L'z') &&
                   all_digits(std::wstring_view(folded).substr(folded.size() - 2))) {
            // name.r00 / name.z01 belong to name.rar / name.zip.
            const std::wstring base = folded.substr(0, folded.size() - 4);
            later_volume = has(base + (folded[folded.size() - 3] == L'r' ? L".rar" : L".zip"));
        }
        if (!later_volume) result.push_back(path);
    }
    return result;
}

// Whether every entry sits in one top-level folder called `name` (letters in
// either case), so extracting into a new folder of that name would double it.
inline bool single_top_folder_named(const std::vector<ArchiveEntry>& entries, std::wstring_view name) {
    using namespace extract_batch_detail;
    if (entries.empty() || name.empty()) return false;
    const std::wstring wanted = lower(std::wstring(name));
    for (const auto& entry : entries) {
        std::wstring path = core::path_from_utf8(entry.path).wstring();
        std::replace(path.begin(), path.end(), L'\\', L'/');
        while (!path.empty() && path.front() == L'/') path.erase(path.begin());
        const auto slash = path.find(L'/');
        const std::wstring top = slash == std::wstring::npos ? path : path.substr(0, slash);
        if (lower(top) != wanted) return false;
        const bool nested = slash != std::wstring::npos && slash + 1 < path.size();
        if (!nested && !entry.is_directory) return false;  // a file with that name
    }
    return true;
}

// `wanted`, or "wanted (2)", "wanted (3)", ... whichever does not exist yet.
inline std::filesystem::path unused_path(const std::filesystem::path& wanted) {
    std::error_code error;
    if (!std::filesystem::exists(wanted, error) && !error) return wanted;
    for (int index = 2; index < 10000; ++index) {
        auto candidate = wanted.parent_path() /
                         (wanted.filename().wstring() + L" (" + std::to_wstring(index) + L")");
        error.clear();
        if (!std::filesystem::exists(candidate, error) && !error) return candidate;
    }
    return wanted;
}

struct ExtractBatchTarget {
    std::filesystem::path destination;  // what extract_all is given
    std::filesystem::path shown;        // where the files end up, to report
};

// Where one archive goes. `entries` is its listing, used to avoid
// "photos\photos\..." when the archive already holds a folder of its name.
inline ExtractBatchTarget extract_batch_target(const std::filesystem::path& archive,
                                               const std::vector<ArchiveEntry>& entries,
                                               ExtractBatchMode mode) {
    const std::filesystem::path parent = archive.parent_path();
    if (mode == ExtractBatchMode::here) return {parent, parent};
    const std::wstring name = archive_folder_name(archive);
    std::error_code error;
    if (single_top_folder_named(entries, name) &&
        !std::filesystem::exists(parent / name, error) && !error) {
        return {parent, parent / name};
    }
    const auto folder = unused_path(parent / name);
    return {folder, folder};
}

}  // namespace axiom::gui
