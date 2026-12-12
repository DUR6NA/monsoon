#include "app/platform.hpp"
#include "app/notify.hpp"
#include "gfx/png.hpp"

#include <SDL3/SDL.h>

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <format>
#include <list>
#include <mutex>
#include <thread>

#include "base/encoding.hpp"
#include "base/fs.hpp"
#include "base/log.hpp"
#include "base/strings.hpp"

#ifdef _WIN32
#include <windows.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#pragma comment(lib, "advapi32.lib")
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif

namespace mn::app {

namespace {

std::string g_profile;  // "" for the default state directory, else "-<hash>"

std::string normalized_dir(const std::string& dir) {
    std::error_code ec;
    auto p = std::filesystem::weakly_canonical(fs::to_path(dir), ec);
    if (ec) p = fs::to_path(dir);
    std::string s = fs::to_utf8(p.lexically_normal());
    while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) s.pop_back();
#ifdef _WIN32
    for (char& c : s) {
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
#endif
    return s;
}

#ifdef _WIN32
std::wstring profile_w() { return std::wstring(g_profile.begin(), g_profile.end()); }  // ASCII
#endif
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
    std::wstring suffix = std::wstring(L"Monsoon-") + user + profile_w();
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
            ucred cr{};
            socklen_t crl = sizeof(cr);
            if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &cr, &crl) != 0 || cr.uid != getuid()) {
                close(c);
                continue;
            }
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
    std::string name = "monsoon-" + std::to_string(getuid()) + g_profile;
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
// Control channel (agents / MCP)
// ---------------------------------------------------------------------------
namespace {
constexpr size_t kMaxLine = 16u << 20;

// Splits complete lines out of `buf`, answering each through `handler`.
template <class WriteFn>
bool drain_lines(std::string& buf, const ControlServer::Handler& handler, WriteFn&& write_all) {
    size_t nl;
    while ((nl = buf.find('\n')) != std::string::npos) {
        std::string_view line(buf.data(), nl);
        std::string reply = trim(line).empty() ? std::string() : handler(line);
        buf.erase(0, nl + 1);
        reply += '\n';
        if (!write_all(reply)) return false;
    }
    return buf.size() <= kMaxLine;
}
}  // namespace

#ifdef _WIN32

namespace {
std::wstring control_pipe_name() {
    wchar_t user[256];
    DWORD ulen = 256;
    if (!GetUserNameW(user, &ulen)) wcscpy_s(user, L"user");
    return std::wstring(L"\\\\.\\pipe\\Monsoon-") + user + profile_w() + L"-control";
}

std::vector<unsigned char> token_user(HANDLE process) {
    std::vector<unsigned char> buf;
    HANDLE tok = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &tok)) return buf;
    DWORD len = 0;
    GetTokenInformation(tok, TokenUser, nullptr, 0, &len);
    buf.resize(len);
    if (!len || !GetTokenInformation(tok, TokenUser, buf.data(), len, &len)) buf.clear();
    CloseHandle(tok);
    return buf;
}

// A security descriptor that lets only the current user (and SYSTEM) in.
struct UserOnlySecurity {
    SECURITY_ATTRIBUTES sa{};
    PSECURITY_DESCRIPTOR sd = nullptr;
    UserOnlySecurity() {
        auto user = token_user(GetCurrentProcess());
        LPWSTR sid = nullptr;
        if (user.empty() || !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid, &sid)) return;
        std::wstring sddl = L"D:P(A;;GA;;;" + std::wstring(sid) + L")(A;;GA;;;SY)";
        LocalFree(sid);
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) return;
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = sd;
        sa.bInheritHandle = FALSE;
    }
    ~UserOnlySecurity() {
        if (sd) LocalFree(sd);
    }
    UserOnlySecurity(const UserOnlySecurity&) = delete;
    UserOnlySecurity& operator=(const UserOnlySecurity&) = delete;
};

