#!/usr/bin/env python3
"""End-to-end test of web seeds (BEP 19) against a headless Monsoon.

    python webseed_e2e.py --monsoon build/ws/bin/Release/monsoon.exe [--keep]
    python webseed_e2e.py --monsoon ... --archive auto|<item id> [--proxy]   # real archive.org item

Local mode builds multi-file torrents whose only source is a web seed served
by range_server.py on 127.0.0.1 (no trackers; DHT/LSD/PEX/port mapping off),
runs `monsoon --headless` with its own --state / --download-dir in a temp
directory, drives it over `monsoon mcp` and checks:

  1. good:     a multi-file torrent (cross-file pieces, a BEP 47 pad file,
               special characters in names, a redirect) completes, files match
               byte for byte, pad files are never requested, the download limit
               applies, and a recheck passes;
  2. corrupt:  one file is corrupted on the server: the bad pieces are detected
               (never accepted), the web seed reports it and backs off, and the
               other files still complete;
  3. errors:   503 + Retry-After recovers; a 404 file is skipped while the others
               complete and the Swarm Doctor reports the web seed; a redirect
               loop and a server without Range support fail cleanly.

Everything (state, downloads, logs) lives in a temp directory that is deleted
afterwards unless --keep. Logs may contain your public IP in --archive mode:
they stay in that directory.
"""
import argparse
import hashlib
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from range_server import make_server  # noqa: E402

FAILURES = []


def check(cond, what):
    print(("  ok    " if cond else "  FAIL  ") + what, flush=True)
    if not cond:
        FAILURES.append(what)
    return cond


# ---------------------------------------------------------------------------
# Torrent building


def bencode(x):
    if isinstance(x, int):
        return b"i%de" % x
    if isinstance(x, str):
        x = x.encode("utf-8")
    if isinstance(x, (bytes, bytearray)):
        return b"%d:%s" % (len(x), bytes(x))
    if isinstance(x, list):
        return b"l" + b"".join(bencode(v) for v in x) + b"e"
    if isinstance(x, dict):
        items = sorted((k.encode("utf-8") if isinstance(k, str) else k, v) for k, v in x.items())
        return b"d" + b"".join(bencode(k) + bencode(v) for k, v in items) + b"e"
    raise TypeError(type(x))


def pattern(n, seed):
    out = bytearray(n)
    x = (seed * 2654435761) & 0xFFFFFFFF
    for i in range(n):
        x = (x * 1103515245 + 12345) & 0x7FFFFFFF
        out[i] = (x >> 16) & 0xFF
    return bytes(out)


def make_content(www, name, files):
    """files: [(relpath, size, seed)] -> [(relpath, data)], written under www/seed/<name>/."""
    out = []
    for rel, size, seed in files:
        data = pattern(size, seed)
        path = os.path.join(www, "seed", name, *rel.split("/"))
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)
        out.append((rel, data))
    return out


def make_torrent(path, name, files, piece_len, url_list, align=()):
    """v1 multi-file torrent; a BEP 47 pad file is inserted before each file index in `align`."""
    entries, stream = [], bytearray()
    for i, (rel, data) in enumerate(files):
        if i in align and len(stream) % piece_len:
            padlen = piece_len - len(stream) % piece_len
            entries.append({"length": padlen, "path": [".pad", str(padlen)], "attr": "p"})
            stream += b"\0" * padlen
        entries.append({"length": len(data), "path": rel.split("/")})
        stream += data
    pieces = b"".join(hashlib.sha1(stream[i:i + piece_len]).digest() for i in range(0, len(stream), piece_len))
    info = {"name": name, "piece length": piece_len, "pieces": pieces, "files": entries}
    t = {"info": info, "url-list": url_list, "created by": "webseed_e2e"}
    with open(path, "wb") as f:
        f.write(bencode(t))
    return hashlib.sha1(bencode(info)).hexdigest()


