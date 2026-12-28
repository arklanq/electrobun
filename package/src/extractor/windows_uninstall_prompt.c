#define COBJMACROS
#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <propsys.h>
#include <propvarutil.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>

enum {
    ELECTROBUN_INSTALLER_CLOSE_BUTTON = 200,
};

enum {
    ELECTROBUN_INSTALLER_RUNNING = 0,
    ELECTROBUN_INSTALLER_SUCCEEDED = 1,
    ELECTROBUN_INSTALLER_FAILED = 2,
    ELECTROBUN_INSTALLER_CLOSING = 3,
};

/* Windows rendering adapter for the shared Zig install-progress state. The
   calling thread owns the opaque handle. Phase/progress updates are delivered
   synchronously to a Task Dialog on a dedicated UI thread. Complete publishes
   a terminal state and waits for Close; close joins the thread and frees it.
   No button may dismiss an in-progress install. */
typedef struct ElectrobunInstallerUi {
    HANDLE thread;
    HANDLE ready_event;
    PVOID volatile window;
    volatile LONG start_state;
    volatile LONG terminal_state;
    HICON icon;
    int autoclose;
    wchar_t *window_title;
    wchar_t *install_instruction;
} ElectrobunInstallerUi;

static wchar_t *join_wide_strings(
    const wchar_t *prefix,
    const wchar_t *value,
    const wchar_t *suffix) {
    const size_t prefix_length = wcslen(prefix);
    const size_t value_length = wcslen(value);
    const size_t suffix_length = wcslen(suffix);
    size_t total_length;
    wchar_t *result;

    if (prefix_length > SIZE_MAX - value_length ||
        prefix_length + value_length > SIZE_MAX - suffix_length) {
        return NULL;
    }
    total_length = prefix_length + value_length + suffix_length;
    if (total_length > SIZE_MAX / sizeof(wchar_t) - 1) return NULL;
    result = (wchar_t *)HeapAlloc(
        GetProcessHeap(), 0, (total_length + 1) * sizeof(wchar_t));
    if (result == NULL) return NULL;
    memcpy(result, prefix, prefix_length * sizeof(wchar_t));
    memcpy(
        result + prefix_length,
        value,
        value_length * sizeof(wchar_t));
    memcpy(
        result + prefix_length + value_length,
        suffix,
        (suffix_length + 1) * sizeof(wchar_t));
    return result;
}

static int installer_ui_autoclose_enabled(void) {
    static const wchar_t variable_name[] =
        L"ELECTROBUN_INSTALLER_UI_AUTOCLOSE";
    wchar_t value[2] = {0, 0};
    const DWORD length = GetEnvironmentVariableW(
        variable_name, value, ARRAYSIZE(value));
    return length == 1 && value[0] == L'1';
}

static HWND installer_ui_window(ElectrobunInstallerUi *ui) {
    return (HWND)InterlockedCompareExchangePointer(
        &ui->window, NULL, NULL);
}

static void set_installer_progress_mode(HWND window, int marquee) {
    if (marquee) {
        SendMessageW(
            window, TDM_SET_MARQUEE_PROGRESS_BAR, (WPARAM)TRUE, 0);
        SendMessageW(
            window,
            TDM_SET_PROGRESS_BAR_MARQUEE,
            (WPARAM)TRUE,
            (LPARAM)30);
        return;
    }

    SendMessageW(
        window, TDM_SET_PROGRESS_BAR_MARQUEE, (WPARAM)FALSE, 0);
    SendMessageW(
        window, TDM_SET_MARQUEE_PROGRESS_BAR, (WPARAM)FALSE, 0);
    SendMessageW(
        window,
        TDM_SET_PROGRESS_BAR_RANGE,
        0,
        (LPARAM)MAKELPARAM(0, 100));
}

/* The application's own icon, which the build puts into this executable. */
static HICON program_icon(const wchar_t *path, int size) {
    HICON icon = NULL;
    if (SHDefExtractIconW(path, 0, 0, &icon, NULL, (UINT)size) != S_OK) {
        return NULL;
    }
    return icon;
}

static HICON application_icon(int size) {
    wchar_t path[MAX_PATH * 4];
    const DWORD length =
        GetModuleFileNameW(NULL, path, ARRAYSIZE(path));
    if (length == 0 || length == ARRAYSIZE(path)) return NULL;
    return program_icon(path, size);
}

