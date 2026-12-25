# yt2k Android Sender Architecture Specification (Historical — superseded by v1.0.0)

> **v1.0.0 note:** The `auth_token` field and `ACK_BAD_TOKEN` handling were **removed** in `v1.0.0` (the 44-byte `HELLO` wire format sends 32 zeroed reserved bytes ignored by the daemon). Launcher mipmap icons (`ic_launcher.png`) and header logo were added.

## Goal
Standalone native Android app (**`yt2k`**) that captures live internal audio playback on Android 10+ (targeting **YouTube ReVanced**, **YouTube**, and **YouTube Music**) and streams it **directly Phone -> PS5** over Wi-Fi or Tailscale to `ytm-stream.elf` (**TCP `:9246`**, `YTM_PROTO` v1) — **no PC required, no root, no Shizuku**.

## Verified Baseline
- **Test device:** Redmi Note 14 (Xiaomi / HyperOS, latest Android).
- **Capture feasibility:** Built-in Screen Recorder (Internal Audio) confirmed capturing audio from **YouTube ReVanced** on this device. Stock YouTube, YouTube Music, and Spotify remain `[TO TEST IN PHASE 7]`.
- **Known OS limitation:** Apps that set `android:allowAudioPlaybackCapture="false"` or `ALLOW_CAPTURE_BY_NONE` (historically stock Spotify) emit silence under `AudioPlaybackCapture`. Handling opted-out apps requires an optional future **Shizuku `REMOTE_SUBMIX`** mode (Phase 9) — out of scope for v2.1.

## Toolchain & Licensing (Portable, Zero Admin, Zero Global PATH)
| Component | Pinned Version | License | Location (gitignored) |
| :--- | :--- | :--- | :--- |
| **Eclipse Temurin JDK 17** | `17.0.21.1+2` (SHA-256 `eafba0944f777abdc74d5aad16049c9b5a1275b6ce99e2939ba9f7f3e6f08c87`) | GPL-2.0 with Classpath Exception | `.local-tools/jdk-17` |
| **Android SDK Command-Line Tools** | `cmdline-tools;24.0` (`commandlinetools-win-17093898_latest.zip`, SHA-1 `967ec3b35648fec8bb5720e2745b04073767a1ce`) | Android SDK License | `.local-tools/android-sdk/cmdline-tools/latest` |
| **Gradle** | `8.14.9` (SHA-256 `a74b0d619ee5e00f660528209c00d653b176ff2bdd98f449573c5817c74cb8ff`) | Apache-2.0 | `.local-tools/gradle-8.14.9` + wrapper in `android/` |
| **AndroidX / Kotlin** | AGP `8.9.x`, Kotlin `2.1.x` | Apache-2.0 | Resolved by Gradle |

All Android app source in `android/` is licensed **GPL-3.0-or-later** (matching `yt2k`).

## SDK & Permissions
- `minSdk = 29` (Android 10 — minimum for `AudioPlaybackCapture`).
- `compileSdk = 35`, `targetSdk = 35` (Android 15/16 compatible).
- Permissions:
  - `INTERNET` — TCP `:9246` stream to PS5.
  - `RECORD_AUDIO` — required at runtime by Android to construct `AudioRecord` with `AudioPlaybackCaptureConfiguration` (captures internal playback only, never the microphone).
  - `FOREGROUND_SERVICE` + `FOREGROUND_SERVICE_MEDIA_PROJECTION` — mandatory for Android 14/15/16 background capture.
  - `POST_NOTIFICATIONS` — runtime permission on Android 13+ for the ongoing status + Stop notification.
  - `WAKE_LOCK` — partial wake lock while streaming so screen-off playback doesn't stall.
- `android:allowBackup="false"` so the PS5 `auth_token` stored in `MODE_PRIVATE` `SharedPreferences` is never uploaded to cloud backups.

## Audio & Network Pipeline
1. **Consent & Lifecycle (Android 14+ compliant):**
   - `MainActivity` requests `RECORD_AUDIO` (+ `POST_NOTIFICATIONS` on API 33+), then requests a **fresh** `MediaProjection` consent intent on every Start (single-use tokens).
   - `StreamForegroundService` immediately calls `startForeground(NOTIF_ID, notif, ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION)` **before** calling `getMediaProjection(resultCode, data)`.
   - Registers `MediaProjection.Callback.onStop()` before starting capture so OS revocation exits cleanly.
2. **Capture:**
   - `AudioPlaybackCaptureConfiguration.Builder(projection).addMatchingUsage(USAGE_MEDIA).build()` (strictly `USAGE_MEDIA` so UI clicks/system tones aren't captured; YouTube ReVanced, YouTube, and YouTube Music all use `USAGE_MEDIA`).
   - `AudioFormat`: `ENCODING_PCM_16BIT`, `CHANNEL_IN_STEREO`, `48000 Hz` (with linear fallback resampler only if device forces `44100 Hz`).
   - Chunk size: `1024` frames (`4096 B`) interleaved little-endian S16LE.
   - Silence pacing: sends paced zero-PCM chunks when `AudioRecord` yields silence/paused so the PS5 jitter buffer stays primed and `5s` keepalive never trips (mirrors `sender/sender.py`).
3. **Wire Protocol (`YTM_PROTO` v1, TCP `:9246`):**
   - Identical binary framing to `ps5/protocol/ytm_proto.h`: 8-byte header (`'Y'`, `type`, `u16 flags`, `u32 len`).
   - Sends `HELLO` (`ver=1, ch=2, sr=48000, fmt=1, token[32]`, optional `YTM_HELLO_TAKEOVER` flag `0x0001`).
   - Streams `PCM`, sends `PING` every `1 s`, parses `ACK` / `PONG` / `STATS` (40 B) for live buffer/drift/underrun UI readout.
   - Auto-reconnects with backoff (`0.5 s` -> `2 s` cap) on transient Wi-Fi/Tailscale drops.
   - Sends `RESET` on manual flush and `STOP(flags=0)` on Stop (never shuts down the PS5 daemon).

## Lean UI (v2.1 — Plain Android Views, Small APK)
- **Settings:** PS5 Host (IPv4/hostname), TCP Port (`9246`), Auth Token (`64` hex chars), Web Port (`9248`), Takeover toggle. Stored privately on-device (`MODE_PRIVATE`, never committed).
- **Controls:** **Start Streaming**, **Stop**, **Flush/Reset**, and **Open Web UI** (opens `https://<ps5-host>:<web-port>/` in browser for live Volume / Mute / 3-band EQ / Latency presets).
- **Status readout:** Connection state, PS5 jitter buffer `ms`, clock drift `ppm`, underruns/overflows.
- **Persistent notification:** Streaming status + **Stop** action button.
- **Redmi Note 14 / HyperOS tips card:** Battery -> **No restrictions** (prevents screen-off kill), **Disable screen share protection** if capture ever goes silent on Android 15+.
