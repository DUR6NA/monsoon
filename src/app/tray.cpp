#include "app/tray.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <format>
#include <optional>
#include <string>
#include <vector>

#include "base/encoding.hpp"
#include "base/log.hpp"
#include "base/strings.hpp"

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#endif

namespace mn::app {

// ---------------------------------------------------------------------------
// Platform tray icons
// ---------------------------------------------------------------------------
namespace {

enum class Command : u8 { show, toggle, pause_all, resume_all, slow_mode, quit, clicked };
using CommandFn = std::function<void(Command, std::string tag)>;

struct MenuState {
    bool can_pause = false;
    bool can_resume = false;
    bool slow_mode = false;
    bool operator==(const MenuState&) const = default;
};

class TrayIcon {
public:
    virtual ~TrayIcon() = default;
    virtual bool available() const = 0;
    virtual void set_tooltip(const std::string& text) = 0;
    virtual void set_menu(const MenuState& s) = 0;
    // A notification from the icon (Windows). False where notifications go elsewhere.
    virtual bool notify(const Notification&) { return false; }
    // Called about once a second: re-adds an icon the shell refused earlier.
    virtual void retry() {}
};

#ifdef _WIN32

constexpr UINT kCallbackMsg = WM_APP + 0x4D;
constexpr UINT kIconId = 1;
enum : UINT { kIdShow = 1, kIdPause, kIdResume, kIdSlow, kIdQuit };

bool taskbar_is_light() {
    DWORD v = 0, n = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"SystemUsesLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &n) != ERROR_SUCCESS)
        return false;  // older Windows: the taskbar is dark
    return v != 0;
}

HICON make_hicon(const Rgba& img) {
    if (img.width <= 0) return nullptr;
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(bi);
    bi.bV5Width = img.width;
    bi.bV5Height = -img.height;  // top-down
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;
    void* bits = nullptr;
    HDC dc = GetDC(nullptr);
    HBITMAP color = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, dc);
    if (!color || !bits) return nullptr;
    auto* dst = static_cast<u8*>(bits);
    for (size_t i = 0; i < img.pixels.size(); i += 4) {  // RGBA -> BGRA, straight alpha like .ico files
        dst[i + 0] = img.pixels[i + 2];
        dst[i + 1] = img.pixels[i + 1];
        dst[i + 2] = img.pixels[i + 0];
        dst[i + 3] = img.pixels[i + 3];
    }
    std::vector<u8> zeros(static_cast<size_t>((img.width + 15) / 16 * 2 * img.height), 0);
    HBITMAP mask = CreateBitmap(img.width, img.height, 1, 1, zeros.data());
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = mask;
    ii.hbmColor = color;
    HICON icon = CreateIconIndirect(&ii);
    DeleteObject(mask);
    DeleteObject(color);
    return icon;
}

// Copies into a fixed WCHAR field, ending with "…" when it doesn't fit.
template <size_t N>
void copy_w(WCHAR (&dst)[N], std::string_view utf8) {
    std::wstring w = utf8_to_wide(utf8);
    if (w.size() >= N) {
        size_t keep = N - 2;
        if (keep > 0 && w[keep - 1] >= 0xD800 && w[keep - 1] <= 0xDBFF) --keep;  // don't split a surrogate pair
        w.resize(keep);
        w += L'…';
    }
    wcsncpy_s(dst, w.c_str(), _TRUNCATE);
}

// Win32 popup menus only follow dark mode through uxtheme's unnamed exports
// (stable since Windows 10 1903). Used just while our menu is open, so it
// matches the taskbar like Explorer's own menus. 0 = default, 2 = dark, 3 = light.
void set_menu_theme(HWND hwnd, int mode) {
    struct Fns {
        int(WINAPI* set_mode)(int) = nullptr;
        void(WINAPI* flush)() = nullptr;
        bool(WINAPI* allow)(HWND, bool) = nullptr;
    };
    static const Fns fns = [] {
        Fns f;
        using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        auto rtl = nt ? reinterpret_cast<RtlGetVersionFn>(GetProcAddress(nt, "RtlGetVersion")) : nullptr;
        OSVERSIONINFOW vi{};
        vi.dwOSVersionInfoSize = sizeof(vi);
        if (!rtl || rtl(&vi) != 0 || vi.dwBuildNumber < 18362) return f;
        HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!ux) return f;
        f.set_mode = reinterpret_cast<int(WINAPI*)(int)>(GetProcAddress(ux, MAKEINTRESOURCEA(135)));
        f.flush = reinterpret_cast<void(WINAPI*)()>(GetProcAddress(ux, MAKEINTRESOURCEA(136)));
        f.allow = reinterpret_cast<bool(WINAPI*)(HWND, bool)>(GetProcAddress(ux, MAKEINTRESOURCEA(133)));
        return f;
    }();
    if (!fns.set_mode || !fns.flush) return;
    if (fns.allow) fns.allow(hwnd, mode == 2);
    fns.set_mode(mode);
    fns.flush();
}

