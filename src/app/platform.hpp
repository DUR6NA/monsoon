// OS integration for the app: single-instance forwarding, magnet/.torrent
// registration, revealing files, keeping the machine awake, standard folders.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "base/error.hpp"

namespace mn::app {

// Ensures one running Monsoon per user. The first instance becomes the server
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
#endif
};

std::string executable_path();
std::string default_download_dir();
std::string state_dir();  // per-user application data directory (created)

}  // namespace mn::app
