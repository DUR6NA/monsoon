// Monsoon's Windows installer: one click, per user, no admin rights.
//
//   Monsoon-Setup.exe                  installs (or updates) and opens Monsoon
//   Monsoon-Setup.exe /S               silent: no window, doesn't open Monsoon
//   uninstall.exe --uninstall [/S]     removes it (torrents and settings are kept)
//
// It installs to %LOCALAPPDATA%\Programs\Monsoon, adds Start menu and desktop
// shortcuts and an "Installed apps" entry, and copies itself (minus the payload)
// as uninstall.exe. It doesn't take over magnet links or .torrent files: the
// app's "Make default" does that when asked.
//
// Testing: --dir PATH --no-shortcuts --no-registry --no-launch, and
// --render OUT.bmp light|dark PROGRESS "STATUS" draws the window to a bitmap.
#include <windows.h>

#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "uuid.lib")

#define MN_WIDEN2(x) L##x
#define MN_WIDEN(x) MN_WIDEN2(x)

namespace {

constexpr int kIconId = 1;
constexpr int kPayloadId = 100;  // monsoon.exe (RCDATA)
constexpr int kSerifId = 101;    // the display serif (RCDATA)
constexpr wchar_t kVersion[] = MN_WIDEN(MONSOON_VERSION);
constexpr wchar_t kUninstallKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Monsoon";
constexpr UINT kMsgProgress = WM_APP + 1;  // wParam: permille, lParam: status index
constexpr UINT kMsgDone = WM_APP + 2;      // wParam: 1 ok, 0 failed

HINSTANCE g_inst = nullptr;

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

std::wstring known_folder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::wstring s;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p))) s = p;
    CoTaskMemFree(p);
    return s;
}

std::wstring self_path() {
    std::wstring buf(32768, L'\0');
    DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    buf.resize(n);
    return buf;
}

std::wstring last_error_text(DWORD code) {
    wchar_t* msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0,
                   reinterpret_cast<wchar_t*>(&msg), 0, nullptr);
    std::wstring s = msg ? msg : L"unknown error";
    LocalFree(msg);
    while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L'.')) s.pop_back();
    return s;
}

bool file_exists(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// The running app's single-instance mutex (see app/platform.cpp).
std::wstring instance_mutex() {
    wchar_t user[256];
    DWORD len = 256;
    if (!GetUserNameW(user, &len)) wcscpy_s(user, L"user");
    return std::wstring(L"Local\\Monsoon-") + user;
}

bool monsoon_running() {
    HANDLE m = OpenMutexW(SYNCHRONIZE, FALSE, instance_mutex().c_str());
    if (!m) return false;
    CloseHandle(m);
    return true;
}

bool run_and_wait(const std::wstring& exe, const std::wstring& args, DWORD timeout_ms) {
    std::wstring cmd = L"\"" + exe + L"\" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return false;
    WaitForSingleObject(pi.hProcess, timeout_ms);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

// Asks a running Monsoon to quit (with the given monsoon.exe) and waits for it.
bool close_monsoon(const std::wstring& exe) {
    if (!monsoon_running()) return true;
    if (file_exists(exe)) run_and_wait(exe, L"--quit", 5000);
    for (int i = 0; i < 200 && monsoon_running(); ++i) Sleep(100);  // it says goodbye to trackers first
    return !monsoon_running();
}

std::wstring install_dir_default() { return known_folder(FOLDERID_UserProgramFiles) + L"\\Monsoon"; }

// Absolute, with backslashes and no trailing separator (shell APIs reject '/').
std::wstring full_path(std::wstring p) {
    for (auto& c : p)
        if (c == L'/') c = L'\\';
    std::wstring out(32768, L'\0');
    DWORD n = GetFullPathNameW(p.c_str(), static_cast<DWORD>(out.size()), out.data(), nullptr);
    if (n == 0 || n >= out.size()) return p;
    out.resize(n);
    while (out.size() > 3 && out.back() == L'\\') out.pop_back();
    return out;
}

bool make_shortcut(const std::wstring& lnk, const std::wstring& target, const std::wstring& dir) {
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return false;
    link->SetPath(target.c_str());
    link->SetWorkingDirectory(dir.c_str());
    link->SetDescription(L"Monsoon BitTorrent client");
    link->SetIconLocation(target.c_str(), 0);
    IPersistFile* file = nullptr;
    bool ok = SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file))) && SUCCEEDED(file->Save(lnk.c_str(), TRUE));
    if (file) file->Release();
    link->Release();
    return ok;
}

