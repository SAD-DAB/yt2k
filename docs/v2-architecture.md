# yt2k v2 Architecture Specification (Historical — superseded by v1.0.0)

> **v1.0.0 note:** All Web UI PIN, login session, `auth_token`, `web_auth`, `tcp_auth`, and sender IP-allowlist layers below were **removed** in `v1.0.0` for zero-auth plug-and-play access on trusted LAN/Tailnet only. HTTPS/WSS (`mbedtls-3.6.8`), `http -> https` `301` redirect, `Origin`-vs-`Host` CSRF guard, internal `127.0.0.1` `ipc_key`, and 10-band EQ + custom profiles remain active.

## Objectives
1. **Payload Manager-style embedded Web UI** hosted directly by `ytm-stream.elf` over **HTTPS/WSS (`:9248`)** using a persistent on-PS5 **self-signed ECDSA P-256 certificate** (zero Chrome insecure-origin flag required).
2. **Zero-install PC live audio sender** in the browser (`getDisplayMedia` over `https://` -> WebSocket `wss://.../ws/audio`) alongside existing `sender.py` on TCP `:9246`.
3. **Zero-install PC & mobile local audio file player** (`<input type="file" accept="audio/*" multiple>` -> WebSocket) working on phone and desktop browsers.
4. **Standalone `pldmgr` launch** via `/data/ytm-stream/config.json` (`0600`) while preserving `tools/deploy_stream.py` in-memory patching.
5. **Daemon-side DSP** (`ytm_daemon.cpp`, never inside `SceShellUI`): smooth Volume (`0-150%`) + Mute, 3-band Biquad EQ (Bass / Mid / Treble, `+/-12 dB`), soft limiter, live Peak/RMS level meters.
6. **Latency presets**, **sender takeover**, **512 KB log rotation**, and **GitHub Actions CI/Releases**.
7. **Unchanged proven PS5 core:** `ps5/worker/ytm_worker.c` (`~7.9 KB`) and `ps5/vendor/shellui-loader/` stay untouched.

