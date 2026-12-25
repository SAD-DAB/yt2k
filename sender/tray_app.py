# SPDX-License-Identifier: GPL-3.0-or-later
"""Portable Windows system-tray wrapper for yt2k PC audio sender.

- Zero console window, zero Chrome occlusion/minimize throttling.
- Portable config: yt2k-sender.json next to the EXE first, falling back to
  %APPDATA%/yt2k/config.json if the EXE directory is read-only.
- Single-instance Windows named mutex.
- pystray runs on a background thread; tkinter Settings runs safely on main thread.
"""

from __future__ import annotations

import ctypes
import json
import os
import queue
import sys
import threading
import tkinter as tk
from pathlib import Path
from tkinter import messagebox, ttk
import webbrowser

from PIL import Image, ImageDraw
import pystray

if getattr(sys, "frozen", False):
    APP_DIR = Path(sys.executable).resolve().parent
else:
    APP_DIR = Path(__file__).resolve().parent
    if str(APP_DIR) not in sys.path:
        sys.path.insert(0, str(APP_DIR))

from sender import run_sender  # noqa: E402

DEFAULT_CFG = {
    "ps5_host": "",
    "stream_port": 9246,
    "web_port": 9248,
    "auth_token": "",
    "wasapi_device_index": None,
    "chunk_frames": 1024,
    "auto_connect": True,
}

STATE_COLORS = {
    "idle": (100, 116, 139, 255),
    "connecting": (34, 211, 238, 255),
    "live": (52, 211, 153, 255),
    "preempted": (251, 191, 36, 255),
    "error": (251, 113, 133, 255),
}


def resolve_config_path() -> Path:
    portable = APP_DIR / "yt2k-sender.json"
    if portable.exists():
        return portable
    # Prefer portable path if folder is writable.
    try:
        probe = APP_DIR / ".yt2k_write_test"
        probe.write_text("ok", encoding="utf-8")
        probe.unlink(missing_ok=True)
        return portable
    except OSError:
        appdata = Path(os.environ.get("APPDATA", Path.home())) / "yt2k"
        appdata.mkdir(parents=True, exist_ok=True)
        return appdata / "config.json"


def load_config(path: Path) -> dict:
    cfg = dict(DEFAULT_CFG)
    if path.is_file():
        try:
            loaded = json.loads(path.read_text(encoding="utf-8"))
            if isinstance(loaded, dict):
                cfg.update(loaded)
        except Exception:
            pass
    return cfg


def save_config(path: Path, cfg: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(cfg, indent=2) + "\n", encoding="utf-8")
    tmp.replace(path)


