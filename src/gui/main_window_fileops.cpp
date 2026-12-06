// MainWindow file and archive operations: compress/extract/test,
// archive editing commands, drag-and-drop staging, and operation lifecycle.

#include "gui/main_window_internal.hpp"
#include "gui/extract_batch.hpp"

#include <algorithm>
#include <unordered_set>

namespace axiom::gui {

namespace {

constexpr wchar_t kCommandInputDialogClass[] = L"AxiomCommandInputDialog";
constexpr int kCommandInputBase = 5200;
constexpr DWORD kCommandInputDialogStyle =
    WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN | WS_CLIPSIBLINGS |
    WS_THICKFRAME;
constexpr DWORD kCommandInputDialogExStyle =
    WS_EX_WINDOWEDGE | WS_EX_CONTROLPARENT;

struct UpdateSourceMapping {
    std::vector<fs::path> paths;
    std::vector<axiom::ArchiveInput> mapped_inputs;
    std::wstring error;
};

struct ArchiveUpdatePlanBuildResult {
    std::optional<axiom::gui::ArchiveUpdatePlan> plan;
    std::wstring error;
};

void add_selected_archive_effects(
    axiom::gui::ArchiveUpdatePlan& plan,
    const axiom::gui::ArchiveFeatureOptions& features) {
    if (plan.format == axiom::ArchiveFormat::axar) {
        plan.additional_effects.push_back(L"Apply the archive comment setting");
        if (features.repack_after_update) {
            plan.additional_effects.push_back(L"Repack the archive after updating");
        }
        if (features.recovery_percent != 0) {
            plan.additional_effects.push_back(
                L"Set the recovery record to " +
                std::to_wstring(features.recovery_percent) + L"%");
        }
        if (features.sign_archive) {
            plan.additional_effects.push_back(L"Replace the archive signature");
        }
        if (features.lock_archive) {
            plan.additional_effects.push_back(L"Lock the archive after updating");
        }
    }
    if (!features.volume_size.empty()) {
        plan.additional_effects.push_back(L"Create split archive volumes");
    }
    if (features.create_sfx) {
        plan.additional_effects.push_back(L"Create a self-extracting executable");
    }
}

bool archive_text_equal(std::string_view left, std::string_view right) {
    const std::wstring wide_left = widen(left);
    const std::wstring wide_right = widen(right);
    return CompareStringOrdinal(
               wide_left.data(), static_cast<int>(wide_left.size()),
               wide_right.data(), static_cast<int>(wide_right.size()), TRUE) == CSTR_EQUAL;
}

std::string archive_root(std::string_view path) {
    const auto slash = path.find('/');
    return std::string(path.substr(0, slash));
}

bool archive_contains_root(const std::vector<axiom::ArchiveEntry>& entries,
                           std::string_view root) {
    return std::any_of(entries.begin(), entries.end(), [root](const auto& entry) {
        return archive_text_equal(archive_root(entry.path), root);
    });
}

bool filesystem_path_ends_with_archive_path(const fs::path& source,
                                            std::string_view archive_path) {
    std::wstring filesystem = source.lexically_normal().wstring();
    std::wstring archived = widen(archive_path);
    std::replace(filesystem.begin(), filesystem.end(), L'/', L'\\');
    std::replace(archived.begin(), archived.end(), L'/', L'\\');
    if (archived.empty() || archived.size() > filesystem.size()) return false;
    const std::size_t offset = filesystem.size() - archived.size();
    if (offset != 0 && filesystem[offset - 1] != L'\\') return false;
    return CompareStringOrdinal(
               filesystem.data() + offset, static_cast<int>(archived.size()),
               archived.data(), static_cast<int>(archived.size()), TRUE) == CSTR_EQUAL;
}

std::vector<fs::path> immediate_folder_children(const fs::path& folder,
                                                std::error_code& error) {
    std::vector<fs::path> children;
    for (fs::directory_iterator it(folder, fs::directory_options::skip_permission_denied,
                                   error), end;
         !error && it != end; it.increment(error)) {
        children.push_back(it->path());
    }
    std::sort(children.begin(), children.end(), [](const fs::path& left,
                                                   const fs::path& right) {
        return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    return children;
}

UpdateSourceMapping map_update_folder(
    const fs::path& folder, const std::vector<axiom::ArchiveEntry>& entries,
    axiom::gui::ArchiveUpdateMode mode) {
    UpdateSourceMapping result;
    std::error_code status_error;
    if (!fs::is_directory(folder, status_error) || status_error) {
        result.error = L"Choose an accessible source folder.";
        return result;
    }

    fs::path leaf = folder.lexically_normal().filename();
    const std::string folder_name = utf8(leaf.wstring());
    const bool direct_match =
        !folder_name.empty() && archive_contains_root(entries, folder_name);

    std::error_code iterate_error;
    auto children = immediate_folder_children(folder, iterate_error);
    if (iterate_error) {
        result.error = L"Axiom could not enumerate the selected source folder:\n\n" +
                       folder.wstring() + L"\n\n" + widen(iterate_error.message());
        return result;
    }
    const std::size_t child_root_matches = static_cast<std::size_t>(std::count_if(
        children.begin(), children.end(), [&entries](const fs::path& child) {
            return archive_contains_root(entries, utf8(child.filename().wstring()));
        }));

    const bool map_contents = !direct_match && child_root_matches != 0;
    if (!direct_match && !map_contents &&
        (mode == axiom::gui::ArchiveUpdateMode::fresh_existing ||
         mode == axiom::gui::ArchiveUpdateMode::synchronize)) {
        result.error =
            L"The selected folder does not match this archive's stored root paths.\n\n"
            L"Choose the original source folder, or its parent when the archive was "
            L"created from the folder's contents. No archive changes were made.";
        return result;
    }

    if (map_contents || folder_name.empty()) {
        if (children.empty()) {
            result.error =
                L"The selected folder is empty. Axiom will not use an empty or "
                L"unmatched folder as a synchronization source.";
            return result;
        }
        result.paths = children;
        result.mapped_inputs.reserve(children.size());
        for (const auto& child : children) {
            result.mapped_inputs.push_back(
                {child, utf8(child.filename().wstring())});
        }
    } else {
        result.paths.push_back(folder);
        result.mapped_inputs.push_back({folder, folder_name});
    }
    return result;
}

UpdateSourceMapping map_update_files(
    std::vector<fs::path> files, const std::vector<axiom::ArchiveEntry>& entries) {
    UpdateSourceMapping result;
    result.paths = std::move(files);
    result.mapped_inputs.reserve(result.paths.size());
    std::vector<std::string> destinations;
    destinations.reserve(result.paths.size());

    for (const auto& source : result.paths) {
        const axiom::ArchiveEntry* best = nullptr;
        for (const auto& entry : entries) {
            if (entry.is_directory ||
                !filesystem_path_ends_with_archive_path(source, entry.path)) {
                continue;
            }
            if (best == nullptr || entry.path.size() > best->path.size()) {
                best = &entry;
            }
        }

        std::string destination;
        if (best != nullptr) {
            destination = best->path;
        } else {
            destination = utf8(source.filename().wstring());
        }
        if (destination.empty()) {
            result.error = L"A selected file does not have a usable file name:\n\n" +
                           source.wstring();
            return result;
        }
        if (std::any_of(destinations.begin(), destinations.end(),
                        [&destination](const std::string& existing) {
                            return archive_text_equal(existing, destination);
                        })) {
            result.error =
                L"Two selected files map to the same archive path:\n\n" +
                widen(destination) +
                L"\n\nChoose the containing folder so Axiom can preserve their paths.";
            return result;
        }
        destinations.push_back(destination);
        result.mapped_inputs.push_back({source, std::move(destination)});
    }
    return result;
}

struct CommandInputField {
    std::wstring label;
    std::wstring value;
    DWORD style = ES_AUTOHSCROLL;
    std::optional<DialogInputFilter> filter;
    unsigned maximum = 0;
    std::wstring tooltip;
    std::wstring validation_message;
};

struct CommandInputValidationError {
    std::size_t field_index = 0;
    std::wstring message;
};

using CommandInputValidator = std::function<std::optional<CommandInputValidationError>(
    const std::vector<CommandInputField>&)>;

struct CommandInputDialogState {
    HWND window{};
    HWND owner{};
    HWND heading{};
    std::vector<HWND> labels;
    std::vector<HWND> edits;
    HWND ok{};
    HWND cancel{};
    TooltipManager tooltip;
    HINSTANCE instance{};
    HFONT font{};
    HBRUSH background_brush{};
    HBRUSH control_brush{};
    UINT dpi{USER_DEFAULT_SCREEN_DPI};
    bool dark{};
    bool accepted{};
    std::wstring title;
    std::wstring heading_text;
    std::wstring placement_name;
    std::vector<CommandInputField>* fields{};
    CommandInputValidator validator;
};

std::optional<unsigned> parse_unsigned_field(std::wstring text, unsigned maximum);

std::wstring control_text_local(HWND window) {
    const int length = GetWindowTextLengthW(window);
    std::wstring text(static_cast<std::size_t>(length) + 1, L'\0');
    if (length > 0) {
        GetWindowTextW(window, text.data(), length + 1);
    }
    text.resize(static_cast<std::size_t>(length));
    return text;
}

std::vector<HWND> command_input_controls(CommandInputDialogState* state) {
    std::vector<HWND> controls;
    if (state == nullptr) return controls;
    controls.reserve(3 + state->labels.size() + state->edits.size());
    controls.push_back(state->heading);
    controls.insert(controls.end(), state->labels.begin(), state->labels.end());
    controls.insert(controls.end(), state->edits.begin(), state->edits.end());
    controls.push_back(state->ok);
    controls.push_back(state->cancel);
    return controls;
}

void layout_command_input_dialog(CommandInputDialogState* state) {
    if (state == nullptr || state->window == nullptr) return;
    RECT client{};
    GetClientRect(state->window, &client);
    const int margin = scale_for_dialog_dpi(20, state->dpi);
    const int label_width = scale_for_dialog_dpi(240, state->dpi);
    const int row_height = scale_for_dialog_dpi(30, state->dpi);
    const int row_gap = scale_for_dialog_dpi(12, state->dpi);
    const int button_width = scale_for_dialog_dpi(88, state->dpi);
    const int button_height = scale_for_dialog_dpi(30, state->dpi);
    const int button_gap = scale_for_dialog_dpi(10, state->dpi);
    const int button_top = client.bottom - margin - button_height;
    const int heading_height = scale_for_dialog_dpi(82, state->dpi);
    MoveWindow(state->heading, margin, margin, client.right - margin * 2,
               heading_height, TRUE);
    int y = margin + heading_height + scale_for_dialog_dpi(10, state->dpi);
    const int edit_left = margin + label_width + scale_for_dialog_dpi(12, state->dpi);
    const int edit_width = std::max(scale_for_dialog_dpi(120, state->dpi),
                                    static_cast<int>(client.right) - edit_left - margin);
    for (std::size_t index = 0; index < state->labels.size(); ++index) {
        MoveWindow(state->labels[index], margin, y + scale_for_dialog_dpi(5, state->dpi),
                   label_width, row_height, TRUE);
        MoveWindow(state->edits[index], edit_left, y, edit_width, row_height, TRUE);
        y += row_height + row_gap;
    }
    MoveWindow(state->cancel, client.right - margin - button_width, button_top,
               button_width, button_height, TRUE);
    MoveWindow(state->ok, client.right - margin - button_width * 2 - button_gap,
               button_top, button_width, button_height, TRUE);
    state->tooltip.update_layout();
    InvalidateRect(state->window, nullptr, TRUE);
}

void rebuild_command_input_fonts(CommandInputDialogState* state) {
    delete_dialog_font(state->font);
    state->font = create_dialog_font(state->dpi);
    for (HWND control : command_input_controls(state)) {
        set_dialog_control_font(control, state->font);
    }
}

void apply_command_input_theme(CommandInputDialogState* state) {
    if (state == nullptr) return;
    apply_dialog_dark_frame(state->window, state->dark);
    for (HWND control : command_input_controls(state)) {
        apply_dialog_control_theme(control, state->dark);
    }
    state->tooltip.apply_theme(state->dark);
}

LRESULT CALLBACK command_input_dialog_proc(HWND hwnd, UINT message,
                                           WPARAM wparam, LPARAM lparam) {
    auto* state = reinterpret_cast<CommandInputDialogState*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
        state = create == nullptr
                    ? nullptr
                    : static_cast<CommandInputDialogState*>(create->lpCreateParams);
        if (state == nullptr) return FALSE;
        state->window = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
    }
    if (state == nullptr) return DefWindowProcW(hwnd, message, wparam, lparam);

    switch (message) {
        case WM_CREATE: {
            const DialogColors colors = dialog_colors(state->dark);
            state->background_brush = CreateSolidBrush(colors.background);
            state->control_brush = CreateSolidBrush(colors.control_background);
            state->font = create_dialog_font(state->dpi);
            state->tooltip.create(hwnd, state->dpi, state->dark);
            state->heading = CreateWindowExW(
                0, L"STATIC", state->heading_text.c_str(),
                WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | SS_NOPREFIX,
                0, 0, 0, 0, hwnd, nullptr, state->instance, nullptr);
            const std::size_t field_count = state->fields == nullptr ? 0 : state->fields->size();
            state->labels.resize(field_count);
            state->edits.resize(field_count);
            for (std::size_t index = 0; index < field_count; ++index) {
                const auto& field = (*state->fields)[index];
                state->labels[index] = CreateWindowExW(
                    0, L"STATIC", field.label.c_str(),
                    WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | SS_NOPREFIX,
                    0, 0, 0, 0, hwnd, nullptr, state->instance, nullptr);
                state->edits[index] = CreateWindowExW(
                    0, L"EDIT", field.value.c_str(),
                    WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP |
                        WS_BORDER | field.style,
                    0, 0, 0, 0, hwnd,
                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(kCommandInputBase + index)),
                    state->instance, nullptr);
                SendMessageW(state->edits[index], EM_SETMARGINS,
                             EC_LEFTMARGIN | EC_RIGHTMARGIN,
                             MAKELPARAM(scale_for_dialog_dpi(8, state->dpi),
                                         scale_for_dialog_dpi(8, state->dpi)));
                if (field.filter) {
                    apply_dialog_input_filter(state->edits[index], *field.filter,
                                              *field.filter == DialogInputFilter::unsigned_integer
                                                  ? 20 : 24);
                }
                add_dialog_tooltip(state->tooltip, state->edits[index],
                                   field.tooltip.c_str());
            }
            state->ok = CreateWindowExW(
                0, L"BUTTON", L"OK",
                WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP | BS_OWNERDRAW,
                0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(IDOK),
                state->instance, nullptr);
            state->cancel = CreateWindowExW(
                0, L"BUTTON", L"Cancel",
                WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | WS_TABSTOP | BS_OWNERDRAW,
                0, 0, 0, 0, hwnd, reinterpret_cast<HMENU>(IDCANCEL),
                state->instance, nullptr);
            for (HWND control : command_input_controls(state)) {
                set_dialog_control_font(control, state->font);
            }
            apply_command_input_theme(state);
            layout_command_input_dialog(state);
            SendMessageW(hwnd, DM_SETDEFID, IDOK, 0);
            if (!state->edits.empty()) {
                SetFocus(state->edits.front());
                SendMessageW(state->edits.front(), EM_SETSEL, 0, -1);
            }
            return 0;
        }
        case WM_SIZE:
            layout_command_input_dialog(state);
            return 0;
        case WM_DPICHANGED: {
            state->dpi = HIWORD(wparam);
            const auto* suggested = reinterpret_cast<const RECT*>(lparam);
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left,
                         suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            apply_axiom_window_icons(hwnd, state->instance);
            rebuild_command_input_fonts(state);
            state->tooltip.update_dpi(state->dpi);
            layout_command_input_dialog(state);
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto* info = reinterpret_cast<MINMAXINFO*>(lparam);
            const SIZE minimum = dialog_window_size_for_client(
                520, 260, kCommandInputDialogStyle,
                kCommandInputDialogExStyle, state->dpi);
            info->ptMinTrackSize.x = minimum.cx;
            info->ptMinTrackSize.y = minimum.cy;
            return 0;
        }
        case WM_COMMAND:
            if (LOWORD(wparam) == IDOK) {
                if (state->fields != nullptr) {
                    for (std::size_t index = 0; index < state->fields->size(); ++index) {
                        auto& field = (*state->fields)[index];
                        const std::wstring value = control_text_local(state->edits[index]);
                        bool valid = true;
                        if (field.filter == DialogInputFilter::unsigned_integer) {
                            valid = parse_unsigned_field(value, field.maximum).has_value();
                        } else if (field.filter == DialogInputFilter::byte_size) {
                            const auto size = parse_size_setting(value);
                            valid = size.has_value() && *size != 0;
                        }
                        if (!valid) {
                            show_message_dialog(
                                hwnd, state->instance, state->dpi, state->dark,
                                state->title,
                                field.validation_message.empty()
                                    ? L"Enter a valid value for this field."
                                    : field.validation_message,
                                MessageDialogIcon::warning);
                            SetFocus(state->edits[index]);
                            SendMessageW(state->edits[index], EM_SETSEL, 0, -1);
                            return 0;
                        }
                        field.value = value;
                    }
                    if (state->validator) {
                        if (const auto error = state->validator(*state->fields)) {
                            show_message_dialog(
                                hwnd, state->instance, state->dpi, state->dark,
                                state->title, error->message,
                                MessageDialogIcon::warning);
                            if (error->field_index < state->edits.size()) {
                                SetFocus(state->edits[error->field_index]);
                                SendMessageW(state->edits[error->field_index],
                                             EM_SETSEL, 0, -1);
                            }
                            return 0;
                        }
                    }
                }
                state->accepted = true;
                save_named_window_placement(state->placement_name, hwnd);
                destroy_modal_dialog(hwnd);
                return 0;
            }
            if (LOWORD(wparam) == IDCANCEL) {
                save_named_window_placement(state->placement_name, hwnd);
                destroy_modal_dialog(hwnd);
                return 0;
            }
            break;
        case WM_CTLCOLORSTATIC: {
            HDC dc = reinterpret_cast<HDC>(wparam);
            const DialogColors colors = dialog_colors(state->dark);
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, colors.text);
            return reinterpret_cast<LRESULT>(state->background_brush);
        }
        case WM_CTLCOLOREDIT: {
            HDC dc = reinterpret_cast<HDC>(wparam);
            const DialogColors colors = dialog_colors(state->dark);
            SetBkColor(dc, colors.control_background);
            SetTextColor(dc, colors.text);
            return reinterpret_cast<LRESULT>(state->control_brush);
        }
        case WM_DRAWITEM:
            if (lparam != 0) {
                draw_dialog_button(*reinterpret_cast<DRAWITEMSTRUCT*>(lparam), state->dark);
                return TRUE;
            }
            break;
        case WM_ERASEBKGND: {
            RECT client{};
            GetClientRect(hwnd, &client);
            FillRect(reinterpret_cast<HDC>(wparam), &client, state->background_brush);
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            HDC dc = BeginPaint(hwnd, &paint);
            FillRect(dc, &paint.rcPaint, state->background_brush);
            EndPaint(hwnd, &paint);
            return 0;
        }
        case WM_CLOSE:
            save_named_window_placement(state->placement_name, hwnd);
            destroy_modal_dialog(hwnd);
            return 0;
        case WM_NCDESTROY:
            delete_dialog_font(state->font);
            if (state->background_brush != nullptr) DeleteObject(state->background_brush);
            if (state->control_brush != nullptr) DeleteObject(state->control_brush);
            state->window = nullptr;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

bool show_command_input_dialog(HWND owner,
                               HINSTANCE instance,
                               std::wstring title,
                               std::wstring heading,
                               std::vector<CommandInputField>& fields,
                               std::wstring placement_name,
                               CommandInputValidator validator = {}) {
    if (instance == nullptr) instance = GetModuleHandleW(nullptr);
    const UINT dpi = owner != nullptr ? GetDpiForWindow(owner) : GetDpiForSystem();
    CommandInputDialogState state{};
    state.owner = owner;
    state.instance = instance;
    state.dpi = dpi;
    state.dark = dialog_should_use_dark();
    state.title = std::move(title);
    state.heading_text = std::move(heading);
    state.placement_name = std::move(placement_name);
    state.fields = &fields;
    state.validator = std::move(validator);

    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.lpfnWndProc = &command_input_dialog_proc;
    window_class.hInstance = instance;
    window_class.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    window_class.lpszClassName = kCommandInputDialogClass;
    assign_axiom_window_class_icons(window_class, instance);
    if (RegisterClassExW(&window_class) == 0 &&
        GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        show_message_dialog(owner, instance, dpi, state.dark, state.title,
                            last_error_text(), MessageDialogIcon::error);
        return false;
    }

    const SIZE window_size = dialog_window_size_for_client(
        560, 210 + static_cast<int>(fields.size()) * 42,
        kCommandInputDialogStyle, kCommandInputDialogExStyle, dpi);
    const int width = window_size.cx;
    const int height = window_size.cy;
    const POINT position = centered_window_position(owner, width, height);
    HWND dialog = CreateWindowExW(
        kCommandInputDialogExStyle, kCommandInputDialogClass,
        state.title.c_str(),
        kCommandInputDialogStyle,
        position.x, position.y, width, height, owner, nullptr, instance, &state);
    if (dialog == nullptr) {
        show_message_dialog(owner, instance, dpi, state.dark, state.title,
                            last_error_text(), MessageDialogIcon::error);
        return false;
    }
    apply_axiom_window_icons(dialog, instance);
    const int show_command =
        restore_named_window_placement(dialog, owner, state.placement_name);
    const bool owner_was_enabled = disable_dialog_owner(owner, dialog);
    ShowWindow(dialog, show_command);
    UpdateWindow(dialog);
    MSG message{};
    while (IsWindow(dialog)) {
        const BOOL status = GetMessageW(&message, nullptr, 0, 0);
        if (status <= 0) {
            if (status == 0) PostQuitMessage(static_cast<int>(message.wParam));
            break;
        }
        if (message_targets_window(dialog, message) &&
            message.message == WM_KEYDOWN && message.wParam == VK_ESCAPE) {
            save_named_window_placement(state.placement_name, dialog);
            destroy_modal_dialog(dialog);
            continue;
        }
        if (!IsDialogMessageW(dialog, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    restore_dialog_owner(owner, owner_was_enabled);
    return state.accepted;
}

bool prompt_file_manager_name(HWND owner, HINSTANCE instance,
                              std::wstring title, std::wstring heading,
                              std::wstring& name) {
    std::vector<CommandInputField> fields{{
        L"Name", name, ES_AUTOHSCROLL, std::nullopt, 0,
        L"Enter one Windows file or folder name, without path separators.", {}}};
    const bool accepted = show_command_input_dialog(
        owner, instance, std::move(title), std::move(heading), fields,
        L"Dialog.FileManagerName",
        [](const std::vector<CommandInputField>& values)
            -> std::optional<CommandInputValidationError> {
            const std::wstring error = file_manager_leaf_name_error(values[0].value);
            if (error.empty()) return std::nullopt;
            return CommandInputValidationError{0, error};
        });
    if (accepted) name = std::move(fields[0].value);
    return accepted;
}

void set_dialog_initial_path(IFileDialog* dialog, const fs::path& path) {
    if (dialog == nullptr || path.empty()) return;
    const fs::path folder = path.has_filename() ? path.parent_path() : path;
    if (!folder.empty()) {
        ComPtr<IShellItem> item;
        if (SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(), nullptr,
                                                 IID_PPV_ARGS(item.put())))) {
            dialog->SetFolder(item.get());
        }
    }
}

std::optional<fs::path> pick_single_file(HWND owner,
                                         const wchar_t* title,
                                         const COMDLG_FILTERSPEC* filters = nullptr,
                                         UINT filter_count = 0) {
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(dialog.put())))) {
        return std::nullopt;
    }
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
    if (title != nullptr) dialog->SetTitle(title);
    if (filters != nullptr && filter_count != 0) {
        dialog->SetFileTypes(filter_count, filters);
    }
    if (FAILED(dialog->Show(owner))) return std::nullopt;
    ComPtr<IShellItem> item;
    if (FAILED(dialog->GetResult(item.put()))) return std::nullopt;
    return shell_item_path(item.get());
}

std::optional<fs::path> pick_save_file(HWND owner,
                                       const wchar_t* title,
                                       const fs::path& suggested,
                                       const COMDLG_FILTERSPEC* filters,
                                       UINT filter_count,
                                       const wchar_t* default_extension) {
    ComPtr<IFileSaveDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(dialog.put())))) {
        return std::nullopt;
    }
    DWORD options = 0;
    dialog->GetOptions(&options);
    dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_OVERWRITEPROMPT);
    if (title != nullptr) dialog->SetTitle(title);
    if (filters != nullptr && filter_count != 0) {
        dialog->SetFileTypes(filter_count, filters);
    }
    if (default_extension != nullptr) dialog->SetDefaultExtension(default_extension);
    if (!suggested.empty()) {
        dialog->SetFileName(suggested.filename().c_str());
        set_dialog_initial_path(dialog.get(), suggested);
    }
    if (FAILED(dialog->Show(owner))) return std::nullopt;
    ComPtr<IShellItem> item;
    if (FAILED(dialog->GetResult(item.put()))) return std::nullopt;
    return shell_item_path(item.get());
}