void set_str(HKEY k, const wchar_t* name, const std::wstring& v) {
    RegSetValueExW(k, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(v.c_str()), static_cast<DWORD>((v.size() + 1) * sizeof(wchar_t)));
}
void set_dword(HKEY k, const wchar_t* name, DWORD v) { RegSetValueExW(k, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&v), sizeof(v)); }

std::wstring get_str(HKEY root, const std::wstring& key, const wchar_t* name) {
    wchar_t buf[2048];
    DWORD size = sizeof(buf);
    if (RegGetValueW(root, key.c_str(), name, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return {};
    return buf;
}

std::wstring lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}

// ---------------------------------------------------------------------------
// The window
// ---------------------------------------------------------------------------

struct Palette {
    COLORREF bg, border, text, muted, track, bar, problem;
};

bool system_dark() {
    DWORD v = 1, size = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme",
                 RRF_RT_REG_DWORD, nullptr, &v, &size);
    return v == 0;
}

// The app's theme tokens (ui/theme.cpp): bg, border, text, text_muted, accent.
Palette palette(bool dark) {
    if (dark) return {RGB(0x12, 0x12, 0x11), RGB(0x27, 0x27, 0x24), RGB(0xED, 0xEC, 0xE7), RGB(0xA4, 0xA2, 0x9A), RGB(0x27, 0x27, 0x24), RGB(0x5F, 0xCF, 0xC4), RGB(0xF0, 0x7A, 0x6A)};
    return {RGB(0xF6, 0xF5, 0xF1), RGB(0xE9, 0xE7, 0xE1), RGB(0x1C, 0x1C, 0x1A), RGB(0x68, 0x66, 0x5F), RGB(0xE9, 0xE7, 0xE1), RGB(0x0E, 0x7C, 0x77), RGB(0xC2, 0x41, 0x2D)};
}

struct View {
    bool dark = false;
    float progress = 0;       // shown (animated)
    float target = 0;         // reported by the worker
    std::wstring status = L"Getting ready…";
    bool failed = false;
};

std::wstring g_serif_face;  // "Instrument Serif" once loaded from our resources

void load_serif() {
    HRSRC r = FindResourceW(g_inst, MAKEINTRESOURCEW(kSerifId), MAKEINTRESOURCEW(10) /* RT_RCDATA */);
    if (!r) return;
    HGLOBAL g = LoadResource(g_inst, r);
    void* data = g ? LockResource(g) : nullptr;
    DWORD n = 0;
    if (data && AddFontMemResourceEx(data, SizeofResource(g_inst, r), nullptr, &n) && n > 0) g_serif_face = L"Instrument Serif";
}

HFONT make_font(const wchar_t* face, float px, int weight) {
    return CreateFontW(-static_cast<int>(std::lround(px)), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, face);
}

const wchar_t* sans_face() {
    // Segoe UI Variable on Windows 11, Segoe UI before.
    static std::wstring face = [] {
        HDC dc = GetDC(nullptr);
        LOGFONTW lf{};
        lf.lfCharSet = DEFAULT_CHARSET;
        wcscpy_s(lf.lfFaceName, L"Segoe UI Variable Text");
        bool found = false;
        EnumFontFamiliesExW(dc, &lf, [](const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM p) -> int {
            *reinterpret_cast<bool*>(p) = true;
            return 0;
        }, reinterpret_cast<LPARAM>(&found), 0);
        ReleaseDC(nullptr, dc);
        return std::wstring(found ? L"Segoe UI Variable Text" : L"Segoe UI");
    }();
    return face.c_str();
}

constexpr int kWidth = 440, kHeight = 216;  // logical pixels

