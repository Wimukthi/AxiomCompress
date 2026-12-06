#include "axiom/archive.hpp"
#include "axiom/axiom.hpp"
#include "axiom/archive.hpp"
#include "axiom/version.hpp"
#include "core/cpu.hpp"
#include "core/crypto.hpp"
#include "core/exclusive_file.hpp"
#include "core/progress_rate.hpp"
#include "core/path_text.hpp"
#include "core/windows_time.hpp"
#include "archive/sfx_image.hpp"
#include "sfx/sfx_config.hpp"
#ifdef _WIN32
#include "sfx/module_file.hpp"
#endif

#include <array>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {

namespace fs = std::filesystem;
fs::path executable_path;
bool interactive_command_active = false;

void print_usage() {
    std::cerr <<
        "axiomc - Axiom archiver\n"
        "\n"
        "Archive commands:\n"
        "  axiomc a [options] <archive.axar|-> <input>... create, or add/replace into an existing archive\n"
        "                                                  '-' writes a sequential AXAR stream to stdout\n"
        "  axiomc u [options] <archive.axar> <input>...   update: add new + replace newer (by mtime)\n"
        "  axiomc f [options] <archive.axar> <input>...   fresh: replace newer only, never add new\n"
        "  axiomc s [options] <archive.axar> <input>...   sync: mirror inputs (add/replace + delete missing)\n"
        "  axiomc delete [options] <archive.axar> <path>...  remove entries (dir removes its subtree)\n"
        "  axiomc repack [options] <archive.axar>          rebuild, reclaiming replaced/deleted space\n"
        "  axiomc snapshot create [options] <archive> <name> <input>...  create a deduplicated snapshot repository\n"
        "  axiomc snapshot add [options] <archive> <name> <input>...     append a snapshot\n"
        "  axiomc snapshot list [-p <password>] <archive>               list snapshots\n"
        "  axiomc snapshot diff [-p <password>] <archive> <from> <to>  compare snapshots\n"
        "  axiomc snapshot restore [options] <archive> <name> <dest>   restore a snapshot\n"
        "  axiomc snapshot prune [options] <archive> <name>...         remove old snapshots\n"
        "  axiomc comment [-p <password>] <archive.axar> [text]\n"
        "                                                  show, or set, the archive comment\n"
        "  axiomc lock [-p <password>] <archive.axar>     mark the archive read-only (no unlock)\n"
        "  axiomc password-add [-p <current>] <archive> <new>\n"
        "  axiomc password-remove [-p <current>] <archive> <remove>\n"
        "  axiomc password-change [-p <current>] <archive> <new>\n"
        "  axiomc recovery <archive.axar> [percent]        show/set recovery redundancy (0 removes)\n"
        "  axiomc repair <archive.axar>                    repair damage using its recovery record\n"
        "  axiomc split <archive.axar> <size> [rev-count]  create numbered/recovery volumes\n"
        "  axiomc join <any-volume> <archive.axar>         join or reconstruct a volume set\n"
        "  axiomc x [options] <archive.axar> [dest-dir]   extract (default: current dir)\n"
        "  axiomc l <archive.axar>                         list contents\n"
        "  axiomc capture-report [-p <password>] <archive.axar>  show source-capture warnings\n"
        "  axiomc t [options] <archive.axar>               test integrity\n"
        "  axiomc keygen <secret.key> <public.key>          generate an archive signing key\n"
        "  axiomc sign [options] <archive.axar> <secret.key> sign an archive\n"
        "  axiomc verify [options] <archive.axar> [public.key] verify authenticity\n"
        "  axiomc sfx [--config <file>] [--stub full|mini] <archive> <output.exe>\n"
        "                                              create a self-extractor\n"
        "\n"
        "Single-stream commands:\n"
        "  axiomc c [options] <input> <output.axc>         compress one stream\n"
        "  axiomc d [options] <input.axc> <output>         decompress one stream\n"
        "\n"
        "General:\n"
        "  axiomc --version | -V | version                 print the version and exit\n"
        "  axiomc --help | -h | help                       show this help\n"
        "\n"
        "Encryption:\n"
        "  -p, --password STR  encrypt blocks on 'a' (create); supply to read 'x'/'t'/'l'\n"
        "                      AXAR uses Argon2id + XChaCha20-Poly1305; ZIP uses WinZip AES-256\n"
        "  --encrypt-names     AXAR only: also encrypt the directory (ZIP names stay visible)\n"
        "\n"
        "Compression options (a, c):\n"
        "  --method NAME       axiom (default), zstd, lzma2, deflate, or store\n"
        "  --level N           1=fastest .. 9=max ratio (default 5)\n"
        "  --codec-level N     native level: zstd -5..22; lzma2/deflate 0..9\n"
        "  --fast (=1)         --max (=9)\n"
        "  --threads N        --block-size SIZE   --parallel\n"
        "                      LZMA2 solid blocks >4 GiB through 64 GiB are disk-staged\n"
        "  --chain-depth N    --nice N            (Axiom search / LZMA2 fast bytes)\n"
        "  --lazy / --no-lazy  --fast-entropy     (override level knobs)\n"
        "  --profile                              c only: print codec phase timings\n"
        "  --fast-lz          --no-filters        (byte-token profile / disable file filters)\n"
        "  --window SIZE                          (Axiom window / LZMA2 dictionary, up to 4 GiB;\n"
        "                                          LZMA2 holds it to --block-size, so raise both)\n"
        "  --lzma-mf MODE                         LZMA2 match finder: bt4 or hc4\n"
        "  --swarm                                (levels 1-6, 8-9: cores cooperate\n"
        "                                          inside large blocks; level 7 ignores it)\n"
        "  --recovery N                           add 1..100% Reed-Solomon recovery data\n"
        "  --dedup                                create an AXAR with live content-defined deduplication\n"
        "  --keyed-chunks / --plain-chunks        chunk IDs keyed by the archive password (default: keyed)\n"
        "  --chunk-min SIZE --chunk-average SIZE  --chunk-max SIZE\n"
        "                                          content-defined chunk geometry\n"
        "  --no-sparse                             do not capture sparse allocation maps\n"
        "  --strict-metadata                       fail if source metadata cannot be captured\n"
        "  --bt                                   (binary-tree match finder)\n"
        "  --optimal          --optimal-depth N   --optimal-candidates N\n"
        "\n"
        "Choosing files (a, u, f, s):\n"
        "  -x, --exclude PATTERN   leave out matching files and folders, repeatable:\n"
        "                          \"*.tmp\" by name anywhere, \"src/build\" by path, \"cache/\" folders only\n"
        "  -i, --include PATTERN   keep only matching files (with the folders that hold them)\n"
        "  --exclude-from FILE     --include-from FILE   one pattern per line\n"
        "  @FILE                   read inputs from FILE, one path per line\n"
        "\n"
        "Decompression options (d, x, t):\n"
        "  --threads N        default 0 = all hardware threads\n"
        "  --overwrite MODE   extract only: fail (default), skip, all\n"
        "  --include PATH     extract only: select an archive path (repeatable)\n"
        "  --strict-metadata  extract only: fail if sparse fidelity or capture report is incomplete\n"
        "  --restore-privileged  extract/restore only: also restore set-user-ID/set-group-ID bits\n"
        "                     and security.*/trusted.*/system.* xattrs (trusted archives only)\n"
        "  --mark-of-the-web MODE  extract/restore only, Windows: when the archive was\n"
        "                     downloaded, mark all (default), risky, or off extracted files\n"
        "  --max-output SIZE  refuse a stream or solid block that declares more decoded bytes\n"
        "                     (default 4G); lower it for archives you do not trust\n";
}

bool stream_is_terminal(FILE* stream) {
#ifdef _WIN32
    return _isatty(_fileno(stream)) != 0;
#else
    return isatty(fileno(stream)) != 0;
#endif
}

bool console_colors_enabled() {
    static const bool enabled = [] {
        if (!stream_is_terminal(stdout)) {
            return false;
        }
#ifdef _WIN32
        HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
        if (output == INVALID_HANDLE_VALUE || output == nullptr) {
            return false;
        }
        DWORD mode = 0;
        if (!GetConsoleMode(output, &mode)) {
            return false;
        }
        if ((mode & ENABLE_VIRTUAL_TERMINAL_PROCESSING) == 0) {
            if (!SetConsoleMode(output, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) {
                return false;
            }
        }
#endif
        return true;
    }();
    return enabled;
}

const char* color(const char* sequence) {
    return console_colors_enabled() ? sequence : "";
}

constexpr const char* kColorReset = "\x1b[0m";
constexpr const char* kColorMuted = "\x1b[90m";
constexpr const char* kColorBright = "\x1b[97;1m";
constexpr const char* kColorAmber = "\x1b[38;2;255;191;0m";
constexpr const char* kColorGreen = "\x1b[32;1m";
constexpr const char* kColorRed = "\x1b[31;1m";

const char* stage_name(axiom::OperationStage stage) {
    switch (stage) {
        case axiom::OperationStage::scanning: return "Scanning";
        case axiom::OperationStage::estimating: return "Estimating";
        case axiom::OperationStage::comparing: return "Comparing";
        case axiom::OperationStage::reading: return "Reading";
        case axiom::OperationStage::copying: return "Copying";
        case axiom::OperationStage::compressing: return "Compressing";
        case axiom::OperationStage::writing: return "Writing";
        case axiom::OperationStage::testing: return "Testing";
        case axiom::OperationStage::extracting: return "Extracting";
        case axiom::OperationStage::transferring: return "Transferring";
        case axiom::OperationStage::recovering: return "Recovery";
        case axiom::OperationStage::committing: return "Committing";
        case axiom::OperationStage::finalizing: return "Finalizing";
    }
    return "Working";
}

std::string format_bytes_per_second(double bytes_per_second) {
    if (bytes_per_second <= 0.0) return "-";
    constexpr std::array<const char*, 5> units{"B/s", "KiB/s", "MiB/s", "GiB/s", "TiB/s"};
    std::size_t unit = 0;
    while (bytes_per_second >= 1024.0 && unit + 1 < units.size()) {
        bytes_per_second /= 1024.0;
        ++unit;
    }
    std::ostringstream out;
    out << std::fixed << std::setprecision(bytes_per_second < 10.0 && unit > 0 ? 1 : 0)
        << bytes_per_second << ' ' << units[unit];
    return out.str();
}

std::string format_bytes(std::uint64_t bytes) {
    double value = static_cast<double>(bytes);
    constexpr std::array<const char*, 5> units{"B", "KiB", "MiB", "GiB", "TiB"};
    std::size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < units.size()) {
        value /= 1024.0;
        ++unit;
    }
    std::ostringstream out;
    out << std::fixed << std::setprecision(value < 10.0 && unit > 0 ? 1 : 0)
        << value << ' ' << units[unit];
    return out.str();
}

