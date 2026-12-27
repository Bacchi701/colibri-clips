// Colibrí: icono de la bandeja, tecla global y guardado de clips.
#include "app.h"
#include "mp4.h"
#include "resource.h"

#include <shellapi.h>
#include <shlobj.h>
#include <stdio.h>

namespace {

constexpr wchar_t kName[] = L"Colibrí";
constexpr wchar_t kClass[] = L"ColibriClips";
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr UINT WM_APP_TRAY = WM_APP + 2, WM_APP_SAVED = WM_APP + 3, WM_APP_AGAIN = WM_APP + 4;
constexpr UINT_PTR kSaveTimer = 1;
// Tras pulsar la tecla se espera un instante a que llegue el último audio.
constexpr UINT kSaveDelay = 400;
constexpr int64_t kMargin = 8 * kSecond;
constexpr int kMaxMemorySeconds = 60;  // a partir de aquí el búfer va a disco

const int kDurations[] = {10, 15, 30, 45, 60, 120, 300};
const wchar_t* const kDurationNames[] = {L"10 segundos", L"15 segundos", L"30 segundos", L"45 segundos",
                                         L"1 minuto",    L"2 minutos",   L"5 minutos"};

enum : UINT { kCmdDuration = 100, kCmdMonitor = 200, kCmdKey = 300, kCmdFolder, kCmdAutostart, kCmdExit };

// ------------------------------------------------------------ Búfer en disco

class DiskStore : public Store {
public:
    void init(const wchar_t* path) { lstrcpynW(path_, path, MAX_PATH); }
    bool write(uint32_t slot, const void* data) override {
        if (file_ == INVALID_HANDLE_VALUE) {
            // Se borra solo al cerrarse el programa, aunque termine mal.
            file_ = CreateFileW(path_, GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED |
                                    FILE_FLAG_DELETE_ON_CLOSE | FILE_FLAG_NO_BUFFERING,
                                nullptr);
            if (file_ == INVALID_HANDLE_VALUE) return false;
            FILE_IO_PRIORITY_HINT_INFO hint = {IoPriorityHintLow};
            SetFileInformationByHandle(file_, FileIoPriorityHintInfo, &hint, sizeof hint);
        }
        OVERLAPPED o = at(slot);
        DWORD n = 0;
        return WriteFile(file_, data, kChunk, &n, &o) && n == kChunk;
    }
    bool read(uint32_t slot, void* data) override {
        OVERLAPPED o = at(slot);
        DWORD n = 0;
        return ReadFile(file_, data, kChunk, &n, &o) && n == kChunk;
    }

private:
    static OVERLAPPED at(uint32_t slot) {
        uint64_t pos = (uint64_t)slot * kChunk;
        OVERLAPPED o = {};
        o.Offset = (DWORD)pos;
        o.OffsetHigh = (DWORD)(pos >> 32);
        return o;
    }
    wchar_t path_[MAX_PATH] = {};
    HANDLE file_ = INVALID_HANDLE_VALUE;
};

struct FileOutput : Output {
    HANDLE file = INVALID_HANDLE_VALUE;
    bool write(const void* data, uint32_t size) override {
        DWORD n = 0;
        return WriteFile(file, data, size, &n, nullptr) && n == size;
    }
};

// -------------------------------------------------------------------- Estado

DiskStore g_store;
Ring g_ring(&g_store);
Context g_ctx = {};
HWND g_window;
HANDLE g_video, g_audio, g_spill, g_spill_wake;
HANDLE g_video_stop, g_stop;
UINT g_taskbar_created;
wchar_t g_ini[MAX_PATH], g_folder[MAX_PATH];

int g_seconds = 30;
UINT g_mods, g_vk = VK_F8;
bool g_hotkey_ok;
WPARAM g_status = kRecording;

HANDLE g_saver;
int64_t g_save_at, g_save_next;  // instante en que se pulsó la tecla

int64_t g_qpf;

// -------------------------------------------------------------------- Ajustes

int read_int(const wchar_t* key, int def) { return (int)GetPrivateProfileIntW(L"Colibri", key, def, g_ini); }
void write_string(const wchar_t* key, const wchar_t* v) { WritePrivateProfileStringW(L"Colibri", key, v, g_ini); }
void write_int(const wchar_t* key, int v) {
    wchar_t s[16];
    wsprintfW(s, L"%d", v);
    write_string(key, s);
}

bool known_folder(REFKNOWNFOLDERID id, wchar_t* out) {
    PWSTR p = nullptr;
    bool ok = SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p)) && lstrlenW(p) < MAX_PATH - 64;
    if (ok) lstrcpyW(out, p);
    CoTaskMemFree(p);
    return ok;
}