void paint(HDC dc, int w, int h, float scale, const View& v) {
    Palette p = palette(v.dark);
    auto S = [&](float x) { return static_cast<int>(std::lround(x * scale)); };
    RECT all{0, 0, w, h};
    HBRUSH bg = CreateSolidBrush(p.bg);
    FillRect(dc, &all, bg);
    DeleteObject(bg);
    SetBkMode(dc, TRANSPARENT);

    const int pad = S(32);
    // The mark.
    int mark = S(44);
    HICON icon = nullptr;
    if (SUCCEEDED(LoadIconWithScaleDown(g_inst, MAKEINTRESOURCEW(kIconId), mark, mark, &icon)) && icon) {
        DrawIconEx(dc, pad, pad, icon, mark, mark, 0, nullptr, DI_NORMAL);
        DestroyIcon(icon);
    }
    // Name in the display serif, version underneath.
    HFONT serif = make_font(g_serif_face.empty() ? L"Georgia" : g_serif_face.c_str(), 30.f * scale, FW_NORMAL);
    HFONT small_font = make_font(sans_face(), 12.5f * scale, FW_NORMAL);
    HFONT body = make_font(sans_face(), 13.5f * scale, FW_NORMAL);
    int tx = pad + mark + S(16);
    HGDIOBJ old = SelectObject(dc, serif);
    SetTextColor(dc, p.text);
    RECT r{tx, pad - S(5), w - pad, pad + S(32)};
    DrawTextW(dc, L"Monsoon", -1, &r, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dc, small_font);
    SetTextColor(dc, p.muted);
    r = {tx, pad + S(30), w - pad, pad + S(48)};
    std::wstring ver = std::wstring(L"Version ") + kVersion;
    DrawTextW(dc, ver.c_str(), -1, &r, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);

    // Status and a hairline of progress, like a torrent row.
    int bar_y = h - pad - S(3);
    SelectObject(dc, body);
    SetTextColor(dc, v.failed ? p.problem : p.text);
    r = {pad, bar_y - S(32), w - pad, bar_y - S(10)};
    DrawTextW(dc, v.status.c_str(), -1, &r, DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    if (!v.failed) {
        wchar_t pct[16];
        swprintf_s(pct, L"%d%%", static_cast<int>(std::lround(v.progress * 100)));
        SelectObject(dc, small_font);
        SetTextColor(dc, p.muted);
        DrawTextW(dc, pct, -1, &r, DT_RIGHT | DT_BOTTOM | DT_SINGLELINE | DT_NOPREFIX);
    }
    RECT track{pad, bar_y, w - pad, bar_y + std::max(2, S(3))};
    HBRUSH tb = CreateSolidBrush(p.track);
    FillRect(dc, &track, tb);
    DeleteObject(tb);
    RECT fill = track;
    fill.right = track.left + static_cast<LONG>(std::lround((track.right - track.left) * std::clamp(v.progress, 0.f, 1.f)));
    HBRUSH fb = CreateSolidBrush(v.failed ? p.problem : p.bar);
    if (fill.right > fill.left) FillRect(dc, &fill, fb);
    DeleteObject(fb);

    // Hairline border (the window has no frame of its own).
    HBRUSH bb = CreateSolidBrush(p.border);
    FrameRect(dc, &all, bb);
    DeleteObject(bb);

    SelectObject(dc, old);
    DeleteObject(serif);
    DeleteObject(small_font);
    DeleteObject(body);
}

struct Ui {
    HWND hwnd = nullptr;
    View view;
    std::wstring error;
    bool success = false;
};
Ui* g_ui = nullptr;

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_NCCALCSIZE:
            if (wp) return 0;  // the whole window is client area (no caption)
            break;
        case WM_NCHITTEST:
            return HTCAPTION;  // drag anywhere
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc;
            GetClientRect(hwnd, &rc);
            HDC mem = CreateCompatibleDC(dc);
            HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
            HGDIOBJ old = SelectObject(mem, bmp);
            paint(mem, rc.right, rc.bottom, static_cast<float>(GetDpiForWindow(hwnd)) / 96.f, g_ui->view);
            BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old);
            DeleteObject(bmp);
            DeleteDC(mem);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_TIMER: {
            View& v = g_ui->view;
            float d = v.target - v.progress;
            if (std::fabs(d) > 0.001f) {
                v.progress += d * 0.22f + (d > 0 ? 0.002f : -0.002f);
                if ((d > 0 && v.progress > v.target) || (d < 0 && v.progress < v.target)) v.progress = v.target;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case kMsgProgress: {
            static const wchar_t* texts[] = {L"Getting ready…", L"Closing Monsoon…", L"Installing…", L"Updating…", L"Opening Monsoon…"};
            g_ui->view.target = static_cast<float>(wp) / 1000.f;
            if (lp >= 0 && lp < static_cast<LPARAM>(std::size(texts))) g_ui->view.status = texts[lp];
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case kMsgDone:
            g_ui->success = wp != 0;
            if (!g_ui->success) {
                g_ui->view.failed = true;
                g_ui->view.status = L"Couldn't install Monsoon";
                InvalidateRect(hwnd, nullptr, FALSE);
                MessageBoxW(hwnd, g_ui->error.c_str(), L"Monsoon", MB_OK | MB_ICONERROR);
                DestroyWindow(hwnd);
            } else {
                g_ui->view.target = 1.f;
                SetTimer(hwnd, 2, 450, nullptr);  // let the bar finish, then go
            }
            return 0;
        case WM_DPICHANGED: {
            const RECT* r = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

LRESULT CALLBACK wnd_proc_outer(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_TIMER && wp == 2) {
        KillTimer(hwnd, 2);
        DestroyWindow(hwnd);
        return 0;
    }
    return wnd_proc(hwnd, msg, wp, lp);
}

HWND create_window(Ui& ui) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc_outer;
    wc.hInstance = g_inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(g_inst, MAKEINTRESOURCEW(kIconId));
    wc.lpszClassName = L"MonsoonSetup";
    RegisterClassExW(&wc);

    // Centre on the monitor under the mouse, at that monitor's DPI.
    POINT pt;
    GetCursorPos(&pt);
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    UINT dpi = 96;
    if (HMODULE shcore = LoadLibraryW(L"shcore.dll")) {
        using Fn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        if (auto fn = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(shcore, "GetDpiForMonitor")))) {
            UINT dx = 96, dy = 96;
            if (SUCCEEDED(fn(mon, 0, &dx, &dy))) dpi = dx;
        }
    }
    int w = MulDiv(kWidth, static_cast<int>(dpi), 96), h = MulDiv(kHeight, static_cast<int>(dpi), 96);
    const RECT& wa = mi.rcWork;
    int x = wa.left + (wa.right - wa.left - w) / 2, y = wa.top + (wa.bottom - wa.top - h) / 2;
    HWND hwnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"Monsoon Setup", WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                                x, y, w, h, nullptr, nullptr, g_inst, nullptr);
    if (!hwnd) return nullptr;
    ui.hwnd = hwnd;
    DWORD corner = 3;  // DWMWCP_ROUNDSMALL: the app's near-square corners
    DwmSetWindowAttribute(hwnd, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &corner, sizeof(corner));
    BOOL dark = ui.view.dark;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
    MARGINS m{0, 0, 0, 1};  // keeps the DWM shadow without a visible frame
    DwmExtendFrameIntoClientArea(hwnd, &m);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    SetTimer(hwnd, 1, 16, nullptr);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    return hwnd;
}