int terminal_columns() {
#ifdef _WIN32
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (output != INVALID_HANDLE_VALUE && output != nullptr) {
        CONSOLE_SCREEN_BUFFER_INFO info{};
        if (GetConsoleScreenBufferInfo(output, &info)) {
            return std::max<int>(40, info.srWindow.Right - info.srWindow.Left + 1);
        }
    }
#endif
    return 100;
}

std::string shorten_middle(std::string text, std::size_t maximum) {
    if (text.size() <= maximum) return text;
    if (maximum <= 3) return text.substr(0, maximum);
    const std::size_t head = (maximum - 3) / 2;
    const std::size_t tail = maximum - 3 - head;
    return text.substr(0, head) + "..." + text.substr(text.size() - tail);
}

class TerminalProgressDisplay {
public:
    explicit TerminalProgressDisplay(std::string action)
        : action_(std::move(action)),
          started_(std::chrono::steady_clock::now()),
          last_draw_(started_) {}

    void start() {
        std::lock_guard lock(mutex_);
        draw_line_locked("Starting " + action_ + "...");
    }

    void report(const axiom::OperationProgress& progress) {
        std::lock_guard lock(mutex_);
        latest_ = progress;
        const auto now = std::chrono::steady_clock::now();
        const bool finished = progress.total_bytes > 0 &&
                              progress.completed_bytes >= progress.total_bytes;
        const bool item_finished = progress.total_items > 0 &&
                                   progress.completed_items >= progress.total_items;
        if (!finished && !item_finished &&
            now - last_draw_ < std::chrono::milliseconds(80)) {
            return;
        }
        last_draw_ = now;
        rate_.update(progress, now);
        draw_line_locked(render(progress));
    }

    void finish(bool ok) {
        std::lock_guard lock(mutex_);
        if (finished_) return;
        finished_ = true;
        const auto now = std::chrono::steady_clock::now();
        const double seconds =
            std::chrono::duration<double>(now - started_).count();
        std::ostringstream line;
        line << (ok ? color(kColorGreen) : color(kColorRed))
             << (ok ? "Done" : "Stopped") << color(kColorReset)
             << color(kColorMuted) << "  " << action_ << " in "
             << std::fixed << std::setprecision(seconds < 10.0 ? 1 : 0)
             << seconds << 's' << color(kColorReset);
        draw_line_locked(line.str());
        std::cout << '\n' << std::flush;
        line_width_ = 0;
    }

private:
    std::string render(const axiom::OperationProgress& progress) const {
        const bool has_byte_total = progress.total_bytes > 0;
        const bool has_item_total = progress.total_items > 0;
        double fraction = 0.0;
        if (has_byte_total) {
            fraction = std::min(1.0, static_cast<double>(progress.completed_bytes) /
                                     static_cast<double>(progress.total_bytes));
        } else if (has_item_total) {
            fraction = std::min(1.0, static_cast<double>(progress.completed_items) /
                                     static_cast<double>(progress.total_items));
        }

        constexpr int bar_width = 24;
        const int filled = static_cast<int>(fraction * bar_width + 0.5);
        std::string bar;
        bar.reserve(bar_width);
        for (int index = 0; index < bar_width; ++index) {
            bar.push_back(index < filled ? '#' : '-');
        }

        std::ostringstream line;
        line << color(kColorAmber) << stage_name(progress.stage) << color(kColorReset)
             << " [" << bar << "] ";
        if (has_byte_total || has_item_total) {
            line << std::setw(5) << std::fixed << std::setprecision(1)
                 << (fraction * 100.0) << "%  ";
        } else {
            line << "      ";
        }

        if (has_byte_total) {
            line << format_bytes(progress.completed_bytes) << " / "
                 << format_bytes(progress.total_bytes);
            // Shared with the GUI through ProgressRateTracker: a trailing
            // window over throughput_bytes, not completed_bytes divided by
            // total elapsed time. The old cumulative average both lagged a
            // speed change permanently and read 0 B/s while the first solid
            // block was still being assembled.
            if (const double rate = rate_.rate(); rate > 0.0) {
                line << "  " << format_bytes_per_second(rate);
            }
        } else if (progress.completed_bytes > 0) {
            line << format_bytes(progress.completed_bytes);
        }

        if (has_item_total) {
            if (has_byte_total || progress.completed_bytes > 0) line << "  ";
            line << progress.completed_items << '/' << progress.total_items << " items";
        } else if (progress.completed_items > 0) {
            if (has_byte_total || progress.completed_bytes > 0) line << "  ";
            line << progress.completed_items << " items";
        }

        if (progress.reused_items > 0) {
            line << color(kColorMuted) << "  reused "
                 << format_bytes(progress.reused_bytes) << " ("
                 << progress.reused_items << " items)" << color(kColorReset);
        }

        if (progress.archive_bytes_read > 0 &&
            (progress.stage == axiom::OperationStage::testing ||
             progress.stage == axiom::OperationStage::extracting)) {
            line << color(kColorMuted) << "  archive read "
                 << format_bytes(progress.archive_bytes_read)
                 << color(kColorReset);
        }

        if (progress.current_file_total_bytes > 0) {
            const double file_fraction = std::min(
                1.0, static_cast<double>(progress.current_file_completed_bytes) /
                         static_cast<double>(progress.current_file_total_bytes));
            line << color(kColorMuted) << "  file " << std::fixed << std::setprecision(1)
                 << (file_fraction * 100.0) << "% "
                 << format_bytes(progress.current_file_completed_bytes) << " / "
                 << format_bytes(progress.current_file_total_bytes) << color(kColorReset);
        }

        if (!progress.current_path.empty()) {
            std::string current = progress.current_path;
            std::replace(current.begin(), current.end(), '\\', '/');
            line << color(kColorMuted) << "  " << shorten_middle(current, 36)
                 << color(kColorReset);
        }
        return line.str();
    }

    void draw_line_locked(const std::string& line) {
        std::string visible = line;
        const int columns = terminal_columns();
        const std::size_t maximum = columns > 4 ? static_cast<std::size_t>(columns - 1) : 79;
        if (visible.size() > maximum) visible = shorten_middle(visible, maximum);
        std::cout << '\r' << visible;
        const std::size_t clear = line_width_ > visible.size()
            ? line_width_ - visible.size()
            : 0;
        if (clear > 0) {
            std::cout << std::string(clear, ' ');
        }
        std::cout << std::flush;
        line_width_ = visible.size();
    }

    std::mutex mutex_;
    std::string action_;
    std::chrono::steady_clock::time_point started_;
    std::chrono::steady_clock::time_point last_draw_;
    axiom::ProgressRateTracker rate_;
    axiom::OperationProgress latest_;
    std::size_t line_width_ = 0;
    bool finished_ = false;
};

class ScopedInteractiveProgress {
public:
    // `collect_warnings` is for commands that report what they could not do: without
    // a terminal there is nothing to draw, but the operation is still created so
    // that its warnings can be printed by print_warnings().
    explicit ScopedInteractiveProgress(std::string action, bool collect_warnings = false) {
        if (!interactive_command_active || !stream_is_terminal(stdout)) {
            if (collect_warnings) control_ = std::make_shared<axiom::OperationControl>();
            return;
        }
        display_ = std::make_shared<TerminalProgressDisplay>(std::move(action));
        control_ = std::make_shared<axiom::OperationControl>();
        telemetry_thread_ = std::jthread(
            [control = control_, display = display_](std::stop_token stop) {
                std::uint64_t sequence = 0;
                while (!stop.stop_requested()) {
                    if (auto progress = control->latest_progress();
                        progress && progress->sequence != sequence) {
                        sequence = progress->sequence;
                        display->report(*progress);
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(80));
                }
            }
        );
        display_->start();
    }

    ~ScopedInteractiveProgress() {
        finish(false);
    }

    ScopedInteractiveProgress(const ScopedInteractiveProgress&) = delete;
    ScopedInteractiveProgress& operator=(const ScopedInteractiveProgress&) = delete;

    std::shared_ptr<axiom::OperationControl> operation() const {
        return control_;
    }

    bool active() const {
        return control_ != nullptr;
    }

    void complete() {
        finish(true);
    }