// Overlapped I/O that gives up as soon as `stop` is signalled.
bool pipe_io(HANDLE h, HANDLE stop, bool write, void* data, DWORD len, DWORD& done) {
    done = 0;
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) return false;
    BOOL ok = write ? WriteFile(h, data, len, nullptr, &ov) : ReadFile(h, data, len, nullptr, &ov);
    if (!ok && GetLastError() != ERROR_IO_PENDING) {
        CloseHandle(ov.hEvent);
        return false;
    }
    HANDLE waits[2] = {ov.hEvent, stop};
    if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0) {
        CancelIoEx(h, &ov);
        GetOverlappedResult(h, &ov, &done, TRUE);
        CloseHandle(ov.hEvent);
        return false;
    }
    ok = GetOverlappedResult(h, &ov, &done, FALSE);
    CloseHandle(ov.hEvent);
    return ok != FALSE;
}

HANDLE make_pipe_instance(const std::wstring& name, UserOnlySecurity& sec, bool first) {
    return CreateNamedPipeW(name.c_str(),
                            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | (first ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0),
                            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                            PIPE_UNLIMITED_INSTANCES, 64 * 1024, 64 * 1024, 0, sec.sd ? &sec.sa : nullptr);
}
}  // namespace

struct ControlServer::Impl {
    struct Conn {
        std::thread thread;
        std::atomic<bool> done{false};
    };
    std::wstring name;
    Handler handler;
    HANDLE stop = nullptr;
    HANDLE first = INVALID_HANDLE_VALUE;
    UserOnlySecurity sec;
    std::thread acceptor;
    std::mutex mu;
    std::list<Conn> conns;

    ~Impl() {
        if (stop) SetEvent(stop);
        if (acceptor.joinable()) acceptor.join();
        for (auto& c : conns)
            if (c.thread.joinable()) c.thread.join();
        if (first != INVALID_HANDLE_VALUE) CloseHandle(first);
        if (stop) CloseHandle(stop);
    }

    void serve_client(HANDLE pipe, Conn* self) {
        std::string buf;
        std::vector<char> tmp(64 * 1024);
        auto write_all = [&](std::string& data) {
            size_t off = 0;
            while (off < data.size()) {
                DWORD n = 0;
                if (!pipe_io(pipe, stop, true, data.data() + off, static_cast<DWORD>(data.size() - off), n) || n == 0) return false;
                off += n;
            }
            return true;
        };
        while (true) {
            DWORD n = 0;
            if (!pipe_io(pipe, stop, false, tmp.data(), static_cast<DWORD>(tmp.size()), n) || n == 0) break;
            buf.append(tmp.data(), n);
            if (!drain_lines(buf, handler, write_all)) break;
        }
        FlushFileBuffers(pipe);
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
        self->done = true;
    }

    void accept_loop() {
        HANDLE pipe = first;
        first = INVALID_HANDLE_VALUE;
        while (pipe != INVALID_HANDLE_VALUE) {
            OVERLAPPED ov{};
            ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            bool connected = ConnectNamedPipe(pipe, &ov) != FALSE;
            if (!connected) {
                DWORD e = GetLastError();
                if (e == ERROR_PIPE_CONNECTED) connected = true;
                else if (e == ERROR_IO_PENDING) {
                    HANDLE waits[2] = {ov.hEvent, stop};
                    if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) == WAIT_OBJECT_0) {
                        DWORD dummy = 0;
                        connected = GetOverlappedResult(pipe, &ov, &dummy, FALSE) != FALSE;
                    } else {
                        CancelIoEx(pipe, &ov);
                        DWORD dummy = 0;
                        GetOverlappedResult(pipe, &ov, &dummy, TRUE);
                        CloseHandle(ov.hEvent);
                        CloseHandle(pipe);
                        return;
                    }
                }
            }
            CloseHandle(ov.hEvent);
            if (WaitForSingleObject(stop, 0) == WAIT_OBJECT_0) {
                CloseHandle(pipe);
                return;
            }
            // Keep an instance listening before handing this one off.
            HANDLE next = make_pipe_instance(name, sec, false);
            if (connected) {
                std::lock_guard lk(mu);
                for (auto it = conns.begin(); it != conns.end();) {
                    if (it->done) {
                        it->thread.join();
                        it = conns.erase(it);
                    } else {
                        ++it;
                    }
                }
                if (conns.size() < 32) {
                    Conn& c = conns.emplace_back();
                    c.thread = std::thread([this, pipe, cp = &c] { serve_client(pipe, cp); });
                } else {
                    DisconnectNamedPipe(pipe);
                    CloseHandle(pipe);
                }
            } else {
                CloseHandle(pipe);
            }
            pipe = next;
            if (pipe == INVALID_HANDLE_VALUE) MN_WARN("app", "control channel: couldn't create a pipe instance ({})", GetLastError());
        }
    }
};