std::optional<unsigned> parse_unsigned_field(std::wstring text, unsigned maximum) {
    text.erase(text.begin(), std::find_if(text.begin(), text.end(), [](wchar_t ch) {
        return !std::iswspace(ch);
    }));
    while (!text.empty() && std::iswspace(text.back())) text.pop_back();
    if (text.empty()) return std::nullopt;
    wchar_t* end = nullptr;
    errno = 0;
    const unsigned long value = std::wcstoul(text.c_str(), &end, 10);
    if (errno == ERANGE || end == text.c_str()) return std::nullopt;
    while (*end != L'\0' && std::iswspace(*end)) ++end;
    if (*end != L'\0' || value > maximum) return std::nullopt;
    return static_cast<unsigned>(value);
}

template <std::size_t Size>
std::array<std::uint8_t, Size> read_key_file(const fs::path& path) {
    std::array<std::uint8_t, Size> key{};
    std::ifstream input(path, std::ios::binary);
    if (!input || !input.read(reinterpret_cast<char*>(key.data()),
                              static_cast<std::streamsize>(key.size())) ||
        input.peek() != std::char_traits<char>::eof()) {
        throw std::runtime_error("invalid signing key file");
    }
    return key;
}

void write_key_file(const fs::path& path, const std::uint8_t* data, std::size_t size) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output || !output.write(reinterpret_cast<const char*>(data),
                                 static_cast<std::streamsize>(size))) {
        throw std::runtime_error("could not write key file");
    }
}

std::string normalized_drag_archive_path(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    while (!path.empty() && path.front() == '/') path.erase(path.begin());
    while (!path.empty() && path.back() == '/') path.pop_back();
    return path;
}

std::optional<fs::path> named_split_primary(const fs::path& path) {
    const auto digits_only = [](std::wstring_view text) {
        return !text.empty() &&
            std::all_of(text.begin(), text.end(),
                        [](wchar_t ch) { return std::iswdigit(ch) != 0; });
    };
    const std::wstring filename = path.filename().wstring();
    std::wstring folded = filename;
    std::transform(folded.begin(), folded.end(), folded.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    std::optional<fs::path> candidate;
    const std::size_t part = folded.rfind(L".part");
    if (part != std::wstring::npos && folded.ends_with(L".rar")) {
        const std::wstring_view number(
            folded.data() + part + 5, folded.size() - (part + 5) - 4);
        if (digits_only(number)) {
            const std::wstring first(number.size() - 1, L'0');
            candidate = path.parent_path() /
                (filename.substr(0, part + 5) + first + L"1.rar");
        }
    } else {
        const std::wstring extension = path.extension().wstring();
        if (extension.size() > 1 &&
            (extension[1] == L'r' || extension[1] == L'R') &&
            digits_only(std::wstring_view(extension).substr(2))) {
            candidate = path.parent_path() /
                (path.stem().wstring() + L".rar");
        } else if (extension.size() > 1 &&
                   digits_only(std::wstring_view(extension).substr(1))) {
            const std::size_t width = extension.size() - 1;
            candidate = path.parent_path() /
                (path.stem().wstring() + L"." +
                 std::wstring(width - 1, L'0') + L"1");
        }
    }
    if (!candidate) return std::nullopt;
    std::error_code exists_error;
    return fs::exists(*candidate, exists_error) ? candidate : std::nullopt;
}

struct TempCleanupResult {
    std::uint64_t bytes_removed = 0;
    std::uintmax_t entries_removed = 0;
    std::size_t artifacts_removed = 0;
    std::size_t artifacts_failed = 0;
    std::size_t artifacts_in_use = 0;
};

bool is_axiom_temp_artifact_name(std::wstring_view name) {
    static constexpr std::array<std::wstring_view, 4> prefixes{
        L"AxiomDrag-",
        L"AxiomSfx-",
        L"AxiomSystemArchive-",
        L"AxiomArchiveSelection-",
    };
    return std::any_of(
        prefixes.begin(), prefixes.end(),
        [name](std::wstring_view prefix) {
            return name.size() >= prefix.size() &&
                   name.substr(0, prefix.size()) == prefix;
        });
}

bool same_temp_path(const fs::path& left, const fs::path& right) {
    std::error_code error;
    if (fs::equivalent(left, right, error)) return true;

    error.clear();
    fs::path normalized_left = fs::absolute(left, error);
    if (error) normalized_left = left;
    error.clear();
    fs::path normalized_right = fs::absolute(right, error);
    if (error) normalized_right = right;
    normalized_left = normalized_left.lexically_normal();
    normalized_right = normalized_right.lexically_normal();
    return CompareStringOrdinal(normalized_left.c_str(), -1,
                                normalized_right.c_str(), -1, TRUE) ==
           CSTR_EQUAL;
}

bool is_protected_temp_artifact(
    const fs::path& candidate,
    const std::vector<fs::path>& protected_paths) {
    return std::any_of(
        protected_paths.begin(), protected_paths.end(),
        [&candidate](const fs::path& protected_path) {
            return same_temp_path(candidate, protected_path);
        });
}

std::uint64_t temp_artifact_size(const fs::path& path) {
    std::error_code status_error;
    if (fs::is_regular_file(path, status_error)) {
        const auto size = fs::file_size(path, status_error);
        return status_error ? 0 : static_cast<std::uint64_t>(size);
    }
    if (status_error || !fs::is_directory(path, status_error)) return 0;

    std::uint64_t total = 0;
    std::error_code iterate_error;
    for (fs::recursive_directory_iterator it(
             path, fs::directory_options::skip_permission_denied,
             iterate_error), end;
         !iterate_error && it != end; it.increment(iterate_error)) {
        std::error_code item_error;
        if (!it->is_regular_file(item_error) || item_error) continue;
        const auto size = it->file_size(item_error);
        if (!item_error) total += static_cast<std::uint64_t>(size);
    }
    return total;
}

void wipe_temp_artifact_best_effort(const fs::path& path) {
    std::error_code status_error;
    if (fs::is_regular_file(path, status_error)) {
        wipe_file_best_effort(path);
        return;
    }
    if (status_error || !fs::is_directory(path, status_error)) return;
    std::error_code iterate_error;
    for (fs::recursive_directory_iterator it(
             path, fs::directory_options::skip_permission_denied,
             iterate_error), end;
         !iterate_error && it != end; it.increment(iterate_error)) {
        std::error_code item_error;
        if (it->is_regular_file(item_error) && !item_error) {
            wipe_file_best_effort(it->path());
        }
    }
}

TempCleanupResult cleanup_axiom_temp_artifacts(
    const std::vector<fs::path>& roots,
    const std::vector<fs::path>& protected_paths,
    bool wipe_files) {
    TempCleanupResult result;
    std::vector<fs::path> visited_roots;
    for (const fs::path& root : roots) {
        if (root.empty()) continue;
        const bool duplicate = std::any_of(
            visited_roots.begin(), visited_roots.end(),
            [&root](const fs::path& existing) {
                return same_temp_path(root, existing);
            });
        if (duplicate) continue;
        visited_roots.push_back(root);

        std::error_code iterate_error;
        for (fs::directory_iterator it(
                 root, fs::directory_options::skip_permission_denied,
                 iterate_error), end;
             !iterate_error && it != end; it.increment(iterate_error)) {
            const fs::path artifact = it->path();
            if (!is_axiom_temp_artifact_name(
                    artifact.filename().wstring())) {
                continue;
            }
            if (is_protected_temp_artifact(
                    artifact, protected_paths)) {
                ++result.artifacts_in_use;
                continue;
            }

            const std::uint64_t bytes = temp_artifact_size(artifact);
            if (wipe_files) wipe_temp_artifact_best_effort(artifact);
            std::error_code remove_error;
            const std::uintmax_t removed =
                fs::remove_all(artifact, remove_error);
            if (remove_error) {
                ++result.artifacts_failed;
                continue;
            }
            if (removed != 0) {
                ++result.artifacts_removed;
                result.entries_removed += removed;
                result.bytes_removed += bytes;
            }
        }
        if (iterate_error &&
            iterate_error != std::errc::no_such_file_or_directory) {
            ++result.artifacts_failed;
        }
    }
    return result;
}

std::wstring trim_snapshot_name(std::wstring name) {
    const auto first = std::find_if_not(name.begin(), name.end(), [](wchar_t ch) {
        return std::iswspace(ch) != 0;
    });
    const auto last = std::find_if_not(name.rbegin(), name.rend(), [](wchar_t ch) {
        return std::iswspace(ch) != 0;
    }).base();
    if (first >= last) return {};
    return std::wstring(first, last);
}

std::optional<std::wstring> snapshot_name_error(std::wstring_view name) {
    if (name.empty()) return L"Enter a snapshot name.";
    if (name == L"." || name == L"..") {
        return L"Snapshot names cannot be '.' or '..'.";
    }
    if (std::any_of(name.begin(), name.end(), [](wchar_t ch) {
            return ch == L'/' || ch == L'\\' || ch < 0x20 || ch == 0x7f;
        })) {
        return L"Snapshot names cannot contain slashes or control characters.";
    }
    try {
        if (utf8(name).size() > 256) {
            return L"Snapshot names can use at most 256 UTF-8 bytes.";
        }
    } catch (...) {
        return L"The snapshot name contains invalid Unicode text.";
    }
    return std::nullopt;
}

std::wstring timestamp_snapshot_name() {
    SYSTEMTIME now{};
    GetLocalTime(&now);
    wchar_t text[32]{};
    swprintf_s(text, L"%04u-%02u-%02u %02u-%02u-%02u",
               now.wYear, now.wMonth, now.wDay,
               now.wHour, now.wMinute, now.wSecond);
    return text;
}

}  // namespace

std::string MainWindow::archive_name(std::string_view path) {
    const std::size_t separator = path.find_last_of('/');
    return std::string(separator == std::string_view::npos
                           ? path
                           : path.substr(separator + 1));
}

std::string MainWindow::join_archive_directory(std::string_view directory,
                                          std::string_view name) {
    if (directory.empty()) return std::string(name);
    return std::string(directory) + "/" + std::string(name);
}

bool MainWindow::same_filesystem_path(const fs::path& left, const fs::path& right) {
    std::error_code error;
    if (fs::equivalent(left, right, error)) return true;
    return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
}

std::wstring MainWindow::sanitize_archive_stem(std::wstring stem) {
    for (wchar_t& ch : stem) {
        if (ch < L' ' || ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' ||
            ch == L'/' || ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*') {
            ch = L'_';
        }
    }
    while (!stem.empty() && (stem.back() == L' ' || stem.back() == L'.')) {
        stem.pop_back();
    }
    while (!stem.empty() && stem.front() == L' ') {
        stem.erase(stem.begin());
    }
    if (stem.empty()) return L"Archive";

    std::wstring folded = stem;
    std::transform(folded.begin(), folded.end(), folded.begin(),
                   [](wchar_t ch) { return static_cast<wchar_t>(std::towupper(ch)); });
    static constexpr std::array<std::wstring_view, 4> reserved{
        L"CON", L"PRN", L"AUX", L"NUL",
    };
    if (std::find(reserved.begin(), reserved.end(), folded) != reserved.end() ||
        (folded.size() == 4 &&
         (folded.rfind(L"COM", 0) == 0 || folded.rfind(L"LPT", 0) == 0) &&
         folded[3] >= L'1' && folded[3] <= L'9')) {
        stem += L"_";
    }
    return stem.empty() ? L"Archive" : stem;
}

bool MainWindow::path_is_directory(const fs::path& path) {
    std::error_code error;
    return fs::is_directory(path, error);
}

std::wstring MainWindow::archive_stem_for_single_input(const fs::path& path) {
    fs::path name = path.filename();
    if (name.empty()) {
        name = path.root_name();
    }
    std::wstring stem;
    if (path_is_directory(path)) {
        stem = name.wstring();
    } else {
        stem = name.stem().wstring();
        if (stem.empty()) stem = name.wstring();
    }
    return sanitize_archive_stem(std::move(stem));
}

std::wstring MainWindow::archive_stem_for_multiple_inputs(
    const std::vector<fs::path>& paths,
    const fs::path& current_folder) {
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

std::wstring MainWindow::suggested_archive_stem_for_inputs(
    const std::vector<fs::path>& paths,
    const fs::path& current_folder) {
    if (paths.size() == 1) return archive_stem_for_single_input(paths.front());
    return archive_stem_for_multiple_inputs(paths, current_folder);
}

bool MainWindow::output_collides_with_input(const fs::path& output,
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
        const fs::path relative = normalized_output.lexically_relative(input_root);
        if (!relative.empty() && relative.native() != L"." &&
            *relative.begin() != L"..") {
            return true;
        }
    }
    return false;
}

fs::path MainWindow::avoid_archive_input_collision(fs::path output,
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

std::string MainWindow::archive_drop_directory(POINT screen_point) const {
    if (history_.current().kind != axiom::gui::BrowserLocationKind::archive) return {};
    const int row = table_.row_at_screen_point(screen_point);
    if (row >= 0 && row < static_cast<int>(browser_items_.size())) {
        const auto& item = browser_items_[static_cast<std::size_t>(row)];
        if (item.kind == axiom::gui::BrowserItemKind::directory &&
            !item.archive_path.empty()) {
            return item.archive_path;
        }
    }
    return history_.current().archive_directory;
}

std::optional<std::string> MainWindow::password_for_archive_edit(const fs::path& archive) {
    const bool cache_password =
        application_options_.cache_passwords &&
        application_options_.password_prompt_mode == 0;
    if (cache_password && !archive_password_path_.empty() &&
        same_filesystem_path(archive_password_path_, archive)) {
        return archive_password_;
    }
    // Capability discovery is deliberately never performed here: this helper
    // runs from UI commands and archive probing may parse hundreds of MiB.
    // Open archives already carry authoritative capabilities in their catalog;
    // selected unopened archives use the asynchronous selection cache.
    const auto active = active_archive_path();
    const bool encrypted = active && same_filesystem_path(*active, archive)
        ? active_archive_capabilities().encrypted
        : false;
    if (!encrypted) return std::string{};
    std::wstring password;
    if (!axiom::gui::show_archive_password_dialog(hwnd_, password)) return std::nullopt;
    std::string encoded = utf8(password);
    secure_clear(password);
    if (cache_password) {
        clear_archive_password();
        archive_password_path_ = archive;
        archive_password_ = encoded;
        return archive_password_;
    }
    return encoded;
}

void MainWindow::clear_archive_password() {
    secure_clear(archive_password_);
    secure_clear(pending_archive_password_);
    archive_password_path_.clear();
}

bool MainWindow::prepare_archive_password(const axiom::gui::BrowserLocation& location) {
    if (location.kind != axiom::gui::BrowserLocationKind::archive) {
        clear_archive_password();
        return true;
    }
    const bool cache_password =
        application_options_.cache_passwords &&
        application_options_.password_prompt_mode == 0;
    if (cache_password && !archive_password_path_.empty() &&
        same_filesystem_path(archive_password_path_, location.archive_path)) {
        return true;
    }
    // Encryption probing happens in load_browser_location() on its worker.
    // on_browser_loaded() prompts and retries only after that probe completes.
    return true;
}

fs::path MainWindow::configured_temp_base() const {
    wchar_t temporary[MAX_PATH + 1]{};
    const DWORD length = GetTempPathW(MAX_PATH, temporary);
    if (length == 0 || length > MAX_PATH) {
        throw std::runtime_error("could not locate the temporary directory");
    }
    fs::path base(temporary);
    if (application_options_.temp_folder_mode == 1) {
        if (const auto local = known_folder_path(FOLDERID_LocalAppData)) {
            base = *local / L"AxiomCompress" / L"Temp";
        }
    } else if (application_options_.temp_folder_mode == 2 &&
               !application_options_.temp_folder.empty()) {
        base = application_options_.temp_folder;
    }
    return base;
}

void MainWindow::cleanup_old_temp_directories() {
    fs::path base;
    try {
        base = configured_temp_base();
    } catch (...) {
        return;
    }
    const int days = std::clamp(application_options_.temp_cleanup_days, 0, 365);
    const auto now = fs::file_time_type::clock::now();
    const auto max_age = std::chrono::hours(24 * days);
    std::error_code iterate_error;
    for (fs::directory_iterator it(base, fs::directory_options::skip_permission_denied,
                                   iterate_error), end;
         !iterate_error && it != end; it.increment(iterate_error)) {
        const auto name = it->path().filename().wstring();
        if (!is_axiom_temp_artifact_name(name)) continue;
        std::error_code time_error;
        const auto modified = fs::last_write_time(it->path(), time_error);
        if (time_error) continue;
        if (days == 0 || now - modified >= max_age) {
            if (application_options_.wipe_encrypted_temp_files) {
                wipe_temp_artifact_best_effort(it->path());
            }
            std::error_code remove_error;
            fs::remove_all(it->path(), remove_error);
        }
    }
}

void MainWindow::on_clear_temp_files() {
    if (busy_) return;
    if (show_app_message(
            L"Delete temporary files and staging folders created by Axiom?\n\n"
            L"Temporary items still in use by this Axiom session will be "
            L"left intact.",
            axiom::gui::MessageDialogIcon::question,
            L"Delete temporary files",
            axiom::gui::MessageDialogButtons::yes_no,
            IDNO) != IDYES) {
        return;
    }

    std::vector<fs::path> roots;
    std::error_code system_temp_error;
    const fs::path system_temp =
        fs::temp_directory_path(system_temp_error);
    if (!system_temp_error) roots.push_back(system_temp);
    if (const auto local = known_folder_path(FOLDERID_LocalAppData)) {
        roots.push_back(*local / L"AxiomCompress" / L"Temp");
    }
    try {
        roots.push_back(configured_temp_base());
    } catch (...) {
        // The standard roots can still be cleaned when a custom path became
        // unavailable after it was configured.
    }

    std::vector<fs::path> protected_paths;
    protected_paths.reserve(temp_directories_.size());
    for (const auto& temp : temp_directories_) {
        protected_paths.push_back(temp.path);
    }
    const bool wipe_files =
        application_options_.wipe_encrypted_temp_files;

    set_busy(true);
    begin_background_ui_task(
        L"Deleting Axiom temporary files...",
        [this, roots = std::move(roots),
         protected_paths = std::move(protected_paths),
         wipe_files]() mutable {
            const TempCleanupResult result =
                cleanup_axiom_temp_artifacts(
                    roots, protected_paths, wipe_files);
            return [this, result] {
                set_busy(false);
                std::wstring message;
                if (result.artifacts_removed == 0 &&
                    result.artifacts_failed == 0) {
                    message = L"No removable Axiom temporary files were found.";
                } else {
                    message =
                        std::to_wstring(result.artifacts_removed) +
                        (result.artifacts_removed == 1
                             ? L" temporary artifact removed"
                             : L" temporary artifacts removed") +
                        L" (" + format_size(result.bytes_removed) + L").";
                    if (result.entries_removed > result.artifacts_removed) {
                        message += L"\n" +
                            std::to_wstring(result.entries_removed) +
                            L" files and folders were deleted.";
                    }
                }
                if (result.artifacts_in_use != 0) {
                    message += L"\n\n" +
                        std::to_wstring(result.artifacts_in_use) +
                        (result.artifacts_in_use == 1
                             ? L" active temporary item was left intact."
                             : L" active temporary items were left intact.");
                }
                if (result.artifacts_failed != 0) {
                    message += L"\n\n" +
                        std::to_wstring(result.artifacts_failed) +
                        (result.artifacts_failed == 1
                             ? L" item could not be removed."
                             : L" items could not be removed.");
                }
                set_status(
                    result.artifacts_failed == 0
                        ? L"Temporary-file cleanup completed."
                        : L"Temporary-file cleanup completed with warnings.");
                show_app_message(
                    message,
                    result.artifacts_failed == 0
                        ? axiom::gui::MessageDialogIcon::information
                        : axiom::gui::MessageDialogIcon::warning,
                    L"Delete temporary files");
            };
        });
}

fs::path MainWindow::create_drag_staging_directory(bool sensitive) {
    fs::path base = configured_temp_base();
    std::error_code create_base_error;
    fs::create_directories(base, create_base_error);
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        const fs::path candidate = base /
            (L"AxiomDrag-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
             std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(attempt));
        std::error_code error;
        if (fs::create_directory(candidate, error)) {
            temp_directories_.push_back({candidate, sensitive});
            return candidate;
        }
    }
    throw std::runtime_error("could not create a temporary drag directory");
}