    // The warnings the operation collected (metadata that could not be restored,
    // links that could not be created, ...), one line each on stderr. A long list
    // is cut so a log of thousands of similar warnings stays readable. Paths come
    // from the archive, so control characters are not passed to the terminal.
    // Returns how many warnings there were.
    std::size_t print_warnings() const {
        if (!control_) return 0;
        const auto warnings = control_->warnings();
        constexpr std::size_t kShown = 25;
        const auto printable = [](std::string text) {
            for (auto& ch : text) {
                if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7F) ch = '?';
            }
            return text;
        };
        for (std::size_t i = 0; i < warnings.size() && i < kShown; ++i) {
            std::cerr << "axiomc: warning: ";
            if (!warnings[i].path.empty()) std::cerr << printable(warnings[i].path) << ": ";
            std::cerr << printable(warnings[i].message) << '\n';
        }
        if (warnings.size() > kShown) {
            std::cerr << "axiomc: " << (warnings.size() - kShown)
                      << " more warning(s) not shown\n";
        }
        return warnings.size();
    }

private:
    void finish(bool ok) {
        if (finished_) return;
        finished_ = true;
        telemetry_thread_.request_stop();
        if (telemetry_thread_.joinable()) telemetry_thread_.join();
        if (control_ && display_) {
            if (auto progress = control_->latest_progress()) display_->report(*progress);
        }
        if (display_) {
            display_->finish(ok);
        }
    }

    std::shared_ptr<TerminalProgressDisplay> display_;
    std::shared_ptr<axiom::OperationControl> control_;
    std::jthread telemetry_thread_;
    bool finished_ = false;
};

struct InteractiveCommandScope {
    InteractiveCommandScope() : previous(interactive_command_active) {
        interactive_command_active = true;
    }
    ~InteractiveCommandScope() {
        interactive_command_active = previous;
    }

    bool previous = false;
};

constexpr std::size_t kCompressionTelemetryPhaseCount =
    static_cast<std::size_t>(axiom::CompressionTelemetryPhase::entropy_encoding) + 1;

const char* compression_telemetry_phase_name(axiom::CompressionTelemetryPhase phase) {
    switch (phase) {
        case axiom::CompressionTelemetryPhase::block_total: return "block-total";
        case axiom::CompressionTelemetryPhase::parallel_blocks: return "parallel-blocks";
        case axiom::CompressionTelemetryPhase::lz77_greedy: return "lz77-greedy";
        case axiom::CompressionTelemetryPhase::lz77_optimal: return "lz77-optimal";
        case axiom::CompressionTelemetryPhase::lz77_optimal_dp:
            return "lz77-optimal-dp";
        case axiom::CompressionTelemetryPhase::lz77_optimal_candidates:
            return "lz77-optimal-candidates";
        case axiom::CompressionTelemetryPhase::lz77_optimal_reconstruction:
            return "lz77-optimal-reconstruction";
        case axiom::CompressionTelemetryPhase::candidate_encoding:
            return "candidate-encoding";
        case axiom::CompressionTelemetryPhase::entropy_encoding:
            return "entropy-encoding";
    }
    return "unknown";
}

class CompressionProfile {
public:
    void record(const axiom::CompressionTelemetryEvent& event) {
        const auto index = static_cast<std::size_t>(event.phase);
        if (index >= kCompressionTelemetryPhaseCount) return;
        std::lock_guard lock(mutex_);
        nanoseconds_[index] += event.elapsed_nanoseconds;
        input_bytes_[index] += event.input_bytes;
        ++events_[index];
    }

    void print() {
        std::lock_guard lock(mutex_);
        std::cout << "\nCompression profile\n";
        for (std::size_t index = 0; index < kCompressionTelemetryPhaseCount; ++index) {
            if (events_[index] == 0) continue;
            const auto phase = static_cast<axiom::CompressionTelemetryPhase>(index);
            const double seconds = static_cast<double>(nanoseconds_[index]) / 1.0e9;
            std::cout << "  " << compression_telemetry_phase_name(phase)
                      << ": " << std::fixed << std::setprecision(3) << seconds << " s"
                      << "  " << events_[index] << " event(s)"
                      << "  " << input_bytes_[index] << " input bytes\n";
        }
    }

private:
    std::mutex mutex_;
    std::array<std::uint64_t, kCompressionTelemetryPhaseCount> nanoseconds_{};
    std::array<std::uint64_t, kCompressionTelemetryPhaseCount> input_bytes_{};
    std::array<std::uint64_t, kCompressionTelemetryPhaseCount> events_{};
};

void print_splash() {
    std::cout <<
        color(kColorAmber) <<
        "     ___        _                \n"
        "    / _ \\__  __(_) ___  _ __ ___ \n"
        "   / /_)/\\ \\/ /| |/ _ \\| '_ ` _ \\\n"
        "  / ___/  >  < | | (_) | | | | | |\n"
        "  \\/     /_/\\_\\|_|\\___/|_| |_| |_|\n" <<
        color(kColorReset) << '\n' <<
        color(kColorAmber) << "        Axiom" << color(kColorBright) << " Command Shell"
        << color(kColorReset) << '\n' <<
        color(kColorMuted) << "        Native archive tools for Windows and terminals"
        << color(kColorReset) << "\n\n" <<
        color(kColorMuted) << "  Version:   " << color(kColorAmber) << axiom::kVersion << '\n' <<
        color(kColorMuted) << "  Build:     " << color(kColorAmber) << __DATE__ << ' ' << __TIME__ << '\n' <<
        color(kColorMuted) << "  Author:    " << color(kColorAmber) << axiom::kAuthorName << '\n' <<
        color(kColorMuted) << "  CPU:       " << color(kColorAmber)
        << axiom::core::cpu_features_string() << color(kColorReset) << "\n\n"
        "  type \"help\" for commands, \"exit\" to quit\n\n";
}

void print_interactive_help() {
    std::cout <<
        "Interactive commands:\n"
        "  help                         show full command help\n"
        "  version                      print the version and exit\n"
        "  clear                        clear the console\n"
        "  pwd                          print the current working directory\n"
        "  cd <dir>                     change the current working directory\n"
        "  exit | quit                  leave the prompt\n"
        "\n"
        "Examples:\n"
        "  a archive.axar folder file.txt\n"
        "  l archive.axar\n"
        "  t archive.axar\n"
        "  x --overwrite skip archive.axar out\n"
        "  a --level 9 --threads 0 backup.axar D:\\data\n"
        "\n";
}

std::string trim_ascii(std::string value) {
    const auto first = std::find_if_not(value.begin(), value.end(), [](unsigned char ch) {
        return std::isspace(ch) != 0;
    });
    const auto last = std::find_if_not(value.rbegin(), value.rend(), [](unsigned char ch) {
        return std::isspace(ch) != 0;
    }).base();
    if (first >= last) return {};
    return std::string(first, last);
}

std::vector<std::string> split_interactive_command(std::string_view line) {
    std::vector<std::string> result;
    std::string current;
    bool in_quotes = false;

    for (std::size_t index = 0; index < line.size(); ++index) {
        const char ch = line[index];
        if (ch == '\\') {
            if (index + 1 < line.size() &&
                (line[index + 1] == '"' || line[index + 1] == '\\')) {
                current.push_back(line[++index]);
            } else {
                current.push_back(ch);
            }
            continue;
        }
        if (ch == '"') {
            in_quotes = !in_quotes;
            continue;
        }
        if (!in_quotes && std::isspace(static_cast<unsigned char>(ch)) != 0) {
            if (!current.empty()) {
                result.push_back(std::move(current));
                current.clear();
            }
            continue;
        }
        current.push_back(ch);
    }
    if (in_quotes) {
        throw std::runtime_error("unterminated quote");
    }
    if (!current.empty()) result.push_back(std::move(current));
    return result;
}

std::size_t parse_size(const std::string& value) {
    // A whole number with an optional K, M or G. std::stoull alone would take
    // "-1" as 2^64-1, "12abc" as 12 and "1.5m" as 1 MiB without a word.
    std::string digits = value;
    std::size_t multiplier = 1;
    if (!digits.empty()) {
        const char suffix = digits.back();
        if (suffix == 'k' || suffix == 'K') {
            multiplier = 1024;
            digits.pop_back();
        } else if (suffix == 'm' || suffix == 'M') {
            multiplier = 1024 * 1024;
            digits.pop_back();
        } else if (suffix == 'g' || suffix == 'G') {
            multiplier = static_cast<std::size_t>(1024) * 1024 * 1024;
            digits.pop_back();
        }
    }
    if (digits.empty() ||
        !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) {
        throw std::runtime_error("'" + value +
                                 "' is not a size: use a whole number, optionally with K, M or G");
    }
    unsigned long long parsed_value = 0;
    try {
        parsed_value = std::stoull(digits);
    } catch (const std::out_of_range&) {
        throw std::runtime_error("'" + value + "' is too large");
    }
    if (parsed_value > std::numeric_limits<std::size_t>::max() / multiplier) {
        throw std::invalid_argument("size exceeds this build's address space");
    }
    return static_cast<std::size_t>(parsed_value * multiplier);
}

// Reads exactly Size bytes into `key`. The stream is unbuffered so that a secret
// is not also copied into a heap buffer that nothing wipes; `key` is wiped again
// when the file is not a key.
template <std::size_t Size>
void read_key(const fs::path& path, std::array<std::uint8_t, Size>& key) {
    std::ifstream input;
    input.rdbuf()->pubsetbuf(nullptr, 0);
    input.open(path, std::ios::binary);
    if (!input || !input.read(reinterpret_cast<char*>(key.data()),
                              static_cast<std::streamsize>(key.size())) ||
        input.peek() != std::char_traits<char>::eof()) {
        axiom::core::secure_wipe(key);
        throw std::runtime_error("invalid signing key file: " +
                                 axiom::core::path_to_utf8(path));
    }
}