std::unique_ptr<ControlServer> ControlServer::start(Handler handler, std::string& error) {
    auto impl = std::make_unique<Impl>();
    impl->name = control_pipe_name();
    impl->handler = std::move(handler);
    if (!impl->sec.sd) {
        error = "couldn't build the control channel's access rules";
        return nullptr;
    }
    impl->stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    impl->first = make_pipe_instance(impl->name, impl->sec, true);
    if (impl->first == INVALID_HANDLE_VALUE) {
        error = GetLastError() == ERROR_ACCESS_DENIED ? "another Monsoon is already serving agents"
                                                      : "couldn't create the control pipe (" + std::to_string(GetLastError()) + ")";
        return nullptr;
    }
    Impl* raw = impl.get();
    impl->acceptor = std::thread([raw] { raw->accept_loop(); });
    return std::unique_ptr<ControlServer>(new ControlServer(std::move(impl)));
}

struct ControlConnection::Impl {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    std::string buf;
    ~Impl() {
        if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe);
    }
};

std::unique_ptr<ControlConnection> ControlConnection::connect() {
    std::wstring name = control_pipe_name();
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 5; ++attempt) {
        // Identification only: the server can't impersonate us.
        h = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                        SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        if (h != INVALID_HANDLE_VALUE || GetLastError() != ERROR_PIPE_BUSY) break;
        WaitNamedPipeW(name.c_str(), 1000);
    }
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    // Refuse a pipe squatted by another account.
    ULONG pid = 0;
    bool same_user = false;
    if (GetNamedPipeServerProcessId(h, &pid)) {
        if (HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
            auto theirs = token_user(proc);
            auto mine = token_user(GetCurrentProcess());
            same_user = !theirs.empty() && !mine.empty() &&
                        EqualSid(reinterpret_cast<TOKEN_USER*>(theirs.data())->User.Sid, reinterpret_cast<TOKEN_USER*>(mine.data())->User.Sid);
            CloseHandle(proc);
        }
    }
    if (!same_user) {
        CloseHandle(h);
        return nullptr;
    }
    auto impl = std::make_unique<Impl>();
    impl->pipe = h;
    return std::unique_ptr<ControlConnection>(new ControlConnection(std::move(impl)));
}

bool ControlConnection::request(std::string_view line, std::string& reply) {
    std::string out(line);
    out += '\n';
    size_t off = 0;
    while (off < out.size()) {
        DWORD n = 0;
        if (!WriteFile(impl_->pipe, out.data() + off, static_cast<DWORD>(out.size() - off), &n, nullptr) || n == 0) return false;
        off += n;
    }
    char tmp[16 * 1024];
    size_t nl;
    while ((nl = impl_->buf.find('\n')) == std::string::npos) {
        DWORD n = 0;
        if (!ReadFile(impl_->pipe, tmp, sizeof(tmp), &n, nullptr) || n == 0) return false;
        impl_->buf.append(tmp, n);
        if (impl_->buf.size() > kMaxLine) return false;
    }
    reply.assign(impl_->buf, 0, nl);
    impl_->buf.erase(0, nl + 1);
    return true;
}