DWORD MainWindow::query_file_drop(IDataObject* object, POINT, DWORD, DWORD allowed) const {
    if (busy_ || history_.current().kind != axiom::gui::BrowserLocationKind::archive) {
        return DROPEFFECT_NONE;
    }
    const auto capabilities = active_archive_capabilities();
    if (capabilities.locked || capabilities.directory_encrypted) {
        return DROPEFFECT_NONE;
    }

    if (axiom::gui::data_object_has_archive_entries(object)) {
        axiom::gui::ArchiveDragPayload payload;
        if (!axiom::gui::read_archive_entries(object, payload)) return DROPEFFECT_NONE;
        if (same_filesystem_path(payload.archive_path,
                                 history_.current().archive_path)) {
            if (!capabilities.move_entries) return DROPEFFECT_NONE;
            return (allowed & DROPEFFECT_MOVE) != 0
                ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
        }
    }
    return capabilities.update && axiom::gui::data_object_has_file_drop(object)
        ? DROPEFFECT_COPY
        : DROPEFFECT_NONE;
}

DWORD MainWindow::perform_file_drop(IDataObject* object, POINT point, DWORD, DWORD allowed) {
    if (busy_ || history_.current().kind != axiom::gui::BrowserLocationKind::archive) {
        return DROPEFFECT_NONE;
    }
    const fs::path archive = history_.current().archive_path;
    const auto capabilities = active_archive_capabilities();
    if (capabilities.locked || capabilities.directory_encrypted) {
        show_app_message(
            capabilities.locked
                ? L"This archive is locked and cannot be changed."
                : L"Editing archives with encrypted file names is not supported yet.",
                         axiom::gui::MessageDialogIcon::warning,
                         L"Drop into archive");
        return DROPEFFECT_NONE;
    }
    const std::string destination_directory = archive_drop_directory(point);

    axiom::gui::ArchiveDragPayload payload;
    const bool archive_drag = axiom::gui::data_object_has_archive_entries(object);
    if (archive_drag && !axiom::gui::read_archive_entries(object, payload)) {
        return DROPEFFECT_NONE;
    }
    if (archive_drag && same_filesystem_path(payload.archive_path, archive)) {
        if (!capabilities.move_entries) {
            show_app_message(L"This archive format does not support moving entries.",
                             axiom::gui::MessageDialogIcon::information,
                             L"Move in archive");
            return DROPEFFECT_NONE;
        }
        std::vector<axiom::ArchiveMove> moves;
        moves.reserve(payload.entry_paths.size());
        for (const auto& source : payload.entry_paths) {
            const std::string destination =
                join_archive_directory(destination_directory, archive_name(source));
            if (destination != source) moves.push_back({source, destination});
        }
        if (moves.empty()) return DROPEFFECT_NONE;
        auto password = password_for_archive_edit(archive);
        if (!password) return DROPEFFECT_NONE;
        auto options = compression_options();
        options.password = std::move(*password);
        operation_archive_output_ = archive;
        start_operation(
            L"Moving archive entries...", L"Archive entries moved.",
            [archive, moves = std::move(moves), options](
                std::shared_ptr<axiom::OperationControl> operation) mutable {
                auto run_options = options;
                run_options.operation = std::move(operation);
                const auto* provider = axiom::archive_provider_for_path(archive);
                if (provider == nullptr) {
                    throw std::runtime_error("unsupported archive format");
                }
                provider->move_entries(archive, moves, run_options);
            });
        return (allowed & DROPEFFECT_MOVE) != 0 ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
    }
    if (!capabilities.update) {
        show_app_message(L"This archive format does not support adding entries.",
                         axiom::gui::MessageDialogIcon::information,
                         L"Drop into archive");
        return DROPEFFECT_NONE;
    }

    auto paths = axiom::gui::read_file_drop(object);
    if (paths.empty()) return DROPEFFECT_NONE;
    const std::wstring prompt =
        L"Add " + quote_count(paths.size(), L"item", L"items") +
        L" to this archive folder?\n\nFiles with matching names will be replaced.";
    if (show_app_message(prompt, axiom::gui::MessageDialogIcon::question,
                         L"Add to archive", axiom::gui::MessageDialogButtons::yes_no,
                         IDYES) != IDYES) {
        return DROPEFFECT_NONE;
    }
    auto password = password_for_archive_edit(archive);
    if (!password) return DROPEFFECT_NONE;
    std::vector<axiom::ArchiveInput> inputs;
    inputs.reserve(paths.size());
    for (const auto& path : paths) {
        inputs.push_back({path,
            join_archive_directory(destination_directory, utf8(path.filename().wstring()))});
    }
    auto options = compression_options();
    options.password = std::move(*password);
    operation_archive_output_ = archive;
    start_operation(
        L"Adding dropped items...", L"Dropped items were added to the archive.",
        [archive, inputs = std::move(inputs), options](
            std::shared_ptr<axiom::OperationControl> operation) mutable {
            auto run_options = options;
            run_options.operation = std::move(operation);
            const auto* provider = axiom::archive_provider_for_path(archive);
            if (provider == nullptr) {
                throw std::runtime_error("unsupported archive format");
            }
            provider->add_mapped(inputs, archive, run_options);
        });
    return DROPEFFECT_COPY;
}

StagedArchiveEntries MainWindow::extract_archive_entries_to_staging(
    const fs::path& archive, const std::vector<std::string>& entries,
    const std::string& password, bool for_drag, bool sensitive,
    bool for_clipboard, const fs::path& into) {
    const auto active = active_archive_path();
    const auto* provider = active && same_filesystem_path(*active, archive)
        ? active_archive_provider() : nullptr;
    if (provider == nullptr) throw std::runtime_error("unsupported archive format");
    const fs::path staging = into.empty() ? create_drag_staging_directory(sensitive) : into;
    const HANDLE completed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (completed == nullptr) throw std::runtime_error("could not start temporary extraction");
    auto control = std::make_shared<axiom::OperationControl>();
    std::exception_ptr failure;

    set_busy(true);
    set_status(for_clipboard ? L"Preparing archive entries for the clipboard..."
               : for_drag ? L"Preparing archive entries for drag and drop..."
                          : L"Preparing archive file for viewing...");
    if (!operation_window_.create(
            hwnd_, instance_,
            for_clipboard ? L"Copying archive entries..."
              : for_drag ? L"Preparing dragged archive entries..."
                         : L"Opening archive file...",
            staging,
            make_operation_window_theme(theme_),
            [control](bool paused) { control->set_paused(paused); },
            [control] { control->request_cancel(); })) {
        CloseHandle(completed);
        set_busy(false);
        throw std::runtime_error("could not create temporary extraction progress window");
    }
    operation_window_.set_progress_source(control);

    const std::size_t io_buffer_size = configured_io_buffer_size(application_options_);
    std::jthread worker([&, control, io_buffer_size] {
        try {
            if (!provider->capabilities(archive, password).selective_extract) {
                throw std::runtime_error(
                    "this archive format does not support selective extraction");
            }
            axiom::ExtractOptions options;
            options.overwrite = axiom::ExtractOptions::Overwrite::overwrite;
            options.password = password;
            options.io_buffer_size = io_buffer_size;
            // Files opened or dragged out of a downloaded archive are the
            // ones SmartScreen and Protected View most need to see marked.
            options.mark_of_the_web = configured_mark_of_the_web(application_options_);
            options.operation = control;
            provider->extract_selected(archive, entries, staging, options);
        } catch (...) {
            failure = std::current_exception();
        }
        SetEvent(completed);
    });

    bool quit_seen = false;
    while (WaitForSingleObject(completed, 0) != WAIT_OBJECT_0) {
        const DWORD wait = MsgWaitForMultipleObjects(1, &completed, FALSE, INFINITE,
                                                     QS_ALLINPUT);
        if (wait == WAIT_OBJECT_0) break;
        MSG message{};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            if (message.message == WM_QUIT) {
                quit_seen = true;
                control->request_cancel();
                continue;
            }
            if (message.message == WM_CLOSE && message.hwnd == hwnd_) {
                quit_seen = true;
                control->request_cancel();
                continue;
            }
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    worker.join();
    CloseHandle(completed);
    operation_window_.close();
    set_busy(false);
    operation_paused_ = false;
    if (quit_seen) PostQuitMessage(0);
    if (failure) std::rethrow_exception(failure);

    StagedArchiveEntries staged;
    staged.directory = staging;
    staged.paths.reserve(entries.size());
    for (const auto& entry : entries) {
        staged.paths.push_back(staging / fs::path(widen(entry)));
    }
    set_status(for_clipboard ? L"Archive entries are ready to paste."
               : for_drag ? L"Drag and drop ready."
                          : L"Archive file is ready to open.");
    return staged;
}

void MainWindow::on_copy_items() {
    if (busy_) return;
    auto paths = selected_filesystem_paths();
    if (!paths.empty()) {
        FileDragSource source;
        source.files = [paths = std::move(paths)] { return paths; };
        source.preferred_effect = DROPEFFECT_COPY;
        if (FAILED(set_file_clipboard(std::move(source)))) {
            show_app_message(L"Windows could not place the selected items on the clipboard.",
                             MessageDialogIcon::error, L"Copy failed");
            return;
        }
        set_status(L"Selection copied. Choose a destination and paste it.");
        return;
    }

    if (history_.current().kind != BrowserLocationKind::archive) return;
    const auto entries = selected_archive_paths();
    if (entries.empty()) return;
    const fs::path archive = history_.current().archive_path;
    auto password = password_for_archive_edit(archive);
    if (!password) return;
    try {
        StagedArchiveEntries staged = extract_archive_entries_to_staging(
            archive, entries, *password, false, !password->empty(), true);
        secure_clear(*password);
        FileDragSource source;
        source.files = [paths = std::move(staged.paths)] { return paths; };
        source.preferred_effect = DROPEFFECT_COPY;
        if (FAILED(set_file_clipboard(std::move(source)))) {
            throw std::runtime_error("Windows rejected the prepared clipboard data");
        }
        set_status(L"Archive selection copied. It can now be pasted as files.");
    } catch (const std::exception& error) {
        secure_clear(*password);
        show_app_message(L"Axiom could not copy the selected archive entries.\n\n" +
                             widen(error.what()),
                         MessageDialogIcon::error, L"Copy failed");
    }
}

void MainWindow::on_paste_items() {
    if (busy_) return;
    ComPtr<IDataObject> clipboard;
    if (FAILED(OleGetClipboard(clipboard.put())) ||
        !data_object_has_file_drop(clipboard.get())) {
        show_app_message(L"The clipboard does not contain files or folders that Axiom can paste.",
                         MessageDialogIcon::information, L"Paste");
        return;
    }

    if (history_.current().kind == BrowserLocationKind::archive) {
        perform_file_drop(clipboard.get(), POINT{-1, -1}, 0, DROPEFFECT_COPY);
        return;
    }
    if (history_.current().kind != BrowserLocationKind::filesystem) return;
    const auto paths = read_file_drop(clipboard.get());
    if (paths.empty()) return;

    ComPtr<IFileOperation> operation;
    HRESULT result = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(operation.put()));
    ComPtr<IShellItem> destination;
    if (SUCCEEDED(result)) {
        result = SHCreateItemFromParsingName(
            history_.current().filesystem_path.c_str(), nullptr,
            IID_PPV_ARGS(destination.put()));
    }
    if (SUCCEEDED(result)) result = operation->SetOwnerWindow(hwnd_);
    if (SUCCEEDED(result)) {
        result = operation->SetOperationFlags(
            FOF_NOCONFIRMMKDIR | FOFX_EARLYFAILURE | FOFX_SHOWELEVATIONPROMPT);
    }
    for (const fs::path& path : paths) {
        if (FAILED(result)) break;
        ComPtr<IShellItem> item;
        result = SHCreateItemFromParsingName(path.c_str(), nullptr,
                                             IID_PPV_ARGS(item.put()));
        if (SUCCEEDED(result)) {
            result = operation->CopyItem(item.get(), destination.get(), nullptr, nullptr);
        }
    }
    if (SUCCEEDED(result)) result = operation->PerformOperations();
    BOOL aborted = FALSE;
    if (operation) operation->GetAnyOperationsAborted(&aborted);
    if (FAILED(result)) {
        show_app_message(L"Windows could not paste the clipboard items into this folder.",
                         MessageDialogIcon::error, L"Paste failed");
    } else if (!aborted) {
        set_status(quote_count(paths.size(), L"item pasted.", L"items pasted."));
    }
    on_navigate_refresh();
}

void MainWindow::on_rename_item() {
    if (busy_) return;
    const std::vector<int> selected = selected_browser_indices();
    if (selected.size() != 1 || selected.front() < 0 ||
        selected.front() >= static_cast<int>(browser_items_.size())) {
        show_app_message(L"Select exactly one file or folder to rename.",
                         MessageDialogIcon::information, L"Rename");
        return;
    }
    const BrowserItem item = browser_items_[static_cast<std::size_t>(selected.front())];
    if (item.is_parent() || item.kind == BrowserItemKind::drive) {
        show_app_message(L"This item cannot be renamed here.",
                         MessageDialogIcon::information, L"Rename");
        return;
    }
    std::wstring name = item.name;
    if (!prompt_file_manager_name(
            hwnd_, instance_, L"Rename",
            L"Enter the new name. Only this item changes; its contents and metadata are preserved.",
            name) || name == item.name) {
        return;
    }

    if (history_.current().kind == BrowserLocationKind::filesystem) {
        ComPtr<IFileOperation> operation;
        HRESULT result = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER,
                                          IID_PPV_ARGS(operation.put()));
        ComPtr<IShellItem> source;
        if (SUCCEEDED(result)) {
            result = SHCreateItemFromParsingName(item.filesystem_path.c_str(), nullptr,
                                                 IID_PPV_ARGS(source.put()));
        }
        if (SUCCEEDED(result)) result = operation->SetOwnerWindow(hwnd_);
        if (SUCCEEDED(result)) {
            result = operation->SetOperationFlags(
                FOF_NOCONFIRMMKDIR | FOFX_EARLYFAILURE | FOFX_SHOWELEVATIONPROMPT);
        }
        if (SUCCEEDED(result)) result = operation->RenameItem(source.get(), name.c_str(), nullptr);
        if (SUCCEEDED(result)) result = operation->PerformOperations();
        BOOL aborted = FALSE;
        if (operation) operation->GetAnyOperationsAborted(&aborted);
        if (FAILED(result)) {
            show_app_message(L"Windows could not rename the selected item.",
                             MessageDialogIcon::error, L"Rename failed");
        } else if (!aborted) {
            set_status(L"Renamed to " + name + L".");
        }
        on_navigate_refresh();
        return;
    }

    if (history_.current().kind != BrowserLocationKind::archive ||
        item.archive_path.empty() || !active_archive_is_editable()) {
        return;
    }
    const ArchiveCapabilities capabilities = active_archive_capabilities();
    if (!capabilities.move_entries) {
        show_app_message(L"This archive format does not support renaming entries.",
                         MessageDialogIcon::information, L"Rename");
        return;
    }
    const fs::path archive = history_.current().archive_path;
    auto password = password_for_archive_edit(archive);
    if (!password) return;
    const std::size_t slash = item.archive_path.find_last_of('/');
    const std::string parent = slash == std::string::npos
        ? std::string{} : item.archive_path.substr(0, slash);
    const std::string destination = join_archive_directory(parent, utf8(name));
    auto options = compression_options();
    options.password = std::move(*password);
    operation_archive_output_ = archive;
    start_operation(
        L"Renaming archive entry...", L"Archive entry renamed to " + name + L".",
        [archive, move = axiom::ArchiveMove{item.archive_path, destination}, options](
            std::shared_ptr<OperationControl> operation) mutable {
            auto run_options = options;
            run_options.operation = std::move(operation);
            const auto* provider = axiom::archive_provider_for_path(archive);
            if (provider == nullptr) throw std::runtime_error("unsupported archive format");
            provider->move_entries(archive, {move}, run_options);
        });
}

void MainWindow::on_new_folder() {
    if (busy_) return;
    std::wstring name = L"New folder";
    if (!prompt_file_manager_name(
            hwnd_, instance_, L"New folder",
            L"Create a folder in the current location.", name)) {
        return;
    }
    if (history_.current().kind == BrowserLocationKind::filesystem) {
        ComPtr<IFileOperation> operation;
        HRESULT result = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER,
                                          IID_PPV_ARGS(operation.put()));
        ComPtr<IShellItem> destination;
        if (SUCCEEDED(result)) {
            result = SHCreateItemFromParsingName(
                history_.current().filesystem_path.c_str(), nullptr,
                IID_PPV_ARGS(destination.put()));
        }
        if (SUCCEEDED(result)) result = operation->SetOwnerWindow(hwnd_);
        if (SUCCEEDED(result)) {
            result = operation->SetOperationFlags(
                FOF_NOCONFIRMMKDIR | FOFX_EARLYFAILURE | FOFX_SHOWELEVATIONPROMPT);
        }
        if (SUCCEEDED(result)) {
            result = operation->NewItem(destination.get(), FILE_ATTRIBUTE_DIRECTORY,
                                        name.c_str(), nullptr, nullptr);
        }
        if (SUCCEEDED(result)) result = operation->PerformOperations();
        BOOL aborted = FALSE;
        if (operation) operation->GetAnyOperationsAborted(&aborted);
        if (FAILED(result)) {
            show_app_message(L"Windows could not create the folder.",
                             MessageDialogIcon::error, L"New folder failed");
        } else if (!aborted) {
            set_status(L"Created folder " + name + L".");
        }
        on_navigate_refresh();
        return;
    }

    if (history_.current().kind != BrowserLocationKind::archive ||
        !active_archive_is_editable()) {
        return;
    }
    if (!active_archive_capabilities().update) {
        show_app_message(L"This archive format does not support creating folders.",
                         MessageDialogIcon::information, L"New folder");
        return;
    }
    const fs::path archive = history_.current().archive_path;
    auto password = password_for_archive_edit(archive);
    if (!password) return;
    fs::path source;
    try {
        const fs::path staging = create_drag_staging_directory(false);
        source = staging / name;
        if (!fs::create_directory(source)) {
            throw std::runtime_error("could not create the temporary folder");
        }
    } catch (const std::exception& error) {
        show_app_message(L"Axiom could not prepare the new archive folder.\n\n" +
                             widen(error.what()),
                         MessageDialogIcon::error, L"New folder failed");
        return;
    }
    const std::string destination = join_archive_directory(
        history_.current().archive_directory, utf8(name));
    auto options = compression_options();
    options.password = std::move(*password);
    operation_archive_output_ = archive;
    start_operation(
        L"Creating archive folder...", L"Archive folder created: " + name + L".",
        [archive, input = axiom::ArchiveInput{source, destination}, options](
            std::shared_ptr<OperationControl> operation) mutable {
            auto run_options = options;
            run_options.operation = std::move(operation);
            const auto* provider = axiom::archive_provider_for_path(archive);
            if (provider == nullptr) throw std::runtime_error("unsupported archive format");
            provider->add_mapped({input}, archive, run_options);
        });
}

