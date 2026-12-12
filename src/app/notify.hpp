// Desktop notifications: which torrent events deserve one, and how they reach
// the desktop.
//
// * TorrentEventWatcher compares consecutive engine snapshots and reports
//   downloads that finished and torrents that stopped with an error. Torrents
//   that were already complete or errored when Monsoon started never notify.
// * DesktopNotifier sends notifications on Linux through
//   org.freedesktop.Notifications, with Monsoon's own minimal D-Bus client
//   (no libdbus). All socket I/O happens on a worker thread. On Windows the
//   toasts come from the tray icon instead (see tray.hpp).
#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "engine/model.hpp"

namespace mn::app {

struct TorrentEvent {
    enum class Kind : u8 { finished, failed };
    Kind kind = Kind::finished;
    engine::TorrentId id;
    std::string name;
    u64 size = 0;
    std::string error;
};

class TorrentEventWatcher {
public:
    // The first snapshot only records the starting state and reports nothing.
    std::vector<TorrentEvent> update(const engine::SessionSnapshot& snap, TimePoint now);

private:
    struct Seen {
        bool downloading = false;   // seen downloading (or fetching metadata) while incomplete
        bool in_error = false;
        std::string notified_error; // last error we told the user about (or that existed at startup)
    };
    std::map<engine::TorrentId, Seen> seen_;
    bool primed_ = false;
    TimePoint primed_at_{};
};

struct Notification {
    std::string title;
    std::string body;
    std::string tag;       // torrent id (hex) to select when the notification is clicked; may be empty
    bool problem = false;
};

// One notification per event; a burst of the same kind becomes one summary.
std::vector<Notification> describe(const std::vector<TorrentEvent>& events);

// RGBA8 image, straight alpha, rows top to bottom.
struct Rgba {
    int width = 0, height = 0;
    std::vector<u8> pixels;
};

// Monsoon's mark as in the sidebar: an ink tile with the rain cloud, drawn
// at exactly `size` pixels. `dark` gives the dark-appearance variant (light
// tile, dark cloud). Used for the tray icon and notification images.
Rgba render_mark(int size, bool dark);

class DesktopNotifier {
public:
    // Runs on the notifier's worker thread; post to the UI thread from it.
    using ClickFn = std::function<void(std::string tag)>;

    // nullptr where notifications go elsewhere (Windows: the tray icon).
    static std::unique_ptr<DesktopNotifier> create(ClickFn on_click, Rgba icon);
    virtual ~DesktopNotifier() = default;

    // Never blocks. Fails silently when there's no session bus or daemon.
    virtual void notify(const Notification& n) = 0;
    // Asks the session bus whether a StatusNotifierItem tray host is running.
    // `done` runs once, on the worker thread.
    virtual void check_tray_host(std::function<void(bool available)> done) = 0;
};

}  // namespace mn::app
