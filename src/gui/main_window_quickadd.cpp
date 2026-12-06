// The quick Add/Extract flows used by shell integration.

#include "gui/main_window_internal.hpp"
#include "gui/extract_batch.hpp"
#include "sfx/module_file.hpp"

namespace axiom::gui {

namespace {

class QuickAddController {
public:
    int run(HINSTANCE instance, std::vector<fs::path> inputs) {
        if (inputs.empty()) return 0;
        instance_ = instance;
        inputs_ = std::move(inputs);
        persisted_settings_ = axiom::gui::load_gui_settings();
        application_options_ = persisted_settings_.application;
        configure_dialog_appearance(application_options_);
        theme_ = make_theme(application_options_.theme_mode,
                            application_options_.accent_color_mode,
                            application_options_.custom_accent_color);
        if (!create_owner()) return 1;

        axiom::gui::CreateArchiveDialogOptions dialog_options;
        dialog_options.level = application_options_.default_level;
        dialog_options.method = application_options_.default_method;
        dialog_options.codec_level = application_options_.default_codec_level;
        dialog_options.lzma_binary_tree =
            application_options_.default_lzma_binary_tree;
        dialog_options.thread_count = application_options_.default_thread_count;
        dialog_options.dictionary_size = application_options_.default_dictionary_size;
        dialog_options.word_size = application_options_.default_word_size;
        dialog_options.solid_block_size = application_options_.default_solid_block_size;
        dialog_options.thread_model = application_options_.default_thread_model;
        dialog_options.compression_profiles = application_options_.compression_profiles;
        dialog_options.feature_availability = implemented_feature_availability();
        dialog_options.features.update_mode = static_cast<axiom::gui::ArchiveUpdateMode>(
            std::clamp(application_options_.default_update_mode, 0, 4));
        dialog_options.features.volume_size = application_options_.default_volume_size;
        dialog_options.features.volume_unit =
            std::clamp(application_options_.default_volume_unit, 0, 3);
        dialog_options.features.recovery_percent =
            std::clamp(application_options_.default_recovery_percent, 0, 100);
        dialog_options.features.create_recovery_volumes =
            application_options_.default_recovery_volumes;
        dialog_options.features.create_sfx = application_options_.default_create_sfx;
        dialog_options.features.sfx_stub_tier =
            application_options_.default_sfx_stub_tier;
        dialog_options.features.sfx_overwrite =
            application_options_.default_sfx_overwrite;
        dialog_options.features.sfx_mode = application_options_.default_sfx_mode;
        dialog_options.features.sfx_elevation =
            application_options_.default_sfx_elevation;
        dialog_options.features.sfx_title = application_options_.default_sfx_title;
        dialog_options.features.sfx_default_path =
            application_options_.default_sfx_default_path;
        dialog_options.features.sfx_run_program =
            application_options_.default_sfx_run_program;
        dialog_options.features.sfx_run_arguments =
            application_options_.default_sfx_run_arguments;
        dialog_options.features.sfx_allow_path_change =
            application_options_.default_sfx_allow_path_change;
        dialog_options.features.sfx_open_destination =
            application_options_.default_sfx_open_destination;
        dialog_options.features.sign_archive = application_options_.default_sign_archive;
        dialog_options.features.signing_key = application_options_.default_signing_key;
        dialog_options.archive_path = default_archive_path();
        dialog_options.archive_format = axiom::ArchiveFormat::axar;

        const bool accepted = axiom::gui::show_create_archive_dialog(
            hwnd_, inputs_, dialog_options);
        if (dialog_options.compression_profiles_changed) {
            application_options_.compression_profiles = dialog_options.compression_profiles;
            persisted_settings_.application = application_options_;
            axiom::gui::save_gui_settings(persisted_settings_);
        }
        if (!accepted) {
            DestroyWindow(hwnd_);
            return 0;
        }

        if (dialog_options.archive_path.has_parent_path()) {
            persisted_settings_.last_archive_output_folder =
                dialog_options.archive_path.parent_path().wstring();
            axiom::gui::save_gui_settings(persisted_settings_);
        }
        if (dialog_options.features.create_sfx) {
            application_options_.default_sfx_stub_tier =
                dialog_options.features.sfx_stub_tier;
            application_options_.default_sfx_overwrite =
                dialog_options.features.sfx_overwrite;
            application_options_.default_sfx_mode = dialog_options.features.sfx_mode;
            application_options_.default_sfx_elevation =
                dialog_options.features.sfx_elevation;
            application_options_.default_sfx_title = dialog_options.features.sfx_title;
            application_options_.default_sfx_default_path =
                dialog_options.features.sfx_default_path;
            application_options_.default_sfx_run_program =
                dialog_options.features.sfx_run_program;
            application_options_.default_sfx_run_arguments =
                dialog_options.features.sfx_run_arguments;
            application_options_.default_sfx_allow_path_change =
                dialog_options.features.sfx_allow_path_change;
            application_options_.default_sfx_open_destination =
                dialog_options.features.sfx_open_destination;
            persisted_settings_.application = application_options_;
            axiom::gui::save_gui_settings(persisted_settings_);
        }

        const bool started = start_create_operation(std::move(dialog_options));
        if (!started) {
            DestroyWindow(hwnd_);
            return 1;
        }

        MSG message{};
        while (!done_ && GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        return exit_code_;
    }

private:
    static const wchar_t* class_name() {
        return L"AxiomQuickAddOwner";
    }

    static bool register_class(HINSTANCE instance) {
        static ATOM atom = 0;
        if (atom != 0) return true;
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.hInstance = instance;
        wc.lpfnWndProc = &QuickAddController::window_proc;
        wc.lpszClassName = class_name();
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        atom = RegisterClassExW(&wc);
        return atom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }

    bool create_owner() {
        if (!register_class(instance_)) return false;
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const UINT dpi = GetDpiForSystem();
        const int width = MulDiv(840, static_cast<int>(dpi), USER_DEFAULT_SCREEN_DPI);
        const int height = MulDiv(650, static_cast<int>(dpi), USER_DEFAULT_SCREEN_DPI);
        const int x = work.left + ((work.right - work.left) - width) / 2;
        const int y = work.top + ((work.bottom - work.top) - height) / 2;
        hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW, class_name(), L"Axiom",
                                WS_OVERLAPPED,
                                x, y, width, height,
                                nullptr, nullptr, instance_, this);
        if (hwnd_ == nullptr) return false;
        set_dark_title_bar(hwnd_, theme_.dark);
        return true;
    }

    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        QuickAddController* controller = nullptr;
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
            controller = static_cast<QuickAddController*>(create->lpCreateParams);
            controller->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(controller));
        } else {
            controller = reinterpret_cast<QuickAddController*>(
                GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (controller != nullptr) {
            return controller->handle_message(message, wparam, lparam);
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }

    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam) {
        switch (message) {
            case kOperationDoneMessage:
                on_operation_done(lparam);
                return 0;
            case WM_CLOSE:
                operation_runner_.cancel();
                return 0;
            case WM_DESTROY:
                operation_runner_.cancel();
                operation_runner_.finish();
                if (!done_) {
                    done_ = true;
                    exit_code_ = 1;
                }
                return 0;
        }
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }

    int show_message(std::wstring_view message,
                     axiom::gui::MessageDialogIcon icon,
                     std::wstring_view title = L"Axiom",
                     axiom::gui::MessageDialogButtons buttons =
                         axiom::gui::MessageDialogButtons::ok,
                     int default_result = IDOK) const {
        return axiom::gui::show_message_dialog(
            hwnd_, instance_, GetDpiForWindow(hwnd_), theme_.dark,
            title, message, icon, buttons, default_result);
    }

    static axiom::gui::ArchiveFeatureAvailability implemented_feature_availability() {
        axiom::gui::ArchiveFeatureAvailability availability;
        availability.metadata = false;
        availability.update = true;
        availability.comments = true;
        availability.lock = true;
        availability.encryption = true;
        availability.recovery = true;
        availability.volumes = true;
        availability.authenticity = true;
        availability.sfx = true;
        availability.posix_metadata = true;
        availability.header_encryption = true;
        availability.kdf_presets = false;
        return availability;
    }

    static std::optional<std::uint64_t> parse_volume_size(
        const std::wstring& text, int unit) {
        if (text.empty()) return std::uint64_t{0};
        wchar_t* end = nullptr;
        errno = 0;
        const unsigned long long value = _wcstoui64(text.c_str(), &end, 10);
        if (errno == ERANGE || end == text.c_str() || *end != L'\0' || value == 0 ||
            unit < 0 || unit > 3) {
            return std::nullopt;
        }
        std::uint64_t multiplier = 1024;
        for (int index = 0; index < unit; ++index) {
            if (multiplier > std::numeric_limits<std::uint64_t>::max() / 1024) {
                return std::nullopt;
            }
            multiplier *= 1024;
        }
        if (value > std::numeric_limits<std::uint64_t>::max() / multiplier) {
            return std::nullopt;
        }
        return static_cast<std::uint64_t>(value) * multiplier;
    }

    static bool same_filesystem_path(const fs::path& left, const fs::path& right) {
        std::error_code error;
        if (fs::equivalent(left, right, error)) return true;
        return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
    }

    static std::wstring sanitize_archive_stem(std::wstring stem) {
        for (wchar_t& ch : stem) {
            if (ch < L' ' || ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' ||
                ch == L'/' || ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*') {
                ch = L'_';
            }
        }
        while (!stem.empty() && (stem.back() == L' ' || stem.back() == L'.')) {
            stem.pop_back();
        }
        while (!stem.empty() && stem.front() == L' ') stem.erase(stem.begin());
        if (stem.empty()) return L"Archive";
        return stem;
    }

    static bool path_is_directory(const fs::path& path) {
        std::error_code error;
        return fs::is_directory(path, error);
    }

    static std::wstring archive_stem_for_inputs(const std::vector<fs::path>& paths,
                                                const fs::path& current_folder) {
        if (paths.size() == 1) {
            fs::path name = paths.front().filename();
            if (name.empty()) name = paths.front().root_name();
            std::wstring stem = path_is_directory(paths.front())
                ? name.wstring()
                : name.stem().wstring();
            if (stem.empty()) stem = name.wstring();
            return sanitize_archive_stem(std::move(stem));
        }
        fs::path common_parent = paths.empty() ? fs::path{} : paths.front().parent_path();
        bool same_parent = !common_parent.empty();
        for (const auto& path : paths) {
            if (path.parent_path().empty() ||
                !same_filesystem_path(common_parent, path.parent_path())) {
                same_parent = false;
                break;
            }
        }
        fs::path name = same_parent ? common_parent.filename() : current_folder.filename();
        if (name.empty() && same_parent) name = common_parent.root_name();
        if (name.empty()) name = L"Selected items";
        return sanitize_archive_stem(name.wstring());
    }

    static bool output_collides_with_input(const fs::path& output,
                                           const std::vector<fs::path>& paths) {
        for (const auto& path : paths) {
            if (same_filesystem_path(output, path)) return true;
            std::error_code type_error;
            if (!fs::is_directory(path, type_error) || type_error) continue;
            std::error_code input_error;
            std::error_code output_error;
            const fs::path input_root = fs::weakly_canonical(path, input_error);
            const fs::path normalized_output =
                fs::weakly_canonical(output, output_error);
            if (input_error || output_error) continue;
            const fs::path relative =
                normalized_output.lexically_relative(input_root);
            if (!relative.empty() && relative.native() != L"." &&
                *relative.begin() != L"..") {
                return true;
            }
        }
        return false;
    }

    static fs::path avoid_archive_input_collision(fs::path output,
                                                  const std::vector<fs::path>& paths) {
        if (!output_collides_with_input(output, paths)) return output;
        const fs::path parent = output.parent_path();
        const std::wstring stem = output.stem().wstring();
        const std::wstring extension = output.extension().wstring();
        fs::path candidate = parent / (stem + L" archive" + extension);
        for (int index = 2; output_collides_with_input(candidate, paths) && index < 100;
             ++index) {
            candidate = parent / (stem + L" archive " + std::to_wstring(index) + extension);
        }
        return candidate;
    }

    fs::path default_archive_path() const {
        const fs::path source_folder = inputs_.front().parent_path();
        const std::wstring file_name = archive_stem_for_inputs(inputs_, source_folder) + L".axar";
        fs::path folder = source_folder;
        if (application_options_.archive_output_mode == 1 &&
            !persisted_settings_.last_archive_output_folder.empty()) {
            folder = persisted_settings_.last_archive_output_folder;
        } else if (application_options_.archive_output_mode == 2 &&
                   !application_options_.archive_output_folder.empty()) {
            folder = application_options_.archive_output_folder;
        }
        return avoid_archive_input_collision(folder / file_name, inputs_);
    }

    axiom::CompressionOptions compression_options(
        const axiom::gui::CreateArchiveDialogOptions& dialog_options) const {
        axiom::CompressionOptions options;
        axiom::apply_compression_level(options, dialog_options.level);
        options.method = dialog_options.method;
        options.codec_level = dialog_options.codec_level;
        options.lzma_binary_tree = dialog_options.lzma_binary_tree;
        options.thread_count = dialog_options.thread_count;
        options.io_buffer_size = configured_io_buffer_size(application_options_);
        if (dialog_options.dictionary_size != 0) {
            options.window_size = dialog_options.dictionary_size;
        }
        if (dialog_options.word_size != 0) {
            options.nice_length = dialog_options.word_size;
        }
        if (dialog_options.solid_block_size != 0) {
            options.block_size = dialog_options.solid_block_size;
            options.auto_block_size_for_threads = false;
        }
        if (application_options_.memory_limit_mode == 1) {
            if (const auto limit = parse_size_setting(application_options_.memory_limit)) {
                const std::size_t capped = static_cast<std::size_t>(
                    std::min<std::uint64_t>(*limit, std::numeric_limits<std::size_t>::max()));
                const std::size_t practical_cap = std::max<std::size_t>(capped, 64u << 10);
                options.window_size = std::min(options.window_size, practical_cap);
                options.block_size = std::min(options.block_size, practical_cap);
                options.auto_block_size_for_threads = false;
            }
        }
        return options;
    }

    void apply_operation_priority() {
        operation_priority_changed_ = false;
        previous_priority_class_ = 0;
        DWORD desired = 0;
        if (application_options_.worker_priority == 1) {
            desired = BELOW_NORMAL_PRIORITY_CLASS;
        } else if (application_options_.worker_priority == 2) {
            desired = PROCESS_MODE_BACKGROUND_BEGIN;
        } else {
            return;
        }
        HANDLE process = GetCurrentProcess();
        previous_priority_class_ = GetPriorityClass(process);
        if (previous_priority_class_ != 0 && previous_priority_class_ != desired &&
            SetPriorityClass(process, desired)) {
            operation_priority_changed_ = true;
        }
    }

    void restore_operation_priority() {
        if (operation_priority_changed_ && previous_priority_class_ != 0) {
            SetPriorityClass(GetCurrentProcess(), previous_priority_class_);
        }
        operation_priority_changed_ = false;
        previous_priority_class_ = 0;
    }

    bool start_create_operation(axiom::gui::CreateArchiveDialogOptions dialog_options) {
        const fs::path archive = dialog_options.archive_path;
        if (archive.empty()) {
            show_message(L"Choose an output archive path.",
                         axiom::gui::MessageDialogIcon::information);
            return false;
        }
        const auto output_format = dialog_options.archive_format;
        if (output_format != axiom::ArchiveFormat::axar &&
            output_format != axiom::ArchiveFormat::zip) {
            show_message(L"Choose a supported archive format (.axar or .zip).",
                         axiom::gui::MessageDialogIcon::warning, L"Archive format");
            return false;
        }
        const bool provider_can_write = output_format == axiom::ArchiveFormat::axar ||
                                        output_format == axiom::ArchiveFormat::zip;
        if (!provider_can_write &&
            dialog_options.features.update_mode == axiom::gui::ArchiveUpdateMode::create_new) {
            show_message(
                L"This format is read-only in Axiom. Create .axar or .zip archives instead.",
                axiom::gui::MessageDialogIcon::warning,
                L"Archive format");
            return false;
        }
        if (!provider_can_write &&
            dialog_options.features.update_mode != axiom::gui::ArchiveUpdateMode::create_new) {
            show_message(L"This archive format is read-only and cannot be updated.",
                         axiom::gui::MessageDialogIcon::warning,
                         L"Archive format");
            return false;
        }

        auto options = compression_options(dialog_options);
        const auto mode = dialog_options.features.update_mode;
        axiom::gui::apply_input_patterns(dialog_options.features, options);
        axiom::gui::apply_content_dedup_options(
            dialog_options.features,
            output_format == axiom::ArchiveFormat::axar &&
                mode == axiom::gui::ArchiveUpdateMode::create_new,
            options);
        options.skip_unreadable_files =
            mode == axiom::gui::ArchiveUpdateMode::create_new;
        options.encrypt_header = dialog_options.features.encrypt_names;
        options.recovery_percent = static_cast<unsigned>(
            std::clamp(dialog_options.features.recovery_percent, 0, 100));
        options.password = dialog_options.features.encrypt_data
            ? utf8(dialog_options.features.password)
            : std::string{};
        const auto volume_size = parse_volume_size(
            dialog_options.features.volume_size, dialog_options.features.volume_unit);
        if (!volume_size) {
            show_message(L"Enter a valid positive split-volume size, or leave it blank.",
                         axiom::gui::MessageDialogIcon::warning,
                         L"Recovery and volumes");
            return false;
        }
        const bool split_after = *volume_size != 0;
        const bool recovery_volumes = dialog_options.features.create_recovery_volumes;
        if (recovery_volumes && !split_after) {
            show_message(L"Set a split-volume size before enabling recovery volumes.",
                         axiom::gui::MessageDialogIcon::warning,
                         L"Recovery and volumes");
            return false;
        }

        const std::string comment = utf8(dialog_options.features.comment);
        const bool set_comment = mode != axiom::gui::ArchiveUpdateMode::create_new ||
                                 !comment.empty();
        const bool repack_after = dialog_options.features.repack_after_update &&
                                  mode != axiom::gui::ArchiveUpdateMode::create_new;
        const bool lock_after = dialog_options.features.lock_archive;
        const bool sign_after = dialog_options.features.sign_archive;
        const bool create_sfx_after = dialog_options.features.create_sfx;
        const bool native_archive = output_format == axiom::ArchiveFormat::axar;
        const bool zip_archive = output_format == axiom::ArchiveFormat::zip;
        if (!native_archive &&
            ((!zip_archive && dialog_options.features.encrypt_data) ||
             dialog_options.features.encrypt_names ||
             !dialog_options.features.comment.empty() ||
             dialog_options.features.lock_archive ||
             dialog_options.features.repack_after_update ||
             dialog_options.features.recovery_percent != 0 ||
             (!zip_archive && !dialog_options.features.volume_size.empty()) ||
             dialog_options.features.create_recovery_volumes ||
             dialog_options.features.sign_archive ||
             (!zip_archive && dialog_options.features.create_sfx))) {
            show_message(
                L"The selected archive format does not support one or more Axiom-only "
                L"options. ZIP supports data encryption, split volumes, and SFX; choose "
                L"Axiom format for encrypted names, recovery, signing, comments, or locking.",
                axiom::gui::MessageDialogIcon::warning,
                L"Archive format");
            return false;
        }
        if (create_sfx_after && split_after) {
            show_message(L"Self-extracting archives and split volumes are separate output "
                         L"modes. Disable one of them.",
                         axiom::gui::MessageDialogIcon::warning,
                         L"Archive output");
            return false;
        }
        fs::path sfx_output = dialog_options.features.sfx_destination;
        if (create_sfx_after && sfx_output.empty()) {
            sfx_output = archive;
            sfx_output.replace_extension(L".exe");
        }
        const fs::path final_output = create_sfx_after ? sfx_output : archive;
        if (output_collides_with_input(final_output, inputs_)) {
            show_message(
                L"The output conflicts with the selected input:\n\n" +
                    final_output.wstring() +
                    L"\n\nThe output cannot replace a selected input or be placed inside a selected source folder. Choose a different name or folder.",
                axiom::gui::MessageDialogIcon::warning,
                L"Archive output");
            return false;
        }
        if (application_options_.confirm_overwrite &&
            mode == axiom::gui::ArchiveUpdateMode::create_new) {
            std::error_code exists_error;
            const fs::path output_path = final_output;
            if (!output_path.empty() && fs::exists(output_path, exists_error)) {
                if (show_message(
                        L"Replace the existing output file?\n\n" + output_path.wstring(),
                        axiom::gui::MessageDialogIcon::warning,
                        L"Overwrite output",
                        axiom::gui::MessageDialogButtons::yes_no,
                        IDNO) != IDYES) {
                    return false;
                }
            }
        }

        axiom::ArchiveSigningKey signing_key;
        if (sign_after) {
            std::ifstream key_file(dialog_options.features.signing_key, std::ios::binary);
            if (!key_file ||
                !key_file.read(reinterpret_cast<char*>(signing_key.secret_key.data()),
                               static_cast<std::streamsize>(signing_key.secret_key.size())) ||
                key_file.peek() != std::char_traits<char>::eof()) {
                show_message(L"Choose a valid 64-byte Axiom signing key.",
                             axiom::gui::MessageDialogIcon::error,
                             L"Sign archive");
                return false;
            }
            std::copy_n(signing_key.secret_key.begin() + 32,
                        signing_key.public_key.size(), signing_key.public_key.begin());
        }
        secure_clear(dialog_options.features.password);

        std::wstring running = L"Compressing...";
        std::wstring success = L"Archive created: " + archive.wstring();
        if (create_sfx_after) {
            running = L"Creating self-extracting archive...";
            success = L"Self-extracting archive created: " + sfx_output.wstring();
        } else if (split_after) {
            running = L"Creating split archive volumes...";
            success = L"Split archive volumes created beside: " + archive.wstring();
        }

        operation_archive_output_ = archive;
        if (!operation_window_.create(
                hwnd_, instance_, running, create_sfx_after ? sfx_output : archive,
                make_operation_window_theme(theme_),
                [this](bool paused) {
                    if (!operation_runner_.running()) return;
                    operation_runner_.set_paused(paused);
                },
                [this] {
                    if (!operation_runner_.running()) return;
                    operation_runner_.cancel();
                    operation_window_.set_cancelling();
                })) {
            show_message(L"Could not create the operation progress window.",
                         axiom::gui::MessageDialogIcon::error);
            return false;
        }

        apply_operation_priority();
        const std::vector<fs::path> inputs = inputs_;
        // The SFX options authored on the dialog become the configuration
        // embedded in the generated executable.
        const auto sfx_config = axiom::sfx::encode_sfx_config(
            axiom::gui::sfx_config_from_features(dialog_options.features));
        const auto sfx_tier =
            axiom::gui::sfx_stub_tier_from_features(dialog_options.features);
        const bool test_after = dialog_options.features.test_after;
        const bool delete_sources = dialog_options.features.delete_sources;
        std::vector<fs::path> separate;
        if (separate_archives_wanted(dialog_options.features, inputs.size(),
                                     dialog_options.snapshot_repository)) {
            separate = separate_archive_paths(inputs, archive.parent_path(),
                                              archive.extension().wstring());
            success = L"Created " + std::to_wstring(separate.size()) + L" archives in: " +
                      archive.parent_path().wstring();
        }
        const bool started = operation_runner_.start(
            hwnd_, kOperationDoneMessage,
            running, success,
            [inputs, archive, options, mode, comment, set_comment,
             repack_after, lock_after, sign_after, signing_key,
             create_sfx_after, sfx_output, split_after, sfx_config, sfx_tier,
             volume_size = *volume_size, recovery_volumes,
             test_after, delete_sources, separate](
                std::shared_ptr<axiom::OperationControl> operation) mutable {
                auto run_options = options;
                run_options.operation = operation;
                if (!separate.empty()) {
                    create_separate_archives(inputs, separate, run_options, comment, set_comment,
                                             sign_after ? &signing_key : nullptr, lock_after,
                                             test_after, delete_sources);
                    if (sign_after) {
                        SecureZeroMemory(signing_key.secret_key.data(),
                                         signing_key.secret_key.size());
                    }
                    return;
                }
                const auto* provider = axiom::archive_provider_for_path(archive);
                if (provider == nullptr) {
                    throw std::runtime_error("unsupported archive format");
                }
                try {
                    switch (mode) {
                        case axiom::gui::ArchiveUpdateMode::add_or_replace:
                            provider->add(inputs, archive, run_options);
                            break;
                        case axiom::gui::ArchiveUpdateMode::update_newer:
                            provider->update(inputs, archive, run_options, false);
                            break;
                        case axiom::gui::ArchiveUpdateMode::fresh_existing:
                            provider->update(inputs, archive, run_options, true);
                            break;
                        case axiom::gui::ArchiveUpdateMode::synchronize:
                            provider->sync(inputs, archive, run_options);
                            break;
                        default:
                            if (provider->info().format == axiom::ArchiveFormat::zip &&
                                split_after) {
                                axiom::ArchiveCreateRequest request;
                                request.inputs = inputs;
                                request.archive_path = archive;
                                request.options = run_options;
                                request.output.volume_size = volume_size;
                                provider->create(request);
                            } else {
                                provider->create(inputs, archive, run_options);
                            }
                            break;
                    }
                    if (provider->info().native && set_comment) {
                        axiom::set_archive_comment(archive, comment, run_options);
                    }
                    if (provider->info().native && repack_after) {
                        axiom::repack_archive(archive, run_options);
                    }
                    if (provider->info().native && sign_after) {
                        axiom::sign_archive(archive, signing_key, run_options);
                        SecureZeroMemory(signing_key.secret_key.data(),
                                         signing_key.secret_key.size());
                    }
                    if (provider->info().native && lock_after) {
                        axiom::lock_archive(archive, run_options);
                    }
                    if (test_after) {
                        test_created_archive(archive, run_options.password,
                                             run_options.thread_count, operation);
                    }
                    if (provider->info().native && split_after) {
                        const std::uint64_t archive_bytes = fs::file_size(archive);
                        if (volume_size >= archive_bytes) {
                            throw std::invalid_argument(
                                "split volume size must be smaller than the completed archive (" +
                                std::to_string(archive_bytes) + " bytes)");
                        }
                        const std::uint64_t data_volumes = std::max<std::uint64_t>(
                            1, 1 + (archive_bytes - 1) / volume_size);
                        if (data_volumes > 254) {
                            throw std::invalid_argument(
                                "split volume size would create more than 254 data volumes");
                        }
                        const unsigned recovery_count = recovery_volumes
                            ? static_cast<unsigned>(std::max<std::uint64_t>(
                                1, (data_volumes *
                                    std::max<unsigned>(options.recovery_percent, 10) +
                                    99) / 100))
                            : 0;
                        if (recovery_count > 255 - data_volumes) {
                            throw std::invalid_argument(
                                "recovery volume count would exceed the 255-volume set limit");
                        }
                        axiom::create_archive_volumes(
                            archive, volume_size, recovery_count, operation);
                        std::error_code remove_error;
                        if (!fs::remove(archive, remove_error) && remove_error) {
                            throw fs::filesystem_error(
                                "could not remove the unsplit archive", archive,
                                remove_error);
                        }
                    } else if (provider->info().format == axiom::ArchiveFormat::zip &&
                               split_after &&
                               mode != axiom::gui::ArchiveUpdateMode::create_new) {
                        const std::uint64_t archive_bytes = fs::file_size(archive);
                        if (volume_size >= archive_bytes) {
                            throw std::invalid_argument(
                                "split volume size must be smaller than the completed archive (" +
                                std::to_string(archive_bytes) + " bytes)");
                        }
                        axiom::create_zip_volumes(archive, volume_size, operation);
                    }
                    if (create_sfx_after) {
                        axiom::sfx::create_from_module_file(
                            GetModuleHandleW(nullptr), archive, sfx_output,
                            operation, options.io_buffer_size,
                            std::span<const std::uint8_t>(sfx_config), sfx_tier);
                        std::error_code remove_error;
                        if (!fs::remove(archive, remove_error) && remove_error) {
                            std::error_code cleanup_error;
                            fs::remove(sfx_output, cleanup_error);
                            throw fs::filesystem_error(
                                "could not remove the intermediate SFX archive",
                                archive, remove_error);
                        }
                    }
                    if (delete_sources) recycle_archived_sources(inputs, run_options, *operation);
                } catch (...) {
                    if (create_sfx_after &&
                        mode == axiom::gui::ArchiveUpdateMode::create_new) {
                        std::error_code cleanup_error;
                        fs::remove(archive, cleanup_error);
                    }
                    throw;
                }
            });
        if (!started) {
            restore_operation_priority();
            operation_window_.close();
            show_message(L"Another operation is already running.",
                         axiom::gui::MessageDialogIcon::information);
            return false;
        }
        operation_window_.set_progress_source(operation_runner_.control());
        return true;
    }

    void on_operation_done(LPARAM lparam) {
        std::unique_ptr<axiom::gui::OperationResult> result(
            reinterpret_cast<axiom::gui::OperationResult*>(lparam));
        operation_runner_.finish();
        restore_operation_priority();
        operation_window_.close();
        exit_code_ = (!result || result->ok || result->cancelled) ? 0 : 1;
        done_ = true;
        if (result && !result->cancelled) {
            show_message(result->message,
                         result->ok && result->has_warnings
                             ? axiom::gui::MessageDialogIcon::warning
                             : result->ok ? axiom::gui::MessageDialogIcon::information
                                          : axiom::gui::MessageDialogIcon::error,
                         result->ok && result->has_warnings
                             ? L"Axiom warning"
                             : result->ok ? L"Axiom" : L"Axiom error");
        }
        DestroyWindow(hwnd_);
    }

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    ThemePalette theme_;
    axiom::gui::PersistedGuiSettings persisted_settings_;
    axiom::gui::ApplicationDialogOptions application_options_;
    std::vector<fs::path> inputs_;
    axiom::gui::OperationRunner operation_runner_;
    axiom::gui::OperationProgressWindow operation_window_;
    fs::path operation_archive_output_;
    DWORD previous_priority_class_ = 0;
    bool operation_priority_changed_ = false;
    bool done_ = false;
    int exit_code_ = 0;
};

class QuickExtractController {
public:
    int run(HINSTANCE instance, std::vector<fs::path> archives,
            std::optional<ExtractBatchMode> batch) {
        archives_ = batch ? batch_archives(archives) : std::move(archives);
        if (archives_.empty()) return 0;
        instance_ = instance;
        archive_ = archives_.front();
        batch_ = batch;
        persisted_settings_ = axiom::gui::load_gui_settings();
        application_options_ = persisted_settings_.application;
        configure_dialog_appearance(application_options_);
        theme_ = make_theme(application_options_.theme_mode,
                            application_options_.accent_color_mode,
                            application_options_.custom_accent_color);
        if (!create_owner()) return 1;
        begin_archive_analysis();

        MSG message{};
        while (!done_ && GetMessageW(&message, nullptr, 0, 0) > 0) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        return exit_code_;
    }

private:
    static constexpr UINT kArchiveAnalysisDoneMessage = WM_APP + 20;
    struct ArchiveAnalysis {
        fs::path archive;
        const axiom::ArchiveProvider* provider = nullptr;
        axiom::ArchiveCapabilities capabilities;
        std::wstring error;
    };
    using ArchiveAnalysisResult = std::vector<ArchiveAnalysis>;
    static const wchar_t* class_name() {
        return L"AxiomQuickExtractOwner";
    }