bool stdin_read_line(std::string& line) {
    static std::string buf;
    static bool eof = false;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    size_t nl;
    while ((nl = buf.find('\n')) == std::string::npos) {
        if (eof || in == nullptr || in == INVALID_HANDLE_VALUE) break;
        char tmp[16 * 1024];
        DWORD n = 0;
        if (!ReadFile(in, tmp, sizeof(tmp), &n, nullptr) || n == 0) eof = true;
        else buf.append(tmp, n);
    }
    if (nl == std::string::npos) {
        if (buf.empty()) return false;
        line = std::move(buf);
        buf.clear();
    } else {
        line.assign(buf, 0, nl);
        buf.erase(0, nl + 1);
    }
    if (!line.empty() && line.back() == '\r') line.pop_back();
    return true;
}

bool stdout_write(std::string_view data) {
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out == nullptr || out == INVALID_HANDLE_VALUE) return false;
    size_t off = 0;
    while (off < data.size()) {
        DWORD n = 0;
        if (!WriteFile(out, data.data() + off, static_cast<DWORD>(data.size() - off), &n, nullptr) || n == 0) return false;
        off += n;
    }
    return true;
}

bool spawn_detached(const std::string& exe, const std::vector<std::string>& args) {
    auto quote = [](const std::wstring& a) {
        if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
        std::wstring q = L"\"";
        size_t slashes = 0;
        for (wchar_t ch : a) {
            if (ch == L'\\') {
                ++slashes;
                continue;
            }
            q.append(ch == L'"' ? slashes * 2 + 1 : slashes, L'\\');
            slashes = 0;
            q += ch;
        }
        q.append(slashes * 2, L'\\');
        return q + L"\"";
    };
    std::wstring wexe = utf8_to_wide(exe);
    std::wstring cmd = quote(wexe);
    for (const auto& a : args) cmd += L" " + quote(utf8_to_wide(a));
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    // Break away from the launcher's job so closing the agent doesn't close Monsoon.
    DWORD flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP | CREATE_UNICODE_ENVIRONMENT;
    BOOL ok = CreateProcessW(wexe.c_str(), cmd.data(), nullptr, nullptr, FALSE, flags | CREATE_BREAKAWAY_FROM_JOB, nullptr, nullptr, &si, &pi);
    if (!ok) ok = CreateProcessW(wexe.c_str(), cmd.data(), nullptr, nullptr, FALSE, flags, nullptr, nullptr, &si, &pi);
    if (!ok) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

bool has_display() { return true; }

#else  // POSIX

namespace {
sockaddr_un control_addr(socklen_t& len) {
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::string name = "monsoon-control-" + std::to_string(getuid()) + g_profile;
    a.sun_path[0] = '\0';
    std::memcpy(a.sun_path + 1, name.data(), name.size());
    len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name.size());
    return a;
}
bool same_user(int fd) {
    ucred cr{};
    socklen_t l = sizeof(cr);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &l) == 0 && cr.uid == getuid();
}
// Waits until `fd` is readable; false when woken for shutdown.
bool wait_readable(int fd, int wake) {
    pollfd p[2] = {{fd, POLLIN, 0}, {wake, POLLIN, 0}};
    while (true) {
        int r = poll(p, 2, -1);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 || p[1].revents) return false;
        return true;
    }
}
bool send_all(int fd, const char* data, size_t len) {
    while (len) {
        ssize_t n = send(fd, data, len, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}
}  // namespace

struct ControlServer::Impl {
    struct Conn {
        std::thread thread;
        std::atomic<bool> done{false};
    };
    int fd = -1;
    int wake[2] = {-1, -1};
    Handler handler;
    std::thread acceptor;
    std::list<Conn> conns;

    ~Impl() {
        if (wake[1] >= 0) {
            char c = 1;
            (void)!write(wake[1], &c, 1);
        }
        if (acceptor.joinable()) acceptor.join();
        for (auto& c : conns)
            if (c.thread.joinable()) c.thread.join();
        if (fd >= 0) close(fd);
        if (wake[0] >= 0) close(wake[0]);
        if (wake[1] >= 0) close(wake[1]);
    }

    void serve_client(int c, Conn* self) {
        std::string buf;
        std::vector<char> tmp(64 * 1024);
        auto write_all = [&](std::string& data) { return send_all(c, data.data(), data.size()); };
        while (wait_readable(c, wake[0])) {
            ssize_t n = read(c, tmp.data(), tmp.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            buf.append(tmp.data(), static_cast<size_t>(n));
            if (!drain_lines(buf, handler, write_all)) break;
        }
        close(c);
        self->done = true;
    }

    void accept_loop() {
        while (wait_readable(fd, wake[0])) {
            int c = accept4(fd, nullptr, nullptr, SOCK_CLOEXEC);
            if (c < 0) continue;
            if (!same_user(c)) {
                close(c);
                continue;
            }
            for (auto it = conns.begin(); it != conns.end();) {
                if (it->done) {
                    it->thread.join();
                    it = conns.erase(it);
                } else {
                    ++it;
                }
            }
            if (conns.size() >= 32) {
                close(c);
                continue;
            }
            Conn& conn = conns.emplace_back();
            conn.thread = std::thread([this, c, cp = &conn] { serve_client(c, cp); });
        }
    }
};

std::unique_ptr<ControlServer> ControlServer::start(Handler handler, std::string& error) {
    auto impl = std::make_unique<Impl>();
    impl->handler = std::move(handler);
    socklen_t len;
    sockaddr_un addr = control_addr(len);
    impl->fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (impl->fd < 0 || pipe2(impl->wake, O_CLOEXEC) != 0) {
        error = std::string("couldn't create the control socket: ") + std::strerror(errno);
        return nullptr;
    }
    if (bind(impl->fd, reinterpret_cast<sockaddr*>(&addr), len) != 0) {
        error = errno == EADDRINUSE ? "another Monsoon is already serving agents" : std::string("bind: ") + std::strerror(errno);
        return nullptr;
    }
    listen(impl->fd, 16);
    Impl* raw = impl.get();
    impl->acceptor = std::thread([raw] { raw->accept_loop(); });
    return std::unique_ptr<ControlServer>(new ControlServer(std::move(impl)));
}

struct ControlConnection::Impl {
    int fd = -1;
    std::string buf;
    ~Impl() {
        if (fd >= 0) close(fd);
    }
};

std::unique_ptr<ControlConnection> ControlConnection::connect() {
    socklen_t len;
    sockaddr_un addr = control_addr(len);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return nullptr;
    // The server must run as us too (abstract names aren't owned by anyone).
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), len) != 0 || !same_user(fd)) {
        close(fd);
        return nullptr;
    }
    auto impl = std::make_unique<Impl>();
    impl->fd = fd;
    return std::unique_ptr<ControlConnection>(new ControlConnection(std::move(impl)));
}