# ---------------------------------------------------------------------------
# Monsoon over MCP


class Mcp:
    def __init__(self, exe, state):
        self.p = subprocess.Popen([exe, "mcp", "--state", state], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.DEVNULL)
        self.next_id = 0
        self.lock = threading.Lock()
        self.rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                "clientInfo": {"name": "webseed-e2e", "version": "1"}})
        self._write({"jsonrpc": "2.0", "method": "notifications/initialized"})

    def _write(self, msg):
        self.p.stdin.write((json.dumps(msg) + "\n").encode("utf-8"))
        self.p.stdin.flush()

    def rpc(self, method, params):
        with self.lock:
            self.next_id += 1
            self._write({"jsonrpc": "2.0", "id": self.next_id, "method": method, "params": params})
            line = self.p.stdout.readline()
        if not line:
            raise RuntimeError("MCP bridge closed")
        r = json.loads(line)
        if "error" in r:
            raise RuntimeError(f"{method}: {r['error']}")
        return r["result"]

    def tool(self, name, **args):
        r = self.rpc("tools/call", {"name": name, "arguments": args})
        if r.get("isError"):
            raise RuntimeError(f"{name}: {r['content'][0]['text']}")
        if "structuredContent" in r:
            return r["structuredContent"]
        text = r["content"][0]["text"]
        try:
            return json.loads(text)
        except ValueError:
            return text

    def close(self):
        try:
            self.p.stdin.close()
            self.p.wait(10)
        except Exception:
            self.p.kill()


CRLF = bytes([13, 10])
CRLF2 = CRLF + CRLF


