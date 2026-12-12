// Monsoon entry point: window, renderer, input translation and the main loop.
//
//   monsoon [magnet | file.torrent ...]
//   monsoon --demo                         simulated session (no network)
//   monsoon --screenshot out.png [--size 1360x860] [--scale 1] [--theme light|dark]
//           [--select N] [--tab overview|health|peers|trackers|files] [--filter all|downloading|...]
//           [--settings] [--add] [--frames N] [--backend auto|gpu|gl]
//   monsoon mcp [--state DIR]              MCP server on stdio for AI agents (bridges to the
//                                          running app, starting it minimized if needed)
//   --state DIR                            separate profile: own state, own instance and agent channel
//   monsoon --headless                     engine + agent channel, no window (servers)
//   monsoon --minimized                    start minimized (hidden in the tray when "keep running
//                                          in the tray" is on)
//   monsoon --quit                         ask the running Monsoon to exit
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <deque>
#include <span>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "app/app.hpp"
#include "app/demo.hpp"
#include "app/mcp.hpp"
#include "app/platform.hpp"
#include "app/tray.hpp"
#include "base/log.hpp"
#include "base/strings.hpp"
#include "engine/client.hpp"
#include "engine/session.hpp"
#include "font/text.hpp"
#include "gfx/renderer.hpp"
#include "ui/painter.hpp"
#include "ui/ui.hpp"

#ifdef _WIN32
#include <dwmapi.h>
#include <windows.h>
#else
#include <signal.h>
#include <time.h>
#endif

namespace mn::app {
std::unique_ptr<engine::Client> make_engine_client(const std::string& state_dir, std::string& error);
std::span<const unsigned char> display_font_data();
}

using namespace mn;

namespace {

struct Options {
    bool demo = false;
    std::string screenshot;
    int width = 1360, height = 860;
    float scale = 0;
    std::string theme = "system";
    int select = -1;
    std::string tab;
    std::string filter;
    bool settings = false;
    int settings_section = -1;
    bool add = false;
    std::string page;    // --page feeds|rules|create
    std::string create;  // --create PATH: open Create torrent and start hashing PATH
    int frames = 45;  // lets enter animations settle before a screenshot
    gfx::Backend backend = gfx::Backend::automatic;
    std::vector<std::string> inputs;
    // Screenshots with the real engine (testing): --engine --state DIR --download-dir DIR --limit KBps --wait SECONDS
    bool engine = false;
    std::string state;
    std::string download_dir;
    i64 limit_kbps = 0;
    double wait = 0;
    bool service = false;    // --headless
    bool minimized = false;
    bool quit = false;
};

Options parse_args(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--demo") o.demo = true;
        else if (a == "--screenshot") o.screenshot = next();
        else if (a == "--size") {
            std::string s = next();
            auto x = s.find('x');
            if (x != std::string::npos) {
                o.width = std::max(320, std::atoi(s.substr(0, x).c_str()));
                o.height = std::max(240, std::atoi(s.substr(x + 1).c_str()));
            }
        } else if (a == "--scale") o.scale = static_cast<float>(std::atof(next().c_str()));
        else if (a == "--theme") o.theme = next();
        else if (a == "--select") o.select = std::atoi(next().c_str());
        else if (a == "--tab") o.tab = next();
        else if (a == "--filter") o.filter = next();
        else if (a == "--settings") {
            o.settings = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') o.settings_section = std::atoi(argv[++i]);
        }
        else if (a == "--add") o.add = true;
        else if (a == "--page") o.page = next();
        else if (a == "--create") o.create = next();
        else if (a == "--frames") o.frames = std::max(1, std::atoi(next().c_str()));
        else if (a == "--engine") o.engine = true;
        else if (a == "--state") o.state = next();
        else if (a == "--download-dir") o.download_dir = next();
        else if (a == "--limit") o.limit_kbps = std::atoll(next().c_str());
        else if (a == "--wait") o.wait = std::atof(next().c_str());
        else if (a == "--headless") o.service = true;
        else if (a == "--minimized") o.minimized = true;
        else if (a == "--quit") o.quit = true;
        else if (a == "--backend") {
            std::string b = next();
            o.backend = b == "gl" ? gfx::Backend::opengl : b == "gpu" ? gfx::Backend::sdl_gpu : gfx::Backend::automatic;
        } else if (!a.empty() && a[0] != '-') o.inputs.push_back(a);
    }
    return o;
}

