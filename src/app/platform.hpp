// OS integration for the app: single-instance forwarding, magnet/.torrent
// registration, revealing files, keeping the machine awake, standard folders.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "base/error.hpp"

namespace mn::app {

// Instances that use a different state directory (--state DIR) are separate
// profiles: their own single-instance lock and agent channel, so several can
// run side by side. Call before SingleInstance/ControlServer/ControlConnection.
void set_instance_profile(const std::string& state_dir);

// Ensures one running Monsoon per user (and profile). The first instance becomes the server
// and receives the command-line arguments (magnets, .torrent paths) of later
// launches; later instances forward their arguments and should exit.
class SingleInstance {
public:
    // Returns nullptr if another instance is running and `args` were forwarded.
    static std::unique_ptr<SingleInstance> acquire(const std::vector<std::string>& args,
                                                   std::function<void(std::vector<std::string>)> on_args);
    ~SingleInstance();

    struct Impl;

private:
    explicit SingleInstance(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// Local control channel for agents (MCP). Messages are newline-delimited; the
// server answers every line with exactly one line (empty for notifications), so
// clients can work strictly request/response. Only processes running as the
// same user can connect: a per-user ACL on Windows, a peer UID check on Linux.
class ControlServer {
public:
    using Handler = std::function<std::string(std::string_view line)>;
    // Returns nullptr (and fills `error`) if the channel couldn't be created,
    // e.g. because another Monsoon instance already serves it.
    static std::unique_ptr<ControlServer> start(Handler handler, std::string& error);
    ~ControlServer();

    struct Impl;

private:
    explicit ControlServer(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

class ControlConnection {
public:
    static std::unique_ptr<ControlConnection> connect();
    ~ControlConnection();
    // Sends one line (a newline is appended) and returns the one-line reply.
    bool request(std::string_view line, std::string& reply);

    struct Impl;

private:
    explicit ControlConnection(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

// Raw stdio for the `monsoon mcp` bridge (works in the GUI-subsystem build).
bool stdin_read_line(std::string& line);
bool stdout_write(std::string_view data);

// Starts a program fully detached (no inherited handles, own session).
bool spawn_detached(const std::string& exe, const std::vector<std::string>& args);
// False on Linux without X11/Wayland (servers): use --headless there.
bool has_display();

// Registers Monsoon as a handler for magnet: links and .torrent files for the
// current user (no admin rights). Returns a message describing what happened.
Error register_file_associations(const std::string& exe_path, std::string& message);
bool is_default_magnet_handler(const std::string& exe_path);

// Shows a file or folder in the system file manager (selecting it when possible).
void reveal_in_file_manager(const std::string& path);
// Opens a file with its default application (e.g. play a video).
void open_with_default_app(const std::string& path);
void open_url(const std::string& url);

// Prevents system sleep while `active` (e.g. while torrents are downloading).
class SleepInhibitor {
public:
    ~SleepInhibitor();
    void set(bool active);

private:
    bool active_ = false;
#ifndef _WIN32
    int child_pid_ = -1;
    int pipe_fd_ = -1;  // write end of the pipe that keeps the inhibitor alive
#endif
};

std::string executable_path();
std::string default_download_dir();
std::string state_dir();
std::string default_state_path();  // state_dir() without creating it  // per-user application data directory (created)

}  // namespace mn::app
