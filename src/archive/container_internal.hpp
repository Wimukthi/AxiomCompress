#pragma once

// Helpers shared between the src/archive translation units (container.cpp,
// container_formats.cpp, container_zip.cpp). This header is internal to the
// archive engine and is not part of the public API in include/axiom.

#include "axiom/archive.hpp"
#include "core/ensured_directories.hpp"
#include "core/file_meta.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <functional>
#include <unordered_set>
#include <system_error>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace axiom {

// Magic prefix of an .axar archive (also embedded in SFX executables).
inline constexpr std::array<std::uint8_t, 8> kArchiveMagic = {'A', 'X', 'I', 'O',
                                                              'M', 'A', 'R', '\0'};

// ---- built-in format table ---------------------------------------------------

inline constexpr std::size_t kAxarFormatIndex = 0;
inline constexpr std::size_t kZipFormatIndex = 1;
inline constexpr std::size_t kSevenZFormatIndex = 2;
inline constexpr std::size_t kRarFormatIndex = 3;
inline constexpr std::size_t kTarFormatIndex = 4;
inline constexpr std::size_t kIsoFormatIndex = 5;
inline constexpr std::size_t kCabFormatIndex = 6;

inline constexpr std::array<ArchiveFormatInfo, 7> kArchiveFormats{{
    {
        ArchiveFormat::axar,
        "axar",
        "Axiom archive",
        "Axiom archive",
        ".axar",
        L"Axiom archives (*.axar)",
        L"*.axar",
        true,
    },
    {
        ArchiveFormat::zip,
        "zip",
        "ZIP archive",
        "ZIP archive",
        ".zip",
        L"ZIP archives (*.zip)",
        L"*.zip",
        false,
    },
    {
        ArchiveFormat::seven_z,
        "7z",
        "7z archive",
        "7z archive",
        ".7z",
        L"7z archives (*.7z)",
        L"*.7z",
        false,
    },
    {
        ArchiveFormat::rar,
        "rar",
        "RAR archive",
        "RAR archive",
        ".rar",
        L"RAR archives (*.rar;*.r00;*.part*.rar)",
        L"*.rar;*.r00;*.part*.rar",
        false,
    },
    {
        ArchiveFormat::tar,
        "tar",
        "TAR archive",
        "TAR archive",
        ".tar",
        L"TAR archives (*.tar;*.tar.gz;*.tgz;*.tar.xz;*.txz;*.tar.bz2;*.tbz2;*.tar.zst;*.tzst)",
        L"*.tar;*.tar.gz;*.tgz;*.tar.xz;*.txz;*.tar.bz2;*.tbz2;*.tar.zst;*.tzst",
        false,
    },
    {
        ArchiveFormat::iso,
        "iso",
        "ISO image",
        "ISO image",
        ".iso",
        L"ISO images (*.iso)",
        L"*.iso",
        false,
    },
    {
        ArchiveFormat::cab,
        "cab",
        "CAB archive",
        "CAB archive",
        ".cab",
        L"CAB archives (*.cab)",
        L"*.cab",
        false,
    },
}};

// ---- input scanning ------------------------------------------------------------

// One filesystem object queued for archiving, with the archive path it maps to.
struct ScanItem {
    std::filesystem::path absolute;
    std::string archive_path;
    bool is_directory = false;
    bool is_symlink = false;
    std::string symlink_target{};  // verbatim target when is_symlink
    bool is_reparse_point = false; // non-symlink redirecting filesystem object
    // A regular file's size from the directory listing that found it, so the
    // passes that total or match sizes need not ask the filesystem per file.
    // Absent where the scan did not have it; scanned_size_of() then asks.
    std::optional<std::uint64_t> scanned_size{};
};

// Both leave out what options.exclude_patterns and include_patterns name.
void scan_input(const std::filesystem::path& input, std::vector<ScanItem>& items,
                const CompressionOptions& options);
void scan_input_at(const ArchiveInput& input, std::vector<ScanItem>& items,
                   const std::shared_ptr<OperationControl>& operation,
                   const CompressionOptions& options);
std::optional<std::uint64_t> scanned_size_of(const ScanItem& item);
std::uint64_t scanned_file_bytes(const std::vector<ScanItem>& items);
bool open_input_with_retry(std::ifstream& input,
                           const std::filesystem::path& path,
                           unsigned retries,
                           const std::shared_ptr<OperationControl>& operation);
void report_skipped_input(const ScanItem& item,
                          const std::shared_ptr<OperationControl>& operation);

// ---- operation reporting -------------------------------------------------------

