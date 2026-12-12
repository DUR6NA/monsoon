#include "app/platform.hpp"

#include <SDL3/SDL.h>

#include <atomic>
#include <cstring>
#include <thread>

#include "base/encoding.hpp"
#include "base/fs.hpp"
#include "base/log.hpp"
#include "base/strings.hpp"

#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#else
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace mn::app {

namespace {
// Messages are "arg\0arg\0...\0\0" in UTF-8.
std::string pack_args(const std::vector<std::string>& args) {
    std::string out;
    for (const auto& a : args) {
        out += a;
        out += '\0';
    }
    out += '\0';
    return out;
}
std::vector<std::string> unpack_args(std::string_view data) {
    std::vector<std::string> out;
    size_t i = 0;
    while (i < data.size()) {
        size_t z = data.find('\0', i);
        if (z == std::string_view::npos || z == i) break;
        out.emplace_back(data.substr(i, z - i));
        i = z + 1;
    }
    return out;
}
}  // namespace

// ---------------------------------------------------------------------------
// Single instance
// ---------------------------------------------------------------------------
#ifdef _WIN32

struct SingleInstance::Impl {
    HANDLE mutex = nullptr;
    std::wstring pipe_name;
    std::atomic<bool> stop{false};
    std::thread server;
    std::function<void(std::vector<std::string>)> on_args;

    ~Impl() {
        stop = true;
        // Unblock ConnectNamedPipe by connecting once.
        HANDLE h = CreateFileW(pipe_name.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (server.joinable()) server.join();
        if (mutex) CloseHandle(mutex);
    }
    void serve() {
        while (!stop) {
            HANDLE pipe = CreateNamedPipeW(pipe_name.c_str(), PIPE_ACCESS_INBOUND,
                                           PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                           1, 0, 64 * 1024, 0, nullptr);
            if (pipe == INVALID_HANDLE_VALUE) return;
            BOOL ok = ConnectNamedPipe(pipe, nullptr) ? TRUE : (GetLastError() == ERROR_PIPE_CONNECTED);
            std::string data;
            if (ok && !stop) {
                char buf[4096];
                DWORD n = 0;
                while (ReadFile(pipe, buf, sizeof(buf), &n, nullptr) && n > 0 && data.size() < (1u << 20))
                    data.append(buf, n);
            }
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
            if (!stop && !data.empty() && on_args) on_args(unpack_args(data));
        }
    }
};

std::unique_ptr<SingleInstance> SingleInstance::acquire(const std::vector<std::string>& args,
                                                        std::function<void(std::vector<std::string>)> on_args) {
    wchar_t user[256];
    DWORD ulen = 256;
    if (!GetUserNameW(user, &ulen)) wcscpy_s(user, L"user");
    std::wstring suffix = std::wstring(L"Monsoon-") + user;
    auto impl = std::make_unique<Impl>();
    impl->pipe_name = L"\\\\.\\pipe\\" + suffix;
    impl->mutex = CreateMutexW(nullptr, TRUE, (L"Local\\" + suffix).c_str());
    if (impl->mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        // Forward to the running instance (retry briefly while it starts its server).
        std::string msg = pack_args(args.empty() ? std::vector<std::string>{"--activate"} : args);
        for (int attempt = 0; attempt < 20; ++attempt) {
            HANDLE h = CreateFileW(impl->pipe_name.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                DWORD w = 0;
                WriteFile(h, msg.data(), static_cast<DWORD>(msg.size()), &w, nullptr);
                CloseHandle(h);
                break;
            }
            WaitNamedPipeW(impl->pipe_name.c_str(), 100);
        }
        CloseHandle(impl->mutex);
        impl->mutex = nullptr;
        impl->stop = true;
        impl->pipe_name.clear();
        return nullptr;
    }
    impl->on_args = std::move(on_args);
    Impl* raw = impl.get();
    impl->server = std::thread([raw] { raw->serve(); });
    return std::unique_ptr<SingleInstance>(new SingleInstance(std::move(impl)));
}

#else  // POSIX: abstract UNIX socket

struct SingleInstance::Impl {
    int fd = -1;
    int wake[2] = {-1, -1};
    std::thread server;
    std::function<void(std::vector<std::string>)> on_args;
    ~Impl() {
        if (wake[1] >= 0) {
            char c = 1;
            (void)!write(wake[1], &c, 1);
        }
        if (server.joinable()) server.join();
        if (fd >= 0) close(fd);
        if (wake[0] >= 0) close(wake[0]);
        if (wake[1] >= 0) close(wake[1]);
    }
    void serve() {
        while (true) {
            fd_set set;
            FD_ZERO(&set);
            FD_SET(fd, &set);
            FD_SET(wake[0], &set);
            int mx = std::max(fd, wake[0]) + 1;
            if (select(mx, &set, nullptr, nullptr, nullptr) < 0) continue;
            if (FD_ISSET(wake[0], &set)) return;
            int c = accept(fd, nullptr, nullptr);
            if (c < 0) continue;
            std::string data;
            char buf[4096];
            ssize_t n;
            while ((n = read(c, buf, sizeof(buf))) > 0 && data.size() < (1u << 20)) data.append(buf, static_cast<size_t>(n));
            close(c);
            if (!data.empty() && on_args) on_args(unpack_args(data));
        }
    }
};

static sockaddr_un instance_addr(socklen_t& len) {
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::string name = "monsoon-" + std::to_string(getuid());
    a.sun_path[0] = '\0';  // abstract namespace: no file, auto-cleaned
    std::memcpy(a.sun_path + 1, name.data(), name.size());
    len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name.size());
    return a;
}

std::unique_ptr<SingleInstance> SingleInstance::acquire(const std::vector<std::string>& args,
                                                        std::function<void(std::vector<std::string>)> on_args) {
    socklen_t len;
    sockaddr_un addr = instance_addr(len);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return std::unique_ptr<SingleInstance>(new SingleInstance(std::make_unique<Impl>()));
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), len) != 0) {
        // Another instance owns the name: forward.
        close(fd);
        int c = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (c >= 0 && connect(c, reinterpret_cast<sockaddr*>(&addr), len) == 0) {
            std::string msg = pack_args(args.empty() ? std::vector<std::string>{"--activate"} : args);
            (void)!write(c, msg.data(), msg.size());
            close(c);
            return nullptr;
        }
        if (c >= 0) close(c);
        return std::unique_ptr<SingleInstance>(new SingleInstance(std::make_unique<Impl>()));
    }
    listen(fd, 8);
    auto impl = std::make_unique<Impl>();
    impl->fd = fd;
    if (pipe(impl->wake) != 0) impl->wake[0] = impl->wake[1] = -1;
    impl->on_args = std::move(on_args);
    Impl* raw = impl.get();
    if (impl->wake[0] >= 0) impl->server = std::thread([raw] { raw->serve(); });
    return std::unique_ptr<SingleInstance>(new SingleInstance(std::move(impl)));
}