static HRESULT CALLBACK installer_task_dialog_callback(
    HWND window,
    UINT notification,
    WPARAM wparam,
    LPARAM lparam,
    LONG_PTR callback_data) {
    ElectrobunInstallerUi *ui =
        (ElectrobunInstallerUi *)callback_data;
    (void)lparam;

    switch (notification) {
        case TDN_CREATED:
            InterlockedExchangePointer(&ui->window, window);
            SendMessageW(
                window,
                WM_SETICON,
                (WPARAM)ICON_SMALL,
                (LPARAM)application_icon(
                    GetSystemMetricsForDpi(
                        SM_CXSMICON, GetDpiForWindow(window))));
            SendMessageW(
                window,
                WM_SETICON,
                (WPARAM)ICON_BIG,
                (LPARAM)ui->icon);
            SendMessageW(
                window,
                TDM_ENABLE_BUTTON,
                (WPARAM)ELECTROBUN_INSTALLER_CLOSE_BUTTON,
                (LPARAM)FALSE);
            set_installer_progress_mode(window, 1);
            InterlockedExchange(&ui->start_state, 1);
            SetEvent(ui->ready_event);
            return S_OK;
        case TDN_BUTTON_CLICKED:
            if ((int)wparam == ELECTROBUN_INSTALLER_CLOSE_BUTTON) {
                const LONG state = InterlockedCompareExchange(
                    &ui->terminal_state,
                    ELECTROBUN_INSTALLER_RUNNING,
                    ELECTROBUN_INSTALLER_RUNNING);
                /* TaskDialog keeps the dialog open for S_FALSE and closes it
                   for S_OK. Keep it alive even if a synthetic click reaches
                   its disabled button while an installation is still running. */
                return state == ELECTROBUN_INSTALLER_RUNNING
                    ? S_FALSE
                    : S_OK;
            }
            return S_FALSE;
        case TDN_DESTROYED:
            InterlockedExchangePointer(&ui->window, NULL);
            return S_OK;
        default:
            return S_OK;
    }
}

static DWORD WINAPI installer_ui_thread(LPVOID parameter) {
    static const wchar_t initial_content[] = L"Przygotowujemy instalację…";
    static const TASKDIALOG_BUTTON close_button = {
        ELECTROBUN_INSTALLER_CLOSE_BUTTON,
        L"Zamknij",
    };
    ElectrobunInstallerUi *ui = (ElectrobunInstallerUi *)parameter;
    INITCOMMONCONTROLSEX controls = {
        sizeof(controls),
        ICC_PROGRESS_CLASS,
    };
    TASKDIALOGCONFIG config = {0};
    int pressed_button = 0;
    HRESULT result;

    InitCommonControlsEx(&controls);
    config.cbSize = sizeof(config);
    config.hInstance = GetModuleHandleW(NULL);
    config.dwFlags =
        TDF_SHOW_MARQUEE_PROGRESS_BAR |
        TDF_CAN_BE_MINIMIZED |
        TDF_SIZE_TO_CONTENT;
    if (ui->autoclose) config.dwFlags |= TDF_NO_SET_FOREGROUND;
    config.pszWindowTitle = ui->window_title;
    config.pszMainInstruction = ui->install_instruction;
    config.pszContent = initial_content;
    ui->icon = application_icon(
        GetSystemMetricsForDpi(SM_CXICON, GetDpiForSystem()));
    if (ui->icon != NULL) {
        config.dwFlags |= TDF_USE_HICON_MAIN;
        config.hMainIcon = ui->icon;
    } else {
        config.pszMainIcon = TD_INFORMATION_ICON;
    }
    config.cButtons = 1;
    config.pButtons = &close_button;
    config.nDefaultButton = ELECTROBUN_INSTALLER_CLOSE_BUTTON;
    config.pfCallback = installer_task_dialog_callback;
    config.lpCallbackData = (LONG_PTR)ui;

    result = TaskDialogIndirect(
        &config, &pressed_button, NULL, NULL);
    InterlockedExchangePointer(&ui->window, NULL);
    if (InterlockedCompareExchange(&ui->start_state, -1, 0) == 0) {
        SetEvent(ui->ready_event);
    }
    return FAILED(result) ? 1 : 0;
}

static void free_installer_ui(ElectrobunInstallerUi *ui) {
    if (ui == NULL) return;
    if (ui->thread != NULL) CloseHandle(ui->thread);
    if (ui->ready_event != NULL) CloseHandle(ui->ready_event);
    if (ui->window_title != NULL) {
        HeapFree(GetProcessHeap(), 0, ui->window_title);
    }
    if (ui->install_instruction != NULL) {
        HeapFree(GetProcessHeap(), 0, ui->install_instruction);
    }
    HeapFree(GetProcessHeap(), 0, ui);
}