ui::Key map_key(SDL_Keycode k) {
    switch (k) {
        case SDLK_TAB: return ui::Key::tab;
        case SDLK_RETURN: case SDLK_KP_ENTER: return ui::Key::enter;
        case SDLK_ESCAPE: return ui::Key::escape;
        case SDLK_BACKSPACE: return ui::Key::backspace;
        case SDLK_DELETE: return ui::Key::del;
        case SDLK_LEFT: return ui::Key::left;
        case SDLK_RIGHT: return ui::Key::right;
        case SDLK_UP: return ui::Key::up;
        case SDLK_DOWN: return ui::Key::down;
        case SDLK_HOME: return ui::Key::home;
        case SDLK_END: return ui::Key::end;
        case SDLK_PAGEUP: return ui::Key::page_up;
        case SDLK_PAGEDOWN: return ui::Key::page_down;
        case SDLK_SPACE: return ui::Key::space;
        case SDLK_A: return ui::Key::a;
        case SDLK_C: return ui::Key::c;
        case SDLK_V: return ui::Key::v;
        case SDLK_X: return ui::Key::x;
        case SDLK_Z: return ui::Key::z;
        case SDLK_Y: return ui::Key::y;
        case SDLK_F: return ui::Key::f;
        case SDLK_N: return ui::Key::n;
        case SDLK_O: return ui::Key::o;
        case SDLK_P: return ui::Key::p;
        case SDLK_COMMA: return ui::Key::comma;
        case SDLK_F2: return ui::Key::f2;
        case SDLK_F5: return ui::Key::f5;
        case SDLK_EQUALS: case SDLK_KP_PLUS: return ui::Key::plus;
        case SDLK_MINUS: case SDLK_KP_MINUS: return ui::Key::minus;
        default: return ui::Key::none;
    }
}

// Results from async OS dialogs / other instances, delivered on the main thread.
struct MainQueue {
    std::mutex mu;
    std::deque<std::function<void()>> jobs;
    Uint32 wake_event = 0;
    void post(std::function<void()> fn) {
        {
            std::lock_guard lk(mu);
            jobs.push_back(std::move(fn));
        }
        SDL_Event e{};
        e.type = wake_event;
        SDL_PushEvent(&e);
    }
    void run() {
        std::deque<std::function<void()>> todo;
        {
            std::lock_guard lk(mu);
            todo.swap(jobs);
        }
        for (auto& j : todo) j();
    }
};
MainQueue g_main;
app::App* g_app = nullptr;  // main thread only
app::TrayController* g_tray = nullptr;  // main thread only

void style_native_titlebar(SDL_Window* w, bool dark, ui::Color bg) {
#ifdef _WIN32
    HWND hwnd = static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(w), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (!hwnd) return;
    BOOL d = dark ? TRUE : FALSE;
    DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &d, sizeof(d));
    COLORREF cap = RGB(static_cast<int>(bg.r * 255), static_cast<int>(bg.g * 255), static_cast<int>(bg.b * 255));
    DwmSetWindowAttribute(hwnd, 35 /*DWMWA_CAPTION_COLOR*/, &cap, sizeof(cap));
    COLORREF border = cap;
    DwmSetWindowAttribute(hwnd, 34 /*DWMWA_BORDER_COLOR*/, &border, sizeof(border));
#else
    (void)w;
    (void)dark;
    (void)bg;
#endif
}

struct Window {
    SDL_Window* window = nullptr;
    std::unique_ptr<gfx::Renderer> renderer;
};

// Title bar / taskbar / dock icon: the same mark as the sidebar and the tray,
// drawn at several sizes so the system can pick a sharp one.
void set_window_icon(SDL_Window* window) {
    auto surface_of = [](const app::Rgba& img) -> SDL_Surface* {
        SDL_Surface* s = SDL_CreateSurface(img.width, img.height, SDL_PIXELFORMAT_RGBA32);
        if (!s) return nullptr;
        for (int y = 0; y < img.height; ++y)
            std::memcpy(static_cast<u8*>(s->pixels) + static_cast<size_t>(y) * static_cast<size_t>(s->pitch),
                        img.pixels.data() + static_cast<size_t>(y) * static_cast<size_t>(img.width) * 4, static_cast<size_t>(img.width) * 4);
        return s;
    };
    SDL_Surface* icon = surface_of(app::render_mark(256, false));
    if (!icon) return;
    for (int size : {16, 24, 32, 48, 64, 128})
        if (SDL_Surface* alt = surface_of(app::render_mark(size, false))) {
            SDL_AddSurfaceAlternateImage(icon, alt);
            SDL_DestroySurface(alt);
        }
    SDL_SetWindowIcon(window, icon);
    SDL_DestroySurface(icon);
}

