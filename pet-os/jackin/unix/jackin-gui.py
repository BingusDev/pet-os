#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
JACK IN desktop GUI for macOS and Linux (Python 3 stdlib + tkinter).

Matches the Mega Man Battle Network PET aesthetic of the Windows app:
  - Deep PET navy frames, cyan bevels, gold section tabs, blueprint grid
  - Navi portrait + NAME.EXE ONLINE status (updated from the PET's `navi` msg)
  - Chip Folder sidebar with live chip art & letter codes
  - Chat log + live event log + voice push-to-talk (arecord / sox)
  - PC STATUS cards with segmented green/gold/red meter bars
  - Live RGB565 RLE PET screen mirror with keyboard/mouse chip driving
  - Opt-in Ask mode (Yes/No confirmation per command) & Share PC Internet

Starts strictly in Read mode with Share PC Internet off. Uses zero third-party
packages; falls back to jackin-client.sh when tkinter or a display is absent.
"""

from __future__ import annotations

import base64
import ipaddress
import json
import os
import platform
import queue
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
from pathlib import Path
from typing import Any, Optional

APP_NAME = "jackin-py 1.0"
DEFAULT_PET_HOST = os.environ.get("JACKIN_PET", "10.55.0.1")
DEFAULT_PET_PORT = int(os.environ.get("JACKIN_PORT", "7341"))
DEFAULT_TUNNEL_PORT = int(os.environ.get("JACKIN_TUNNEL_PORT", "7342"))
ALLOW_LOOPBACK = os.environ.get("JACKIN_TEST_ALLOW_LOOPBACK", "0") == "1"

# Palette matching the PET hardware and Windows JackIn.ps1.
C_NAVY = "#0a1f3c"
C_FRAME = "#0c2a6a"
C_PANEL = "#082050"
C_EDGE = "#001030"
C_CYAN = "#58c8f8"
C_YELLOW = "#f8e858"
C_INK = "#402000"
C_SEL = "#f8f070"
C_SEL_INK = "#203060"
C_IDLE = "#5878a0"
C_IDLE_INK = "#d0e0f0"
C_NET = "#30a0e8"
C_OUT = "#e83030"
C_GREEN = "#58f898"
C_RED = "#f85858"
C_PAPER = "#eef5ff"
C_PAPER_INK = "#102040"
C_HINT = "#7898c0"
C_PINK = "#f8a8e0"
C_TEXT = "#c8e8ff"
C_PLATE = "#04122c"
C_GRID_BG = "#081b40"
C_GRID_LINE = "#183c78"
C_MIC = "#c050f0"


# ---- Pure protocol, RLE, scan & trust helpers (tested headlessly in CI) ------


def os_id() -> str:
    return "macos" if sys.platform == "darwin" else "linux"


def default_opener() -> str:
    env = os.environ.get("JACKIN_OPENER")
    if env:
        return env
    return "open" if os_id() == "macos" else "xdg-open"


def find_app_browser() -> Optional[str]:
    """Return a Chromium-family browser binary that supports --app=<url> windows."""
    if os.environ.get("JACKIN_OPENER"):
        return None
    if os_id() == "macos":
        candidates = [
            "/Applications/Google Chrome.app/Contents/MacOS/Google Chrome",
            "/Applications/Microsoft Edge.app/Contents/MacOS/Microsoft Edge",
            "/Applications/Brave Browser.app/Contents/MacOS/Brave Browser",
            "/Applications/Chromium.app/Contents/MacOS/Chromium",
        ]
        for path in candidates:
            if os.path.isfile(path) and os.access(path, os.X_OK):
                return path
        return None
    for name in ("google-chrome", "google-chrome-stable", "chromium", "chromium-browser", "microsoft-edge", "brave-browser"):
        found = shutil.which(name)
        if found:
            return found
    return None


def trust_path() -> Path:
    override = os.environ.get("JACKIN_TRUST_FILE")
    if override:
        return Path(override)
    xdg = os.environ.get("XDG_CONFIG_HOME")
    base = Path(xdg) if xdg else (Path.home() / ".config")
    target = base / "pet-os" / "jackin-trust"
    legacy = base / "alicepet" / "jackin-trust"
    if not target.exists() and legacy.is_file():
        try:
            target.parent.mkdir(parents=True, exist_ok=True)
            data = legacy.read_bytes()
            fd = os.open(str(target), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
            with os.fdopen(fd, "wb") as f:
                f.write(data)
        except OSError:
            pass
    return target


def load_trust_token() -> str:
    p = trust_path()
    try:
        tok = p.read_text(encoding="ascii").strip()
    except OSError:
        return ""
    if len(tok) == 64 and all(c in "0123456789abcdef" for c in tok):
        return tok
    return ""


def save_trust_token(token: str) -> bool:
    p = trust_path()
    tok = (token or "").strip()
    if len(tok) != 64 or not all(c in "0123456789abcdef" for c in tok):
        try:
            p.unlink(missing_ok=True)
        except OSError:
            pass
        return False
    try:
        p.parent.mkdir(parents=True, exist_ok=True)
        fd = os.open(str(p), os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w", encoding="ascii") as f:
            f.write(tok + "\n")
        os.chmod(str(p), 0o600)
        return True
    except OSError:
        return False


def valid_pet_url(url: str, pet_host: str) -> bool:
    if not url or url.startswith("-") or any(c.isspace() or ord(c) < 32 for c in url):
        return False
    try:
        parsed = urllib.parse.urlsplit(url)
    except ValueError:
        return False
    if parsed.scheme != "http" or not parsed.hostname:
        return False
    return parsed.hostname in ("10.55.0.1", pet_host)


def is_blocked_ip(ip_str: str, pet_host: str, allow_loopback: bool = ALLOW_LOOPBACK) -> bool:
    if allow_loopback:
        return False
    try:
        ip = ipaddress.ip_address(ip_str)
    except ValueError:
        return True
    if ip.is_loopback or ip.is_unspecified or ip.is_link_local or ip.is_multicast:
        return True
    return ip_str == pet_host


def decode_rle_rgb565(rle_bytes: bytes, rgb_buf: bytearray, start_pixel: int, max_pixels: int) -> int:
    """Decode Jack In RGB565 RLE stream into an RGB24 bytearray.

    Wire format (from jack_in_chip.cpp::rle_rgb565):
      3-byte tuples: (count_byte, lo_byte, hi_byte) where count = count_byte + 1 (1..256)
      and pixel = lo | (hi << 8) in RGB565.
    """
    n = len(rle_bytes)
    written = 0
    out_off = start_pixel * 3
    limit = min(max_pixels, (len(rgb_buf) // 3) - start_pixel)
    i = 0
    while i + 2 < n and written < limit:
        run = rle_bytes[i] + 1
        px = rle_bytes[i + 1] | (rle_bytes[i + 2] << 8)
        i += 3
        r = ((px >> 11) & 0x1F) * 255 // 31
        g = ((px >> 5) & 0x3F) * 255 // 63
        b = (px & 0x1F) * 255 // 31
        take = min(run, limit - written)
        chunk = bytes((r, g, b)) * take
        rgb_buf[out_off : out_off + take * 3] = chunk
        out_off += take * 3
        written += take
    return written


def rgb_to_ppm(width: int, height: int, rgb_buf: bytearray) -> bytes:
    header = f"P6\n{width} {height}\n255\n".encode("ascii")
    return header + bytes(rgb_buf[: width * height * 3])


def host_name() -> str:
    if os_id() == "macos":
        try:
            r = subprocess.run(["scutil", "--get", "ComputerName"], capture_output=True, text=True, timeout=2)
            if r.returncode == 0 and r.stdout.strip():
                return r.stdout.strip()
        except OSError:
            pass
    return socket.gethostname().split(".")[0] or "pc"


def scan_cpu() -> Optional[int]:
    try:
        if os_id() == "macos":
            r = subprocess.run(["top", "-l", "2", "-n", "0", "-s", "1"], capture_output=True, text=True, timeout=6)
            busy = None
            for line in r.stdout.splitlines():
                if "CPU usage" in line:
                    parts = line.replace(",", " ").split()
                    for idx, tok in enumerate(parts):
                        if tok == "idle" and idx > 0:
                            val = float(parts[idx - 1].rstrip("%"))
                            busy = max(0, min(100, int(100.0 - val)))
            return busy
        with open("/proc/stat", "r", encoding="ascii") as f:
            p1 = [int(x) for x in f.readline().split()[1:]]
        time.sleep(0.5)
        with open("/proc/stat", "r", encoding="ascii") as f:
            p2 = [int(x) for x in f.readline().split()[1:]]
        dt = sum(p2) - sum(p1)
        di = (p2[3] + (p2[4] if len(p2) > 4 else 0)) - (p1[3] + (p1[4] if len(p1) > 4 else 0))
        if dt <= 0:
            return None
        return max(0, min(100, int(100 * (dt - di) / dt)))
    except Exception:
        return None


def scan_ram() -> Optional[int]:
    try:
        if os_id() == "macos":
            tot = int(subprocess.check_output(["sysctl", "-n", "hw.memsize"], text=True, timeout=2).strip())
            out = subprocess.check_output(["vm_stat"], text=True, timeout=2)
            ps = a = w = c = 0
            for line in out.splitlines():
                if "page size of" in line:
                    ps = int(line.split("page size of")[1].split()[0])
                elif line.startswith("Pages active:"):
                    a = int(line.split(":")[1].strip().rstrip("."))
                elif line.startswith("Pages wired down:"):
                    w = int(line.split(":")[1].strip().rstrip("."))
                elif line.startswith("Pages occupied by compressor:"):
                    c = int(line.split(":")[1].strip().rstrip("."))
            if ps > 0 and tot > 0:
                return max(0, min(100, int(100 * (a + w + c) * ps / tot)))
            return None
        mem_total = mem_avail = 0
        with open("/proc/meminfo", "r", encoding="ascii") as f:
            for line in f:
                if line.startswith("MemTotal:"):
                    mem_total = int(line.split()[1])
                elif line.startswith("MemAvailable:"):
                    mem_avail = int(line.split()[1])
        if mem_total > 0:
            return max(0, min(100, int(100 * (mem_total - mem_avail) / mem_total)))
    except Exception:
        pass
    return None


def scan_disk_free() -> Optional[int]:
    try:
        st = os.statvfs("/")
        if st.f_blocks > 0:
            return max(0, min(100, int(100 * st.f_bavail / st.f_blocks)))
    except Exception:
        pass
    return None


def scan_startup() -> int:
    folder = Path.home() / ("Library/LaunchAgents" if os_id() == "macos" else ".config/autostart")
    try:
        return sum(1 for _ in folder.iterdir())
    except OSError:
        return 0


def scan_top() -> list[dict[str, Any]]:
    try:
        r = subprocess.run(["ps", "-axo", "rss=,comm="], capture_output=True, text=True, timeout=3)
        items: list[tuple[int, str]] = []
        for line in r.stdout.splitlines():
            parts = line.strip().split(None, 1)
            if len(parts) == 2 and parts[0].isdigit():
                mb = int(parts[0]) // 1024
                name = os.path.basename(parts[1].strip())[:32]
                items.append((mb, name))
        items.sort(key=lambda x: x[0], reverse=True)
        return [{"name": name, "mb": mb} for mb, name in items[:5]]
    except Exception:
        return []


def run_reverse_tunnel(
    tid: Any,
    host: str,
    port: int,
    pet_host: str,
    tunnel_port: int,
    on_fail: Any,
    stop_event: threading.Event,
) -> None:
    if not host or port < 1 or port > 65535:
        on_fail(tid)
        return
    upstream = None
    try:
        infos = socket.getaddrinfo(host, port, type=socket.SOCK_STREAM)
        for fam, stype, proto, _, sa in infos:
            if is_blocked_ip(sa[0], pet_host):
                on_fail(tid)
                return
            try:
                s = socket.socket(fam, stype, proto)
                s.settimeout(10)
                s.connect(sa)
                s.settimeout(None)
                upstream = s
                break
            except OSError:
                try:
                    s.close()
                except OSError:
                    pass
    except OSError:
        pass
    if upstream is None:
        on_fail(tid)
        return

    try:
        tunnel = socket.create_connection((pet_host, tunnel_port), timeout=10)
        tunnel.settimeout(None)
        tunnel.sendall(f"tunnel {tid}\n".encode("ascii"))
    except OSError:
        upstream.close()
        on_fail(tid)
        return

    def pipe(src: socket.socket, dst: socket.socket) -> None:
        try:
            while not stop_event.is_set():
                data = src.recv(16384)
                if not data:
                    break
                dst.sendall(data)
            try:
                dst.shutdown(socket.SHUT_WR)
            except OSError:
                pass
        except OSError:
            try:
                dst.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    t1 = threading.Thread(target=pipe, args=(upstream, tunnel), daemon=True)
    t2 = threading.Thread(target=pipe, args=(tunnel, upstream), daemon=True)
    t1.start()
    t2.start()
    t1.join()
    t2.join()
    for sock in (upstream, tunnel):
        try:
            sock.close()
        except OSError:
            pass


class LocalLoopbackProxy:
    """Forwards 127.0.0.1:<ephemeral> -> pet_host:port so browser RomM cores get a secure context."""

    def __init__(self) -> None:
        self._srv: Optional[socket.socket] = None
        self._target: Optional[tuple[str, int]] = None
        self.port: int = 0

    def start(self, target_host: str, target_port: int) -> int:
        if self._srv and self._target == (target_host, target_port):
            return self.port
        self.stop()
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind(("127.0.0.1", 0))
        srv.listen(32)
        self._srv = srv
        self._target = (target_host, target_port)
        self.port = srv.getsockname()[1]

        def accept_loop() -> None:
            while True:
                try:
                    client, _ = srv.accept()
                except OSError:
                    break
                threading.Thread(target=self._handle, args=(client, target_host, target_port), daemon=True).start()

        threading.Thread(target=accept_loop, daemon=True).start()
        return self.port

    @staticmethod
    def _pipe(src: socket.socket, dst: socket.socket) -> None:
        try:
            while True:
                data = src.recv(16384)
                if not data:
                    break
                dst.sendall(data)
            try:
                dst.shutdown(socket.SHUT_WR)
            except OSError:
                pass
        except OSError:
            pass

    def _handle(self, client: socket.socket, host: str, port: int) -> None:
        try:
            up = socket.create_connection((host, port), timeout=10)
        except OSError:
            client.close()
            return
        t1 = threading.Thread(target=self._pipe, args=(client, up), daemon=True)
        t2 = threading.Thread(target=self._pipe, args=(up, client), daemon=True)
        t1.start()
        t2.start()
        t1.join()
        t2.join()
        for s in (client, up):
            try:
                s.close()
            except OSError:
                pass

    def stop(self) -> None:
        if self._srv:
            try:
                self._srv.close()
            except OSError:
                pass
            self._srv = None
            self.port = 0
            self._target = None


# ---- Tkinter MMBN PET Desktop UI ---------------------------------------------


def run_gui(pet_host: str, pet_port: int, tunnel_port: int) -> int:
    import tkinter as tk
    from tkinter import filedialog, messagebox

    class JackInApp:
        def __init__(self, root: tk.Tk) -> None:
            self.root = root
            self.pet_host = pet_host
            self.pet_port = pet_port
            self.tunnel_port = tunnel_port
            self.here = Path(__file__).resolve().parent

            self.navi = "Alice"
            self.operator = "Operator"
            self.linked = False
            self.mode = "read"  # 'read' or 'ask'
            self.net_on = False
            self.pet_control = True
            self.view = "home"
            self.chip_id = ""
            self.show_log = False
            self.mirror_sent = False
            self.closing = False

            self.sock: Optional[socket.socket] = None
            self.sock_lock = threading.Lock()
            self.events: queue.Queue[tuple[str, Any]] = queue.Queue()
            self.net_stop = threading.Event()
            self.game_proxy = LocalLoopbackProxy()
            self.log_lines: list[str] = []

            self.chips: list[dict[str, Any]] = []
            self.chip_images: dict[str, tk.PhotoImage] = {}
            self.chip_rows: dict[str, tuple[tk.Frame, tk.Label, tk.Label]] = {}
            self.navi_img: Optional[tk.PhotoImage] = None
            self.navi_thumb: Optional[tk.PhotoImage] = None

            self.frame_w = 0
            self.frame_h = 0
            self.frame_rgb = bytearray()
            self.frame_photo: Optional[tk.PhotoImage] = None
            self.frame_dirty = False
            self.mirror_scale = 2
            self.mirror_ox = 0
            self.mirror_oy = 0
            self.mouse_down = False

            self.mic_proc: Optional[subprocess.Popen[Any]] = None
            self.mic_wav: Optional[Path] = None
            self.game_proc: Optional[subprocess.Popen[Any]] = None
            self.game_profile_dir: Optional[str] = None
            self.game_item: str = ""

            self.font_pix = ("Courier", 10, "bold")
            self.font_title = ("Courier", 14, "bold")
            self.font_body = ("Courier", 12)
            self.font_big = ("Courier", 22, "bold")
            self.font_small = ("Courier", 10)

            self._load_default_navi_art()
            self._build_ui()
            self._update_ui()
            self._start_link_thread()
            self.root.after(30, self._poll_events)

        def _load_default_navi_art(self) -> None:
            for cand in (self.here / "alice.png", self.here.parent / "windows" / "alice.png"):
                if cand.is_file():
                    try:
                        img = tk.PhotoImage(file=str(cand))
                        self.navi_img = self._fit_photo(img, 200, 290)
                        self.navi_thumb = self._fit_photo(img, 32, 32)
                        break
                    except Exception:
                        pass

        @staticmethod
        def _fit_photo(img: tk.PhotoImage, max_w: int, max_h: int) -> tk.PhotoImage:
            w, h = img.width(), img.height()
            if w <= 0 or h <= 0:
                return img
            if w > max_w or h > max_h:
                fx = max(1, (w + max_w - 1) // max_w)
                fy = max(1, (h + max_h - 1) // max_h)
                f = max(fx, fy)
                return img.subsample(f, f)
            zx = max_w // w
            zy = max_h // h
            z = min(zx, zy)
            if z >= 2 and w <= 128:
                return img.zoom(z, z)
            return img

        def _draw_grid(self, canvas: tk.Canvas, w: int, h: int) -> None:
            canvas.delete("grid")
            canvas.create_rectangle(0, 0, w, h, fill=C_GRID_BG, outline="", tags="grid")
            for x in range(20, w, 20):
                canvas.create_line(x, 0, x, h, fill=C_GRID_LINE, tags="grid")
            for y in range(20, h, 20):
                canvas.create_line(0, y, w, y, fill=C_GRID_LINE, tags="grid")
            canvas.tag_lower("grid")

        def _build_ui(self) -> None:
            self.root.title("Jack In - Alice.exe")
            self.root.configure(bg=C_NAVY)
            self.root.geometry("1100x650")
            self.root.minsize(1020, 620)
            self.root.protocol("WM_DELETE_WINDOW", self._on_close)
            if self.navi_thumb:
                try:
                    self.root.iconphoto(True, self.navi_thumb)
                except Exception:
                    pass

            # --- Top Bar ---
            top_outer = tk.Frame(self.root, bg=C_EDGE, padx=2, pady=2)
            top_outer.pack(fill="x", padx=8, pady=(8, 6))
            top = tk.Frame(top_outer, bg=C_FRAME, highlightbackground=C_CYAN, highlightthickness=2, padx=10, pady=8)
            top.pack(fill="x")

            tk.Label(top, text="JACK IN!", font=self.font_title, fg=C_YELLOW, bg=C_FRAME).pack(side="left", padx=(2, 12))
            self.status_lbl = tk.Label(top, text="looking for the PET...", font=("Courier", 12, "bold"), fg=C_GREEN, bg=C_FRAME, anchor="w")
            self.status_lbl.pack(side="left", fill="x", expand=True)

            self.btn_out = tk.Button(top, text="JACK OUT", font=self.font_pix, bg=C_OUT, fg="#ffffff",
                                     activebackground="#ff4848", activeforeground="#ffffff", relief="flat", bd=0,
                                     padx=12, pady=6, cursor="hand2", command=self._on_close)
            self.btn_out.pack(side="right", padx=(6, 0))

            self.btn_net = tk.Button(top, text="NET", font=self.font_pix, bg=C_NET, fg="#ffffff",
                                     activebackground="#48b8ff", activeforeground="#ffffff", relief="flat", bd=0,
                                     padx=12, pady=6, cursor="hand2", command=self._toggle_net)
            self.btn_net.pack(side="right", padx=(6, 0))

            self.btn_ask = tk.Button(top, text="ASK", font=self.font_pix, bg=C_IDLE, fg=C_IDLE_INK,
                                     relief="flat", bd=0, padx=12, pady=6, cursor="hand2",
                                     command=lambda: self._set_mode("ask"))
            self.btn_ask.pack(side="right", padx=(6, 0))

            self.btn_read = tk.Button(top, text="READ", font=self.font_pix, bg=C_YELLOW, fg=C_INK,
                                      relief="flat", bd=0, padx=12, pady=6, cursor="hand2",
                                      command=lambda: self._set_mode("read"))
            self.btn_read.pack(side="right", padx=(6, 0))

            # --- Main Body ---
            body = tk.Frame(self.root, bg=C_NAVY)
            body.pack(fill="both", expand=True, padx=8, pady=(0, 8))

            # Left Sidebar (FOLDER)
            left_outer = tk.Frame(body, bg=C_EDGE, padx=2, pady=2)
            left_outer.pack(side="left", fill="y", padx=(0, 8))
            left = tk.Frame(left_outer, bg=C_FRAME, highlightbackground=C_CYAN, highlightthickness=2, width=224, padx=8, pady=8)
            left.pack(fill="both", expand=True)
            left.pack_propagate(False)

            tk.Label(left, text="FOLDER", font=self.font_pix, bg=C_YELLOW, fg=C_INK, padx=10, pady=3).pack(anchor="w", pady=(0, 8))

            self.folder_box = tk.Frame(left, bg=C_PANEL, highlightbackground=C_CYAN, highlightthickness=1, padx=4, pady=4)
            self.folder_box.pack(fill="x")

            # Selected chip info card
            info_row = tk.Frame(left, bg=C_FRAME)
            info_row.pack(fill="x", pady=(12, 6))
            self.info_canvas = tk.Canvas(info_row, width=82, height=100, bg=C_EDGE, highlightthickness=1, highlightbackground=C_CYAN)
            self.info_canvas.pack(side="left", padx=(0, 8))
            self.info_text = tk.Label(info_row, text="waiting for\nthe PET...", font=self.font_small,
                                      fg=C_TEXT, bg=C_FRAME, justify="left", anchor="nw", wraplength=112)
            self.info_text.pack(side="left", fill="both", expand=True)

            tk.Label(left, text="Voice and Remote\nstay in the PET.", font=("Courier", 9),
                     fg=C_HINT, bg=C_FRAME, justify="left").pack(side="bottom", anchor="w", pady=(6, 2))

            # Center Panel
            center_outer = tk.Frame(body, bg=C_EDGE, padx=2, pady=2)
            center_outer.pack(side="left", fill="both", expand=True)
            self.center = tk.Frame(center_outer, bg=C_FRAME, highlightbackground=C_CYAN, highlightthickness=2, padx=10, pady=8)
            self.center.pack(fill="both", expand=True)

            # Center header row
            hdr = tk.Frame(self.center, bg=C_FRAME)
            hdr.pack(fill="x", pady=(0, 6))
            self.tab_lbl = tk.Label(hdr, text="HOME", font=self.font_pix, bg=C_YELLOW, fg=C_INK, padx=10, pady=3)
            self.tab_lbl.pack(side="left")
            self.btn_home = tk.Button(hdr, text="< HOME", font=self.font_pix, bg=C_IDLE, fg="#ffffff",
                                      relief="flat", bd=0, padx=10, pady=3, cursor="hand2", command=self._go_home)
            self.hint_lbl = tk.Label(hdr, text="pick a chip, or talk to me", font=self.font_body, fg=C_HINT, bg=C_FRAME)
            self.hint_lbl.pack(side="right")

            self.banner_lbl = tk.Label(self.center, text="", font=("Courier", 11, "bold"), bg=C_SEL, fg="#3a1f00",
                                       anchor="w", padx=8, pady=3)

            # --- HOME view ---
            self.home_frame = tk.Frame(self.center, bg=C_FRAME)
            self.home_frame.pack(fill="both", expand=True)

            home_top = tk.Frame(self.home_frame, bg=C_FRAME)
            home_top.pack(fill="both", expand=True)

            # Left: Portrait over PET grid
            port_col = tk.Frame(home_top, bg=C_FRAME)
            port_col.pack(side="left", fill="y", padx=(0, 10))
            self.port_canvas = tk.Canvas(port_col, width=224, height=318, bg=C_GRID_BG,
                                         highlightthickness=2, highlightbackground=C_CYAN)
            self.port_canvas.pack()
            self._render_portrait()

            name_bar = tk.Frame(port_col, bg=C_EDGE, padx=6, pady=5)
            name_bar.pack(fill="x")
            self.navi_name_lbl = tk.Label(name_bar, text="ALICE.EXE", font=self.font_pix, fg=C_PINK, bg=C_EDGE)
            self.navi_name_lbl.pack(side="left")
            self.online_dot = tk.Canvas(name_bar, width=10, height=10, bg=C_EDGE, highlightthickness=0)
            self.online_dot.pack(side="left", padx=(8, 3))
            self.online_dot_id = self.online_dot.create_oval(1, 1, 9, 9, fill=C_HINT, outline="")
            self.online_lbl = tk.Label(name_bar, text="NO LINK", font=("Courier", 9, "bold"), fg=C_HINT, bg=C_EDGE)
            self.online_lbl.pack(side="left")

            # Right: Chat + input
            chat_col = tk.Frame(home_top, bg=C_FRAME)
            chat_col.pack(side="left", fill="both", expand=True)

            self.chat_wrap = tk.Frame(chat_col, bg=C_CYAN, padx=2, pady=2)
            self.chat_wrap.pack(fill="both", expand=True)

            self.chat_text = tk.Text(self.chat_wrap, bg=C_PAPER, fg=C_PAPER_INK, font=("Courier", 11),
                                     wrap="word", relief="flat", padx=10, pady=8, state="disabled")
            self.chat_text.tag_configure("navi", foreground="#c02880", font=("Courier", 11, "bold"))
            self.chat_text.tag_configure("you", foreground="#2050c0", font=("Courier", 11, "bold"))
            self.chat_text.tag_configure("cmd", foreground="#304868", background="#dce8f8", font=("Courier", 10, "bold"))
            self.chat_text.tag_configure("ok", foreground="#107840", font=("Courier", 10, "bold"))
            self.chat_text.tag_configure("err", foreground="#c02020", font=("Courier", 10, "bold"))
            self.chat_text.pack(fill="both", expand=True)

            self.log_text = tk.Text(self.chat_wrap, bg="#0b1830", fg="#dfe8ff", font=("Courier", 10),
                                    wrap="word", relief="flat", padx=8, pady=6, state="disabled")

            input_row = tk.Frame(chat_col, bg=C_FRAME)
            input_row.pack(fill="x", pady=(8, 0))
            entry_wrap = tk.Frame(input_row, bg=C_CYAN, padx=1, pady=1)
            entry_wrap.pack(side="left", fill="x", expand=True, padx=(0, 6))
            self.chat_entry = tk.Entry(entry_wrap, bg=C_PAPER, fg=C_PAPER_INK, insertbackground=C_PAPER_INK,
                                       font=("Courier", 12), relief="flat")
            self.chat_entry.pack(fill="x", ipady=5, padx=4)
            self.chat_entry.bind("<Return>", self._on_send_chat)

            self.btn_send = tk.Button(input_row, text="SEND", font=self.font_pix, bg=C_NET, fg="#ffffff",
                                      relief="flat", bd=0, padx=10, pady=6, cursor="hand2", command=self._on_send_chat)
            self.btn_send.pack(side="left", padx=(0, 6))

            self.btn_mic = tk.Button(input_row, text="MIC", font=self.font_pix, bg=C_MIC, fg="#ffffff",
                                     relief="flat", bd=0, padx=10, pady=6, cursor="hand2", command=self._toggle_mic)
            self.btn_mic.pack(side="left")

            # Bottom: PC STATUS + LOG buttons
            stat_hdr = tk.Frame(self.home_frame, bg=C_FRAME)
            stat_hdr.pack(fill="x", pady=(10, 6))
            tk.Label(stat_hdr, text="PC STATUS", font=self.font_pix, bg=C_YELLOW, fg=C_INK, padx=10, pady=3).pack(side="left")

            self.btn_show_log = tk.Button(stat_hdr, text="LOG", font=self.font_pix, bg=C_IDLE, fg=C_IDLE_INK,
                                          relief="flat", bd=0, padx=10, pady=3, cursor="hand2", command=self._toggle_log)
            self.btn_show_log.pack(side="right")
            self.btn_save_log = tk.Button(stat_hdr, text="SAVE LOG", font=self.font_pix, bg=C_IDLE, fg=C_IDLE_INK,
                                          relief="flat", bd=0, padx=10, pady=3, cursor="hand2", command=self._save_log)

            stat_row = tk.Frame(self.home_frame, bg=C_FRAME)
            stat_row.pack(fill="x")
            self.stat_cards: dict[str, tuple[tk.Label, tk.Canvas]] = {}
            for idx, name in enumerate(("CPU", "RAM", "DISK /", "DEFENDER")):
                card = tk.Frame(stat_row, bg=C_PLATE, highlightbackground=C_CYAN, highlightthickness=2, padx=10, pady=6)
                card.grid(row=0, column=idx, sticky="nsew", padx=(0 if idx == 0 else 8, 0))
                stat_row.columnconfigure(idx, weight=1)
                tk.Label(card, text=name, font=("Courier", 10, "bold"), fg="#c8e0ff", bg=C_PLATE, anchor="w").pack(fill="x")
                val_lbl = tk.Label(card, text="--", font=self.font_big, fg=C_IDLE_INK, bg=C_PLATE, anchor="w")
                val_lbl.pack(fill="x", pady=(2, 4))
                bar = tk.Canvas(card, height=8, bg="#102448", highlightthickness=0)
                bar.pack(fill="x")
                self.stat_cards[name] = (val_lbl, bar)

            # --- CHIP view (PET screen mirror + compact chat bar) ---
            self.chip_frame = tk.Frame(self.center, bg=C_FRAME)

            self.game_bar = tk.Frame(self.chip_frame, bg=C_EDGE, padx=8, pady=4)
            self.game_bar_lbl = tk.Label(self.game_bar, text="NOW PLAYING", font=("Courier", 11, "bold"),
                                         fg=C_GREEN, bg=C_EDGE, anchor="w")
            self.game_bar_lbl.pack(side="left", fill="x", expand=True)
            tk.Button(self.game_bar, text="STOP GAME", font=self.font_pix, bg=C_OUT, fg="#ffffff",
                      relief="flat", bd=0, padx=10, pady=3, cursor="hand2",
                      command=self._stop_game).pack(side="right")

            self.mirror_canvas = tk.Canvas(self.chip_frame, bg=C_GRID_BG, highlightthickness=2, highlightbackground=C_EDGE)
            self.mirror_canvas.pack(fill="both", expand=True)
            self.mirror_canvas.bind("<Configure>", lambda e: self._redraw_mirror())
            self.mirror_canvas.bind("<ButtonPress-1>", self._on_mirror_down)
            self.mirror_canvas.bind("<ButtonRelease-1>", self._on_mirror_up)
            self.mirror_canvas.bind("<ButtonPress-3>", self._on_mirror_rclick)
            self.mirror_canvas.bind("<ButtonPress-2>", self._on_mirror_rclick)
            self.mirror_canvas.bind("<KeyPress>", self._on_mirror_key)
            self.mirror_canvas.bind("<MouseWheel>", self._on_mirror_wheel)
            self.mirror_canvas.bind("<Button-4>", lambda e: self._send_pet_key("Up"))
            self.mirror_canvas.bind("<Button-5>", lambda e: self._send_pet_key("Down"))

            chip_bar = tk.Frame(self.chip_frame, bg=C_FRAME)
            chip_bar.pack(fill="x", pady=(8, 0))
            self.chip_navi_lbl = tk.Label(chip_bar, text="ALICE:", font=("Courier", 11, "bold"),
                                          fg="#c02880", bg=C_PAPER, padx=6, pady=4)
            self.chip_navi_lbl.pack(side="left")
            self.chip_reply_lbl = tk.Label(chip_bar, text="", font=("Courier", 11), fg=C_PAPER_INK,
                                           bg=C_PAPER, anchor="w", padx=6, pady=4)
            self.chip_reply_lbl.pack(side="left", fill="x", expand=True, padx=(0, 8))
            chip_entry_wrap = tk.Frame(chip_bar, bg=C_CYAN, padx=1, pady=1)
            chip_entry_wrap.pack(side="left", padx=(0, 6))
            self.chip_entry = tk.Entry(chip_entry_wrap, bg=C_PAPER, fg=C_PAPER_INK, font=("Courier", 11),
                                       relief="flat", width=24)
            self.chip_entry.pack(ipady=4, padx=4)
            self.chip_entry.bind("<Return>", self._on_send_chip_chat)
            tk.Button(chip_bar, text="SEND", font=self.font_pix, bg=C_NET, fg="#ffffff",
                      relief="flat", bd=0, padx=8, pady=5, cursor="hand2", command=self._on_send_chip_chat).pack(side="left")

            self._build_chips([])

        def _render_portrait(self) -> None:
            self.port_canvas.delete("all")
            self._draw_grid(self.port_canvas, 224, 318)
            if self.navi_img:
                self.port_canvas.create_image(112, 159, image=self.navi_img, anchor="center")
            else:
                self.port_canvas.create_text(112, 159, text=f"{self.navi.upper()}.EXE", fill=C_CYAN, font=self.font_title)

        def _build_chips(self, chip_list: list[dict[str, Any]]) -> None:
            for child in self.folder_box.winfo_children():
                child.destroy()
            self.chip_rows.clear()
            self.chip_images.clear()
            self.chips = []

            rows = [{"id": "home", "name": "HOME", "code": "H", "desc": f"{self.navi}, chat and PC status", "art": ""}]
            for c in chip_list:
                cid = str(c.get("id") or "")
                if cid and cid != "home":
                    rows.append(c)
                    self.chips.append(c)

            for r in rows:
                cid = str(r["id"])
                row = tk.Frame(self.folder_box, bg=C_PANEL, padx=6, pady=6, cursor="hand2")
                row.pack(fill="x", pady=2)
                icon_lbl = tk.Label(row, bg=C_EDGE, width=32, height=32)
                if cid == "home" and self.navi_thumb:
                    icon_lbl.configure(image=self.navi_thumb)
                elif r.get("art"):
                    try:
                        raw = tk.PhotoImage(data=str(r["art"]))
                        thumb = self._fit_photo(raw, 32, 32)
                        self.chip_images[cid] = thumb
                        icon_lbl.configure(image=thumb)
                    except Exception:
                        icon_lbl.configure(text=" ", width=4, height=1)
                else:
                    icon_lbl.configure(text=" ", width=4, height=1)
                icon_lbl.pack(side="left", padx=(0, 8))

                name_lbl = tk.Label(row, text=str(r.get("name", cid)).upper(), font=("Courier", 12, "bold"),
                                    fg=C_PAPER, bg=C_PANEL, anchor="w")
                name_lbl.pack(side="left", fill="x", expand=True)

                code_fg = "#2050c0" if cid == "home" else "#c01818"
                code_lbl = tk.Label(row, text=str(r.get("code", "?")), font=("Courier", 10, "bold"),
                                    fg=code_fg, bg=C_PAPER, width=2)
                code_lbl.pack(side="right")

                for w in (row, icon_lbl, name_lbl, code_lbl):
                    w.bind("<Button-1>", lambda e, c_id=cid: self._select_chip(c_id))
                self.chip_rows[cid] = (row, name_lbl, code_lbl)
            self._update_folder()

        def _update_folder(self) -> None:
            cur = self.chip_id if (self.view == "chip" and self.chip_id) else "home"
            for cid, (row, name_lbl, _) in self.chip_rows.items():
                on = cid == cur
                bg = C_SEL if on else C_PANEL
                fg = C_SEL_INK if on else C_PAPER
                row.configure(bg=bg)
                name_lbl.configure(bg=bg, fg=fg)

            self.info_canvas.delete("all")
            self._draw_grid(self.info_canvas, 82, 100)
            sel = next((c for c in self.chips if str(c.get("id")) == cur), None)
            if sel:
                img = self.chip_images.get(cur)
                if img:
                    self.info_canvas.create_image(41, 50, image=img, anchor="center")
                self.info_text.configure(text=f"{str(sel.get('name', cur)).upper()}\nCODE {sel.get('code', '?')}\n{sel.get('desc', '')}")
            else:
                if self.navi_thumb:
                    self.info_canvas.create_image(41, 50, image=self.navi_thumb, anchor="center")
                self.info_text.configure(text=f"HOME\nCODE H\n{self.navi} and\nPC status" if self.linked else "waiting for\nthe PET...")

        def _set_stat(self, key: str, text: str, level: int, pct: int) -> None:
            if key not in self.stat_cards:
                return
            lbl, bar = self.stat_cards[key]
            col = {0: C_GREEN, 1: C_YELLOW, 2: C_RED}.get(level, C_IDLE_INK)
            lbl.configure(text=text, fg=col)
            bar.delete("all")
            bw = max(bar.winfo_width(), 160)
            if pct >= 0:
                fw = int(bw * max(0, min(100, pct)) / 100.0)
                if fw > 0:
                    bar.create_rectangle(0, 0, fw, 8, fill=col, outline="")
                for s in range(1, 10):
                    sx = int(bw * s / 10)
                    bar.create_line(sx, 0, sx, 8, fill=C_PLATE, width=2)

        def _add_log(self, text: str) -> None:
            stamp = time.strftime("%H:%M:%S")
            line = f"{stamp}  {text}"
            self.log_lines.append(line)
            self.log_text.configure(state="normal")
            self.log_text.insert("end", line + "\n")
            self.log_text.see("end")
            self.log_text.configure(state="disabled")

        def _add_chat(self, who: str, text: str) -> None:
            self._add_log(f"{self.navi if who == 'navi' else who}: {text}")
            self.chat_text.configure(state="normal")
            if who == "navi":
                self.chat_text.insert("end", f"{self.navi.upper()}: ", "navi")
                self.chat_text.insert("end", f"{text}\n\n")
                self.chip_reply_lbl.configure(text=" ".join(text.split())[:110])
            else:
                name = self.operator if who == "you" else who
                self.chat_text.insert("end", f"{name}: ", "you")
                self.chat_text.insert("end", f"{text}\n\n")
            self.chat_text.see("end")
            self.chat_text.configure(state="disabled")

        def _add_chat_cmd(self, cmd: str, ok: Optional[bool], out: str = "") -> None:
            self.chat_text.configure(state="normal")
            self.chat_text.insert("end", f"  > {cmd}\n", "cmd")
            if ok is not None:
                tag = "ok" if ok else "err"
                prefix = "    ok: " if ok else "    failed: "
                short = " ".join(out.splitlines()[:3])[:240] or "(no output)"
                self.chat_text.insert("end", prefix, tag)
                self.chat_text.insert("end", f"{short}\n\n")
            self.chat_text.see("end")
            self.chat_text.configure(state="disabled")

        def _send_pet(self, obj: dict[str, Any]) -> None:
            raw = (json.dumps(obj, separators=(",", ":")) + "\n").encode("utf-8")
            with self.sock_lock:
                sock = self.sock
            if sock is None:
                return
            try:
                sock.sendall(raw)
            except OSError:
                self.events.put(("dropped", "the PET stopped answering"))

        def _send_state(self) -> None:
            self._send_pet({
                "t": "state",
                "full": self.mode == "ask",
                "admin": False,
                "net": self.net_on,
                "input": self.mode == "ask",
                "mode": self.mode,
            })

        def _input_allowed(self) -> bool:
            return self.linked and self.mode == "ask" and self.pet_control

        def _set_mode(self, mode: str) -> None:
            if mode == self.mode:
                return
            self.mode = mode
            self.banner_lbl.pack_forget()
            self._add_log("Ask mode: commands prompt Yes/No and keys reach PET chips" if mode == "ask"
                          else "Read mode: PET can scan only; commands and keys are off")
            if self.linked:
                self._send_state()
            self._update_ui()

        def _toggle_net(self) -> None:
            self.net_on = not self.net_on
            self.banner_lbl.pack_forget()
            if not self.net_on:
                self.net_stop.set()
                self.net_stop = threading.Event()
                self._add_log("stopped sharing this computer's Internet")
            else:
                self._add_log("sharing this computer's Internet with the PET")
            if self.linked:
                self._send_state()
            self._update_ui()

        def _toggle_log(self) -> None:
            self.show_log = not self.show_log
            if self.show_log:
                self.chat_text.pack_forget()
                self.log_text.pack(fill="both", expand=True)
                self.btn_save_log.pack(side="right", padx=(0, 6))
                self.btn_show_log.configure(text="CHAT")
            else:
                self.log_text.pack_forget()
                self.chat_text.pack(fill="both", expand=True)
                self.btn_save_log.pack_forget()
                self.btn_show_log.configure(text="LOG")

        def _save_log(self) -> None:
            path = filedialog.asksaveasfilename(defaultextension=".txt", initialfile="jackin-log.txt",
                                                filetypes=[("Text files", "*.txt")])
            if path:
                try:
                    Path(path).write_text("\n".join(self.log_lines) + "\n", encoding="utf-8")
                    self._add_log(f"saved log to {path}")
                except OSError as exc:
                    messagebox.showerror("Save Log", str(exc))

        def _stop_game(self) -> None:
            proc, prof = self.game_proc, self.game_profile_dir
            self.game_proc = None
            self.game_profile_dir = None
            self.game_item = ""
            try:
                self.game_bar.pack_forget()
            except Exception:
                pass
            if proc is not None:
                try:
                    if proc.poll() is None:
                        proc.terminate()
                        proc.wait(timeout=2)
                except Exception:
                    try:
                        proc.kill()
                    except Exception:
                        pass
            if prof:
                shutil.rmtree(prof, ignore_errors=True)

        def _select_chip(self, cid: str) -> None:
            if cid == "home":
                self._go_home()
                return
            if not self.linked:
                return
            if cid != self.chip_id or self.view != "chip":
                if cid != self.chip_id:
                    self._stop_game()
                self._restart_mirror()
                self.chip_id = cid
                self._send_pet({"t": "open", "chip": cid})
                self._add_log(f"opened {cid} on the PET")
            self.view = "chip"
            self.home_frame.pack_forget()
            self.chip_frame.pack(fill="both", expand=True)
            self._sync_mirror()
            self._update_folder()
            self._update_ui()
            self.mirror_canvas.focus_set()

        def _go_home(self) -> None:
            self._stop_game()
            if self.chip_id and self.linked:
                self._send_pet({"t": "home"})
            self.chip_id = ""
            self._restart_mirror()
            self.view = "home"
            self.chip_frame.pack_forget()
            self.home_frame.pack(fill="both", expand=True)
            self._update_folder()
            self._update_ui()
            self.chat_entry.focus_set()

        def _restart_mirror(self) -> None:
            if self.mirror_sent:
                self._send_pet({"t": "mirror", "on": False})
            self.mirror_sent = False
            self.frame_photo = None
            self.frame_w = self.frame_h = 0
            self.frame_dirty = False
            self._redraw_mirror()

        def _sync_mirror(self) -> None:
            want = self.linked and self.view == "chip"
            if want != self.mirror_sent:
                self.mirror_sent = want
                self._send_pet({"t": "mirror", "on": want})

        def _update_ui(self) -> None:
            if self.linked:
                net_tag = "  |  NET ON" if self.net_on else ""
                self.status_lbl.configure(text=f"OPERATOR: {self.operator}  |  LINK: {host_name()}{net_tag}", fg=C_GREEN)
                self.online_lbl.configure(text="ONLINE", fg=C_GREEN)
                self.online_dot.itemconfig(self.online_dot_id, fill=C_GREEN)
            else:
                self.status_lbl.configure(text=f"looking for the PET at {self.pet_host}:{self.pet_port}...", fg=C_HINT)
                self.online_lbl.configure(text="NO LINK", fg=C_HINT)
                self.online_dot.itemconfig(self.online_dot_id, fill=C_HINT)

            self.btn_read.configure(bg=C_YELLOW if self.mode == "read" else C_IDLE,
                                    fg=C_INK if self.mode == "read" else C_IDLE_INK)
            self.btn_ask.configure(bg=C_YELLOW if self.mode == "ask" else C_IDLE,
                                   fg=C_INK if self.mode == "ask" else C_IDLE_INK)
            self.btn_net.configure(text="STOP" if self.net_on else "NET",
                                   bg=C_YELLOW if self.net_on else C_NET,
                                   fg=C_INK if self.net_on else "#ffffff")

            if self.view == "chip" and self.chip_id:
                cname = next((str(c.get("name", self.chip_id)) for c in self.chips if str(c.get("id")) == self.chip_id), self.chip_id)
                self.tab_lbl.configure(text=f"{cname.upper()}.CHP")
                self.btn_home.pack(side="left", padx=(8, 0))
                self.hint_lbl.configure(text="ASK MODE: keys & clicks drive PET" if self._input_allowed() else "READ MODE: click ASK to drive")
            else:
                self.tab_lbl.configure(text="HOME")
                self.btn_home.pack_forget()
                self.hint_lbl.configure(text="pick a chip, or talk to me")

            self._redraw_mirror()

        def _redraw_mirror(self) -> None:
            c = self.mirror_canvas
            cw = max(c.winfo_width(), 640)
            ch = max(c.winfo_height(), 360)
            c.delete("all")
            self._draw_grid(c, cw, ch)
            if self.frame_photo and self.frame_w > 0 and self.frame_h > 0:
                dw = self.frame_photo.width()
                dh = self.frame_photo.height()
                ox = (cw - dw) // 2
                oy = (ch - dh) // 2
                self.mirror_ox = ox
                self.mirror_oy = oy
                self.mirror_scale = max(1, dw // self.frame_w)
                c.create_rectangle(ox - 6, oy - 6, ox + dw + 6, oy + dh + 6, fill=C_EDGE, outline=C_CYAN, width=2)
                c.create_image(ox, oy, image=self.frame_photo, anchor="nw")
                hint = ("Click / Arrows / Enter  |  Right-click = Esc  |  Wheel = scroll"
                        if self._input_allowed() else "READ MODE  |  Click ASK above to drive this chip")
                if oy + dh + 22 < ch:
                    c.create_text(cw // 2, oy + dh + 20, text=hint, fill=C_HINT, font=self.font_small)
            else:
                msg = "waiting for the PET screen..." if self.linked else "NO SIGNAL"
                c.create_text(cw // 2, ch // 2, text=msg, fill=C_GREEN, font=("Courier", 18, "bold"))

        def _map_mirror_pt(self, x: int, y: int) -> Optional[tuple[int, int]]:
            if self.frame_w <= 0 or self.frame_h <= 0:
                return None
            fx = (x - self.mirror_ox) // self.mirror_scale
            fy = (y - self.mirror_oy) // self.mirror_scale
            if 0 <= fx < self.frame_w and 0 <= fy < self.frame_h:
                return (int(fx), int(fy))
            return None

        def _send_pet_key(self, name: str) -> None:
            if self._input_allowed():
                self._send_pet({"t": "key", "k": name})

        def _on_mirror_down(self, event: Any) -> None:
            self.mirror_canvas.focus_set()
            if not self._input_allowed():
                return
            pt = self._map_mirror_pt(event.x, event.y)
            if pt:
                self.mouse_down = True
                self._send_pet({"t": "pointer", "x": pt[0], "y": pt[1], "b": "down"})

        def _on_mirror_up(self, event: Any) -> None:
            if not self.mouse_down:
                return
            self.mouse_down = False
            if not self._input_allowed():
                return
            pt = self._map_mirror_pt(event.x, event.y)
            if pt:
                self._send_pet({"t": "pointer", "x": pt[0], "y": pt[1], "b": "up"})
            else:
                self._send_pet({"t": "pointer", "x": -1, "y": -1, "b": "up"})

        def _on_mirror_rclick(self, _event: Any) -> None:
            self._send_pet_key("Escape")

        def _on_mirror_wheel(self, event: Any) -> None:
            if event.delta > 0:
                self._send_pet_key("Up")
            elif event.delta < 0:
                self._send_pet_key("Down")

        def _on_mirror_key(self, event: Any) -> str:
            if not self._input_allowed():
                return "break"
            keymap = {
                "Left": "Left", "Right": "Right", "Up": "Up", "Down": "Down",
                "Return": "Enter", "Escape": "Escape", "BackSpace": "Backspace", "Tab": "Tab",
            }
            if event.keysym in keymap:
                self._send_pet({"t": "key", "k": keymap[event.keysym]})
                return "break"
            if event.char and ord(event.char) >= 32:
                self._send_pet({"t": "char", "c": event.char})
                return "break"
            return "break"

        def _on_send_chat(self, _event: Any = None) -> None:
            text = self.chat_entry.get().strip()
            if not text or not self.linked:
                return
            self.chat_entry.delete(0, "end")
            self._add_chat("you", text)
            self._send_pet({"t": "chat", "text": text})

        def _on_send_chip_chat(self, _event: Any = None) -> None:
            text = self.chip_entry.get().strip()
            if not text or not self.linked:
                return
            self.chip_entry.delete(0, "end")
            self._add_chat("you", text)
            self._send_pet({"t": "chat", "text": text})

        def _toggle_mic(self) -> None:
            if not self.linked:
                return
            if self.mic_proc is not None:
                proc, wav = self.mic_proc, self.mic_wav
                self.mic_proc = None
                self.mic_wav = None
                self.btn_mic.configure(text="MIC", bg=C_MIC)
                try:
                    proc.terminate()
                    proc.wait(timeout=2)
                except Exception:
                    try:
                        proc.kill()
                    except Exception:
                        pass
                if wav and wav.is_file() and wav.stat().st_size > 44:
                    try:
                        b64 = base64.b64encode(wav.read_bytes()).decode("ascii")
                        self._send_pet({"t": "voice", "wav": b64})
                        self._add_log(f"sent voice clip to {self.navi}")
                    except OSError:
                        pass
                if wav:
                    wav.unlink(missing_ok=True)
                return

            rec_cmd: Optional[list[str]] = None
            tmp = Path(tempfile.mkstemp(prefix="jackin-mic-", suffix=".wav")[1])
            if os_id() == "linux" and shutil.which("arecord"):
                rec_cmd = ["arecord", "-q", "-f", "S16_LE", "-r", "16000", "-c", "1", "-d", "15", str(tmp)]
            elif shutil.which("rec"):
                rec_cmd = ["rec", "-q", "-r", "16000", "-c", "1", "-b", "16", "-e", "signed-integer", str(tmp), "trim", "0", "15"]
            if not rec_cmd:
                tmp.unlink(missing_ok=True)
                messagebox.showinfo("Voice", "Voice recording needs `arecord` (Linux) or `sox` (`brew install sox` on macOS).")
                return
            try:
                self.mic_proc = subprocess.Popen(rec_cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
                self.mic_wav = tmp
                self.btn_mic.configure(text="STOP", bg=C_OUT)
            except OSError as exc:
                tmp.unlink(missing_ok=True)
                self._add_log(f"mic failed: {exc}")

        def _start_scan_async(self) -> None:
            def worker() -> None:
                cpu = scan_cpu()
                ram = scan_ram()
                disk_free = scan_disk_free()
                startup = scan_startup()
                top = scan_top()
                scan = {
                    "t": "scan",
                    "cpu": cpu,
                    "ram": ram,
                    "disk": "/",
                    "disk_free": disk_free,
                    "startup": startup,
                    "defender": "?",
                    "top": top,
                }
                self.events.put(("scan_done", scan))
            threading.Thread(target=worker, daemon=True).start()

        def _start_link_thread(self) -> None:
            def loop() -> None:
                while not self.closing:
                    try:
                        s = socket.create_connection((self.pet_host, self.pet_port), timeout=4)
                        s.settimeout(None)
                    except OSError:
                        time.sleep(1.5)
                        continue
                    with self.sock_lock:
                        self.sock = s
                    self.events.put(("connected", None))
                    buf = b""
                    try:
                        while not self.closing:
                            chunk = s.recv(16384)
                            if not chunk:
                                break
                            buf += chunk
                            while b"\n" in buf:
                                line, buf = buf.split(b"\n", 1)
                                text = line.decode("utf-8", errors="replace").strip()
                                if text:
                                    try:
                                        self.events.put(("msg", json.loads(text)))
                                    except json.JSONDecodeError:
                                        pass
                            if len(buf) > 4 * 1024 * 1024:
                                break
                    except OSError:
                        pass
                    with self.sock_lock:
                        if self.sock is s:
                            self.sock = None
                    try:
                        s.close()
                    except OSError:
                        pass
                    if not self.closing:
                        self.events.put(("dropped", "the PET link dropped"))
                        time.sleep(1.5)
            threading.Thread(target=loop, daemon=True).start()

        def _handle_msg(self, msg: dict[str, Any]) -> None:
            t = str(msg.get("t") or "")
            if t == "pet":
                op = str(msg.get("operator") or "").strip()
                if op:
                    self.operator = op
                if "control" in msg:
                    self.pet_control = bool(msg["control"])
                self._update_ui()
            elif t == "navi":
                name = "".join(c for c in str(msg.get("name") or "") if 32 <= ord(c) < 127).strip()[:12]
                if name:
                    self.navi = name
                art = str(msg.get("art") or "")
                if art:
                    try:
                        raw = tk.PhotoImage(data=art)
                        self.navi_img = self._fit_photo(raw, 200, 290)
                        self.navi_thumb = self._fit_photo(raw, 32, 32)
                        self.root.iconphoto(True, self.navi_thumb)
                    except Exception:
                        pass
                up = self.navi.upper()
                self.root.title(f"Jack In - {self.navi}.exe")
                self.navi_name_lbl.configure(text=f"{up}.EXE")
                self.chip_navi_lbl.configure(text=f"{up}:")
                self._render_portrait()
                self._update_folder()
            elif t == "chips":
                if isinstance(msg.get("list"), list):
                    self._build_chips(msg["list"])
            elif t == "trust":
                tok = str(msg.get("token") or "")
                if save_trust_token(tok):
                    self._add_log("the PET trusts this computer now")
                else:
                    self._add_log("the PET no longer trusts this computer")
            elif t == "alice":
                heard = str(msg.get("heard") or "")
                text = str(msg.get("text") or "")
                if heard:
                    self._add_chat("you", f"(voice) {heard}")
                if text:
                    self._add_chat("navi", text)
            elif t == "scan":
                self._start_scan_async()
            elif t == "frame":
                w = int(msg.get("w") or 0)
                h = int(msg.get("h") or 0)
                y = int(msg.get("y") or 0)
                n = int(msg.get("n") or 0)
                rle_s = str(msg.get("rle") or "")
                if w > 0 and h > 0 and n > 0 and rle_s:
                    if w != self.frame_w or h != self.frame_h:
                        self.frame_w, self.frame_h = w, h
                        self.frame_rgb = bytearray(w * h * 3)
                    try:
                        raw = base64.b64decode(rle_s)
                        decode_rle_rgb565(raw, self.frame_rgb, max(0, y) * w, n * w)
                        self.frame_dirty = True
                    except Exception:
                        pass
            elif t == "run":
                rid = msg.get("id")
                cmd = str(msg.get("cmd") or "")
                if self.mode != "ask":
                    self._send_pet({"t": "result", "id": rid, "ok": False, "reason": "read-only", "out": ""})
                    self._add_log(f"declined (Read mode): {cmd}")
                    return
                ok_run = messagebox.askyesno("PET Command (Ask Mode)",
                                             f"{self.navi} on the PET wants to run:\n\n{cmd}\n\nAllow this command?")
                if not ok_run:
                    self._send_pet({"t": "result", "id": rid, "ok": False, "reason": "declined", "out": ""})
                    self._add_log(f"declined: {cmd}")
                    return
                def exec_worker() -> None:
                    try:
                        r = subprocess.run(["/bin/sh", "-c", cmd], capture_output=True, text=True, timeout=30)
                        out = ((r.stdout or "") + (r.stderr or ""))[:16384]
                        self.events.put(("cmd_done", (rid, cmd, r.returncode == 0, out)))
                    except Exception as exc:
                        self.events.put(("cmd_done", (rid, cmd, False, str(exc))))
                threading.Thread(target=exec_worker, daemon=True).start()
            elif t == "ask":
                what = str(msg.get("what") or "")
                names = {"full": "Ask mode", "net": "NET (Share PC Internet)", "admin": "admin (Windows only)"}
                self.banner_lbl.configure(text=f"  The PET asks for {names.get(what, what)}. Click the button above to allow it.")
                self.banner_lbl.pack(fill="x", pady=(0, 6), before=self.home_frame if self.view == "home" else self.chip_frame)
            elif t == "drop":
                what = str(msg.get("what") or "")
                if what == "net":
                    self.net_on = False
                    self.net_stop.set()
                    self.net_stop = threading.Event()
                    self._update_ui()
                elif what == "full":
                    self.mode = "read"
                    self._update_ui()
            elif t == "agent_more":
                self._send_pet({"t": "agent_more", "yes": self.mode == "ask"})
            elif t == "net_open":
                tid = msg.get("id")
                host = str(msg.get("host") or "")
                port = int(msg.get("port") or 0)
                if not self.net_on:
                    self._send_pet({"t": "net_fail", "id": tid})
                    return
                threading.Thread(
                    target=run_reverse_tunnel,
                    args=(tid, host, port, self.pet_host, self.tunnel_port,
                          lambda failed_id: self._send_pet({"t": "net_fail", "id": failed_id}), self.net_stop),
                    daemon=True,
                ).start()
            elif t == "play":
                kind = str(msg.get("kind") or "")
                url = str(msg.get("url") or "")
                title = str(msg.get("title") or "")
                item = str(msg.get("item") or "")
                if not valid_pet_url(url, self.pet_host):
                    self._add_log(f"refused non-PET play URL: {url}")
                    return
                open_target = url
                if kind == "game":
                    parsed = urllib.parse.urlsplit(url)
                    if parsed.hostname and parsed.hostname != "127.0.0.1":
                        lp = self.game_proxy.start(parsed.hostname, parsed.port or 80)
                        path_q = parsed.path + (f"?{parsed.query}" if parsed.query else "")
                        open_target = f"http://127.0.0.1:{lp}{path_q}"
                    app_browser = find_app_browser()
                    if app_browser:
                        self._stop_game()
                        prof = tempfile.mkdtemp(prefix="jackin-retro-")
                        try:
                            self.game_proc = subprocess.Popen(
                                [
                                    app_browser,
                                    f"--app={open_target}",
                                    f"--user-data-dir={prof}",
                                    "--no-first-run",
                                    "--no-default-browser-check",
                                    "--window-size=960,640",
                                ],
                                stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL,
                            )
                            self.game_profile_dir = prof
                            self.game_item = item
                            self.game_bar_lbl.configure(text=f"NOW PLAYING: {title}")
                            self.game_bar.pack(fill="x", pady=(0, 6), before=self.mirror_canvas)
                            self._add_log(f"playing {title} in game window ({open_target})")
                            return
                        except OSError:
                            shutil.rmtree(prof, ignore_errors=True)
                    self._add_log(f"opening {title} in browser ({open_target})")
                else:
                    self._add_log(f"opening {title} in default player")
                    self._send_pet({"t": "progress", "item": item, "pos": 0, "paused": False, "state": "handoff"})
                opener = default_opener()
                if shutil.which(opener):
                    subprocess.Popen([opener, open_target], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            elif t == "stop_play":
                stop_item = str(msg.get("item") or "")
                if self.game_proc is not None and (not stop_item or stop_item == self.game_item):
                    self._stop_game()
            elif t == "jackout":
                why = str(msg.get("why") or "jack out")
                self._add_log(f"PET says jack out: {why}")
                self._on_close()

        def _poll_events(self) -> None:
            if self.closing:
                return
            if self.game_proc is not None and self.game_proc.poll() is not None:
                self._stop_game()
            for _ in range(64):
                try:
                    kind, payload = self.events.get_nowait()
                except queue.Empty:
                    break
                if kind == "connected":
                    self.linked = True
                    self.mode = "read"
                    self.net_on = False
                    self._send_pet({
                        "t": "hello",
                        "host": host_name(),
                        "os": os_id(),
                        "user": os.environ.get("USER", "user"),
                        "admin": False,
                        "full": False,
                        "input": False,
                        "mode": "read",
                        "app": APP_NAME,
                        "time": int(time.time()),
                        "trust": load_trust_token(),
                    })
                    self._add_log(f"connected to PET at {self.pet_host}:{self.pet_port}")
                    self._update_ui()
                    self._update_folder()
                    self._start_scan_async()
                elif kind == "dropped":
                    self.linked = False
                    self.mirror_sent = False
                    self.chip_id = ""
                    self._stop_game()
                    self._add_log(str(payload))
                    if self.view != "home":
                        self.view = "home"
                        self.chip_frame.pack_forget()
                        self.home_frame.pack(fill="both", expand=True)
                    self._update_ui()
                    self._update_folder()
                elif kind == "msg":
                    self._handle_msg(payload)
                elif kind == "scan_done":
                    scan = payload
                    self._send_pet(scan)
                    cpu, ram, free = scan.get("cpu"), scan.get("ram"), scan.get("disk_free")
                    if cpu is not None:
                        self._set_stat("CPU", f"{cpu}%", 2 if cpu >= 90 else (1 if cpu >= 60 else 0), cpu)
                    if ram is not None:
                        self._set_stat("RAM", f"{ram}%", 2 if ram >= 90 else (1 if ram >= 60 else 0), ram)
                    if free is not None:
                        self._set_stat("DISK /", f"{free}% free", 2 if free < 10 else (1 if free < 20 else 0), 100 - free)
                    self._set_stat("DEFENDER", "N/A", 1, 50)
                    self._add_log(f"scan: CPU {cpu}% · RAM {ram}% · / {free}% free")
                elif kind == "cmd_done":
                    rid, cmd, ok, out = payload
                    self._send_pet({"t": "result", "id": rid, "ok": ok, "out": out})
                    self._send_pet({"t": "log", "text": cmd, "ok": ok})
                    self._add_chat_cmd(cmd, ok, out)

            if self.frame_dirty and self.frame_w > 0 and self.frame_h > 0:
                self.frame_dirty = False
                try:
                    ppm = rgb_to_ppm(self.frame_w, self.frame_h, self.frame_rgb)
                    base = tk.PhotoImage(data=ppm, format="PPM")
                    cw = max(self.mirror_canvas.winfo_width(), 640)
                    ch = max(self.mirror_canvas.winfo_height(), 360)
                    sc = max(1, min((cw - 24) // self.frame_w, (ch - 44) // self.frame_h))
                    self.frame_photo = base.zoom(sc, sc) if sc > 1 else base
                    self._redraw_mirror()
                except Exception:
                    pass

            self.root.after(30, self._poll_events)

        def _on_close(self) -> None:
            if self.closing:
                return
            self.closing = True
            self.net_stop.set()
            self._stop_game()
            self.game_proxy.stop()
            if self.mic_proc:
                try:
                    self.mic_proc.terminate()
                except Exception:
                    pass
            if self.mic_wav:
                self.mic_wav.unlink(missing_ok=True)
            if self.linked:
                self._send_pet({"t": "bye", "why": "closed"})
            with self.sock_lock:
                if self.sock:
                    try:
                        self.sock.close()
                    except OSError:
                        pass
                    self.sock = None
            self.root.destroy()

    root = tk.Tk()
    JackInApp(root)
    root.mainloop()
    return 0


def _self_test() -> int:
    # Verify RGB565 RLE decoder + PPM encoder.
    buf = bytearray(4 * 2 * 3)
    # 2 white pixels (0xFFFF), 2 pure red pixels (0xF800)
    rle = bytes([1, 0xFF, 0xFF, 1, 0x00, 0xF8])
    assert decode_rle_rgb565(rle, buf, 0, 8) == 4
    assert tuple(buf[0:6]) == (255, 255, 255, 255, 255, 255)
    assert tuple(buf[6:12]) == (255, 0, 0, 255, 0, 0)
    ppm = rgb_to_ppm(4, 2, buf)
    assert ppm.startswith(b"P6\n4 2\n255\n") and len(ppm) == len(b"P6\n4 2\n255\n") + 24

    # Verify URL and SSRF/loopback guards.
    assert valid_pet_url("http://10.55.0.1:7344/stream.mp4", "10.55.0.1")
    assert not valid_pet_url("file:///etc/passwd", "10.55.0.1")
    assert not valid_pet_url("http://evil.example/x.mp4", "10.55.0.1")
    assert not valid_pet_url("-a Calculator", "10.55.0.1")
    assert is_blocked_ip("127.0.0.1", "10.55.0.1", allow_loopback=False)
    assert is_blocked_ip("169.254.1.1", "10.55.0.1", allow_loopback=False)
    assert is_blocked_ip("10.55.0.1", "10.55.0.1", allow_loopback=False)
    assert not is_blocked_ip("93.184.216.34", "10.55.0.1", allow_loopback=False)

    # Verify LocalLoopbackProxy forwards bytes cleanly.
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.bind(("127.0.0.1", 0))
    srv.listen(2)
    srv_port = srv.getsockname()[1]
    def serve_once() -> None:
        c, _ = srv.accept()
        c.sendall(b"ROMM-OK")
        c.close()
        srv.close()
    t = threading.Thread(target=serve_once, daemon=True)
    t.start()
    proxy = LocalLoopbackProxy()
    lp = proxy.start("127.0.0.1", srv_port)
    with socket.create_connection(("127.0.0.1", lp), timeout=5) as cli:
        got = cli.recv(64)
    proxy.stop()
    t.join(timeout=2)
    assert got == b"ROMM-OK"
    print("jackin-gui.py self-test PASS")
    return 0


if __name__ == "__main__":
    if "--self-test" in sys.argv:
        sys.exit(_self_test())
    sys.exit(run_gui(DEFAULT_PET_HOST, DEFAULT_PET_PORT, DEFAULT_TUNNEL_PORT))