def make_icon(state: str = "idle", size: int = 64) -> Image.Image:
    img = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    pad = max(2, size // 16)
    d.rounded_rectangle([pad, pad, size - pad, size - pad], radius=size // 4, fill=(11, 14, 20, 255), outline=(6, 182, 212, 255), width=max(2, size // 18))
    # Stylized speaker/bar glyph
    dot_c = STATE_COLORS.get(state, STATE_COLORS["idle"])
    cx, cy = size // 2, size // 2
    r = size // 5
    d.ellipse([cx - r, cy - r, cx + r, cy + r], fill=dot_c)
    return img


def list_loopback_devices() -> list[tuple[int | None, str]]:
    items: list[tuple[int | None, str]] = [(None, "Auto (default Windows output)")]
    try:
        import pyaudiowpatch as pyaudio
        pa = pyaudio.PyAudio()
        try:
            for dev in pa.get_loopback_device_info_generator():
                idx = int(dev["index"])
                name = str(dev["name"])
                rate = int(dev["defaultSampleRate"])
                ch = int(dev["maxInputChannels"])
                items.append((idx, f"[{idx}] {name} ({rate} Hz, {ch}ch)"))
        finally:
            pa.terminate()
    except Exception:
        pass
    return items


def acquire_single_instance() -> bool:
    if os.name != "nt":
        return True
    mutex = ctypes.windll.kernel32.CreateMutexW(None, False, "Local\\yt2k-sender-tray-v1")
    if not mutex:
        return True
    if ctypes.windll.kernel32.GetLastError() == 183:  # ERROR_ALREADY_EXISTS
        return False
    # Keep handle alive for process lifetime.
    acquire_single_instance._handle = mutex  # type: ignore[attr-defined]
    return True


class TrayApp:
    def __init__(self) -> None:
        self.cfg_path = resolve_config_path()
        self.cfg = load_config(self.cfg_path)
        self.ui_queue: queue.Queue[str] = queue.Queue()
        self.lock = threading.Lock()
        self.state = "idle"
        self.status_text = "Idle"
        self.last_stats = ""
        self.stop_event: threading.Event | None = None
        self.reset_event: threading.Event | None = None
        self.worker: threading.Thread | None = None
        self.exiting = False
        self.root: tk.Tk | None = None
        self.settings_win: tk.Toplevel | None = None
        self.icon = self._build_icon()

    def _menu_status(self, _item=None) -> str:
        with self.lock:
            return f"{self.status_text}{('  (' + self.last_stats + ')') if self.last_stats else ''}"

    def _is_running(self, _item=None) -> bool:
        return self.worker is not None and self.worker.is_alive()

    def _build_icon(self) -> pystray.Icon:
        menu = pystray.Menu(
            pystray.MenuItem(self._menu_status, None, enabled=False),
            pystray.Menu.SEPARATOR,
            pystray.MenuItem("Start Streaming", lambda *_: self.start_stream(), enabled=lambda _: not self._is_running()),
            pystray.MenuItem("Stop Streaming", lambda *_: self.stop_stream(), enabled=self._is_running),
            pystray.MenuItem("Flush / Reset", lambda *_: self.reset_stream(), enabled=self._is_running),
            pystray.Menu.SEPARATOR,
            pystray.MenuItem("Open Web UI", lambda *_: self.open_web_ui()),
            pystray.MenuItem("Settings…", lambda *_: self.ui_queue.put("settings")),
            pystray.Menu.SEPARATOR,
            pystray.MenuItem("Exit", lambda *_: self.ui_queue.put("exit")),
        )
        return pystray.Icon("yt2k-sender", make_icon("idle"), "yt2k Sender — Idle", menu)

    def _set_status(self, state: str, msg: str, notify: bool = False) -> None:
        with self.lock:
            self.state = state
            self.status_text = msg
            if state != "live":
                self.last_stats = ""
        try:
            self.icon.icon = make_icon(state)
            self.icon.title = f"yt2k Sender — {msg}"[:120]
            self.icon.update_menu()
            if notify:
                self.icon.notify(msg, "yt2k Sender")
        except Exception:
            pass

    def _on_stats(self, info: dict) -> None:
        if info.get("type") == "stats":
            ppm = int(((info["ratio_q16"] / 65536.0) - 1.0) * 1_000_000)
            with self.lock:
                self.last_stats = f"buf {info['q_ms']}ms, {ppm:+d}ppm, und {info['underruns']}"
            try:
                self.icon.update_menu()
            except Exception:
                pass

    def _on_status(self, state: str, msg: str) -> None:
        self._set_status(state, msg, notify=(state in ("preempted", "error")))

    def start_stream(self) -> None:
        if self._is_running():
            return
        host = str(self.cfg.get("ps5_host", "")).strip()
        port = int(self.cfg.get("stream_port", 9246))
        tok_hex = str(self.cfg.get("auth_token", "")).strip()
        if not host:
            self.ui_queue.put("settings")
            return
        if not tok_hex:
            token = bytes(32)
        elif len(tok_hex) == 64:
            try:
                token = bytes.fromhex(tok_hex)
            except ValueError:
                self._set_status("error", "Invalid auth_token (need blank or 64 hex)", notify=True)
                self.ui_queue.put("settings")
                return
        else:
            self._set_status("error", "auth_token must be blank or 64 hex chars", notify=True)
            self.ui_queue.put("settings")
            return

        self.stop_event = threading.Event()
        self.reset_event = threading.Event()
        ev_stop = self.stop_event
        ev_reset = self.reset_event
        dev_idx = self.cfg.get("wasapi_device_index")
        chunk_frames = int(self.cfg.get("chunk_frames", 1024))

        def _run() -> None:
            try:
                run_sender(
                    host=host,
                    port=port,
                    token=token,
                    chunk_frames=chunk_frames,
                    device_index=dev_idx,
                    stop_event=ev_stop,
                    reset_event=ev_reset,
                    on_stats=self._on_stats,
                    on_status=self._on_status,
                )
            except Exception as exc:
                self._set_status("error", f"Capture error: {exc}", notify=True)
            finally:
                try:
                    self.icon.update_menu()
                except Exception:
                    pass

        self.worker = threading.Thread(target=_run, daemon=True)
        self.worker.start()

    def stop_stream(self) -> None:
        if self.stop_event is not None:
            self.stop_event.set()
        if self.worker is not None:
            self.worker.join(timeout=2.0)
            self.worker = None
        self._set_status("idle", "Idle")

    def reset_stream(self) -> None:
        if self.reset_event is not None:
            self.reset_event.set()

    def open_web_ui(self) -> None:
        host = str(self.cfg.get("ps5_host", "")).strip()
        wp = int(self.cfg.get("web_port", 9248))
        if not host:
            self.ui_queue.put("settings")
            return
        webbrowser.open(f"https://{host}:{wp}/")

    def show_settings(self) -> None:
        assert self.root is not None
        if self.settings_win is not None and self.settings_win.winfo_exists():
            self.settings_win.deiconify()
            self.settings_win.lift()
            self.settings_win.focus_force()
            return

        win = tk.Toplevel(self.root)
        self.settings_win = win
        win.title("yt2k Sender Settings")
        win.configure(bg="#0b0e14")
        win.resizable(False, False)
        win.minsize(440, 0)

        style = ttk.Style(win)
        try:
            style.theme_use("clam")
        except Exception:
            pass

        pad = {"padx": 14, "pady": 4}
        tk.Label(win, text="yt2k Portable Sender", fg="#22d3ee", bg="#0b0e14", font=("Segoe UI", 13, "bold")).pack(anchor="w", padx=14, pady=(12, 2))
        tk.Label(win, text=f"Config: {self.cfg_path}", fg="#64748b", bg="#0b0e14", font=("Segoe UI", 8)).pack(anchor="w", padx=14, pady=(0, 8))

        def lbl(txt: str) -> None:
            tk.Label(win, text=txt, fg="#cbd5e1", bg="#0b0e14", font=("Segoe UI", 9)).pack(anchor="w", padx=14, pady=(4, 1))

        lbl("PS5 IP (LAN or Tailscale)")
        v_host = tk.StringVar(value=str(self.cfg.get("ps5_host", "")))
        tk.Entry(win, textvariable=v_host, bg="#131823", fg="#eef2f7", insertbackground="#eef2f7", relief="flat").pack(fill="x", **pad)

        row = tk.Frame(win, bg="#0b0e14")
        row.pack(fill="x", padx=14, pady=4)
        c1 = tk.Frame(row, bg="#0b0e14")
        c1.pack(side="left", fill="x", expand=True, padx=(0, 6))
        tk.Label(c1, text="TCP Stream Port", fg="#cbd5e1", bg="#0b0e14", font=("Segoe UI", 9)).pack(anchor="w")
        v_sport = tk.StringVar(value=str(self.cfg.get("stream_port", 9246)))
        tk.Entry(c1, textvariable=v_sport, bg="#131823", fg="#eef2f7", insertbackground="#eef2f7", relief="flat").pack(fill="x", pady=2)
        c2 = tk.Frame(row, bg="#0b0e14")
        c2.pack(side="left", fill="x", expand=True, padx=(6, 0))
        tk.Label(c2, text="Web UI Port", fg="#cbd5e1", bg="#0b0e14", font=("Segoe UI", 9)).pack(anchor="w")
        v_wport = tk.StringVar(value=str(self.cfg.get("web_port", 9248)))
        tk.Entry(c2, textvariable=v_wport, bg="#131823", fg="#eef2f7", insertbackground="#eef2f7", relief="flat").pack(fill="x", pady=2)

        lbl("TCP Auth Token (leave blank if tcp_auth=false on PS5)")
        v_tok = tk.StringVar(value=str(self.cfg.get("auth_token", "")))
        ent_tok = tk.Entry(win, textvariable=v_tok, show="*", bg="#131823", fg="#eef2f7", insertbackground="#eef2f7", relief="flat")
        ent_tok.pack(fill="x", **pad)
        v_show = tk.BooleanVar(value=False)
        tk.Checkbutton(
            win, text="Show token", variable=v_show,
            command=lambda: ent_tok.configure(show="" if v_show.get() else "*"),
            bg="#0b0e14", fg="#94a3b8", selectcolor="#131823", activebackground="#0b0e14", activeforeground="#eef2f7",
        ).pack(anchor="w", padx=12)

        lbl("Audio Capture Device (WASAPI Loopback)")
        devs = list_loopback_devices()
        dev_labels = [d[1] for d in devs]
        cur_dev = self.cfg.get("wasapi_device_index")
        cur_idx = next((i for i, d in enumerate(devs) if d[0] == cur_dev), 0)
        v_dev = tk.StringVar(value=dev_labels[cur_idx])
        ttk.Combobox(win, textvariable=v_dev, values=dev_labels, state="readonly").pack(fill="x", **pad)

        v_auto = tk.BooleanVar(value=bool(self.cfg.get("auto_connect", True)))
        tk.Checkbutton(
            win, text="Auto-connect on launch", variable=v_auto,
            bg="#0b0e14", fg="#cbd5e1", selectcolor="#131823", activebackground="#0b0e14", activeforeground="#eef2f7",
        ).pack(anchor="w", padx=12, pady=(4, 8))

        def do_save(connect_now: bool) -> None:
            host = v_host.get().strip()
            try:
                sp = int(v_sport.get().strip())
                wp = int(v_wport.get().strip())
                if not (1 <= sp <= 65535 and 1 <= wp <= 65535):
                    raise ValueError
            except ValueError:
                messagebox.showerror("Invalid Port", "Ports must be 1..65535.", parent=win)
                return
            tok = v_tok.get().strip()
            if tok and (len(tok) != 64 or any(c not in "0123456789abcdefABCDEF" for c in tok)):
                messagebox.showerror("Invalid Token", "Leave blank (if tcp_auth=false) or enter exactly 64 hex chars.", parent=win)
                return
            sel_label = v_dev.get()
            sel_dev = next((d[0] for d in devs if d[1] == sel_label), None)
            self.cfg.update({
                "ps5_host": host,
                "stream_port": sp,
                "web_port": wp,
                "auth_token": tok,
                "wasapi_device_index": sel_dev,
                "auto_connect": bool(v_auto.get()),
            })
            save_config(self.cfg_path, self.cfg)
            win.destroy()
            if connect_now:
                self.stop_stream()
                self.start_stream()

        btns = tk.Frame(win, bg="#0b0e14")
        btns.pack(fill="x", padx=14, pady=(6, 12))
        tk.Button(btns, text="Save & Connect", command=lambda: do_save(True), bg="#0891b2", fg="#ffffff", relief="flat", padx=12, pady=6).pack(side="right", padx=(6, 0))
        tk.Button(btns, text="Save", command=lambda: do_save(False), bg="#1a2130", fg="#eef2f7", relief="flat", padx=12, pady=6).pack(side="right")

        win.lift()
        win.focus_force()

    def _pump(self) -> None:
        if self.exiting:
            return
        try:
            while True:
                cmd = self.ui_queue.get_nowait()
                if cmd == "settings":
                    self.show_settings()
                elif cmd == "exit":
                    self.exiting = True
                    self.stop_stream()
                    try:
                        self.icon.stop()
                    except Exception:
                        pass
                    if self.root is not None:
                        self.root.destroy()
                    return
        except queue.Empty:
            pass
        if self.root is not None:
            self.root.after(150, self._pump)

    def run(self) -> int:
        self.root = tk.Tk()
        self.root.withdraw()
        tray_thread = threading.Thread(target=self.icon.run, daemon=True)
        tray_thread.start()
        if not str(self.cfg.get("ps5_host", "")).strip():
            self.ui_queue.put("settings")
        elif self.cfg.get("auto_connect", True):
            self.start_stream()
        self.root.after(150, self._pump)
        self.root.mainloop()
        return 0


def main() -> int:
    if "--self-test" in sys.argv:
        img = make_icon("live", 64)
        devs = list_loopback_devices()
        cfg_p = resolve_config_path()
        msg = f"SELFTEST OK icon={img.size} loopback_devs={len(devs)} cfg_path={cfg_p.name}\n"
        idx = sys.argv.index("--self-test")
        if idx + 1 < len(sys.argv) and not sys.argv[idx + 1].startswith("-"):
            Path(sys.argv[idx + 1]).write_text(msg, encoding="utf-8")
        elif sys.stdout is not None:
            sys.stdout.write(msg)
            sys.stdout.flush()
        return 0
    if not acquire_single_instance():
        return 0
    return TrayApp().run()


if __name__ == "__main__":
    raise SystemExit(main())