bool ControlConnection::request(std::string_view line, std::string& reply) {
    std::string out(line);
    out += '\n';
    if (!send_all(impl_->fd, out.data(), out.size())) return false;
    char tmp[16 * 1024];
    size_t nl;
    while ((nl = impl_->buf.find('\n')) == std::string::npos) {
        ssize_t n = read(impl_->fd, tmp, sizeof(tmp));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        impl_->buf.append(tmp, static_cast<size_t>(n));
        if (impl_->buf.size() > kMaxLine) return false;
    }
    reply.assign(impl_->buf, 0, nl);
    impl_->buf.erase(0, nl + 1);
    return true;
}

bool stdin_read_line(std::string& line) {
    static std::string buf;
    static bool eof = false;
    size_t nl;
    while ((nl = buf.find('\n')) == std::string::npos && !eof) {
        char tmp[16 * 1024];
        ssize_t n = read(0, tmp, sizeof(tmp));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) eof = true;
        else buf.append(tmp, static_cast<size_t>(n));
    }
    if (nl == std::string::npos) {
        if (buf.empty()) return false;
        line = std::move(buf);
        buf.clear();
    } else {
        line.assign(buf, 0, nl);
        buf.erase(0, nl + 1);
    }
    if (!line.empty() && line.back() == '\r') line.pop_back();
    return true;
}

