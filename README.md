# yt2k

*(YT 2 Thousand)* — Stream live Windows system audio (such as **YouTube Music** in your browser or desktop app — keeping your real account, mixes, and queue untouched) over LAN or Tailscale to a background ELF payload on a jailbroken **PS5**, so music keeps playing while launching and playing games.

- **Zero USB drives, zero extra hardware.**
- **Zero Google/YouTube credentials, cookies, OAuth, or API scraping** (uses Windows WASAPI loopback only).
- **Zero ShellUI UI overlays, zero Mono runtime, zero hardcoded music-service firmware offsets.**
- **~1–1.6 s steady-state latency** with continuous proportional clock-drift control (`±1000 ppm` nominal trim) and auto-reconnect.
- **Native Windows build** (LLVM 18 + Python driver — no WSL2, Docker, or MSYS2 required).
- **License:** [GPL-3.0-or-later](LICENSE) (zero AGPL code).

> **Experimental.** Hardware-tested on **PS5 firmware `14.23`** (`ElNino` + `elfldr` port `9021`). Other firmwares are untested — run the minimal Phase 3 tone probe (`ytm-probe.elf`) first before deploying the full streaming daemon.

---

## How It Works

```text
Windows PC (WASAPI loopback, e.g. 192 kHz 8-ch -> 48 kHz 2-ch S16LE)
  └── TCP :9246 (token-authenticated, framed 8-byte header, TCP_NODELAY)
        └── PS5 external daemon: ytm-stream.elf
              ├── 4000 ms jitter buffer (1500 ms target, 1000 ms prime)
              ├── Proportional clock-drift controller + high-watermark shedding
              └── 127.0.0.1 ephemeral port (per-launch random 32-byte key)
                    └── Tiny injected SceShellUI worker: ytm_worker.elf (~7.9 KB)
                          ├── Zero file I/O, zero Mono, zero UI hooks
                          ├── 200 ms ring buffer + Q16 linear-interp resampler
                          └── sceAudioOutOpen(MAIN, 48 kHz, stereo S16, 256 frames)
```

- **Why the two-process split?** Keeping all network parsing, auth, and the large jitter buffer *outside* `SceShellUI` minimizes crash blast radius. `SceShellUI` also restricts direct `/data/` access in its sandbox, so the worker communicates strictly over `127.0.0.1` using an in-memory patched key.
- **Clean shutdown without rebooting:** Sending `shutdown` (`STOP` with `flags=1`) closes `AudioOut`, exits the worker pthread inside `SceShellUI`, and exits the daemon cleanly.

---

## Verified Scope & Explicit Limitations (v1)

- **Tested:** PS5 FW `14.23` (`ElNino` + `elfldr`), Windows 11 sender (including `192 kHz / 8-ch` Realtek loopback auto-downmix/decimation), direct Tailscale cross-network link (`~11–16 ms` RTT), audible playback on home screen and over active games, pause/resume, track skips, clean shutdown.
- **Not included in v1:**
  - Windows **system-wide** loopback (captures all desktop audio, not isolated to a single browser tab).
  - **Windows-side volume control only** (no PS5 Control Center music card integration).
  - No Rest Mode survival, no auto-start on boot, no game-audio ducking, no media-key feedback, no Linux/Android sender.
  - Native Windows builds work with LLVM 18 + `tools/build_ps5.py`, though upstream `ps5-payload-dev/sdk` primarily tests Linux/WSL.

---

## Repository Layout

```text
├── LICENSE                  # GPL-3.0-or-later
├── THIRD_PARTY_NOTICES.md   # Pinned upstream revisions & licenses
├── config.example.json      # Template (copy to gitignored config.local.json)
├── docs/architecture.md     # Locked design specification
├── ps5/
│   ├── protocol/            # Shared wire header (ytm_proto.h) & jitter buffer
│   ├── worker/              # Freestanding SceShellUI loopback audio sink (C)
│   ├── daemon/              # External TCP receiver + injector daemon (C++17)
│   ├── probe/               # Minimal 440 Hz tone probe for testing new firmwares
│   └── vendor/shellui-loader/ # GPL-3.0-or-later ptrace loader (dynamic 0f 05 scan)
├── sender/
│   ├── sender.py            # Windows WASAPI loopback sender + auto-reconnect
│   ├── audio_convert.py     # Multi-channel downmix & resampler -> 48 kHz S16LE
│   └── requirements.txt
├── tests/
│   └── host_harness.py      # Host verification (converter, 2h drift, pause, auth, reconnect)
└── tools/
    ├── build_ps5.py         # Native Windows LLVM 18 build driver
    ├── deploy_elf.py        # Generic ELF sender to elfldr (:9021)
    ├── deploy_stream.py     # Patches config.local.json in-memory into ytm-stream.elf & deploys
    └── control_stream.py    # status / reset / stop / shutdown CLI
```

---

## Building on Native Windows