// Creates a new key file; an existing one (or a link in its place) is never
// overwritten or followed. A secret key is readable by its owner alone.
template <std::size_t Size>
void write_key(const fs::path& path, const std::array<std::uint8_t, Size>& key,
               bool secret) {
    axiom::core::ExclusiveFile file;
    std::error_code error;
    switch (file.create_new(path, error, secret)) {
        case axiom::core::ExclusiveFile::Create::created:
            break;
        case axiom::core::ExclusiveFile::Create::exists:
            throw std::runtime_error("refusing to overwrite an existing file: " +
                                     axiom::core::path_to_utf8(path));
        case axiom::core::ExclusiveFile::Create::failed:
            throw std::runtime_error("cannot write signing key file: " +
                                     axiom::core::path_to_utf8(path) + ": " + error.message());
    }
    if (!file.write(key) || !file.sync() || !file.close()) {
        std::error_code ignored;
        fs::remove(path, ignored);
        throw std::runtime_error("cannot write signing key file: " +
                                 axiom::core::path_to_utf8(path));
    }
}

// The lines of a list file: inputs or patterns, one a line, without blank
// lines and lines starting with '#'. A UTF-8 byte order mark is ignored.
std::vector<std::string> read_list_file(const std::string& name) {
    std::ifstream input(fs::path(name), std::ios::binary);
    if (!input) throw std::runtime_error("cannot read list file: " + name);
    std::vector<std::string> lines;
    std::string line;
    bool first = true;
    while (std::getline(input, line)) {
        if (first && line.rfind("\xEF\xBB\xBF", 0) == 0) line.erase(0, 3);
        first = false;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        const auto start = line.find_first_not_of(" \t");
        if (start == std::string::npos || line[start] == '#') continue;
        lines.push_back(line.substr(start));
    }
    return lines;
}

// The inputs of an add, update or sync: each argument, with "@file" read as a
// list of paths.
std::vector<fs::path> input_paths(const std::vector<std::string>& args, std::size_t first) {
    std::vector<fs::path> inputs;
    for (std::size_t k = first; k < args.size(); ++k) {
        if (args[k].size() > 1 && args[k].front() == '@') {
            for (const auto& line : read_list_file(args[k].substr(1))) inputs.emplace_back(line);
        } else {
            inputs.emplace_back(args[k]);
        }
    }
    if (inputs.empty()) throw std::runtime_error("no inputs: the list file is empty");
    return inputs;
}

// Pulls recognized compression flags out of args, leaving positional arguments.
bool take_compression_flags(std::vector<std::string>& args,
                            axiom::CompressionOptions& options,
                            bool* profile = nullptr,
                            bool allow_content_dedup = false) {
    // First pass: pick the effort level (default 5) and apply its preset, so the
    // remaining explicit flags below act as overrides regardless of ordering.
    int level = 5;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--fast") {
            level = 1;
        } else if (args[i] == "--max") {
            level = 9;
        } else if (args[i] == "--level" && i + 1 < args.size()) {
            level = static_cast<int>(parse_size(args[i + 1]));
        }
    }
    axiom::apply_compression_level(options, level);

    std::vector<std::string> positionals;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        auto next = [&](const char* name) -> std::string {
            if (i + 1 >= args.size()) {
                throw std::runtime_error(std::string("missing value for ") + name);
            }
            return args[++i];
        };

        if (arg == "--method") {
            const auto method = next("--method");
            if (method == "axiom") {
                options.method = axiom::CompressionMethod::axiom;
            } else if (method == "zstd" || method == "zstandard") {
                options.method = axiom::CompressionMethod::zstandard;
            } else if (method == "lzma2") {
                options.method = axiom::CompressionMethod::lzma2;
            } else if (method == "deflate") {
                options.method = axiom::CompressionMethod::deflate;
            } else if (method == "store") {
                options.method = axiom::CompressionMethod::store;
            } else {
                throw std::runtime_error(
                    "--method must be axiom, zstd, lzma2, deflate, or store");
            }
        } else if (arg == "--codec-level") {
            const auto value = next("--codec-level");
            std::size_t consumed = 0;
            try {
                options.codec_level = std::stoi(value, &consumed);
            } catch (const std::exception&) {
                throw std::runtime_error("--codec-level must be an integer");
            }
            if (consumed != value.size()) {
                throw std::runtime_error("--codec-level must be an integer");
            }
        } else if (arg == "--level") {
            (void)next("--level");  // already applied in the first pass
        } else if (arg == "--fast" || arg == "--max") {
            // already applied in the first pass
        } else if (arg == "--lazy") {
            options.lazy_matching = true;
        } else if (arg == "--no-lazy") {
            options.lazy_matching = false;
        } else if (arg == "--fast-entropy") {
            options.fast_entropy = true;
        } else if (arg == "--fast-lz") {
            options.use_fast_lz = true;
            options.use_tree_matcher = false;
            options.enable_optimal_parser = false;
        } else if (arg == "--no-filters") {
            options.enable_file_filters = false;
        } else if (arg == "--threads") {
            options.thread_count = parse_size(next("--threads"));
        } else if (arg == "-p" || arg == "--password") {
            options.password = next(arg.c_str());
        } else if (arg == "--encrypt-names" || arg == "--encrypt-header") {
            options.encrypt_header = true;
        } else if (arg == "--block-size") {
            options.block_size = parse_size(next("--block-size"));
            options.auto_block_size_for_threads = false;
        } else if (arg == "--recovery") {
            options.recovery_percent = static_cast<unsigned>(parse_size(next("--recovery")));
            if (options.recovery_percent > 100) {
                throw std::runtime_error("--recovery must be between 0 and 100");
            }
        } else if (arg == "--exclude" || arg == "-x") {
            options.exclude_patterns.push_back(next("--exclude"));
        } else if (arg == "--include" || arg == "-i") {
            options.include_patterns.push_back(next("--include"));
        } else if (arg == "--exclude-from") {
            for (auto& line : read_list_file(next("--exclude-from"))) {
                options.exclude_patterns.push_back(std::move(line));
            }
        } else if (arg == "--include-from") {
            for (auto& line : read_list_file(next("--include-from"))) {
                options.include_patterns.push_back(std::move(line));
            }
        } else if (arg == "--dedup") {
            if (!allow_content_dedup) {
                throw std::invalid_argument(
                    "--dedup is only supported by 'axiomc a' when creating a new AXAR");
            }
            options.enable_content_dedup = true;
        } else if (arg == "--keyed-chunks") {
            options.keyed_chunk_ids = true;
        } else if (arg == "--plain-chunks") {
            options.keyed_chunk_ids = false;
        } else if (arg == "--chunk-min") {
            options.snapshot_min_chunk_size = parse_size(next("--chunk-min"));
        } else if (arg == "--chunk-average") {
            options.snapshot_average_chunk_size = parse_size(next("--chunk-average"));
        } else if (arg == "--chunk-max") {
            options.snapshot_max_chunk_size = parse_size(next("--chunk-max"));
        } else if (arg == "--no-sparse") {
            options.preserve_sparse_files = false;
        } else if (arg == "--strict-metadata") {
            options.strict_metadata = true;
        } else if (arg == "--profile") {
            if (profile == nullptr) {
                std::cerr << "axiomc: unknown option " << arg << '\n';
                return false;
            }
            *profile = true;
        } else if (arg == "--chain-depth") {
            options.max_chain_depth = parse_size(next("--chain-depth"));
        } else if (arg == "--nice") {
            options.nice_length = parse_size(next("--nice"));
            options.lzma_fast_bytes = options.nice_length;
        } else if (arg == "--window") {
            options.window_size = parse_size(next("--window"));
            if (static_cast<std::uint64_t>(options.window_size) >
                (std::uint64_t{1} << 32)) {
                throw std::runtime_error(
                    "--window must be no larger than 4 GiB");
            }
            options.lzma_dictionary_size = options.window_size;
        } else if (arg == "--lzma-mf") {
            const auto mode = next("--lzma-mf");
            if (mode == "bt4") {
                options.lzma_binary_tree = true;
            } else if (mode == "hc4") {
                options.lzma_binary_tree = false;
            } else {
                throw std::runtime_error("--lzma-mf must be bt4 or hc4");
            }
        } else if (arg == "--bt") {
            options.use_tree_matcher = true;
        } else if (arg == "--swarm") {
            options.swarm_parse = true;
        } else if (arg == "--parallel") {
            options.force_parallel_blocks = true;
        } else if (arg == "--optimal") {
            options.enable_optimal_parser = true;
        } else if (arg == "--optimal-depth") {
            options.enable_optimal_parser = true;
            options.optimal_chain_depth = parse_size(next("--optimal-depth"));
        } else if (arg == "--optimal-candidates") {
            options.enable_optimal_parser = true;
            options.max_parser_candidates = parse_size(next("--optimal-candidates"));
        } else if (arg.rfind("--", 0) == 0) {
            std::cerr << "axiomc: unknown option " << arg << '\n';
            return false;
        } else {
            positionals.push_back(arg);
        }
    }
    if (options.codec_level != axiom::kAutomaticCodecLevel) {
        const bool valid =
            (options.method == axiom::CompressionMethod::zstandard &&
             options.codec_level >= -5 && options.codec_level <= 22) ||
            ((options.method == axiom::CompressionMethod::lzma2 ||
              options.method == axiom::CompressionMethod::deflate) &&
             options.codec_level >= 0 && options.codec_level <= 9);
        if (!valid) {
            throw std::runtime_error(
                "--codec-level requires zstd (-5..22), lzma2 (0..9), or deflate (0..9)");
        }
    }
    args = std::move(positionals);
    return true;
}