bool stdout_write(std::string_view data) {
    size_t off = 0;
    while (off < data.size()) {
        ssize_t n = write(1, data.data() + off, data.size() - off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        off += static_cast<size_t>(n);
    }
    return true;
}

bool spawn_detached(const std::string& exe, const std::vector<std::string>& args) {
    std::vector<std::string> store;
    store.push_back(exe);
    for (const auto& a : args) store.push_back(a);
    std::vector<char*> argv;
    for (auto& s : store) argv.push_back(s.data());
    argv.push_back(nullptr);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    posix_spawnattr_t at;
    posix_spawnattr_init(&at);
#ifdef POSIX_SPAWN_SETSID
    posix_spawnattr_setflags(&at, POSIX_SPAWN_SETSID);
#endif
    pid_t pid = 0;
    int rc = posix_spawn(&pid, exe.c_str(), &fa, &at, argv.data(), environ);
    posix_spawnattr_destroy(&at);
    posix_spawn_file_actions_destroy(&fa);
    return rc == 0;
}

bool has_display() {
    const char* x = std::getenv("DISPLAY");
    const char* w = std::getenv("WAYLAND_DISPLAY");
    return (x && *x) || (w && *w);
}

#endif

ControlServer::ControlServer(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ControlServer::~ControlServer() = default;
ControlConnection::ControlConnection(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
ControlConnection::~ControlConnection() = default;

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
    // Don't wait on Explorer: a hung window can block this broadcast for minutes (UI thread).
    SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST | SHCNF_FLUSHNOWAIT, nullptr, nullptr);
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
// Runs a program from PATH with stdio on /dev/null and waits for it. No shell, so
// arguments need no quoting. Returns its exit status, or -1 if it couldn't run.
int run_program(std::vector<std::string> args) {
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back(a.data());
    argv.push_back(nullptr);
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    pid_t pid = 0;
    int rc = posix_spawnp(&pid, argv[0], &fa, nullptr, argv.data(), environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0) return -1;
    int status = 0;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

std::string absolute_path(const std::string& path) {
    std::error_code ec;
    auto p = std::filesystem::absolute(fs::to_path(path), ec);
    return ec ? path : fs::to_utf8(p);
}

// file:// URI of an absolute path. Everything but unreserved characters and '/' is
// percent-encoded: torrent file names often contain spaces, '#', '%' or ','.
std::string file_uri(const std::string& path) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out = "file://";
    for (unsigned char c : path) {
        bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '/' ||
                     c == '-' || c == '.' || c == '_' || c == '~';
        if (plain) {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += kHex[c >> 4];
            out += kHex[c & 15];
        }
    }
    return out;
}

// One Exec= argument (Desktop Entry spec): '%' doubled, quoted when it holds reserved
// characters, then backslashes escaped once more for the key file.
std::string desktop_exec_arg(const std::string& arg) {
    std::string a;
    for (char c : arg) {
        a += c;
        if (c == '%') a += '%';
    }
    if (a.find_first_of(" \t\n\"'\\><~|&;$*?#()`") != std::string::npos) {
        std::string q = "\"";
        for (char c : a) {
            if (c == '"' || c == '`' || c == '$' || c == '\\') q += '\\';
            q += c;
        }
        a = q + "\"";
    }
    std::string out;
    for (char c : a) out += c == '\\' ? std::string("\\\\") : std::string(1, c);
    return out;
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
        "Exec=" + desktop_exec_arg(exe_path) + " %U\n"
        "Icon=monsoon\n"
        "Terminal=false\n"
        "Categories=Network;FileTransfer;P2P;\n"
        "MimeType=application/x-bittorrent;x-scheme-handler/magnet;\n"
        "StartupWMClass=monsoon\n";
    if (Error e = fs::write_file_atomic(apps + "/monsoon.desktop", desktop)) return e;
    // Icon=monsoon: the mark in the hicolor theme at a few sizes.
    for (int size : {48, 128, 256}) {
        std::string dir = std::format("{}/icons/hicolor/{}x{}/apps", data_home, size, size);
        fs::create_directories(dir);
        Rgba img = render_mark(size, false);
        fs::write_file_atomic(dir + "/monsoon.png", ByteSpan(gfx::encode_png(img.pixels.data(), img.width, img.height)));
    }
    run_program({"xdg-mime", "default", "monsoon.desktop", "x-scheme-handler/magnet"});
    run_program({"xdg-mime", "default", "monsoon.desktop", "application/x-bittorrent"});
    run_program({"update-desktop-database", apps});
    message = is_default_magnet_handler(exe_path)
                  ? "Monsoon now opens magnet links and .torrent files."
                  : "Registered. If another app still opens magnet links, choose Monsoon in your system's default apps.";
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
    // The FileManager1 D-Bus interface opens the folder with the item selected (Nautilus,
    // Dolphin, Nemo, Caja, Thunar...); without one, open the folder. --print-reply makes
    // dbus-send wait for the answer, so a missing service is reported. On a worker thread:
    // starting the file manager through D-Bus activation can take a few seconds.
    std::thread([abs = absolute_path(path)] {
        if (run_program({"dbus-send", "--session", "--print-reply", "--reply-timeout=10000",
                         "--dest=org.freedesktop.FileManager1", "--type=method_call", "/org/freedesktop/FileManager1",
                         "org.freedesktop.FileManager1.ShowItems", "array:string:" + file_uri(abs), "string:"}) == 0)
            return;
        std::string dir = fs::is_directory(abs) ? abs : fs::to_utf8(fs::to_path(abs).parent_path());
        run_program({"xdg-open", file_uri(dir)});
    }).detach();
#endif
}

void open_with_default_app(const std::string& path) {
#ifdef _WIN32
    ShellExecuteW(nullptr, L"open", utf8_to_wide(path).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#else
    SDL_OpenURL(file_uri(absolute_path(path)).c_str());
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
        // systemd-inhibit holds a logind inhibitor while its command runs. The command is
        // `cat` reading a pipe that only we write to, so it ends, and the lock goes, when we
        // close the pipe or exit for any reason (a crash can't leave the machine awake).
        int fds[2];
        if (pipe2(fds, O_CLOEXEC) != 0) return;
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, fds[0], 0);
        posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
        std::vector<std::string> args = {"systemd-inhibit", "--what=sleep:idle", "--who=Monsoon",
                                         "--why=Downloading torrents", "--mode=block", "cat"};
        std::vector<char*> argv;
        for (auto& a : args) argv.push_back(a.data());
        argv.push_back(nullptr);
        pid_t pid = 0;
        int rc = posix_spawnp(&pid, argv[0], &fa, nullptr, argv.data(), environ);
        posix_spawn_file_actions_destroy(&fa);
        close(fds[0]);
        if (rc != 0) {
            close(fds[1]);
            return;
        }
        child_pid_ = pid;
        pipe_fd_ = fds[1];
    } else if (child_pid_ > 0) {
        close(pipe_fd_);  // EOF for cat: systemd-inhibit exits and releases the lock
        pipe_fd_ = -1;
        while (waitpid(child_pid_, nullptr, 0) < 0 && errno == EINTR) {
        }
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

void set_instance_profile(const std::string& dir) {
    g_profile.clear();
    if (dir.empty()) return;
    std::string n = normalized_dir(dir);
    if (n == normalized_dir(default_state_path())) return;
    u64 h = 1469598103934665603ull;  // FNV-1a
    for (unsigned char c : n) h = (h ^ c) * 1099511628211ull;
    g_profile = std::format("-{:012x}", h & 0xFFFFFFFFFFFFull);
}

// Where state_dir() lives, without creating it (SDL_GetPrefPath creates it).
std::string default_state_path() {
#ifdef _WIN32
    wchar_t* appdata = nullptr;
    std::string base;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata))) base = wide_to_utf8(appdata);
    CoTaskMemFree(appdata);
    return base.empty() ? std::string("./monsoon-data") : base + "\\Monsoon";
#else
    const char* xdg = std::getenv("XDG_DATA_HOME");
    const char* home = std::getenv("HOME");
    if (xdg && *xdg) return std::string(xdg) + "/Monsoon";
    return home ? std::string(home) + "/.local/share/Monsoon" : std::string("./monsoon-data");
#endif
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