Window create_window(const char* title, int w, int h, bool hidden, gfx::Backend pref) {
    auto attempt = [&](gfx::Backend b) -> Window {
        Window out;
        SDL_WindowFlags flags = SDL_WINDOW_HIGH_PIXEL_DENSITY | gfx::Renderer::required_window_flags(b) |
                                (hidden ? SDL_WINDOW_HIDDEN : SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN);
        out.window = SDL_CreateWindow(title, w, h, flags);
        if (!out.window) return out;
        set_window_icon(out.window);
        out.renderer = gfx::Renderer::create(out.window, b);
        if (!out.renderer) {
            SDL_DestroyWindow(out.window);
            out.window = nullptr;
        }
        return out;
    };
    if (pref != gfx::Backend::automatic) return attempt(pref);
    Window w1 = attempt(gfx::Backend::sdl_gpu);
    if (w1.renderer) return w1;
    MN_WARN("app", "SDL_GPU unavailable ({}), falling back to OpenGL", SDL_GetError());
    return attempt(gfx::Backend::opengl);
}

std::unique_ptr<engine::Client> make_client(const Options& opt, std::string& err) {
    if (!opt.state.empty() || !opt.download_dir.empty())
        return engine::make_session_client(opt.state.empty() ? app::state_dir() : opt.state,
                                           opt.download_dir.empty() ? app::default_download_dir() : opt.download_dir, err);
    return app::make_engine_client(app::state_dir(), err);
}

bool wants_quit(const std::vector<std::string>& args) {
    for (const auto& a : args)
        if (a == "--quit") return true;
    return false;
}

// Serves MCP for the running app (or this process, in --headless mode).
struct AgentChannel {
    std::unique_ptr<app::McpServer> mcp;
    std::unique_ptr<app::ControlServer> server;
    void start(engine::Client& client) {
        mcp = std::make_unique<app::McpServer>(client);
        std::string err;
        app::McpServer* m = mcp.get();
        server = app::ControlServer::start([m](std::string_view line) { return m->handle(line); }, err);
        if (!server) MN_WARN("app", "agent channel unavailable: {}", err);
    }
    ~AgentChannel() {
        server.reset();  // joins connection threads before the MCP server goes
        mcp.reset();
    }
};

// `monsoon mcp [--state DIR]`: newline-delimited JSON-RPC between stdio and the app.
int run_mcp_bridge(int argc, char** argv) {
    std::vector<std::string> launch{app::has_display() ? "--minimized" : "--headless"};
    for (int i = 2; i + 1 < argc; ++i)
        if (std::strcmp(argv[i], "--state") == 0) {
            app::set_instance_profile(argv[i + 1]);
            launch.insert(launch.end(), {"--state", argv[i + 1]});
        }
    auto connect = [&launch]() -> std::unique_ptr<app::ControlConnection> {
        if (auto c = app::ControlConnection::connect()) return c;
        if (!app::spawn_detached(app::executable_path(), launch)) return nullptr;
        for (int i = 0; i < 200; ++i) {  // the engine takes a moment to load
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (auto c = app::ControlConnection::connect()) return c;
        }
        return nullptr;
    };
    std::unique_ptr<app::ControlConnection> conn;
    std::string line, reply;
    while (app::stdin_read_line(line)) {
        if (trim(line).empty()) continue;
        bool sent = false;
        for (int attempt = 0; attempt < 2 && !sent; ++attempt) {
            if (!conn) conn = connect();
            if (!conn) break;
            sent = conn->request(line, reply);
            if (!sent) conn.reset();  // Monsoon restarted or closed: reconnect once
        }
        if (!sent) {
            reply.clear();
            auto msg = Json::parse(line);
            if (msg && msg->is_object() && msg->find("id") && msg->find("method")) {
                Json r = Json::object();
                r.set("jsonrpc", "2.0");
                r.set("id", *msg->find("id"));
                Json e = Json::object();
                e.set("code", -32000);
                e.set("message", "Monsoon isn't running and couldn't be started.");
                r.set("error", std::move(e));
                reply = r.dump(-1);
            }
        }
        if (!reply.empty() && !app::stdout_write(reply + "\n")) break;
    }
    return 0;
}

std::atomic<bool> g_stop{false};

#ifdef _WIN32
BOOL WINAPI on_console_ctrl(DWORD) {
    g_stop = true;
    return TRUE;
}
#endif

// `monsoon --headless`: the engine and the agent channel, without a window.
int run_service(const Options& opt) {
#ifndef _WIN32
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &sigs, nullptr);  // before any thread starts
#else
    SetConsoleCtrlHandler(on_console_ctrl, TRUE);
