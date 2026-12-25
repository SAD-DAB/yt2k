# SPDX-License-Identifier: GPL-3.0-or-later
"""Windows WASAPI loopback sender for ytm-stream.elf (Phase 4).

Captures live Windows system audio (preserving native YouTube Music browser/app
session, mixes, and queue — zero cookies/credentials/OAuth), converts cleanly
to 48 kHz stereo S16LE PCM, and streams over TCP with token auth, real-time
silence pacing, keepalive PINGs, STATS logging, and auto-reconnect.

Usage:
  .venv\\Scripts\\python.exe sender\\sender.py
  .venv\\Scripts\\python.exe sender\\sender.py --tone        # 440 Hz test tone
  .venv\\Scripts\\python.exe sender\\sender.py --list-devices
"""

from __future__ import annotations

import argparse
import collections
import json
import math
import signal
import socket
import struct
import sys
import threading
import time
from pathlib import Path

import numpy as np

from audio_convert import AudioConverter

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CONFIG = ROOT / "config.local.json"

MAGIC = ord("Y")
PROTO_VER = 1
HEADER_SIZE = 8
SAMPLE_RATE = 48000
CHANNELS = 2
BYTES_PER_FRAME = 4
FMT_S16LE = 1

MSG_HELLO = 0x01
MSG_ACK = 0x02
MSG_PCM = 0x03
MSG_PING = 0x04
MSG_PONG = 0x05
MSG_STATS = 0x06
MSG_RESET = 0x07
MSG_STOP = 0x08

PCM_FLAG_SILENCE = 0x0001


def pack_frame(mtype: int, flags: int = 0, payload: bytes = b"") -> bytes:
    return struct.pack("<BBHI", MAGIC, mtype, flags, len(payload)) + payload


def recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("remote closed connection")
        buf.extend(chunk)
    return bytes(buf)


def recv_frame(sock: socket.socket) -> tuple[int, int, bytes]:
    hdr = recv_exact(sock, HEADER_SIZE)
    magic, mtype, flags, length = struct.unpack("<BBHI", hdr)
    if magic != MAGIC or length > 16384:
        raise ValueError(f"bad frame header magic={magic} len={length}")
    payload = recv_exact(sock, length) if length else b""
    return mtype, flags, payload


