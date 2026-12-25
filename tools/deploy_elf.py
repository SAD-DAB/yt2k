# SPDX-License-Identifier: GPL-3.0-or-later
"""Send a built PS5 ELF payload to elfldr using local gitignored config.local.json.

Never hardcode PS5 IP addresses in source files or commit config.local.json.
Usage:
  py -3.12 tools/deploy_elf.py build/ytm-probe.elf
"""

from __future__ import annotations

import json
import socket
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_CONFIG = ROOT / "config.local.json"


def main() -> int:
    if len(sys.argv) < 2:
        print("Usage: py -3.12 tools/deploy_elf.py <path-to-elf> [config.json]", file=sys.stderr)
        return 2

    elf_path = Path(sys.argv[1])
    cfg_path = Path(sys.argv[2]) if len(sys.argv) >= 3 else DEFAULT_CONFIG

    if not elf_path.is_file():
        print(f"ELF not found: {elf_path}", file=sys.stderr)
        return 2
    if not cfg_path.is_file():
        print(
            f"Missing config file: {cfg_path}\n"
            f"Copy config.example.json to config.local.json and fill in ps5_host/elfldr_port.",
            file=sys.stderr,
        )
        return 2

    cfg = json.loads(cfg_path.read_text(encoding="utf-8"))
    host = str(cfg.get("ps5_host", "")).strip()
    port = int(cfg.get("elfldr_port", 9021))
    if not host or host.startswith("REPLACE_"):
        print("ps5_host in config.local.json is not configured.", file=sys.stderr)
        return 2

    payload = elf_path.read_bytes()
    print(f"Sending {elf_path.name} ({len(payload)} bytes) to {host}:{port} ...")
    with socket.create_connection((host, port), timeout=10) as sock:
        sock.sendall(payload)
        sock.shutdown(socket.SHUT_WR)
        # Drain any short diagnostic reply from elfldr if sent.
        sock.settimeout(2.0)
        try:
            reply = sock.recv(4096)
            if reply:
                print(reply.decode("utf-8", errors="replace").strip())
        except socket.timeout:
            pass
    print("Sent cleanly.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
