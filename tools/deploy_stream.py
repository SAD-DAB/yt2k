# SPDX-License-Identifier: GPL-3.0-or-later
"""Patch build/ytm-stream.elf in-memory from config.local.json and deploy to elfldr.

No auth keys/tokens required. For standalone Payload Manager launch, just drop
ytm-stream.elf directly — it auto-creates /data/ytm-stream/config.json (0600).
"""

from __future__ import annotations

import json
import socket
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ELF_PATH = ROOT / "build" / "ytm-stream.elf"
DEFAULT_CONFIG = ROOT / "config.local.json"
DAEMON_CONFIG_MAGIC = 0x59544D4441454D32  # "YTMDAEM2"


def patch_daemon_config(elf: bytearray, cfg: dict) -> bytearray:
    stream_port = int(cfg.get("stream_port", 9246))
    web_port = int(cfg.get("web_port", 9248))
    target_ms = int(cfg.get("target_buffer_ms", 1100))
    prime_ms = int(cfg.get("prime_buffer_ms", 1050))

    # Matches struct YtmDaemonConfig (v2 binary layout, reserved fields zeroed)
    packed = struct.pack(
        "<QIHHII32s64s24s",
        DAEMON_CONFIG_MAGIC,
        2,
        stream_port,
        web_port,
        target_ms,
        prime_ms,
        bytes(32),
        bytes(64),
        bytes(24),
    )

    needle = struct.pack("<QI", DAEMON_CONFIG_MAGIC, 2)
    hits = [i for i in range(0, len(elf) - len(packed) + 1, 8) if bytes(elf[i:i + len(needle)]) == needle]
    if len(hits) != 1:
        raise ValueError(f"Expected 1 YtmDaemonConfig v2 marker in ELF, found {len(hits)}")
    off = hits[0]
    elf[off:off + len(packed)] = packed
    print(
        f"Patched YtmDaemonConfig v2 in memory at 0x{off:x} "
        f"(stream={stream_port}, web={web_port}, target={target_ms}ms, prime={prime_ms}ms)"
    )
    return elf


def main() -> int:
    cfg_path = Path(sys.argv[1]) if len(sys.argv) >= 2 else DEFAULT_CONFIG
    if not ELF_PATH.is_file():
        print(f"Missing {ELF_PATH} — run: py -3.12 tools/build_ps5.py stream", file=sys.stderr)
        return 2
    if not cfg_path.is_file():
        print(f"Missing {cfg_path}", file=sys.stderr)
        return 2

    cfg = json.loads(cfg_path.read_text(encoding="utf-8"))
    host = str(cfg.get("ps5_host", "")).strip()
    elfldr_port = int(cfg.get("elfldr_port", 9021))
    if not host or host.startswith("REPLACE_"):
        print("ps5_host is not configured in config.local.json", file=sys.stderr)
        return 2

    patched = patch_daemon_config(bytearray(ELF_PATH.read_bytes()), cfg)
    print(f"Sending patched ytm-stream.elf ({len(patched)} bytes) to {host}:{elfldr_port} ...")
    with socket.create_connection((host, elfldr_port), timeout=10) as sock:
        sock.sendall(patched)
        sock.shutdown(socket.SHUT_WR)
        sock.settimeout(2.0)
        try:
            reply = sock.recv(4096)
            if reply:
                print(reply.decode("utf-8", errors="replace").strip())
        except socket.timeout:
            pass
    print("Deployed cleanly.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