class PcmRingQueue:
    """Thread-safe bounded byte queue dropping oldest bytes if sender stalls."""

    def __init__(self, max_bytes: int = 192000 // 2):  # 500 ms max capture backlog
        self._buf = bytearray()
        self._max = max_bytes
        self._lock = threading.Lock()
        self.dropped_bytes = 0

    def push(self, data: bytes) -> None:
        if not data:
            return
        with self._lock:
            self._buf.extend(data)
            if len(self._buf) > self._max:
                excess = len(self._buf) - self._max
                excess -= excess % BYTES_PER_FRAME
                if excess > 0:
                    del self._buf[:excess]
                    self.dropped_bytes += excess

    def pop(self, nbytes: int) -> bytes:
        with self._lock:
            if len(self._buf) < nbytes:
                return b""
            out = bytes(self._buf[:nbytes])
            del self._buf[:nbytes]
            return out

    def clear(self) -> None:
        with self._lock:
            self._buf.clear()


def find_loopback_device(pa, preferred_idx: int | None):
    if preferred_idx is not None:
        info = pa.get_device_info_by_index(int(preferred_idx))
        if not info.get("isLoopbackDevice", False):
            raise RuntimeError(f"Device {preferred_idx} is not a WASAPI loopback device: {info.get('name')}")
        return info

    wasapi = pa.get_host_api_info_by_type(pa._pa_wasapi_type)
    default_out = pa.get_device_info_by_index(wasapi["defaultOutputDevice"])
    for lb in pa.get_loopback_device_info_generator():
        if default_out["name"] in lb["name"]:
            return lb
    for lb in pa.get_loopback_device_info_generator():
        return lb
    raise RuntimeError("No WASAPI loopback device found")


def list_devices() -> None:
    import pyaudiowpatch as pyaudio

    p = pyaudio.PyAudio()
    try:
        wasapi = p.get_host_api_info_by_type(pyaudio.paWASAPI)
        def_out = p.get_device_info_by_index(wasapi["defaultOutputDevice"])
        print(f"Default output: {def_out['name']} ({int(def_out['defaultSampleRate'])} Hz, {def_out['maxOutputChannels']} ch)")
        print("WASAPI loopback devices:")
        for lb in p.get_loopback_device_info_generator():
            mark = " [DEFAULT]" if def_out["name"] in lb["name"] else ""
            print(f"  idx={lb['index']} rate={int(lb['defaultSampleRate'])} ch={lb['maxInputChannels']} name={lb['name']}{mark}")
    finally:
        p.terminate()


class ToneSource:
    """Deterministic 440 Hz stereo sine generator (-18 dBFS) for testing without WASAPI."""

    def __init__(self, freq_hz: float = 440.0, amp: float = 0.12):
        self.freq = freq_hz
        self.amp = amp
        self.phase = 0.0

    def next_chunk(self, frames: int) -> bytes:
        inc = 2.0 * math.pi * self.freq / SAMPLE_RATE
        angles = self.phase + np.arange(frames, dtype=np.float64) * inc
        self.phase = float((self.phase + frames * inc) % (2.0 * math.pi))
        sig = np.clip(np.sin(angles) * self.amp * 32767.0, -32768.0, 32767.0).astype("<i2")
        stereo = np.column_stack((sig, sig)).reshape(-1)
        return stereo.tobytes()


class WasapiCapture:
    def __init__(self, queue: PcmRingQueue, device_index: int | None):
        import pyaudiowpatch as pyaudio

        self._pyaudio_mod = pyaudio
        self._queue = queue
        self._device_index = device_index
        self._pa = None
        self._stream = None
        self.converter: AudioConverter | None = None
        self.device_name = ""
        self.in_rate = 0
        self.in_channels = 0
        self.last_callback_at = 0.0

    def start(self) -> None:
        pa = self._pyaudio_mod.PyAudio()
        self._pa = pa
        pa._pa_wasapi_type = self._pyaudio_mod.paWASAPI
        dev = find_loopback_device(pa, self._device_index)
        self.device_name = dev["name"]
        self.in_rate = int(dev["defaultSampleRate"])
        self.in_channels = int(dev["maxInputChannels"])
        self.converter = AudioConverter(self.in_rate, self.in_channels, "float32", SAMPLE_RATE)
        frames_per_buf = max(256, int(self.in_rate * 0.02))  # ~20 ms callback

        def _cb(in_data, _frame_count, _time_info, _status):
            self.last_callback_at = time.monotonic()
            if in_data:
                pcm = self.converter.convert(in_data)
                if pcm:
                    self._queue.push(pcm)
            return (None, self._pyaudio_mod.paContinue)

        self.last_callback_at = time.monotonic()
        self._stream = pa.open(
            format=self._pyaudio_mod.paFloat32,
            channels=self.in_channels,
            rate=self.in_rate,
            input=True,
            input_device_index=dev["index"],
            frames_per_buffer=frames_per_buf,
            stream_callback=_cb,
        )
        self._stream.start_stream()

    def stop(self) -> None:
        if self._stream is not None:
            try:
                self._stream.stop_stream()
                self._stream.close()
            except Exception:
                pass
            self._stream = None
        if self._pa is not None:
            try:
                self._pa.terminate()
            except Exception:
                pass
            self._pa = None


def run_sender(
    host: str,
    port: int,
    token: bytes,
    chunk_frames: int = 1024,
    device_index: int | None = None,
    use_tone: bool = False,
    stop_event: threading.Event | None = None,
    send_stop_on_exit: bool = True,
    max_reconnects: int = 0,
    silence_after_idle: bool = True,
    on_stats=None,
    on_status=None,
    reset_event: threading.Event | None = None,
) -> int:
    def _emit_status(state: str, message: str) -> None:
        if on_status:
            try:
                on_status(state, message)
            except Exception:
                pass
    if stop_event is None:
        stop_event = threading.Event()
    if len(token) != 32:
        raise ValueError("auth_token must be 32 bytes")

    chunk_bytes = chunk_frames * BYTES_PER_FRAME
    chunk_period = float(chunk_frames) / float(SAMPLE_RATE)
    silence_chunk = bytes(chunk_bytes)

    queue = PcmRingQueue()
    capture = None
    tone = ToneSource() if use_tone else None

    if not use_tone:
        capture = WasapiCapture(queue, device_index)
        capture.start()
        print(f"[sender] WASAPI capture started: {capture.device_name} ({capture.in_rate} Hz, {capture.in_channels} ch -> 48000 Hz 2 ch S16LE)")
    else:
        print("[sender] Test tone mode: 440 Hz stereo S16LE")

    backoff = 0.5
    reconnects = 0
    try:
        while not stop_event.is_set():
            sock = None
            rx_stop = threading.Event()
            try:
                print(f"[sender] Connecting to {host}:{port} ...")
                _emit_status("connecting", f"Connecting to {host}:{port}…")
                sock = socket.create_connection((host, port), timeout=5.0)
                sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                sock.settimeout(5.0)

                hello = struct.pack("<HHII32s", PROTO_VER, CHANNELS, SAMPLE_RATE, FMT_S16LE, token)
                sock.sendall(pack_frame(MSG_HELLO, 1, hello))
                mtype, _flags, payload = recv_frame(sock)
                if mtype != MSG_ACK or len(payload) != 8:
                    raise ConnectionError(f"bad ACK frame type={mtype} len={len(payload)}")
                ver, status, wstate = struct.unpack("<HHI", payload)
                if status != 0:
                    raise PermissionError(f"server rejected HELLO: ver={ver} status={status} wstate={wstate}")

                print(f"[sender] Connected & authenticated (worker_state={wstate}). Streaming...")
                _emit_status("live", f"Streaming live ({host}:{port})")
                backoff = 0.5
                queue.clear()
                if capture and capture.converter:
                    capture.converter.reset()

                rx_err: collections.deque[BaseException] = collections.deque(maxlen=1)
                preempted = threading.Event()

                def _rx_loop() -> None:
                    sock.settimeout(2.0)
                    while not rx_stop.is_set() and not stop_event.is_set():
                        try:
                            mt, fl, pl = recv_frame(sock)
                        except socket.timeout:
                            continue
                        except BaseException as exc:
                            rx_err.append(exc)
                            rx_stop.set()
                            return
                        if mt == MSG_STOP and (fl & 2):
                            print("[sender] Taken over by another device — stopping cleanly.")
                            _emit_status("preempted", "Taken over by another device")
                            preempted.set()
                            rx_stop.set()
                            return
                        if mt == MSG_PONG and len(pl) == 8:
                            rtt = int(time.monotonic() * 1000) - struct.unpack("<Q", pl)[0]
                            if on_stats:
                                on_stats({"type": "pong", "rtt_ms": rtt})
                        elif mt == MSG_STATS and len(pl) == 40:
                            vals = struct.unpack("<10I", pl)
                            info = {
                                "type": "stats",
                                "q_ms": vals[0],
                                "w_q_frames": vals[1],
                                "underruns": vals[2],
                                "overflows": vals[3],
                                "slipped": vals[4],
                                "ratio_q16": vals[5],
                                "w_state": vals[6],
                                "audio_rc": vals[7],
                                "audio_errs": vals[8],
                                "primed": vals[9],
                            }
                            if on_stats:
                                on_stats(info)
                            else:
                                print(
                                    f"[stats] q={info['q_ms']}ms w_q={info['w_q_frames']} "
                                    f"und={info['underruns']} ovf={info['overflows']} "
                                    f"slip={info['slipped']} ratio={info['ratio_q16']/65536.0:.6f} "
                                    f"w_state={info['w_state']} dropped_pc={queue.dropped_bytes}B"
                                )

                rx_thread = threading.Thread(target=_rx_loop, daemon=True)
                rx_thread.start()

                next_send = time.monotonic()
                last_ping = next_send
                while not stop_event.is_set() and not rx_stop.is_set():
                    if reset_event is not None and reset_event.is_set():
                        reset_event.clear()
                        sock.sendall(pack_frame(MSG_RESET, 0))
                    now = time.monotonic()
                    if now - last_ping >= 1.0:
                        last_ping = now
                        sock.sendall(pack_frame(MSG_PING, 0, struct.pack("<Q", int(now * 1000))))

                    if now < next_send:
                        time.sleep(min(0.005, next_send - now))
                        continue

                    # Catch up softly without dumping a giant burst after sleep/jitter.
                    if now - next_send > 0.25:
                        next_send = now

                    if tone is not None:
                        pcm = tone.next_chunk(chunk_frames)
                        flags = 0
                    else:
                        pcm = queue.pop(chunk_bytes)
                        if pcm:
                            flags = 0
                        elif silence_after_idle:
                            # Emit continuous paced silence across pauses/WASAPI idle gaps.
                            pcm = silence_chunk
                            flags = PCM_FLAG_SILENCE
                        else:
                            next_send += chunk_period
                            continue

                    sock.sendall(pack_frame(MSG_PCM, flags, pcm))
                    next_send += chunk_period

                if stop_event.is_set() and send_stop_on_exit:
                    try:
                        sock.sendall(pack_frame(MSG_STOP, 0))
                    except OSError:
                        pass
                rx_stop.set()
                rx_thread.join(timeout=1.0)
                if preempted.is_set():
                    return 0
                if rx_err and not stop_event.is_set():
                    raise rx_err[0]
            except PermissionError as exc:
                print(f"[sender] FATAL auth/config error: {exc}", file=sys.stderr)
                _emit_status("error", str(exc))
                return 1
            except (OSError, ConnectionError, ValueError) as exc:
                if stop_event.is_set():
                    break
                reconnects += 1
                print(f"[sender] Link error ({exc}); reconnecting in {backoff:.1f}s (attempt #{reconnects})...")
                _emit_status("connecting", f"Reconnecting (#{reconnects})…")
                if max_reconnects and reconnects >= max_reconnects:
                    return 1
                stop_event.wait(backoff)
                backoff = min(5.0, backoff * 2.0)
            finally:
                rx_stop.set()
                if sock is not None:
                    try:
                        sock.close()
                    except OSError:
                        pass
    finally:
        if capture is not None:
            capture.stop()
    print("[sender] Stopped cleanly.")
    if stop_event.is_set():
        _emit_status("idle", "Idle")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Stream Windows WASAPI loopback audio to PS5 ytm-stream.elf")
    parser.add_argument("--config", type=Path, default=DEFAULT_CONFIG)
    parser.add_argument("--list-devices", action="store_true")
    parser.add_argument("--device", type=int, default=None, help="Override WASAPI loopback device index")
    parser.add_argument("--tone", action="store_true", help="Send 440 Hz test tone instead of WASAPI")
    parser.add_argument("--host", type=str, default=None, help="Override target host (local testing only)")
    parser.add_argument("--port", type=int, default=None, help="Override target port")
    args = parser.parse_args()

    if args.list_devices:
        list_devices()
        return 0

    cfg = json.loads(args.config.read_text(encoding="utf-8"))
    host = (args.host or str(cfg.get("ps5_host", ""))).strip()
    port = int(args.port or cfg.get("stream_port", 9246))
    token_hex = str(cfg.get("auth_token", "")).strip()
    chunk_frames = int(cfg.get("chunk_frames", 1024))
    dev_idx = args.device if args.device is not None else cfg.get("wasapi_device_index")

    if not host or host.startswith("REPLACE_"):
        print("ps5_host not configured in config.local.json", file=sys.stderr)
        return 2
    if not token_hex:
        token = bytes(32)
    elif len(token_hex) == 64 and not token_hex.startswith("REPLACE_"):
        token = bytes.fromhex(token_hex)
    else:
        print("auth_token must be blank (if tcp_auth=false) or 64 hex chars", file=sys.stderr)
        return 2

    stop_event = threading.Event()
    signal.signal(signal.SIGINT, lambda *_: stop_event.set())
    signal.signal(signal.SIGTERM, lambda *_: stop_event.set())
    return run_sender(
        host=host,
        port=port,
        token=token,
        chunk_frames=chunk_frames,
        device_index=dev_idx,
        use_tone=args.tone,
        stop_event=stop_event,
    )


if __name__ == "__main__":
    raise SystemExit(main())
