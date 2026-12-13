# Monsoon

A native BitTorrent client with its own engine, its own UI toolkit, its own
font renderer and its own GPU renderer. Written in C++20. The only third-party
library is SDL3 (windowing, input, and the Direct3D 12 / Vulkan abstraction).

Runs on **Windows x64, Windows ARM64, Linux x64 and Linux ARM64**, built and
tested equally in CI. **[Download the latest release](https://github.com/DUR6NA/monsoon/releases/latest)**
(Windows installer or portable zip, Linux tarball).

## What's different

**Swarm Doctor — it tells you why a download is slow.** Every torrent
continuously diagnoses itself from measured facts (tracker replies, DHT
reachability, connection outcomes, which peers have what you need, who is
choking you, rate-limiter queues, disk latency) and shows:

* a plain-language verdict: *"Stalled: nobody has the missing 312 MB"*,
  *"Limited by your download cap of 2.0 MB/s"*, *"Other peers can't connect to
  you"*, *"Your disk can't keep up"*;
* the **swarm funnel**: peers found → connected → have what you need →
  sending to you → your disk, with the narrowest stage highlighted;
* one-click fixes (add backup trackers, raise limits, turn on port forwarding,
  retry, change location).

**Swarm Boost — it goes and finds more seeds.** Starving public torrents get
proven public trackers added automatically (ranked by a reputation model
learned across all your torrents, refreshed daily from public lists), extra
DHT lookups and re-announces with backoff. Private torrents are never touched.

**Smart queue.** Stalled torrents keep searching without blocking a download
slot, so one dead torrent never holds up the rest.

**Safety scan.** Before anything downloads, Monsoon flags disguised programs
(`Movie.mp4.exe`), installers bundled with video, scripts and shortcuts.

**Performance.** IOCP on Windows, epoll on Linux, uTP with LEDBAT congestion
control (yields to your other traffic), hashing on the write path with SHA-NI /
ARMv8 crypto instructions, write coalescing, and a GPU UI that idles at ~0% CPU.

**AI agents can run it.** Monsoon is an [MCP](https://modelcontextprotocol.io)
server. Assistants like Claude can list torrents, preview and add them (the
safety scan stops them from adding flagged ones on their own), ask the Swarm
Doctor why something is slow, apply its fixes, pause, remove or set limits,
follow RSS feeds and write download rules, and get a file ready to play while
it downloads. See [Connecting an AI agent](#connecting-an-ai-agent).

**Feeds that download for you.** Follow RSS, Atom or Torznab feeds and write
rules in plain words ("look for: show 1080p", "skip: cam"), with an episode
filter that takes each episode once. The rule editor shows what it would match
in your feeds right now. Torrents a rule adds on its own are paused if the
safety scan flags them.

**Play while downloading.** Press play on a video that's still downloading:
Monsoon fetches the start and the end first (what players need to begin), then
the rest in order, and opens your player as soon as it can play.

**Everything else you expect:** magnet links and v1/v2/hybrid torrents (v2
file hashes are fetched from and served to peers, BEP 52), DHT, PEX, LSD,
UPnP/NAT-PMP/PCP, protocol encryption, uTP, web seeds (BEP 19), sequential
download, file priorities, queueing, seeding goals, a speed schedule,
categories, watch folders, a separate folder for unfinished downloads, torrent
creation (v1, v2 or hybrid), IP block lists, SOCKS5 and HTTP proxies for peers,
trackers and web seeds, VPN interface binding with a kill switch, a tray icon
with notifications, and keeping the computer awake while downloading.

## Layout

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md). Modules live in `src/<module>`
with tests in `tests/<module>`.

## Building

Requirements: CMake ≥ 3.25, a C++20 compiler (MSVC 2022 or newer, GCC 13,
Clang 17) and [vcpkg](https://github.com/microsoft/vcpkg) for SDL3
(`VCPKG_ROOT` must point at it).

```sh
# Windows
cmake --preset windows-x64        # or windows-arm64
cmake --build --preset windows-x64-release
ctest --preset windows-x64-release

# Linux (needs X11/Wayland development headers, see .github/workflows/build.yml)
cmake --preset linux-x64          # or linux-arm64
cmake --build --preset linux-x64-release
ctest --preset linux-x64-release
```

The result is a single self-contained executable (`monsoon` / `monsoon.exe`).

### Windows installer

The Windows build also produces `Monsoon-Setup-<version>-<arch>.exe` (target
`monsoon-setup`, sources in `src/setup`). It embeds `monsoon.exe` and installs
with one click, per user and without admin rights:

* to `%LOCALAPPDATA%\Programs\Monsoon`, with Start menu and desktop shortcuts and
  an entry in Settings › Apps › Installed apps (which runs its uninstaller);
* updating in place: a running Monsoon is asked to quit first;
* without taking over magnet links or `.torrent` files (Settings › General ›
  "Make default" does that);
* `/S` installs silently; `uninstall.exe --uninstall /S` removes it silently.
  Uninstalling keeps your torrents, settings and downloaded files.

The app icon is `assets/monsoon.ico`, generated from the mark by the
`monsoon-icon` target.

### Releasing

Bump `project(monsoon VERSION ...)` in `CMakeLists.txt`, optionally write
`docs/releases/<version>.md`, then push a matching tag (`git tag v0.2.0 && git
push origin v0.2.0`). CI builds all four targets and publishes them as a GitHub
release with checksums. A tag like `v0.2.0-beta.1` makes a pre-release.

## Connecting an AI agent

Point any MCP client at `monsoon mcp`. It speaks MCP over stdio and forwards
to the running Monsoon, starting it minimized if it isn't running (on Linux
without a display, it starts `monsoon --headless` instead). Agents see the same
torrents as the window, live.

Claude Code:

```sh
claude mcp add monsoon -- "C:/Program Files/Monsoon/monsoon.exe" mcp
```

Claude Desktop and other clients (`claude_desktop_config.json` or the
equivalent):

```json
{
  "mcpServers": {
    "monsoon": { "command": "/usr/local/bin/monsoon", "args": ["mcp"] }
  }
}
```

| Tool | What it does |
|---|---|
| `list_torrents` | Torrents with state, progress, speeds and a one-line health verdict (`filter`, `search`) |
| `get_torrent` | Files, trackers, peers summary, safety warnings, magnet link |
| `diagnose_torrent` | Swarm Doctor: headline, bottleneck stage, peer funnel, findings with fixes |
| `apply_fix` | Performs a fix from `diagnose_torrent` (`add_trackers`, `remove_download_limit`, ...) |
| `preview_torrent` | Name, size, files and safety scan of a magnet / .torrent without adding it |
| `add_torrent` | Adds it (`save_path`, `paused`, `sequential`, `only_files`) |
| `pause_torrent`, `resume_torrent` | One torrent, or `"all"` |
| `force_start_torrent`, `reannounce_torrent`, `recheck_torrent` | Start now, look for peers now, verify data |
| `remove_torrent` | Optionally with `delete_files` (marked destructive) |
| `set_file_priorities` | Skip / low / normal / high per file |
| `set_speed_limits` | Global limits and slow mode |
| `stream_file` | Play while downloading: start and end of a file first, then the rest in order |
| `session_status` | Speeds, counts, reachability, port forwarding, proxy, DHT, disk, recent events |
| `list_feeds` | RSS feeds with their newest items and rules (`refresh` checks every feed first) |
| `add_feed`, `remove_feed` | Follow or unfollow a feed |
| `set_rss_rule`, `remove_rss_rule` | Download rules: words to look for and skip, episodes, feeds, folder, category |
| `run_rss_rule`, `download_feed_item` | Download what a rule matches now, or one item |

Torrent ids are info-hashes; agents may also pass the first 6+ characters or the
torrent's name.

**Access.** The channel is local and per-user: a named pipe that only your
Windows account (and SYSTEM) can open, or an abstract UNIX socket that checks
the connecting process's UID on Linux. The bridge also refuses a server that
runs under another account. You can turn agent access off in Settings →
Automation → AI agents.

**Servers.** `monsoon --headless` runs the engine and the agent channel without
a window; stop it with Ctrl+C, SIGTERM or `monsoon --quit`.

**Profiles.** `--state DIR` runs a separate Monsoon with its own torrents,
settings, single-instance lock and agent channel, alongside the normal one.
Point agents at it with `monsoon mcp --state DIR`, and stop it with
`monsoon --quit --state DIR`.

## License

Monsoon is free software: you can redistribute it and/or modify it under the
terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version. See [LICENSE](LICENSE).

In short: you may use, study, change and share Monsoon, but if you distribute
it or anything built from it, you must release the complete source of that
version under the same license.

The bundled fonts in [assets/fonts](assets/fonts) (Inter, JetBrains Mono and
Instrument Serif) are licensed separately under the SIL Open Font License 1.1;
their license texts are next to the font files.
