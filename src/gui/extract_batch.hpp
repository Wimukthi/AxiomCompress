#pragma once

// Where Explorer's "Extract here" and "Extract to its own folder" put each
// archive, and which of the selected files to extract at all.

#include "axiom/archive.hpp"
#include "core/path_text.hpp"

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace axiom::gui {

enum class ExtractBatchMode {
    here,        // into the archive's folder
    own_folder,  // into a folder named after the archive
    test,        // nothing written: each archive is only tested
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

// The files that make up an archive: the archive itself and, for a
// multi-volume set, every volume of it beside it (name.part2.rar, name.r00,
// name.7z.002, name.z01, name.part002.axar, name.rev001). For deleting an
// archive once it has been extracted.
inline std::vector<std::filesystem::path> archive_volume_files(const std::filesystem::path& archive) {
    using namespace extract_batch_detail;
    std::vector<std::filesystem::path> files{archive};
    const std::wstring folded = lower(archive.filename().wstring());
    // What every other volume's lowered name must look like.
    std::function<bool(const std::wstring&)> member;
    if (const auto part = rar_part(folded)) {
        const std::wstring base = part->first;
        member = [base](const std::wstring& name) {
            const auto other = rar_part(name);
            return other && other->first == base;
        };
    } else if (const auto numbered = numbered_part(folded)) {
        const std::wstring base = numbered->first;
        member = [base](const std::wstring& name) {
            const auto other = numbered_part(name);
            return other && other->first == base;
        };
    } else if (ends_with(folded, L".rar") || ends_with(folded, L".zip")) {
        const std::wstring base = folded.substr(0, folded.size() - 4);
        const wchar_t letter = folded[folded.size() - 3];  // r or z
        member = [base, letter](const std::wstring& name) {
            return name.size() == base.size() + 4 && name.compare(0, base.size(), base) == 0 &&
                   name[base.size()] == L'.' && name[base.size() + 1] == letter &&
                   all_digits(std::wstring_view(name).substr(base.size() + 2));
        };
    } else if (ends_with(folded, L".axar")) {
        // name.part001.axar volumes and their name.rev001 recovery volumes.
        const std::wstring stem = folded.substr(0, folded.size() - 5);
        const auto dot = stem.rfind(L".part");
        if (dot != std::wstring::npos && all_digits(std::wstring_view(stem).substr(dot + 5))) {
            const std::wstring base = stem.substr(0, dot);
            member = [base](const std::wstring& name) {
                const auto is = [&](std::wstring_view tag, std::wstring_view tail) {
                    if (name.size() <= base.size() + tag.size() + tail.size()) return false;
                    if (name.compare(0, base.size(), base) != 0) return false;
                    std::wstring_view rest = std::wstring_view(name).substr(base.size());
                    if (rest.substr(0, tag.size()) != tag) return false;
                    rest.remove_prefix(tag.size());
                    if (!ends_with(rest, tail)) return false;
                    return all_digits(rest.substr(0, rest.size() - tail.size()));
                };
                return is(L".part", L".axar") || is(L".rev", L"");
            };
        }
    }
    if (!member) return files;
    std::error_code error;
    for (std::filesystem::directory_iterator it(archive.parent_path(), error), end;
         !error && it != end; it.increment(error)) {
        std::error_code status_error;
        if (!it->is_regular_file(status_error)) continue;
        const std::wstring name = lower(it->path().filename().wstring());
        if (name != folded && member(name)) files.push_back(it->path());
    }
    std::sort(files.begin() + 1, files.end());
    return files;
}

// The archives "each item in its own archive" writes: one per input, in
// `folder`, named after the input without its extension ("report.docx" ->
// "report.zip", folder "Photos" -> "Photos.zip"), with " (2)", " (3)" ...
// added when two inputs share a name or the file already exists.
inline std::vector<std::filesystem::path> separate_archive_paths(
    const std::vector<std::filesystem::path>& inputs, const std::filesystem::path& folder,
    const std::wstring& extension) {
    using namespace extract_batch_detail;
    std::vector<std::filesystem::path> result;
    std::vector<std::wstring> taken;
    for (const auto& input : inputs) {
        std::filesystem::path clean = input;
        while (!clean.empty() && !clean.has_filename() && clean.has_relative_path()) {
            clean = clean.parent_path();
        }
        std::error_code error;
        const bool directory = std::filesystem::is_directory(input, error);
        std::wstring name = directory ? clean.filename().wstring() : clean.stem().wstring();
        if (name.empty()) name = clean.filename().wstring();
        if (name.empty()) name = L"archive";
        std::filesystem::path candidate = folder / (name + extension);
        for (int index = 2;; ++index) {
            const std::wstring key = lower(candidate.wstring());
            error.clear();
            const bool used = std::find(taken.begin(), taken.end(), key) != taken.end() ||
                              std::filesystem::exists(candidate, error);
            if (!used || index > 9999) break;
            candidate = folder / (name + L" (" + std::to_wstring(index) + L")" + extension);
        }
        taken.push_back(lower(candidate.wstring()));
        result.push_back(candidate);
    }
    return result;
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
    if (mode != ExtractBatchMode::own_folder) return {parent, parent};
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