void report_operation(const std::shared_ptr<OperationControl>& operation,
                      OperationStage stage,
                      std::uint64_t completed_bytes,
                      std::uint64_t total_bytes,
                      std::uint64_t completed_items,
                      std::uint64_t total_items,
                      std::string current_path = {},
                      std::uint64_t current_file_completed_bytes = 0,
                      std::uint64_t current_file_total_bytes = 0,
                       std::uint64_t throughput_bytes = 0,
                       std::uint64_t compressed_bytes = 0,
                       std::uint64_t compressed_source_bytes = 0,
                       std::uint64_t reused_items = 0,
                       std::uint64_t reused_bytes = 0,
                       std::uint64_t archive_bytes_read = 0);
void operation_checkpoint(const std::shared_ptr<OperationControl>& operation);

// ---- archive path safety -------------------------------------------------------

bool is_safe_relative(const std::string& path);
std::string normalize_archive_path(std::string path, const char* field_name);
bool is_same_or_child(std::string_view candidate, std::string_view parent);
std::string join_archive_path(std::string_view parent, std::string_view child);

// ---- extraction destination safety ----------------------------------------------

bool is_within(const std::filesystem::path& base, const std::filesystem::path& target);
void reject_symlinked_ancestor(const std::filesystem::path& dest_norm,
                               const std::filesystem::path& target);

// Read the contents of chosen files in an archive straight into memory, for
// searching inside them. `select` picks a file by its archive path and size,
// possibly for every file before any is read. Each selected file is then read
// in turn: `begin`, its contents in order through `bytes` (returning false
// ignores the rest of that file), then `end`. Directories and links are never
// offered. Throws what opening or decoding throws, and OperationCancelled once
// `operation` is cancelled.
struct ArchiveFileVisitor {
    std::function<bool(const std::string& path, std::uint64_t size)> select;
    std::function<void(const std::string& path)> begin;
    std::function<bool(std::span<const std::uint8_t> bytes)> bytes;
    std::function<void(const std::string& path)> end;
};
// AXAR: each solid block is decoded once however many selected files it holds.
void read_axar_files(const std::filesystem::path& archive_path, const std::string& password,
                     const ArchiveFileVisitor& visitor,
                     const std::shared_ptr<OperationControl>& operation);
// ZIP: unencrypted Store and Deflate entries; others are not offered.
void read_zip_files(const std::filesystem::path& archive_path,
                    const ArchiveFileVisitor& visitor,
                    const std::shared_ptr<OperationControl>& operation);

// The Mark of the Web one extraction run gives its files, decided once from the
// archive and the caller's policy.
class DownloadMarkPolicy {
public:
    DownloadMarkPolicy(const std::filesystem::path& archive, const ExtractOptions& options)
        : policy_(options.mark_of_the_web) {
        if (policy_ != ExtractOptions::MarkOfTheWeb::off) {
            mark_ = core::read_download_mark(archive);
        }
    }

    // The archive is marked and the policy gives some files a mark.
    bool active() const noexcept { return mark_.has_value(); }
    // The mark `target` gets, or nullptr.
    const std::string* mark_for(const std::filesystem::path& target) const {
        if (!mark_) return nullptr;
        if (policy_ == ExtractOptions::MarkOfTheWeb::risky &&
            !core::is_risky_download_type(target)) {
            return nullptr;
        }
        return &*mark_;
    }

private:
    ExtractOptions::MarkOfTheWeb policy_;
    std::optional<std::string> mark_;
};

// The directory checks one extraction run repeats for every file, made once per
// directory. Checking each ancestor for a link cost one lookup per level, and
// fs::create_directories on a parent that already exists retried every level,
// together most of a millisecond per extracted file.
//
// What the cache remembers stays true while the run itself adds no links: an
// ancestor found to be absent or a real directory is only ever created as a real
// directory by the run. Links an archive stores are made after every file, and
// go through the uncached reject_symlinked_ancestor; anything else that can make
// a reparse point must call clear() first.
class ExtractionPathCache {
public:
    void reject_symlinked_ancestor(const std::filesystem::path& dest_norm,
                                   const std::filesystem::path& target);
    // fs::create_directories(directory, error), at most once per directory.
    void ensure_directory(const std::filesystem::path& directory, std::error_code& error) {
        directories_.ensure(directory, error);
    }
    void clear() noexcept {
        checked_ancestors_.clear();
        directories_.clear();
    }

private:
    std::unordered_set<std::filesystem::path::string_type> checked_ancestors_;
    core::EnsuredDirectories directories_;
};

// ---- misc shared utilities -------------------------------------------------------

std::int64_t to_unix_seconds(std::filesystem::file_time_type stamp);
std::filesystem::file_time_type from_unix_seconds(std::int64_t seconds);

