# yt2k

*(YT 2 Thousand)* — Stream live audio over LAN or Tailscale from **Windows PC** or **Android** straight to a background ELF payload on a jailbroken **PS5**, so music keeps playing while launching and playing games — **zero USB drives, zero extra hardware, zero UI overlays, zero credentials**.

> **Experimental.** Hardware-tested on **PS5 firmware `14.23`** (`ElNino` + `elfldr` port `9021`). Other firmwares are untested — run `ytm-probe.elf` first on any new firmware.

---

## Features

- **Background PS5 Audio (Zero USB, Zero Extra Hardware):** Keeps streaming over active games via a tiny `~7.9 KB` `SceShellUI` loopback worker (`ytm_worker.elf`) with zero file I/O, zero Mono, and zero hardcoded music-service offsets.
- **Embedded HTTPS/WSS Web UI (`:9248`):** Payload Manager-style dashboard hosted directly on the PS5 using an on-device self-signed ECDSA P-256 cert (`mbedtls-3.6.8`) with automatic `http:// -> https://` `301` redirects.
- **Live Daemon-Side DSP (never inside `SceShellUI`):** Smooth `0–150%` volume slider + one-tap volume pills (`25 / 50 / 75 / 100 / 125 / 150%` + `Mute`), **10-band ISO graphic EQ** (`31 Hz–16 kHz`, `±12 dB`) with live frequency-response curve preview, 7 built-in presets, **custom EQ profiles saved on PS5** (`/data/ytm-stream/eq-profiles.json`, synced across PC & phone), soft limiter (`±0.92` knee), live L/R Peak/RMS meters, and 4 live latency presets (`Low 600` / `Tight 1100` default / `Balanced 1600` / `Safe 2500 ms`).
- **3 Ways to Send Audio (PC + Android + Browser):**
  - **Portable Windows Tray App (`yt2k-sender.exe`):** Single-file `.exe` with zero Python/pip/DLL requirements, runs silently in the system tray (no terminal window, zero Chrome throttling).
  - **Zero-Install Browser Streaming:** PC live tab/system audio via `getDisplayMedia` (`AudioWorklet -> MessageChannel -> Web Worker`, zero Chrome flags) + PC & mobile local audio file player (`<input type="file">`).
  - **Native Android App (`yt2k-android-debug.apk`):** Direct **Phone -> PS5** (no PC required, no root, no Shizuku) using `MediaProjection` + `AudioPlaybackCapture` (`USAGE_MEDIA`).
- **Windows CLI Sender (`sender/sender.py`):** Scriptable WASAPI loopback sender with auto-reconnect and `192 kHz` 8-ch downmix/resampling.
- **PC Discord / Voice Call Audio (One-Way, Bonus Use):** Because Windows WASAPI loopback captures all system output, you can also hear Discord or web calls over PS5 games *(use the `Low ~0.6 s` preset + a headset/push-to-talk to avoid echo; PC mic stays on PC; Android phone/VoIP calls are blocked by Android OS policy)*.
- **Unconditional Takeover (Zero Reconnect Loops):** Any new TCP or WebSocket connection cleanly ends the previous sender (`YTM_STOP_PREEMPTED=0x0002` on TCP / WS close code `4001`) so kicked senders stop cleanly instead of fighting back.
- **Standalone `pldmgr` Launch:** Auto-creates `/data/ytm-stream/config.json` (`0600`), TLS cert (`0600`), and 512 KB rotating logs (`0600`) — no PC deploy script required.
- **Secure Defaults + Opt-In Open Mode:** Both Web UI login (`"web_auth": true`) and TCP token auth (`"tcp_auth": true`) are **ON by default**; owners on private networks can opt out per flag.
- **Clock-Drift Control:** `4000 ms` jitter buffer with proportional Q16 trim clamped to `±1200 ppm` (`±0.12%`) to absorb PC/phone-to-PS5 clock skew without audible pitch warping.
- **Cross-Platform Builds & CI:** Reproducible GitHub Actions releases publishing `ytm-stream.elf`, `ytm-probe.elf`, `yt2k-android-debug.apk`, `yt2k-sender.exe`, and `SHA256SUMS.txt`.
- **License:** [GPL-3.0-or-later](LICENSE) (zero AGPL code).