bool load_settings() {
    wchar_t data[MAX_PATH], path[MAX_PATH];
    if (!known_folder(FOLDERID_LocalAppData, data) || !known_folder(FOLDERID_Videos, g_folder)) return false;
    lstrcatW(data, L"\\Colibri");
    CreateDirectoryW(data, nullptr);
    wsprintfW(g_ini, L"%s\\colibri.ini", data);
    wsprintfW(path, L"%s\\buffer.tmp", data);
    g_store.init(path);
    lstrcatW(g_folder, L"\\clips Colibri");

    int s = read_int(L"Segundos", 30);
    for (int d : kDurations)
        if (d == s) g_seconds = s;
    g_vk = (UINT)read_int(L"Tecla", VK_F8) & 0xFF;
    g_mods = (UINT)read_int(L"Modificadores", 0) & (MOD_ALT | MOD_CONTROL | MOD_SHIFT);
    GetPrivateProfileStringW(L"Colibri", L"Monitor", L"", g_ctx.monitor, 32, g_ini);
    g_ctx.max_height = std::clamp(read_int(L"AlturaMaxima", 1080), 480, 2160);
    g_ctx.fps = std::clamp(read_int(L"FPS", 60), 15, 120);
    g_ctx.mbps = std::clamp(read_int(L"Mbps", 0), 0, 60);
    return true;
}

// ---------------------------------------------------------------------- Tecla

void key_name(UINT mods, UINT vk, wchar_t* out, int size) {
    *out = 0;
    if (mods & MOD_CONTROL) lstrcatW(out, L"Ctrl+");
    if (mods & MOD_ALT) lstrcatW(out, L"Alt+");
    if (mods & MOD_SHIFT) lstrcatW(out, L"Mayús+");
    int n = lstrlenW(out);
    if (vk >= VK_F1 && vk <= VK_F24) {
        wsprintfW(out + n, L"F%u", vk - VK_F1 + 1);
    } else if (vk == VK_PAUSE) {
        lstrcatW(out, L"Pausa");
    } else if (vk == VK_SNAPSHOT) {
        lstrcatW(out, L"Impr Pant");
    } else {
        UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC_EX);
        LONG l = (LONG)((sc & 0xFF) << 16) | (sc & 0xE000 ? 1 << 24 : 0);
        if (!GetKeyNameTextW(l, out + n, size - n)) wsprintfW(out + n, L"Tecla %u", vk);
    }
}

// La tecla debe funcionar aunque en el juego se mantenga pulsado Mayús o Ctrl,
// así que se registra también con los modificadores extra.
void unregister_key() {
    for (UINT m = 0; m < 8; m++) UnregisterHotKey(g_window, (int)m + 1);
    g_hotkey_ok = false;
}

bool register_key() {
    unregister_key();
    g_hotkey_ok = RegisterHotKey(g_window, (int)g_mods + 1, g_mods | MOD_NOREPEAT, g_vk);
    if (!g_hotkey_ok) return false;
    for (UINT m = 0; m < 8; m++) {
        if (m == g_mods || (m & g_mods) != g_mods) continue;
        if ((m & MOD_ALT) && !(g_mods & MOD_ALT)) continue;  // no pisar Alt+F4 y similares
        RegisterHotKey(g_window, (int)m + 1, m | MOD_NOREPEAT, g_vk);
    }
    return true;
}

