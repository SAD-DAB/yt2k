# SPDX-License-Identifier: GPL-3.0-or-later
"""Send control commands (reset, stop, shutdown, status) to ytm-stream.elf.

Usage:
  py -3.12 tools/control_stream.py status
  py -3.12 tools/control_stream.py reset
  py -3.12 tools/control_stream.py stop
  py -3.12 tools/control_stream.py shutdown
"""

from __future__ import annotations

import json
import socket
import struct
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CONFIG = ROOT / "config.local.json"

MAGIC = ord("Y")
MSG_HELLO = 0x01
MSG_ACK = 0x02
MSG_PING = 0x04
MSG_PONG = 0x05
MSG_STATS = 0x06
MSG_RESET = 0x07
MSG_STOP = 0x08


def send_frame(sock: socket.socket, mtype: int, flags: int = 0, payload: bytes = b"") -> None:
    hdr = struct.pack("<BBHI", MAGIC, mtype, flags, len(payload))
    sock.sendall(hdr + payload)


def recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("EOF while reading frame")
        buf.extend(chunk)
    return bytes(buf)


def recv_frame(sock: socket.socket) -> tuple[int, int, bytes]:
    hdr = recv_exact(sock, 8)
    magic, mtype, flags, length = struct.unpack("<BBHI", hdr)
    if magic != MAGIC or length > 16384:
        raise ValueError(f"Bad frame header: magic={magic} len={length}")
    payload = recv_exact(sock, length) if length else b""
    return mtype, flags, payload


def main() -> int:
    if len(sys.argv) < 2 or sys.argv[1] not in ("status", "reset", "stop", "shutdown"):
        print("Usage: control_stream.py <status|reset|stop|shutdown> [config.json]", file=sys.stderr)
        return 2
    action = sys.argv[1]
    cfg_path = Path(sys.argv[2]) if len(sys.argv) >= 3 else DEFAULT_CONFIG
    cfg = json.loads(cfg_path.read_text(encoding="utf-8"))
    host = str(cfg["ps5_host"]).strip()
    port = int(cfg.get("stream_port", 9246))
    token = bytes.fromhex(cfg["auth_token"].strip())

    with socket.create_connection((host, port), timeout=5) as sock:
        sock.settimeout(7)
        hello = struct.pack("<HHII32s", 1, 2, 48000, 1, token)
        send_frame(sock, MSG_HELLO, 0, hello)
        mtype, _flags, payload = recv_frame(sock)
        if mtype != MSG_ACK or len(payload) != 8:
            print(f"Unexpected reply type={mtype}", file=sys.stderr)
            return 1
        ver, status, wstate = struct.unpack("<HHI", payload)
        print(f"ACK ver={ver} status={status} worker_state={wstate}")
        if status != 0:
            return 1

        if action == "reset":
            send_frame(sock, MSG_RESET)
            print("Sent RESET.")
        elif action == "stop":
            send_frame(sock, MSG_STOP, 0)
            print("Sent STOP (stream stopped, daemon stays alive).")
        elif action == "shutdown":
            send_frame(sock, MSG_STOP, 1)
            print("Sent SHUTDOWN (worker + daemon exiting cleanly).")
        elif action == "status":
            t0 = int(time.monotonic() * 1000)
            send_frame(sock, MSG_PING, 0, struct.pack("<Q", t0))
            deadline = time.monotonic() + 6.0
            got_stats = False
            while time.monotonic() < deadline:
                mtype, _flags, payload = recv_frame(sock)
                if mtype == MSG_PONG and len(payload) == 8:
                    rtt = int(time.monotonic() * 1000) - struct.unpack("<Q", payload)[0]
                    print(f"PONG rtt={rtt}ms")
                elif mtype == MSG_STATS and len(payload) == 40:
                    vals = struct.unpack("<10I", payload)
                    print(
                        f"STATS q_ms={vals[0]} w_q_frames={vals[1]} underruns={vals[2]} "
                        f"overflows={vals[3]} slipped={vals[4]} ratio_q16={vals[5]} "
                        f"w_state={vals[6]} audio_rc=0x{vals[7]:x} audio_errs={vals[8]} primed={vals[9]}"
                    )
                    got_stats = True
                    break
            send_frame(sock, MSG_STOP, 0)
            if not got_stats:
                print("No STATS received within 6s.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