void MainWindow::on_table_begin_drag() {
    if (busy_) return;
    auto filesystem_paths = selected_filesystem_paths();
    if (!filesystem_paths.empty()) {
        axiom::gui::FileDragSource source;
        source.files = [paths = std::move(filesystem_paths)] { return paths; };
        source.preferred_effect = DROPEFFECT_COPY;
        DWORD effect = DROPEFFECT_NONE;
        axiom::gui::do_file_drag(std::move(source),
                                 DROPEFFECT_COPY | DROPEFFECT_MOVE, effect);
        return;
    }

    if (history_.current().kind != axiom::gui::BrowserLocationKind::archive) return;
    auto entries = selected_archive_paths();
    if (entries.empty()) return;
    const fs::path archive = history_.current().archive_path;

    // The selected items alone: the target copies a folder with everything in
    // it, so naming what is inside as well would copy all of it again, flat,
    // into the drop folder.
    std::vector<std::string> top_level;
    std::unordered_set<std::string> listed;
    for (const int index : selected_browser_indices()) {
        const auto& item = browser_items_[static_cast<std::size_t>(index)];
        if (item.is_parent() || item.archive_path.empty()) continue;
        std::string path = normalized_drag_archive_path(item.archive_path);
        if (!path.empty() && listed.insert(path).second) top_level.push_back(std::move(path));
    }
    if (top_level.empty()) return;

    auto password = password_for_archive_edit(archive);
    if (!password) return;

    // The target is handed ordinary files in a folder of their own, extracted
    // when the mouse is released, and copies them with its own copy engine and
    // progress, as it does for files dragged from 7-Zip or WinRAR. Streaming
    // each file to it instead took minutes for what a file copy does in seconds.
    auto session = std::make_shared<DragOutSession>();
    session->status = std::make_shared<axiom::gui::DragTransferStatus>();
    try {
        session->staging = create_drag_staging_directory(!password->empty());
    } catch (const std::exception& error) {
        secure_clear(*password);
        show_app_message(widen(error.what()), axiom::gui::MessageDialogIcon::error,
                         L"Drag from archive");
        return;
    }
    // Extraction keeps each entry's path from the archive root.
    std::vector<fs::path> paths;
    paths.reserve(top_level.size());
    for (const auto& path : top_level) {
        paths.push_back(session->staging / fs::path(widen(path)));
    }
    axiom::gui::FileDragSource source;
    source.files = [paths = std::move(paths)] { return paths; };
    source.archive_payload = {archive, entries};
    source.preferred_effect = DROPEFFECT_COPY;
    source.transfer_status = session->status;
    source.error_message = &session->error;
    source.prepare_drop = [this, archive, entries, session,
                           password = std::move(*password)]() mutable {
        try {
            extract_archive_entries_to_staging(archive, entries, password, true, !password.empty(),
                                               false, session->staging);
            secure_clear(password);
            return true;
        } catch (const axiom::OperationCancelled&) {
            secure_clear(password);
            set_status(L"Drag and drop cancelled.");
            return false;
        } catch (const std::exception& error) {
            secure_clear(password);
            session->error = L"Axiom could not extract the dragged entries.\n\n" +
                             widen(error.what());
            return false;
        }
    };
    drag_sessions_.push_back(session);
    DWORD effect = DROPEFFECT_NONE;
    axiom::gui::do_file_drag(std::move(source),
                             DROPEFFECT_COPY | DROPEFFECT_MOVE, effect);
    session->drag_returned = true;
    // Ends at once when the target copied inside the drop; otherwise the timer
    // waits for the target to report the end of its own copy.
    poll_drag_transfers();
    if (!drag_sessions_.empty()) SetTimer(hwnd_, kDragTransferTimer, 250, nullptr);
}

bool MainWindow::drag_transfer_running() const {
    return std::any_of(drag_sessions_.begin(), drag_sessions_.end(), [](const auto& session) {
        return session->status->async_started.load() && !session->status->async_ended.load();
    });
}

void MainWindow::poll_drag_transfers() {
    // A message box shown from here runs its own loop, and the timer with it.
    if (polling_drag_transfers_) return;
    polling_drag_transfers_ = true;
    std::vector<std::wstring> errors;
    for (auto it = drag_sessions_.begin(); it != drag_sessions_.end();) {
        DragOutSession& session = **it;
        const auto& status = *session.status;
        if (session.drag_returned && !session.error.empty() && !session.error_shown) {
            session.error_shown = true;
            errors.push_back(session.error);
        }
        // The target holds the data for as long as it copies; letting go of it
        // ends the copy too, whether or not it said so first.
        const bool copying = status.async_started.load(std::memory_order_acquire) &&
                             !status.async_ended.load(std::memory_order_acquire) &&
                             !status.released.load(std::memory_order_acquire);
        if (!session.drag_returned || copying) {
            if (copying && !session.copy_reported) {
                session.copy_reported = true;
                set_status(L"Windows is copying the dropped files and shows its own progress.");
            }
            ++it;
            continue;
        }
        std::wstring outcome;
        if (status.async_ended.load(std::memory_order_acquire)) {
            outcome = SUCCEEDED(status.async_result.load())
                ? L"Drag and drop transfer completed."
                : L"Windows reported a problem copying the dropped files.";
        }
        if (!session.staging.empty()) {
            const fs::path staging = session.staging;
            const bool wipe = application_options_.wipe_encrypted_temp_files &&
                std::any_of(temp_directories_.begin(), temp_directories_.end(),
                            [&](const TempDirectoryRecord& record) {
                                return record.sensitive && record.path == staging;
                            });
            if (outcome.empty()) outcome = get_text(status_);
            begin_background_ui_task(
                L"Removing the temporary copy of the dragged files...",
                [this, staging, wipe, outcome] {
                    remove_temp_directory(staging, wipe);
                    return std::function<void()>([this, staging, outcome] {
                        std::erase_if(temp_directories_, [&](const TempDirectoryRecord& record) {
                            return record.path == staging;
                        });
                        set_status(outcome);
                    });
                });
        }
        it = drag_sessions_.erase(it);
    }
    if (drag_sessions_.empty()) KillTimer(hwnd_, kDragTransferTimer);
    polling_drag_transfers_ = false;
    for (const auto& error : errors) {
        show_app_message(error, axiom::gui::MessageDialogIcon::error, L"Drag from archive");
    }
}

void MainWindow::remove_temp_directories_at_exit() {
    if (temp_directories_.empty()) return;
    std::vector<TempDirectoryRecord> directories;
    directories.swap(temp_directories_);
    const bool wipe = application_options_.wipe_encrypted_temp_files;
    auto control = std::make_shared<axiom::OperationControl>();
    std::atomic_bool done{false};
    std::thread worker([&] {
        try {
            remove_temp_directories(directories, wipe, *control);
        } catch (...) {
        }
        done.store(true, std::memory_order_release);
    });
    // Usually a moment; a progress window appears only if it is more.
    set_status(L"Removing temporary files...");
    const auto started = std::chrono::steady_clock::now();
    bool window = false;
    while (!done.load(std::memory_order_acquire)) {
        MSG message{};
        while (PeekMessageW(&message, hwnd_, WM_PAINT, WM_PAINT, PM_REMOVE)) {
            DispatchMessageW(&message);
        }
        if (!window && std::chrono::steady_clock::now() - started > std::chrono::milliseconds(400)) {
            window = drag_transfer_window_.start(hwnd_, instance_, L"Removing temporary files...", {},
                                                 make_operation_window_theme(theme_), {}, {},
                                                 false, control);
        }
        Sleep(30);
    }
    worker.join();
    if (window) drag_transfer_window_.stop();
}

std::optional<fs::path> MainWindow::active_archive_path() const {
    if (history_.current().kind == axiom::gui::BrowserLocationKind::archive) {
        return history_.current().archive_path;
    }
    for (int index : selected_browser_indices()) {
        const auto& item = browser_items_[index];
        if (item.kind == axiom::gui::BrowserItemKind::archive) return item.filesystem_path;
    }
    return std::nullopt;
}

axiom::gui::ArchiveCapabilities MainWindow::active_archive_capabilities() const {
    const auto archive = active_archive_path();
    if (archive && archive_catalog_ &&
        same_filesystem_path(archive_catalog_->path(), *archive)) {
        return archive_catalog_->capabilities();
    }
    if (archive) {
        if (!selected_archive_capability_cache_path_.empty() &&
            same_filesystem_path(selected_archive_capability_cache_path_, *archive)) {
            return selected_archive_capability_cache_;
        }
        queue_selected_archive_capability_probe(*archive);

        // Selection, hover, shortcut translation, and toolbar painting all
        // query this method. Provider resolution itself sniffs file content,
        // so even that must stay in the worker above.
        axiom::gui::ArchiveCapabilities fallback;
        fallback.list = true;
        fallback.extract = true;
        fallback.test = true;
        fallback.selective_extract = true;
        fallback.packed_sizes = true;
        fallback.metadata = true;
        std::wstring extension = archive->extension().wstring();
        std::transform(extension.begin(), extension.end(), extension.begin(), towlower);
        if (extension == L".axar") {
                fallback.create = true;
                fallback.update = true;
                fallback.delete_entries = true;
                fallback.move_entries = true;
                fallback.encryption = true;
                fallback.recovery_records = true;
                fallback.can_create_volumes = true;
                fallback.comments = true;
                fallback.lock = true;
                fallback.authenticity = true;
                fallback.sfx = true;
        } else if (extension == L".zip") {
                fallback.create = true;
                fallback.update = true;
                fallback.delete_entries = true;
                fallback.move_entries = true;
                fallback.encryption = true;
                fallback.can_create_volumes = true;
                fallback.sfx = true;
        }
        return fallback;
    }
    return {};
}

bool MainWindow::active_archive_catalog_ready() const {
    const auto archive = active_archive_path();
    return archive && archive_catalog_ &&
        same_filesystem_path(archive_catalog_->path(), *archive);
}

void MainWindow::queue_selected_archive_capability_probe(const fs::path& archive) const {
    if (selected_archive_capability_probe_running_ || archive.empty() || hwnd_ == nullptr) {
        return;
    }
    selected_archive_capability_probe_running_ = true;
    selected_archive_capability_probe_path_ = archive;
    std::string password;
    if (application_options_.cache_passwords &&
        application_options_.password_prompt_mode == 0 &&
        !archive_password_path_.empty() &&
        same_filesystem_path(archive_password_path_, archive)) {
        password = archive_password_;
    }
    const HWND target = hwnd_;
    selected_archive_capability_thread_ = std::jthread(
        [target, archive, password = std::move(password)](std::stop_token stop) mutable {
            auto result = std::make_unique<SelectedArchiveCapabilitiesResult>();
            result->archive = archive;
            if (!stop.stop_requested()) {
                try {
                    if (const auto* provider = axiom::archive_provider_for_path(archive)) {
                        result->provider = provider;
                        // The catalog's own directory read already yields the
                        // capabilities; probing first read the directory twice.
                        try {
                            result->catalog = axiom::gui::ArchiveCatalog::load(archive, password);
                            result->capabilities = result->catalog->capabilities();
                        } catch (...) {
                            // Encrypted or damaged archives can still have a known
                            // provider and say what they are (encrypted, say). Keep
                            // that result; edit commands require a loaded catalog.
                            if (!stop.stop_requested()) {
                                result->capabilities = provider->capabilities(archive, password);
                            }
                        }
                    }
                } catch (...) {
                    // capabilities() must not throw; keep whatever was found.
                }
            }
            secure_clear(password);
            if (stop.stop_requested()) return;
            auto* payload = result.release();
            if (!PostMessageW(target, kSelectedArchiveCapabilitiesMessage, 0,
                              reinterpret_cast<LPARAM>(payload))) {
                delete payload;
            }
        });
}

void MainWindow::on_selected_archive_capabilities(LPARAM lparam) {
    std::unique_ptr<SelectedArchiveCapabilitiesResult> result(
        reinterpret_cast<SelectedArchiveCapabilitiesResult*>(lparam));
    if (selected_archive_capability_thread_.joinable()) {
        selected_archive_capability_thread_.join();
    }
    selected_archive_capability_probe_running_ = false;
    selected_archive_capability_probe_path_.clear();
    if (!result) return;

    const auto selected = active_archive_path();
    if (selected && same_filesystem_path(*selected, result->archive)) {
        selected_archive_capability_cache_path_ = result->archive;
        selected_archive_provider_cache_ = result->provider;
        selected_archive_capability_cache_ = result->capabilities;
        if (result->catalog) archive_catalog_ = std::move(result->catalog);
        update_toolbar_button_states();
        if (pending_archive_command_ &&
            same_filesystem_path(pending_archive_command_->archive, result->archive)) {
            const UINT command = pending_archive_command_->command;
            pending_archive_command_.reset();
            if (result->provider != nullptr) {
                PostMessageW(hwnd_, WM_COMMAND, MAKEWPARAM(command, 0), 0);
            } else {
                show_app_message(L"This file is not a supported archive.",
                                 axiom::gui::MessageDialogIcon::warning,
                                 L"Open archive");
            }
        } else if (pending_archive_command_) {
            pending_archive_command_.reset();
        }
        return;
    }
    if (pending_archive_command_ &&
        same_filesystem_path(pending_archive_command_->archive, result->archive)) {
        // The selection moved while this probe was running. Never replay the
        // requested command against the next archive selected by the user.
        pending_archive_command_.reset();
    }
    if (selected) queue_selected_archive_capability_probe(*selected);
}

void MainWindow::begin_background_ui_task(
    std::wstring status,
    std::function<std::function<void()>()> work) {
    set_status(std::move(status));
    const std::uint64_t id = next_background_ui_task_id_++;
    const HWND target = hwnd_;
    MainWindow* const owner = this;
    std::jthread worker([id, target, owner, work = std::move(work)](
                            std::stop_token stop) mutable {
        auto result = std::make_unique<BackgroundUiTaskResult>();
        result->id = id;
        try {
            result->completion = work();
        } catch (const std::exception& error) {
            const std::wstring message = widen(error.what());
            result->completion = [owner, message] {
                owner->show_app_message(message, axiom::gui::MessageDialogIcon::error,
                                        L"Archive analysis");
            };
        } catch (...) {
            result->completion = [owner] {
                owner->show_app_message(L"Archive analysis failed.",
                                        axiom::gui::MessageDialogIcon::error,
                                        L"Archive analysis");
            };
        }
        if (stop.stop_requested()) return;
        auto* payload = result.release();
        if (!PostMessageW(target, kBackgroundUiTaskMessage, 0,
                          reinterpret_cast<LPARAM>(payload))) {
            delete payload;
        }
    });
    background_ui_tasks_.push_back(BackgroundUiTask{id, std::move(worker)});
}

void MainWindow::on_background_ui_task(LPARAM lparam) {
    std::unique_ptr<BackgroundUiTaskResult> result(
        reinterpret_cast<BackgroundUiTaskResult*>(lparam));
    if (!result) return;
    const auto task = std::find_if(
        background_ui_tasks_.begin(), background_ui_tasks_.end(),
        [id = result->id](const BackgroundUiTask& item) { return item.id == id; });
    if (task != background_ui_tasks_.end()) {
        if (task->worker.joinable()) task->worker.join();
        background_ui_tasks_.erase(task);
    }
    if (result && result->completion) result->completion();
}

const axiom::ArchiveProvider* MainWindow::active_archive_provider() const {
    const auto archive = active_archive_path();
    if (!archive) return nullptr;
    if (archive_catalog_ && same_filesystem_path(archive_catalog_->path(), *archive)) {
        return &archive_catalog_->provider();
    }
    if (!selected_archive_capability_cache_path_.empty() &&
        same_filesystem_path(selected_archive_capability_cache_path_, *archive)) {
        return selected_archive_provider_cache_;
    }
    queue_selected_archive_capability_probe(*archive);
    return nullptr;
}

axiom::gui::ArchiveFeatureAvailability MainWindow::implemented_feature_availability() {
    axiom::gui::ArchiveFeatureAvailability availability;
    // Metadata, ADS, and links are automatic; the dialog explains that rather
    // than exposing toggles which the archive API cannot honor independently.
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
    // Custom KDF presets are not exposed by the current API.
    availability.kdf_presets = false;
    return availability;
}