    static bool register_class(HINSTANCE instance) {
        static ATOM atom = 0;
        if (atom != 0) return true;
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.hInstance = instance;
        wc.lpfnWndProc = &QuickExtractController::window_proc;
        wc.lpszClassName = class_name();
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        atom = RegisterClassExW(&wc);
        return atom != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    }

    bool create_owner() {
        if (!register_class(instance_)) return false;
        RECT work{};
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
        const UINT dpi = GetDpiForSystem();
        const int width = MulDiv(540, static_cast<int>(dpi), USER_DEFAULT_SCREEN_DPI);
        const int height = MulDiv(320, static_cast<int>(dpi), USER_DEFAULT_SCREEN_DPI);
        const int x = work.left + ((work.right - work.left) - width) / 2;
        const int y = work.top + ((work.bottom - work.top) - height) / 2;
        hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW, class_name(), L"Axiom",
                                WS_OVERLAPPED,
                                x, y, width, height,
                                nullptr, nullptr, instance_, this);
        if (hwnd_ == nullptr) return false;
        set_dark_title_bar(hwnd_, theme_.dark);
        return true;
    }

    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
        QuickExtractController* controller = nullptr;
        if (message == WM_NCCREATE) {
            const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
            controller = static_cast<QuickExtractController*>(create->lpCreateParams);
            controller->hwnd_ = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(controller));
        } else {
            controller = reinterpret_cast<QuickExtractController*>(
                GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }
        if (controller != nullptr) {
            return controller->handle_message(message, wparam, lparam);
        }
        return DefWindowProcW(hwnd, message, wparam, lparam);
    }

    LRESULT handle_message(UINT message, WPARAM wparam, LPARAM lparam) {
        switch (message) {
            case kOperationDoneMessage:
                on_operation_done(lparam);
                return 0;
            case kArchiveAnalysisDoneMessage:
                on_archive_analysis_done(lparam);
                return 0;
            case WM_CLOSE:
                operation_runner_.cancel();
                return 0;
            case WM_DESTROY:
                operation_runner_.cancel();
                operation_runner_.finish();
                {
                    MSG queued{};
                    while (PeekMessageW(&queued, hwnd_, kArchiveAnalysisDoneMessage,
                                        kArchiveAnalysisDoneMessage, PM_REMOVE)) {
                        delete reinterpret_cast<ArchiveAnalysisResult*>(queued.lParam);
                    }
                }
                if (!done_) {
                    done_ = true;
                    exit_code_ = 1;
                }
                return 0;
        }
        return DefWindowProcW(hwnd_, message, wparam, lparam);
    }

    int show_message(std::wstring_view message,
                     axiom::gui::MessageDialogIcon icon,
                     std::wstring_view title = L"Axiom",
                     axiom::gui::MessageDialogButtons buttons =
                         axiom::gui::MessageDialogButtons::ok,
                     int default_result = IDOK) const {
        return axiom::gui::show_message_dialog(
            hwnd_, instance_, GetDpiForWindow(hwnd_), theme_.dark,
            title, message, icon, buttons, default_result);
    }

    static axiom::gui::ArchiveFeatureAvailability availability_from_capabilities(
        const axiom::ArchiveCapabilities& capabilities) {
        axiom::gui::ArchiveFeatureAvailability availability;
        availability.metadata = capabilities.metadata;
        availability.update = capabilities.update;
        availability.comments = capabilities.comments;
        availability.lock = capabilities.lock;
        availability.quick_open = capabilities.selective_extract;
        availability.encryption = capabilities.encryption || capabilities.encrypted;
        availability.header_encryption = capabilities.encryption;
        availability.kdf_presets = false;
        availability.volumes = capabilities.can_create_volumes;
        availability.recovery = capabilities.recovery_records;
        availability.authenticity = capabilities.authenticity;
        availability.sfx = capabilities.sfx;
        availability.posix_metadata = capabilities.metadata;
        return availability;
    }

    fs::path default_destination() const {
        if (application_options_.extract_destination_mode == 1 &&
            !persisted_settings_.last_extract_destination_folder.empty()) {
            return fs::path(persisted_settings_.last_extract_destination_folder) /
                   archive_.stem();
        }
        if (application_options_.extract_destination_mode == 2 &&
            !application_options_.extract_destination_folder.empty()) {
            return fs::path(application_options_.extract_destination_folder) /
                   archive_.stem();
        }
        return archive_.parent_path() / archive_.stem();
    }

    void begin_archive_analysis() {
        const HWND target = hwnd_;
        const std::vector<fs::path> archives =
            batch_ ? archives_ : std::vector<fs::path>{archive_};
        std::thread([target, archives] {
            auto result = std::make_unique<ArchiveAnalysisResult>();
            for (const auto& archive : archives) {
                auto& analysis = result->emplace_back();
                analysis.archive = archive;
                try {
                    const auto* provider = axiom::archive_provider_for_path(archive);
                    if (provider == nullptr) {
                        throw std::runtime_error("unsupported archive format");
                    }
                    analysis.provider = provider;
                    analysis.capabilities = provider->capabilities(archive);
                } catch (const std::exception& error) {
                    analysis.error = widen(error.what());
                }
            }
            auto* payload = result.release();
            if (!PostMessageW(target, kArchiveAnalysisDoneMessage, 0,
                              reinterpret_cast<LPARAM>(payload))) {
                delete payload;
            }
        }).detach();
    }

    void on_archive_analysis_done(LPARAM lparam) {
        std::unique_ptr<ArchiveAnalysisResult> result(
            reinterpret_cast<ArchiveAnalysisResult*>(lparam));
        if (result && batch_) {
            if (!start_batch_extract(std::move(*result))) {
                done_ = true;
                if (hwnd_ != nullptr && IsWindow(hwnd_)) DestroyWindow(hwnd_);
            }
            return;
        }
        if (!result || result->empty() || !result->front().error.empty()) {
            show_message(result && !result->empty() ? result->front().error
                                                    : L"Archive analysis failed.",
                         axiom::gui::MessageDialogIcon::error, L"Open archive");
            exit_code_ = 1;
            done_ = true;
            DestroyWindow(hwnd_);
            return;
        }
        if (!prompt_and_start_extract(result->front().provider, result->front().capabilities)) {
            done_ = true;
            if (hwnd_ != nullptr && IsWindow(hwnd_)) DestroyWindow(hwnd_);
        }
    }

    bool prompt_and_start_extract(const axiom::ArchiveProvider* provider,
                                  axiom::ArchiveCapabilities capabilities) {
        if (provider == nullptr) {
            show_message(L"This archive format is not supported.",
                         axiom::gui::MessageDialogIcon::warning,
                         L"Extract archive");
            exit_code_ = 1;
            return false;
        }

        if (!capabilities.extract && !capabilities.encrypted) {
            show_message(L"This archive format does not support extraction.",
                         axiom::gui::MessageDialogIcon::information,
                         L"Extract archive");
            exit_code_ = 1;
            return false;
        }

        axiom::gui::ExtractArchiveDialogOptions dialog_options;
        dialog_options.destination = default_destination();
        dialog_options.thread_count = application_options_.default_thread_count;
        dialog_options.feature_availability = availability_from_capabilities(capabilities);
        dialog_options.feature_availability.encryption = capabilities.encrypted;
        dialog_options.features.verify_signature = application_options_.verify_signatures;
        if (!axiom::gui::show_extract_archive_dialog(hwnd_, archive_, dialog_options)) {
            exit_code_ = 0;
            return false;
        }

        if (dialog_options.destination.has_parent_path()) {
            persisted_settings_.last_extract_destination_folder =
                dialog_options.destination.parent_path().wstring();
            axiom::gui::save_gui_settings(persisted_settings_);
        }

        if (capabilities.encrypted && dialog_options.features.password.empty() &&
            !axiom::gui::show_archive_password_dialog(
                hwnd_, dialog_options.features.password)) {
            exit_code_ = 0;
            return false;
        }

        axiom::ExtractOptions options;
        options.thread_count = dialog_options.thread_count;
        options.io_buffer_size = configured_io_buffer_size(application_options_);
        options.mark_of_the_web = configured_mark_of_the_web(application_options_);
        options.restore_mtime = dialog_options.restore_mtime;
        options.overwrite = dialog_options.overwrite
            ? axiom::ExtractOptions::Overwrite::overwrite
            : axiom::ExtractOptions::Overwrite::fail;
        options.password = utf8(dialog_options.features.password);
        secure_clear(dialog_options.features.password);
        const bool attempt_recovery = dialog_options.features.attempt_recovery;
        const bool verify_signature = dialog_options.features.verify_signature;
        const std::wstring trusted_keys_folder = application_options_.trusted_keys_folder;
        const fs::path destination = dialog_options.destination;

        if (!operation_window_.create(
                hwnd_, instance_, L"Extracting archive", archive_,
                make_operation_window_theme(theme_),
                [this](bool paused) {
                    if (!operation_runner_.running()) return;
                    operation_runner_.set_paused(paused);
                },
                [this] {
                    if (!operation_runner_.running()) return;
                    operation_runner_.cancel();
                    operation_window_.set_cancelling();
                })) {
            show_message(L"Could not create the operation progress window.",
                         axiom::gui::MessageDialogIcon::error);
            exit_code_ = 1;
            return false;
        }

        apply_operation_priority();
        const bool started = operation_runner_.start(
            hwnd_, kOperationDoneMessage,
            L"Extracting archive", L"Extracted to: " + destination.wstring(),
            [archive = archive_, provider, destination, options,
             attempt_recovery, verify_signature, trusted_keys_folder,
             delete_archive = dialog_options.delete_archive](
                std::shared_ptr<axiom::OperationControl> operation) mutable {
                auto run_options = options;
                run_options.operation = operation;
                const auto live_capabilities =
                    provider->capabilities(archive, run_options.password);
                if (verify_signature && live_capabilities.authenticity) {
                    check_archive_signature(archive, run_options.password, trusted_keys_folder);
                }
                extract_archive_part(provider, archive, {}, {}, destination, run_options,
                                     attempt_recovery, live_capabilities.recovery_records);
                if (delete_archive && !move_to_recycle_bin(archive_volume_files(archive))) {
                    operation->add_warning(
                        {axiom::core::path_to_utf8(archive),
                         "was extracted but could not be moved to the Recycle Bin"});
                }
            });
        if (!started) {
            restore_operation_priority();
            operation_window_.close();
            show_message(L"Another operation is already running.",
                         axiom::gui::MessageDialogIcon::information);
            exit_code_ = 1;
            return false;
        }
        operation_window_.set_progress_source(operation_runner_.control());
        return true;
    }

    // "Extract here" and "Extract to its own folder": no dialog, every archive
    // in one operation with one progress window. A damaged or unreadable
    // archive does not stop the others; the failures are listed at the end.
    bool start_batch_extract(ArchiveAnalysisResult analyses) {
        std::vector<std::wstring> failures;
        std::vector<ArchiveAnalysis> usable;
        bool any_encrypted = false;
        for (auto& analysis : analyses) {
            const std::wstring name = analysis.archive.filename().wstring();
            if (!analysis.error.empty()) {
                failures.push_back(name + L": " + analysis.error);
            } else if (!analysis.capabilities.extract && !analysis.capabilities.encrypted) {
                failures.push_back(name + L": this format does not support extraction");
            } else {
                any_encrypted = any_encrypted || analysis.capabilities.encrypted;
                usable.push_back(std::move(analysis));
            }
        }
        if (usable.empty()) {
            show_failures(failures);
            exit_code_ = 1;
            return false;
        }

        std::wstring password;
        if (any_encrypted && !axiom::gui::show_archive_password_dialog(hwnd_, password)) {
            exit_code_ = 0;
            return false;
        }

        axiom::ExtractOptions options;
        options.thread_count = application_options_.default_thread_count;
        options.io_buffer_size = configured_io_buffer_size(application_options_);
        options.mark_of_the_web = configured_mark_of_the_web(application_options_);
        // Nothing already there is replaced: "Extract here" keeps existing
        // files and says how many it kept, and "Extract to its own folder"
        // always makes a new folder.
        options.overwrite = axiom::ExtractOptions::Overwrite::skip;
        options.password = utf8(password);
        secure_clear(password);
        const bool verify_signature = application_options_.verify_signatures;
        const std::wstring trusted_keys_folder = application_options_.trusted_keys_folder;
        const ExtractBatchMode mode = *batch_;
        auto failure_list = std::make_shared<std::vector<std::wstring>>(std::move(failures));
        batch_failures_ = failure_list;

        const bool testing = mode == ExtractBatchMode::test;
        tested_count_ = usable.size();
        const std::wstring verb = testing ? L"Testing " : L"Extracting ";
        const std::wstring title = usable.size() == 1
            ? verb + L"archive"
            : verb + std::to_wstring(usable.size()) + L" archives";
        if (!operation_window_.create(
                hwnd_, instance_, title, usable.front().archive,
                make_operation_window_theme(theme_),
                [this](bool paused) {
                    if (!operation_runner_.running()) return;
                    operation_runner_.set_paused(paused);
                },
                [this] {
                    if (!operation_runner_.running()) return;
                    operation_runner_.cancel();
                    operation_window_.set_cancelling();
                })) {
            show_message(L"Could not create the operation progress window.",
                         axiom::gui::MessageDialogIcon::error);
            exit_code_ = 1;
            return false;
        }

        apply_operation_priority();
        const bool started = operation_runner_.start(
            hwnd_, kOperationDoneMessage, title, L"",
            [usable = std::move(usable), options, mode, verify_signature,
             trusted_keys_folder, failure_list](
                std::shared_ptr<axiom::OperationControl> operation) mutable {
                for (const auto& item : usable) {
                    operation->checkpoint();
                    auto run_options = options;
                    run_options.operation = operation;
                    if (!item.capabilities.encrypted) run_options.password.clear();
                    try {
                        const auto live = item.provider->capabilities(item.archive,
                                                                      run_options.password);
                        if (verify_signature && live.authenticity) {
                            check_archive_signature(item.archive, run_options.password,
                                                    trusted_keys_folder);
                        }
                        if (mode == ExtractBatchMode::test) {
                            axiom::DecompressionOptions test_options;
                            test_options.thread_count = run_options.thread_count;
                            test_options.io_buffer_size = run_options.io_buffer_size;
                            test_options.password = run_options.password;
                            test_options.operation = operation;
                            try {
                                item.provider->test(item.archive, test_options);
                            } catch (const axiom::FormatError&) {
                                if (!live.recovery_records ||
                                    !axiom::repair_archive(item.archive, operation)) {
                                    throw;
                                }
                                item.provider->test(item.archive, test_options);
                                operation->add_warning(
                                    {utf8(item.archive.filename().wstring()),
                                     "was damaged and has been repaired from its recovery record"});
                            }
                            continue;
                        }
                        const auto entries = item.provider->list(item.archive, run_options.password);
                        const auto target = extract_batch_target(item.archive, entries, mode);
                        std::size_t kept = 0;
                        if (mode == ExtractBatchMode::here) {
                            for (const auto& entry : entries) {
                                if (entry.is_directory) continue;
                                std::error_code error;
                                if (fs::exists(target.destination / core::path_from_utf8(entry.path), error)) {
                                    ++kept;
                                }
                            }
                        }
                        extract_archive_part(item.provider, item.archive, {}, {},
                                             target.destination, run_options, true,
                                             live.recovery_records);
                        if (kept != 0) {
                            operation->add_warning(
                                {utf8(item.archive.filename().wstring()),
                                 std::to_string(kept) +
                                     (kept == 1 ? " file was already there and was kept"
                                                : " files were already there and were kept")});
                        }
                    } catch (const axiom::OperationCancelled&) {
                        throw;
                    } catch (const std::exception& error) {
                        failure_list->push_back(item.archive.filename().wstring() + L": " +
                                                widen(error.what()));
                    }
                }
            });
        if (!started) {
            restore_operation_priority();
            operation_window_.close();
            show_message(L"Another operation is already running.",
                         axiom::gui::MessageDialogIcon::information);
            exit_code_ = 1;
            return false;
        }
        operation_window_.set_progress_source(operation_runner_.control());
        return true;
    }

    void show_failures(const std::vector<std::wstring>& failures,
                       std::wstring_view also = {}) const {
        if (failures.empty()) return;
        const bool testing = batch_ && *batch_ == ExtractBatchMode::test;
        std::wstring message;
        if (testing) {
            message = failures.size() == 1 && tested_count_ <= 1
                ? std::wstring(L"The archive failed its test: ")
                : std::to_wstring(failures.size()) + L" of " + std::to_wstring(tested_count_) +
                      L" archives failed their test:\n\n";
        } else {
            message = failures.size() == 1
                ? std::wstring(L"Could not extract ")
                : L"Could not extract " + std::to_wstring(failures.size()) + L" archives:\n\n";
        }
        constexpr std::size_t kShown = 12;
        for (std::size_t index = 0; index < failures.size() && index < kShown; ++index) {
            if (index != 0) message += L"\n";
            message += failures[index];
        }
        if (failures.size() > kShown) {
            message += L"\n...and " + std::to_wstring(failures.size() - kShown) + L" more.";
        }
        if (!also.empty()) {
            message += L"\n\n";
            message += also;
        }
        show_message(message, axiom::gui::MessageDialogIcon::error, L"Axiom error");
    }

    void apply_operation_priority() {
        operation_priority_changed_ = false;
        previous_priority_class_ = 0;
        DWORD desired = 0;
        if (application_options_.worker_priority == 1) {
            desired = BELOW_NORMAL_PRIORITY_CLASS;
        } else if (application_options_.worker_priority == 2) {
            desired = PROCESS_MODE_BACKGROUND_BEGIN;
        } else {
            return;
        }
        HANDLE process = GetCurrentProcess();
        previous_priority_class_ = GetPriorityClass(process);
        if (previous_priority_class_ != 0 && previous_priority_class_ != desired &&
            SetPriorityClass(process, desired)) {
            operation_priority_changed_ = true;
        }
    }

    void restore_operation_priority() {
        if (operation_priority_changed_ && previous_priority_class_ != 0) {
            SetPriorityClass(GetCurrentProcess(), previous_priority_class_);
        }
        operation_priority_changed_ = false;
        previous_priority_class_ = 0;
    }

    void on_operation_done(LPARAM lparam) {
        std::unique_ptr<axiom::gui::OperationResult> result(
            reinterpret_cast<axiom::gui::OperationResult*>(lparam));
        operation_runner_.finish();
        restore_operation_priority();
        operation_window_.close();
        exit_code_ = (!result || result->ok || result->cancelled) ? 0 : 1;
        done_ = true;
        if (batch_) {
            // Quiet on success, as Explorer's own copy is; failures and kept
            // files are reported.
            const auto failures = batch_failures_ ? *batch_failures_ : std::vector<std::wstring>{};
            std::wstring warnings;
            if (result && result->ok && result->has_warnings) {
                warnings = result->message;
                const auto start = warnings.find_first_not_of(L"\r\n ");
                warnings.erase(0, start == std::wstring::npos ? warnings.size() : start);
            }
            if (!failures.empty()) {
                exit_code_ = 1;
                show_failures(failures, warnings);
            } else if (result && !result->ok && !result->cancelled) {
                show_message(result->message, axiom::gui::MessageDialogIcon::error,
                             L"Axiom error");
            } else if (!warnings.empty()) {
                show_message(warnings, axiom::gui::MessageDialogIcon::warning, L"Axiom");
            } else if (result && result->ok && *batch_ == ExtractBatchMode::test) {
                // A test that says nothing has not told anyone anything.
                show_message(tested_count_ == 1
                                 ? std::wstring(L"Archive integrity test passed.")
                                 : L"All " + std::to_wstring(tested_count_) +
                                       L" archives passed their integrity test.",
                             axiom::gui::MessageDialogIcon::information, L"Axiom");
            }
            DestroyWindow(hwnd_);
            return;
        }
        if (result && !result->cancelled) {
            show_message(result->message,
                         result->ok ? axiom::gui::MessageDialogIcon::information
                                    : axiom::gui::MessageDialogIcon::error,
                         result->ok ? L"Axiom" : L"Axiom error");
        }
        DestroyWindow(hwnd_);
    }

    HINSTANCE instance_ = nullptr;
    HWND hwnd_ = nullptr;
    ThemePalette theme_;
    axiom::gui::PersistedGuiSettings persisted_settings_;
    axiom::gui::ApplicationDialogOptions application_options_;
    fs::path archive_;
    std::vector<fs::path> archives_;
    std::optional<ExtractBatchMode> batch_;
    std::shared_ptr<std::vector<std::wstring>> batch_failures_;
    std::size_t tested_count_ = 0;
    axiom::gui::OperationRunner operation_runner_;
    axiom::gui::OperationProgressWindow operation_window_;
    DWORD previous_priority_class_ = 0;
    bool operation_priority_changed_ = false;
    bool done_ = false;
    int exit_code_ = 0;
};

}  // namespace

