// The tray icon and running in the background.
//
// Windows: Shell_NotifyIconW (NOTIFYICON_VERSION_4) on a hidden window owned by
// the UI thread; notifications are balloons from the same icon, which
// Windows 10/11 show as toasts. Linux: SDL's tray (StatusNotifierItem via
// appindicator, loaded at runtime) and freedesktop notifications over D-Bus.
//
// TrayController ties the window, the icon and notifications together:
// closing the window can hide it to the tray, the tooltip shows live speeds,
// and finished or failed downloads notify while the window isn't focused.
#pragma once

#include <functional>
#include <memory>

#include "app/notify.hpp"
#include "engine/client.hpp"

struct SDL_Window;

namespace mn::app {

class TrayController {
public:
    struct Hooks {
        // Runs a job on the UI thread soon (thread-safe).
        std::function<void(std::function<void()>)> post;
        // Opens the torrent list with this torrent selected.
        std::function<void(const engine::TorrentId&)> show_torrent;
    };
    // UI thread only, after SDL_Init.
    TrayController(SDL_Window* window, engine::Client& client, Hooks hooks);
    ~TrayController();
    TrayController(const TrayController&) = delete;
    TrayController& operator=(const TrayController&) = delete;

    // Before the window is first shown. True if it should stay hidden in the
    // tray (`--minimized` with "Keep running in the tray when closed" on).
    bool start_hidden(bool minimized);
    // The window's close button. True if the window went to the tray; false
    // means the app should quit (setting off, or no tray on this desktop).
    bool close_to_tray();
    // True while the window is hidden in the tray: don't render.
    bool window_hidden() const;
    // Shows, restores and focuses the window (tray click, second launch).
    void show_window();
    // Once per main-loop iteration; cheap when nothing changed.
    void tick();

    struct Impl;

private:
    std::shared_ptr<Impl> impl_;
};

}  // namespace mn::app
