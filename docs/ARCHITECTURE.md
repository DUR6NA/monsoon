# Monsoon architecture

Monsoon is a native BitTorrent client written in C++20 with its own engine,
its own UI toolkit, its own font renderer and its own GPU renderer. The only
third-party library is **SDL3** (window, input, clipboard, file dialogs and the
SDL_GPU abstraction over Direct3D 12 / Vulkan). Everything else uses the C++
standard library and OS APIs.

Targets, treated equally: **Windows x64, Windows ARM64, Linux x64, Linux ARM64.**

## Modules

Each module is a static library in `src/<module>/` (`monsoon_<module>`, alias
`mn::<module>`) with unit tests in `tests/<module>/`. Headers are included as
`"<module>/<file>.hpp"`.

| Module    | Responsibility | Depends on |
|-----------|----------------|------------|
| `base`    | types, errors, bencode, JSON, endpoints, URLs, encodings, bitfield, logging, random, fs, thread pool, test framework | OS only |
| `crypto`  | SHA-1 / SHA-256 with runtime-dispatched hardware acceleration | base |
| `net`     | event loop (IOCP on Windows, epoll on Linux), TCP/UDP sockets, timers, async DNS, interfaces and gateway discovery, HTTP/1.1 client with TLS via the OS (SChannel on Windows, system OpenSSL loaded at runtime on Linux), SOCKS5 | base |
| `utp`     | uTP (BEP 29) with LEDBAT congestion control, **sans-IO** | base |
| `dht`     | Mainline DHT (BEP 5, 32, 42, 33), **sans-IO** | base, crypto |
| `tracker` | HTTP and UDP trackers (BEP 3, 15, 23, 7, 48), per-torrent tracker manager (BEP 12 tiers), LSD (BEP 14), port mapping (NAT-PMP, PCP, UPnP IGD) | base, crypto |
| `storage` | file layout, async disk I/O thread pool with write cache, piece hashing on the write path, recheck, part files, move/delete, v2 merkle trees (BEP 52) | base, crypto |
| `wire`    | peer wire protocol codec (BEP 3, 6, 10, 9, 11, 21, 52, 55), MSE/PE encryption (RC4 + DH), piece picker | base, crypto |
| `engine`  | metainfo (v1/v2/hybrid), BEP 52 hash transfer, magnet links, peer connections (TCP, uTP, SOCKS5/HTTP proxies), torrents, session, rate limiting, choking, web seeds, streaming deadlines, queueing, resume data, RSS feeds and rules, torrent creation, **diagnostics** and **auto-management** | all of the above |
| `font`    | TrueType/OpenType (glyf + CFF) parser, anti-aliased rasterizer, glyph atlas, text layout, system font fallback | base |
| `gfx`     | GPU renderer: SDF rounded rects, borders, shadows, glyphs, AA paths and images; SDL_GPU backend (D3D12/Vulkan) and OpenGL 3.3 / GLES 3 fallback; PNG screenshots | base, font, SDL3 |
| `ui`      | Monsoon's UI toolkit: layout, widgets, text input, tables, animation | gfx, font, base |
| `app`     | the application: main loop, screens, engine <-> UI glue | everything |

### Sans-IO protocol modules

`utp`, `dht` and the UDP tracker/LSD/port-mapping state machines never touch
sockets or clocks. They receive datagrams with `on_packet(from, bytes, now)`,
advance timers with `tick(now)`, and emit datagrams through a `SendFn`
callback. This keeps them deterministic and unit-testable, and lets the engine
multiplex them over one UDP socket per address family.

UDP dispatch order in the engine for each datagram:
1. UDP tracker client (only consumes packets matching an outstanding transaction from that endpoint)
2. DHT (bencoded dictionaries: first byte `d`)
3. uTP (everything else that parses as a uTP header)

## Threads

* **Network thread** — runs `net::EventLoop`. All protocol state (sessions,
  torrents, peers, DHT, uTP, trackers) lives here and is single-threaded. No locks
  in protocol code.
* **Disk threads** — `storage::DiskIo` worker pool. Completion callbacks are
  posted back to the network thread.
* **Hash threads** — part of the disk pool; SHA work never runs on the network thread.
* **Resolver/HTTP workers** — blocking `getaddrinfo` and HTTPS run on small
  worker pools inside `net`; results are posted to the network thread.
* **UI thread** — SDL events and rendering. It never touches engine state
  directly: it reads immutable snapshots (`engine::SessionSnapshot`) published
  by the network thread and sends commands through a thread-safe queue.

## Conventions

* C++20, namespace `mn::<module>`. Must compile warning-clean with MSVC (/W4),
  GCC 13 and Clang 17 on x64 and ARM64. Platform code is guarded with
  `#ifdef _WIN32` / `#ifdef __linux__`.
* No exceptions across module boundaries. Fallible calls return `mn::Error`
  (see `base/error.hpp`) or report it in a callback.
* Callbacks: a module never invokes a user callback re-entrantly from inside
  the call that registered it (post it instead), and never after the owning
  object is destroyed.
* All strings are UTF-8. Paths are UTF-8 and converted with `base/fs.hpp`.
* Time: `mn::TimePoint` (steady clock). Sans-IO modules take `now` as a parameter.
* Protocol parsing treats all remote input as hostile: bounds-check everything,
  cap allocations, never trust lengths.
* Tests use `base/test.hpp` (`TEST`, `CHECK`, `CHECK_EQ`, `REQUIRE`).

## Building

```
# Windows (Visual Studio 2022 Build Tools)
set VCPKG_ROOT=C:\path\to\vcpkg
cmake --preset windows-x64
cmake --build --preset windows-x64-release
ctest --preset windows-x64-release

# Build only some modules (no SDL3/vcpkg needed for engine modules)
cmake -S . -B build/dev-dht -G "Visual Studio 17 2022" -A x64 -DMONSOON_MODULES="base;crypto;dht"
cmake --build build/dev-dht --config Release
ctest --test-dir build/dev-dht -C Release --output-on-failure
```