axiom::gui::ArchiveFeatureAvailability MainWindow::feature_availability_from_capabilities(
    const axiom::gui::ArchiveCapabilities& capabilities) {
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

bool MainWindow::signature_key_is_trusted(const axiom::ArchiveSignatureInfo& info) const {
    if (!info.present || !info.valid) return false;
    if (application_options_.trusted_keys_folder.empty()) return true;
    std::error_code iterate_error;
    for (fs::directory_iterator it(application_options_.trusted_keys_folder,
                                   fs::directory_options::skip_permission_denied,
                                   iterate_error), end;
         !iterate_error && it != end; it.increment(iterate_error)) {
        std::error_code status_error;
        if (!it->is_regular_file(status_error)) continue;
        if (key_file_contains_public_key(it->path(), info.public_key)) {
            return true;
        }
    }
    return false;
}

void MainWindow::create_archive_from_paths(
    std::vector<fs::path> paths,
    std::optional<fs::path> target_archive,
    axiom::gui::ArchiveUpdateMode update_mode,
    std::vector<axiom::ArchiveInput> mapped_inputs,
    std::string snapshot_name) {
    if (paths.empty()) return;

    if (target_archive) {
        const auto active = active_archive_path();
        const auto* target_provider = active &&
                same_filesystem_path(*active, *target_archive)
            ? active_archive_provider() : nullptr;
        if (target_provider != nullptr && target_provider->info().native &&
            (!archive_dialog_metadata_valid_ || archive_dialog_metadata_path_.empty() ||
             !same_filesystem_path(archive_dialog_metadata_path_, *target_archive))) {
            auto password = password_for_archive_edit(*target_archive);
            if (!password) return;
            const fs::path path = *target_archive;
            begin_background_ui_task(
                L"Reading archive settings...",
                [this, path, paths = std::move(paths), update_mode,
                 mapped_inputs = std::move(mapped_inputs),
                 snapshot_name = std::move(snapshot_name),
                 password = std::move(*password)]() mutable {
                    const auto mode = axiom::archive_encryption_mode(path);
                    std::wstring comment = widen(axiom::archive_comment(path, password));
                    return [this, path, paths = std::move(paths), update_mode, mode,
                            mapped_inputs = std::move(mapped_inputs),
                            snapshot_name = std::move(snapshot_name),
                            comment = std::move(comment),
                            password = std::move(password)]() mutable {
                        archive_dialog_metadata_path_ = path;
                        archive_dialog_encryption_mode_ = mode;
                        archive_dialog_comment_ = std::move(comment);
                        archive_dialog_password_ = std::move(password);
                        archive_dialog_metadata_valid_ = true;
                        create_archive_from_paths(std::move(paths), path, update_mode,
                                                  std::move(mapped_inputs),
                                                  std::move(snapshot_name));
                    };
                });
            return;
        }
    }

    axiom::gui::CreateArchiveDialogOptions dialog_options;
    dialog_options.level = application_options_.default_level;
    dialog_options.method = application_options_.default_method;
    dialog_options.codec_level = application_options_.default_codec_level;
    dialog_options.lzma_binary_tree =
        application_options_.default_lzma_binary_tree;
    dialog_options.thread_count = application_options_.default_thread_count;
    dialog_options.dictionary_size = selected_dictionary_size_ != 0
        ? selected_dictionary_size_
        : application_options_.default_dictionary_size;
    dialog_options.word_size = selected_word_size_ != 0
        ? selected_word_size_
        : application_options_.default_word_size;
    dialog_options.solid_block_size = selected_solid_block_size_ != 0
        ? selected_solid_block_size_
        : application_options_.default_solid_block_size;
    dialog_options.thread_model = selected_thread_model_ != 0
        ? selected_thread_model_
        : application_options_.default_thread_model;
    dialog_options.compression_profiles = application_options_.compression_profiles;
    dialog_options.feature_availability = implemented_feature_availability();
    dialog_options.features.update_mode =
        update_mode == axiom::gui::ArchiveUpdateMode::create_new
            ? static_cast<axiom::gui::ArchiveUpdateMode>(
                  std::clamp(application_options_.default_update_mode, 0, 4))
            : update_mode;
    dialog_options.features.volume_size = application_options_.default_volume_size;
    dialog_options.features.volume_unit =
        std::clamp(application_options_.default_volume_unit, 0, 3);
    dialog_options.features.recovery_percent =
        std::clamp(application_options_.default_recovery_percent, 0, 100);
    dialog_options.features.create_recovery_volumes =
        application_options_.default_recovery_volumes;
    dialog_options.features.create_sfx = application_options_.default_create_sfx;
    dialog_options.features.sfx_stub_tier = application_options_.default_sfx_stub_tier;
    dialog_options.features.sfx_overwrite = application_options_.default_sfx_overwrite;
    dialog_options.features.sfx_mode = application_options_.default_sfx_mode;
    dialog_options.features.sfx_elevation = application_options_.default_sfx_elevation;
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
    const bool creating_snapshot_repository = !snapshot_name.empty();
    if (creating_snapshot_repository) {
        dialog_options.snapshot_repository = true;
        dialog_options.snapshot_name = widen(snapshot_name);
        dialog_options.features.update_mode =
            axiom::gui::ArchiveUpdateMode::create_new;
        dialog_options.features.enable_content_dedup = true;
        dialog_options.features.volume_size.clear();
        dialog_options.features.create_recovery_volumes = false;
        dialog_options.features.create_sfx = false;
        dialog_options.features.sign_archive = false;
        dialog_options.features.lock_archive = false;
    }
    const fs::path source_folder =
        history_.current().kind == axiom::gui::BrowserLocationKind::filesystem
            ? history_.current().filesystem_path
            : paths.front().parent_path();
    const std::wstring archive_file_name =
        suggested_archive_stem_for_inputs(paths, source_folder) +
        (creating_snapshot_repository ? L"-snapshots.axar" : L".axar");
    const fs::path base = history_.current().kind == axiom::gui::BrowserLocationKind::filesystem
        ? history_.current().filesystem_path
        : paths.front().parent_path();
    fs::path default_archive = base / archive_file_name;
    if (application_options_.archive_output_mode == 1 &&
        !persisted_settings_.last_archive_output_folder.empty()) {
        default_archive =
            fs::path(persisted_settings_.last_archive_output_folder) / archive_file_name;
    } else if (application_options_.archive_output_mode == 2 &&
        !application_options_.archive_output_folder.empty()) {
        default_archive = fs::path(application_options_.archive_output_folder) / archive_file_name;
    }
    default_archive = avoid_archive_input_collision(std::move(default_archive), paths);
    dialog_options.archive_path = target_archive.value_or(default_archive);
    dialog_options.archive_format = creating_snapshot_repository
        ? axiom::ArchiveFormat::axar
        : dialog_options.archive_path.extension() == L".zip"
            ? axiom::ArchiveFormat::zip : axiom::ArchiveFormat::axar;
    dialog_options.fixed_archive_format =
        target_archive.has_value() || creating_snapshot_repository;
    dialog_options.existing_archive = target_archive.has_value();
    if (target_archive) {
        const auto active = active_archive_path();
        const auto* target_provider = active &&
                same_filesystem_path(*active, *target_archive)
            ? active_archive_provider() : nullptr;
        if (target_provider != nullptr && target_provider->info().native) {
            dialog_options.features.enable_content_dedup =
                active_archive_capabilities().deduplicated_archive;
        }
        if (target_provider != nullptr && !target_provider->info().native) {
            dialog_options.archive_format = target_provider->info().format;
            dialog_options.feature_availability =
                feature_availability_from_capabilities(active_archive_capabilities());
            dialog_options.features.create_sfx = false;
            dialog_options.features.sign_archive = false;
            dialog_options.features.create_recovery_volumes = false;
            dialog_options.features.recovery_percent = 0;
            if (target_provider->info().format != axiom::ArchiveFormat::zip) {
                dialog_options.features.volume_size.clear();
            }
        } else {
            if (archive_dialog_metadata_valid_ &&
                same_filesystem_path(archive_dialog_metadata_path_, *target_archive)) {
                const auto mode = archive_dialog_encryption_mode_;
                if (mode == axiom::ArchiveEncryptionMode::data_and_directory) {
                    show_app_message(
                        L"Editing archives with encrypted file names is not supported yet.",
                        axiom::gui::MessageDialogIcon::information);
                    return;
                }
                // Existing plaintext archives cannot be converted to encrypted form
                // by append/update, and existing data-only archives cannot switch to
                // encrypted names without a complete format rewrite.
                dialog_options.feature_availability.header_encryption = false;
                if (mode == axiom::ArchiveEncryptionMode::none) {
                    dialog_options.feature_availability.encryption = false;
                }
                if (mode == axiom::ArchiveEncryptionMode::data_only) {
                    dialog_options.features.encrypt_data = true;
                    dialog_options.features.password = widen(archive_dialog_password_);
                }
                dialog_options.features.comment = archive_dialog_comment_;
                secure_clear(archive_dialog_password_);
                archive_dialog_comment_.clear();
                archive_dialog_metadata_path_.clear();
                archive_dialog_metadata_valid_ = false;
            }
        }
    }
    const bool accepted = axiom::gui::show_create_archive_dialog(
        hwnd_, paths, dialog_options);
    if (dialog_options.compression_profiles_changed) {
        application_options_.compression_profiles = dialog_options.compression_profiles;
        save_current_settings();
    }
    if (!accepted) return;

    inputs_ = std::move(paths);
    mapped_inputs_ = std::move(mapped_inputs);
    selected_level_ = dialog_options.level;
    selected_method_ = dialog_options.method;
    selected_codec_level_ = dialog_options.codec_level;
    selected_lzma_binary_tree_ = dialog_options.lzma_binary_tree;
    selected_thread_count_ = dialog_options.thread_count;
    selected_dictionary_size_ = dialog_options.dictionary_size;
    selected_word_size_ = dialog_options.word_size;
    selected_solid_block_size_ = dialog_options.solid_block_size;
    selected_thread_model_ = dialog_options.thread_model;
    pending_archive_path_ = std::move(dialog_options.archive_path);
    pending_archive_format_ = dialog_options.archive_format;
    if (pending_archive_path_.has_parent_path()) {
        persisted_settings_.last_archive_output_folder =
            pending_archive_path_.parent_path().wstring();
        save_current_settings();
    }
    pending_archive_features_ = std::move(dialog_options.features);
    pending_snapshot_name_ = std::move(snapshot_name);
    remember_sfx_defaults(pending_archive_features_);
    if (!mapped_inputs_.empty() &&
        pending_archive_features_.update_mode !=
            axiom::gui::ArchiveUpdateMode::create_new) {
        queue_archive_update_preview();
    } else {
        on_compress();
    }
}

void MainWindow::queue_archive_update_preview(
    std::optional<axiom::gui::ArchiveUpdatePlan> approved_plan) {
    const fs::path archive = pending_archive_path_;
    const auto format = pending_archive_format_;
    const auto mode = pending_archive_features_.update_mode;
    const auto inputs = mapped_inputs_;
    auto features = pending_archive_features_;
    std::string password = features.encrypt_data
        ? utf8(features.password) : std::string{};
    // The worker needs the password only for the fresh directory read. Keep it
    // out of the longer-lived feature snapshot used to describe post-actions.
    secure_clear(features.password);

    set_busy(true);
    begin_background_ui_task(
        approved_plan ? L"Revalidating archive update preview..."
                      : L"Building archive update preview...",
        [this, archive, format, mode, inputs, features,
         approved_plan = std::move(approved_plan),
         password = std::move(password)]() mutable {
            ArchiveUpdatePlanBuildResult result;
            try {
                const auto* provider = axiom::archive_provider_for_path(archive);
                if (provider == nullptr) {
                    throw std::runtime_error("unsupported archive format");
                }
                auto entries = provider->list(archive, password);
                secure_clear(password);
                axiom::CompressionOptions patterns;
                axiom::gui::apply_input_patterns(features, patterns);
                result.plan = axiom::gui::build_archive_update_plan(
                    inputs, entries, mode, format, archive, patterns);
                add_selected_archive_effects(*result.plan, features);
            } catch (const std::exception& error) {
                secure_clear(password);
                result.error = widen(error.what());
            } catch (...) {
                secure_clear(password);
                result.error = L"Axiom could not build the archive update preview.";
            }
            return [this, result = std::move(result),
                    approved_plan = std::move(approved_plan)]() mutable {
                set_busy(false);
                if (!result.error.empty() || !result.plan) {
                    secure_clear(pending_archive_features_.password);
                    set_status(L"Archive update canceled. No changes were made.");
                    show_app_message(
                        result.error.empty()
                            ? L"Axiom could not build the archive update preview."
                            : result.error,
                        axiom::gui::MessageDialogIcon::error,
                        L"Archive update preview");
                    return;
                }
                if (approved_plan) {
                    if (axiom::gui::equivalent_archive_update_plans(
                            *approved_plan, *result.plan)) {
                        on_compress();
                        return;
                    }
                    result.plan->notice =
                        L"The source or archive changed while the preview was open. "
                        L"This is a refreshed plan; review it again before continuing.";
                }
                present_archive_update_preview(std::move(*result.plan));
            };
        });
}

void MainWindow::present_archive_update_preview(
    axiom::gui::ArchiveUpdatePlan plan) {
    if (!axiom::gui::show_archive_update_plan_dialog(hwnd_, plan, theme_)) {
        secure_clear(pending_archive_features_.password);
        set_status(L"Archive update canceled. No changes were made.");
        return;
    }
    queue_archive_update_preview(std::move(plan));
}

void MainWindow::remember_sfx_defaults(
    const axiom::gui::ArchiveFeatureOptions& features) {
    if (!features.create_sfx) return;
    application_options_.default_sfx_stub_tier = features.sfx_stub_tier;
    application_options_.default_sfx_overwrite = features.sfx_overwrite;
    application_options_.default_sfx_mode = features.sfx_mode;
    application_options_.default_sfx_elevation = features.sfx_elevation;
    application_options_.default_sfx_title = features.sfx_title;
    application_options_.default_sfx_default_path = features.sfx_default_path;
    application_options_.default_sfx_run_program = features.sfx_run_program;
    application_options_.default_sfx_run_arguments = features.sfx_run_arguments;
    application_options_.default_sfx_allow_path_change = features.sfx_allow_path_change;
    application_options_.default_sfx_open_destination = features.sfx_open_destination;
    save_current_settings();
}

bool MainWindow::prompt_snapshot_name(std::wstring_view title,
                                      std::wstring& name) {
    while (axiom::gui::show_archive_snapshot_name_dialog(hwnd_, title, name)) {
        name = trim_snapshot_name(std::move(name));
        if (const auto error = snapshot_name_error(name)) {
            show_app_message(*error, axiom::gui::MessageDialogIcon::warning,
                             std::wstring(title));
            continue;
        }
        return true;
    }
    return false;
}

void MainWindow::on_create_snapshot_repository() {
    if (busy_) return;

    auto paths = history_.current().kind == axiom::gui::BrowserLocationKind::filesystem
        ? selected_filesystem_paths() : std::vector<fs::path>{};
    std::erase_if(paths, [](const fs::path& path) {
        return GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES;
    });
    if (paths.empty()) {
        const int selection = show_app_message(
            L"Choose the complete initial source state.\n\nFolders are captured "
            L"recursively. You can also select one or more individual files.",
            axiom::gui::MessageDialogIcon::question,
            L"Create snapshot repository",
            axiom::gui::MessageDialogButtons::folder_files_cancel, IDYES);
        if (selection == IDYES) {
            if (auto folder = pick_folder(
                    hwnd_, L"Choose the initial snapshot folder")) {
                paths.push_back(std::move(*folder));
            }
        } else if (selection == IDNO) {
            paths = pick_files(hwnd_, L"Choose the initial snapshot files");
        }
    }
    if (paths.empty()) return;

    std::wstring name = L"Initial";
    if (!prompt_snapshot_name(L"Create snapshot repository", name)) return;
    create_archive_from_paths(
        std::move(paths), std::nullopt,
        axiom::gui::ArchiveUpdateMode::create_new, {}, utf8(name));
}

void MainWindow::on_add_snapshot() {
    if (busy_) return;
    const auto archive = active_archive_path();
    if (!archive) {
        show_app_message(L"Open or select a snapshot repository first.",
                         axiom::gui::MessageDialogIcon::information,
                         L"Add snapshot");
        return;
    }
    const auto capabilities = active_archive_capabilities();
    if (!capabilities.snapshot_repository) {
        show_app_message(L"This archive is not a snapshot repository.",
                         axiom::gui::MessageDialogIcon::information,
                         L"Add snapshot");
        return;
    }
    if (capabilities.locked) {
        show_app_message(L"This snapshot repository is locked and cannot be changed.",
                         axiom::gui::MessageDialogIcon::information,
                         L"Add snapshot");
        return;
    }

    const int selection = show_app_message(
        L"Choose the complete source state for the new snapshot.\n\nItems omitted "
        L"from this capture appear removed in the timeline. Choose the same source "
        L"root or file set used by the earlier snapshots.",
        axiom::gui::MessageDialogIcon::question, L"Add snapshot",
        axiom::gui::MessageDialogButtons::folder_files_cancel, IDYES);
    std::vector<fs::path> paths;
    if (selection == IDYES) {
        if (auto folder = pick_folder(hwnd_, L"Choose the new snapshot folder")) {
            paths.push_back(std::move(*folder));
        }
    } else if (selection == IDNO) {
        paths = pick_files(hwnd_, L"Choose the new snapshot files");
    }
    if (paths.empty()) return;
    if (output_collides_with_input(*archive, paths)) {
        show_app_message(
            L"The snapshot repository is inside the selected source. Move the "
            L"repository outside that source folder, or select a narrower source, "
            L"so the repository cannot capture itself.",
            axiom::gui::MessageDialogIcon::warning, L"Add snapshot");
        return;
    }

    std::wstring name = timestamp_snapshot_name();
    if (!prompt_snapshot_name(L"Add snapshot", name)) return;
    auto password = password_for_archive_edit(*archive);
    if (!password) return;

    auto options = compression_options();
    options.password = std::move(*password);
    options.skip_unreadable_files = false;
    const std::string encoded_name = utf8(name);
    operation_archive_output_ = *archive;
    start_operation(
        L"Adding snapshot...",
        L"Snapshot '" + name + L"' added: " + archive->wstring(),
        [paths = std::move(paths), archive = *archive,
         name = encoded_name, options = std::move(options)](
            std::shared_ptr<axiom::OperationControl> operation) mutable {
            options.operation = std::move(operation);
            axiom::add_archive_snapshot(paths, archive, name, options);
        });
}

void MainWindow::on_add_to_archive() {
    const auto pick_sources = [this]() -> std::vector<fs::path> {
        const int selection = show_app_message(
            L"Choose what to add.\n\nFolders are added recursively. You can also "
            L"select one or more individual files.",
            axiom::gui::MessageDialogIcon::question, L"Add to archive",
            axiom::gui::MessageDialogButtons::folder_files_cancel, IDYES);
        if (selection == IDYES) {
            if (auto folder = pick_folder(hwnd_, L"Choose a folder to add")) {
                return {*folder};
            }
        } else if (selection == IDNO) {
            return pick_files(hwnd_, L"Choose files to add");
        }
        return {};
    };

    if (history_.current().kind == axiom::gui::BrowserLocationKind::archive) {
        const auto archive = active_archive_path();
        if (!archive) return;
        if (GetFileAttributesW(archive->c_str()) == INVALID_FILE_ATTRIBUTES) {
            show_app_message(
                L"The open archive no longer exists. Axiom will return to its "
                L"containing folder.",
                axiom::gui::MessageDialogIcon::warning, L"Archive not found");
            navigate_to(axiom::gui::BrowserLocation::filesystem(archive->parent_path()));
            return;
        }
        if (!active_archive_is_editable()) return;
        if (!active_archive_capabilities().update) {
            show_app_message(L"This archive format does not support adding entries.",
                             axiom::gui::MessageDialogIcon::information);
            return;
        }
        auto paths = pick_sources();
        if (!paths.empty()) {
            create_archive_from_paths(std::move(paths), *archive,
                                      axiom::gui::ArchiveUpdateMode::add_or_replace);
        }
        return;
    }
    auto paths = selected_filesystem_paths();
    std::erase_if(paths, [](const fs::path& path) {
        return GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES;
    });
    if (paths.empty()) paths = pick_sources();
    create_archive_from_paths(std::move(paths));
}

void MainWindow::on_update_archive(axiom::gui::ArchiveUpdateMode mode) {
    const auto archive = active_archive_path();
    const auto capabilities = active_archive_capabilities();
    if (!archive) {
        show_app_message(L"Open an archive first.",
                         axiom::gui::MessageDialogIcon::information);
        return;
    }
    if (capabilities.locked || capabilities.directory_encrypted) {
        show_app_message(
            capabilities.locked
                ? L"This archive is locked and cannot be changed."
                : L"Editing archives with encrypted file names is not supported yet.",
            axiom::gui::MessageDialogIcon::information);
        return;
    }
    if (!capabilities.update) {
        show_app_message(L"This archive format does not support updating entries.",
                         axiom::gui::MessageDialogIcon::information);
        return;
    }
    if (!archive_catalog_ ||
        !same_filesystem_path(archive_catalog_->path(), *archive)) {
        show_app_message(
            L"The archive catalog is still loading. Wait for the archive contents "
            L"to appear, then try again.",
            axiom::gui::MessageDialogIcon::information);
        return;
    }

    const auto& entries = archive_catalog_->entries();
    UpdateSourceMapping source;
    if (mode == axiom::gui::ArchiveUpdateMode::synchronize) {
        const auto folder = pick_folder(
            hwnd_, L"Choose the complete source folder to synchronize");
        if (!folder) return;
        source = map_update_folder(*folder, entries, mode);
    } else {
        const wchar_t* operation_name =
            mode == axiom::gui::ArchiveUpdateMode::fresh_existing
                ? L"Freshen" : L"Update";
        const std::wstring prompt =
            std::wstring(operation_name) + L" this archive:\n\n" +
            archive->wstring() +
            L"\n\nChoose the original source folder to preserve its archive paths. "
            L"You can also choose individual files; Axiom will match them to existing "
            L"archive entries when possible.";
        const int selection = show_app_message(
            prompt, axiom::gui::MessageDialogIcon::question,
            std::wstring(operation_name) + L" archive",
            axiom::gui::MessageDialogButtons::folder_files_cancel, IDYES);
        if (selection == IDYES) {
            const auto folder = pick_folder(
                hwnd_, std::wstring(L"Choose the source folder to ") +
                           (mode == axiom::gui::ArchiveUpdateMode::fresh_existing
                                ? L"freshen" : L"update"));
            if (!folder) return;
            source = map_update_folder(*folder, entries, mode);
        } else if (selection == IDNO) {
            auto files = pick_files(
                hwnd_, std::wstring(L"Choose source files to ") +
                           (mode == axiom::gui::ArchiveUpdateMode::fresh_existing
                                ? L"freshen" : L"update"));
            if (files.empty()) return;
            source = map_update_files(std::move(files), entries);
        } else {
            return;
        }
    }

    if (!source.error.empty()) {
        show_app_message(source.error, axiom::gui::MessageDialogIcon::warning,
                         L"Archive source");
        return;
    }
    if (source.paths.empty() || source.mapped_inputs.empty()) return;

    create_archive_from_paths(std::move(source.paths), *archive, mode,
                              std::move(source.mapped_inputs));
}

bool MainWindow::active_archive_is_editable() {
    const auto capabilities = active_archive_capabilities();
    if (!capabilities.locked && !capabilities.directory_encrypted &&
        (capabilities.update || capabilities.delete_entries || capabilities.move_entries)) {
        return true;
    }
    show_app_message(
        capabilities.locked
            ? L"This archive is locked and cannot be changed."
            : capabilities.directory_encrypted
                ? L"Editing archives with encrypted file names is not supported yet."
                : L"This archive format cannot be changed.",
        axiom::gui::MessageDialogIcon::information);
    return false;
}

void MainWindow::on_view() {
    on_table_activate();
}

void MainWindow::on_delete_from_archive() {
    const auto archive = active_archive_path();
    if (!archive || history_.current().kind != axiom::gui::BrowserLocationKind::archive) {
        show_app_message(L"Open an archive and select entries to delete.",
                         axiom::gui::MessageDialogIcon::information);
        return;
    }
    if (!active_archive_is_editable()) return;
    const auto* provider = active_archive_provider();
    if (provider == nullptr || !active_archive_capabilities().delete_entries) {
        show_app_message(L"This archive format does not support deleting entries.",
                         axiom::gui::MessageDialogIcon::information);
        return;
    }
    std::vector<std::string> paths;
    for (const int index : selected_browser_indices()) {
        const auto& item = browser_items_[static_cast<std::size_t>(index)];
        if (!item.is_parent() && !item.archive_path.empty()) {
            paths.push_back(item.archive_path);
        }
    }
    if (paths.empty()) {
        show_app_message(L"Select one or more archive entries to delete.",
                         axiom::gui::MessageDialogIcon::information);
        return;
    }
    const std::wstring prompt = L"Permanently remove " +
        quote_count(paths.size(), L"selected archive entry", L"selected archive entries") +
        L"?\n\nThe archive will be rebuilt to reclaim their stored data.";
    if (show_app_message(prompt, axiom::gui::MessageDialogIcon::warning,
                         L"Delete from archive",
                         axiom::gui::MessageDialogButtons::yes_no, IDNO) != IDYES) {
        return;
    }
    const auto options = compression_options();
    operation_archive_output_ = *archive;
    start_operation(
        L"Deleting archive entries...", L"Selected entries were removed.",
        [archive = *archive, paths = std::move(paths), options](
            std::shared_ptr<axiom::OperationControl> operation) mutable {
            auto run_options = options;
            run_options.operation = std::move(operation);
            const auto* provider = axiom::archive_provider_for_path(archive);
            if (provider == nullptr) {
                throw std::runtime_error("unsupported archive format");
            }
            provider->delete_entries(archive, paths, run_options);
        });
}

void MainWindow::on_repack_archive() {
    const auto archive = active_archive_path();
    if (!archive) return;
    if (!active_archive_is_editable()) return;
    if (show_app_message(
            L"Rebuild this archive to reclaim dead space?\n\n"
            L"All live files will be recompressed into fresh solid blocks.",
            axiom::gui::MessageDialogIcon::question, L"Repack archive",
            axiom::gui::MessageDialogButtons::yes_no, IDNO) != IDYES) {
        return;
    }
    const auto options = compression_options();
    operation_archive_output_ = *archive;
    start_operation(
        L"Repacking archive...", L"Archive repacked successfully.",
        [archive = *archive, options](
            std::shared_ptr<axiom::OperationControl> operation) mutable {
            auto run_options = options;
            run_options.operation = std::move(operation);
            axiom::repack_archive(archive, run_options);
        });
}

void MainWindow::on_edit_archive_comment() {
    const auto archive = active_archive_path();
    if (!archive) return;
    if (!active_archive_is_editable()) return;
    auto password = password_for_archive_edit(*archive);
    if (!password) return;
    const auto path = *archive;
    begin_background_ui_task(
        L"Reading archive comment...",
        [this, path, password = std::move(*password)]() mutable {
            std::wstring comment = widen(axiom::archive_comment(path, password));
            secure_clear(password);
            return [this, path, comment = std::move(comment)]() mutable {
                set_status(L"Archive comment loaded.");
                if (!axiom::gui::show_archive_comment_dialog(hwnd_, comment)) return;
                const auto options = compression_options();
                const std::string encoded_comment = utf8(comment);
                operation_archive_output_ = path;
                start_operation(
                    L"Updating archive comment...", L"Archive comment updated.",
                    [path, encoded_comment, options](
                        std::shared_ptr<axiom::OperationControl> operation) mutable {
                        auto run_options = options;
                        run_options.operation = std::move(operation);
                        axiom::set_archive_comment(path, encoded_comment, run_options);
                    });
            };
        });
}

void MainWindow::on_lock_archive() {
    const auto archive = active_archive_path();
    if (!archive) return;
    if (!active_archive_is_editable()) return;
    if (show_app_message(
            L"Lock this archive permanently?\n\n"
            L"A locked archive remains readable, but it cannot be updated, deleted from, "
            L"repacked, commented, or unlocked.",
            axiom::gui::MessageDialogIcon::warning, L"Lock archive",
            axiom::gui::MessageDialogButtons::yes_no, IDNO) != IDYES) {
        return;
    }
    const auto options = compression_options();
    operation_archive_output_ = *archive;
    start_operation(
        L"Locking archive...", L"Archive locked successfully.",
        [archive = *archive, options](
            std::shared_ptr<axiom::OperationControl> operation) mutable {
            auto run_options = options;
            run_options.operation = std::move(operation);
            axiom::lock_archive(archive, run_options);
        });
}

void MainWindow::on_delete_selected() {
    if (history_.current().kind == axiom::gui::BrowserLocationKind::archive) {
        on_delete_from_archive();
        return;
    }
    const auto paths = selected_filesystem_paths();
    if (paths.empty()) {
        show_app_message(L"Select one or more filesystem items to delete.",
                         axiom::gui::MessageDialogIcon::information);
        return;
    }
    const std::wstring prompt = L"Move " +
        quote_count(paths.size(), L"selected item", L"selected items") +
        L" to the Recycle Bin?";
    if (application_options_.confirm_delete &&
        show_app_message(prompt, axiom::gui::MessageDialogIcon::warning, L"Axiom",
                         axiom::gui::MessageDialogButtons::yes_no, IDNO) != IDYES) {
        return;
    }

    ComPtr<IFileOperation> operation;
    HRESULT result = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(operation.put()));
    if (SUCCEEDED(result)) {
        operation->SetOperationFlags(FOF_ALLOWUNDO | FOF_NOCONFIRMMKDIR |
                                     FOF_SILENT | FOFX_RECYCLEONDELETE | FOFX_EARLYFAILURE);
        for (const auto& path : paths) {
            ComPtr<IShellItem> item;
            result = SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(item.put()));
            if (FAILED(result)) break;
            result = operation->DeleteItem(item.get(), nullptr);
            if (FAILED(result)) break;
        }
        if (SUCCEEDED(result)) result = operation->PerformOperations();
    }
    if (FAILED(result)) {
        show_app_message(L"Windows could not move the selected items to the Recycle Bin.",
                         axiom::gui::MessageDialogIcon::error, L"Delete failed");
    }
    on_navigate_refresh();
}