// Sola, una tecla de escritura dejaría de servir para escribir.
bool typing_key(UINT vk) {
    if (vk >= VK_NUMPAD0 && vk <= VK_DIVIDE) return false;
    if (vk >= VK_LEFT && vk <= VK_DOWN) return true;
    return vk == VK_DELETE || MapVirtualKeyW(vk, MAPVK_VK_TO_CHAR) != 0;
}

struct KeyDialog {
    HWND window;
    HFONT font;
    const wchar_t* text;
} g_dialog;

constexpr wchar_t kAskKey[] = L"Pulsa la tecla o combinación que guardará los clips.\n\nEsc para cancelar.";

LRESULT CALLBACK key_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(w, &ps);
        RECT r;
        GetClientRect(w, &r);
        InflateRect(&r, -r.right / 12, -r.bottom / 6);
        HGDIOBJ old = SelectObject(dc, g_dialog.font);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
        DrawTextW(dc, g_dialog.text, -1, &r, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
        SelectObject(dc, old);
        EndPaint(w, &ps);
        return 0;
    }
    case WM_KEYUP:  // Impr Pant solo avisa al soltarse
    case WM_SYSKEYUP:
        if (wp != VK_SNAPSHOT) break;
        [[fallthrough]];
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
        UINT vk = (UINT)wp;
        if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN || vk == VK_CAPITAL ||
            vk == VK_NUMLOCK || vk == VK_PROCESSKEY || vk == 0xFF)
            return 0;
        UINT mods = (GetKeyState(VK_CONTROL) < 0 ? MOD_CONTROL : 0) | (GetKeyState(VK_MENU) < 0 ? MOD_ALT : 0) |
                    (GetKeyState(VK_SHIFT) < 0 ? MOD_SHIFT : 0);
        if (vk == VK_ESCAPE && !mods) {
            DestroyWindow(w);
            return 0;
        }
        if (typing_key(vk) && !(mods & ~MOD_SHIFT)) {
            g_dialog.text = L"Esa tecla sola dejaría de funcionar para escribir.\n\n"
                            L"Combínala con Ctrl o Alt, o usa otra (F1 a F12, Insert, Pausa…).";
            InvalidateRect(w, nullptr, TRUE);
            return 0;
        }
        UINT old_mods = g_mods, old_vk = g_vk;
        g_mods = mods;
        g_vk = vk;
        if (!register_key()) {
            g_mods = old_mods;
            g_vk = old_vk;
            g_dialog.text = L"Otro programa ya usa esa tecla.\n\nPrueba con otra, o Esc para cancelar.";
            InvalidateRect(w, nullptr, TRUE);
            return 0;
        }
        write_int(L"Tecla", (int)g_vk);
        write_int(L"Modificadores", (int)g_mods);
        DestroyWindow(w);
        return 0;
    }
    case WM_DESTROY:
        DeleteObject(g_dialog.font);
        g_dialog.window = nullptr;
        if (!g_hotkey_ok) register_key();
        PostMessageW(g_window, WM_APP_STATUS, g_status, 0);  // refresca el texto del icono
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