class ConnectProxy:
    """A minimal HTTP CONNECT proxy on 127.0.0.1 that records what it tunnels."""

    def __init__(self):
        self.sock = socket.create_server(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        self.seen = []
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while True:
            try:
                c, _ = self.sock.accept()
            except OSError:
                return
            threading.Thread(target=self._handle, args=(c,), daemon=True).start()

    @staticmethod
    def _pipe(a, b):
        try:
            while True:
                d = a.recv(65536)
                if not d:
                    break
                b.sendall(d)
        except OSError:
            pass
        for s in (a, b):
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def _handle(self, c):
        try:
            data = b""
            while CRLF2 not in data:
                chunk = c.recv(4096)
                if not chunk or len(data) > 65536:
                    return c.close()
                data += chunk
            line = data.split(CRLF)[0].decode("latin-1")
            self.seen.append(line)
            method, target = line.split(" ")[:2]
            if method != "CONNECT":
                c.sendall(b"HTTP/1.1 405 Method Not Allowed" + CRLF + b"Content-Length: 0" + CRLF2)
                return c.close()
            host, port = target.rsplit(":", 1)
            u = socket.create_connection((host, int(port)), timeout=30)
            c.sendall(b"HTTP/1.1 200 Connection established" + CRLF2)
            rest = data.split(CRLF2, 1)[1]
            if rest:
                u.sendall(rest)
            threading.Thread(target=self._pipe, args=(u, c), daemon=True).start()
            self._pipe(c, u)
        except OSError:
            c.close()

    def close(self):
        self.sock.close()


class Monsoon:
    def __init__(self, exe, work, proxy_port=None):
        self.exe = exe
        self.state = os.path.join(work, "state")
        self.dl = os.path.join(work, "downloads")
        os.makedirs(self.state, exist_ok=True)
        os.makedirs(self.dl, exist_ok=True)
        # Keep the test to the web seed: no DHT/LSD/PEX/UPnP, no automatic trackers.
        settings = {
            "downloads": {"download_dir": self.dl},
            "connection": {"enable_dht": False, "enable_lsd": False, "enable_pex": False, "port_mapping": False},
            "automation": {"auto_trackers": False, "fetch_tracker_lists": False},
        }
        if proxy_port:  # tracker/web seed HTTP through the proxy (settings.proxy.trackers)
            settings["connection"]["proxy"] = {"type": "http", "host": "127.0.0.1", "port": proxy_port,
                                               "trackers": True, "peers": True}
        with open(os.path.join(self.state, "settings.json"), "w", encoding="utf-8") as f:
            json.dump(settings, f)
        self.log_path = os.path.join(work, "monsoon.log")
        self.log = open(self.log_path, "wb")
        self.proc = subprocess.Popen([exe, "--headless", "--state", self.state, "--download-dir", self.dl],
                                     stdout=self.log, stderr=self.log)
        for _ in range(200):
            time.sleep(0.1)
            with open(self.log_path, "rb") as f:
                if b"running without a window" in f.read():
                    break
        self.mcp = Mcp(exe, self.state)

    def torrent(self, tid):
        return self.mcp.tool("get_torrent", id=tid)

    def quit(self):
        self.mcp.close()
        subprocess.run([self.exe, "--quit", "--state", self.state], timeout=30)
        try:
            self.proc.wait(60)
        except subprocess.TimeoutExpired:
            self.proc.kill()
        self.log.close()


def file_progress(t):
    return {f["path"]: f["progress_percent"] for f in t.get("files", [])}


def seed_statuses(t):
    return [w["status"] for w in t.get("web_seeds", [])]


def wait_for(m, tid, done, seconds, seen=None, quiet=False):
    """Polls get_torrent once a second until done(t) or the time runs out."""
    t = None
    last = ""
    end = time.time() + seconds
    while time.time() < end:
        t = m.torrent(tid)
        st = seed_statuses(t)
        if seen is not None:
            seen.update(st)
        line = f"    {t['progress_percent']:5.1f}%  {t.get('download_rate', '')}  {t['state']}  web seeds: {st}"
        if line != last and not quiet:
            print(line, flush=True)
            last = line
        if done(t):
            return t, True
        time.sleep(1)
    return t, False


def same_files(dl, name, files):
    ok = True
    for rel, data in files:
        p = os.path.join(dl, name, *rel.split("/"))
        if len(data) == 0:
            continue
        try:
            with open(p, "rb") as f:
                got = f.read()
        except OSError:
            got = None
        if got != data:
            print(f"    mismatch: {rel}")
            ok = False
    return ok


# ---------------------------------------------------------------------------
# Scenarios


def scenario_good(m, srv, base, www, work):
    print("1. good multi-file torrent via a redirecting web seed, 512 KB/s limit")
    name = "Good Set #1"
    files = make_content(www, name, [
        ("01 intro [live].bin", 100_000, 1),        # pieces span this file and the next ones
        ("a+b&c ü.dat", 50_000, 2),
        ("tiny.txt", 1, 3),
        ("empty.txt", 0, 4),
        ("sub dir/big file.bin", 3_000_000, 5),     # aligned by a pad file
        ("sub dir/last.bin", 700_001, 6),
    ])
    tpath = os.path.join(work, "good.torrent")
    ih = make_torrent(tpath, name, files, 65536, [base + "/redir/seed"], align={4})
    limit = 512 * 1024
    m.mcp.tool("set_speed_limits", download_kbps=limit // 1024)
    t0 = time.time()
    m.mcp.tool("add_torrent", source=tpath, save_path=m.dl)
    t, done = wait_for(m, ih, lambda t: t["progress_percent"] >= 100, 120)
    elapsed = time.time() - t0
    m.mcp.tool("set_speed_limits", download_kbps=0)
    total = sum(len(d) for _, d in files)
    check(done, f"completed ({total} bytes in {elapsed:.1f} s)")
    # The limiter allows ~0.5 s of burst and ~2 s of debt; anything faster ignored the limit.
    check(elapsed >= total / limit - 3.0, f"the 512 KB/s download limit applied ({total / elapsed / 1024:.0f} KB/s average)")
    check(same_files(m.dl, name, files), "downloaded files match the server's byte for byte")
    reqs = list(srv.requests)
    check(not any(".pad" in r for r in reqs), "pad files were never requested")
    check(any(r.startswith("GET /redir/seed/") for r in reqs), "requests went through the redirect")
    check(any(" bytes=" in r and " 206" in r for r in reqs), "range requests answered with 206")
    check(any("a%2Bb%26c%20%C3%BC.dat" in r for r in reqs), "file names were URL-escaped")
    ws = t.get("web_seeds", [])
    check(len(ws) == 1 and ws[0]["url"] == base + "/redir/seed", f"get_torrent lists the web seed: {ws}")
    m.mcp.tool("recheck_torrent", id=ih)
    time.sleep(1)
    t, ok = wait_for(m, ih, lambda t: t["state"] not in ("Checking", "Queued") and t["progress_percent"] >= 100, 60, quiet=True)
    check(ok, "recheck passes (100% after verification)")
    return ih


def scenario_corrupt(m, srv, base, www, work):
    print("2. one file corrupted on the server")
    name = "Corrupt Set"
    files = make_content(www, name, [(f"part{i}.bin", 600_000, 10 + i) for i in range(4)])
    tpath = os.path.join(work, "corrupt.torrent")
    ih = make_torrent(tpath, name, files, 65536, [base + "/seed"])
    # Corrupt 1000 bytes in the middle of part1.bin on the server only.
    p = os.path.join(www, "seed", name, "part1.bin")
    with open(p, "r+b") as f:
        f.seek(300_000)
        chunk = bytearray(f.read(1000))
        f.seek(300_000)
        f.write(bytes(b ^ 0x5A for b in chunk))
    seen = set()
    m.mcp.tool("add_torrent", source=tpath, save_path=m.dl)

    def others_done(t):
        fp = file_progress(t)
        return all(v >= 100 for k, v in fp.items() if not k.endswith("part1.bin")) and fp
    t, done = wait_for(m, ih, others_done, 120, seen)
    check(done, "the other files completed")
    t, _ = wait_for(m, ih, lambda t: False, 5, seen, quiet=True)
    fp = file_progress(t)
    bad = [v for k, v in fp.items() if k.endswith("part1.bin")]
    check(t["progress_percent"] < 100 and bad and bad[0] < 100, f"corrupt data was not accepted (part1.bin at {bad}%)")
    check(any("corrupt" in s.lower() for s in seen), f"the web seed reported corrupt data: {sorted(seen)}")
    # The good parts of the damaged file are on disk; the damaged pieces are not.
    good = [d for r, d in files if r != "part1.bin"]
    check(same_files(m.dl, name, [(r, d) for r, d in files if r != "part1.bin"]) and len(good) == 3,
          "the untouched files match")
    return ih


def scenario_errors(m, srv, base, www, work):
    print("3. server errors")
    # a) 503 + Retry-After for the first 3 requests of every file, then fine.
    name = "Flaky Set"
    files = make_content(www, name, [("x.bin", 400_000, 21), ("y.bin", 300_000, 22)])
    tpath = os.path.join(work, "flaky.torrent")
    ih = make_torrent(tpath, name, files, 65536, [base + "/flaky3/seed"])
    seen = set()
    m.mcp.tool("add_torrent", source=tpath, save_path=m.dl)
    t, done = wait_for(m, ih, lambda t: t["progress_percent"] >= 100, 120, seen)
    check(done and same_files(m.dl, name, files), "recovered from 503 Retry-After and completed")
    check(any("503" in s for s in seen), f"503 was reported while it lasted: {sorted(seen)}")

    # b) one file missing on the server (404).
    name = "Missing Set"
    files = make_content(www, name, [("have1.bin", 300_000, 31), ("gone.bin", 300_000, 32), ("have2.bin", 300_000, 33)])
    os.remove(os.path.join(www, "seed", name, "gone.bin"))
    tpath = os.path.join(work, "missing.torrent")
    # Pad-aligned, so no piece mixes the missing file with the others.
    ih = make_torrent(tpath, name, files, 65536, [base + "/seed"], align={1, 2})
    seen = set()
    m.mcp.tool("add_torrent", source=tpath, save_path=m.dl)

    def present_done(t):
        fp = file_progress(t)
        return fp and all(v >= 100 for k, v in fp.items() if not k.endswith("gone.bin"))
    t, done = wait_for(m, ih, present_done, 120, seen)
    check(done, "files present on the server completed")
    t, _ = wait_for(m, ih, lambda t: any("gone.bin" in s for s in seed_statuses(t)), 30, seen, quiet=True)
    check(any("gone.bin" in s and "on the server" in s for s in seen), f"the 404 was reported for that file: {sorted(seen)}")
    gone_reqs = [r for r in srv.requests if "gone.bin" in r]
    time.sleep(5)
    check(len([r for r in srv.requests if "gone.bin" in r]) == len(gone_reqs), "the missing file is not retried right away")
    d = m.mcp.tool("diagnose_torrent", id=ih)
    titles = json.dumps(d).lower()
    check("web seed" in titles, "the Swarm Doctor reports the unavailable web seed")

    # c) redirect loop, and a server that ignores Range.
    for label, route in (("Loop Set", "/loop/seed"), ("NoRange Set", "/norange/seed")):
        files = make_content(www, label, [("p.bin", 500_000, 41), ("q.bin", 500_000, 42)])
        tpath = os.path.join(work, label.replace(" ", "_") + ".torrent")
        ih = make_torrent(tpath, label, files, 65536, [base + route])
        seen = set()
        m.mcp.tool("add_torrent", source=tpath, save_path=m.dl)
        t, _ = wait_for(m, ih, lambda t: False, 12, seen, quiet=True)
        check(t["progress_percent"] < 100 and any("retrying" in x.lower() for x in seen),
              f"{label}: fails cleanly and backs off: {sorted(seen)}")


# ---------------------------------------------------------------------------
# archive.org


def pick_archive_item():
    q = ("mediatype:(texts OR audio) AND item_size:[5000000 TO 60000000] AND format:(Archive BitTorrent)")
    url = ("https://archive.org/advancedsearch.php?" + urllib.parse.urlencode(
        {"q": q, "fl[]": "identifier", "rows": "20", "output": "json", "sort[]": "downloads desc"}))
    with urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "webseed-e2e"}), timeout=60) as r:
        docs = json.load(r)["response"]["docs"]
    return docs[0]["identifier"]


