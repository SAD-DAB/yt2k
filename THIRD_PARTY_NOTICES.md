# Third-Party Notices

This repository is licensed under the **GNU General Public License v3.0 or later (GPL-3.0-or-later)**. See [LICENSE](LICENSE).

## Upstream Sources & Dependencies

| Component | Repository / Source | Pinned Revision / Version | License | Usage |
| :--- | :--- | :--- | :--- | :--- |
| **ps5-payload-sdk** | https://github.com/ps5-payload-dev/sdk | `v0.50` (`4122b714c7`) base + `crt/` from `master` `dfcd88c5b30c6afd60a8ee771e46fef23e6a6aa0` | GPL-3.0-or-later (BSD for `include/freebsd`) | PS5 payload SDK headers, stubs, `libc`, and `crt1.o` (with `14.23` kernel offsets) — downloaded locally, not committed |
| **shellui-loader** (vendored in `ps5/vendor/shellui-loader/`) | https://github.com/manchildtechnologies-ui/PlayPod (`overlay/vendor/shellui-loader/` only — derived from [ps5-payload-dev/shsrv](https://github.com/ps5-payload-dev/shsrv) @ `6f320637d56d344a0e7797753099e33238bbf146` and [ps5-dualsense-overlay](https://github.com/erickdavestech/ps5-dualsense-overlay) @ `e1de419707860a8da01d3604b0b5632771159756`) | `d6c175173d86ad89c5c21ccc357a9b8f8e1a8f5c` | GPL-3.0-or-later | `ptrace` injection, ELF bounds checking, dynamic `0f 05` syscall scan, remote call/stager primitives (no AGPL `overlay/src/` or `dcord` code) |
| **mbedTLS** | https://github.com/Mbed-TLS/mbedtls | `mbedtls-3.6.8` (tag `80f401715ae67e45961973e01cc087ea3765f38b`, tarball SHA-256 `bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b`) | Apache-2.0 OR GPL-2.0-or-later | TLS 1.2 server, on-PS5 ECDSA P-256 X.509 certgen, SHA-1/SHA-256, Base64 for embedded HTTPS/WSS Web UI — downloaded locally / in CI, not committed |
| **PyAudioWPatch** | https://github.com/s0d3s/PyAudioWPatch/ | `0.2.12.9` | Apache-2.0 | Windows WASAPI loopback audio capture (installed via pip, not vendored) |
| **NumPy** | https://numpy.org/ | `2.5.5` (pinned `>=2.0,<3.0`) | BSD-3-Clause AND 0BSD AND MIT AND Zlib AND CC0-1.0 | Vectorized multi-channel downmix & resampling in Windows sender (installed via pip, not vendored) |
| **Eclipse Temurin JDK 17** | https://adoptium.net/ | `17.0.21.1+2` (SHA-256 `eafba0944f777abdc74d5aad16049c9b5a1275b6ce99e2939ba9f7f3e6f08c87`) | GPL-2.0-with-classpath-exception | Android build JDK (local / CI only, not committed) |
| **Gradle** | https://gradle.org/ | `8.14.9` (SHA-256 `a74b0d619ee5e00f660528209c00d653b176ff2bdd98f449573c5817c74cb8ff`) | Apache-2.0 | Android build system (wrapper in `android/`, distribution downloaded at build time) |
| **Android SDK Command-Line Tools** | https://developer.android.com/studio | `cmdline-tools;24.0` (`commandlinetools-win-17093898_latest.zip`, SHA-1 `967ec3b35648fec8bb5720e2745b04073767a1ce`) | Android SDK License | Local Android build SDK (`platforms;android-35`, `build-tools;35.0.0`) — downloaded locally / CI, not committed |
| **AndroidX Core KTX / AppCompat / AGP / Kotlin** | Google Maven / Maven Central | `core-ktx:1.15.0`, `appcompat:1.7.0`, AGP `8.9.3`, Kotlin `2.1.21` | Apache-2.0 | Native Android APK dependencies (resolved by Gradle, not vendored) |
| **pystray** | https://github.com/moses-palmer/pystray | `0.19.5` | LGPL-3.0 | Windows system-tray icon & menu for `yt2k-sender.exe` (installed via pip, not vendored) |
| **Pillow** | https://python-pillow.org | `13.0.0` | MIT-CMU | In-memory tray icon & `.ico` generation for `yt2k-sender.exe` (installed via pip, not vendored) |
| **PyInstaller** | https://pyinstaller.org | `6.22.3` | GPL-2.0-or-later (with bootloader exception) | Bundles `yt2k-sender.exe` standalone Windows executable (build-time tool) |

No code from `dcord` or `PlayPod`'s AGPL-3.0-or-later `overlay/src/`, `src/`, or `player/` directories is included in this repository.