bool take_decompression_flags(std::vector<std::string>& args,
                              axiom::DecompressionOptions& options) {
    std::vector<std::string> positionals;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        auto next = [&](const char* name) -> std::string {
            if (i + 1 >= args.size()) {
                throw std::runtime_error(std::string("missing value for ") + name);
            }
            return args[++i];
        };

        if (arg == "--threads") {
            options.thread_count = parse_size(next("--threads"));
        } else if (arg == "--max-output") {
            options.max_output_size = parse_size(next("--max-output"));
        } else if (arg == "-p" || arg == "--password") {
            options.password = next(arg.c_str());
        } else if (arg.rfind("--", 0) == 0) {
            std::cerr << "axiomc: unknown option " << arg << '\n';
            return false;
        } else {
            positionals.push_back(arg);
        }
    }
    args = std::move(positionals);
    return true;
}

std::string format_time(std::int64_t seconds) {
#ifdef _WIN32
    thread_local axiom::core::LocalTimeConverter converter;
    SYSTEMTIME parts{};
    if (!converter.unix_to_local(seconds, parts)) return "-";
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%04u-%02u-%02u %02u:%02u:%02u",
                  parts.wYear, parts.wMonth, parts.wDay,
                  parts.wHour, parts.wMinute, parts.wSecond);
    return buffer;
#else
    const auto time = static_cast<std::time_t>(seconds);
    std::tm parts{};
    localtime_r(&time, &parts);
    char buffer[32];
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M:%S", &parts) == 0) {
        return "-";
    }
    return buffer;
#endif
}

// Formats other than AXAR are changed through their provider, the way `l`, `t` and
// `x` already read them; without this a ".zip" name silently produced an AXAR file
// and an existing ZIP could not be changed at all. Returns that provider, or nullptr
// for AXAR, which keeps the library's own entry points. Throws when the format
// cannot do what was asked.
const axiom::ArchiveProvider* provider_for_change(const fs::path& archive,
                                                  const axiom::CompressionOptions& options,
                                                  bool changing_existing,
                                                  bool deleting = false) {
    const auto* provider = axiom::archive_provider_for_path(archive);
    if (provider == nullptr || provider->info().native) return nullptr;
    const auto capabilities = provider->capabilities(archive, options.password);
    const std::string format(provider->info().display_name);
    const bool supported = deleting ? capabilities.delete_entries
                                    : (changing_existing ? capabilities.update
                                                         : capabilities.create);
    if (!supported) {
        throw std::runtime_error(format + " archives cannot be " +
                                 (changing_existing || deleting ? "changed" : "created") +
                                 " by axiomc");
    }
    if (options.enable_content_dedup || options.encrypt_header) {
        throw std::invalid_argument("--dedup and --encrypt-names apply only to AXAR archives, "
                                    "not " + format);
    }
    if (options.recovery_percent != 0 && !capabilities.recovery_records) {
        throw std::invalid_argument("--recovery applies only to AXAR archives, not " + format);
    }
    return provider;
}

int run_add(std::vector<std::string> args) {
    axiom::CompressionOptions options;
    if (!take_compression_flags(args, options, nullptr, true)) {
        return 2;
    }
    if (args.size() < 2) {
        print_usage();
        return 2;
    }

    const fs::path archive = args.front();
    std::vector<fs::path> inputs = input_paths(args, 1);
    if (archive == fs::path("-")) {
        if (options.enable_content_dedup) {
            throw std::invalid_argument(
                "--dedup requires a seekable AXAR file, not stdout");
        }
        if (stream_is_terminal(stdout)) {
            throw std::invalid_argument(
                "archive stdout must be redirected to a file or pipe");
        }
#ifdef _WIN32
        if (_setmode(_fileno(stdout), _O_BINARY) == -1) {
            throw std::runtime_error("cannot switch stdout to binary mode");
        }
#endif
        axiom::create_archive_to_stream(std::cout, inputs, options);
        std::cout.flush();
        return 0;
    }
    ScopedInteractiveProgress progress(fs::exists(archive) ? "updating archive"
                                                           : "creating archive");
    options.operation = progress.operation();
    // `a` creates a new archive, or adds to (and updates entries in) an existing one.
    if (const auto* provider = provider_for_change(archive, options, fs::exists(archive))) {
        if (fs::exists(archive)) {
            provider->add(inputs, archive, options);
        } else {
            provider->create(inputs, archive, options);
        }
        progress.complete();
        return 0;
    }
    if (fs::exists(archive)) {
        if (options.enable_content_dedup) {
            throw std::invalid_argument(
                "--dedup selects the format when creating a new AXAR; existing archives retain their profile");
        }
        axiom::add_to_archive(inputs, archive, options);
    } else {
        axiom::create_archive(inputs, archive, options);
    }
    progress.complete();
    return 0;
}

int run_update(std::vector<std::string> args, bool fresh_only) {
    axiom::CompressionOptions options;
    if (!take_compression_flags(args, options)) {
        return 2;
    }
    if (args.size() < 2) {
        print_usage();
        return 2;
    }
    if (options.enable_content_dedup) {
        throw std::invalid_argument(
            "--dedup is only used when creating a new AXAR; updates preserve the archive profile");
    }
    const fs::path archive = args.front();
    std::vector<fs::path> inputs = input_paths(args, 1);
    ScopedInteractiveProgress progress(fresh_only ? "freshening archive"
                                                  : "updating archive");
    options.operation = progress.operation();
    if (const auto* provider = provider_for_change(archive, options, fs::exists(archive))) {
        provider->update(inputs, archive, options, fresh_only);
    } else {
        axiom::update_archive(inputs, archive, options, fresh_only);
    }
    progress.complete();
    return 0;
}

int run_sync(std::vector<std::string> args) {
    axiom::CompressionOptions options;
    if (!take_compression_flags(args, options)) {
        return 2;
    }
    if (args.size() < 2) {
        print_usage();
        return 2;
    }
    if (options.enable_content_dedup) {
        throw std::invalid_argument(
            "--dedup is only used when creating a new AXAR; sync preserves the archive profile");
    }
    const fs::path archive = args.front();
    std::vector<fs::path> inputs = input_paths(args, 1);
    ScopedInteractiveProgress progress("synchronizing archive");
    options.operation = progress.operation();
    if (const auto* provider = provider_for_change(archive, options, fs::exists(archive))) {
        provider->sync(inputs, archive, options);
    } else {
        axiom::sync_archive(inputs, archive, options);
    }
    progress.complete();
    return 0;
}

int run_comment(std::vector<std::string> args) {
    std::string password;
    std::vector<std::string> positionals;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "-p" || args[i] == "--password") {
            if (i + 1 >= args.size()) {
                print_usage();
                return 2;
            }
            password = args[++i];
        } else if (args[i].rfind("--", 0) == 0) {
            std::cerr << "axiomc: unknown option " << args[i] << '\n';
            return 2;
        } else {
            positionals.push_back(args[i]);
        }
    }
    if (positionals.empty() || positionals.size() > 2) {
        print_usage();
        return 2;
    }
    const fs::path archive = positionals.front();
    if (positionals.size() == 1) {
        const std::string comment = axiom::archive_comment(archive, password);
        if (comment.empty()) {
            std::cout << "(no comment)\n";
        } else {
            std::cout << comment << '\n';
        }
        return 0;
    }
    axiom::CompressionOptions options;
    options.password = password;
    ScopedInteractiveProgress progress("updating archive comment");
    options.operation = progress.operation();
    axiom::set_archive_comment(archive, positionals[1], options);
    progress.complete();
    return 0;
}

int run_lock(std::vector<std::string> args) {
    std::string password;
    std::vector<std::string> positionals;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "-p" || args[i] == "--password") {
            if (i + 1 >= args.size()) {
                print_usage();
                return 2;
            }
            password = args[++i];
        } else if (args[i].rfind("--", 0) == 0) {
            std::cerr << "axiomc: unknown option " << args[i] << '\n';
            return 2;
        } else {
            positionals.push_back(args[i]);
        }
    }
    if (positionals.size() != 1) {
        print_usage();
        return 2;
    }
    axiom::CompressionOptions options;
    options.password = password;
    ScopedInteractiveProgress progress("locking archive");
    options.operation = progress.operation();
    axiom::lock_archive(positionals.front(), options);
    progress.complete();
    return 0;
}

enum class PasswordCommand {
    add,
    remove,
    change,
};

int run_password_command(std::vector<std::string> args, PasswordCommand command) {
    std::string current_password;
    std::vector<std::string> positionals;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "-p" || args[i] == "--password") {
            if (i + 1 >= args.size()) {
                print_usage();
                return 2;
            }
            current_password = args[++i];
        } else if (args[i].rfind("--", 0) == 0) {
            std::cerr << "axiomc: unknown option " << args[i] << '\n';
            return 2;
        } else {
            positionals.push_back(args[i]);
        }
    }
    if (positionals.size() != 2) {
        print_usage();
        return 2;
    }

    axiom::CompressionOptions options;
    options.password = current_password;
    ScopedInteractiveProgress progress("updating archive password slots");
    options.operation = progress.operation();
    if (command == PasswordCommand::add) {
        axiom::add_archive_password(positionals[0], current_password, positionals[1], options);
    } else if (command == PasswordCommand::remove) {
        axiom::remove_archive_password(
            positionals[0], current_password, positionals[1], options);
    } else {
        axiom::change_archive_password(
            positionals[0], current_password, positionals[1], options);
    }
    progress.complete();
    std::cout << "archive password slots updated\n";
    return 0;
}

int run_delete(std::vector<std::string> args) {
    axiom::CompressionOptions options;
    if (!take_compression_flags(args, options)) {
        return 2;
    }
    if (args.size() < 2) {
        print_usage();
        return 2;
    }
    const fs::path archive = args.front();
    const std::vector<std::string> paths(args.begin() + 1, args.end());
    ScopedInteractiveProgress progress("deleting archive entries");
    options.operation = progress.operation();
    if (const auto* provider = provider_for_change(archive, options, true, true)) {
        provider->delete_entries(archive, paths, options);
    } else {
        axiom::delete_from_archive(archive, paths, options);
    }
    progress.complete();
    return 0;
}