class WinTray final : public TrayIcon {
public:
    explicit WinTray(CommandFn fn) : fn_(std::move(fn)) {
        taskbar_created_ = RegisterWindowMessageW(L"TaskbarCreated");
        HINSTANCE inst = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &WinTray::proc;
        wc.hInstance = inst;
        wc.lpszClassName = L"MonsoonTrayWindow";
        RegisterClassExW(&wc);  // fails harmlessly if already registered
        // A hidden top-level window, not a message-only one: message-only
        // windows don't receive broadcasts such as TaskbarCreated.
        hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"Monsoon", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, this);
        if (!hwnd_) {
            MN_WARN("app", "tray: couldn't create the tray window ({})", GetLastError());
            return;
        }
        if (taskbar_created_) ChangeWindowMessageFilterEx(hwnd_, taskbar_created_, MSGFLT_ALLOW, nullptr);
        load_icons();
        add();
    }
    ~WinTray() override {
        if (added_) {
            NOTIFYICONDATAW n = base();
            Shell_NotifyIconW(NIM_DELETE, &n);
        }
        if (hwnd_) DestroyWindow(hwnd_);
        if (small_) DestroyIcon(small_);
        if (large_) DestroyIcon(large_);
    }

    bool available() const override { return added_; }

    void set_tooltip(const std::string& text) override {
        tip_ = text;
        if (!added_) return;
        NOTIFYICONDATAW n = base();
        n.uFlags = NIF_TIP | NIF_SHOWTIP;
        copy_w(n.szTip, tip_);
        Shell_NotifyIconW(NIM_MODIFY, &n);
    }

    void set_menu(const MenuState& s) override { menu_ = s; }

    bool notify(const Notification& note) override {
        if (!added_) return false;
        NOTIFYICONDATAW n = base();
        n.uFlags = NIF_INFO | NIF_TIP | NIF_SHOWTIP;
        copy_w(n.szTip, tip_);
        copy_w(n.szInfoTitle, note.title);
        copy_w(n.szInfo, note.body.empty() ? std::string(" ") : note.body);
        n.dwInfoFlags = NIIF_USER | NIIF_LARGE_ICON | NIIF_RESPECT_QUIET_TIME;
        n.hBalloonIcon = large_;
        last_tag_ = note.tag;
        return Shell_NotifyIconW(NIM_MODIFY, &n) != FALSE;
    }

    void retry() override {
        if (!added_ && hwnd_ && GetTickCount64() - last_attempt_ >= 5000) add();
    }