def bdecode_span(data, i=0):
    """Returns (value, end). Dict values are decoded; raw spans are kept in a side table."""
    c = data[i:i + 1]
    if c == b"i":
        e = data.index(b"e", i)
        return int(data[i + 1:e]), e + 1
    if c == b"l":
        out, i = [], i + 1
        while data[i:i + 1] != b"e":
            v, i = bdecode_span(data, i)
            out.append(v)
        return out, i + 1
    if c == b"d":
        out, i = {}, i + 1
        while data[i:i + 1] != b"e":
            k, i = bdecode_span(data, i)
            start = i
            v, i = bdecode_span(data, i)
            out[k] = (v, start, i)
        return out, i + 1
    colon = data.index(b":", i)
    n = int(data[i:colon])
    return data[colon + 1:colon + 1 + n], colon + 1 + n


def web_seeds_only(data, only_redirecting=False):
    """The same torrent (byte-identical info dict) with only its url-list: no trackers.
    only_redirecting keeps just https://archive.org/download/, which answers with
    redirects to the storage nodes (the ia*.us.archive.org entries are direct)."""
    root, _ = bdecode_span(data)
    _, s, e = root[b"info"]
    urls = root[b"url-list"][0]
    urls = [u[0] if isinstance(u, tuple) else u for u in urls] if isinstance(urls, list) else [urls]
    if only_redirecting:
        urls = [u for u in urls if bytes(u).startswith(b"https://archive.org/")] or urls
    return b"d4:info" + data[s:e] + b"8:url-list" + bencode([bytes(u) for u in urls]) + b"e", urls