void ask_key() {
    if (g_dialog.window) {
        SetForegroundWindow(g_dialog.window);
        return;
    }
    unregister_key();  // para poder volver a pulsar la tecla actual
    POINT p;
    GetCursorPos(&p);
    HMONITOR m = MonitorFromPoint(p, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {sizeof mi, {}, {}, 0};
    GetMonitorInfoW(m, &mi);
    g_dialog.text = kAskKey;
    g_dialog.window = CreateWindowExW(WS_EX_TOPMOST | WS_EX_DLGMODALFRAME, L"ColibriKey", L"Elegir tecla",
                                      WS_POPUP | WS_CAPTION | WS_SYSMENU, mi.rcWork.left, mi.rcWork.top, 10, 10,
                                      nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    int dpi = (int)GetDpiForWindow(g_dialog.window);
    RECT r = {0, 0, MulDiv(380, dpi, 96), MulDiv(140, dpi, 96)};
    AdjustWindowRectExForDpi(&r, WS_POPUP | WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_DLGMODALFRAME, (UINT)dpi);
    int w = r.right - r.left, h = r.bottom - r.top;
    NONCLIENTMETRICSW nm = {};
    nm.cbSize = sizeof nm;
    SystemParametersInfoForDpi(SPI_GETNONCLIENTMETRICS, sizeof nm, &nm, 0, (UINT)dpi);
    g_dialog.font = CreateFontIndirectW(&nm.lfMessageFont);
    SetWindowPos(g_dialog.window, HWND_TOPMOST, (mi.rcWork.left + mi.rcWork.right - w) / 2,
                 (mi.rcWork.top + mi.rcWork.bottom - h) / 2, w, h, SWP_SHOWWINDOW);
    SetForegroundWindow(g_dialog.window);
}

// -------------------------------------------------------------------- Bandeja

NOTIFYICONDATAW tray_data() {
    NOTIFYICONDATAW d = {};
    d.cbSize = sizeof d;
    d.hWnd = g_window;
    d.uID = 1;
    return d;
}

const wchar_t* duration_name() {
    for (size_t i = 0; i < std::size(kDurations); i++)
        if (kDurations[i] == g_seconds) return kDurationNames[i];
    return L"";
}

void update_tray(DWORD action) {
    NOTIFYICONDATAW d = tray_data();
    d.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE | NIF_SHOWTIP;
    d.uCallbackMessage = WM_APP_TRAY;
    d.hIcon = (HICON)LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON,
                                GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED);
    wchar_t key[64];
    key_name(g_mods, g_vk, key, 64);
    if (g_status == kRecording || g_status == kSoftware)
        wsprintfW(d.szTip, L"%s: %s guarda los últimos %s", kName, key, duration_name());
    else
        wsprintfW(d.szTip, L"%s: sin grabar", kName);
    Shell_NotifyIconW(action, &d);
}

void notify(const wchar_t* text, DWORD icon = NIIF_INFO) {
    NOTIFYICONDATAW d = tray_data();
    d.uFlags = NIF_INFO;
    d.dwInfoFlags = icon | NIIF_RESPECT_QUIET_TIME;
    lstrcpynW(d.szInfoTitle, kName, 64);
    lstrcpynW(d.szInfo, text, 256);
    Shell_NotifyIconW(NIM_MODIFY, &d);
}

void notify_key(const wchar_t* format) {
    wchar_t key[64], text[256];
    key_name(g_mods, g_vk, key, 64);
    wsprintfW(text, format, key, duration_name());
    notify(text, g_hotkey_ok ? NIIF_INFO : NIIF_WARNING);
}

// ------------------------------------------------------------ Hilos de captura

void apply_duration() {
    bool disk = g_seconds > kMaxMemorySeconds;
    g_ring.set_limit(g_seconds * kSecond + kMargin, disk);
    if (disk) SetEvent(g_spill_wake);
}

DWORD WINAPI spill_thread(void*) {
    HANDLE h[2] = {g_stop, g_spill_wake};
    bool active = false;
    // Con duraciones cortas este hilo no despierta nunca.
    while (WaitForMultipleObjects(2, h, FALSE, active ? 1000 : INFINITE) != WAIT_OBJECT_0) {
        active = g_seconds > kMaxMemorySeconds;
        while (g_ring.spill_one()) {}
    }
    return 0;
}

void start_video() {
    ResetEvent(g_video_stop);
    g_video = CreateThread(nullptr, 0, video_thread, &g_ctx, 0, nullptr);
}

void stop_video() {
    SetEvent(g_video_stop);
    WaitForSingleObject(g_video, INFINITE);
    CloseHandle(g_video);
}

// ------------------------------------------------------------------- Guardado

bool save(Clip& clip) {
    CreateDirectoryW(g_folder, nullptr);
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t stem[MAX_PATH], part[MAX_PATH], path[MAX_PATH];
    wsprintfW(stem, L"%s\\%04d-%02d-%02d %02d-%02d-%02d", g_folder, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
              t.wSecond);
    wsprintfW(part, L"%s.part", stem);
    FileOutput out;
    out.file = CreateFileW(part, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (out.file == INVALID_HANDLE_VALUE) return false;
    bool ok = write_mp4(g_ring, clip, out);
    ok = CloseHandle(out.file) && ok;
    wsprintfW(path, L"%s.mp4", stem);
    ok = ok && MoveFileW(part, path);
    if (!ok) DeleteFileW(part);
    return ok;
}

DWORD WINAPI save_thread(void* p) {
    // Prioridad mínima de CPU y disco: el juego va primero.
    SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
    Clip* clip = (Clip*)p;
    bool ok = save(*clip);
    SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
    g_ring.release(*clip);
    delete clip;
    PostMessageW(g_window, WM_APP_SAVED, ok, 0);
    return 0;
}

void request_save(int64_t at) {
    if (g_saver || g_save_at) {
        g_save_next = at;  // se guardará al terminar el actual
        return;
    }
    g_save_at = at;
    int64_t left = at / 10000 + kSaveDelay - now100() / 10000;
    SetTimer(g_window, kSaveTimer, left > 0 ? (UINT)left : 1, nullptr);
}

void start_save() {
    Clip* clip = new Clip;
    int64_t at = g_save_at;
    g_save_at = 0;
    if (g_ring.snapshot(at - g_seconds * kSecond, at, *clip)) {
        g_saver = CreateThread(nullptr, 0, save_thread, clip, 0, nullptr);
        if (g_saver) return;
        g_ring.release(*clip);
    }
    delete clip;
    MessageBeep(MB_ICONERROR);
    notify(L"Todavía no hay nada grabado. Espera unos segundos y vuelve a intentarlo.", NIIF_WARNING);
}

// ----------------------------------------------------------------------- Menú

struct Monitors {
    wchar_t name[8][32];
    RECT rect[8];
    int n;
};

BOOL CALLBACK add_monitor(HMONITOR m, HDC, LPRECT, LPARAM p) {
    Monitors& list = *(Monitors*)p;
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof mi;
    if (list.n < 8 && GetMonitorInfoW(m, &mi)) {
        lstrcpyW(list.name[list.n], mi.szDevice);
        list.rect[list.n++] = mi.rcMonitor;
    }
    return TRUE;
}

bool autostart() {
    return RegGetValueW(HKEY_CURRENT_USER, kRunKey, L"Colibri", RRF_RT_REG_SZ, nullptr, nullptr, nullptr) ==
           ERROR_SUCCESS;
}

void toggle_autostart() {
    if (autostart()) {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kRunKey, L"Colibri");
        return;
    }
    wchar_t exe[MAX_PATH], cmd[MAX_PATH + 2];
    DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (!n || n == MAX_PATH) return;
    int len = wsprintfW(cmd, L"\"%s\"", exe);
    RegSetKeyValueW(HKEY_CURRENT_USER, kRunKey, L"Colibri", REG_SZ, cmd, (DWORD)(len + 1) * 2);
}

void show_menu() {
    HMENU menu = CreatePopupMenu(), sub = CreatePopupMenu();
    wchar_t text[128], key[64];
    for (UINT i = 0; i < std::size(kDurations); i++)
        AppendMenuW(sub, kDurations[i] == g_seconds ? MF_CHECKED : 0, kCmdDuration + i, kDurationNames[i]);
    wsprintfW(text, L"Duración: %s", duration_name());
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)sub, text);

    key_name(g_mods, g_vk, key, 64);
    wsprintfW(text, L"Tecla: %s…", key);
    AppendMenuW(menu, 0, kCmdKey, text);

    Monitors mons = {};
    EnumDisplayMonitors(nullptr, nullptr, add_monitor, (LPARAM)&mons);
    if (mons.n > 1) {
        HMENU sm = CreatePopupMenu();
        for (int i = 0; i < mons.n; i++) {
            const RECT& r = mons.rect[i];
            bool primary = !r.left && !r.top;
            wsprintfW(text, L"%d: %d × %d%s", i + 1, r.right - r.left, r.bottom - r.top,
                      primary ? L" (principal)" : L"");
            bool on = *g_ctx.monitor ? !lstrcmpW(g_ctx.monitor, mons.name[i]) : primary;
            AppendMenuW(sm, on ? MF_CHECKED : 0, kCmdMonitor + (UINT)i, text);
        }
        AppendMenuW(menu, MF_POPUP, (UINT_PTR)sm, L"Pantalla");
    }
    AppendMenuW(menu, 0, kCmdFolder, L"Abrir carpeta de clips");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, autostart() ? MF_CHECKED : 0, kCmdAutostart, L"Iniciar con Windows");
    AppendMenuW(menu, 0, kCmdExit, L"Salir");

    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(g_window);
    UINT cmd = (UINT)TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, g_window, nullptr);
    DestroyMenu(menu);

    if (cmd >= kCmdDuration && cmd < kCmdDuration + std::size(kDurations)) {
        g_seconds = kDurations[cmd - kCmdDuration];
        write_int(L"Segundos", g_seconds);
        apply_duration();
        update_tray(NIM_MODIFY);
    } else if (cmd >= kCmdMonitor && cmd < kCmdMonitor + (UINT)mons.n) {
        stop_video();
        lstrcpyW(g_ctx.monitor, mons.name[cmd - kCmdMonitor]);
        write_string(L"Monitor", g_ctx.monitor);
        start_video();
    } else if (cmd == kCmdKey) {
        ask_key();
    } else if (cmd == kCmdFolder) {
        CreateDirectoryW(g_folder, nullptr);
        ShellExecuteW(nullptr, L"open", g_folder, nullptr, nullptr, SW_SHOWNORMAL);
    } else if (cmd == kCmdAutostart) {
        toggle_autostart();
    } else if (cmd == kCmdExit) {
        DestroyWindow(g_window);
    }
}

