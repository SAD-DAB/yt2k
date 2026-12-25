# SPDX-License-Identifier: GPL-3.0-or-later
"""Standalone mock PS5 YTM_PROTO v1 TCP receiver for testing senders (Windows or Android).

Reads auth_token from config.local.json (or --token-env VAR), accepts live audio on
--bind / --port, logs peak/RMS/silence ratio every second, and optionally saves
captured 48 kHz stereo S16LE audio to a WAV file.

Usage:
  py -3.12 tests/mock_ps5_receiver.py --bind 0.0.0.0 --port 9246 --wav build/android_test.wav
"""

from __future__ import annotations

import argparse
import json
import math
import os
import socket
import struct
import sys
import time
import wave
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MAGIC = ord("Y")
PROTO_VER = 1
HEADER_SIZE = 8
MSG_HELLO, MSG_ACK, MSG_PCM, MSG_PING, MSG_PONG, MSG_STATS, MSG_RESET, MSG_STOP = range(1, 9)


def recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        c = sock.recv(n - len(buf))
        if not c:
            raise ConnectionError("EOF")
        buf.extend(c)
    return bytes(buf)


def recv_frame(sock: socket.socket) -> tuple[int, int, bytes]:
    hdr = recv_exact(sock, HEADER_SIZE)
    magic, mtype, flags, length = struct.unpack("<BBHI", hdr)
    if magic != MAGIC or length > 16384:
        raise ValueError(f"bad header magic={magic} len={length}")
    return mtype, flags, recv_exact(sock, length) if length else b""


def pack_frame(mtype: int, flags: int = 0, payload: bytes = b"") -> bytes:
    return struct.pack("<BBHI", MAGIC, mtype, flags, len(payload)) + payload


def load_token(args: argparse.Namespace) -> bytes:
    if args.token_env:
        hx = os.environ.get(args.token_env, "").strip()
    else:
        cfg = json.loads((ROOT / "config.local.json").read_text(encoding="utf-8"))
        hx = str(cfg.get("auth_token", "")).strip()
    if len(hx) != 64:
        raise SystemExit("auth_token must be 64 hex chars")
    return bytes.fromhex(hx)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--bind", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=9246)
    ap.add_argument("--wav", default="")
    ap.add_argument("--token-env", default="")
    ap.add_argument("--seconds", type=float, default=0.0, help="Stop after N seconds (0=forever)")
    args = ap.parse_args()

    token = load_token(args)
    wav_fh = None
    if args.wav:
        Path(args.wav).parent.mkdir(parents=True, exist_ok=True)
        wav_fh = wave.open(args.wav, "wb")
        wav_fh.setnchannels(2)
        wav_fh.setsampwidth(2)
        wav_fh.setframerate(48000)

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((args.bind, args.port))
    srv.listen(2)
    srv.settimeout(0.5)
    print(f"[mock-ps5] Listening on {args.bind}:{args.port} (waiting for sender...)")
    deadline = (time.monotonic() + args.seconds) if args.seconds > 0 else None

    try:
        while deadline is None or time.monotonic() < deadline:
            try:
                conn, addr = srv.accept()
            except socket.timeout:
                continue
            print(f"[mock-ps5] Client connected from {addr[0]}")
            conn.settimeout(5.0)
            try:
                mtype, flags, pl = recv_frame(conn)
                if mtype != MSG_HELLO or len(pl) != 44:
                    conn.sendall(pack_frame(MSG_ACK, 0, struct.pack("<HHI", PROTO_VER, 4, 1)))
                    continue
                ver, ch, sr, fmt, tok = struct.unpack("<HHII32s", pl)
                if ver != 1 or ch != 2 or sr != 48000 or fmt != 1:
                    conn.sendall(pack_frame(MSG_ACK, 0, struct.pack("<HHI", PROTO_VER, 2, 1)))
                    print(f"[mock-ps5] Rejected bad format ver={ver} ch={ch} sr={sr} fmt={fmt}")
                    continue
                if tok != token:
                    conn.sendall(pack_frame(MSG_ACK, 0, struct.pack("<HHI", PROTO_VER, 1, 1)))
                    print("[mock-ps5] Rejected bad token")
                    continue
                conn.sendall(pack_frame(MSG_ACK, 0, struct.pack("<HHI", PROTO_VER, 0, 2)))
                print(f"[mock-ps5] Authenticated (takeover={bool(flags & 1)}). Receiving PCM...")

                last_report = time.monotonic()
                win_bytes = 0
                win_silent = 0
                win_peak = 0
                win_sq = 0.0
                win_samples = 0
                while deadline is None or time.monotonic() < deadline:
                    mt, fl, data = recv_frame(conn)
                    if mt == MSG_PCM:
                        if wav_fh:
                            wav_fh.writeframes(data)
                        win_bytes += len(data)
                        if fl & 1:
                            win_silent += 1
                        samples = struct.unpack(f"<{len(data)//2}h", data)
                        for s in samples:
                            a = abs(s)
                            if a > win_peak:
                                win_peak = a
                            win_sq += s * s
                        win_samples += len(samples)
                    elif mt == MSG_PING:
                        conn.sendall(pack_frame(MSG_PONG, 0, data))
                        conn.sendall(pack_frame(MSG_STATS, 0, struct.pack("<10I", 1100, 4800, 0, 0, 0, 65536, 2, 0, 0, 1)))
                    elif mt == MSG_RESET:
                        print("[mock-ps5] RESET received")
                    elif mt == MSG_STOP:
                        print(f"[mock-ps5] STOP received (flags={fl})")
                        break
                    now = time.monotonic()
                    if now - last_report >= 1.0:
                        rms = math.sqrt(win_sq / win_samples) / 32768.0 if win_samples else 0.0
                        pk = win_peak / 32768.0
                        print(f"[mock-ps5] bytes/s={win_bytes} peak={pk:.4f} rms={rms:.4f} silent_chunks={win_silent}")
                        last_report = now
                        win_bytes = win_silent = win_peak = win_samples = 0
                        win_sq = 0.0
            except Exception as e:
                print(f"[mock-ps5] Session ended: {e}")
            finally:
                conn.close()
    finally:
        srv.close()
        if wav_fh:
            wav_fh.close()
            print(f"[mock-ps5] Saved WAV: {args.wav}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
