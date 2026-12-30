#!/usr/bin/env python3
"""Disk-safe HTTP/1.1 Range + COOP/COEP server for Mafia II demo assets.

Serves static files from web/ at /, /game-files.json, /game/<relpath> with HTTP Range
(206 Partial Content / 416) directly out of <repo>/.downloads/demo.zip (0 bytes
extra disk duplication via bounded in-memory LRU cache for deflated entries) or from an
extracted directory (--dir). Case-insensitive NTFS-style path matching is enabled on /game/.
"""

from __future__ import annotations

import argparse
import base64
import collections
import http.server
import json
import os
import re
import select
import socket
import ssl
import subprocess
import threading
import time
import urllib.parse
import zipfile
from pathlib import Path

import boot_pack

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_ZIP = ROOT / ".downloads/demo.zip"
ARCHIVE_PREFIX = "Mafia II - Public Demo/"
# Base story mode excludes the three standalone story DLC campaigns (~2.13 GB, 1,292 files + 9 .bkm movies)
# while keeping the 5 small car/suit packs (cnt_greaser, cnt_made_man, cnt_renegade, cnt_vegas, cnt_war_hero).
EXCLUDED_STORY_DLCS = (
    "pc/dlcs/cnt_betrayal_of_jimmy/",
    "pc/dlcs/cnt_jimmys_vendetta/",
    "pc/dlcs/cnt_joes_adventures/",
) + tuple(os.environ.get("M2_HIDE", "").split())   # lab: also leave these prefixes out, to see what the game does without them
EXCLUDED_STORY_DLC_MOVIES = (
    "dlc_ja_",
    "dlc_rtr_",
)


def strip_archive_prefix(name: str) -> str:
    if name.lower().startswith(ARCHIVE_PREFIX.lower()):
        return name[len(ARCHIVE_PREFIX) :]
    if "/" in name:
        return name.split("/", 1)[1]
    return name


class ZipAssetStore:
    """Thread-safe read-only asset store backed directly by demo.zip."""

    def __init__(self, zip_path: Path, cache_mb: int = 192, include_3rd: bool = False) -> None:
        self.zip_path = zip_path
        self.max_cache_bytes = max(16, cache_mb) * 1024 * 1024
        self._lock = threading.Lock()
        self._cache: collections.OrderedDict[str, bytes] = collections.OrderedDict()
        self._cache_bytes = 0
        self.entries: dict[str, tuple[str, zipfile.ZipInfo]] = {}
        self.files: list[list[object]] = []

        with zipfile.ZipFile(zip_path, "r") as zf:
            rows: list[tuple[str, int]] = []
            for info in zf.infolist():
                if info.is_dir():
                    continue
                rel = strip_archive_prefix(info.filename).lstrip("/")
                if not rel:
                    continue
                low = rel.lower()
                if not include_3rd and low.startswith("3rd/"):
                    continue
                if low not in self.entries:
                    self.entries[low] = (rel, info)
                    rows.append((rel, info.file_size))
            rows.sort(key=lambda r: r[0].lower())
            self.files = [[rel, sz] for rel, sz in rows]
        self.listing_json = json.dumps(self.files).encode("utf-8")

    def stat(self, rel: str) -> tuple[str, int] | None:
        hit = self.entries.get(rel.lstrip("/").lower())
        if not hit:
            return None
        return hit[0], hit[1].file_size

    def read_range(self, rel: str, start: int, end: int) -> tuple[int, bytes] | None:
        hit = self.entries.get(rel.lstrip("/").lower())
        if not hit:
            return None
        _, info = hit
        size = info.file_size
        if size == 0:
            return 0, b""
        if start < 0 or start >= size or end < start:
            return size, b""
        end = min(end, size - 1)
        length = end - start + 1

        if info.compress_type == zipfile.ZIP_STORED:
            with self._lock:
                with zipfile.ZipFile(self.zip_path, "r") as zf:
                    with zf.open(info, "r") as fp:
                        fp.seek(start)
                        return size, fp.read(length)

        low = rel.lstrip("/").lower()
        with self._lock:
            cached = self._cache.get(low)
            if cached is not None:
                self._cache.move_to_end(low)
                return size, cached[start : end + 1]

        with zipfile.ZipFile(self.zip_path, "r") as zf:
            data = zf.read(info)

        chunk = data[start : end + 1]
        if len(data) <= self.max_cache_bytes:
            with self._lock:
                if low in self._cache:
                    self._cache_bytes -= len(self._cache.pop(low))
                while self._cache and self._cache_bytes + len(data) > self.max_cache_bytes:
                    _, old = self._cache.popitem(last=False)
                    self._cache_bytes -= len(old)
                self._cache[low] = data
                self._cache_bytes += len(data)
        return size, chunk


