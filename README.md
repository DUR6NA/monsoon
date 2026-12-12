# Monsoon

A native BitTorrent client with its own engine, its own UI toolkit, its own
font renderer and its own GPU renderer. Written in C++20. The only third-party
library is SDL3 (windowing, input, and the Direct3D 12 / Vulkan abstraction).

Runs on **Windows x64, Windows ARM64, Linux x64 and Linux ARM64**, built and
tested equally in CI.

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

**Everything else you expect:** magnet links and v1/v2/hybrid torrents, DHT,
PEX, LSD, UPnP/NAT-PMP/PCP, protocol encryption, web seeds, sequential
download and streaming, file priorities, queueing, seeding goals, speed
schedule, categories and tags, RSS auto-download with a smart episode filter,
watch folders, torrent creation, IP filters, SOCKS5 proxy and VPN interface
binding with a kill switch.

## Layout

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md). Modules live in `src/<module>`
with tests in `tests/<module>`.

## Building

Requirements: CMake ≥ 3.25, a C++20 compiler (MSVC 2022, GCC 13, Clang 17) and
[vcpkg](https://github.com/microsoft/vcpkg) for SDL3 (`VCPKG_ROOT` must point
at it).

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