void MainWindow::on_repair_archive() {
    const auto archive = active_archive_path();
    if (!archive || busy_) return;
    const auto path = *archive;
    begin_background_ui_task(L"Reading recovery metadata...", [this, path] {
        const auto info = axiom::archive_recovery_info(path);
        return [this, path, info] {
            if (!info.present) {
                show_app_message(L"This archive does not contain a recovery record.",
                                 axiom::gui::MessageDialogIcon::information,
                                 L"Repair archive");
                return;
            }
            if (show_app_message(
                    L"Check every recovery shard and reconstruct damaged archive data?\n\n"
                    L"The archive is replaced atomically only after reconstruction succeeds.",
                    axiom::gui::MessageDialogIcon::question, L"Repair archive",
                    axiom::gui::MessageDialogButtons::yes_no, IDYES) != IDYES) return;
            operation_archive_output_ = path;
            start_operation(
                L"Repairing archive...", L"Archive recovery data was verified and rebuilt.",
                [path](std::shared_ptr<axiom::OperationControl> operation) {
                    if (!axiom::repair_archive(path, operation)) {
                        throw std::runtime_error("archive has no recovery record");
                    }
                });
        };
    });
}

void MainWindow::on_edit_recovery_record() {
    const auto archive = active_archive_path();
    if (!archive || busy_) return;
    if (!active_archive_is_editable()) return;
    const auto capabilities = active_archive_capabilities();
    if (!capabilities.recovery_records) {
        show_app_message(L"This archive format does not support recovery records.",
                         axiom::gui::MessageDialogIcon::information,
                         L"Recovery record");
        return;
    }

    const auto path = *archive;
    begin_background_ui_task(L"Reading recovery metadata...", [this, path] {
        const auto info = axiom::archive_recovery_info(path);
        return [this, path, info] {
            std::wstring heading = info.present
                ? L"Current recovery record: " + std::to_wstring(info.percent) + L"% (" +
                      std::to_wstring(info.data_shards) + L" data + " +
                      std::to_wstring(info.parity_shards) + L" parity shards, protects " +
                      format_size(info.protected_size) +
                      L").\n\nEnter 1..100 to rebuild, or 0 to remove."
                : L"This archive has no recovery record.\n\nEnter 1..100 to create one; 0 leaves it disabled.";
            std::vector<CommandInputField> fields{{
                L"Recovery percent (integer 0-100)",
                info.present ? std::to_wstring(info.percent) : L"0",
                ES_NUMBER | ES_AUTOHSCROLL,
                DialogInputFilter::unsigned_integer,
                100,
                L"Unsigned integer percentage from 0 through 100.",
                L"Recovery percent must be an integer from 0 through 100."}};
            if (!show_command_input_dialog(hwnd_, instance_, L"Recovery record",
                                           std::move(heading), fields,
                                           L"Dialog.RecoveryRecord")) return;
            const auto percent = parse_unsigned_field(fields[0].value, 100);
            if (!percent) {
                show_app_message(L"Enter a recovery percentage from 0 to 100.",
                                 axiom::gui::MessageDialogIcon::warning,
                                 L"Recovery record");
                return;
            }
            if (*percent == 0 && !info.present) {
                set_status(L"Archive has no recovery record.");
                return;
            }
            if (*percent == 0 &&
                show_app_message(L"Remove the recovery record from this archive?",
                                 axiom::gui::MessageDialogIcon::warning,
                                 L"Recovery record",
                                 axiom::gui::MessageDialogButtons::yes_no,
                                 IDNO) != IDYES) return;
            operation_archive_output_ = path;
            start_operation(
                *percent == 0 ? L"Removing recovery record..." : L"Updating recovery record...",
                *percent == 0 ? L"Recovery record removed." : L"Recovery record updated.",
                [path, percent = *percent](
                    std::shared_ptr<axiom::OperationControl> operation) {
                    axiom::set_archive_recovery(path, percent, operation);
                });
        };
    });
}

void MainWindow::on_split_archive() {
    fs::path archive;
    if (const auto active = active_archive_path()) {
        archive = *active;
    } else if (const auto picked = pick_open_archive(hwnd_)) {
        archive = *picked;
    } else {
        return;
    }
    if (busy_) return;
    std::error_code archive_size_error;
    const std::uint64_t archive_size = fs::file_size(archive, archive_size_error);
    if (archive_size_error || archive_size < 2) {
        show_app_message(
            archive_size_error
                ? L"Axiom could not read the selected archive's size."
                : L"The archive is too small to split into multiple volumes.",
            axiom::gui::MessageDialogIcon::warning,
            L"Split archive");
        return;
    }
    const auto active = active_archive_path();
    const bool is_active = active && same_filesystem_path(*active, archive);
    const auto* provider = is_active
        ? active_archive_provider() : axiom::archive_provider_for_path(archive);
    if (provider == nullptr) {
        show_app_message(L"Choose a supported archive first.",
                         axiom::gui::MessageDialogIcon::information,
                         L"Split archive");
        return;
    }
    const auto capabilities = is_active
        ? active_archive_capabilities() : provider->capabilities(archive);
    if (!capabilities.can_create_volumes) {
        show_app_message(L"This archive format does not support split-volume creation.",
                         axiom::gui::MessageDialogIcon::information,
                         L"Split archive");
        return;
    }

    static constexpr std::array<const wchar_t*, 4> kUnitSuffixes{L"K", L"M", L"G", L"T"};
    std::wstring default_volume = application_options_.default_volume_size.empty()
        ? L"700M"
        : application_options_.default_volume_size +
              kUnitSuffixes[std::clamp(application_options_.default_volume_unit, 0, 3)];
    const auto configured_volume = parse_size_setting(default_volume);
    if (!configured_volume || *configured_volume >= archive_size) {
        const std::uint64_t suggested = std::max<std::uint64_t>(1, archive_size / 2);
        default_volume = std::to_wstring(suggested) + L" B";
    }
    const bool zip = provider->info().format == axiom::ArchiveFormat::zip;
    std::vector<CommandInputField> fields{{
        L"Volume size (byte size)", std::move(default_volume), ES_AUTOHSCROLL,
        DialogInputFilter::byte_size, 0,
        L"Positive byte size using B, KiB, MiB, GiB, or TiB; compact K, M, G, and T suffixes are also accepted.",
        L"Volume size must be a positive byte size, for example 700 MiB or 4 GiB."}};
    if (!zip) {
        fields.push_back({
            L"Recovery volumes (integer 0-100000)",
            application_options_.default_recovery_volumes ? L"1" : L"0",
            ES_NUMBER | ES_AUTOHSCROLL,
            DialogInputFilter::unsigned_integer,
            100000,
            L"Unsigned integer count from 0 through 100000.",
            L"Recovery volume count must be an integer from 0 through 100000."});
    }
    const std::wstring archive_size_text = format_size(archive_size);
    if (!show_command_input_dialog(
            hwnd_, instance_, L"Split archive",
            zip
                ? L"Create a standard .z01, .z02, ..., .zip set beside the source archive.\n\n"
                  L"Archive size: " + archive_size_text +
                      L". The volume size must be smaller than the archive. Split ZIP sets are read-only."
                : L"Create numbered Axiom volumes beside the source archive.\n\n"
                  L"Archive size: " + archive_size_text +
                      L". The volume size must be smaller than the archive; recovery volumes are optional.",
            fields, L"Dialog.SplitArchive",
            [archive_size, zip](const std::vector<CommandInputField>& values)
                -> std::optional<CommandInputValidationError> {
                const auto volume_size = parse_size_setting(values[0].value);
                if (!volume_size || *volume_size == 0) return std::nullopt;
                if (*volume_size >= archive_size) {
                    return CommandInputValidationError{
                        0,
                        L"Volume size must be smaller than the " +
                            format_size(archive_size) +
                            L" archive. Use a smaller size so at least two volumes are created."};
                }
                if (zip) return std::nullopt;
                const std::uint64_t data_count =
                    1 + (archive_size - 1) / *volume_size;
                if (data_count > 254) {
                    const std::uint64_t minimum =
                        (archive_size + 253) / 254;
                    return CommandInputValidationError{
                        0,
                        L"This size would create more than Axiom's 254 data-volume limit. "
                        L"Use at least " + format_size(minimum) + L"."};
                }
                const auto recovery_count =
                    parse_unsigned_field(values[1].value, 100000);
                if (recovery_count &&
                    *recovery_count > 255 - data_count) {
                    return CommandInputValidationError{
                        1,
                        L"With " + std::to_wstring(data_count) +
                            L" data volumes, at most " +
                            std::to_wstring(255 - data_count) +
                            L" recovery volumes can be created."};
                }
                return std::nullopt;
            })) {
        return;
    }
    const auto volume_size = parse_size_setting(fields[0].value);
    const auto recovery_count = zip
        ? std::optional<unsigned>{0}
        : parse_unsigned_field(fields[1].value, 100000);
    if (!volume_size || *volume_size == 0 || !recovery_count) {
        show_app_message(L"Enter a positive volume size and a recovery volume count from 0 to 100000.",
                         axiom::gui::MessageDialogIcon::warning,
                         L"Split archive");
        return;
    }
    std::error_code current_size_error;
    const std::uint64_t current_size = fs::file_size(archive, current_size_error);
    if (current_size_error || current_size != archive_size ||
        *volume_size >= current_size) {
        show_app_message(
            current_size_error
                ? L"Axiom could not recheck the archive size."
                : current_size != archive_size
                    ? L"The archive changed while the dialog was open. Review the split size and try again."
                    : L"Volume size must be smaller than the archive.",
            axiom::gui::MessageDialogIcon::warning,
            L"Split archive");
        return;
    }
    operation_archive_output_ = archive;
    start_operation(
        L"Splitting archive...",
        zip ? L"Standard ZIP volumes were created beside the source archive."
            : L"Axiom archive volumes were created beside the source archive.",
        [archive, zip, volume_size = *volume_size, recovery_count = *recovery_count](
            std::shared_ptr<axiom::OperationControl> operation) {
            if (zip) {
                axiom::create_zip_volumes(archive, volume_size, operation);
            } else {
                axiom::create_archive_volumes(archive, volume_size, recovery_count, operation);
            }
        });
}

void MainWindow::on_join_archive() {
    if (busy_) return;
    const COMDLG_FILTERSPEC filters[] = {
        {L"Axiom split volumes", L"*.part*.axar;*.rev*"},
        {L"Axiom archives", L"*.axar"},
        {L"All files", L"*.*"},
    };
    const auto volume = pick_single_file(hwnd_, L"Choose an Axiom archive volume",
                                         filters, static_cast<UINT>(std::size(filters)));
    if (!volume) return;
    fs::path suggested = joined_archive_path_for_volume(*volume).value_or(
        volume->parent_path() / (volume->stem().wstring() + L".axar"));
    const COMDLG_FILTERSPEC save_filters[] = {
        {L"Axiom archive", L"*.axar"},
        {L"All files", L"*.*"},
    };
    const auto output = pick_save_file(hwnd_, L"Save joined archive", suggested,
                                       save_filters, static_cast<UINT>(std::size(save_filters)),
                                       L"axar");
    if (!output) return;
    if (same_filesystem_path(*volume, *output)) {
        show_app_message(L"Choose an output path different from the selected volume.",
                         axiom::gui::MessageDialogIcon::warning,
                         L"Join archive volumes");
        return;
    }
    operation_archive_output_ = *output;
    operation_open_after_ = *output;
    start_operation(
        L"Joining archive volumes...", L"Archive volumes joined successfully.",
        [volume = *volume, output = *output](
            std::shared_ptr<axiom::OperationControl> operation) {
            axiom::join_archive_volumes(volume, output, operation);
        });
}

void MainWindow::on_generate_signing_key() {
    if (busy_) return;
    const COMDLG_FILTERSPEC secret_filters[] = {
        {L"Axiom secret signing key", L"*.key"},
        {L"All files", L"*.*"},
    };
    const fs::path suggested_secret = application_options_.default_signing_key.empty()
        ? fs::path(L"axiom-signing.key")
        : fs::path(application_options_.default_signing_key);
    const auto secret = pick_save_file(hwnd_, L"Save secret signing key",
                                       suggested_secret,
                                       secret_filters,
                                       static_cast<UINT>(std::size(secret_filters)),
                                       L"key");
    if (!secret) return;
    const COMDLG_FILTERSPEC public_filters[] = {
        {L"Axiom public signing key", L"*.pub"},
        {L"All files", L"*.*"},
    };
    const fs::path suggested_public =
        secret->parent_path() / (secret->stem().wstring() + L".pub");
    const auto public_key = pick_save_file(hwnd_, L"Save public signing key",
                                           suggested_public, public_filters,
                                           static_cast<UINT>(std::size(public_filters)),
                                           L"pub");
    if (!public_key) return;
    if (same_filesystem_path(*secret, *public_key)) {
        show_app_message(L"Choose different paths for the secret and public key files.",
                         axiom::gui::MessageDialogIcon::warning,
                         L"Generate signing key");
        return;
    }

    start_operation(
        L"Generating signing key...", L"Signing key files were generated.",
        [secret = *secret, public_key = *public_key](
            std::shared_ptr<axiom::OperationControl> operation) {
            if (operation) operation->checkpoint();
            auto key = axiom::generate_archive_signing_key();
            try {
                write_key_file(secret, key.secret_key.data(), key.secret_key.size());
                write_key_file(public_key, key.public_key.data(), key.public_key.size());
            } catch (...) {
                SecureZeroMemory(key.secret_key.data(), key.secret_key.size());
                throw;
            }
            SecureZeroMemory(key.secret_key.data(), key.secret_key.size());
        });
}

void MainWindow::on_sign_archive() {
    const auto archive = active_archive_path();
    if (!archive || busy_) return;
    if (!active_archive_is_editable()) return;
    const auto capabilities = active_archive_capabilities();
    if (!capabilities.authenticity) {
        show_app_message(L"This archive format does not support Axiom signatures.",
                         axiom::gui::MessageDialogIcon::information,
                         L"Sign archive");
        return;
    }
    const COMDLG_FILTERSPEC filters[] = {
        {L"Axiom secret signing key", L"*.key"},
        {L"All files", L"*.*"},
    };
    const auto secret = pick_single_file(hwnd_, L"Choose the secret signing key",
                                         filters, static_cast<UINT>(std::size(filters)));
    if (!secret) return;
    std::error_code key_size_error;
    if (fs::file_size(*secret, key_size_error) != 64 || key_size_error) {
        show_app_message(
            L"Choose a valid 64-byte Axiom secret signing key. Public keys are 32 bytes and cannot sign archives.",
            axiom::gui::MessageDialogIcon::warning,
            L"Sign archive");
        return;
    }
    auto password = password_for_archive_edit(*archive);
    if (!password) return;
    auto options = compression_options();
    options.password = std::move(*password);
    operation_archive_output_ = *archive;
    start_operation(
        L"Signing archive...", L"Archive signed successfully.",
        [archive = *archive, secret = *secret, options](
            std::shared_ptr<axiom::OperationControl> operation) mutable {
            auto run_options = options;
            run_options.operation = std::move(operation);
            axiom::ArchiveSigningKey key;
            key.secret_key = read_key_file<64>(secret);
            std::copy_n(key.secret_key.begin() + 32, key.public_key.size(),
                        key.public_key.begin());
            try {
                axiom::sign_archive(archive, key, run_options);
            } catch (...) {
                SecureZeroMemory(key.secret_key.data(), key.secret_key.size());
                throw;
            }
            SecureZeroMemory(key.secret_key.data(), key.secret_key.size());
        });
}