void on_status(WPARAM status, LPARAM error) {
    bool changed = status != g_status;
    g_status = status;
    update_tray(NIM_MODIFY);
    if (!changed) return;
    wchar_t text[256];
    if (status == kSoftware) {
        notify(L"Tu tarjeta gráfica no ofrece compresión de vídeo, así que la hará la CPU (720p a 30 fps). "
               L"Actualizar el controlador gráfico suele arreglarlo.", NIIF_WARNING);
    } else if (status == kWrongGpu) {
        // En portátiles con dos GPU la pantalla solo se puede capturar desde la integrada.
        wchar_t exe[MAX_PATH];
        DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
        static const wchar_t pref[] = L"GpuPreference=1;";
        if (n && n < MAX_PATH)
            RegSetKeyValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\DirectX\\UserGpuPreferences", exe, REG_SZ, pref,
                            sizeof pref);
        notify(L"Tu equipo tiene dos tarjetas gráficas. Ya está ajustado: cierra Colibrí y ábrelo otra vez.",
               NIIF_WARNING);
    } else if (status == kVideoFailed) {
        wsprintfW(text, L"No se puede grabar la pantalla (error 0x%08X). Se seguirá intentando.", (UINT)error);
        notify(text, NIIF_ERROR);
    }
}

LRESULT CALLBACK window_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_HOTKEY:
        request_save(now100());
        return 0;
    case WM_TIMER:
        if (wp == kSaveTimer) {
            KillTimer(w, kSaveTimer);
            start_save();
        }
        return 0;
    case WM_APP_SAVED:
        WaitForSingleObject(g_saver, INFINITE);
        CloseHandle(g_saver);
        g_saver = nullptr;
        if (wp) {
            MessageBeep(MB_OK);
        } else {
            MessageBeep(MB_ICONERROR);
            notify(L"No se pudo guardar el clip. Comprueba que haya espacio libre en el disco.", NIIF_ERROR);
        }
        if (g_save_next) {
            int64_t at = g_save_next;
            g_save_next = 0;
            request_save(at);
        }
        return 0;
    case WM_APP_STATUS:
        on_status(wp, lp);
        return 0;
    case WM_APP_TRAY:
        if (LOWORD(lp) == WM_RBUTTONUP || LOWORD(lp) == WM_LBUTTONUP) show_menu();
        return 0;
    case WM_APP_AGAIN:
        notify_key(L"Ya está en marcha. Pulsa %s para guardar los últimos %s.");
        return 0;
    case WM_ENDSESSION:
        if (wp && g_saver) WaitForSingleObject(g_saver, 4000);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    if (msg == g_taskbar_created && msg) update_tray(NIM_ADD);  // el Explorador se reinició
    return DefWindowProcW(w, msg, wp, lp);
}

}  // namespace