---

## Compatibility

| Platform | Tested & Verified | Theoretically Supported (Untested) | Not Supported |
| :--- | :--- | :--- | :--- |
| **PS5** | **FW `14.23`** (`ElNino` + `elfldr` `:9021`) | Jailbroken **`1.00`–`14.42`** (74 builds in pinned `crt/kernel.c` @ `dfcd88c5b3`, dynamic `0f 05` scan & dynamic symbols — run `ytm-probe.elf` first) | **`> 14.42`** or unlisted sub-versions (needs newer SDK `crt/` offsets + rebuild) |
| **Windows PC** | **Windows 11 x64** (`sender.py` live, Chrome/Edge, `yt2k-sender.exe` self-test) | Windows 10 x64 (WASAPI loopback + Chromium browsers) | 32-bit Windows |
| **Android** | **Redmi Note 14 (HyperOS)** + **YouTube ReVanced** (direct Phone -> PS5) | **Android 10–16** (`minSdk=29`, `targetSdk=35`) for apps allowing `AudioPlaybackCapture` (e.g. typically YouTube / YT Music) | Apps blocking `AudioPlaybackCapture` (often stock **Spotify** -> silence); mobile browsers for live app capture (local files only) |

---

## How It Works

```text
Senders (single active slot — latest connection cleanly ends the previous sender):
  ├── Windows Tray / CLI ── TCP :9246 (WASAPI loopback, 8-byte header, TCP_NODELAY)
  ├── Android APK        ── TCP :9246 (MediaProjection + AudioPlaybackCapture, no PC)
  └── PC / Phone Browser ── HTTPS/WSS :9248 (mbedTLS 3.6.8, ECDSA P-256 self-signed)
        ├── PC Live Capture: getDisplayMedia() -> AudioWorklet -> Web Worker -> WS
        └── Local File Player (PC & Mobile): <input type="file"> -> <audio> -> WS
                              │
                              ▼
PS5 external daemon: ytm-stream.elf
  ├── /data/ytm-stream/config.json (0600), tls-{cert,key}.pem (0600), 512 KB rotating log (0600)
  ├── 4000 ms jitter buffer (default Tight 1100 ms / 1050 ms prime) + ±1200 ppm drift trim
  ├── Float32 DSP: 10-band EQ + custom profiles, 0–150% volume/pills/mute, ±0.92 limiter, meters
  └── 127.0.0.1 ephemeral port (per-launch random 32-byte key)
        └── Tiny injected SceShellUI worker: ytm_worker.elf (~7.9 KB)
              ├── Zero file I/O, zero Mono, zero UI hooks
              ├── 200 ms ring buffer + Q16 linear-interp resampler
              └── sceAudioOutOpen(MAIN, 48 kHz, stereo S16, 256 frames)
```

---

## Setup (One-Time)