// ---------------------------------------------------------------------------
// Install
// ---------------------------------------------------------------------------

struct Options {
    std::wstring dir;
    bool uninstall = false;
    bool silent = false;
    bool shortcuts = true;
    bool registry = true;
    bool launch = true;
};

struct Reporter {
    HWND hwnd = nullptr;
    void operator()(int permille, int status) const {
        if (hwnd) PostMessageW(hwnd, kMsgProgress, static_cast<WPARAM>(permille), status);
    }
};

// Writes monsoon.exe from our resources.
bool write_payload(const std::wstring& path, const Reporter& report, int from, int to, std::wstring& error) {
    HRSRC r = FindResourceW(g_inst, MAKEINTRESOURCEW(kPayloadId), MAKEINTRESOURCEW(10));
    HGLOBAL g = r ? LoadResource(g_inst, r) : nullptr;
    const auto* data = static_cast<const BYTE*>(g ? LockResource(g) : nullptr);
    DWORD size = r ? SizeofResource(g_inst, r) : 0;
    if (!data || size == 0) {
        error = L"This installer is damaged (the app is missing from it). Download it again.";
        return false;
    }
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) {
        error = L"Couldn't write " + path + L": " + last_error_text(GetLastError()) + L".";
        return false;
    }
    const DWORD chunk = 256 * 1024;
    for (DWORD off = 0; off < size; off += chunk) {
        DWORD n = std::min(chunk, size - off), w = 0;
        if (!WriteFile(f, data + off, n, &w, nullptr) || w != n) {
            error = L"Couldn't write " + path + L": " + last_error_text(GetLastError()) + L".";
            CloseHandle(f);
            DeleteFileW(path.c_str());
            return false;
        }
        report(from + static_cast<int>(static_cast<long long>(to - from) * (off + n) / size), -1);
    }
    FlushFileBuffers(f);
    CloseHandle(f);
    return true;
}