class DirAssetStore:
    """Thread-safe asset store backed by an extracted directory."""

    def __init__(
        self,
        root_dir: Path,
        mounts: dict[str, Path] | None = None,
        exclude_prefixes: tuple[str, ...] = EXCLUDED_STORY_DLCS,
    ) -> None:
        # mounts: extra folders listed under a prefix, e.g. {"_physx": PhysX System Software} (host/files.c game_rel).
        self.root = root_dir.resolve()
        self.exclude_prefixes = tuple(p.lower().lstrip("/") for p in (exclude_prefixes or ()))
        self.entries: dict[str, tuple[str, Path, int]] = {}
        rows: list[tuple[str, int]] = []
        for prefix, top in [("", self.root)] + [(k + "/", v.resolve()) for k, v in (mounts or {}).items()]:
            if not top.is_dir():
                continue
            prefix_low = prefix.lower()
            stack = [(str(top), "", False)]
            while stack:
                cur_dir, rel_dir, via_link = stack.pop()
                with os.scandir(cur_dir) as it:
                    for entry in it:
                        is_link = entry.is_symlink()
                        if entry.is_dir(follow_symlinks=True):
                            sub_rel = rel_dir + entry.name + "/"
                            if self.exclude_prefixes:
                                sub_low = prefix_low + sub_rel.lower()
                                if any(sub_low.startswith(ex) for ex in self.exclude_prefixes):
                                    continue
                            stack.append((entry.path, sub_rel, via_link or is_link))
                            continue
                        if via_link or is_link:
                            p = Path(entry.path).resolve()
                            if top not in p.parents:
                                continue
                            rel = prefix + p.relative_to(top).as_posix()
                            low = rel.lower()
                            if self.exclude_prefixes and any(low.startswith(ex) for ex in self.exclude_prefixes):
                                continue
                            sz = p.stat().st_size
                        else:
                            rel = prefix + rel_dir + entry.name
                            low = rel.lower()
                            if self.exclude_prefixes and any(low.startswith(ex) for ex in self.exclude_prefixes):
                                continue
                            p = Path(entry.path)
                            sz = entry.stat(follow_symlinks=False).st_size
                        self.entries[low] = (rel, p, sz)
                        rows.append((rel, sz))
        rows.sort(key=lambda r: r[0].lower())
        self.files = [[rel, sz] for rel, sz in rows]
        self.listing_json = json.dumps(self.files).encode("utf-8")
        self.lean_json = b""

    def add_lean(self, top: Path) -> None:
        """The light preset's archives (tools/lean/lean.py): served at /game/lean/<path>, listed in /game-files.lean.json in place of
        the originals as [path, size, "lean/" + path]."""
        sizes = json.loads((top / "lean.json").read_text())
        for rel, size in sizes.items():
            if rel.lower() in self.entries:
                self.entries["lean/" + rel.lower()] = ("lean/" + rel, top / rel, size)
        rows = []
        for rel, size in self.files:
            hit = self.entries.get("lean/" + rel.lower())
            rows.append([rel, hit[2], hit[0]] if hit else [rel, size])
        self.lean_json = json.dumps(rows).encode("utf-8")

    def stat(self, rel: str) -> tuple[str, int] | None:
        hit = self.entries.get(rel.lstrip("/").lower())
        if not hit:
            return None
        return hit[0], hit[2]

    def read_range(self, rel: str, start: int, end: int) -> tuple[int, bytes] | None:
        hit = self.entries.get(rel.lstrip("/").lower())
        if not hit:
            return None
        _, path, size = hit
        if size == 0:
            return 0, b""
        if start < 0 or start >= size or end < start:
            return size, b""
        end = min(end, size - 1)
        with open(path, "rb") as fp:
            fp.seek(start)
            return size, fp.read(end - start + 1)


def game_mounts(physx: Path | None) -> dict[str, Path]:
    """Folders listed with the game's own: PhysX, and the languages of M2_LANG_DIR (its sds_<lang>/, tools/language.py)."""
    langs = os.environ.get("M2_LANG_DIR")
    return ({"_physx": physx} if physx else {}) | ({f"pc/{d.name}": d for d in sorted(Path(langs).glob("sds_*"))} if langs else {})