## Verified v2 Phase 1 Dependencies
- **TLS library:** [Mbed-TLS/mbedtls](https://github.com/Mbed-TLS/mbedtls) **`mbedtls-3.6.8`** LTS
  - Tag SHA: `80f401715ae67e45961973e01cc087ea3765f38b`
  - Tarball: `mbedtls-3.6.8.tar.bz2` (`5,558,127 B`)
  - Verified SHA-256: `bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b`
  - License: **Apache-2.0 OR GPL-2.0-or-later** (compatible with `yt2k`'s **GPL-3.0-or-later**).
  - Build: pure C compiled directly with LLVM 18 inside `tools/build_ps5.py` (no OpenSSL/Perl/ASM/CMake/make/WSL2), custom minimal `ps5/tls/yt2k_mbedtls_config.h`, `MBEDTLS_NO_PLATFORM_ENTROPY` + FreeBSD `arc4random_buf()` entropy source, non-blocking custom BIO callbacks integrated into the single-threaded `poll()` loop.
  - Note: PS5 SDK's `libSceSsl.so` is Sony's client stub (no public headers/server certgen); `mbedtls-3.6.8` is self-contained and reproducible.

## Ports & Network Surface
| Port | Protocol | Purpose | Exposure |
| :--- | :--- | :--- | :--- |
| `9246` (configurable) | TCP binary (`ytm_proto.h`) | `sender.py`, `control_stream.py`, future Android APK | Tailscale / trusted LAN only |
| `9248` (configurable) | **HTTPS + WSS** (`mbedtls-3.6.8`) | Embedded Web UI, REST JSON API, WebSocket PCM ingest | Tailscale / trusted LAN only |
| Ephemeral `127.0.0.1` | TCP loopback | Daemon <-> `ytm_worker.elf` inside `SceShellUI` | Localhost only |

**Never** port-forward `:9246` or `:9248` to the public internet.

## Config Persistence (`/data/ytm-stream/config.json`, `0600`)
- Precedence:
  1. In-memory patched `YtmDaemonConfig` (when deployed via `tools/deploy_stream.py`) overrides ports/token/allowlist/buffer defaults; merges saved DSP preferences if present.
  2. Existing `/data/ytm-stream/config.json` (enables standalone launch from Payload Manager with no PC deploy script).
  3. First-run standalone (neither exists): generates random 32-byte `auth_token` + random 8-char alphanumeric Web UI setup PIN via `arc4random_buf()`, saves `config.json` (`0600`), stores only salted SHA-256 hash of PIN, and displays the one-time setup PIN on a PS5 notification toast.
- TLS identity persisted at `/data/ytm-stream/tls-cert.pem` and `/data/ytm-stream/tls-key.pem` (`0600`), ECDSA P-256 self-signed X.509 (10-year validity, SAN includes `DNS:ps5.local` + `IP:127.0.0.1` + optional runtime host IP). Regenerable via Web UI Settings.

## Web Security Model (37-Peer Tailnet)
- `POST /api/login` (`{pin}`): constant-time salted SHA-256 verify, rate-limited (5 failures / 30 s cooldown).
- Issues random 32-byte session ID cookie: `yt2k_sid=...; HttpOnly; Secure; SameSite=Strict; Path=/`.
- All other `/api/*` endpoints and `/ws/audio` upgrade require a valid session cookie **or** `Authorization: Bearer <auth_token>`.
- `Origin` header verified against `Host` on all state-changing `POST` requests and WebSocket upgrades (CSRF defense).
- Zero file-browser, shell, or payload-execution endpoints.
- Automatic first-byte TLS sniffing (`MSG_PEEK`): plain `http://` connections on `:9248` return `301 Moved Permanently` to `https://<sanitized-host>/` (invalid `Host` -> `400 Bad Request`).
- Opt-in `"web_auth": false` in `/data/ytm-stream/config.json` (or Web UI Settings) disables the login gate when explicitly accepted by the owner; **default is `true`**. CSRF `Origin` checks remain enforced even when `web_auth` is `false`.

## DSP Chain (in `ytm_daemon.cpp`, float32, post-jitter-buffer)
1. **3-band Biquad EQ (RBJ Audio EQ Cookbook, 48 kHz stereo):**
   - Bass: Low-shelf `100 Hz`, `Q=0.707`, `-12..+12 dB`
   - Mid: Peaking `1000 Hz`, `Q=0.9`, `-12..+12 dB`
   - Treble: High-shelf `8000 Hz`, `Q=0.707`, `-12..+12 dB`
   - Exact bit-transparent bypass when all gains are `0.0 dB`.
   - Presets: `Flat (0/0/0)`, `Bass Boost (+6/0/+1)`, `Vocal (-1/+4/+2)`, `Night (-4/-1/-3)`.
2. **Volume (`0-150%`) + Mute:** Smooth linear per-sample ramp over `~10 ms` (`480` frames) — zero zipper noise.
3. **Soft Limiter:** Smooth knee / `tanh` saturation above `+/-0.92` full scale before `int16_t` clamp.
4. **Peak / RMS Meter:** L/R peak + RMS computed per chunk and reported to Web UI (~10 Hz).

## Latency Presets & Takeover
- `Low`: `target=600 ms`, `prime=550 ms`
- `Tight` *(default)*: `target=1100 ms`, `prime=1050 ms`
- `Balanced`: `target=1600 ms`, `prime=1500 ms`
- `Safe`: `target=2500 ms`, `prime=2300 ms`
- Shared single active sender slot across TCP `:9246` and WSS `:9248/ws/audio`. Authenticated `HELLO` `flags & 0x0001` or Web UI *"Take Over / Disconnect Sender"* cleanly replaces the active source.

## Browser Audio Senders
- **PC Live Capture (`https://<ps5-ip>:9248/`):** `getDisplayMedia` (echo/noise/AGC disabled) -> `AudioContext(48000)` -> `AudioWorkletNode` (with `ScriptProcessorNode` fallback) -> binary WS frames (`4096 B` = 1024 stereo S16LE frames).
- **PC & Mobile Local File Player:** `<input type="file" accept="audio/*" multiple>` -> `<audio>` + `createMediaElementSource` -> `48 kHz` S16LE WS frames (streaming playback, play/pause/seek/playlist, low mobile RAM). *Note: mobile screen-lock throttling to verify in v2 Phase 3.*

## Log Rotation & Release Hygiene
- Rotate `/data/ytm-stream/ytm-daemon.log` -> `.1` at `512 KB` (`1 MB` max).
- `.github/workflows/build-release.yml` builds `ytm-probe.elf` and `ytm-stream.elf` on Ubuntu with pinned `ps5-payload-dev/sdk` + `mbedtls-3.6.8` (SHA-256 verified) and publishes `SHA256SUMS.txt` on tagged releases.

## Separate v2.1 Track (Android APK)
- Feasibility spike first (`AudioPlaybackCapture`, Android 10+) verifying capture on user's target non-YT apps before committing to full Kotlin Foreground Service APK build.