private:
    NOTIFYICONDATAW base() const {
        NOTIFYICONDATAW n{};
        n.cbSize = sizeof(n);
        n.hWnd = hwnd_;
        n.uID = kIconId;
        return n;
    }

    bool add() {
        last_attempt_ = GetTickCount64();
        NOTIFYICONDATAW n = base();
        n.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
        n.uCallbackMessage = kCallbackMsg;
        n.hIcon = small_;
        copy_w(n.szTip, tip_);
        added_ = Shell_NotifyIconW(NIM_ADD, &n) != FALSE;
        if (!added_) {  // a stale icon of ours from before an Explorer restart
            Shell_NotifyIconW(NIM_DELETE, &n);
            added_ = Shell_NotifyIconW(NIM_ADD, &n) != FALSE;
        }
        if (added_) {
            n.uVersion = NOTIFYICON_VERSION_4;
            Shell_NotifyIconW(NIM_SETVERSION, &n);
        }
        return added_;
    }

    // Icons at the sizes the shell uses, in the taskbar's appearance.
    void load_icons() {
        light_ = taskbar_is_light();
        UINT dpi = GetDpiForSystem();
        HICON old_small = small_, old_large = large_;
        small_ = make_hicon(render_mark(GetSystemMetricsForDpi(SM_CXSMICON, dpi), !light_));
        large_ = make_hicon(render_mark(GetSystemMetricsForDpi(SM_CXICON, dpi), !light_));
        if (added_) {
            NOTIFYICONDATAW n = base();
            n.uFlags = NIF_ICON | NIF_TIP | NIF_SHOWTIP;
            n.hIcon = small_;
            copy_w(n.szTip, tip_);
            Shell_NotifyIconW(NIM_MODIFY, &n);
        }
        if (old_small) DestroyIcon(old_small);
        if (old_large) DestroyIcon(old_large);
    }

    void show_menu(int x, int y) {
        HMENU m = CreatePopupMenu();
        if (!m) return;
        AppendMenuW(m, MF_STRING, kIdShow, L"Show Monsoon");
        SetMenuDefaultItem(m, kIdShow, FALSE);
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING | (menu_.can_pause ? MF_ENABLED : MF_GRAYED), kIdPause, L"Pause all");
        AppendMenuW(m, MF_STRING | (menu_.can_resume ? MF_ENABLED : MF_GRAYED), kIdResume, L"Resume all");
        AppendMenuW(m, MF_STRING | (menu_.slow_mode ? MF_CHECKED : MF_UNCHECKED), kIdSlow, L"Slow mode");
        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(m, MF_STRING, kIdQuit, L"Quit");
        set_menu_theme(hwnd_, taskbar_is_light() ? 3 : 2);
        SetForegroundWindow(hwnd_);  // so a click elsewhere closes the menu
        UINT align = GetSystemMetrics(SM_MENUDROPALIGNMENT) ? TPM_RIGHTALIGN : TPM_LEFTALIGN;
        UINT cmd = static_cast<UINT>(
            TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | align, x, y, hwnd_, nullptr));
        PostMessageW(hwnd_, WM_NULL, 0, 0);
        set_menu_theme(hwnd_, 0);
        DestroyMenu(m);
        switch (cmd) {
            case kIdShow: fn_(Command::show, {}); break;
            case kIdPause: fn_(Command::pause_all, {}); break;
            case kIdResume: fn_(Command::resume_all, {}); break;
            case kIdSlow: fn_(Command::slow_mode, {}); break;
            case kIdQuit: fn_(Command::quit, {}); break;
            default: break;
        }
    }

    bool handle(UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == kCallbackMsg) {
            switch (LOWORD(lp)) {
                case NIN_SELECT:
                case NIN_KEYSELECT: {
                    // A double click arrives as two selects: treat it as one click.
                    ULONGLONG now = GetTickCount64();
                    if (now - last_select_ >= GetDoubleClickTime()) fn_(Command::toggle, {});
                    last_select_ = now;
                    break;
                }
                case WM_CONTEXTMENU:
                    show_menu(static_cast<short>(LOWORD(wp)), static_cast<short>(HIWORD(wp)));
                    break;
                case NIN_BALLOONUSERCLICK: fn_(Command::clicked, last_tag_); break;
                default: break;
            }
            return true;
        }
        if (taskbar_created_ && msg == taskbar_created_) {  // Explorer restarted: the icon is gone
            added_ = false;
            load_icons();
            add();
            return true;
        }
        if (msg == WM_SETTINGCHANGE && lp && std::wstring_view(reinterpret_cast<const wchar_t*>(lp)) == L"ImmersiveColorSet") {
            if (taskbar_is_light() != light_) load_icons();
        }
        return false;
    }

    static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        }
        auto* self = reinterpret_cast<WinTray*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (self && self->hwnd_ == h && self->handle(msg, wp, lp)) return 0;
        return DefWindowProcW(h, msg, wp, lp);
    }

    CommandFn fn_;
    HWND hwnd_ = nullptr;
    UINT taskbar_created_ = 0;
    HICON small_ = nullptr, large_ = nullptr;
    bool light_ = false;
    bool added_ = false;
    ULONGLONG last_attempt_ = 0;
    ULONGLONG last_select_ = 0;
    std::string tip_ = "Monsoon";
    std::string last_tag_;
    MenuState menu_;
};