int run_repack(std::vector<std::string> args) {
    axiom::CompressionOptions options;
    if (!take_compression_flags(args, options)) {
        return 2;
    }
    if (args.size() != 1) {
        print_usage();
        return 2;
    }
    ScopedInteractiveProgress progress("repacking archive");
    options.operation = progress.operation();
    axiom::repack_archive(args.front(), options);
    progress.complete();
    return 0;
}

// The value of --mark-of-the-web.
axiom::ExtractOptions::MarkOfTheWeb parse_mark_of_the_web(const std::string& value) {
    if (value == "all") return axiom::ExtractOptions::MarkOfTheWeb::all;
    if (value == "risky") return axiom::ExtractOptions::MarkOfTheWeb::risky;
    if (value == "off") return axiom::ExtractOptions::MarkOfTheWeb::off;
    throw std::invalid_argument("--mark-of-the-web must be all, risky, or off");
}

int run_extract(std::vector<std::string> args) {
    axiom::ExtractOptions extract;
    axiom::DecompressionOptions decompression;
    std::vector<std::string> selected_entries;
    std::vector<std::string> positionals;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--overwrite") {
            if (i + 1 >= args.size()) {
                print_usage();
                return 2;
            }
            const std::string mode = args[++i];
            if (mode == "fail") {
                extract.overwrite = axiom::ExtractOptions::Overwrite::fail;
            } else if (mode == "skip") {
                extract.overwrite = axiom::ExtractOptions::Overwrite::skip;
            } else if (mode == "all") {
                extract.overwrite = axiom::ExtractOptions::Overwrite::overwrite;
            } else {
                std::cerr << "axiomc: unknown overwrite mode " << mode << '\n';
                return 2;
            }
        } else if (args[i] == "--strict-metadata") {
            extract.strict_metadata = true;
        } else if (args[i] == "--restore-privileged") {
            extract.restore_privileged_metadata = true;
        } else if (args[i] == "--mark-of-the-web") {
            if (i + 1 >= args.size()) {
                print_usage();
                return 2;
            }
            extract.mark_of_the_web = parse_mark_of_the_web(args[++i]);
        } else if (args[i] == "--include") {
            if (i + 1 >= args.size() || args[i + 1].empty()) {
                print_usage();
                return 2;
            }
            selected_entries.push_back(args[++i]);
        } else if (args[i] == "--threads") {
            if (i + 1 >= args.size()) {
                print_usage();
                return 2;
            }
            decompression.thread_count = parse_size(args[++i]);
        } else if (args[i] == "--max-output") {
            if (i + 1 >= args.size()) {
                print_usage();
                return 2;
            }
            extract.max_block_size = parse_size(args[++i]);
        } else if (args[i] == "-p" || args[i] == "--password") {
            if (i + 1 >= args.size()) {
                print_usage();
                return 2;
            }
            extract.password = args[++i];
        } else if (args[i].rfind("--", 0) == 0) {
            std::cerr << "axiomc: unknown option " << args[i] << '\n';
            return 2;
        } else {
            positionals.push_back(args[i]);
        }
    }

    if (positionals.empty()) {
        print_usage();
        return 2;
    }
    const fs::path archive = positionals[0];
    const fs::path dest = positionals.size() > 1 ? fs::path(positionals[1]) : fs::path(".");
    extract.thread_count = decompression.thread_count;
    const auto* provider = axiom::archive_provider_for_path(archive);
    if (provider == nullptr) {
        throw std::runtime_error("unsupported archive format: " +
                                 axiom::core::path_to_utf8(archive));
    }
    ScopedInteractiveProgress progress("extracting archive", true);
    extract.operation = progress.operation();
    if (selected_entries.empty()) {
        provider->extract_all(archive, dest, extract);
    } else {
        provider->extract_selected(archive, selected_entries, dest, extract);
    }
    progress.complete();
    progress.print_warnings();
    return 0;
}

int run_list(const std::vector<std::string>& args) {
    std::string password;
    std::vector<std::string> positionals;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "-p" || args[i] == "--password") {
            if (i + 1 >= args.size()) {
                print_usage();
                return 2;
            }
            password = args[++i];
        } else if (args[i].rfind("--", 0) == 0) {
            std::cerr << "axiomc: unknown option " << args[i] << '\n';
            return 2;
        } else {
            positionals.push_back(args[i]);
        }
    }
    if (positionals.size() != 1) {
        print_usage();
        return 2;
    }
    const fs::path archive = positionals[0];
    const auto* provider = axiom::archive_provider_for_path(archive);
    if (provider == nullptr) {
        throw std::runtime_error("unsupported archive format: " +
                                 axiom::core::path_to_utf8(archive));
    }

    const auto print_state = [](const axiom::ArchiveCapabilities& capabilities) {
        if (capabilities.locked) std::cout << "[locked: read-only]\n";
        if (capabilities.encrypted) {
            std::cout << "[encrypted: password required to extract]\n";
        }
    };
    // One directory read yields the comment, the state, and the entries; asking
    // for each separately read a large archive's directory three times.
    axiom::ArchiveContents contents;
    try {
        contents = provider->open(archive, password);
    } catch (...) {
        // A native directory that cannot be read (a wrong or missing password)
        // reports only the error, as before. Other formats still say what the
        // probe could tell before their listing failed.
        if (!provider->info().native) print_state(provider->capabilities(archive, password));
        throw;
    }
    if (!contents.comment.empty()) {
        std::cout << "Comment: " << contents.comment << '\n';
    }
    print_state(contents.capabilities);
    const auto& entries = contents.entries;

    std::uint64_t total_bytes = 0;
    for (const auto& entry : entries) {
        if (entry.is_symlink) {
            std::cout << "       <LINK>  " << format_time(entry.mtime) << "  " << entry.path
                      << " -> " << entry.link_target << '\n';
        } else if (entry.is_hardlink) {
            std::cout << "       <HLNK>  " << format_time(entry.mtime) << "  " << entry.path
                      << " => " << entry.link_target << '\n';
        } else if (entry.is_directory) {
            std::cout << "        <DIR>  " << format_time(entry.mtime) << "  " << entry.path << '\n';
        } else {
            std::cout.width(13);
            std::cout << entry.size << "  " << format_time(entry.mtime) << "  " << entry.path << '\n';
            total_bytes += entry.size;
        }
    }
    std::cout << entries.size() << " entries, " << total_bytes << " bytes uncompressed\n";
    return 0;
}

int run_snapshot(std::vector<std::string> args) {
    if (args.empty()) {
        print_usage();
        return 2;
    }
    const std::string subcommand = std::move(args.front());
    args.erase(args.begin());

    if (subcommand == "create" || subcommand == "add") {
        axiom::CompressionOptions options;
        if (!take_compression_flags(args, options)) return 2;
        if (args.size() < 3) {
            print_usage();
            return 2;
        }
        const fs::path archive = args[0];
        const std::string snapshot_name = args[1];
        std::vector<fs::path> inputs;
        inputs.reserve(args.size() - 2);
        for (std::size_t i = 2; i < args.size(); ++i) inputs.emplace_back(args[i]);
        ScopedInteractiveProgress progress(
            subcommand == "create" ? "creating snapshot repository" : "adding snapshot");
        options.operation = progress.operation();
        if (subcommand == "create") {
            axiom::create_snapshot_archive(inputs, archive, snapshot_name, options);
        } else {
            axiom::add_archive_snapshot(inputs, archive, snapshot_name, options);
        }
        progress.complete();
        return 0;
    }

    if (subcommand == "list") {
        axiom::DecompressionOptions options;
        if (!take_decompression_flags(args, options)) return 2;
        if (args.size() != 1) {
            print_usage();
            return 2;
        }
        const auto snapshots = axiom::list_archive_snapshots(args[0], options.password);
        for (const auto& snapshot : snapshots) {
            std::cout << (snapshot.current ? "* " : "  ") << snapshot.name
                      << "  generation " << snapshot.generation
                      << "  " << format_time(snapshot.created)
                      << "  " << snapshot.entry_count << " entries"
                      << "  " << snapshot.file_bytes << " bytes\n";
        }
        return 0;
    }

    if (subcommand == "diff") {
        axiom::DecompressionOptions options;
        if (!take_decompression_flags(args, options)) return 2;
        if (args.size() != 3) {
            print_usage();
            return 2;
        }
        const auto changes = axiom::diff_archive_snapshots(
            args[0], args[1], args[2], options.password);
        const auto kind_name = [](axiom::ArchiveSnapshotChangeKind kind) {
            switch (kind) {
                case axiom::ArchiveSnapshotChangeKind::added: return "added";
                case axiom::ArchiveSnapshotChangeKind::removed: return "removed";
                case axiom::ArchiveSnapshotChangeKind::modified: return "modified";
            }
            return "changed";
        };
        for (const auto& change : changes) {
            std::cout << kind_name(change.kind) << "  " << change.path
                      << "  " << change.old_size << " -> " << change.new_size << " bytes\n";
        }
        if (changes.empty()) std::cout << "snapshots are identical\n";
        return 0;
    }

    if (subcommand == "restore") {
        axiom::ExtractOptions extract;
        std::vector<std::string> positionals;
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (args[i] == "--overwrite") {
                if (i + 1 >= args.size()) {
                    print_usage();
                    return 2;
                }
                const auto mode = args[++i];
                if (mode == "fail") {
                    extract.overwrite = axiom::ExtractOptions::Overwrite::fail;
                } else if (mode == "skip") {
                    extract.overwrite = axiom::ExtractOptions::Overwrite::skip;
                } else if (mode == "all") {
                    extract.overwrite = axiom::ExtractOptions::Overwrite::overwrite;
                } else {
                    throw std::invalid_argument("--overwrite must be fail, skip, or all");
                }
            } else if (args[i] == "--strict-metadata") {
                extract.strict_metadata = true;
            } else if (args[i] == "--restore-privileged") {
                extract.restore_privileged_metadata = true;
            } else if (args[i] == "--mark-of-the-web") {
                if (i + 1 >= args.size()) {
                    print_usage();
                    return 2;
                }
                extract.mark_of_the_web = parse_mark_of_the_web(args[++i]);
            } else if (args[i] == "--threads") {
                if (i + 1 >= args.size()) {
                    print_usage();
                    return 2;
                }
                extract.thread_count = parse_size(args[++i]);
            } else if (args[i] == "--max-output") {
                if (i + 1 >= args.size()) {
                    print_usage();
                    return 2;
                }
                extract.max_block_size = parse_size(args[++i]);
            } else if (args[i] == "-p" || args[i] == "--password") {
                if (i + 1 >= args.size()) {
                    print_usage();
                    return 2;
                }
                extract.password = args[++i];
            } else if (args[i].rfind("--", 0) == 0) {
                std::cerr << "axiomc: unknown option " << args[i] << '\n';
                return 2;
            } else {
                positionals.push_back(args[i]);
            }
        }
        if (positionals.size() != 3) {
            print_usage();
            return 2;
        }
        ScopedInteractiveProgress progress("restoring snapshot", true);
        extract.operation = progress.operation();
        axiom::restore_archive_snapshot(
            positionals[0], positionals[1], positionals[2], extract);
        progress.complete();
        progress.print_warnings();
        return 0;
    }

    if (subcommand == "prune") {
        axiom::CompressionOptions options;
        if (!take_compression_flags(args, options)) return 2;
        if (args.size() < 2) {
            print_usage();
            return 2;
        }
        const fs::path archive = args.front();
        std::vector<std::string> names(args.begin() + 1, args.end());
        ScopedInteractiveProgress progress("pruning snapshots");
        options.operation = progress.operation();
        axiom::prune_archive_snapshots(archive, names, options);
        progress.complete();
        return 0;
    }

    std::cerr << "axiomc: unknown snapshot subcommand " << subcommand << '\n';
    print_usage();
    return 2;
}