def build_movies_index(
    movies_dir: Path | None,
    exclude_prefixes: tuple[str, ...] = EXCLUDED_STORY_DLC_MOVIES,
) -> dict[str, Path]:
    """Case-insensitive index of .bkm files under movies_dir (read-only, zero copy)."""
    index: dict[str, Path] = {}
    if not movies_dir:
        return index
    top = movies_dir.resolve()
    if not top.is_dir():
        return index
    excl = tuple(p.lower() for p in (exclude_prefixes or ()))
    stack = [(str(top), "", False)]
    while stack:
        cur_dir, rel_dir, via_link = stack.pop()
        with os.scandir(cur_dir) as it:
            for entry in it:
                is_link = entry.is_symlink()
                if entry.is_dir(follow_symlinks=True):
                    stack.append((entry.path, rel_dir + entry.name + "/", via_link or is_link))
                    continue
                if not entry.name.lower().endswith(".bkm"):
                    continue
                if via_link or is_link:
                    p = Path(entry.path).resolve()
                    if top not in p.parents or not p.is_file():
                        continue
                    rel = p.relative_to(top).as_posix().lower()
                else:
                    if not entry.is_file(follow_symlinks=False):
                        continue
                    p = Path(entry.path)
                    rel = (rel_dir + entry.name).lower()
                if excl and any(rel.startswith(ex) for ex in excl):
                    continue
                index.setdefault(rel, p)
    return index