std::unique_ptr<TrayIcon> make_tray(CommandFn fn) { return std::make_unique<WinTray>(std::move(fn)); }

#else  // Linux: SDL's tray (StatusNotifierItem through appindicator, loaded at runtime)

class SdlTray final : public TrayIcon {
public:
    explicit SdlTray(CommandFn fn) : fn_(std::move(fn)) {
        Rgba img = render_mark(64, false);
        SDL_Surface* icon = SDL_CreateSurfaceFrom(img.width, img.height, SDL_PIXELFORMAT_RGBA32, img.pixels.data(), img.width * 4);
        tray_ = SDL_CreateTray(icon, "Monsoon");
        SDL_DestroySurface(icon);
        if (!tray_) {
            MN_INFO("app", "no tray icon: {}", SDL_GetError());
            return;
        }
        SDL_TrayMenu* menu = SDL_CreateTrayMenu(tray_);
        auto entry = [&](const char* label, SDL_TrayEntryFlags flags) {
            SDL_TrayEntry* e = menu ? SDL_InsertTrayEntryAt(menu, -1, label, flags) : nullptr;
            if (e && label) SDL_SetTrayEntryCallback(e, &SdlTray::on_entry, this);
            return e;
        };
        show_ = entry("Show Monsoon", SDL_TRAYENTRY_BUTTON);
        entry(nullptr, SDL_TRAYENTRY_BUTTON);
        pause_ = entry("Pause all", SDL_TRAYENTRY_BUTTON | SDL_TRAYENTRY_DISABLED);
        resume_ = entry("Resume all", SDL_TRAYENTRY_BUTTON | SDL_TRAYENTRY_DISABLED);
        slow_ = entry("Slow mode", SDL_TRAYENTRY_CHECKBOX);
        entry(nullptr, SDL_TRAYENTRY_BUTTON);
        quit_ = entry("Quit", SDL_TRAYENTRY_BUTTON);
    }
    ~SdlTray() override {
        if (tray_) SDL_DestroyTray(tray_);
    }

    bool available() const override { return tray_ != nullptr; }
    void set_tooltip(const std::string& text) override {
        if (tray_) SDL_SetTrayTooltip(tray_, text.c_str());
    }
    void set_menu(const MenuState& s) override {
        if (!tray_) return;
        if (pause_) SDL_SetTrayEntryEnabled(pause_, s.can_pause);
        if (resume_) SDL_SetTrayEntryEnabled(resume_, s.can_resume);
        if (slow_) SDL_SetTrayEntryChecked(slow_, s.slow_mode);  // SDL doesn't report programmatic changes as clicks
    }

private:
    static void SDLCALL on_entry(void* userdata, SDL_TrayEntry* e) {
        auto* self = static_cast<SdlTray*>(userdata);
        if (e == self->show_) self->fn_(Command::show, {});
        else if (e == self->pause_) self->fn_(Command::pause_all, {});
        else if (e == self->resume_) self->fn_(Command::resume_all, {});
        else if (e == self->slow_) self->fn_(Command::slow_mode, {});
        else if (e == self->quit_) self->fn_(Command::quit, {});
    }