#endif
    std::atomic<engine::Client*> live{nullptr};
    auto instance = app::SingleInstance::acquire(opt.inputs, [&live](std::vector<std::string> args) {
        if (wants_quit(args)) {
            g_stop = true;
            return;
        }
        if (engine::Client* c = live.load())
            for (const auto& a : args)
                if (!a.empty() && a[0] != '-') {
                    engine::AddRequest req;
                    req.source = a;
                    c->add(req);
                }
    });
    if (!instance) {
        std::fprintf(stderr, "Monsoon is already running; passed the arguments to it.\n");
        return 0;
    }
    std::string err;
    auto client = make_client(opt, err);
    if (!client) {
        std::fprintf(stderr, "Monsoon couldn't start its engine: %s\n", err.c_str());
        return 1;
    }
    if (opt.limit_kbps > 0) {
        auto st = client->settings();
        st.down_limit = opt.limit_kbps * 1024;
        client->apply_settings(st);
    }
    for (const auto& in : opt.inputs) {
        engine::AddRequest req;
        req.source = in;
        if (Error e = client->add(req)) std::fprintf(stderr, "Couldn't add %s: %s\n", in.c_str(), e.message().c_str());
    }
    live = client.get();
    {
        AgentChannel agents;
        agents.start(*client);
        std::fprintf(stderr, "Monsoon is running without a window. Agents connect with \"monsoon mcp\"; stop with Ctrl+C or \"monsoon --quit\".\n");
        while (!g_stop) {
#ifndef _WIN32
            timespec ts{0, 250'000'000};
            if (sigtimedwait(&sigs, nullptr, &ts) > 0) g_stop = true;
#else
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
#endif
        }
        std::fprintf(stderr, "Stopping...\n");
    }
    live = nullptr;
    client.reset();
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && std::strcmp(argv[1], "mcp") == 0) return run_mcp_bridge(argc, argv);
    Options opt = parse_args(argc, argv);
    app::set_instance_profile(opt.state);  // --state DIR runs as its own instance
    if (opt.quit) {
        // Nothing running means nothing to do; otherwise the instance receives --quit.
        app::SingleInstance::acquire({"--quit"}, nullptr);
        return 0;
    }
    if (opt.service) {
        log::set_stderr(true);
        return run_service(opt);
    }
    bool headless = !opt.screenshot.empty();
    if (headless && !opt.engine) opt.demo = true;
    log::set_stderr(true);

    // Single instance: forward arguments to the running app and exit.
    std::unique_ptr<app::SingleInstance> instance;
    if (!headless && !opt.demo) {
#ifdef _WIN32
        AllowSetForegroundWindow(ASFW_ANY);  // a running instance may bring its window forward for us
#endif
        // Arguments from later launches (e.g. a magnet clicked in a browser) arrive here.
        instance = app::SingleInstance::acquire(opt.inputs, [](std::vector<std::string> args) {
            if (wants_quit(args)) {
                SDL_Event e{};
                e.type = SDL_EVENT_QUIT;
                SDL_PushEvent(&e);
                return;
            }
            g_main.post([args = std::move(args)] {
                if (g_tray) g_tray->show_window();  // also brings it back from the tray
                if (g_app) g_app->open_inputs(args);
            });
        });
        if (!instance) return 0;
    }

    SDL_SetHint(SDL_HINT_APP_NAME, "Monsoon");
    SDL_SetHint(SDL_HINT_VIDEO_WAYLAND_PREFER_LIBDECOR, "1");
    // SDL keeps the screen on (and unlocked) while it runs unless told otherwise; a torrent
    // client open in the background must not stop the screensaver or the lock screen.
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");
    SDL_SetHint(SDL_HINT_QUIT_ON_LAST_WINDOW_CLOSE, "0");  // closing may only hide it to the tray
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) {
        std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }
    g_main.wake_event = SDL_RegisterEvents(1);

    float content_scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    if (content_scale <= 0) content_scale = 1;
    int win_w = headless ? opt.width : static_cast<int>(static_cast<float>(opt.width) * content_scale);
    int win_h = headless ? opt.height : static_cast<int>(static_cast<float>(opt.height) * content_scale);
    SDL_Rect usable{};
    if (!headless && SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable) && usable.w > 0 && usable.h > 0) {
        // Fit the first window on screens that are small for their scale (e.g. 1080p at
        // 200%), though never below the minimum size set below.
        win_w = std::min(std::max(std::min(win_w, usable.w * 9 / 10), static_cast<int>(900 * content_scale)), usable.w);
        win_h = std::min(std::max(std::min(win_h, usable.h * 9 / 10), static_cast<int>(600 * content_scale)), usable.h);
    }
    Window win = create_window("Monsoon", win_w, win_h, headless, opt.backend);
    if (!win.renderer) {
        std::fprintf(stderr, "Monsoon couldn't start its renderer: %s\n", SDL_GetError());
        SDL_Quit();
        return 1;
    }
    // Runs when main returns, after the painter, UI and app below are destroyed: they free
    // their textures through the renderer, so it must outlive them.
    struct WindowTeardown {
        Window& w;
        ~WindowTeardown() {
            w.renderer.reset();
            SDL_DestroyWindow(w.window);
            SDL_Quit();
        }
    } window_teardown{win};
    {
        // 900×600 logical, but never more than the screen (1080p at 200% is 960×540 logical).
        int min_w = static_cast<int>(900 * (headless ? 1 : content_scale)), min_h = static_cast<int>(600 * (headless ? 1 : content_scale));
        if (!headless && usable.w > 0 && usable.h > 0) {
            min_w = std::min(min_w, usable.w);
            min_h = std::min(min_h, usable.h);
        }
        SDL_SetWindowMinimumSize(win.window, min_w, min_h);
    }
    if (headless) {
        gfx::IRect ps = win.renderer->pixel_size();
        if (ps.w != opt.width || ps.h != opt.height) {
            int ww = 0, wh = 0;
            SDL_GetWindowSize(win.window, &ww, &wh);
            SDL_SetWindowSize(win.window, static_cast<int>(static_cast<double>(ww) * opt.width / std::max(ps.w, 1) + 0.5),
                              static_cast<int>(static_cast<double>(wh) * opt.height / std::max(ps.h, 1) + 0.5));
            SDL_SyncWindow(win.window);
        }
    }
    gfx::BackendInfo bi = win.renderer->info();
    MN_INFO("app", "renderer: {} on {}", bi.api, bi.device);

    // Data source
    std::unique_ptr<engine::Client> client;
    app::DemoSession* demo = nullptr;
    if (opt.demo) {
        auto d = std::make_unique<app::DemoSession>();
        demo = d.get();
        client = std::move(d);
    } else {
        std::string err;
        client = make_client(opt, err);
        if (!client) {
            std::fprintf(stderr, "Monsoon couldn't start its engine: %s\n", err.c_str());
            return 1;  // window_teardown quits SDL
        }
    }
    // Agents (MCP) talk to the same engine the window shows.
    AgentChannel agents;
    if (instance) agents.start(*client);
    client->set_snapshot_listener([] {
        SDL_Event e{};
        e.type = g_main.wake_event;
        SDL_PushEvent(&e);
    });

    font::TextEngine text;
    ui::Painter painter(*win.renderer, text);
    {
        auto serif = app::display_font_data();
        mn::Error ferr;
        font::FontId id = text.load_static(ByteSpan(serif.data(), serif.size()), 0, &ferr);
        if (id != font::kNoFont) painter.set_serif_face(id);
        else MN_WARN("app", "display font failed to load: {}", ferr.message());
    }
    bool system_dark = SDL_GetSystemTheme() == SDL_SYSTEM_THEME_DARK;
    std::string theme = opt.theme != "system" ? opt.theme : client->settings().theme;
    ui::Ui ui(painter, ui::Theme::make_light());
    app::AppOptions ao;
    ao.demo = opt.demo;
    ao.theme = theme;
    ao.system_dark = system_dark;
    app::App application(ui, *client, ao);
    application.renderer_info = bi.api + " · " + bi.device;
    g_app = &application;

    ui.get_clipboard = [] {
        char* t = SDL_GetClipboardText();
        std::string s = t ? t : "";
        SDL_free(t);
        return s;
    };
    ui.set_clipboard = [](const std::string& s) { SDL_SetClipboardText(s.c_str()); };
    application.on_reveal = [](std::string path) { app::reveal_in_file_manager(path); };
    application.on_open_path = [](std::string path) {
        if (!path.empty()) app::open_with_default_app(path);
    };
    SDL_Window* window = win.window;
    application.on_open_file = [window] {
        static const SDL_DialogFileFilter filters[] = {{"Torrent files", "torrent"}, {"All files", "*"}};
        SDL_ShowOpenFileDialog(
            [](void*, const char* const* files, int) {
                std::vector<std::string> list;
                if (files)
                    for (int i = 0; files[i]; ++i) list.emplace_back(files[i]);
                if (!list.empty()) g_main.post([list] { g_app->open_inputs(list); });
            },
            nullptr, window, filters, 2, nullptr, true);
    };
    application.on_choose_folder = [window](std::function<void(std::string)> done) {
        auto* cb = new std::function<void(std::string)>(std::move(done));
        SDL_ShowOpenFolderDialog(
            [](void* ud, const char* const* files, int) {
                auto* f = static_cast<std::function<void(std::string)>*>(ud);
                std::string path = files && files[0] ? files[0] : "";
                g_main.post([f, path] {
                    (*f)(path);
                    delete f;
                });
            },
            cb, window, nullptr, false);
    };
    application.on_choose_file = [window](std::pair<std::string, std::string> filter, std::function<void(std::string)> done) {
        struct Pending {
            std::pair<std::string, std::string> filter;
            SDL_DialogFileFilter sdl;
            std::function<void(std::string)> done;
        };
        auto* pd = new Pending{std::move(filter), {}, std::move(done)};
        pd->sdl = {pd->filter.first.c_str(), pd->filter.second.c_str()};
        SDL_ShowOpenFileDialog(
            [](void* ud, const char* const* files, int) {
                auto* pending = static_cast<Pending*>(ud);
                std::string path = files && files[0] ? files[0] : "";
                g_main.post([pending, path] {
                    pending->done(path);
                    delete pending;
                });
            },
            pd, window, &pd->sdl, 1, nullptr, false);
    };
    application.on_save_file = [window](std::string default_name, std::pair<std::string, std::string> filter,
                                        std::function<void(std::string)> done) {
        struct Pending {
            std::pair<std::string, std::string> filter;
            SDL_DialogFileFilter sdl;
            std::string location;
            std::function<void(std::string)> done;
        };
        auto* pd = new Pending{std::move(filter), {}, std::move(default_name), std::move(done)};
        pd->sdl = {pd->filter.first.c_str(), pd->filter.second.c_str()};
        SDL_ShowSaveFileDialog(
            [](void* ud, const char* const* files, int) {
                auto* pending = static_cast<Pending*>(ud);
                std::string path = files && files[0] ? files[0] : "";
                g_main.post([pending, path] {
                    pending->done(path);
                    delete pending;
                });
            },
            pd, window, &pd->sdl, 1, pd->location.c_str());
    };
    application.on_copy = [](const std::string& s) { SDL_SetClipboardText(s.c_str()); };
    application.on_register_handler = [&ui] {
        std::string msg;
        mn::Error e = app::register_file_associations(app::executable_path(), msg);
        ui.toast(e ? "Couldn't register: " + e.message() : msg, e ? ui.c().problem : ui.c().accent);
    };

    if (opt.filter == "downloading") application.set_filter(app::Filter::downloading);
    else if (opt.filter == "seeding") application.set_filter(app::Filter::seeding);
    else if (opt.filter == "attention") application.set_filter(app::Filter::attention);
    if (opt.select >= 0) application.select_index(opt.select);
    if (opt.tab == "health") application.set_tab(app::InspectorTab::health);
    else if (opt.tab == "peers") application.set_tab(app::InspectorTab::peers);
    else if (opt.tab == "trackers") application.set_tab(app::InspectorTab::trackers);
    else if (opt.tab == "files") application.set_tab(app::InspectorTab::files);
    if (opt.settings) application.open_settings(opt.settings_section);
    if (opt.page == "feeds") application.open_page(app::Page::feeds, 0);
    else if (opt.page == "rules") application.open_page(app::Page::feeds, 1);
    else if (opt.page == "create") application.open_page(app::Page::create);
    if (!opt.create.empty()) application.create_from(opt.create);
    if (opt.add) application.open_add_dialog("magnet:?xt=urn:btih:c9e15763f722f23e98a29decdfae341b98d53056&dn=Cosmos+Laundromat");
    if (headless && opt.engine) {
        // Test captures: apply the rate cap and add inputs directly.
        auto st = client->settings();
        if (!opt.download_dir.empty()) st.download_dir = opt.download_dir;
        st.down_limit = opt.limit_kbps * 1024;
        client->apply_settings(st);
        for (const auto& in : opt.inputs) {
            engine::AddRequest req;
            req.source = in;
            client->add(req);
        }
        if (opt.select >= 0) {
            // Selection happens once rows exist (below).
        }
    } else if (!opt.inputs.empty()) {
        application.open_inputs(opt.inputs);
    }

    // Tray icon, close-to-tray and desktop notifications.
    std::unique_ptr<app::TrayController> tray;
    if (!headless) {
        app::TrayController::Hooks th;
        th.post = [](std::function<void()> fn) { g_main.post(std::move(fn)); };
        th.show_torrent = [&application](const engine::TorrentId& id) { application.show_torrent(id); };
        tray = std::make_unique<app::TrayController>(window, *client, std::move(th));
        g_tray = tray.get();
    }

    if (!headless) {
        style_native_titlebar(window, application.dark(), application.dark() ? ui::Theme::make_dark().c.bg : ui::Theme::make_light().c.bg);
        if (!tray->start_hidden(opt.minimized)) {  // --minimized with close-to-tray starts in the tray
            SDL_ShowWindow(window);
            if (opt.minimized) SDL_MinimizeWindow(window);
        }
    }

    SDL_Cursor* cursors[6] = {
        SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT), SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_POINTER),
        SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_TEXT), SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_EW_RESIZE),
        SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NS_RESIZE), SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_MOVE)};
    ui::Cursor current_cursor = ui::Cursor::arrow;

    auto start = std::chrono::steady_clock::now();
    auto last = start;
    double last_demo_tick = -1;
    bool running = true;
    bool text_input_on = false;
    int frame = 0;
    int dirty_frames = 2;
    ui::Input input;
    bool last_dark = application.dark();
    int rc = 0;
    app::SleepInhibitor awake;  // keeps the computer awake while torrents download
    u64 last_awake_check = 0;

    while (running) {
        // Sleep until something happens unless animating. Hidden in the tray: never draw.
        bool hidden = tray && tray->window_hidden();
        bool want_frame = !hidden && (dirty_frames > 0 || ui.needs_redraw() || headless);
        SDL_Event ev;
        bool have = want_frame ? SDL_PollEvent(&ev) : SDL_WaitEventTimeout(&ev, demo ? 1000 : 500);
        // Reset per-frame input.
        input.pressed[0] = input.pressed[1] = input.pressed[2] = false;
        input.released[0] = input.released[1] = input.released[2] = false;
        input.wheel = {};
        input.text.clear();
        input.keys.clear();
        input.dropped_files.clear();
        input.dropped_text.clear();
        input.clicks = 0;
        float scale = opt.scale > 0 ? opt.scale : (headless ? 1.f : SDL_GetWindowDisplayScale(window));
        if (scale <= 0) scale = 1;
        float density = SDL_GetWindowPixelDensity(window);
        auto to_logical = [&](float x, float y) { return ui::Vec2{x * density / scale, y * density / scale}; };
        while (have) {
            switch (ev.type) {
                case SDL_EVENT_QUIT: running = false; break;
                case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                    if (!(tray && tray->close_to_tray())) running = false;
                    break;
                case SDL_EVENT_MOUSE_MOTION:
                    input.mouse = to_logical(ev.motion.x, ev.motion.y);
                    input.mouse_inside = true;
                    break;
                case SDL_EVENT_WINDOW_MOUSE_LEAVE: input.mouse_inside = false; break;
                case SDL_EVENT_MOUSE_BUTTON_DOWN:
                case SDL_EVENT_MOUSE_BUTTON_UP: {
                    int b = ev.button.button == SDL_BUTTON_LEFT ? 0 : ev.button.button == SDL_BUTTON_RIGHT ? 1 : ev.button.button == SDL_BUTTON_MIDDLE ? 2 : -1;
                    if (b < 0) break;
                    input.mouse = to_logical(ev.button.x, ev.button.y);
                    input.mouse_inside = true;
                    bool down = ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
                    input.down[b] = down;
                    if (down) {
                        input.pressed[b] = true;
                        if (b == 0) input.clicks = ev.button.clicks;
                    } else {
                        input.released[b] = true;
                    }
                    break;
                }
                case SDL_EVENT_MOUSE_WHEEL:
                    input.wheel.x += ev.wheel.x;
                    input.wheel.y += ev.wheel.y;
                    break;
                case SDL_EVENT_KEY_DOWN: {
                    ui::Key k = map_key(ev.key.key);
                    if (k != ui::Key::none) input.keys.push_back({k, ev.key.repeat});
                    break;
                }
                case SDL_EVENT_TEXT_INPUT:
                    input.text += ev.text.text;
                    input.composition.clear();
                    break;
                case SDL_EVENT_TEXT_EDITING: input.composition = ev.edit.text ? ev.edit.text : ""; break;
                case SDL_EVENT_DROP_FILE:
                    if (ev.drop.data) input.dropped_files.emplace_back(ev.drop.data);
                    break;
                case SDL_EVENT_DROP_TEXT:
                    if (ev.drop.data) input.dropped_text = ev.drop.data;
                    break;
                case SDL_EVENT_WINDOW_FOCUS_GAINED: input.focused = true; break;
                case SDL_EVENT_WINDOW_FOCUS_LOST:
                    input.focused = false;
                    input.down[0] = input.down[1] = input.down[2] = false;
                    break;
                case SDL_EVENT_SYSTEM_THEME_CHANGED:
                    application.set_system_dark(SDL_GetSystemTheme() == SDL_SYSTEM_THEME_DARK);
                    break;
                default:
                    if (ev.type == g_main.wake_event) g_main.run();
                    break;
            }
            dirty_frames = std::max(dirty_frames, 2);
            have = SDL_PollEvent(&ev);
        }
        SDL_Keymod mods = SDL_GetModState();
        input.ctrl = (mods & SDL_KMOD_CTRL) != 0;
        input.shift = (mods & SDL_KMOD_SHIFT) != 0;
        input.alt = (mods & SDL_KMOD_ALT) != 0;
        input.super = (mods & SDL_KMOD_GUI) != 0;
        if (!running) break;

        auto now = std::chrono::steady_clock::now();
        float dt = std::chrono::duration<float>(now - last).count();
        last = now;
        double t = std::chrono::duration<double>(now - start).count();
        if (demo) {
            double sim_t = headless ? 600.0 + frame : t;
            if (sim_t - last_demo_tick >= 1.0 || headless) {
                demo->advance(sim_t);
                last_demo_tick = sim_t;
                dirty_frames = std::max(dirty_frames, 1);
            }
        }
        if (u64 now_ms = SDL_GetTicks(); now_ms - last_awake_check >= 2000) {
            last_awake_check = now_ms;
            bool downloading = false;
            if (client && client->settings().keep_awake)
                for (const auto& row : client->snapshot()->torrents)
                    downloading |= row.activity == engine::Activity::downloading || row.activity == engine::Activity::metadata;
            awake.set(downloading);
        }
        if (tray) {
            tray->tick();  // notifications, tooltip, tray menu state
            if (tray->window_hidden()) continue;
        }
        if (!want_frame && dirty_frames <= 0 && !ui.needs_redraw()) continue;

        if (!win.renderer->begin_frame()) {
            if (headless) {
                std::fprintf(stderr, "begin_frame failed\n");
                rc = 1;
                break;
            }
            continue;
        }
        gfx::IRect ps = win.renderer->pixel_size();
        ui::Vec2 logical{static_cast<float>(ps.w) / scale, static_cast<float>(ps.h) / scale};
        painter.begin_frame(scale);
        ui.begin_frame(input, logical, headless ? 1.f / 60.f : dt);
        application.frame();
        ui.end_frame();
        painter.end_frame(ui.c().bg);
        win.renderer->end_frame();
        ++frame;
        if (dirty_frames > 0) --dirty_frames;

        if (application.dark() != last_dark && !headless) {
            last_dark = application.dark();
            style_native_titlebar(window, last_dark, ui.c().bg);
        }
        ui::Cursor want = ui.cursor();
        if (want != current_cursor) {
            current_cursor = want;
            SDL_SetCursor(cursors[static_cast<int>(want)]);
        }
        if (ui.wants_text_input() != text_input_on) {
            text_input_on = ui.wants_text_input();
            if (text_input_on) SDL_StartTextInput(window);
            else SDL_StopTextInput(window);
        }
        if (text_input_on) {
            ui::Rect r = ui.text_input_rect();
            SDL_Rect area{static_cast<int>(r.x * scale / density), static_cast<int>(r.y * scale / density),
                          static_cast<int>(r.w * scale / density) + 1, static_cast<int>(r.h * scale / density)};
            SDL_SetTextInputArea(window, &area, 0);
        }
        if (headless && opt.engine && opt.select >= 0 && frame == 2) application.select_index(opt.select);
        if (headless && opt.engine && t < opt.wait) {
            if (opt.select >= 0 && frame % 30 == 0) application.select_index(opt.select);
            SDL_Delay(30);
            continue;
        }
        if (headless && frame >= opt.frames) {
            if (win.renderer->capture_png(opt.screenshot)) std::printf("wrote %s (%dx%d)\n", opt.screenshot.c_str(), ps.w, ps.h);
            else {
                std::fprintf(stderr, "capture failed\n");
                rc = 1;
            }
            running = false;
        }
    }
    g_app = nullptr;
    g_tray = nullptr;
    tray.reset();  // before the engine it reads from
    for (auto* c : cursors) SDL_DestroyCursor(c);
    agents.server.reset();
    agents.mcp.reset();
    client.reset();
    return rc;  // window_teardown destroys the renderer and window after the UI
}