void MainWindow::on_compress_stream() {
    if (busy_) return;
    const COMDLG_FILTERSPEC input_filters[] = {{L"All files", L"*.*"}};
    const auto input = pick_single_file(hwnd_, L"Choose file to compress",
                                        input_filters,
                                        static_cast<UINT>(std::size(input_filters)));
    if (!input) return;
    const fs::path suggested =
        input->parent_path() / (input->filename().wstring() + L".axc");
    const COMDLG_FILTERSPEC output_filters[] = {
        {L"Axiom compressed stream", L"*.axc"},
        {L"All files", L"*.*"},
    };
    const auto output = pick_save_file(hwnd_, L"Save compressed stream", suggested,
                                       output_filters,
                                       static_cast<UINT>(std::size(output_filters)),
                                       L"axc");
    if (!output) return;
    if (same_filesystem_path(*input, *output)) {
        show_app_message(L"Choose an output path different from the input file.",
                         axiom::gui::MessageDialogIcon::warning,
                         L"Compress stream");
        return;
    }
    start_operation(
        L"Compressing stream...", L"Single-stream file compressed.",
        [input = *input, output = *output, options = compression_options()](
            std::shared_ptr<axiom::OperationControl> operation) mutable {
            auto run_options = options;
            run_options.operation = std::move(operation);
            axiom::compress_file(input, output, run_options);
        });
}

void MainWindow::on_decompress_stream() {
    if (busy_) return;
    const COMDLG_FILTERSPEC input_filters[] = {
        {L"Axiom compressed stream", L"*.axc"},
        {L"All files", L"*.*"},
    };
    const auto input = pick_single_file(hwnd_, L"Choose stream to decompress",
                                        input_filters,
                                        static_cast<UINT>(std::size(input_filters)));
    if (!input) return;
    fs::path suggested = *input;
    if (suggested.extension() == L".axc") {
        suggested.replace_extension();
        if (suggested.filename().empty()) suggested = input->parent_path() / L"decompressed";
    } else {
        suggested += L".out";
    }
    const COMDLG_FILTERSPEC output_filters[] = {{L"All files", L"*.*"}};
    const auto output = pick_save_file(hwnd_, L"Save decompressed file", suggested,
                                       output_filters,
                                       static_cast<UINT>(std::size(output_filters)),
                                       nullptr);
    if (!output) return;
    if (same_filesystem_path(*input, *output)) {
        show_app_message(L"Choose an output path different from the input stream.",
                         axiom::gui::MessageDialogIcon::warning,
                         L"Decompress stream");
        return;
    }
    axiom::DecompressionOptions options;
    options.thread_count = selected_thread_count_;
    options.io_buffer_size = configured_io_buffer_size(application_options_);
    start_operation(
        L"Decompressing stream...", L"Single-stream file decompressed.",
        [input = *input, output = *output, options](
            std::shared_ptr<axiom::OperationControl> operation) mutable {
            auto run_options = options;
            run_options.operation = std::move(operation);
            axiom::decompress_file(input, output, run_options);
        });
}

void MainWindow::apply_operation_priority() {
    operation_priority_changed_ = false;
    previous_priority_class_ = 0;
    DWORD desired = 0;
    if (application_options_.worker_priority == 1) {
        desired = BELOW_NORMAL_PRIORITY_CLASS;
    } else if (application_options_.worker_priority == 2) {
        desired = IDLE_PRIORITY_CLASS;
    }
    if (desired == 0) return;
    HANDLE process = GetCurrentProcess();
    previous_priority_class_ = GetPriorityClass(process);
    if (previous_priority_class_ != 0 && previous_priority_class_ != desired &&
        SetPriorityClass(process, desired)) {
        operation_priority_changed_ = true;
    }
}

void MainWindow::restore_operation_priority() {
    if (operation_priority_changed_ && previous_priority_class_ != 0) {
        SetPriorityClass(GetCurrentProcess(), previous_priority_class_);
    }
    operation_priority_changed_ = false;
    previous_priority_class_ = 0;
}

void MainWindow::start_operation(std::wstring running,
                     std::wstring success,
                     std::function<void(std::shared_ptr<axiom::OperationControl>)> work) {
    if (busy_) {
        return;
    }

    // The archive engine writes its temporary output in the browsed directory.
    // Suppress any refresh already queued for those writes; completion performs
    // one authoritative reload after success, failure, or cancellation.
    KillTimer(hwnd_, kDirectoryRefreshTimer);
    set_busy(true);
    set_status(running);
    if (!operation_window_.create(
            hwnd_, instance_, running, operation_archive_output_,
            make_operation_window_theme(theme_),
            [this](bool paused) {
                if (!busy_ || !operation_runner_.running()) return;
                operation_paused_ = paused;
                operation_runner_.set_paused(paused);
                set_status(paused ? L"Operation paused." : L"Operation resumed.");
            },
            [this] {
                if (!busy_ || !operation_runner_.running()) return;
                operation_runner_.cancel();
                set_status(L"Cancelling operation...");
            })) {
        set_busy(false);
        set_status(L"Could not create the operation progress window.");
        return;
    }
    // The operation's temporary output can generate thousands of directory
    // notifications. Completion reloads the current location and restarts the
    // watcher, so keeping it active here only consumes I/O and UI resources.
    directory_watcher_.stop();
    append_log(L"Starting operation: " + running);
    apply_operation_priority();
    if (!operation_runner_.start(hwnd_, kOperationDoneMessage,
                                 std::move(running), std::move(success), std::move(work))) {
        restore_operation_priority();
        append_log(L"Could not start operation: another operation is already running.");
        operation_window_.close();
        set_busy(false);
        set_status(L"Another operation is already running.");
        on_navigate_refresh();
    } else {
        operation_window_.set_progress_source(operation_runner_.control());
    }
}