    CommandFn fn_;
    SDL_Tray* tray_ = nullptr;
    SDL_TrayEntry *show_ = nullptr, *pause_ = nullptr, *resume_ = nullptr, *slow_ = nullptr, *quit_ = nullptr;
};

std::unique_ptr<TrayIcon> make_tray(CommandFn fn) { return std::make_unique<SdlTray>(std::move(fn)); }

#endif

i64 now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

}  // namespace

// ---------------------------------------------------------------------------
// Controller
// ---------------------------------------------------------------------------
struct TrayController::Impl : std::enable_shared_from_this<Impl> {
    SDL_Window* window;
    engine::Client& client;
    Hooks hooks;
    std::unique_ptr<TrayIcon> tray;
    std::unique_ptr<DesktopNotifier> notifier;
    TorrentEventWatcher watcher;
    bool hidden = false;
#ifdef _WIN32
    bool host_ok = true;  // the shell is the host; TrayIcon::available() says whether the icon is in
#else
    bool host_ok = false;  // until D-Bus confirms a StatusNotifier host
#endif
    bool host_known = false;
    u64 last_gen = ~u64{0};
    std::optional<MenuState> menu;
    std::string tip;
    TimePoint tip_at{};
    std::atomic<i64> focus_lost_at{0};  // ms, steady clock

    Impl(SDL_Window* w, engine::Client& c, Hooks h) : window(w), client(c), hooks(std::move(h)) {}

    ~Impl() {
        SDL_RemoveEventWatch(&Impl::watch, this);
        notifier.reset();  // joins its worker before anything it might call goes away
        tray.reset();
    }

    void init() {
        std::weak_ptr<Impl> weak = weak_from_this();
        auto post = hooks.post;
        SDL_AddEventWatch(&Impl::watch, this);
        // Tray callbacks arrive inside SDL's event pump: run them from the main queue.
        tray = make_tray([weak, post](Command c, std::string tag) {
            post([weak, c, tag = std::move(tag)] {
                if (auto self = weak.lock()) self->run(c, tag);
            });
        });
#ifndef _WIN32
        notifier = DesktopNotifier::create(
            [weak, post](std::string tag) {
                post([weak, tag = std::move(tag)] {
                    if (auto self = weak.lock()) self->run(Command::clicked, tag);
                });
            },
            render_mark(48, false));
        if (notifier && tray && tray->available()) {
            notifier->check_tray_host([weak, post](bool ok) {
                post([weak, ok] {
                    if (auto self = weak.lock()) self->on_tray_host(ok);
                });
            });
        } else {
            host_known = true;
        }
#endif
    }

    static bool SDLCALL watch(void* userdata, SDL_Event* e) {
        auto* self = static_cast<Impl*>(userdata);
        if (e->type == SDL_EVENT_WINDOW_FOCUS_LOST && e->window.windowID == SDL_GetWindowID(self->window))
            self->focus_lost_at = now_ms();
        return true;
    }

    bool tray_ready() const { return tray && tray->available() && host_ok; }

    void on_tray_host(bool ok) {
        host_known = true;
        host_ok = ok;
        if (!ok) {
            MN_INFO("app", "no system tray host: closing the window quits");
            if (hidden) {  // started hidden, but there's nothing to bring it back from
                SDL_ShowWindow(window);
                SDL_MinimizeWindow(window);
                hidden = false;
            }
        }
    }

    void deliver(const Notification& n) {
#ifdef _WIN32
        bool shown = tray && tray->notify(n);
        MN_INFO("app", "notification{}: {}", shown ? "" : " (no tray icon to show it)", n.title);
#else
        MN_INFO("app", "notification: {}", n.title);
        if (notifier) notifier->notify(n);
#endif
    }

    void show() {
        SDL_ShowWindow(window);
        if (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) SDL_RestoreWindow(window);
        SDL_RaiseWindow(window);
#ifdef _WIN32
        if (auto hwnd = static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr)))
            SetForegroundWindow(hwnd);