def make_handler(store: ZipAssetStore | DirAssetStore, web_dir: Path, save_dir: Path, build_dir: Path,
                 pack: Path | None = None, record: Path | None = None,
                 movies_index: dict[str, Path] | None = None, snap_dir: Path | None = None,
                 packs: Path | None = None):
    range_re = re.compile(r"^bytes=(\d+)-(\d*)$")
    snap_name_re = re.compile(r"^[A-Za-z0-9_.-]+\.(rnsnap|key)$")
    movies_map = movies_index or {}
    cors_headers = (
        ("Access-Control-Allow-Origin", "*"),
        ("Access-Control-Allow-Methods", "GET, POST, OPTIONS"),
        ("Access-Control-Allow-Headers", "Content-Type"),
    )

    class DemoHandler(http.server.SimpleHTTPRequestHandler):
        protocol_version = "HTTP/1.1"
        timeout = 300

        def reply(self, code: int, ctype: str, body: bytes, extra: list[tuple[str, str]] | None = None) -> None:
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            if extra:
                for k, v in extra:
                    self.send_header(k, v)
            self.end_headers()
            if self.command != "HEAD":
                self.wfile.write(body)

        def end_headers(self) -> None:
            self.send_header("Cross-Origin-Opener-Policy", "same-origin")
            self.send_header("Cross-Origin-Embedder-Policy", "require-corp")
            # Split artifacts carry the content hash in ?v=: the second thread (or a reload) reuses the HTTP cache
            # instead of re-downloading a multi-MiB secondary module.
            versioned = "?v=" in self.path and self.path.split("?", 1)[0].endswith(".wasm")
            self.send_header("Cache-Control",
                             "private, max-age=3600" if versioned else
                             "no-store" if self.path.startswith(("/save", "/log", "/telemetry")) else "no-cache")
            super().end_headers()

        # ---- /snap/: baked live snapshots (web/snap.js ?snap=load falls back here; ?snap=save:<n>&snapup=1 PUTs) ----
        def _snap_path(self, route: str) -> Path | None:
            name = route[len("/snap/"):]
            return snap_dir / name if snap_dir is not None and snap_name_re.match(name) else None

        def _snap_get(self, route: str, head: bool) -> None:
            p = self._snap_path(route)
            if p is None or not p.is_file():
                self.send_error(404)
                return
            size = p.stat().st_size
            self.send_response(200)
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Content-Length", str(size))
            self.end_headers()
            if head:
                return
            with p.open("rb") as f:
                while chunk := f.read(8 << 20):
                    self.wfile.write(chunk)

        def _snap_put(self, route: str) -> None:
            p = self._snap_path(route)
            if p is None:
                self.close_connection = True
                self.send_error(403)
                return
            n = int(self.headers.get("Content-Length", 0))
            snap_dir.mkdir(parents=True, exist_ok=True)
            tmp = p.with_name(p.name + ".tmp")
            with tmp.open("wb") as f:
                while n > 0:
                    chunk = self.rfile.read(min(n, 8 << 20))
                    if not chunk:
                        break
                    f.write(chunk)
                    n -= len(chunk)
            if n:
                tmp.unlink(missing_ok=True)
                self.close_connection = True
                self.send_error(400)
                return
            os.replace(tmp, p)
            self.send_response(204)
            self.send_header("Content-Length", "0")
            self.end_headers()

        def do_POST(self) -> None:
            route = self.path.split("?", 1)[0]
            if route not in ("/log", "/telemetry"):
                self.close_connection = True
                self.send_error(403)
                return
            n = int(self.headers.get("Content-Length", 0))
            if n > (16 << 20):
                self.close_connection = True
                self.send_error(413)
                return
            body = self.rfile.read(n)
            build_dir.mkdir(parents=True, exist_ok=True)
            is_hc = "HeadlessChrome" in self.headers.get("User-Agent", "")
            fname = ("webcheck.log" if is_hc else "web.log") if route == "/log" else (
                "webcheck.telemetry.ndjson" if is_hc else "telemetry.ndjson"
            )
            log_path = build_dir / fname
            if self.path.endswith("?new") and log_path.exists():
                os.replace(log_path, build_dir / ("prev." + fname))
            with open(log_path, "ab") as fp:
                fp.write(body)
            self.send_response(204)
            self.send_header("Content-Length", "0")
            self.end_headers()

        def _record(self, line: str) -> None:      # tools/boot_pack.py's input, in the order asked
            if record:
                with open(record, "a") as fp:
                    fp.write(line + "\n")

        def _serve_movie(self, rel: str) -> bool:
            low = rel.lstrip("/").lower()
            if not low.startswith("movies/") or not low.endswith(".bkm"):
                return False
            path = movies_map.get(low[7:])
            if path is None or not path.is_file():
                return False
            size = path.stat().st_size
            ctype = "application/octet-stream"
            rng = self.headers.get("Range")
            if rng:
                m = range_re.fullmatch(rng.strip())
                if not m:
                    self.reply(416, ctype, b"", [("Content-Range", f"bytes */{size}")])
                    return True
                a = int(m.group(1))
                b = min(int(m.group(2)) if m.group(2) else size - 1, size - 1) if size > 0 else -1
                if size == 0 or a >= size or b < a:
                    self.reply(416, ctype, b"", [("Content-Range", f"bytes */{size}")])
                    return True
                length = b - a + 1
                self.send_response(206)
                self.send_header("Content-Type", ctype)
                self.send_header("Content-Length", str(length))
                self.send_header("Accept-Ranges", "bytes")
                self.send_header("Content-Range", f"bytes {a}-{b}/{size}")
                self.end_headers()
                if self.command != "HEAD":
                    with open(path, "rb") as fp:
                        fp.seek(a)
                        rem = length
                        while rem > 0:
                            chunk = fp.read(min(rem, 1 << 20))
                            if not chunk:
                                break
                            self.wfile.write(chunk)
                            rem -= len(chunk)
                return True
            self.send_response(200)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(size))
            self.send_header("Accept-Ranges", "bytes")
            self.end_headers()
            if self.command != "HEAD":
                with open(path, "rb") as fp:
                    rem = size
                    while rem > 0:
                        chunk = fp.read(min(rem, 1 << 20))
                        if not chunk:
                            break
                        self.wfile.write(chunk)
                        rem -= len(chunk)
            return True

        def _serve_game(self, rel: str) -> None:
            if self._serve_movie(rel):
                return
            st = store.stat(rel)
            if st is None:
                self.send_error(404)
                return
            canon_rel, size = st
            ctype = self.guess_type(canon_rel)
            rng = self.headers.get("Range")
            if rng:
                m = range_re.fullmatch(rng.strip())
                if not m:
                    self.reply(416, "application/octet-stream", b"", [("Content-Range", f"bytes */{size}")])
                    return
                a = int(m.group(1))
                b = min(int(m.group(2)) if m.group(2) else size - 1, size - 1) if size > 0 else -1
                if size == 0 or a >= size or b < a:
                    self.reply(416, "application/octet-stream", b"", [("Content-Range", f"bytes */{size}")])
                    return
                res = store.read_range(canon_rel, a, b)
                assert res is not None
                _, body = res
                self._record(f"{canon_rel}\t{a}\t{b - a + 1}")
                self.reply(
                    206,
                    ctype,
                    body,
                    [
                        ("Accept-Ranges", "bytes"),
                        ("Content-Range", f"bytes {a}-{b}/{size}"),
                    ],
                )
                return
            res = store.read_range(canon_rel, 0, size - 1 if size else 0)
            assert res is not None
            _, body = res
            self.reply(200, ctype, body, [("Accept-Ranges", "bytes")])

        def _save_path(self, rel: str) -> Path | None:
            clean = os.path.normpath(rel.rstrip("/"))
            if not clean or clean in (".", "..") or clean.startswith(("../", "/")):
                return None
            base = save_dir.resolve()
            cand = (base / clean).resolve()
            if base not in cand.parents and cand != base:
                return None
            return cand

        def _serve_save(self, rel: str) -> None:
            p = self._save_path(rel)
            if p is None or not p.is_file():
                self.send_error(404)
                return
            data = p.read_bytes()
            size = len(data)
            rng = self.headers.get("Range")
            if rng:
                m = range_re.fullmatch(rng.strip())
                if not m:
                    self.reply(416, "application/octet-stream", b"", [("Content-Range", f"bytes */{size}")])
                    return
                a = int(m.group(1))
                b = min(int(m.group(2)) if m.group(2) else size - 1, size - 1) if size > 0 else -1
                if size == 0 or a >= size or b < a:
                    self.reply(416, "application/octet-stream", b"", [("Content-Range", f"bytes */{size}")])
                    return
                self.reply(206, "application/octet-stream", data[a : b + 1], [("Accept-Ranges", "bytes"), ("Content-Range", f"bytes {a}-{b}/{size}")])
                return
            self.reply(200, "application/octet-stream", data, [("Accept-Ranges", "bytes")])

        def do_PUT(self) -> None:
            route = urllib.parse.unquote(self.path.split("?", 1)[0].split("#", 1)[0])
            if route.startswith("/snap/"):
                self._snap_put(route)
                return
            if not route.startswith("/save/"):
                self.send_error(404)
                return
            rel = route[6:]
            is_dir = rel.endswith("/")
            p = self._save_path(rel)
            if p is None:
                self.send_error(403)
                return
            n = int(self.headers.get("Content-Length", 0))
            if n > (64 << 20):
                self.close_connection = True
                self.send_error(413)
                return
            body = self.rfile.read(n) if n > 0 else b""
            if is_dir:
                p.mkdir(parents=True, exist_ok=True)
            else:
                p.parent.mkdir(parents=True, exist_ok=True)
                tmp = p.with_name(p.name + ".tmp")
                tmp.write_bytes(body)
                os.replace(tmp, p)
            self.send_response(204)
            self.send_header("Content-Length", "0")
            self.end_headers()

        def do_DELETE(self) -> None:
            route = urllib.parse.unquote(self.path.split("?", 1)[0].split("#", 1)[0])
            if not route.startswith("/save/"):
                self.send_error(404)
                return
            p = self._save_path(route[6:])
            if p is None:
                self.send_error(403)
                return
            if p.is_file():
                p.unlink()
            elif p.is_dir():
                try:
                    p.rmdir()
                except OSError:
                    self.send_error(409)
                    return
            else:
                self.send_error(404)
                return
            self.send_response(204)
            self.send_header("Content-Length", "0")
            self.end_headers()

        def _serve_static_cached(self, route: str) -> bool:
            if not (route.startswith("/out/") or route.startswith("/img/")):
                return False
            path = Path(self.translate_path(route))
            if not path.is_file():
                return False
            ae = (self.headers.get("Accept-Encoding") or "").lower()
            enc = None
            serve_path = path
            if "zstd" in ae:
                z = path.with_name(path.name + ".zst")
                if z.is_file() and z.stat().st_mtime + 1.0 >= path.stat().st_mtime:
                    serve_path = z
                    enc = "zstd"
            if enc is None and "gzip" in ae:
                g = path.with_name(path.name + ".gz")
                if g.is_file() and g.stat().st_mtime + 1.0 >= path.stat().st_mtime:
                    serve_path = g
                    enc = "gzip"
            st = serve_path.stat()
            etag = f'"{st.st_size:x}-{st.st_mtime_ns:x}-{enc or "raw"}"'
            inm = self.headers.get("If-None-Match")
            if inm and inm.strip() == etag:
                self.send_response(304)
                self.send_header("ETag", etag)
                self.send_header("Vary", "Accept-Encoding")
                self.send_header("Content-Length", "0")
                self.end_headers()
                return True
            ctype = self.guess_type(str(path))
            self.send_response(200)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(st.st_size))
            self.send_header("ETag", etag)
            self.send_header("Vary", "Accept-Encoding")
            if enc:
                self.send_header("Content-Encoding", enc)
            self.end_headers()
            if self.command != "HEAD":
                with open(serve_path, "rb") as fp:
                    while True:
                        chunk = fp.read(1 << 20)
                        if not chunk:
                            break
                        self.wfile.write(chunk)
            return True

        def do_OPTIONS(self) -> None:
            route = urllib.parse.unquote(self.path.split("?", 1)[0].split("#", 1)[0])
            self.send_response(204)
            self.send_header("Content-Length", "0")
            self.end_headers()

        def do_GET(self) -> None:
            route = urllib.parse.unquote(self.path.split("?", 1)[0].split("#", 1)[0])
            slow, _, ms = os.environ.get("M2_SLOW", "").partition(":")          # M2_SLOW=voices:900  answers those paths 900 ms late: a player far away
            if slow and slow in route:
                time.sleep(float(ms) / 1000)
            if route in ("/game-files.json", "/game-z.json"):
                self._record(route)
            if route == "/game-z.json":
                self.reply(200, "application/json", b'{"piece":1,"files":{}}')
                return
            if route == "/healthz":
                self.reply(200, "application/json", json.dumps({"ok": True, "files": len(store.files)}).encode("utf-8"))
                return
            if route == "/game-files.json":
                self.reply(200, "application/json", store.listing_json)
                return
            if route == "/game-files.lean.json" and getattr(store, "lean_json", b""):
                self.reply(200, "application/json", store.lean_json)
                return
            if route == "/packs.json" and packs:
                self.reply(200, "application/json", json.dumps(sorted(p.name for p in packs.glob("*.pack"))).encode("utf-8"))
                return
            if route == "/save-files.json":
                files = []
                if save_dir.is_dir():
                    for d, dirs, names in os.walk(save_dir):
                        dp = Path(d)
                        if dp != save_dir and not dirs and not names:
                            files.append([dp.relative_to(save_dir).as_posix(), -1])
                        for n in names:
                            p = dp / n
                            files.append([p.relative_to(save_dir).as_posix(), p.stat().st_size])
                self.reply(200, "application/json", json.dumps(sorted(files)).encode("utf-8"))
                return
            if route.startswith("/save/"):
                self._serve_save(route[6:])
                return
            if route.startswith("/snap/"):
                self._snap_get(route, False)
                return
            if route == "/snap-files.json":
                names = sorted(p.name[:-7] for p in snap_dir.glob("*.rnsnap")) if snap_dir is not None and snap_dir.is_dir() else []
                self.reply(200, "application/json", json.dumps(names).encode("utf-8"), [("Cache-Control", "no-store")])
                return
            if route == "/save-backup.json":
                packed: dict[str, str] = {}
                if save_dir.is_dir():
                    for d, _, names in os.walk(save_dir):
                        for n in names:
                            p = Path(d) / n
                            packed[p.relative_to(save_dir).as_posix()] = base64.b64encode(p.read_bytes()).decode("ascii")
                self.reply(200, "application/json", json.dumps({"rn_saves": 1, "files": packed}).encode("utf-8"))
                return
            if route.startswith("/game/"):
                self._serve_game(route[6:])
                return
            if route.lower().startswith("/movies/"):
                rel = route[1:]
                if self._serve_movie(rel):
                    return
                if store.stat(rel) is not None:
                    self._serve_game(rel)
                    return
            if self._serve_static_cached(route):
                return
            super().do_GET()

        def do_HEAD(self) -> None:
            route = urllib.parse.unquote(self.path.split("?", 1)[0].split("#", 1)[0])
            if route.startswith("/snap/"):
                self._snap_get(route, True)
                return
            if (
                route in ("/healthz", "/game-files.json", "/save-files.json", "/save-backup.json")
                or route.startswith(("/game/", "/save/", "/out/", "/img/"))
                or route.lower().startswith("/movies/")
            ):
                self.do_GET()
                return
            super().do_HEAD()

        def translate_path(self, path: str) -> str:
            rel = urllib.parse.unquote(path.split("?", 1)[0].split("#", 1)[0]).lstrip("/")
            if packs and re.fullmatch(r"(boot|street)[.\w]*\.(pack|json)", rel) and (packs / rel).is_file():
                return str(packs / rel)
            if rel == "boot.pack" and pack:
                return str(pack)
            # Only expose the web runtime and mapped images from build/, never objects or logs.
            if rel in {"out/mafia2.js", "out/mafia2.wasm", "out/images.json", "out/split.json",
                       "out/small/mafia2.js", "out/small/mafia2.wasm"} or (
                rel.startswith("out/mafia2.") and rel.endswith(".wasm")
            ) or (rel.startswith("out/pipe_seed") and rel.endswith(".json")):
                return str(build_dir / "wasm" / rel[4:])
            if rel.startswith("img/"):
                # images.json lists the guest images by repository path (build/gog/img/x.dll), or by name (build/img/x).
                manifest = build_dir / "wasm/images.json"
                for entry in json.loads(manifest.read_text()) if manifest.is_file() else []:
                    if entry.rsplit("/", 1)[-1] == rel[4:]:
                        local = build_dir / rel
                        return str(local if local.is_file() else (ROOT / entry if "/" in entry else local))
                return str(web_dir / "__forbidden__")
            if not rel:
                rel = "index.html"
            candidate = (web_dir / os.path.normpath(rel)).resolve()
            if web_dir.resolve() not in candidate.parents and candidate != web_dir.resolve():
                return str(web_dir / "__forbidden__")
            return str(candidate)

        def log_message(self, format: str, *args: object) -> None:
            return

    DemoHandler.extensions_map = {
        **http.server.SimpleHTTPRequestHandler.extensions_map,
        ".wasm": "application/wasm",
        ".js": "text/javascript",
        ".mjs": "text/javascript",
    }
    return DemoHandler


