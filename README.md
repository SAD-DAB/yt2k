# yt2k

*(YT 2 Thousand)* — Stream live audio over LAN or Tailscale from **Windows PC** or **Android** straight to a background ELF payload on a jailbroken **PS5**, so music keeps playing while launching and playing games — **zero USB drives, zero extra hardware, zero UI overlays, zero credentials**.

- **Embedded HTTPS/WSS Web UI (`:9248`)** hosted directly on the PS5 (on-device ECDSA P-256 self-signed cert via `mbedtls-3.6.8`, automatic `http:// -> https://` `301` redirect) — Payload Manager-style control from any PC or phone browser.
- **Zero-install browser streaming:** PC live tab/system audio via `getDisplayMedia` (`AudioWorklet -> MessageChannel -> Web Worker`, no Chrome insecure-origin flags) + PC & mobile local audio file player (`<input type="file">`).
- **Portable Windows tray app (`yt2k-sender.exe`):** Single-file `.exe` with zero Python/pip/DLL setup, runs silently in the system tray (zero console window, zero Chrome throttling).
- **Native Windows CLI sender (`sender/sender.py`, TCP `:9246`):** WASAPI loopback capture (zero Chrome throttling, works headless/minimized).
- **Native Android sender (`android/`, TCP `:9246`):** Direct **Phone -> PS5** (zero PC needed, no root, no Shizuku) using `MediaProjection` + `AudioPlaybackCapture` (`USAGE_MEDIA`).
- **Daemon-side DSP** (never inside `SceShellUI`): smooth `0–150%` volume + Mute ramp, 3-band RBJ biquad EQ (`±12 dB`, presets), soft limiter (`±0.92` knee), live Peak/RMS meters, and 4 live latency presets (`Low 600` / `Tight 1100` default / `Balanced 1600` / `Safe 2500 ms`).
- **Unconditional takeover without reconnect loops:** Any new TCP or WebSocket connection cleanly ends the previous sender (`YTM_STOP_PREEMPTED=0x0002` on TCP / close code `4001` on WS) so kicked senders stop cleanly instead of fighting back.
- **Tiny proven PS5 audio core:** `ytm_worker.elf` (`~7.9 KB`) runs inside `SceShellUI` strictly over `127.0.0.1` with zero file I/O, zero Mono, and zero hardcoded music-service offsets.
- **Standalone `pldmgr` launch** via `/data/ytm-stream/config.json` (`0600`) or in-memory patching via `tools/deploy_stream.py`.
- **Cross-platform builds & CI:** Native Windows or Linux LLVM 18 for PS5 ELFs + portable JDK 17 / Gradle `8.14.9` for Android APK (no WSL2, Docker, MSYS2, or Android Studio required).
- **License:** [GPL-3.0-or-later](LICENSE) (zero AGPL code).

> **Experimental.** Hardware-tested on **PS5 firmware `14.23`** (`ElNino` + `elfldr` port `9021`). Other firmwares are untested — run `ytm-probe.elf` first on any new firmware.

---

## How It Works

```text
Senders (single active slot — latest connection cleanly ends the previous sender):
  ├── PC / Phone Browser ── HTTPS/WSS :9248 (mbedTLS 3.6.8, ECDSA P-256 self-signed)
  │     ├── PC Live Capture: getDisplayMedia() -> AudioWorklet -> Web Worker -> WS
  │     └── Local File Player (PC & Mobile): <input type="file"> -> <audio> -> WS
  ├── Windows sender.py  ── TCP :9246 (WASAPI loopback, 8-byte header, TCP_NODELAY)
  └── Android APK        ── TCP :9246 (MediaProjection + AudioPlaybackCapture, no PC)
                              │
                              ▼
PS5 external daemon: ytm-stream.elf
  ├── /data/ytm-stream/config.json (0600), tls-{cert,key}.pem (0600), 512 KB rotating log (0600)
  ├── 4000 ms jitter buffer (default Tight 1100 ms / 1050 ms prime) + ±1200 ppm drift trim
  ├── Float32 DSP: 3-band EQ, 0–150% volume/mute ramp, ±0.92 soft limiter, Peak/RMS meters
  └── 127.0.0.1 ephemeral port (per-launch random 32-byte key)
        └── Tiny injected SceShellUI worker: ytm_worker.elf (~7.9 KB)
              ├── Zero file I/O, zero Mono, zero UI hooks
              ├── 200 ms ring buffer + Q16 linear-interp resampler
              └── sceAudioOutOpen(MAIN, 48 kHz, stereo S16, 256 frames)
```