void *electrobun_windows_installer_ui_start(const wchar_t *app_name) {
    ElectrobunInstallerUi *ui;
    DWORD thread_id = 0;
    DWORD wait_result;

    if (app_name == NULL || app_name[0] == L'\0') return NULL;
    ui = (ElectrobunInstallerUi *)HeapAlloc(
        GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(*ui));
    if (ui == NULL) return NULL;
    ui->autoclose = installer_ui_autoclose_enabled();
    ui->window_title = join_wide_strings(L"Instalujemy ", app_name, L"");
    ui->install_instruction =
        join_wide_strings(L"Instalujemy ", app_name, L"");
    ui->ready_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (ui->window_title == NULL ||
        ui->install_instruction == NULL ||
        ui->ready_event == NULL) {
        free_installer_ui(ui);
        return NULL;
    }

    ui->thread = CreateThread(
        NULL, 0, installer_ui_thread, ui, 0, &thread_id);
    if (ui->thread == NULL) {
        free_installer_ui(ui);
        return NULL;
    }
    wait_result = WaitForSingleObject(ui->ready_event, INFINITE);
    if (wait_result != WAIT_OBJECT_0 ||
        InterlockedCompareExchange(&ui->start_state, 0, 0) != 1) {
        WaitForSingleObject(ui->thread, INFINITE);
        free_installer_ui(ui);
        return NULL;
    }
    return ui;
}

void electrobun_windows_installer_ui_set_phase(
    void *opaque_ui,
    const wchar_t *phase,
    int marquee) {
    ElectrobunInstallerUi *ui =
        (ElectrobunInstallerUi *)opaque_ui;
    HWND window;

    if (ui == NULL || phase == NULL || phase[0] == L'\0') return;
    if (InterlockedCompareExchange(
            &ui->terminal_state,
            ELECTROBUN_INSTALLER_RUNNING,
            ELECTROBUN_INSTALLER_RUNNING) !=
        ELECTROBUN_INSTALLER_RUNNING) {
        return;
    }
    window = installer_ui_window(ui);
    if (window == NULL) return;
    SendMessageW(
        window,
        TDM_SET_ELEMENT_TEXT,
        (WPARAM)TDE_CONTENT,
        (LPARAM)phase);
    set_installer_progress_mode(window, marquee != 0);
}

void electrobun_windows_installer_ui_set_progress(
    void *opaque_ui,
    unsigned int percent) {
    ElectrobunInstallerUi *ui =
        (ElectrobunInstallerUi *)opaque_ui;
    HWND window;

    if (ui == NULL) return;
    if (InterlockedCompareExchange(
            &ui->terminal_state,
            ELECTROBUN_INSTALLER_RUNNING,
            ELECTROBUN_INSTALLER_RUNNING) !=
        ELECTROBUN_INSTALLER_RUNNING) {
        return;
    }
    window = installer_ui_window(ui);
    if (window == NULL) return;
    if (percent > 100) percent = 100;
    /* The phase has already chosen this kind of bar. Choosing it again would
       start the bar from zero with every percent. */
    SendMessageW(
        window, TDM_SET_PROGRESS_BAR_POS, (WPARAM)percent, 0);
}

void electrobun_windows_installer_ui_complete(
    void *opaque_ui,
    int succeeded,
    const wchar_t *heading,
    const wchar_t *message) {
    ElectrobunInstallerUi *ui =
        (ElectrobunInstallerUi *)opaque_ui;
    const LONG terminal_state = succeeded
        ? ELECTROBUN_INSTALLER_SUCCEEDED
        : ELECTROBUN_INSTALLER_FAILED;
    HWND window;

    if (ui == NULL) return;
    if (InterlockedCompareExchange(
            &ui->terminal_state,
            terminal_state,
            ELECTROBUN_INSTALLER_RUNNING) !=
        ELECTROBUN_INSTALLER_RUNNING) {
        WaitForSingleObject(ui->thread, INFINITE);
        return;
    }

    window = installer_ui_window(ui);
    if (window != NULL) {
        set_installer_progress_mode(window, 0);
        SendMessageW(
            window,
            TDM_SET_PROGRESS_BAR_STATE,
            (WPARAM)(succeeded ? PBST_NORMAL : PBST_ERROR),
            0);
        SendMessageW(
            window, TDM_SET_PROGRESS_BAR_POS, (WPARAM)100, 0);
        SetWindowTextW(window, heading);
        SendMessageW(
            window,
            TDM_SET_ELEMENT_TEXT,
            (WPARAM)TDE_MAIN_INSTRUCTION,
            (LPARAM)heading);
        SendMessageW(
            window,
            TDM_SET_ELEMENT_TEXT,
            (WPARAM)TDE_CONTENT,
            (LPARAM)message);
        /* A dialog opened with an icon of its own takes no system icon later;
           the red bar and the heading show the failure there. */
        if (ui->icon == NULL) {
            SendMessageW(
                window,
                TDM_UPDATE_ICON,
                (WPARAM)TDIE_ICON_MAIN,
                (LPARAM)(succeeded ? TD_INFORMATION_ICON : TD_ERROR_ICON));
        }
        SendMessageW(
            window,
            TDM_ENABLE_BUTTON,
            (WPARAM)ELECTROBUN_INSTALLER_CLOSE_BUTTON,
            (LPARAM)TRUE);
        /* After a success the application itself is the answer, so only a
           failure waits for the user. */
        if (succeeded || ui->autoclose) {
            SendMessageW(
                window,
                TDM_CLICK_BUTTON,
                (WPARAM)ELECTROBUN_INSTALLER_CLOSE_BUTTON,
                0);
        } else {
            SetForegroundWindow(window);
            FlashWindow(window, TRUE);
        }
    }
    WaitForSingleObject(ui->thread, INFINITE);
}