int64_t qpc_to_100ns(int64_t t) { return t / g_qpf * kSecond + t % g_qpf * kSecond / g_qpf; }
int64_t now100() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return qpc_to_100ns(t.QuadPart);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    CreateMutexW(nullptr, FALSE, L"Local\\ColibriClips");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        PostMessageW(FindWindowW(kClass, nullptr), WM_APP_AGAIN, 0, 0);
        return 0;
    }
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_qpf = f.QuadPart;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (!load_settings()) return 1;
    // Los hilos del codificador son del sistema y con la CPU al 100 % se quedarían
    // sin turno. Colibrí usa menos del 1 %, así que ir primero no frena a nadie.
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    // Si falta RAM, Windows recorta antes la nuestra que la del juego.
    MEMORY_PRIORITY_INFORMATION mp = {MEMORY_PRIORITY_BELOW_NORMAL};
    SetProcessInformation(GetCurrentProcess(), ProcessMemoryPriority, &mp, sizeof mp);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = window_proc;
    wc.hInstance = inst;
    wc.lpszClassName = kClass;
    RegisterClassExW(&wc);
    wc.lpfnWndProc = key_proc;
    wc.lpszClassName = L"ColibriKey";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_APP));
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    RegisterClassExW(&wc);
    g_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    g_window = CreateWindowExW(WS_EX_TOOLWINDOW, kClass, kName, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);

    g_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_video_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_spill_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_ctx.ring = &g_ring;
    g_ctx.window = g_window;
    g_ctx.stop = g_video_stop;
    static Context audio = g_ctx;
    audio.stop = g_stop;

    register_key();
    update_tray(NIM_ADD);
    if (!g_hotkey_ok) notify_key(L"Otro programa ya usa %s. Elige otra tecla desde este icono.");
    else if (!read_int(L"Presentado", 0)) notify_key(L"Listo. Pulsa %s cuando quieras guardar los últimos %s.");
    write_int(L"Presentado", 1);

    g_spill = CreateThread(nullptr, 0, spill_thread, nullptr, 0, nullptr);
    apply_duration();
    start_video();
    g_audio = CreateThread(nullptr, 0, audio_thread, &audio, 0, nullptr);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) DispatchMessageW(&m);

    NOTIFYICONDATAW d = tray_data();
    Shell_NotifyIconW(NIM_DELETE, &d);
    if (g_saver) WaitForSingleObject(g_saver, INFINITE);
    SetEvent(g_stop);
    stop_video();
    HANDLE rest[2] = {g_audio, g_spill};
    WaitForMultipleObjects(2, rest, TRUE, 5000);
    ExitProcess(0);
}