// Copies this program as the uninstaller, without the 8 MB payload.
void write_uninstaller(const std::wstring& dir) {
    std::wstring tmp = dir + L"\\uninstall.exe.new", dst = dir + L"\\uninstall.exe";
    if (!CopyFileW(self_path().c_str(), tmp.c_str(), FALSE)) return;
    if (HANDLE h = BeginUpdateResourceW(tmp.c_str(), FALSE)) {
        bool ok = UpdateResourceW(h, MAKEINTRESOURCEW(10), MAKEINTRESOURCEW(kPayloadId), MAKELANGID(LANG_NEUTRAL, SUBLANG_NEUTRAL), nullptr, 0);
        EndUpdateResourceW(h, !ok);
    }
    MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);
}

DWORD dir_size_kb(const std::wstring& dir) {
    unsigned long long total = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) total += (static_cast<unsigned long long>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return static_cast<DWORD>(total / 1024);
}

void register_uninstall(const Options& o) {
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kUninstallKey, 0, nullptr, 0, KEY_WRITE, nullptr, &k, nullptr) != ERROR_SUCCESS) return;
    std::wstring exe = o.dir + L"\\monsoon.exe", un = o.dir + L"\\uninstall.exe";
    set_str(k, L"DisplayName", L"Monsoon");
    set_str(k, L"DisplayVersion", kVersion);
    set_str(k, L"Publisher", L"Monsoon");
    set_str(k, L"DisplayIcon", exe + L",0");
    set_str(k, L"InstallLocation", o.dir);
    set_str(k, L"UninstallString", L"\"" + un + L"\" --uninstall");
    set_str(k, L"QuietUninstallString", L"\"" + un + L"\" --uninstall /S");
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t date[16];
    swprintf_s(date, L"%04u%02u%02u", t.wYear, t.wMonth, t.wDay);
    set_str(k, L"InstallDate", date);
    set_dword(k, L"EstimatedSize", dir_size_kb(o.dir));
    set_dword(k, L"NoModify", 1);
    set_dword(k, L"NoRepair", 1);
    RegCloseKey(k);
}

bool install(const Options& o, const Reporter& report, std::wstring& error) {
    report(20, 0);
    if (SHCreateDirectoryExW(nullptr, o.dir.c_str(), nullptr) != ERROR_SUCCESS && GetFileAttributesW(o.dir.c_str()) == INVALID_FILE_ATTRIBUTES) {
        error = L"Couldn't create " + o.dir + L": " + last_error_text(GetLastError()) + L".";
        return false;
    }
    std::wstring exe = o.dir + L"\\monsoon.exe", fresh = o.dir + L"\\monsoon.exe.new";
    bool updating = file_exists(exe);
    if (!write_payload(fresh, report, 60, 700, error)) return false;
    if (monsoon_running()) {
        report(720, 1);
        // The new copy knows how to ask the running one to quit.
        if (!close_monsoon(fresh)) {
            DeleteFileW(fresh.c_str());
            error = L"Monsoon is still running. Close it (right-click its tray icon › Quit) and run the installer again.";
            return false;
        }
    }
    report(760, updating ? 3 : 2);
    bool moved = false;
    for (int i = 0; i < 50 && !moved; ++i) {  // the old process may take a moment to release its file
        moved = MoveFileExW(fresh.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        if (!moved) Sleep(100);
    }
    if (!moved) {
        error = L"Couldn't replace " + exe + L": " + last_error_text(GetLastError()) + L".";
        DeleteFileW(fresh.c_str());
        return false;
    }
    report(820, -1);
    write_uninstaller(o.dir);
    report(880, -1);
    if (o.shortcuts) {
        make_shortcut(known_folder(FOLDERID_Programs) + L"\\Monsoon.lnk", exe, o.dir);
        make_shortcut(known_folder(FOLDERID_Desktop) + L"\\Monsoon.lnk", exe, o.dir);
    }
    report(940, -1);
    if (o.registry) register_uninstall(o);
    report(980, o.launch ? 4 : -1);
    if (o.launch) {
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        std::wstring cmd = L"\"" + exe + L"\"";
        if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, o.dir.c_str(), &si, &pi)) {
            AllowSetForegroundWindow(pi.dwProcessId);
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
        }
    }
    report(1000, -1);
    return true;
}