int run_quick_add_to_archive(HINSTANCE instance, const std::vector<std::wstring>& paths) {
    std::vector<fs::path> inputs;
    inputs.reserve(paths.size());
    for (const auto& path : paths) {
        if (!path.empty()) inputs.emplace_back(path);
    }
    QuickAddController controller;
    return controller.run(instance, std::move(inputs));
}

int run_quick_extract_archive(HINSTANCE instance, const std::wstring& path) {
    QuickExtractController controller;
    return controller.run(instance, {fs::path(path)}, std::nullopt);
}

int run_quick_extract_batch(HINSTANCE instance, const std::vector<std::wstring>& paths,
                            bool own_folder) {
    std::vector<fs::path> archives;
    for (const auto& path : paths) {
        if (!path.empty()) archives.emplace_back(path);
    }
    QuickExtractController controller;
    return controller.run(instance, std::move(archives),
                          own_folder ? ExtractBatchMode::own_folder : ExtractBatchMode::here);
}

int run_quick_test_batch(HINSTANCE instance, const std::vector<std::wstring>& paths) {
    std::vector<fs::path> archives;
    for (const auto& path : paths) {
        if (!path.empty()) archives.emplace_back(path);
    }
    QuickExtractController controller;
    return controller.run(instance, std::move(archives), ExtractBatchMode::test);
}


}  // namespace axiom::gui