---

## Verified Scope & Known Limits

- **PS5 FW `14.23` (`ElNino` + `elfldr`):**
  - `ytm-probe.elf` (440 Hz tone) audible on home screen and over active games, clean auto-exit.
  - v1 `ytm-stream.elf` + Windows `sender.py`: `15m 16s` continuous cross-network Tailscale run (`171,760` grains, `0` underruns/overflows/slips, real `-168 ppm` drift locked cleanly).
  - v2 `ytm-stream.elf`: standalone `0600` config + ECDSA P-256 cert persistence, `http -> https` `301` redirect, PIN login / `HttpOnly; Secure; SameSite=Strict` cookie / Bearer auth / CSRF `403`, opt-in `"web_auth": false` & `"tcp_auth": false`, DSP/EQ/latency presets, live WSS playback, all 4 unconditional takeover paths (`TCP <-> TCP`, `TCP <-> WS`, `WS <-> WS`, `YTM_STOP_PREEMPTED` + WS `4001`), and clean shutdown without reboot.
- **Android APK (`dev.yt2k.sender`, `minSdk=29`, `targetSdk=35`):**
  - **Confirmed working:** **Redmi Note 14 (HyperOS)** streaming **YouTube ReVanced** directly Phone -> PS5 with zero PC needed.
  - *Untested / OS-limited:* Stock YouTube & YT Music are expected to allow `AudioPlaybackCapture` (verify on your device). Stock **Spotify** often blocks `AudioPlaybackCapture` (`ALLOW_CAPTURE_BY_NONE` -> silence); a Shizuku `REMOTE_SUBMIX` upgrade is deferred out of v2.1.