int run_test(std::vector<std::string> args) {
    axiom::DecompressionOptions options;
    if (!take_decompression_flags(args, options)) {
        return 2;
    }
    if (args.size() != 1) {
        print_usage();
        return 2;
    }
    const fs::path archive = args[0];
    const auto* provider = axiom::archive_provider_for_path(archive);
    if (provider == nullptr) {
        throw std::runtime_error("unsupported archive format: " +
                                 axiom::core::path_to_utf8(archive));
    }
    ScopedInteractiveProgress progress("testing archive", true);
    options.operation = progress.operation();
    provider->test(archive, options);
    progress.complete();
    const auto warning_count = progress.print_warnings();
    std::cout << "archive is intact";
    if (warning_count != 0) std::cout << " (" << warning_count << " warning(s) above)";
    std::cout << '\n';
    return 0;
}

int run_capture_report(std::vector<std::string> args) {
    std::string password;
    std::vector<std::string> positionals;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "-p" || args[i] == "--password") {
            if (i + 1 >= args.size()) {
                print_usage();
                return 2;
            }
            password = args[++i];
        } else if (args[i].rfind("--", 0) == 0) {
            std::cerr << "axiomc: unknown option " << args[i] << '\n';
            return 2;
        } else {
            positionals.push_back(args[i]);
        }
    }
    if (positionals.size() != 1) {
        print_usage();
        return 2;
    }
    const fs::path archive = positionals.front();
    const auto* provider = axiom::archive_provider_for_path(archive);
    if (provider == nullptr || !provider->info().native) {
        throw std::runtime_error("capture reports are supported only for Axiom archives");
    }
    const auto report = axiom::archive_capture_report(archive, password);
    if (report.complete) {
        std::cout << "source capture is complete\n";
        return 0;
    }
    std::cout << report.warnings.size() << " source-capture warning(s):\n";
    for (const auto& warning : report.warnings) {
        std::cout << "  " << warning.path << ": " << warning.message << '\n';
    }
    return 1;
}

int run_recovery(const std::vector<std::string>& args) {
    if (args.empty() || args.size() > 2) {
        print_usage();
        return 2;
    }
    if (args.size() == 2) {
        const auto percent = static_cast<unsigned>(parse_size(args[1]));
        ScopedInteractiveProgress progress("updating recovery record");
        axiom::set_archive_recovery(args[0], percent, progress.operation());
        progress.complete();
    }
    const auto info = axiom::archive_recovery_info(args[0]);
    if (!info.present) {
        std::cout << "archive has no recovery record\n";
    } else {
        std::cout << "recovery record: " << info.percent << "% ("
                  << info.data_shards << " data + " << info.parity_shards
                  << " parity shards)\n";
    }
    return 0;
}

int run_repair(const std::vector<std::string>& args) {
    if (args.size() != 1) {
        print_usage();
        return 2;
    }
    ScopedInteractiveProgress progress("repairing archive");
    if (!axiom::repair_archive(args[0], progress.operation())) {
        progress.complete();
        std::cout << "archive has no recovery record\n";
        return 3;
    }
    progress.complete();
    std::cout << "archive repaired and verified recovery data was rebuilt\n";
    return 0;
}

int run_split(const std::vector<std::string>& args) {
    if (args.size() < 2 || args.size() > 3) {
        print_usage();
        return 2;
    }
    const auto recovery_count = args.size() == 3
        ? static_cast<unsigned>(parse_size(args[2])) : 0;
    ScopedInteractiveProgress progress("creating archive volumes");
    const auto info = axiom::create_archive_volumes(args[0], parse_size(args[1]),
                                                     recovery_count,
                                                     progress.operation());
    progress.complete();
    std::cout << info.data_volumes << " data volume(s), " << info.recovery_volumes
              << " recovery volume(s) created\n";
    return 0;
}

int run_join(const std::vector<std::string>& args) {
    if (args.size() != 2) {
        print_usage();
        return 2;
    }
    ScopedInteractiveProgress progress("joining archive volumes");
    axiom::join_archive_volumes(args[0], args[1], progress.operation());
    progress.complete();
    std::cout << "archive volumes joined\n";
    return 0;
}

int run_keygen(const std::vector<std::string>& args) {
    if (args.size() != 2) {
        print_usage();
        return 2;
    }
    auto key = axiom::generate_archive_signing_key();
    try {
        write_key(args[0], key.secret_key, true);
        try {
            write_key(args[1], key.public_key, false);
        } catch (...) {
            std::error_code ignored;
            fs::remove(args[0], ignored);  // no half a key pair
            throw;
        }
    } catch (...) {
        axiom::core::secure_wipe(key.secret_key);
        throw;
    }
    axiom::core::secure_wipe(key.secret_key);
    std::cout << "signing key generated\n";
    return 0;
}

int run_sign(std::vector<std::string> args) {
    axiom::CompressionOptions options;
    if (!take_compression_flags(args, options) || args.size() != 2) {
        print_usage();
        return 2;
    }
    axiom::ArchiveSigningKey key;
    read_key<64>(args[1], key.secret_key);
    std::copy_n(key.secret_key.begin() + 32, key.public_key.size(), key.public_key.begin());
    ScopedInteractiveProgress progress("signing archive");
    options.operation = progress.operation();
    try {
        axiom::sign_archive(args[0], key, options);
    } catch (...) {
        axiom::core::secure_wipe(key.secret_key);
        throw;
    }
    progress.complete();
    axiom::core::secure_wipe(key.secret_key);
    std::cout << "archive signed\n";
    return 0;
}

int run_verify(std::vector<std::string> args) {
    axiom::DecompressionOptions options;
    if (!take_decompression_flags(args, options) || args.empty() || args.size() > 2) {
        print_usage();
        return 2;
    }
    std::optional<std::array<std::uint8_t, 32>> trusted;
    if (args.size() == 2) {
        trusted.emplace();
        read_key<32>(args[1], *trusted);
    }
    const auto info = axiom::verify_archive_signature(args[0], options.password, trusted);
    if (!info.present) {
        std::cout << "archive is not signed\n";
        return 3;
    }
    if (!info.valid) {
        std::cout << "archive signature is invalid\n";
        return 1;
    }
    if (trusted && !info.trusted_key) {
        std::cout << "archive signature is valid but uses a different key\n";
        return 4;
    }
    std::cout << (trusted ? "archive signature is valid and trusted\n"
                          : "archive signature is valid\n");
    return 0;
}