// ---------------------------------------------------------------------------
// Uninstall
// ---------------------------------------------------------------------------

void delete_if_ours(const std::wstring& lnk, const std::wstring& exe) {
    // Only remove shortcuts that point at this installation.
    IShellLinkW* link = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link)))) return;
    IPersistFile* file = nullptr;
    wchar_t target[MAX_PATH * 4] = L"";
    if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file))) && SUCCEEDED(file->Load(lnk.c_str(), STGM_READ)))
        link->GetPath(target, static_cast<int>(std::size(target)), nullptr, SLGP_RAWPATH);
    if (file) file->Release();
    link->Release();
    if (lower(target) == lower(exe)) DeleteFileW(lnk.c_str());
}

void remove_associations(const std::wstring& exe) {
    // Undo the app's "Make default" (app/platform.cpp), but only where it points at this copy.
    const std::wstring classes = L"Software\\Classes\\";
    std::wstring ours = lower(exe);
    auto points_here = [&](const std::wstring& key) {
        return lower(get_str(HKEY_CURRENT_USER, classes + key + L"\\shell\\open\\command", nullptr)).find(ours) != std::wstring::npos;
    };
    bool changed = false;
    if (points_here(L"magnet")) {
        RegDeleteTreeW(HKEY_CURRENT_USER, (classes + L"magnet").c_str());
        changed = true;
    }
    if (points_here(L"Monsoon.Torrent")) {
        changed = true;
        if (get_str(HKEY_CURRENT_USER, classes + L".torrent", nullptr) == L"Monsoon.Torrent") {
            HKEY k;
            if (RegOpenKeyExW(HKEY_CURRENT_USER, (classes + L".torrent").c_str(), 0, KEY_SET_VALUE, &k) == ERROR_SUCCESS) {
                RegDeleteValueW(k, nullptr);
                RegCloseKey(k);
            }
        }
        RegDeleteTreeW(HKEY_CURRENT_USER, (classes + L"Monsoon.Torrent").c_str());
        RegDeleteTreeW(HKEY_CURRENT_USER, L"Software\\Monsoon\\Capabilities");
        HKEY ra;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\RegisteredApplications", 0, KEY_SET_VALUE, &ra) == ERROR_SUCCESS) {
            RegDeleteValueW(ra, L"Monsoon");
            RegCloseKey(ra);
        }
    }
    // Tell Explorer, without waiting on it (a hung window can block this for minutes).
    if (changed) SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST | SHCNF_FLUSHNOWAIT, nullptr, nullptr);
}