void electrobun_windows_installer_ui_close(void *opaque_ui) {
    ElectrobunInstallerUi *ui =
        (ElectrobunInstallerUi *)opaque_ui;
    HWND window;

    if (ui == NULL) return;
    InterlockedCompareExchange(
        &ui->terminal_state,
        ELECTROBUN_INSTALLER_CLOSING,
        ELECTROBUN_INSTALLER_RUNNING);
    window = installer_ui_window(ui);
    if (window != NULL) {
        SendMessageW(
            window,
            TDM_ENABLE_BUTTON,
            (WPARAM)ELECTROBUN_INSTALLER_CLOSE_BUTTON,
            (LPARAM)TRUE);
        SendMessageW(
            window,
            TDM_CLICK_BUTTON,
            (WPARAM)ELECTROBUN_INSTALLER_CLOSE_BUTTON,
            0);
    }
    WaitForSingleObject(ui->thread, INFINITE);
    free_installer_ui(ui);
}

/* Writes a shortcut, over an older one with the same path. The running
   application uses the same ID, so the taskbar and the notifications treat them
   as one. Returns 0 on failure. */
int electrobun_windows_create_shortcut(
    const wchar_t *shortcut_path,
    const wchar_t *target_path,
    const wchar_t *working_directory,
    const wchar_t *app_id) {
    /* PKEY_AppUserModel_ID */
    static const PROPERTYKEY app_id_key = {
        {0x9F4C2855, 0x9F79, 0x4B39,
         {0xA8, 0xD0, 0xE1, 0xD4, 0x2D, 0xE1, 0xD5, 0xF3}},
        5,
    };
    IShellLinkW *link = NULL;
    IPersistFile *file = NULL;
    IPropertyStore *properties = NULL;
    PROPVARIANT value;
    const HRESULT initialized =
        CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    HRESULT result = CoCreateInstance(
        &CLSID_ShellLink,
        NULL,
        CLSCTX_INPROC_SERVER,
        &IID_IShellLinkW,
        (void **)&link);

    if (SUCCEEDED(result)) result = IShellLinkW_SetPath(link, target_path);
    if (SUCCEEDED(result)) {
        result = IShellLinkW_SetWorkingDirectory(link, working_directory);
    }
    if (SUCCEEDED(result)) {
        result = IShellLinkW_SetIconLocation(link, target_path, 0);
    }
    if (SUCCEEDED(result)) {
        result = IShellLinkW_QueryInterface(
            link, &IID_IPropertyStore, (void **)&properties);
    }
    if (SUCCEEDED(result)) {
        PropVariantInit(&value);
        value.vt = VT_LPWSTR;
        value.pwszVal = (LPWSTR)app_id;
        /* SetValue copies the string, so the variant is not cleared. */
        result = IPropertyStore_SetValue(properties, &app_id_key, &value);
    }
    if (SUCCEEDED(result)) result = IPropertyStore_Commit(properties);
    if (SUCCEEDED(result)) {
        result = IShellLinkW_QueryInterface(
            link, &IID_IPersistFile, (void **)&file);
    }
    if (SUCCEEDED(result)) result = IPersistFile_Save(file, shortcut_path, TRUE);

    if (properties != NULL) IPropertyStore_Release(properties);
    if (file != NULL) IPersistFile_Release(file);
    if (link != NULL) IShellLinkW_Release(link);
    if (SUCCEEDED(initialized)) CoUninitialize();
    return SUCCEEDED(result);
}

/* The last step of an installation: which shortcuts to create, and whether to
   start the application. It looks like the Task Dialog before it, which
   can hold only one checkbox. */
enum {
    FINISH_DESKTOP = 1,
    FINISH_START_MENU = 2,
    FINISH_LAUNCH = 4,
};

/* Apart from IDOK and IDCANCEL, which close the window. */
enum {
    FINISH_DESKTOP_BOX = 100,
    FINISH_START_MENU_BOX = 101,
};