int run_sfx(std::vector<std::string> args) {
    std::vector<std::uint8_t> config;
    bool mini = false;

    // --config and --stub are consumed here so the positional form stays
    // exactly as it was: <archive> <output.exe> [compatible-stub].
    for (std::size_t index = 0; index < args.size();) {
        const std::string& option = args[index];
        auto take_value = [&](std::string& out) {
            if (index + 1 >= args.size()) {
                throw std::runtime_error(option + " needs a value");
            }
            out = args[index + 1];
            args.erase(args.begin() + static_cast<std::ptrdiff_t>(index),
                       args.begin() + static_cast<std::ptrdiff_t>(index) + 2);
        };
        if (option == "--config") {
            std::string path;
            take_value(path);
            if (path.empty()) {
                throw std::runtime_error("--config needs a non-empty path");
            }
            std::ifstream stream(axiom::core::path_from_utf8(path), std::ios::binary);
            if (!stream) throw std::runtime_error("cannot read SFX config: " + path);
            // Bound the authoring file before handing it to the text parser.
            // The parser has its own field limits, but an unbounded iterator
            // here would allocate for an arbitrarily large input first.
            std::string text;
            text.reserve(axiom::kSfxMaxConfigSize);
            std::array<char, 64 * 1024> buffer{};
            while (stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) ||
                   stream.gcount() != 0) {
                const auto count = static_cast<std::size_t>(stream.gcount());
                if (count > axiom::kSfxMaxConfigSize - text.size()) {
                    throw std::runtime_error("SFX config is too large");
                }
                text.append(buffer.data(), count);
            }
            if (stream.bad()) {
                throw std::runtime_error("cannot read SFX config: " + path);
            }
            const auto parsed = axiom::sfx::parse_sfx_config_text(text);
            if (!parsed.ok) {
                throw std::runtime_error("SFX config line " +
                                         std::to_string(parsed.line) + ": " +
                                         parsed.error);
            }
            config = axiom::sfx::encode_sfx_config(parsed.value);
            continue;
        }
        if (option == "--stub") {
            std::string tier;
            take_value(tier);
            if (tier == "mini") {
                mini = true;
            } else if (tier != "full") {
                throw std::runtime_error("--stub expects full or mini");
            }
            continue;
        }
        ++index;
    }

    if (args.size() < 2 || args.size() > 3) {
        print_usage();
        return 2;
    }
    if (mini && args.size() == 3) {
        throw std::runtime_error("--stub cannot be combined with an explicit stub");
    }
    ScopedInteractiveProgress progress("creating self-extractor");
    if (args.size() == 3) {
        axiom::create_sfx_archive(args[0], fs::path(args[2]), args[1],
                                  progress.operation(), 0, config);
    } else {
#ifdef _WIN32
        axiom::sfx::create_from_module_file(
            GetModuleHandleW(nullptr), args[0], args[1], progress.operation(), 0,
            config,
            mini ? axiom::sfx::SfxStubTier::mini : axiom::sfx::SfxStubTier::full);
#else
        throw std::runtime_error(
            "the embedded Windows SFX module is available only in Windows builds");
#endif
    }
    progress.complete();
    std::cout << "self-extracting archive created\n";
    return 0;
}

int run_compress(std::vector<std::string> args) {
    axiom::CompressionOptions options;
    bool profile = false;
    if (!take_compression_flags(args, options, &profile)) {
        return 2;
    }
    if (args.size() != 2) {
        print_usage();
        return 2;
    }
    if (profile && options.method != axiom::CompressionMethod::axiom) {
        std::cerr << "axiomc: --profile is only supported with --method axiom\n";
        return 2;
    }
    std::optional<CompressionProfile> profile_report;
    if (profile) {
        profile_report.emplace();
        options.compression_telemetry = [&profile_report](
            const axiom::CompressionTelemetryEvent& event) {
            profile_report->record(event);
        };
    }
    ScopedInteractiveProgress progress("compressing stream");
    if (auto operation = progress.operation()) {
        options.operation = operation;
        std::error_code size_error;
        const std::uint64_t total = fs::file_size(args[0], size_error);
        const std::string path = args[0];
        if (!size_error) {
            operation->report({axiom::OperationStage::reading, 0, total, 0, 1, path,
                               0, total});
            options.encoded_bytes_progress = [operation, total, path](std::uint64_t done) {
                operation->report({axiom::OperationStage::compressing, done, total, 0, 1, path,
                                   done, total});
            };
        }
    }
    axiom::compress_file(args[0], args[1], options);
    progress.complete();
    if (profile_report) {
        profile_report->print();
    }
    return 0;
}

int run_decompress(std::vector<std::string> args) {
    axiom::DecompressionOptions options;
    if (!take_decompression_flags(args, options)) {
        return 2;
    }
    if (args.size() != 2) {
        print_usage();
        return 2;
    }
    ScopedInteractiveProgress progress("decompressing stream");
    if (auto operation = progress.operation()) {
        options.operation = operation;
        std::error_code size_error;
        const std::uint64_t total = fs::file_size(args[0], size_error);
        const std::string path = args[0];
        if (!size_error) {
            operation->report({axiom::OperationStage::reading, 0, total, 0, 1, path,
                               0, total});
        }
        options.decoded_bytes_progress = [operation, path](std::uint64_t done,
                                                            std::uint64_t total_output) {
            operation->report({axiom::OperationStage::extracting, done, total_output, 0, 1,
                               path, done, total_output});
        };
    }
    axiom::decompress_file(args[0], args[1], options);
    progress.complete();
    return 0;
}

int run_command(std::string_view command, std::vector<std::string> args) {
    if (command == "help" || command == "-h" || command == "--help" || command == "/?") {
        print_usage();
        return 0;
    }
    if (command == "version" || command == "--version" || command == "-V") {
        // One machine-parseable line on stdout, so packaging and scripts can
        // read the installed version without parsing the help text.
        std::cout << axiom::kCommandLineName << ' ' << axiom::kVersion << '\n';
        return 0;
    }
    if (command == "a" || command == "add") {
        return run_add(std::move(args));
    }
    if (command == "u" || command == "update") {
        return run_update(std::move(args), /*fresh_only=*/false);
    }
    if (command == "f" || command == "fresh") {
        return run_update(std::move(args), /*fresh_only=*/true);
    }
    if (command == "s" || command == "sync") {
        return run_sync(std::move(args));
    }
    if (command == "delete" || command == "rm") {
        return run_delete(std::move(args));
    }
    if (command == "repack") {
        return run_repack(std::move(args));
    }
    if (command == "snapshot" || command == "snapshots") {
        return run_snapshot(std::move(args));
    }
    if (command == "comment") {
        return run_comment(std::move(args));
    }
    if (command == "lock") {
        return run_lock(std::move(args));
    }
    if (command == "password-add" || command == "passwd-add") {
        return run_password_command(std::move(args), PasswordCommand::add);
    }
    if (command == "password-remove" || command == "passwd-remove") {
        return run_password_command(std::move(args), PasswordCommand::remove);
    }
    if (command == "password-change" || command == "passwd-change") {
        return run_password_command(std::move(args), PasswordCommand::change);
    }
    if (command == "recovery" || command == "rr") {
        return run_recovery(args);
    }
    if (command == "repair") {
        return run_repair(args);
    }
    if (command == "split") {
        return run_split(args);
    }
    if (command == "join") {
        return run_join(args);
    }
    if (command == "x" || command == "extract") {
        return run_extract(std::move(args));
    }
    if (command == "l" || command == "list") {
        return run_list(args);
    }
    if (command == "capture-report" || command == "report") {
        return run_capture_report(std::move(args));
    }
    if (command == "t" || command == "test") {
        return run_test(std::move(args));
    }
    if (command == "keygen") {
        return run_keygen(args);
    }
    if (command == "sign") {
        return run_sign(std::move(args));
    }
    if (command == "verify") {
        return run_verify(std::move(args));
    }
    if (command == "sfx") {
        return run_sfx(args);
    }
    if (command == "c" || command == "compress") {
        return run_compress(std::move(args));
    }
    if (command == "d" || command == "decompress") {
        return run_decompress(std::move(args));
    }

    std::cerr << "axiomc: unknown command " << command << '\n';
    print_interactive_help();
    return 2;
}

int run_interactive_shell() {
    if (stream_is_terminal(stdout)) {
        print_splash();
    } else {
        print_interactive_help();
    }

    std::string line;
    for (;;) {
        if (stream_is_terminal(stdout)) {
            std::cout << color(kColorAmber) << "axiom" << color(kColorReset) << "> "
                      << std::flush;
        }
        if (!std::getline(std::cin, line)) {
            std::cout << '\n';
            return 0;
        }
        line = trim_ascii(std::move(line));
        if (line.empty()) continue;

        try {
            std::vector<std::string> tokens = split_interactive_command(line);
            if (tokens.empty()) continue;
            const std::string command = tokens.front();
            tokens.erase(tokens.begin());

            if (command == "exit" || command == "quit") {
                return 0;
            }
            if (command == "clear" || command == "cls") {
                std::cout << "\x1b[2J\x1b[H";
                continue;
            }
            if (command == "pwd") {
                std::cout << axiom::core::path_to_utf8(fs::current_path()) << '\n';
                continue;
            }
            if (command == "cd") {
                if (tokens.size() != 1) {
                    std::cerr << "usage: cd <dir>\n";
                    continue;
                }
                fs::current_path(tokens.front());
                continue;
            }

            InteractiveCommandScope progress_scope;
            const int exit_code = run_command(command, std::move(tokens));
            if (exit_code != 0) {
                std::cout << "command failed with exit code " << exit_code << '\n';
            }
        } catch (const std::exception& ex) {
            std::cerr << "axiomc: " << ex.what() << '\n';
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
#if defined(_WIN32)
    // An empty card reader or DVD drive must fail quietly, not stop the
    // program with Windows' "There is no disk in the drive" box.
    SetErrorMode(GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
#endif
    executable_path = fs::absolute(argv[0]);
    if (argc < 2) {
        return run_interactive_shell();
    }

    const std::string_view command = argv[1];
    if (command == "shell" || command == "--interactive") {
        return run_interactive_shell();
    }
    std::vector<std::string> args(argv + 2, argv + argc);

    try {
        return run_command(command, std::move(args));
    } catch (const std::exception& ex) {
        std::cerr << "axiomc: " << ex.what() << '\n';
        return 1;
    }
}