int uninstall(const Options& o) {
    std::wstring dir = o.dir;
    std::wstring exe = dir + L"\\monsoon.exe";
    if (!o.silent &&
        MessageBoxW(nullptr,
                    L"Remove Monsoon from this computer?\n\nYour downloaded files stay where they are, and your torrents and "
                    L"settings are kept in case you install it again.",
                    L"Uninstall Monsoon", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES)
        return 1;
    if (!close_monsoon(exe)) {
        if (!o.silent) MessageBoxW(nullptr, L"Monsoon is still running. Quit it from its tray icon and try again.", L"Uninstall Monsoon", MB_OK | MB_ICONWARNING);
        return 1;
    }
    delete_if_ours(known_folder(FOLDERID_Programs) + L"\\Monsoon.lnk", exe);
    delete_if_ours(known_folder(FOLDERID_Desktop) + L"\\Monsoon.lnk", exe);
    remove_associations(exe);
    // The "Installed apps" entry, if it's this installation's.
    if (lower(get_str(HKEY_CURRENT_USER, kUninstallKey, L"InstallLocation")) == lower(dir)) RegDeleteTreeW(HKEY_CURRENT_USER, kUninstallKey);
    for (int i = 0; i < 30 && file_exists(exe) && !DeleteFileW(exe.c_str()); ++i) Sleep(100);
    if (!o.silent) MessageBoxW(nullptr, L"Monsoon has been removed.", L"Uninstall Monsoon", MB_OK | MB_ICONINFORMATION);
    // This program lives in the folder it removes: let cmd delete both once we've exited.
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    SetCurrentDirectoryW(tmp);
    std::wstring sys = known_folder(FOLDERID_System);
    std::wstring cmd = L"\"" + sys + L"\\cmd.exe\" /c ping 127.0.0.1 -n 3 > nul & rmdir /s /q \"" + dir + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, tmp, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    return 0;
}

// --render OUT.bmp light|dark PROGRESS "STATUS": the window as a bitmap (docs, tests).
int render(const std::wstring& out, bool dark, float progress, const std::wstring& status, float scale) {
    View v;
    v.dark = dark;
    v.progress = v.target = progress;
    v.status = status;
    int w = static_cast<int>(kWidth * scale), h = static_cast<int>(kHeight * scale);
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    void* bits = nullptr;
    HDC mem = CreateCompatibleDC(nullptr);
    HBITMAP bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ old = SelectObject(mem, bmp);
    paint(mem, w, h, scale, v);
    GdiFlush();
    BITMAPFILEHEADER fh{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(bi.bmiHeader);
    fh.bfSize = fh.bfOffBits + static_cast<DWORD>(w * h * 4);
    FILE* f = nullptr;
    int rc = 1;
    if (_wfopen_s(&f, out.c_str(), L"wb") == 0 && f) {
        fwrite(&fh, sizeof(fh), 1, f);
        fwrite(&bi.bmiHeader, sizeof(bi.bmiHeader), 1, f);
        fwrite(bits, 4, static_cast<size_t>(w) * static_cast<size_t>(h), f);
        fclose(f);
        rc = 0;
    }
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    return rc;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    g_inst = inst;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    load_serif();

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--uninstall") o.uninstall = true;
        else if (a == L"/S" || a == L"--silent") o.silent = true;
        else if (a == L"--dir" && i + 1 < argc) o.dir = argv[++i];
        else if (a == L"--no-shortcuts") o.shortcuts = false;
        else if (a == L"--no-registry") o.registry = false;
        else if (a == L"--no-launch") o.launch = false;
        else if (a == L"--render" && i + 4 < argc) {
            std::wstring out = argv[i + 1];
            bool dark = std::wstring(argv[i + 2]) == L"dark";
            float progress = static_cast<float>(_wtof(argv[i + 3]));
            std::wstring status = argv[i + 4];
            float scale = i + 5 < argc ? static_cast<float>(_wtof(argv[i + 5])) : 2.f;
            return render(out, dark, progress, status, scale > 0 ? scale : 2.f);
        }
    }
    LocalFree(argv);

    if (o.uninstall) {
        if (o.dir.empty()) {  // the folder this uninstaller lives in
            std::wstring self = self_path();
            o.dir = self.substr(0, self.find_last_of(L'\\'));
        }
        o.dir = full_path(o.dir);
        int rc = uninstall(o);
        CoUninitialize();
        return rc;
    }

    if (o.dir.empty()) o.dir = install_dir_default();
    o.dir = full_path(o.dir);
    if (o.silent) o.launch = false;
    std::wstring error;
    if (o.silent) {
        bool ok = install(o, Reporter{}, error);
        CoUninitialize();
        return ok ? 0 : 1;
    }

    Ui ui;
    ui.view.dark = system_dark();
    g_ui = &ui;
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);
    if (!create_window(ui)) return 1;
    std::thread worker([&ui, &o] {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        Sleep(250);  // let the window appear before the work starts
        bool ok = install(o, Reporter{ui.hwnd}, ui.error);
        PostMessageW(ui.hwnd, kMsgDone, ok ? 1 : 0, 0);
        CoUninitialize();
    });
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    worker.join();
    CoUninitialize();
    return ui.success ? 0 : 1;
}