#endif

SingleInstance::SingleInstance(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
SingleInstance::~SingleInstance() = default;

// ---------------------------------------------------------------------------
// File associations
// ---------------------------------------------------------------------------
#ifdef _WIN32
namespace {
bool set_reg(HKEY root, const std::wstring& key, const wchar_t* name, const std::wstring& value) {
    HKEY h;
    if (RegCreateKeyExW(root, key.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &h, nullptr) != ERROR_SUCCESS) return false;
    LONG r = RegSetValueExW(h, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                            static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(h);
    return r == ERROR_SUCCESS;
}
std::wstring get_reg(HKEY root, const std::wstring& key, const wchar_t* name) {
    wchar_t buf[2048];
    DWORD size = sizeof(buf);
    if (RegGetValueW(root, key.c_str(), name, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return {};
    return buf;
}
}  // namespace

Error register_file_associations(const std::string& exe_path, std::string& message) {
    std::wstring exe = utf8_to_wide(exe_path);
    std::wstring cmd = L"\"" + exe + L"\" \"%1\"";
    std::wstring icon = L"\"" + exe + L"\",0";
    const std::wstring classes = L"Software\\Classes\\";
    bool ok = true;
    ok &= set_reg(HKEY_CURRENT_USER, classes + L"magnet", nullptr, L"URL:Magnet link");
    ok &= set_reg(HKEY_CURRENT_USER, classes + L"magnet", L"URL Protocol", L"");
    ok &= set_reg(HKEY_CURRENT_USER, classes + L"magnet\\DefaultIcon", nullptr, icon);
    ok &= set_reg(HKEY_CURRENT_USER, classes + L"magnet\\shell\\open\\command", nullptr, cmd);
    ok &= set_reg(HKEY_CURRENT_USER, classes + L"Monsoon.Torrent", nullptr, L"Torrent file");
    ok &= set_reg(HKEY_CURRENT_USER, classes + L"Monsoon.Torrent\\DefaultIcon", nullptr, icon);
    ok &= set_reg(HKEY_CURRENT_USER, classes + L"Monsoon.Torrent\\shell\\open\\command", nullptr, cmd);
    ok &= set_reg(HKEY_CURRENT_USER, classes + L".torrent", nullptr, L"Monsoon.Torrent");
    ok &= set_reg(HKEY_CURRENT_USER, classes + L".torrent", L"Content Type", L"application/x-bittorrent");
    // Capabilities so Windows "Default apps" lists Monsoon.
    const std::wstring cap = L"Software\\Monsoon\\Capabilities";
    set_reg(HKEY_CURRENT_USER, cap, L"ApplicationName", L"Monsoon");
    set_reg(HKEY_CURRENT_USER, cap, L"ApplicationDescription", L"Native BitTorrent client");
    set_reg(HKEY_CURRENT_USER, cap + L"\\FileAssociations", L".torrent", L"Monsoon.Torrent");
    set_reg(HKEY_CURRENT_USER, cap + L"\\URLAssociations", L"magnet", L"magnet");
    set_reg(HKEY_CURRENT_USER, L"Software\\RegisteredApplications", L"Monsoon", cap);
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    if (!ok) return Error(Errc::permission_denied, "could not write to the registry");
    message = is_default_magnet_handler(exe_path)
                  ? "Monsoon now opens magnet links and .torrent files."
                  : "Registered. If another app still opens magnet links, choose Monsoon in Windows Settings › Default apps.";
    return {};
}

bool is_default_magnet_handler(const std::string& exe_path) {
    // A UserChoice for the protocol overrides our class registration.
    std::wstring choice = get_reg(HKEY_CURRENT_USER,
                                  L"Software\\Microsoft\\Windows\\Shell\\Associations\\UrlAssociations\\magnet\\UserChoice",
                                  L"ProgId");
    if (!choice.empty() && choice != L"magnet") return false;
    std::wstring cmd = get_reg(HKEY_CURRENT_USER, L"Software\\Classes\\magnet\\shell\\open\\command", nullptr);
    return cmd.find(utf8_to_wide(exe_path)) != std::wstring::npos;
}

#else

namespace {
int run_quiet(const std::string& cmd) {
    std::string full = cmd + " >/dev/null 2>&1";
    return std::system(full.c_str());
}
std::string shell_quote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    return out + "'";
}
}  // namespace

Error register_file_associations(const std::string& exe_path, std::string& message) {
    const char* home = std::getenv("HOME");
    std::string data_home = std::getenv("XDG_DATA_HOME") ? std::getenv("XDG_DATA_HOME") : (home ? std::string(home) + "/.local/share" : "");
    if (data_home.empty()) return Error(Errc::not_found, "no home directory");
    std::string apps = data_home + "/applications";
    fs::create_directories(apps);
    std::string desktop =
        "[Desktop Entry]\n"
        "Type=Application\n"
        "Name=Monsoon\n"
        "GenericName=BitTorrent Client\n"
        "Comment=Download and share files over BitTorrent\n"
        "Exec=" + exe_path + " %U\n"
        "Icon=monsoon\n"
        "Terminal=false\n"
        "Categories=Network;FileTransfer;P2P;\n"
        "MimeType=application/x-bittorrent;x-scheme-handler/magnet;\n"
        "StartupWMClass=monsoon\n";
    if (Error e = fs::write_file_atomic(apps + "/monsoon.desktop", desktop)) return e;
    run_quiet("xdg-mime default monsoon.desktop x-scheme-handler/magnet");
    run_quiet("xdg-mime default monsoon.desktop application/x-bittorrent");
    run_quiet("update-desktop-database " + shell_quote(apps));
    message = "Monsoon now opens magnet links and .torrent files.";
    return {};
}

bool is_default_magnet_handler(const std::string&) {
    FILE* p = popen("xdg-mime query default x-scheme-handler/magnet 2>/dev/null", "r");
    if (!p) return false;
    char buf[256] = {};
    bool ok = std::fgets(buf, sizeof(buf), p) && std::strstr(buf, "monsoon.desktop");
    pclose(p);
    return ok;
}

#endif

// ---------------------------------------------------------------------------
// Files and URLs
// ---------------------------------------------------------------------------
void reveal_in_file_manager(const std::string& path) {
#ifdef _WIN32
    std::wstring w = utf8_to_wide(path);
    for (auto& c : w)
        if (c == L'/') c = L'\\';
    std::wstring args = L"/select,\"" + w + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
#else
    // Prefer the FileManager1 D-Bus interface (selects the item); fall back to opening the folder.
    std::string uri = "file://" + path;
    std::string cmd = "dbus-send --session --dest=org.freedesktop.FileManager1 --type=method_call "
                      "/org/freedesktop/FileManager1 org.freedesktop.FileManager1.ShowItems array:string:" +
                      shell_quote(uri) + " string:''";
    if (run_quiet(cmd) != 0) {
        std::string dir = fs::is_directory(path) ? path : fs::to_utf8(fs::to_path(path).parent_path());
        SDL_OpenURL(("file://" + dir).c_str());
    }
#endif
}

void open_with_default_app(const std::string& path) {
#ifdef _WIN32
    ShellExecuteW(nullptr, L"open", utf8_to_wide(path).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
    SDL_OpenURL(("file://" + path).c_str());
#endif
}

void open_url(const std::string& url) { SDL_OpenURL(url.c_str()); }

// ---------------------------------------------------------------------------
// Sleep inhibition
// ---------------------------------------------------------------------------
SleepInhibitor::~SleepInhibitor() { set(false); }

void SleepInhibitor::set(bool active) {
    if (active == active_) return;
    active_ = active;
#ifdef _WIN32
    SetThreadExecutionState(active ? (ES_CONTINUOUS | ES_SYSTEM_REQUIRED) : ES_CONTINUOUS);
#else
    if (active) {
        pid_t pid = fork();
        if (pid == 0) {
            // Holds a systemd/logind sleep inhibitor for as long as this child lives.
            execlp("systemd-inhibit", "systemd-inhibit", "--what=sleep:idle", "--who=Monsoon",
                   "--why=Downloading torrents", "--mode=block", "sleep", "infinity", static_cast<char*>(nullptr));
            _exit(127);
        }
        child_pid_ = pid > 0 ? pid : -1;
    } else if (child_pid_ > 0) {
        kill(child_pid_, SIGTERM);
        waitpid(child_pid_, nullptr, 0);
        child_pid_ = -1;
    }
#endif
}

// ---------------------------------------------------------------------------
// Paths
// ---------------------------------------------------------------------------
std::string executable_path() {
#ifdef _WIN32
    wchar_t buf[32768];
    DWORD n = GetModuleFileNameW(nullptr, buf, 32768);
    return wide_to_utf8(std::wstring_view(buf, n));
#else
    char buf[4096];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string();
#endif
}

std::string default_download_dir() {
    const char* d = SDL_GetUserFolder(SDL_FOLDER_DOWNLOADS);
    if (d && *d) {
        std::string s(d);
        while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) s.pop_back();
        return s;
    }
    const char* home = SDL_GetUserFolder(SDL_FOLDER_HOME);
    return home ? fs::join(home, "Downloads") : std::string(".");
}

std::string state_dir() {
    char* p = SDL_GetPrefPath("", "Monsoon");
    std::string s = p ? p : "./monsoon-data/";
    SDL_free(p);
    while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) s.pop_back();
    fs::create_directories(s);
    return s;
}

}  // namespace mn::app