- **PC Browser Live (`getDisplayMedia`):**
  - Works cleanly while Chrome stays open or **windowed with a small strip/corner of the Chrome window visible on screen** (so Windows doesn't mark it fully occluded or minimized).
  - **Known Chrome limit:** Minimizing Chrome to the taskbar on Windows throttles silent `AudioContext` capture (causing periodic underruns). If `Alt+Tab` alone still throttles, keep Chrome windowed with a tiny slice of the tab visible at the edge of your screen — or run `sender/sender.py` for headless/minimized PC capture.
- **Other limits:**
  - Extended 2-hour gameplay soak has not been run yet (v1 verified `15m 16s`).
  - Mobile browsers (Android Chrome/Firefox, iOS Safari) do not support `getDisplayMedia()` internal audio capture — use the Android APK for live app capture or the **Local Audio Files** tab for MP3/FLAC/M4A files.
  - No Rest Mode survival, auto-start on boot, game-audio ducking, PS5 Control Center card, or remote media-key feedback.

---

## Repository Layout

```text
├── .github/workflows/build-release.yml # Ubuntu CI: PS5 ELFs + Android APK + SHA256SUMS.txt
├── LICENSE                             # GPL-3.0-or-later
├── THIRD_PARTY_NOTICES.md              # Pinned upstream revisions, SHA-256s & licenses
├── config.example.json                 # Template (copy to gitignored config.local.json)
├── docs/
│   ├── architecture.md                 # v1 locked specification
│   ├── v2-architecture.md              # v2 HTTPS/WSS + DSP specification
│   └── android-architecture.md         # v2.1 Android APK specification
├── ps5/
│   ├── protocol/                       # Shared wire header (ytm_proto.h) & jitter buffer
│   ├── dsp/                            # Float32 RBJ biquad EQ, gain ramp, limiter, meters
│   ├── tls/                            # mbedTLS 3.6.8 config & ECDSA P-256 cert manager
│   ├── web/                            # HTTPS/1.1 + WS server (ytm_web.h) & SPA (index.html)
│   ├── worker/                         # Freestanding SceShellUI loopback audio sink (C)
│   ├── daemon/                         # External receiver daemon + config.json store (C++17)
│   ├── probe/                          # Minimal 440 Hz tone probe for new firmwares
│   └── vendor/shellui-loader/          # GPL-3.0-or-later ptrace loader (dynamic 0f 05 scan)
├── android/                            # Native Kotlin Android sender (AudioPlaybackCapture)
├── sender/
│   ├── sender.py                       # Windows WASAPI loopback sender + auto-reconnect
│   ├── audio_convert.py                # Multi-channel downmix & resampler -> 48 kHz S16LE
│   └── requirements.txt
├── tests/
│   ├── host_harness.py                 # Host tests (converter, DSP, drift, auth, host guard)
│   └── mock_ps5_receiver.py            # Local TCP :9246 test sink + optional WAV recording
└── tools/
    ├── build_ps5.py                    # Cross-platform LLVM 18 build driver (Windows & Linux)
    ├── build_android.py                # Portable JDK 17 / SDK / Gradle Android APK builder
    ├── deploy_elf.py                   # Generic ELF sender to elfldr (:9021)
    ├── deploy_stream.py                # Patches config.local.json in-memory & deploys
    └── control_stream.py               # status / reset / stop / shutdown CLI
```

---

## Building

### PS5 ELFs (Windows & Linux)
Keep tools outside git (e.g. `.local-tools/` or set `PS5_TOOLS_ROOT`):
1. **Python 3.12+** (`py -3.12` on Windows).
2. **LLVM 18** (`clang`, `clang++`, `ld.lld`, `llvm-ar`, `llvm-nm`, `llvm-readelf`) at `.local-tools/llvm-18/bin` (or `LLVM_BIN` / Linux `clang-18 lld-18 llvm-18`).
3. **`ps5-payload-dev/sdk` `v0.50`** (`ps5-payload-sdk.zip`, SHA-256 `2993a69e52fea04a32bf1753318fc60b3f918ab635bdf946870e7d1849557bb2`) at `.local-tools/ps5-payload-sdk`.
   - **Required for FW `14.23+`:** Place `crt/` from `ps5-payload-dev/sdk` commit `dfcd88c5b30c6afd60a8ee771e46fef23e6a6aa0` at `.local-tools/sdk-crt-master` (or set `PS5_CRT_SRC`).
4. **`mbedtls-3.6.8`** (`mbedtls-3.6.8.tar.bz2`, SHA-256 `bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b`) at `.local-tools/mbedtls-3.6.8` (or `MBEDTLS_DIR`).

```powershell
py -3.12 tools/build_ps5.py     # Linux: python3 tools/build_ps5.py
```

Outputs (gitignored): `build/ytm-probe.elf` and `build/ytm-stream.elf`.

### Portable Windows Tray EXE
```powershell
.venv\Scripts\python.exe -m pip install -r sender/requirements-tray.txt
.venv\Scripts\python.exe tools/build_win_exe.py
```
Output (gitignored): `dist/yt2k-sender.exe`.

### Android APK (Portable, No Android Studio)
Place Temurin JDK 17 at `.local-tools/jdk-17`, Android SDK (`platform-tools`, `platforms;android-35`, `build-tools;35.0.0`) at `.local-tools/android-sdk`, and run:

```powershell
py -3.12 tools/build_android.py debug
```

Output (gitignored): `android/app/build/outputs/apk/debug/app-debug.apk` (also published in GitHub Releases as `yt2k-android-debug.apk`, debug-signed).

---

## Quick Start

### 1. PS5 (`pldmgr` Standalone)
1. Launch `ytm-stream.elf` from Payload Manager (or `tools/deploy_elf.py build/ytm-stream.elf`).
2. First run creates `/data/ytm-stream/` files (`0600`): `config.json` (random 32-byte token, salted SHA-256 PIN hash, `"web_auth": true`, `"tcp_auth": true`), `setup-pin.txt` (also shown in a PS5 toast), and `tls-{cert,key}.pem` (ECDSA P-256).
3. Open `https://<PS5_IP>:9248/` (`<PS5_IP>:9248` redirects `301` to `https://`), accept the one-time self-signed certificate warning, enter the setup PIN, and customize it in **Settings**.

### 2. PC Browser (Zero Install)
- **PC Live Audio** (Chrome/Edge): click **Share Tab / System Audio** -> check **Also share audio**. Do not minimize Chrome — if hiding it behind another window still stutters, keep Chrome windowed with a small strip of the window visible at the edge of your screen (or use `sender/sender.py`).
- **Local Audio Files** (PC & Phone): pick audio file(s) and press Play.

### 3. Android APK (Direct Phone -> PS5, No PC)
1. Install `yt2k-android-debug.apk` (enable **Install via USB** on Xiaomi/HyperOS if using `adb install -r`).
2. Enter **PS5 IP**, TCP port `9246`, Web port `9248`, and the 64-hex `auth_token` from `/data/ytm-stream/config.json` *(leave blank only if you set `"tcp_auth": false`)*.
3. **HyperOS / battery tip:** App Info -> Battery saver -> **No restrictions** (and lock `yt2k` in Recents).
4. Tap **Start Streaming** -> open YouTube ReVanced (or test YouTube / YT Music). Use **Open Web UI** for live Volume, Mute, 3-band EQ, and Latency presets.

### 4. Portable Windows Tray App (`yt2k-sender.exe`, Best for Background PC)
Download `yt2k-sender.exe` from GitHub Releases (single portable file — no Python or pip needed; unsigned PyInstaller EXEs may show a Windows SmartScreen *"More info -> Run anyway"* prompt).
- Double-click to run silently in the **system tray** (zero terminal window, zero Chrome minimize throttling).
- Settings save to `yt2k-sender.json` next to the `.exe` (or `%APPDATA%\yt2k\config.json` if the folder is read-only).
- Leave **TCP Auth Token** blank if you enabled `"tcp_auth": false` on the PS5; otherwise paste the 64-hex token from `/data/ytm-stream/config.json`.
- Right-click tray icon for **Start / Stop / Flush / Open Web UI / Settings / Exit**. Automatically stops cleanly when another device takes over.

### 5. Windows CLI Sender (`sender.py`)
```powershell
Copy-Item config.example.json config.local.json   # edit ps5_host + 64-hex auth_token
py -3.12 -m venv .venv
.venv\Scripts\python.exe -m pip install -r sender/requirements.txt
.venv\Scripts\python.exe tests/host_harness.py
py -3.12 tools/deploy_stream.py                   # optional: patches config.local.json in-memory
.venv\Scripts\python.exe sender/sender.py
```
Control / clean stop: `py -3.12 tools/control_stream.py status|reset|stop|shutdown`.

---

## Security & Threat Model

- **Defaults are locked ON:** Both `"web_auth": true` (`:9248`) and `"tcp_auth": true` (`:9246`) default to **enabled** on first run.
- **HTTPS/WSS (`:9248`):** TLS 1.2 (`ECDHE-ECDSA-AES128/256-GCM`), security headers (`nosniff`, `DENY`, `no-referrer`, `no-store`), `Origin`-vs-`Host` CSRF checks on every `POST` and WS upgrade, 5-fail / 30 s login lockout (`429`), `HttpOnly; Secure; SameSite=Strict` cookies, strict frame bounds, zero shell/file/exec endpoints.
- **Opt-in open modes (`"web_auth": false`, `"tcp_auth": false`):** Only disable in `/data/ytm-stream/config.json` (or Web UI Settings) if you explicitly accept that every device on your LAN or Tailnet gets full playback/volume/settings/shutdown control. CSRF `Origin` checks remain active.
- **TCP (`:9246`):** Plaintext app-layer protocol — safe only on a trusted home LAN or inside **Tailscale**. **Never port-forward `:9246` or `:9248` to the public internet.**
- **Android token storage:** Stored in `MODE_PRIVATE` `SharedPreferences` with `android:allowBackup="false"`.
- **On-PS5 storage:** All `/data/ytm-stream/` daemon files are created `0600`. Never commit `config.local.json`, raw logs, `klog` dumps, IPs, MACs, console IDs, PINs, tokens, keystores, or local usernames/paths.

---

## Troubleshooting

- **Chrome live capture speeds up/cuts when minimized:** Don't minimize Chrome to the taskbar — keep it windowed with a small strip of the tab visible at the edge of your screen (so Windows doesn't treat it as occluded), or use `sender/sender.py`.
- **`ERR_EMPTY_RESPONSE` on `:9248`:** Older builds rejected plain `http://`. Current builds auto-redirect `http://` -> `https://` (`301`).
- **Android captures silence:** Verify the target app allows `AudioPlaybackCapture` (test with Android's built-in Screen Recorder -> Internal Audio); on Android 15+, try Developer Options -> **Disable screen share protection**.
- **Tailscale jitter/drops:** Confirm **direct** peer link (`tailscale ping -c 4 <PS5_IP>`, not `DERP` relay).
- **`yt2k: already running`:** Send **Shutdown Daemon** in Web UI or `py -3.12 tools/control_stream.py shutdown`.
- **Crash recovery:** Reboot the PS5 if `SceShellUI` ever freezes on an untested firmware.

---

## Credits

Built using [ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk), [Mbed-TLS/mbedtls](https://github.com/Mbed-TLS/mbedtls), the GPL-3.0-or-later `shellui-loader` (derived from [ps5-payload-dev/shsrv](https://github.com/ps5-payload-dev/shsrv) and [ps5-dualsense-overlay](https://github.com/erickdavestech/ps5-dualsense-overlay)), [PyAudioWPatch](https://github.com/s0d3s/PyAudioWPatch), [NumPy](https://numpy.org/), and AndroidX / Kotlin / Gradle / Temurin JDK. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