// Atomically replace `destination` with a completed sibling temporary without
// deleting the valid destination first.
void replace_archive_file(const std::filesystem::path& temporary,
                          const std::filesystem::path& destination);

// Offset/size of the archive embedded in an Axiom SFX executable, if any.
std::optional<std::pair<std::uint64_t, std::uint64_t>> sfx_embedded_payload_range(
    const std::filesystem::path& path);
std::optional<std::pair<std::uint64_t, std::uint64_t>> sfx_embedded_archive_range(
    const std::filesystem::path& path);

// Deletes the guarded temporary file on scope exit unless dismissed.
class TempFileGuard {
public:
    explicit TempFileGuard(std::filesystem::path path) : path_(std::move(path)) {}
    ~TempFileGuard() {
        if (active_) {
            std::error_code ec;
            std::filesystem::remove(path_, ec);
        }
    }

    TempFileGuard(const TempFileGuard&) = delete;
    TempFileGuard& operator=(const TempFileGuard&) = delete;

    void dismiss() {
        active_ = false;
    }

private:
    std::filesystem::path path_;
    bool active_ = true;
};

inline void put_u16(ByteVector& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value));
    out.push_back(static_cast<std::uint8_t>(value >> 8));
}

inline std::string lower_ascii(std::string text) {
    for (auto& ch : text) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return text;
}

inline std::wstring lower_ascii(std::wstring text) {
    for (auto& ch : text) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return text;
}

// ---- solid writer layout (shared with the compression estimator) ----------------

// Ordering class the AXAR writer sorts regular files by before filling solid
// blocks: 1 text, 2 executable, 3 raw media, 4 other, 5 already compressed.
int compression_type_class(const std::filesystem::path& path);

// How the AXAR writer cuts a solid stream for these options on this machine.
struct SolidWriterGeometry {
    std::size_t solid_block_size = 0;  // bytes gathered before each compress() call
    std::size_t outer_workers = 1;     // solid blocks encoded concurrently
    std::size_t inner_threads = 1;     // thread_count handed to each compress() call
    std::size_t codec_unit_size = 0;   // largest span that shares one match history
};
SolidWriterGeometry solid_writer_geometry(const CompressionOptions& options);

// Largest span of an input_size-byte compress() call that shares one match
// history. block_options carries the thread_count the call would receive.
std::size_t codec_unit_size(std::size_t input_size,
                            const CompressionOptions& block_options);

// ---- decode-only ZIP entry points -----------------------------------------------

// These entry points deliberately bypass ArchiveProvider. The SFX decode library
// links the ZIP reader without exposing the archive mutation vtable or registry.
using SfxZipPayloadRange = std::optional<std::pair<std::uint64_t, std::uint64_t>>;

ArchiveCapabilities sfx_zip_capabilities(
    const std::filesystem::path& archive_path,
    const std::string& password = {},
    const SfxZipPayloadRange& payload_range = std::nullopt);
std::vector<ArchiveEntry> sfx_zip_list(
    const std::filesystem::path& archive_path,
    const std::string& password = {},
    const SfxZipPayloadRange& payload_range = std::nullopt);
void sfx_zip_test(const std::filesystem::path& archive_path,
                  const DecompressionOptions& options = {},
                  const SfxZipPayloadRange& payload_range = std::nullopt);
void sfx_zip_extract_all(const std::filesystem::path& archive_path,
                         const std::filesystem::path& dest_dir,
                         const ExtractOptions& options = {},
                         const SfxZipPayloadRange& payload_range = std::nullopt);
void sfx_zip_extract_selected(const std::filesystem::path& archive_path,
                              const std::vector<std::string>& entries,
                              const std::filesystem::path& dest_dir,
                              const ExtractOptions& options = {},
                              const SfxZipPayloadRange& payload_range = std::nullopt);

// ---- provider registry glue ------------------------------------------------------

// Entries plus the archive-state bits a capability query needs, from a single
// directory read. Reading the directory of a large deduplicated archive costs
// far more than everything else opening it, so the AXAR provider answers
// capabilities() and list() from one pass rather than four.
struct AxarDirectoryState {
    std::vector<ArchiveEntry> entries;
    std::string comment;
    bool snapshot_repository = false;
    bool deduplicated = false;
    bool locked = false;
    bool encrypted = false;
    bool directory_encrypted = false;
};

AxarDirectoryState read_axar_directory_state(const std::filesystem::path& archive_path,
                                             const std::string& password);

// The built-in ZIP provider singleton, defined in container_zip.cpp.
const ArchiveProvider& zip_archive_provider();

}  // namespace axiom