enum {
    FINISH_WIDTH = 366,
    FINISH_BODY_HEIGHT = 112,
    FINISH_FOOTER_HEIGHT = 42,
};

/* Sent once the window is on the screen. */
enum { FINISH_SHOWN = WM_APP };

typedef struct FinishWindow {
    HWND progress;
    const wchar_t *app_name;
    const wchar_t *heading;
    HICON icon;
    HICON small_icon;
    HFONT font;
    HFONT heading_font;
    HBRUSH footer_brush;
    HWND desktop;
    HWND start_menu;
    int dpi;
} FinishWindow;

static int finish_scale(const FinishWindow *finish, int value) {
    return MulDiv(value, finish->dpi, 96);
}

static HWND finish_control(
    const FinishWindow *finish,
    HWND window,
    const wchar_t *type,
    const wchar_t *text,
    DWORD style,
    int id,
    int x,
    int y,
    int width,
    int height) {
    const HWND control = CreateWindowExW(
        0,
        type,
        text,
        WS_CHILD | WS_VISIBLE | WS_TABSTOP | style,
        finish_scale(finish, x),
        finish_scale(finish, y),
        finish_scale(finish, width),
        finish_scale(finish, height),
        window,
        (HMENU)(INT_PTR)id,
        GetModuleHandleW(NULL),
        NULL);
    SendMessageW(control, WM_SETFONT, (WPARAM)finish->font, TRUE);
    return control;
}

static void open_finish_window(FinishWindow *finish, HWND window) {
    NONCLIENTMETRICSW metrics = {0};
    LOGFONTW heading_font;
    RECT frame = {0};
    RECT around = {0};
    HWND play;

    finish->dpi = (int)GetDpiForWindow(window);
    metrics.cbSize = sizeof(metrics);
    SystemParametersInfoForDpi(
        SPI_GETNONCLIENTMETRICS,
        sizeof(metrics),
        &metrics,
        0,
        (UINT)finish->dpi);
    finish->font = CreateFontIndirectW(&metrics.lfMessageFont);
    heading_font = metrics.lfMessageFont;
    heading_font.lfHeight = -MulDiv(12, finish->dpi, 72);
    finish->heading_font = CreateFontIndirectW(&heading_font);
    finish->footer_brush = CreateSolidBrush(RGB(240, 240, 240));
    finish->icon = application_icon(finish_scale(finish, 32));
    finish->small_icon = application_icon(finish_scale(finish, 16));

    frame.right = finish_scale(finish, FINISH_WIDTH);
    frame.bottom =
        finish_scale(finish, FINISH_BODY_HEIGHT + FINISH_FOOTER_HEIGHT);
    AdjustWindowRectExForDpi(
        &frame,
        (DWORD)GetWindowLongPtrW(window, GWL_STYLE),
        FALSE,
        (DWORD)GetWindowLongPtrW(window, GWL_EXSTYLE),
        (UINT)finish->dpi);
    if (!GetWindowRect(finish->progress, &around)) {
        SystemParametersInfoW(SPI_GETWORKAREA, 0, &around, 0);
    }
    SetWindowPos(
        window,
        NULL,
        (around.left + around.right - (frame.right - frame.left)) / 2,
        (around.top + around.bottom - (frame.bottom - frame.top)) / 2,
        frame.right - frame.left,
        frame.bottom - frame.top,
        SWP_NOZORDER);
    SetWindowTextW(window, finish->app_name);
    SendMessageW(
        window, WM_SETICON, (WPARAM)ICON_SMALL, (LPARAM)finish->small_icon);
    SendMessageW(window, WM_SETICON, (WPARAM)ICON_BIG, (LPARAM)finish->icon);

    finish->desktop = finish_control(
        finish, window, L"BUTTON", L"Utwórz skrót na pulpicie",
        BS_AUTOCHECKBOX, FINISH_DESKTOP_BOX, 51, 48, 300, 20);
    finish->start_menu = finish_control(
        finish, window, L"BUTTON", L"Utwórz skrót w menu Start",
        BS_AUTOCHECKBOX, FINISH_START_MENU_BOX, 51, 74, 300, 20);
    SendMessageW(finish->desktop, BM_SETCHECK, BST_CHECKED, 0);
    SendMessageW(finish->start_menu, BM_SETCHECK, BST_CHECKED, 0);
    play = finish_control(
        finish, window, L"BUTTON", L"Zagraj teraz", BS_DEFPUSHBUTTON, IDOK,
        FINISH_WIDTH - 12 - 84 - 8 - 100, FINISH_BODY_HEIGHT + 9, 100, 24);
    finish_control(
        finish, window, L"BUTTON", L"Zamknij", BS_PUSHBUTTON, IDCANCEL,
        FINISH_WIDTH - 12 - 84, FINISH_BODY_HEIGHT + 9, 84, 24);
    SendMessageW(window, DM_SETDEFID, IDOK, 0);
    SetFocus(play);
    PostMessageW(window, FINISH_SHOWN, 0, 0);
}