Required local tools (keep them outside git, e.g. in gitignored `.local-tools\`):

1. **Python 3.12+** (invoke via `py -3.12` if another Python is earlier on `PATH`).
2. **LLVM 18.1.8** for Windows (`clang.exe`, `clang++.exe`, `ld.lld.exe`, `llvm-ar.exe`, `llvm-nm.exe`, `llvm-readelf.exe`) placed at `.local-tools\llvm-18\bin` (or set `LLVM_BIN`).
3. **`ps5-payload-dev/sdk` `v0.50`** unpacked at `.local-tools\ps5-payload-sdk` (or set `PS5_PAYLOAD_SDK`).
   - **Important for FW `14.23+`:** Release `v0.50` stops at `14.22` in `crt/kernel.c`. Place the `crt/` directory from `ps5-payload-dev/sdk` `master` (`>= dfcd88c5b30c6afd60a8ee771e46fef23e6a6aa0`) at `.local-tools\sdk-crt-master` (or set `PS5_CRT_SRC`). `tools/build_ps5.py` automatically rebuilds `crt1.o` from those sources while backing up the original `v0.50` copy.

Build both ELFs:

```powershell
py -3.12 tools/build_ps5.py
```

Outputs (gitignored):
- `build/ytm-probe.elf` — standalone 440 Hz tone probe
- `build/ytm-stream.elf` — full receiver daemon with embedded `ytm_worker.elf`

---

## Quick Start

### 1. Local Config (Never Commit)

Copy `config.example.json` to `config.local.json` and fill in:
- `ps5_host`: your PS5 LAN or Tailscale IP
- `elfldr_port`: `9021`
- `stream_port`: `9246`
- `auth_token`: random 64-character hex string (32 bytes):
  ```powershell
  py -3.12 -c "import secrets; print(secrets.token_hex(32))"
  ```
- Optional: `allowed_sender_ip` (restrict connections to one IPv4 address), `target_buffer_ms` (`1500`), `prime_buffer_ms` (`1000`), `wasapi_device_index` (`null` = auto-match default output).

### 2. Install Windows Sender Dependencies

```powershell
py -3.12 -m venv .venv
.venv\Scripts\python.exe -m pip install -r sender/requirements.txt
```

### 3. Run Local Host Test Harness

```powershell
.venv\Scripts\python.exe tests/host_harness.py
```

Verifies `AudioConverter` (`192 kHz 8-ch`, `44.1 kHz` chunked, mono clip), 2-hour `±200 ppm` clock-drift stability, 65 s pause/silence, token/format/busy/malformed-frame rejection, `RESET`/`STOP`/`SHUTDOWN`, and live sender auto-reconnect.

### 4. Deploy & Stream

1. Run your jailbreak / `elfldr` on port `9021` on the PS5.
2. *(Recommended on a new firmware)* Test the minimal tone probe first:
   ```powershell
   py -3.12 tools/deploy_elf.py build/ytm-probe.elf
   ```
   Wait for the tone on home screen and over a launched game (auto-stops after 180 s).
3. Deploy the streaming daemon (`config.local.json` is patched **in-memory** — zero secrets written to disk or PS5 storage):
   ```powershell
   py -3.12 tools/deploy_stream.py
   ```
4. Start the Windows sender:
   ```powershell
   .venv\Scripts\python.exe sender/sender.py
   ```
   Use `--list-devices` to inspect WASAPI loopback devices, or `--tone` for a 440 Hz test tone.
5. Control / clean stop (no reboot required):
   ```powershell
   py -3.12 tools/control_stream.py status
   py -3.12 tools/control_stream.py reset
   py -3.12 tools/control_stream.py stop
   py -3.12 tools/control_stream.py shutdown
   ```

---

## Security & Threat Model

- **Mandatory 32-byte shared token** checked in constant time on `HELLO` (single active sender slot).
- **Optional `allowed_sender_ip`** IPv4 allowlist in `config.local.json`.
- **No arbitrary command/file/exec surface:** protocol only accepts `PCM`, `PING`, `RESET`, and `STOP`.
- **App-layer TCP is plaintext.** Safe on a trusted home LAN or inside **Tailscale** (WireGuard-encrypted). **Never port-forward port `9246` to the public internet.**
- The injected `SceShellUI` worker listens/connects strictly on `127.0.0.1` with a fresh random per-launch key.
- **Privacy:** Never commit `config.local.json`, raw logs (`/data/ytm-stream/*.log`), `klog` dumps, IPs, MACs, console IDs, or local usernames/paths.

---

## Troubleshooting

- **Latency spikes or dropouts over Tailscale:** Run `tailscale ping -c 4 <PS5_IP>` and confirm **direct** peer connectivity (not `DERP` relay). Wired Ethernet on both endpoints is strongly recommended for long sessions.
- **High-rate / surround Windows output (e.g. `192 kHz` 7.1):** Handled automatically by `sender/audio_convert.py`; check `--list-devices` if the wrong output device is picked.
- **`ytm-stream: already running`:** Send `py -3.12 tools/control_stream.py shutdown` before re-deploying.
- **Log inspection:** Daemon logs go to `/data/ytm-stream/ytm-daemon.log` on the PS5 (never commit raw logs).
- **Crash recovery:** If `SceShellUI` ever freezes or fails during injection on an untested firmware, reboot the PS5 to return to a clean state.

---

## Credits

Built using [ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk), the GPL-3.0-or-later `shellui-loader` (derived from [ps5-payload-dev/shsrv](https://github.com/ps5-payload-dev/shsrv) and [ps5-dualsense-overlay](https://github.com/erickdavestech/ps5-dualsense-overlay)), [PyAudioWPatch](https://github.com/s0d3s/PyAudioWPatch), and [NumPy](https://numpy.org/). See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