Download the latest release assets from [Releases](https://github.com/SAD-DAB/yt2k/releases).

### 1. PS5 (`pldmgr` Standalone)
1. *(New firmware recommended)* Send `ytm-probe.elf` first to verify background tone playback over a game (auto-exits in 180 s).
2. Copy `ytm-stream.elf` into Payload Manager (or send via `tools/deploy_elf.py build/ytm-stream.elf`) and launch it.
3. First run creates `/data/ytm-stream/` files (`0600`):
   - `config.json` (random 32-byte `auth_token`, salted SHA-256 hash of setup PIN, `"web_auth": true`, `"tcp_auth": true`)
   - `setup-pin.txt` (one-time plaintext setup PIN, also shown in a PS5 toast; deleted when you change your PIN)
   - `tls-cert.pem` & `tls-key.pem` (self-signed ECDSA P-256 cert)
4. Open `https://<PS5_IP>:9248/` (`<PS5_IP>:9248` redirects `301` to `https://`), accept the one-time self-signed certificate warning, enter the setup PIN, and set your own PIN in **Settings**.
   - Grab the 64-hex `auth_token` from `/data/ytm-stream/config.json` via FTP if connecting the Windows tray app, CLI sender, or Android APK (leave blank only if you explicitly set `"tcp_auth": false`).

### 2. Portable Windows Tray App (`yt2k-sender.exe`)
1. Download `yt2k-sender.exe` (single portable file — no Python, pip, or DLLs required; unsigned PyInstaller EXEs may trigger a Windows SmartScreen *"More info -> Run anyway"* prompt).
2. Put it anywhere writable (settings save to `yt2k-sender.json` next to the `.exe`, falling back to `%APPDATA%\yt2k\config.json` if the folder is read-only).
3. Double-click `yt2k-sender.exe`. On first run, the Settings window opens — enter your **PS5 IP**, keep TCP port `9246` / Web port `9248`, paste your 64-hex **Auth Token** *(or leave blank if `"tcp_auth": false`)*, optionally pick a specific WASAPI output device, and click **Save & Connect**.

### 3. Android App (`yt2k-android-debug.apk`, Direct Phone -> PS5)
1. Install `yt2k-android-debug.apk` (debug-signed; on Xiaomi/HyperOS enable **Install via USB** if installing via `adb install -r`).
2. **Important for background playback (HyperOS / battery saver):** Open App Info -> Battery saver -> **No restrictions**, and lock `yt2k` in Recents so Android doesn't kill the stream when the screen turns off.
3. Open `yt2k`, enter your **PS5 IP**, TCP port `9246`, Web port `9248`, and your 64-hex **Auth Token** *(leave blank only if `"tcp_auth": false`)*.

### 4. Windows CLI Sender (Optional Alternative to `.exe`)
```powershell
Copy-Item config.example.json config.local.json   # edit ps5_host + 64-hex auth_token
py -3.12 -m venv .venv
.venv\Scripts\python.exe -m pip install -r sender/requirements.txt
.venv\Scripts\python.exe tests/host_harness.py
```

---

## How to Use

### Option A — Portable Windows Tray App (`yt2k-sender.exe`) *(Best for PC)*
> **Important:** Make sure to **completely close the PC browser streaming method** (click **Stop Sharing** and close that `yt2k` streaming tab) **before** starting the stream in `yt2k-sender.exe` so the browser capture isn't still running or competing for the PS5 stream slot.

- Launch `yt2k-sender.exe` (it sits silently in your system tray).
- Play any audio on Windows (YouTube Music, browser, Spotify desktop, etc.) — it streams cleanly even with all windows minimized.
- Right-click the tray icon to:
  - View live status (`buf ms`, `ppm` drift, `und` underruns)
  - **Start / Stop Streaming** or **Flush / Reset**
  - **Open Web UI** (live Volume/pills, 10-band EQ + custom profiles, Latency presets)
  - **Settings…** or **Exit** (cleanly stops streaming without shutting down the PS5 daemon)

### Option B — PC Browser Live Audio (Zero Install)
- Open `https://<PS5_IP>:9248/` in Chrome or Edge.
- Under **PC Live Audio**, click **Share Tab / System Audio** and check **Also share audio**.
- **Do not minimize Chrome to the taskbar** — Windows/Chrome throttles minimized silent tabs. Keep Chrome windowed with a small strip of the window visible at the edge of your screen (or use `yt2k-sender.exe` instead).

### Option C — Android App (Direct Phone -> PS5, No PC)
- Open `yt2k` on your phone, tap **Start Streaming**, approve the permissions + screen/audio capture prompt, then play **YouTube ReVanced** (or test stock YouTube / YT Music).
- Tap **Open Web UI** inside the app for live Volume/pills, 10-band EQ + custom profiles, and Latency presets.
- Stop anytime from the app or the persistent notification **Stop** button.

### Option D — Local Audio Files (PC & Phone Browser)
- Open `https://<PS5_IP>:9248/` -> **Local Audio Files**, pick MP3/FLAC/M4A file(s), and press Play (supports skip, pause, seek, playlist).

### Option E — Windows CLI Sender
```powershell
py -3.12 tools/deploy_stream.py      # optional: patches config.local.json in-memory
.venv\Scripts\python.exe sender/sender.py
py -3.12 tools/control_stream.py status|reset|stop|shutdown
```

### Switching Between Devices (Takeover)
- Starting a stream on another device (PC <-> Android <-> Browser) **automatically ends the previous sender** cleanly — no manual stop needed (the kicked sender receives `PREEMPTED` / WS `4001` and stops without fighting back).
- For the Windows tray app, still close the **PC browser streaming tab** first (see note under Option A) so you don't run two captures from the same PC.

---

## Verified Scope & Known Limits

- **PS5 FW `14.23` (`ElNino` + `elfldr`):**
  - `ytm-probe.elf` (440 Hz tone) audible on home screen and over active games, clean auto-exit.
  - v1 `ytm-stream.elf` + Windows `sender.py`: `15m 16s` continuous cross-network Tailscale run (`171,760` grains, `0` underruns/overflows/slips, real `-168 ppm` drift locked cleanly).
  - v2 `ytm-stream.elf`: standalone `0600` config + ECDSA P-256 cert persistence, `http -> https` `301` redirect, PIN login / `HttpOnly; Secure; SameSite=Strict` cookie / Bearer auth / CSRF `403`, opt-in `"web_auth": false` & `"tcp_auth": false`, DSP/EQ/latency presets, live WSS playback, all 4 unconditional takeover paths (`TCP <-> TCP`, `TCP <-> WS`, `WS <-> WS`, `YTM_STOP_PREEMPTED` + WS `4001`), and clean shutdown without reboot.
- **Android APK (`dev.yt2k.sender`, `minSdk=29`, `targetSdk=35`):**
  - **Confirmed working:** **Redmi Note 14 (HyperOS)** streaming **YouTube ReVanced** directly Phone -> PS5 with zero PC needed.
  - *Untested / OS-limited:* Stock YouTube & YT Music are expected to allow `AudioPlaybackCapture` (verify on your device). Stock **Spotify** often blocks `AudioPlaybackCapture` (`ALLOW_CAPTURE_BY_NONE` -> silence); a Shizuku `REMOTE_SUBMIX` upgrade is deferred out of scope.
- **PC Browser Live (`getDisplayMedia`):**
  - Works cleanly while Chrome stays open or **windowed with a small strip of the window visible on screen**. Taskbar-minimized Chrome throttles silent `AudioContext` capture on Windows — use `yt2k-sender.exe` for headless/minimized PC capture.
- **Other limits:**
  - Mobile browsers (Android Chrome/Firefox, iOS Safari) do not support `getDisplayMedia()` internal audio capture — use the Android APK for live app capture or the **Local Audio Files** tab for local files.

---

## Repository Layout

```text
├── .github/workflows/build-release.yml # CI: PS5 ELFs + Android APK + Windows EXE + SHA256SUMS.txt
├── LICENSE                             # GPL-3.0-or-later
├── THIRD_PARTY_NOTICES.md              # Pinned upstream revisions, SHA-256s & licenses
├── config.example.json                 # Template (copy to gitignored config.local.json)
├── docs/
│   ├── architecture.md                 # v1 locked specification
│   ├── v2-architecture.md              # v2 HTTPS/WSS + DSP specification
│   └── android-architecture.md         # v2.1 Android APK specification
├── ps5/
│   ├── protocol/                       # Shared wire header (ytm_proto.h) & jitter buffer
│   ├── dsp/                            # Float32 10-band RBJ biquad EQ, gain ramp, limiter, meters
│   ├── tls/                            # mbedTLS 3.6.8 config & ECDSA P-256 cert manager
│   ├── web/                            # HTTPS/1.1 + WS server (ytm_web.h) & SPA (index.html)
│   ├── worker/                         # Freestanding SceShellUI loopback audio sink (C)
│   ├── daemon/                         # External receiver daemon + config.json store (C++17)
│   ├── probe/                          # Minimal 440 Hz tone probe for new firmwares
│   └── vendor/shellui-loader/          # GPL-3.0-or-later ptrace loader (dynamic 0f 05 scan)
├── android/                            # Native Kotlin Android sender (AudioPlaybackCapture)
├── sender/
│   ├── tray_app.py                     # Windows system-tray wrapper (pystray + Pillow + tkinter)
│   ├── sender.py                       # Windows WASAPI loopback sender + auto-reconnect
│   ├── audio_convert.py                # Multi-channel downmix & resampler -> 48 kHz S16LE
│   ├── requirements.txt
│   └── requirements-tray.txt
├── tests/
│   ├── host_harness.py                 # Host tests (converter, DSP, drift, auth, host guard)
│   └── mock_ps5_receiver.py            # Local TCP :9246 test sink + optional WAV recording
└── tools/
    ├── build_ps5.py                    # Cross-platform LLVM 18 build driver (Windows & Linux)
    ├── build_android.py                # Portable JDK 17 / SDK / Gradle Android APK builder
    ├── build_win_exe.py                # PyInstaller single-file yt2k-sender.exe builder
    ├── deploy_elf.py                   # Generic ELF sender to elfldr (:9021)
    ├── deploy_stream.py                # Patches config.local.json in-memory & deploys
    └── control_stream.py               # status / reset / stop / shutdown CLI
```

---

## Building From Source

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

Output (gitignored): `android/app/build/outputs/apk/debug/app-debug.apk`.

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

- **Chrome live capture speeds up/cuts when minimized:** Don't minimize Chrome to the taskbar — keep it windowed with a small strip of the tab visible at the edge of your screen (so Windows doesn't treat it as occluded), or use `yt2k-sender.exe`.
- **`yt2k-sender.exe` conflicts / double audio:** Completely close the PC browser streaming tab (click **Stop Sharing** and close the tab) before starting streaming in `yt2k-sender.exe`.
- **`ERR_EMPTY_RESPONSE` on `:9248`:** Older builds rejected plain `http://`. Current builds auto-redirect `http://` -> `https://` (`301`).
- **Android captures silence:** Verify the target app allows `AudioPlaybackCapture` (test with Android's built-in Screen Recorder -> Internal Audio); on Android 15+, try Developer Options -> **Disable screen share protection**.
- **Tailscale jitter/drops:** Confirm **direct** peer link (`tailscale ping -c 4 <PS5_IP>`, not `DERP` relay).
- **`yt2k: already running`:** Send **Shutdown Daemon** in Web UI or `py -3.12 tools/control_stream.py shutdown`.
- **Crash recovery:** Reboot the PS5 if `SceShellUI` ever freezes on an untested firmware.

---

## Credits

Built using [ps5-payload-dev/sdk](https://github.com/ps5-payload-dev/sdk), [Mbed-TLS/mbedtls](https://github.com/Mbed-TLS/mbedtls), the GPL-3.0-or-later `shellui-loader` (derived from [ps5-payload-dev/shsrv](https://github.com/ps5-payload-dev/shsrv) and [ps5-dualsense-overlay](https://github.com/erickdavestech/ps5-dualsense-overlay)), [PyAudioWPatch](https://github.com/s0d3s/PyAudioWPatch), [NumPy](https://numpy.org/), [pystray](https://github.com/moses-palmer/pystray), [Pillow](https://python-pillow.org), [PyInstaller](https://pyinstaller.org), and AndroidX / Kotlin / Gradle / Temurin JDK. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