std::optional<std::uint64_t> MainWindow::parse_volume_size(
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

void MainWindow::on_compress() {
    if (inputs_.empty()) {
        show_app_message(L"Add at least one file or folder first.",
                         axiom::gui::MessageDialogIcon::information);
        return;
    }

    const auto archive = pending_archive_path_;
    if (archive.empty()) {
        show_app_message(L"Choose an output archive path.",
                         axiom::gui::MessageDialogIcon::information);
        return;
    }
    const auto output_format = pending_archive_format_;
    if (output_format != axiom::ArchiveFormat::axar &&
        output_format != axiom::ArchiveFormat::zip) {
        show_app_message(L"Choose a supported archive format (.axar or .zip).",
                         axiom::gui::MessageDialogIcon::warning,
                         L"Archive format");
        return;
    }
    // Creation/update support is a provider property, not an archive query.
    // Do not parse an existing target on the UI thread merely to enable OK.
    const bool provider_can_write = output_format == axiom::ArchiveFormat::axar ||
                                    output_format == axiom::ArchiveFormat::zip;
    if (!provider_can_write &&
        pending_archive_features_.update_mode == axiom::gui::ArchiveUpdateMode::create_new) {
        show_app_message(
            L"This format is read-only in Axiom. Create .axar or .zip archives instead.",
            axiom::gui::MessageDialogIcon::warning,
            L"Archive format");
        return;
    }
    if (!provider_can_write &&
        pending_archive_features_.update_mode != axiom::gui::ArchiveUpdateMode::create_new) {
        show_app_message(L"This archive format is read-only and cannot be updated.",
                         axiom::gui::MessageDialogIcon::warning,
                         L"Archive format");
        return;
    }

    const auto inputs = inputs_;
    const auto mapped_inputs = mapped_inputs_;
    auto options = compression_options();
    const auto mode = pending_archive_features_.update_mode;
    const std::string snapshot_name = pending_snapshot_name_;
    if (!snapshot_name.empty() &&
        (output_format != axiom::ArchiveFormat::axar ||
         mode != axiom::gui::ArchiveUpdateMode::create_new ||
         !mapped_inputs.empty())) {
        show_app_message(
            L"Snapshot repositories must be created as a new AXAR archive from "
            L"ordinary file or folder inputs.",
            axiom::gui::MessageDialogIcon::warning,
            L"Create snapshot repository");
        return;
    }
    axiom::gui::apply_input_patterns(pending_archive_features_, options);
    axiom::gui::apply_content_dedup_options(
        pending_archive_features_,
        output_format == axiom::ArchiveFormat::axar &&
            mode == axiom::gui::ArchiveUpdateMode::create_new,
        options);
    options.skip_unreadable_files =
        mode == axiom::gui::ArchiveUpdateMode::create_new && snapshot_name.empty();
    options.encrypt_header = pending_archive_features_.encrypt_names;
    options.recovery_percent = static_cast<unsigned>(
        std::clamp(pending_archive_features_.recovery_percent, 0, 100));
    options.password = pending_archive_features_.encrypt_data
        ? utf8(pending_archive_features_.password)
        : std::string{};
    const auto volume_size = parse_volume_size(
        pending_archive_features_.volume_size, pending_archive_features_.volume_unit);
    if (!volume_size) {
        show_app_message(L"Enter a valid positive split-volume size, or leave it blank.",
                         axiom::gui::MessageDialogIcon::warning,
                         L"Recovery and volumes");
        return;
    }
    const bool split_after = *volume_size != 0;
    const bool recovery_volumes = pending_archive_features_.create_recovery_volumes;
    if (recovery_volumes && !split_after) {
        show_app_message(L"Set a split-volume size before enabling recovery volumes.",
                         axiom::gui::MessageDialogIcon::warning,
                         L"Recovery and volumes");
        return;
    }
    const std::string comment = utf8(pending_archive_features_.comment);
    const bool set_comment = mode != axiom::gui::ArchiveUpdateMode::create_new ||
                             !comment.empty();
    const bool repack_after = pending_archive_features_.repack_after_update &&
                              mode != axiom::gui::ArchiveUpdateMode::create_new;
    const bool lock_after = pending_archive_features_.lock_archive;
    const bool sign_after = pending_archive_features_.sign_archive;
    const bool create_sfx_after = pending_archive_features_.create_sfx;
    if (!snapshot_name.empty() &&
        (split_after || recovery_volumes || lock_after || sign_after ||
         create_sfx_after)) {
        show_app_message(
            L"Snapshot repositories must remain appendable. Split volumes, recovery "
            L"volumes, locking, signing, and SFX output are unavailable during creation.",
            axiom::gui::MessageDialogIcon::warning,
            L"Create snapshot repository");
        return;
    }
    const bool native_archive = output_format == axiom::ArchiveFormat::axar;
    const bool zip_archive = output_format == axiom::ArchiveFormat::zip;
    if (!native_archive &&
        ((!zip_archive && pending_archive_features_.encrypt_data) ||
         pending_archive_features_.encrypt_names ||
         !pending_archive_features_.comment.empty() ||
         pending_archive_features_.lock_archive ||
         pending_archive_features_.repack_after_update ||
         pending_archive_features_.recovery_percent != 0 ||
         (!zip_archive && !pending_archive_features_.volume_size.empty()) ||
         pending_archive_features_.create_recovery_volumes ||
         pending_archive_features_.sign_archive ||
         (!zip_archive && pending_archive_features_.create_sfx))) {
        show_app_message(
            L"The selected archive format does not support one or more Axiom-only "
            L"options. ZIP supports data encryption, split volumes, and SFX; choose Axiom "
            L"format for encrypted names, recovery, signing, comments, or locking.",
            axiom::gui::MessageDialogIcon::warning,
            L"Archive format");
        return;
    }
    if (create_sfx_after && split_after) {
        show_app_message(L"Self-extracting archives and split volumes are separate output "
                         L"modes. Disable one of them.",
                         axiom::gui::MessageDialogIcon::warning,
                         L"Archive output");
        return;
    }
    fs::path sfx_output = pending_archive_features_.sfx_destination;
    if (create_sfx_after && sfx_output.empty()) {
        sfx_output = archive;
        sfx_output.replace_extension(L".exe");
    }
    const fs::path final_output = create_sfx_after ? sfx_output : archive;
    if (output_collides_with_input(final_output, inputs)) {
        show_app_message(
            L"The output conflicts with the selected input:\n\n" +
                final_output.wstring() +
                L"\n\nThe output cannot replace a selected input or be placed inside a selected source folder. Choose a different name or folder.",
            axiom::gui::MessageDialogIcon::warning,
            L"Archive output");
        return;
    }
    if (application_options_.confirm_overwrite &&
        mode == axiom::gui::ArchiveUpdateMode::create_new) {
        std::error_code exists_error;
        const fs::path output_path = final_output;
        if (!output_path.empty() && fs::exists(output_path, exists_error)) {
            if (show_app_message(
                    L"Replace the existing output file?\n\n" + output_path.wstring(),
                    axiom::gui::MessageDialogIcon::warning,
                    L"Overwrite output",
                    axiom::gui::MessageDialogButtons::yes_no,
                    IDNO) != IDYES) {
                return;
            }
        }
    }
    axiom::ArchiveSigningKey signing_key;
    if (sign_after) {
        std::ifstream key_file(pending_archive_features_.signing_key, std::ios::binary);
        if (!key_file ||
            !key_file.read(reinterpret_cast<char*>(signing_key.secret_key.data()),
                           static_cast<std::streamsize>(signing_key.secret_key.size())) ||
            key_file.peek() != std::char_traits<char>::eof()) {
            show_app_message(L"Choose a valid 64-byte Axiom signing key.",
                             axiom::gui::MessageDialogIcon::error,
                             L"Sign archive");
            return;
        }
        std::copy_n(signing_key.secret_key.begin() + 32,
                    signing_key.public_key.size(), signing_key.public_key.begin());
    }
    secure_clear(pending_archive_features_.password);

    std::wstring running = L"Compressing...";
    std::wstring success = L"Archive created: " + archive.wstring();
    if (!snapshot_name.empty()) {
        running = L"Creating snapshot repository...";
        success = L"Snapshot repository created: " + archive.wstring();
    }
    switch (mode) {
        case axiom::gui::ArchiveUpdateMode::add_or_replace:
            running = L"Adding to archive...";
            success = L"Archive updated: " + archive.wstring();
            break;
        case axiom::gui::ArchiveUpdateMode::update_newer:
            running = L"Updating archive...";
            success = L"Archive updated: " + archive.wstring();
            break;
        case axiom::gui::ArchiveUpdateMode::fresh_existing:
            running = L"Freshening archive...";
            success = L"Archive freshened: " + archive.wstring();
            break;
        case axiom::gui::ArchiveUpdateMode::synchronize:
            running = L"Synchronizing archive...";
            success = L"Archive synchronized: " + archive.wstring();
            break;
        default:
            break;
    }
    if (create_sfx_after) {
        if (mode == axiom::gui::ArchiveUpdateMode::create_new) {
            running = L"Creating self-extracting archive...";
        }
        success = L"Self-extracting archive created: " + sfx_output.wstring();
    } else if (split_after) {
        running = L"Creating split archive volumes...";
        success = L"Split archive volumes created beside: " + archive.wstring();
    }
    operation_archive_output_ = archive;
    // The SFX options authored on the dialog become the configuration embedded
    // in the generated executable.
    const auto sfx_config = axiom::sfx::encode_sfx_config(
        axiom::gui::sfx_config_from_features(pending_archive_features_));
    const auto sfx_tier =
        axiom::gui::sfx_stub_tier_from_features(pending_archive_features_);
    pending_snapshot_name_.clear();
    const bool test_after = pending_archive_features_.test_after;
    std::vector<fs::path> delete_after;
    if (pending_archive_features_.delete_sources) {
        if (mapped_inputs.empty()) {
            delete_after = inputs;
        } else {
            for (const auto& input : mapped_inputs) delete_after.push_back(input.source);
        }
    }
    std::vector<fs::path> separate;
    if (mapped_inputs.empty() &&
        separate_archives_wanted(pending_archive_features_, inputs.size(),
                                 !snapshot_name.empty())) {
        separate = separate_archive_paths(inputs, archive.parent_path(),
                                          archive.extension().wstring());
        success = L"Created " + std::to_wstring(separate.size()) + L" archives in: " +
                  archive.parent_path().wstring();
    }
    start_operation(std::move(running), std::move(success),
                    [inputs, mapped_inputs, archive, options, mode, comment, set_comment,
                     test_after, delete_after, separate,
                     repack_after, lock_after, sign_after, signing_key,
                     create_sfx_after, sfx_output, split_after, sfx_config, sfx_tier,
                     snapshot_name, volume_size = *volume_size, recovery_volumes](
                        std::shared_ptr<axiom::OperationControl> operation) mutable {
                        auto run_options = options;
                        run_options.operation = operation;
                        if (!separate.empty()) {
                            create_separate_archives(inputs, separate, run_options, comment,
                                                     set_comment,
                                                     sign_after ? &signing_key : nullptr,
                                                     lock_after, test_after,
                                                     !delete_after.empty());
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
                            bool native_sync_finalized = false;
                            switch (mode) {
                                case axiom::gui::ArchiveUpdateMode::add_or_replace:
                                    if (mapped_inputs.empty()) {
                                        provider->add(inputs, archive, run_options);
                                    } else {
                                        provider->add_mapped(mapped_inputs, archive, run_options);
                                    }
                                    break;
                                case axiom::gui::ArchiveUpdateMode::update_newer:
                                    if (mapped_inputs.empty()) {
                                        provider->update(inputs, archive, run_options, false);
                                    } else {
                                        provider->update_mapped(
                                            mapped_inputs, archive, run_options, false);
                                    }
                                    break;
                                case axiom::gui::ArchiveUpdateMode::fresh_existing:
                                    if (mapped_inputs.empty()) {
                                        provider->update(inputs, archive, run_options, true);
                                    } else {
                                        provider->update_mapped(
                                            mapped_inputs, archive, run_options, true);
                                    }
                                    break;
                                case axiom::gui::ArchiveUpdateMode::synchronize:
                                    if (provider->info().native && !repack_after) {
                                        axiom::ArchiveSyncFinalization finalization;
                                        if (set_comment) finalization.comment = comment;
                                        finalization.lock_archive = lock_after;
                                        finalization.signing_key =
                                            sign_after ? &signing_key : nullptr;
                                        if (mapped_inputs.empty()) {
                                            axiom::sync_archive(
                                                inputs, archive, run_options, finalization);
                                        } else {
                                            axiom::sync_archive(
                                                mapped_inputs, archive, run_options,
                                                finalization);
                                        }
                                        native_sync_finalized = true;
                                    } else {
                                        if (mapped_inputs.empty()) {
                                            provider->sync(inputs, archive, run_options);
                                        } else {
                                            provider->sync_mapped(
                                                mapped_inputs, archive, run_options);
                                        }
                                    }
                                    break;
                                default:
                                    if (!snapshot_name.empty()) {
                                        axiom::create_snapshot_archive(
                                            inputs, archive, snapshot_name, run_options);
                                    } else if (provider->info().format ==
                                            axiom::ArchiveFormat::zip && split_after) {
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
                            if (provider->info().native && repack_after) {
                                axiom::repack_archive(archive, run_options);
                            }
                            if (provider->info().native &&
                                !native_sync_finalized &&
                                (set_comment || sign_after || lock_after)) {
                                axiom::ArchiveSyncFinalization finalization;
                                if (set_comment) finalization.comment = comment;
                                finalization.lock_archive = lock_after;
                                finalization.signing_key =
                                    sign_after ? &signing_key : nullptr;
                                axiom::finalize_archive_metadata(
                                    archive, finalization, run_options);
                            }
                            if (provider->info().native && sign_after) {
                                SecureZeroMemory(signing_key.secret_key.data(),
                                                 signing_key.secret_key.size());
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
                            } else if (provider->info().format ==
                                           axiom::ArchiveFormat::zip && split_after &&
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
                                    std::span<const std::uint8_t>(sfx_config),
                                    sfx_tier);
                                std::error_code remove_error;
                                if (!fs::remove(archive, remove_error) && remove_error) {
                                    std::error_code cleanup_error;
                                    fs::remove(sfx_output, cleanup_error);
                                    throw fs::filesystem_error(
                                        "could not remove the intermediate SFX archive",
                                        archive, remove_error);
                                }
                            }
                            recycle_archived_sources(delete_after, run_options, *operation);
                        } catch (...) {
                            if (sign_after) {
                                SecureZeroMemory(signing_key.secret_key.data(),
                                                 signing_key.secret_key.size());
                            }
                            if (create_sfx_after &&
                                mode == axiom::gui::ArchiveUpdateMode::create_new) {
                                std::error_code cleanup_error;
                                fs::remove(archive, cleanup_error);
                            }
                            throw;
                        }
                    });
}

fs::path MainWindow::current_executable_path() const {
    std::wstring buffer(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, buffer.data(),
                                            static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) return {};
    buffer.resize(length);
    return fs::path(std::move(buffer));
}

void MainWindow::on_create_sfx() {
    const auto archive = active_archive_path();
    if (!archive || busy_) return;
    fs::path output = *archive;
    output.replace_extension(L".exe");
    if (show_app_message(L"Create this self-extracting archive?\n\n" + output.wstring(),
                         axiom::gui::MessageDialogIcon::question, L"Create SFX",
                         axiom::gui::MessageDialogButtons::yes_no, IDYES) != IDYES) {
        return;
    }
    const std::size_t io_buffer_size = configured_io_buffer_size(application_options_);
    operation_archive_output_.clear();
    start_operation(L"Creating self-extracting archive...",
                    L"Self-extracting archive created: " + output.wstring(),
                    [archive = *archive, output, io_buffer_size](
                        std::shared_ptr<axiom::OperationControl> operation) {
                        axiom::sfx::create_from_module_file(
                            GetModuleHandleW(nullptr), archive, output, operation,
                            io_buffer_size);
                    });
}

void MainWindow::on_verify_archive_signature() {
    const auto archive = active_archive_path();
    if (!archive) return;
    std::string password;
    if (active_archive_capabilities().encrypted) {
        std::wstring entered;
        if (!axiom::gui::show_archive_password_dialog(hwnd_, entered)) return;
        password = utf8(entered);
        secure_clear(entered);
    }
    const auto path = *archive;
    begin_background_ui_task(L"Verifying archive signature...",
        [this, path, password = std::move(password)]() mutable {
        const auto info = axiom::verify_archive_signature(path, password);
        secure_clear(password);
        return [this, info] {
            if (!info.present) {
                show_app_message(L"This archive is not signed.",
                                 axiom::gui::MessageDialogIcon::information,
                                 L"Verify signature");
                return;
            }
            const bool trusted = signature_key_is_trusted(info);
        std::wstringstream fingerprint;
        fingerprint << std::hex << std::setfill(L'0');
        for (std::size_t index = 0; index < 8; ++index) {
            fingerprint << std::setw(2) << static_cast<unsigned>(info.public_key[index]);
            if (index == 3) fingerprint << L'-';
        }
        show_app_message(
            std::wstring(info.valid ? L"The archive signature is valid."
                                    : L"The archive signature is invalid.") +
                L"\n\nSigner fingerprint: " + fingerprint.str() +
                (info.valid && !application_options_.trusted_keys_folder.empty()
                     ? (trusted ? L"\nTrusted key: yes" : L"\nTrusted key: no")
                     : L""),
            info.valid && trusted ? axiom::gui::MessageDialogIcon::information
                                  : axiom::gui::MessageDialogIcon::error,
            L"Verify signature");
        };
    });
}

void MainWindow::on_extract() {
    std::vector<fs::path> selected_archives = selected_filesystem_archives();
    if (selected_archives.size() > 1) {
        on_extract_multiple(std::move(selected_archives));
        return;
    }
    const auto archive = active_archive_path();
    if (!archive) {
        show_app_message(L"Open or select a supported archive first.",
                         axiom::gui::MessageDialogIcon::information);
        return;
    }
    const auto* provider = active_archive_provider();
    if (provider == nullptr) {
        pending_archive_command_ = PendingArchiveCommand{kExtract, *archive};
        queue_selected_archive_capability_probe(*archive);
        set_status(L"Analyzing archive before extraction...");
        return;
    }
    axiom::gui::ExtractArchiveDialogOptions dialog_options;
    dialog_options.thread_count = application_options_.default_thread_count;
    if (application_options_.extract_destination_mode == 1 &&
        !persisted_settings_.last_extract_destination_folder.empty()) {
        dialog_options.destination =
            fs::path(persisted_settings_.last_extract_destination_folder) / archive->stem();
    } else if (application_options_.extract_destination_mode == 2 &&
        !application_options_.extract_destination_folder.empty()) {
        dialog_options.destination =
            fs::path(application_options_.extract_destination_folder) / archive->stem();
    } else {
        dialog_options.destination = archive->parent_path() / archive->stem();
    }
    auto capabilities = active_archive_capabilities();
    // Encrypted providers commonly advertise extraction only after a password
    // is supplied. Do not reject them before the password dialog has had a
    // chance to unlock the dynamic capability set.
    if (!capabilities.extract && !capabilities.encrypted) {
        show_app_message(L"This archive format does not support extraction.",
                         axiom::gui::MessageDialogIcon::information,
                         L"Extract archive");
        return;
    }
    dialog_options.feature_availability =
        feature_availability_from_capabilities(capabilities);
    dialog_options.features.verify_signature = application_options_.verify_signatures;
    const bool encrypted = capabilities.encrypted;
    dialog_options.feature_availability.encryption = encrypted;
    // Browsing inside this archive, the selected items and the folder on
    // screen can be extracted on their own.
    std::vector<std::string> selected_entries;
    std::string current_folder;
    if (history_.current().kind == axiom::gui::BrowserLocationKind::archive &&
        same_filesystem_path(history_.current().archive_path, *archive)) {
        selected_entries = selected_archive_paths();
        current_folder = history_.current().archive_directory;
        while (!current_folder.empty() && current_folder.back() == '/') current_folder.pop_back();
        while (!current_folder.empty() && current_folder.front() == '/') {
            current_folder.erase(current_folder.begin());
        }
        dialog_options.selected_count = selected_entries.size();
        dialog_options.current_folder = widen(current_folder);
        if (!selected_entries.empty()) {
            dialog_options.scope = axiom::gui::ExtractArchiveDialogOptions::Scope::selected;
        }
    }
    if (!axiom::gui::show_extract_archive_dialog(hwnd_, *archive, dialog_options)) return;
    if (dialog_options.destination.has_parent_path()) {
        persisted_settings_.last_extract_destination_folder =
            dialog_options.destination.parent_path().wstring();
        save_current_settings();
    }

    if (encrypted && dialog_options.features.password.empty() &&
        !axiom::gui::show_archive_password_dialog(
            hwnd_, dialog_options.features.password)) {
        return;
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

    std::vector<std::string> entries;
    std::string relative_to;
    if (dialog_options.scope == axiom::gui::ExtractArchiveDialogOptions::Scope::selected) {
        entries = std::move(selected_entries);
        relative_to = current_folder;
    } else if (dialog_options.scope ==
               axiom::gui::ExtractArchiveDialogOptions::Scope::current_folder) {
        relative_to = current_folder;
    }
    const bool delete_archive = dialog_options.delete_archive;

    operation_archive_output_ = attempt_recovery ? *archive : fs::path{};
    start_operation(L"Extracting...",
                    L"Extracted to: " + dialog_options.destination.wstring(),
                    [archive = *archive, provider, output = dialog_options.destination, options,
                     attempt_recovery, verify_signature, trusted_keys_folder,
                     entries = std::move(entries), relative_to = std::move(relative_to),
                     delete_archive](
                        std::shared_ptr<axiom::OperationControl> operation) mutable {
                        auto run_options = options;
                        run_options.operation = operation;
                        const auto capabilities =
                            provider->capabilities(archive, run_options.password);
                        if (verify_signature && capabilities.authenticity) {
                            check_archive_signature(archive, run_options.password,
                                                    trusted_keys_folder);
                        }
                        extract_archive_part(provider, archive, entries, relative_to, output,
                                             run_options, attempt_recovery,
                                             capabilities.recovery_records);
                        if (delete_archive && !move_to_recycle_bin(archive_volume_files(archive))) {
                            operation->add_warning(
                                {axiom::core::path_to_utf8(archive),
                                 "was extracted but could not be moved to the Recycle Bin"});
                        }
                    });
}

void MainWindow::on_extract_multiple(std::vector<fs::path> archives) {
    if (busy_ || archives.size() < 2) return;
    set_busy(true);
    begin_background_ui_task(
        L"Analyzing selected archives...",
        [archives = std::move(archives), this]() mutable {
            std::vector<fs::path> canonical_archives;
            canonical_archives.reserve(archives.size());
            for (fs::path archive : archives) {
                if (axiom::is_axiom_archive_volume(archive)) {
                    archive = axiom::archive_volume_primary_path(archive);
                } else if (auto primary = named_split_primary(archive)) {
                    archive = std::move(*primary);
                } else {
                    const std::wstring extension = archive.extension().wstring();
                    if (extension.size() >= 3 &&
                        (extension[1] == L'z' || extension[1] == L'Z') &&
                        std::all_of(extension.begin() + 2, extension.end(),
                                    [](wchar_t ch) { return std::iswdigit(ch) != 0; })) {
                        fs::path final_volume = archive;
                        final_volume.replace_extension(L".zip");
                        std::error_code exists_error;
                        if (fs::exists(final_volume, exists_error)) {
                            archive = std::move(final_volume);
                        }
                    }
                }
                if (std::none_of(canonical_archives.begin(), canonical_archives.end(),
                                 [&archive](const fs::path& existing) {
                                     return same_filesystem_path(existing, archive);
                                 })) {
                    canonical_archives.push_back(std::move(archive));
                }
            }
            archives = std::move(canonical_archives);
            std::vector<const axiom::ArchiveProvider*> providers;
            std::vector<ArchiveCapabilities> capabilities;
            std::wstring error;
            providers.reserve(archives.size());
            capabilities.reserve(archives.size());
            for (const fs::path& archive : archives) {
                try {
                    const auto* provider = axiom::archive_provider_for_path(archive);
                    if (provider == nullptr) {
                        error = L"Axiom does not recognize this selected archive:\n\n" +
                                archive.wstring();
                        break;
                    }
                    const ArchiveCapabilities probed = provider->capabilities(archive);
                    if (!probed.extract && !probed.encrypted) {
                        error = L"This selected archive cannot be extracted:\n\n" +
                                archive.wstring();
                        break;
                    }
                    providers.push_back(provider);
                    capabilities.push_back(probed);
                } catch (const std::exception& caught) {
                    error = L"Axiom could not inspect this selected archive:\n\n" +
                            archive.wstring() + L"\n\n" + widen(caught.what());
                    break;
                } catch (...) {
                    error = L"Axiom could not inspect this selected archive:\n\n" +
                            archive.wstring();
                    break;
                }
            }
            return [this, archives = std::move(archives),
                    providers = std::move(providers),
                    capabilities = std::move(capabilities),
                    error = std::move(error)]() mutable {
                set_busy(false);
                if (!error.empty()) {
                    show_app_message(error, MessageDialogIcon::warning,
                                     L"Extract selected archives");
                    return;
                }
                on_extract_multiple_ready(
                    std::move(archives), std::move(providers),
                    std::move(capabilities));
            };
        });
}

void MainWindow::on_extract_multiple_ready(
    std::vector<fs::path> archives,
    std::vector<const axiom::ArchiveProvider*> providers,
    std::vector<ArchiveCapabilities> capabilities) {
    if (busy_ || archives.empty() || providers.size() != archives.size() ||
        capabilities.size() != archives.size()) {
        return;
    }
    struct BatchItem {
        fs::path archive;
        const axiom::ArchiveProvider* provider = nullptr;
        std::string password;
    };
    std::vector<BatchItem> items;
    items.reserve(archives.size());
    const auto clear_batch_passwords = [&items] {
        for (auto& item : items) secure_clear(item.password);
    };
    for (std::size_t index = 0; index < archives.size(); ++index) {
        const fs::path& archive = archives[index];
        std::string password;
        if (capabilities[index].encrypted) {
            if (show_app_message(
                    L"Enter the password for:\n\n" + archive.filename().wstring(),
                    MessageDialogIcon::information,
                    L"Encrypted archive",
                    MessageDialogButtons::ok_cancel,
                    IDOK) != IDOK) {
                clear_batch_passwords();
                return;
            }
            std::wstring entered;
            if (!show_archive_password_dialog(hwnd_, entered)) {
                clear_batch_passwords();
                return;
            }
            password = utf8(entered);
            secure_clear(entered);
        }
        try {
            items.push_back({archive, providers[index], std::move(password)});
        } catch (...) {
            secure_clear(password);
            clear_batch_passwords();
            show_app_message(L"Axiom could not prepare the selected archive batch.",
                             MessageDialogIcon::error, L"Extract selected archives");
            return;
        }
    }

    ExtractArchiveDialogOptions dialog_options;
    dialog_options.thread_count = application_options_.default_thread_count;
    if (application_options_.extract_destination_mode == 1 &&
        !persisted_settings_.last_extract_destination_folder.empty()) {
        dialog_options.destination = persisted_settings_.last_extract_destination_folder;
    } else if (application_options_.extract_destination_mode == 2 &&
               !application_options_.extract_destination_folder.empty()) {
        dialog_options.destination = application_options_.extract_destination_folder;
    } else {
        dialog_options.destination = archives.front().parent_path();
    }
    const fs::path dialog_label(
        std::to_wstring(archives.size()) + L" selected archives (one folder each)");
    if (!show_extract_archive_dialog(hwnd_, dialog_label, dialog_options)) {
        clear_batch_passwords();
        return;
    }
    persisted_settings_.last_extract_destination_folder =
        dialog_options.destination.wstring();
    save_current_settings();

    const std::vector<fs::path> destinations =
        batch_extraction_destinations(dialog_options.destination, archives);
    if (!dialog_options.overwrite) {
        const auto collision = std::find_if(
            destinations.begin(), destinations.end(), [](const fs::path& destination) {
                std::error_code error;
                return fs::exists(destination, error);
            });
        if (collision != destinations.end()) {
            clear_batch_passwords();
            show_app_message(
                L"A destination folder already exists:\n\n" + collision->wstring() +
                    L"\n\nChoose another root folder or enable overwrite.",
                MessageDialogIcon::warning, L"Extract selected archives");
            return;
        }
    }

    ExtractOptions common_options;
    common_options.thread_count = dialog_options.thread_count;
    common_options.io_buffer_size = configured_io_buffer_size(application_options_);
    common_options.mark_of_the_web = configured_mark_of_the_web(application_options_);
    common_options.restore_mtime = dialog_options.restore_mtime;
    common_options.overwrite = dialog_options.overwrite
        ? ExtractOptions::Overwrite::overwrite
        : ExtractOptions::Overwrite::fail;
    const std::size_t count = items.size();
    operation_archive_output_.clear();
    start_operation(
        L"Extracting selected archives...",
        quote_count(count, L"archive extracted.", L"archives extracted."),
        [items = std::move(items), destinations, common_options](
            std::shared_ptr<OperationControl> operation) mutable {
            const auto phase_count = static_cast<std::uint32_t>(std::min<std::size_t>(
                items.size(), std::numeric_limits<std::uint32_t>::max()));
            for (std::size_t index = 0; index < items.size(); ++index) {
                operation->checkpoint();
                operation->set_progress_phase(
                    static_cast<std::uint32_t>(std::min<std::size_t>(
                        index, std::numeric_limits<std::uint32_t>::max() - 1)),
                    phase_count);
                auto options = common_options;
                options.password = std::move(items[index].password);
                options.operation = operation;
                try {
                    items[index].provider->extract_all(
                        items[index].archive, destinations[index], options);
                } catch (...) {
                    secure_clear(options.password);
                    for (auto& item : items) secure_clear(item.password);
                    throw;
                }
                secure_clear(options.password);
            }
            operation->set_progress_phase(0, 0);
        });
}

void MainWindow::on_test() {
    std::vector<fs::path> selected_archives = selected_filesystem_archives();
    if (selected_archives.size() > 1) {
        on_test_multiple(std::move(selected_archives));
        return;
    }
    const auto archive = active_archive_path();
    if (!archive) {
        show_app_message(L"Open or select a supported archive first.",
                         axiom::gui::MessageDialogIcon::information);
        return;
    }
    const auto* provider = active_archive_provider();
    if (provider == nullptr) {
        pending_archive_command_ = PendingArchiveCommand{kTest, *archive};
        queue_selected_archive_capability_probe(*archive);
        set_status(L"Analyzing archive before integrity test...");
        return;
    }

    axiom::DecompressionOptions options;
    options.thread_count = application_options_.default_thread_count;
    options.io_buffer_size = configured_io_buffer_size(application_options_);
    const auto known_capabilities = active_archive_capabilities();
    if (known_capabilities.encrypted) {
        std::wstring password;
        if (!axiom::gui::show_archive_password_dialog(hwnd_, password)) return;
        options.password = utf8(password);
        secure_clear(password);
    }
    operation_archive_output_ = *archive;
    start_operation(L"Testing archive...",
                    L"Archive integrity test passed.",
                    [archive = *archive, provider, options](
                        std::shared_ptr<axiom::OperationControl> operation) mutable {
                        auto run_options = options;
                        run_options.operation = operation;
                        const auto capabilities =
                            provider->capabilities(archive, run_options.password);
                        try {
                            provider->test(archive, run_options);
                        } catch (const axiom::FormatError&) {
                            if (!capabilities.recovery_records ||
                                !axiom::repair_archive(archive, operation)) {
                                throw;
                            }
                            provider->test(archive, run_options);
                        }
                    });
}

// Several archives selected in a folder: each is tested in turn in one
// operation, and the result lists the ones that failed.
void MainWindow::on_test_multiple(std::vector<fs::path> archives) {
    if (busy_) return;
    archives = batch_archives(archives);
    if (archives.empty()) return;
    set_busy(true);
    begin_background_ui_task(
        L"Analyzing selected archives...",
        [this, archives = std::move(archives)]() mutable {
            struct Probe {
                fs::path archive;
                const axiom::ArchiveProvider* provider = nullptr;
                bool encrypted = false;
                std::wstring error;
            };
            std::vector<Probe> probes;
            for (const auto& archive : archives) {
                Probe probe{archive};
                try {
                    probe.provider = axiom::archive_provider_for_path(archive);
                    if (probe.provider == nullptr) {
                        probe.error = L"not an archive Axiom can read";
                    } else {
                        probe.encrypted = probe.provider->capabilities(archive).encrypted;
                    }
                } catch (const std::exception& error) {
                    probe.error = widen(error.what());
                }
                probes.push_back(std::move(probe));
            }
            return [this, probes = std::move(probes)]() mutable {
                set_busy(false);
                const bool any_encrypted = std::any_of(
                    probes.begin(), probes.end(), [](const Probe& probe) { return probe.encrypted; });
                std::string password;
                if (any_encrypted) {
                    std::wstring typed;
                    if (!axiom::gui::show_archive_password_dialog(hwnd_, typed)) return;
                    password = utf8(typed);
                    secure_clear(typed);
                }
                axiom::DecompressionOptions options;
                options.thread_count = application_options_.default_thread_count;
                options.io_buffer_size = configured_io_buffer_size(application_options_);
                const std::size_t count = probes.size();
                start_operation(
                    L"Testing " + std::to_wstring(count) + L" archives...",
                    L"All " + std::to_wstring(count) + L" archives passed their integrity test.",
                    [probes = std::move(probes), options, password = std::move(password)](
                        std::shared_ptr<axiom::OperationControl> operation) mutable {
                        std::vector<std::string> failures;
                        for (const auto& probe : probes) {
                            operation->checkpoint();
                            const std::string name =
                                axiom::core::path_to_utf8(probe.archive.filename());
                            if (!probe.error.empty()) {
                                failures.push_back(name + ": " + utf8(probe.error));
                                continue;
                            }
                            auto run_options = options;
                            run_options.operation = operation;
                            if (probe.encrypted) run_options.password = password;
                            try {
                                probe.provider->test(probe.archive, run_options);
                            } catch (const axiom::OperationCancelled&) {
                                throw;
                            } catch (const std::exception& error) {
                                failures.push_back(name + ": " + error.what());
                            }
                        }
                        secure_clear(password);
                        if (failures.empty()) return;
                        std::string message = std::to_string(failures.size()) + " of " +
                                              std::to_string(probes.size()) +
                                              " archives failed their integrity test:";
                        for (std::size_t index = 0; index < failures.size() && index < 12; ++index) {
                            message += "\n" + failures[index];
                        }
                        if (failures.size() > 12) {
                            message += "\n...and " + std::to_string(failures.size() - 12) + " more.";
                        }
                        throw std::runtime_error(message);
                    });
            };
        });
}

void MainWindow::on_operation_done(LPARAM lparam) {
    std::unique_ptr<axiom::gui::OperationResult> result(
        reinterpret_cast<axiom::gui::OperationResult*>(lparam));
    operation_runner_.finish();
    restore_operation_priority();
    operation_window_.close();
    set_busy(false);
    const bool archive_changed = !operation_archive_output_.empty();
    fs::path open_after = std::move(operation_open_after_);
    operation_archive_output_.clear();
    if (archive_changed) archive_catalog_.reset();
    append_log(std::wstring(result->ok ? L"Operation succeeded: "
                                       : result->cancelled ? L"Operation cancelled: "
                                                           : L"Operation failed: ") +
               result->message);
    set_status(result->message);
    std::error_code archive_gone_error;
    const bool archive_gone =
        history_.current().kind == axiom::gui::BrowserLocationKind::archive &&
        !fs::exists(history_.current().archive_path, archive_gone_error) &&
        !archive_gone_error;
    if (result->ok && !open_after.empty()) {
        navigate_to(axiom::gui::BrowserLocation::archive(std::move(open_after)));
    } else if (archive_gone) {
        // Deleted after extracting: show the folder it was in.
        archive_catalog_.reset();
        navigate_to(axiom::gui::BrowserLocation::filesystem(
            history_.current().archive_path.parent_path()));
    } else {
        on_navigate_refresh();
    }
    if (result->cancelled) {
        return;
    }
    show_app_message(
        result->message,
        result->ok && result->has_warnings
            ? axiom::gui::MessageDialogIcon::warning
            : result->ok ? axiom::gui::MessageDialogIcon::information
                         : axiom::gui::MessageDialogIcon::error,
        result->ok && result->has_warnings
            ? L"Axiom warning" : result->ok ? L"Axiom" : L"Axiom error");
}

}  // namespace axiom::gui