def lan_addresses() -> list[str]:
    ips = []
    for probe in ("192.168.0.1", "10.0.0.1", "100.100.100.100"):  # no packet is sent: this only picks the route's source
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            try:
                s.connect((probe, 9))
                ips.append(s.getsockname()[0])
            except OSError:
                pass
    return [ip for ip in dict.fromkeys(ips) if not ip.startswith("127.")]


def lan_tls_context(tls_dir: Path) -> ssl.SSLContext:
    """Self-signed certificate for this machine's names, made once and again only when its addresses change."""
    names = [socket.gethostname().split(".")[0] + ".local", "localhost"]
    san = ",".join([f"DNS:{n}" for n in names] + [f"IP:{ip}" for ip in ["127.0.0.1", *lan_addresses()]])
    crt, key, stamp = tls_dir / "cert.pem", tls_dir / "key.pem", tls_dir / "san.txt"
    if not (crt.is_file() and key.is_file() and stamp.is_file() and stamp.read_text() == san):
        tls_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
        subprocess.run(["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "820", "-subj", "/CN=Mafia II (local)",
                        "-addext", f"subjectAltName={san}", "-addext", "extendedKeyUsage=serverAuth",
                        "-keyout", str(key), "-out", str(crt)], check=True, capture_output=True)
        stamp.write_text(san)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(crt, key)
    return ctx