def scenario_archive(m, item, work, proxy=None):
    if item == "auto":
        item = pick_archive_item()
    print(f"archive.org item: {item}")
    url = f"https://archive.org/download/{item}/{item}_archive.torrent"
    tpath = os.path.join(work, "archive.torrent")
    for attempt in range(4):  # archive.org has the odd transient 5xx
        try:
            with urllib.request.urlopen(urllib.request.Request(url, headers={"User-Agent": "webseed-e2e"}), timeout=60) as r:
                data = r.read()
            break
        except urllib.error.HTTPError as e:
            if attempt == 3 or e.code < 500:
                raise
            time.sleep(5)
    # Trackers removed (DHT/LSD/PEX are off too): only the web seeds can deliver,
    # and archive.org answers them with redirects to its storage nodes.
    data, urls = web_seeds_only(data, only_redirecting=True)
    print(f"  url-list: {[u.decode() for u in urls]}")
    with open(tpath, "wb") as f:
        f.write(data)
    info = m.mcp.tool("preview_torrent", source=tpath)
    ih = info["info_hash"][:40]
    print(f"  {info['name']}: {info['size_bytes']} bytes, {len(info['files'])} files")
    m.mcp.tool("add_torrent", source=tpath, save_path=m.dl)
    seen = set()
    t, done = wait_for(m, ih, lambda t: t["progress_percent"] >= 100, 900, seen)
    check(done, f"archive.org item completed from web seeds alone (web seeds: {t.get('web_seeds')})")
    m.mcp.tool("recheck_torrent", id=ih)
    time.sleep(1)
    t, ok = wait_for(m, ih, lambda t: t["state"] not in ("Checking", "Queued") and t["progress_percent"] >= 100, 300, quiet=True)
    check(ok, "recheck passes")
    if proxy:
        tunnels = sorted(set(x for x in proxy.seen if x.startswith("CONNECT ")))
        check(any("archive.org:443" in x for x in tunnels), f"web seed HTTPS went through the proxy: {tunnels}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--monsoon", required=True)
    ap.add_argument("--keep", action="store_true", help="keep the temp directory")
    ap.add_argument("--archive", help="'auto' or an archive.org item id (real-world test instead of the local one)")
    ap.add_argument("--proxy", action="store_true", help="--archive through a local HTTP CONNECT proxy")
    a = ap.parse_args()
    exe = os.path.abspath(a.monsoon)
    work = tempfile.mkdtemp(prefix="monsoon-webseed-")
    print(f"work dir: {work}")
    srv = m = proxy = None
    try:
        www = os.path.join(work, "www")
        os.makedirs(www)
        srv = make_server(www, 0, os.path.join(work, "server.log"))
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        base = f"http://127.0.0.1:{srv.server_address[1]}"
        if a.proxy:
            proxy = ConnectProxy()
        m = Monsoon(exe, work, proxy.port if proxy else None)
        if a.archive:
            scenario_archive(m, a.archive, work, proxy)
        else:
            scenario_good(m, srv, base, www, work)
            scenario_corrupt(m, srv, base, www, work)
            scenario_errors(m, srv, base, www, work)
    finally:
        if m:
            m.quit()
        if srv:
            srv.shutdown()
        if proxy:
            proxy.close()
        if a.keep:
            print(f"kept {work}")
        else:
            shutil.rmtree(work, ignore_errors=True)
    print(f"\n{'PASS' if not FAILURES else 'FAIL'}: {len(FAILURES)} failure(s)")
    for f in FAILURES:
        print("  - " + f)
    return 1 if FAILURES else 0


if __name__ == "__main__":
    sys.exit(main())
