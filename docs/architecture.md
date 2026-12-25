# Architecture Specification (Locked — Phase 2)

## Goal
Capture live system audio (e.g., YouTube Music in a native browser/app) on a Windows PC and stream it over LAN / Tailscale to a background ELF payload on a jailbroken PS5 (firmware `14.23`, `ElNino` + `elfldr`) so audio stays audible while launching and playing games — **zero USB drives, zero extra hardware, zero credentials/cookies**.

## Locked Design (Option A)

### 1. PS5 Process Split (Blast-Radius Containment)
- **External Receiver Daemon ELF (C):**
  - Owns the TCP listener (`stream_port`, default `9246`), constant-time token check, single active sender slot, `4000 ms` jitter buffer (`1500 ms` target, `1000 ms` prime), telemetry, and `RESET` / `STOP` state machine.
  - Never exposes or parses untrusted network traffic inside `SceShellUI`.
  - Uses a single-instance lockfile and checks `SceShellUI` PID + start epoch so re-launches cannot double-inject.
- **Minimal Injected `SceShellUI` Worker (C, no Mono, no UI hooks):**
  - Injected via `ptrace` using dynamic NID/symbol lookup (`kernel_dynlib_handle` / `kernel_dynlib_dlsym` / `kernel_dynlib_resolve`) and dynamic `0f 05` syscall scanning in the `getpid` stub.
  - Connects **only to `127.0.0.1`** with a fresh per-launch random IPC key.
  - Holds a tiny `~200 ms` stereo ring buffer with gentle Q16 linear-interpolation drift resampling (`±0.1%` / `±1000 ppm` nominal trim).
  - Opens `sceAudioOutOpen(0xff, 0, 0, 256, 48000, 1)` (MAIN bus, 48 kHz stereo S16, 256-frame grain) and pumps `sceAudioOutOutput`.
  - Closes `AudioOut` and exits its thread cleanly on `STOP` or daemon disconnect.

### 2. Audio Format & Wire Protocol
- **Format:** Uncompressed `48000 Hz`, `2 ch`, signed 16-bit LE interleaved PCM (`192,000 B/s` / `1.536 Mbit/s` raw).
- **Transport:** Single TCP port (default `9246`), `TCP_NODELAY`.
- **8-byte LE header:** `magic ('Y', u8) | type (u8) | flags (u16) | length (u32)`, max payload `16384 B`.
- **Messages:**
  - `0x01 HELLO` (C→S): protocol version (`1`), sample rate, channels, format, 32-byte shared token.
  - `0x02 ACK` (S→C): version (`1`), status, worker state.
  - `0x03 PCM` (C→S): interleaved S16LE stereo PCM (`length % 4 == 0`).
  - `0x04 PING` / `0x05 PONG`: keepalive (`1 s` interval, `~5 s` dead-peer timeout).
  - `0x06 STATS` (S→C, every `5 s`): queued ms, underruns, overflows, slipped frames, ratio, worker state.
  - `0x07 RESET` (C→S): flush jitter buffer & drift state without closing `AudioOut`.
  - `0x08 STOP` (C→S): flag `0` = stop stream (stay listening); flag `1` = full clean shutdown (close `AudioOut`, exit worker & daemon).

### 3. Timing, Drift, Silence & Underrun Policy
- Target steady-state latency: `~1.2–1.7 s` (ceiling `<= 2–5 s`).
- Clock drift handled by Q16 linear resampler inside the worker (`±1000 ppm` nominal) plus daemon high-watermark drain (`target + 1000 ms`, preferring silent frames first).
- Sender transmits real-time-paced zero PCM during pauses (avoiding WASAPI idle stalls) and outputs zeros with a short `2 ms` linear fade-out/in on underrun.

### 4. Windows Sender & Volume Control
- Python `3.12` (`py -3.12`) with system-wide Windows WASAPI loopback (`PyAudioWPatch`, verified in Phase 4).
- Auto-resamples/downmixes if the default output endpoint is not `48 kHz` stereo.
- Auto-reconnect with exponential backoff (`0.5 s → 1 s → 2 s → 5 s max`).
- Volume control in v1 is **Windows-side only** (no PS5 Control Center music-card integration).

### 5. Threat Model
- Mandatory 32-byte random shared token in `HELLO` (constant-time comparison).
- Single active sender slot; optional `allowed_sender_ip` allowlist.
- Zero shell/file/payload-execution commands over the streaming port.
- App-layer TCP is plaintext: safe over Tailscale (WireGuard) or trusted home LAN; **never** port-forward to the public internet.

### 6. Native Windows Build & License
- **License:** `GPL-3.0-or-later` (zero AGPL code).
- **Toolchain:** Native Windows LLVM `18.1.8` (`clang`, `ld.lld`, `llvm-ar`), `ps5-payload-dev/sdk` `v0.50` base + `crt1.o` rebuilt from `master` (`dfcd88c5b30c6afd60a8ee771e46fef23e6a6aa0`, adding `14.23`/`14.40`/`14.42` offsets and `kernel_procio`/`rtld` fixes), driven by `tools/build_ps5.py` (no WSL2, Docker, MSYS2, or `make`).

### 7. Explicit Verification Gates
- **Phase 3 (current):** Minimal `SceShellUI` 440 Hz tone probe proves audio stays audible *over a launched game* on `14.23`, logs cleanly, and exits/stops without rebooting the PS5.
- **Phase 4:** Full daemon + worker + Windows WASAPI sender passing local host harness (start, pause, resume, skip, drop/reconnect, drift, stop/reset) and live PS5 gameplay test.
- **Phase 5:** 1–2 hour continuous gameplay soak + privacy/license audit.