#endif
        hidden = false;
    }

    void hide() {
        SDL_HideWindow(window);
        hidden = true;
    }

    void run(Command c, const std::string& tag) {
        static const char* names[] = {"show", "toggle", "pause all", "resume all", "slow mode", "quit", "notification clicked"};
        MN_INFO("app", "tray: {}", names[static_cast<int>(c)]);
        switch (c) {
            case Command::show: show(); break;
            case Command::toggle: {
                // Clicking the icon takes focus from the window first, so "focused"
                // means "had focus a moment ago".
                SDL_WindowFlags f = SDL_GetWindowFlags(window);
                bool shown = !hidden && !(f & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED));
                bool focused = (f & SDL_WINDOW_INPUT_FOCUS) || now_ms() - focus_lost_at.load() < 700;
                if (shown && focused) hide();
                else show();
                MN_INFO("app", "tray: window {}", hidden ? "hidden" : "shown");
                break;
            }
            case Command::pause_all: client.pause_all(); break;
            case Command::resume_all: client.resume_all(); break;
            case Command::slow_mode: {
                auto snap = client.snapshot();
                client.set_alt_speed(!(snap && snap->alt_speed));
                break;
            }
            case Command::quit: {
                SDL_Event e{};
                e.type = SDL_EVENT_QUIT;
                SDL_PushEvent(&e);
                break;
            }
            case Command::clicked:
                show();
                if (auto id = engine::TorrentId::from_hex(tag); id && hooks.show_torrent) hooks.show_torrent(*id);
                break;
        }
    }

    void tick() {
        if (tray) tray->retry();
        auto snap = client.snapshot();
        if (!snap) return;
        TimePoint now = Clock::now();
        if (snap->generation != last_gen) {
            last_gen = snap->generation;
            auto events = watcher.update(*snap, now);
            if (!events.empty()) {
                bool focused = !hidden && (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS);
                if (!focused && client.settings().notifications)
                    for (const auto& n : describe(events)) deliver(n);
            }
            MenuState m;
            for (const auto& t : snap->torrents) {
                if (t.activity == engine::Activity::paused) m.can_resume = true;
                else m.can_pause = true;
            }
            m.slow_mode = snap->alt_speed;
            if (tray && (!menu || !(*menu == m))) {
                menu = m;
                tray->set_menu(m);
            }
        }
        if (tray && now - tip_at >= std::chrono::seconds(1)) {
            tip_at = now;
            std::string t = std::format("Monsoon — ↓ {} ↑ {}", format_rate(snap->down_rate), format_rate(snap->up_rate));
            if (t != tip) {
                tip = std::move(t);
                tray->set_tooltip(tip);
            }
        }
    }
};

TrayController::TrayController(SDL_Window* window, engine::Client& client, Hooks hooks)
    : impl_(std::make_shared<Impl>(window, client, std::move(hooks))) {
    impl_->init();
}

TrayController::~TrayController() = default;

bool TrayController::start_hidden(bool minimized) {
    Impl& m = *impl_;
    if (!minimized || !m.tray || !m.tray->available() || !m.client.settings().close_to_tray) return false;
    if (m.host_known && !m.host_ok) return false;
    // On Linux the tray host check may still be running; if it finds no host,
    // the window appears minimized instead.
    m.hidden = true;
    return true;
}

bool TrayController::close_to_tray() {
    Impl& m = *impl_;
    engine::Settings s = m.client.settings();
    if (!s.close_to_tray || !m.tray_ready()) return false;
    m.hide();
    if (!s.tray_hint_shown) {
#ifdef _WIN32
        const char* how = "Downloads keep going. Click the icon to open Monsoon, or right-click it to quit.";
#else
        const char* how = "Downloads keep going. Open Monsoon or quit it from the tray icon's menu.";
#endif
        m.deliver({"Monsoon is still running in the tray", how, {}, false});
        s.tray_hint_shown = true;
        m.client.apply_settings(s);
    }
    return true;
}

bool TrayController::window_hidden() const { return impl_->hidden; }

void TrayController::show_window() { impl_->show(); }

void TrayController::tick() { impl_->tick(); }

}  // namespace mn::app