static void paint_finish_window(const FinishWindow *finish, HWND window) {
    PAINTSTRUCT paint;
    const HDC context = BeginPaint(window, &paint);
    RECT area;
    RECT part;

    GetClientRect(window, &area);
    part = area;
    part.bottom = finish_scale(finish, FINISH_BODY_HEIGHT);
    FillRect(context, &part, (HBRUSH)GetStockObject(WHITE_BRUSH));
    part.top = part.bottom;
    part.bottom = area.bottom;
    FillRect(context, &part, finish->footer_brush);
    if (finish->icon != NULL) {
        DrawIconEx(
            context,
            finish_scale(finish, 10),
            finish_scale(finish, 10),
            finish->icon,
            finish_scale(finish, 32),
            finish_scale(finish, 32),
            0,
            NULL,
            DI_NORMAL);
    }
    part.left = finish_scale(finish, 51);
    part.top = finish_scale(finish, 10);
    part.right = area.right - finish_scale(finish, 10);
    part.bottom = finish_scale(finish, 40);
    SelectObject(context, finish->heading_font);
    SetBkMode(context, TRANSPARENT);
    SetTextColor(context, RGB(0, 51, 153));
    DrawTextW(
        context,
        finish->heading,
        -1,
        &part,
        DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    EndPaint(window, &paint);
}

static INT_PTR CALLBACK finish_window_procedure(
    HWND window,
    UINT message,
    WPARAM wparam,
    LPARAM lparam) {
    FinishWindow *finish =
        (FinishWindow *)GetWindowLongPtrW(window, DWLP_USER);
    int choice;

    switch (message) {
        case WM_INITDIALOG:
            SetWindowLongPtrW(window, DWLP_USER, lparam);
            open_finish_window((FinishWindow *)lparam, window);
            /* The focus is set above. */
            return FALSE;
        case FINISH_SHOWN:
            /* Windows lets only a program that has the focus pass it on. */
            if (GetForegroundWindow() == finish->progress) {
                SetForegroundWindow(window);
            }
            ShowWindowAsync(finish->progress, SW_HIDE);
            return TRUE;
        case WM_PAINT:
            paint_finish_window(finish, window);
            return TRUE;
        case WM_CTLCOLORSTATIC:
            return (INT_PTR)GetStockObject(WHITE_BRUSH);
        case WM_CTLCOLORBTN:
            return (INT_PTR)finish->footer_brush;
        case WM_COMMAND:
            if (LOWORD(wparam) != IDOK && LOWORD(wparam) != IDCANCEL) {
                return FALSE;
            }
            choice = LOWORD(wparam) == IDOK ? FINISH_LAUNCH : 0;
            if (SendMessageW(finish->desktop, BM_GETCHECK, 0, 0) ==
                BST_CHECKED) {
                choice |= FINISH_DESKTOP;
            }
            if (SendMessageW(finish->start_menu, BM_GETCHECK, 0, 0) ==
                BST_CHECKED) {
                choice |= FINISH_START_MENU;
            }
            EndDialog(window, choice);
            return TRUE;
        default:
            return FALSE;
    }
}

/* Takes the place of the progress window, which is still open. Returns the
   FINISH_ values the user chose. Closing the window creates the shortcuts too,
   only without starting the application. */
int electrobun_windows_installer_ui_finish(
    void *opaque_ui,
    const wchar_t *app_name,
    const wchar_t *heading) {
    static const int everything =
        FINISH_DESKTOP | FINISH_START_MENU | FINISH_LAUNCH;
    /* An empty dialog; open_finish_window fills it. */
    struct {
        DLGTEMPLATE header;
        WORD menu;
        WORD window_class;
        WORD title;
    } template = {0};
    FinishWindow finish = {0};
    INT_PTR choice;

    if (installer_ui_autoclose_enabled()) return everything;
    finish.progress = installer_ui_window((ElectrobunInstallerUi *)opaque_ui);
    template.header.style = WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    template.header.dwExtendedStyle = WS_EX_APPWINDOW;
    finish.app_name = app_name;
    finish.heading = heading;
    choice = DialogBoxIndirectParamW(
        GetModuleHandleW(NULL),
        &template.header,
        NULL,
        finish_window_procedure,
        (LPARAM)&finish);
    if (finish.font != NULL) DeleteObject(finish.font);
    if (finish.heading_font != NULL) DeleteObject(finish.heading_font);
    if (finish.footer_brush != NULL) DeleteObject(finish.footer_brush);
    if (finish.icon != NULL) DestroyIcon(finish.icon);
    if (finish.small_icon != NULL) DestroyIcon(finish.small_icon);
    /* Without the window, install as if nothing had been changed in it. */
    return choice < 0 ? everything : (int)choice;
}

static int build_temporary_manager_path(
    const wchar_t *destination_path,
    wchar_t **temporary_path) {
    static volatile LONG counter = 0;
    const size_t destination_length = wcslen(destination_path);
    const size_t suffix_capacity = 64;
    wchar_t *path;
    int suffix_length;

    if (destination_length > SIZE_MAX / sizeof(wchar_t) - suffix_capacity) {
        return 0;
    }
    path = (wchar_t *)HeapAlloc(
        GetProcessHeap(),
        0,
        (destination_length + suffix_capacity) * sizeof(wchar_t));
    if (path == NULL) return 0;
    memcpy(path, destination_path, destination_length * sizeof(wchar_t));
    suffix_length = swprintf_s(
        path + destination_length,
        suffix_capacity,
        L".tmp-%lu-%ld",
        GetCurrentProcessId(),
        InterlockedIncrement(&counter));
    if (suffix_length < 0) {
        HeapFree(GetProcessHeap(), 0, path);
        return 0;
    }
    *temporary_path = path;
    return 1;
}

int electrobun_atomic_copy_windows_manager(
    const wchar_t *source_path,
    const wchar_t *destination_path) {
    wchar_t *temporary_path = NULL;
    DWORD source_attributes;
    DWORD destination_attributes;
    int result = 0;

    if (source_path == NULL || source_path[0] == L'\0' ||
        destination_path == NULL || destination_path[0] == L'\0' ||
        !build_temporary_manager_path(destination_path, &temporary_path)) {
        return 0;
    }
    source_attributes = GetFileAttributesW(source_path);
    if (source_attributes == INVALID_FILE_ATTRIBUTES ||
        (source_attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
        goto cleanup;
    }
    destination_attributes = GetFileAttributesW(destination_path);
    if (destination_attributes != INVALID_FILE_ATTRIBUTES &&
        (destination_attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
        goto cleanup;
    }

    if (!CopyFileW(source_path, temporary_path, TRUE)) goto cleanup;
    if (!MoveFileExW(
            temporary_path,
            destination_path,
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        goto cleanup;
    }
    result = 1;

cleanup:
    if (temporary_path != NULL) {
        if (!result) DeleteFileW(temporary_path);
        HeapFree(GetProcessHeap(), 0, temporary_path);
    }
    return result;
}

int electrobun_read_windows_file_exact(
    const wchar_t *path,
    unsigned char *buffer,
    size_t expected_size) {
    HANDLE file;
    size_t offset = 0;
    DWORD attributes;

    if (path == NULL || path[0] == L'\0' ||
        (buffer == NULL && expected_size != 0) ||
        expected_size > 64 * 1024) {
        return 0;
    }
    attributes = GetFileAttributesW(path);
    if (attributes == INVALID_FILE_ATTRIBUTES ||
        (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
        return 0;
    }
    file = CreateFileW(
        path,
        GENERIC_READ,
        FILE_SHARE_READ,
        NULL,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        NULL);
    if (file == INVALID_HANDLE_VALUE) return 0;

    while (offset < expected_size) {
        DWORD bytes_read = 0;
        DWORD requested = (DWORD)(expected_size - offset);
        if (!ReadFile(file, buffer + offset, requested, &bytes_read, NULL) ||
            bytes_read == 0) {
            CloseHandle(file);
            return 0;
        }
        offset += bytes_read;
    }
    {
        unsigned char extra;
        DWORD extra_read = 0;
        if (!ReadFile(file, &extra, 1, &extra_read, NULL) || extra_read != 0) {
            CloseHandle(file);
            return 0;
        }
    }
    CloseHandle(file);
    return 1;
}

enum {
    ELECTROBUN_UNINSTALL_CANCEL = 0,
    ELECTROBUN_UNINSTALL_APP = 1,
    ELECTROBUN_UNINSTALL_APP_AND_DATA = 2,
};

enum {
    ELECTROBUN_BUTTON_APP = 100,
    ELECTROBUN_BUTTON_APP_AND_DATA = 101,
};

typedef struct UninstallIcons {
    HICON small_icon;
    HICON large_icon;
} UninstallIcons;

static HRESULT CALLBACK uninstall_task_dialog_callback(
    HWND window,
    UINT notification,
    WPARAM wparam,
    LPARAM lparam,
    LONG_PTR callback_data) {
    const UninstallIcons *icons = (const UninstallIcons *)callback_data;
    (void)wparam;
    (void)lparam;

    if (notification == TDN_CREATED) {
        SendMessageW(
            window, WM_SETICON, (WPARAM)ICON_SMALL, (LPARAM)icons->small_icon);
        SendMessageW(
            window, WM_SETICON, (WPARAM)ICON_BIG, (LPARAM)icons->large_icon);
    }
    return S_OK;
}

/* The uninstaller has no icon of its own, so it shows the one of `program`. */
static int show_windows_uninstall_prompt(
    const wchar_t *app_name,
    const wchar_t *program,
    const wchar_t *message) {
    static const wchar_t title_prefix[] = L"Odinstalować ";
    static const wchar_t title_suffix[] = L"?";
    const size_t prefix_length = ARRAYSIZE(title_prefix) - 1;
    const size_t suffix_length = ARRAYSIZE(title_suffix) - 1;
    size_t app_name_length;
    size_t title_length;
    wchar_t *title;

    if (app_name == NULL || app_name[0] == L'\0') {
        return ELECTROBUN_UNINSTALL_CANCEL;
    }

    app_name_length = wcslen(app_name);
    if (app_name_length >
        (SIZE_MAX / sizeof(wchar_t)) - prefix_length - suffix_length - 1) {
        return ELECTROBUN_UNINSTALL_CANCEL;
    }

    title_length = prefix_length + app_name_length + suffix_length;
    title = (wchar_t *)HeapAlloc(
        GetProcessHeap(), 0, (title_length + 1) * sizeof(wchar_t));
    if (title == NULL) {
        return ELECTROBUN_UNINSTALL_CANCEL;
    }

    memcpy(title, title_prefix, prefix_length * sizeof(wchar_t));
    memcpy(
        title + prefix_length,
        app_name,
        app_name_length * sizeof(wchar_t));
    memcpy(
        title + prefix_length + app_name_length,
        title_suffix,
        (suffix_length + 1) * sizeof(wchar_t));

    const TASKDIALOG_BUTTON buttons[] = {
        {ELECTROBUN_BUTTON_APP, L"Usuń grę"},
        {ELECTROBUN_BUTTON_APP_AND_DATA, L"Usuń grę i dane"},
        {IDCANCEL, L"Anuluj"},
    };
    TASKDIALOGCONFIG config = {0};
    UninstallIcons icons = {0};
    int pressed_button = IDCANCEL;

    config.cbSize = sizeof(config);
    config.hInstance = GetModuleHandleW(NULL);
    config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_SIZE_TO_CONTENT;
    if (program != NULL) {
        const UINT dpi = GetDpiForSystem();
        icons.small_icon =
            program_icon(program, GetSystemMetricsForDpi(SM_CXSMICON, dpi));
        icons.large_icon =
            program_icon(program, GetSystemMetricsForDpi(SM_CXICON, dpi));
    }
    if (icons.large_icon != NULL) {
        config.dwFlags |= TDF_USE_HICON_MAIN;
        config.hMainIcon = icons.large_icon;
    }
    config.pfCallback = uninstall_task_dialog_callback;
    config.lpCallbackData = (LONG_PTR)&icons;
    /* Keep the title-bar label compact; the requested prompt title belongs in
       Task Dialog's main-instruction area, matching NSAlert.messageText. */
    config.pszWindowTitle = app_name;
    config.pszMainInstruction = title;
    config.pszContent = message;
    config.cButtons = ARRAYSIZE(buttons);
    config.pButtons = buttons;
    config.nDefaultButton = ELECTROBUN_BUTTON_APP;

    const HRESULT result =
        TaskDialogIndirect(&config, &pressed_button, NULL, NULL);
    HeapFree(GetProcessHeap(), 0, title);
    if (icons.small_icon != NULL) DestroyIcon(icons.small_icon);
    if (icons.large_icon != NULL) DestroyIcon(icons.large_icon);

    if (FAILED(result)) {
        return ELECTROBUN_UNINSTALL_CANCEL;
    }
    if (pressed_button == ELECTROBUN_BUTTON_APP) {
        return ELECTROBUN_UNINSTALL_APP;
    }
    if (pressed_button == ELECTROBUN_BUTTON_APP_AND_DATA) {
        return ELECTROBUN_UNINSTALL_APP_AND_DATA;
    }
    return ELECTROBUN_UNINSTALL_CANCEL;
}

int electrobun_show_windows_uninstall_prompt(
    const wchar_t *app_name,
    const wchar_t *program) {
    static const wchar_t message[] = L"Możesz zostawić swoje dane.";
    return show_windows_uninstall_prompt(app_name, program, message);
}

int electrobun_preview_windows_uninstall_prompt(const wchar_t *app_name) {
    static const wchar_t message[] =
        L"UI preview only; no files will be removed.";
    return show_windows_uninstall_prompt(app_name, NULL, message);
}