def _start_lifecycle_watchdog(
    server: http.server.ThreadingHTTPServer,
    parent_pid: int | None,
    max_secs: float | None,
) -> None:
    """Exit cleanly when parent_pid dies (kernel kqueue, zero polling) or after max_secs."""
    if not parent_pid and not max_secs:
        return

    def _stop() -> None:
        try:
            server.shutdown()
            server.server_close()
        except Exception:
            pass
        os._exit(0)

    if parent_pid and parent_pid > 1:
        def _watch_parent() -> None:
            if hasattr(select, "kqueue"):
                try:
                    kq = select.kqueue()
                    ev = select.kevent(
                        parent_pid,
                        filter=select.KQ_FILTER_PROC,
                        flags=select.KQ_EV_ADD | select.KQ_EV_ONESHOT,
                        fflags=select.KQ_NOTE_EXIT,
                    )
                    kq.control([ev], 1)
                    kq.close()
                    _stop()
                    return
                except ProcessLookupError:
                    _stop()
                    return
                except OSError:
                    pass
            while True:
                try:
                    os.kill(parent_pid, 0)
                except ProcessLookupError:
                    _stop()
                    return
                except PermissionError:
                    pass
                time.sleep(0.5)

        threading.Thread(target=_watch_parent, daemon=True).start()

    if max_secs and max_secs > 0:
        timer = threading.Timer(max_secs, _stop)
        timer.daemon = True
        timer.start()


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=5180)
    parser.add_argument("--bind", default="127.0.0.1")
    parser.add_argument("--https", action="store_true", help="serve HTTPS with a local self-signed certificate (tools/share.sh)")
    parser.add_argument("--tls-dir", type=Path, default=Path.home() / ".mafia2-share", help="where that certificate is kept")
    parser.add_argument("--zip", type=Path, default=DEFAULT_ZIP, help="Read assets directly from demo.zip")
    parser.add_argument("--dir", type=Path, default=None, help="Serve /game/ from extracted directory instead of zip")
    parser.add_argument("--web-dir", type=Path, default=ROOT / "web")
    parser.add_argument("--save-dir", type=Path, default=ROOT / "save")
    parser.add_argument("--physx-dir", type=Path, help="PhysX System Software folder (Engine/v2.8.3), listed as /game/_physx/")
    parser.add_argument(
        "--movies-dir",
        type=Path,
        default=Path(os.environ["RN_MOVIES_DIR"]) if os.environ.get("RN_MOVIES_DIR") else None,
        help="Serve movies/<name>.bkm (case-insensitive) from this directory before falling back to game root (env: RN_MOVIES_DIR)",
    )
    parser.add_argument("--build", type=Path, default=ROOT / "build", help="build folder holding wasm/ (GOG: build/gog)")
    parser.add_argument("--cache-mb", type=int, default=192, help="Max RAM cache for deflated zip entries")
    parser.add_argument("--snap-dir", type=Path, help="baked snapshots served at /snap/<name>.rnsnap|.key (PUT stores them)")
    parser.add_argument("--pack", type=Path, help="boot pack served at /boot.pack (tools/boot_pack.py, --dir only)")
    parser.add_argument("--packs", type=Path, help="folder of tools/boot_pack.py --packs: boot and street packs, listed at /packs.json")
    parser.add_argument("--lean", type=Path, help="folder of tools/lean/lean.py: the light preset's archives, at /game/lean/")
    parser.add_argument("--record", type=Path, help="append the game requests served, tools/boot_pack.py's input")
    parser.add_argument("--include-3rd", action="store_true", help="Expose 3rd/ entries from zip")
    parser.add_argument(
        "--include-story-dlcs",
        action="store_true",
        help="Include the 3 standalone story DLCs (cnt_betrayal_of_jimmy, cnt_jimmys_vendetta, cnt_joes_adventures)",
    )
    parser.add_argument(
        "--parent-pid",
        type=int,
        default=int(os.environ["M2_PARENT_PID"]) if os.environ.get("M2_PARENT_PID") else None,
        help="Exit automatically when this PID exits (uses kqueue EVFILT_PROC on macOS; env: M2_PARENT_PID)",
    )
    parser.add_argument(
        "--max-secs",
        type=float,
        default=None,
        help="Hard lifetime cap in seconds before auto-exit (prevents immortal detached lab servers)",
    )
    args = parser.parse_args()
    # A browser gives another machine SharedArrayBuffer, WebGPU and OPFS only over HTTPS (localhost is the one exception).
    tls = lan_tls_context(args.tls_dir) if args.https else None

    exclude_dlcs = () if args.include_story_dlcs else EXCLUDED_STORY_DLCS
    exclude_movies = () if args.include_story_dlcs else EXCLUDED_STORY_DLC_MOVIES
    store: ZipAssetStore | DirAssetStore
    if args.dir is None and not args.zip.is_file():
        import m2env   # no --dir and no demo zip: this machine's game folder (tools/m2env.py)
        if not (m2env.GAME / "pc").is_dir():
            parser.error(f"no game folder at {m2env.GAME}: pass --dir <game folder> or run tools/setup.sh")
        args.dir = m2env.GAME
    if args.dir is not None:
        store = DirAssetStore(args.dir, game_mounts(args.physx_dir), exclude_prefixes=exclude_dlcs)
        if args.lean:
            store.add_lean(args.lean)
        src_desc = f"dir={args.dir}"
    else:
        store = ZipAssetStore(args.zip, cache_mb=args.cache_mb, include_3rd=args.include_3rd)
        src_desc = f"zip={args.zip} cache={args.cache_mb}MiB"

    pack = args.pack.resolve() if args.pack else None
    if pack:
        if args.dir is None:
            parser.error("--pack needs --dir")
        stale = boot_pack.stale(pack, store)
        if stale:
            parser.error(f"--pack is older than the game folder ({stale}): rebuild it with tools/boot_pack.py")
    movies_index = build_movies_index(args.movies_dir, exclude_prefixes=exclude_movies)
    if args.movies_dir is not None:
        src_desc += f" movies={args.movies_dir} ({len(movies_index)} bkm)"
    handler = make_handler(store, args.web_dir, args.save_dir, args.build.resolve(), pack, args.record, movies_index, args.snap_dir, args.packs)
    server = http.server.ThreadingHTTPServer((args.bind, args.port), handler)
    if tls:
        # Handshake on the request's own thread: a client still looking at the certificate warning must not stall accept.
        server.socket = tls.wrap_socket(server.socket, server_side=True, do_handshake_on_connect=False)
    print(f"Serving Mafia II demo on http{'s' if tls else ''}://{args.bind}:{args.port}/ ({src_desc}, files={len(store.files)})", flush=True)
    _start_lifecycle_watchdog(server, args.parent_pid, args.max_secs)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    main()
