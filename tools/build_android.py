# SPDX-License-Identifier: GPL-3.0-or-later
"""Cross-platform portable Android APK build driver for yt2k.

Uses .local-tools/{jdk-17,android-sdk,gradle-8.14.9} on Windows (or env vars
JAVA_HOME / ANDROID_HOME / GRADLE_HOME on Linux CI) without editing global PATH.

Usage:
  py -3.12 tools/build_android.py debug
  py -3.12 tools/build_android.py release
  py -3.12 tools/build_android.py wrapper
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
TOOLS = Path(os.environ.get("PS5_TOOLS_ROOT", ROOT / ".local-tools"))
ANDROID_DIR = ROOT / "android"
EXE = ".exe" if os.name == "nt" else ""


def resolve_env() -> dict[str, str]:
    env = os.environ.copy()
    jdk = Path(env["JAVA_HOME"]) if env.get("JAVA_HOME") else (TOOLS / "jdk-17")
    sdk = Path(env["ANDROID_HOME"]) if env.get("ANDROID_HOME") else (TOOLS / "android-sdk")
    if jdk.exists():
        env["JAVA_HOME"] = str(jdk)
        env["PATH"] = str(jdk / "bin") + os.pathsep + env.get("PATH", "")
    if sdk.exists():
        env["ANDROID_HOME"] = str(sdk)
        env["ANDROID_SDK_ROOT"] = str(sdk)
        pt = sdk / "platform-tools"
        if pt.exists():
            env["PATH"] = str(pt) + os.pathsep + env.get("PATH", "")
    if not env.get("GRADLE_USER_HOME") and (TOOLS / "gradle-8.14.9").exists():
        env["GRADLE_USER_HOME"] = str(TOOLS / "gradle-home")
    return env


def resolve_gradle(task: str) -> list[str]:
    wrapper = ANDROID_DIR / ("gradlew.bat" if os.name == "nt" else "gradlew")
    if task != "wrapper" and wrapper.exists():
        return [str(wrapper)]
    portable = TOOLS / "gradle-8.14.9" / "bin" / ("gradle.bat" if os.name == "nt" else "gradle")
    if portable.exists():
        return [str(portable)]
    found = shutil.which("gradle")
    if found:
        return [found]
    raise FileNotFoundError(f"Missing Gradle ({wrapper} or {portable})")


def main() -> int:
    task = sys.argv[1] if len(sys.argv) >= 2 else "debug"
    env = resolve_env()
    gradle_cmd = resolve_gradle(task)
    if task == "wrapper":
        args = [*gradle_cmd, "--no-daemon", "wrapper", "--gradle-version", "8.14.9"]
    elif task == "release":
        args = [*gradle_cmd, "--no-daemon", "assembleRelease"]
    else:
        args = [*gradle_cmd, "--no-daemon", "assembleDebug"]

    print("Running:", " ".join(args))
    res = subprocess.run(args, cwd=str(ANDROID_DIR), env=env)
    return res.returncode


if __name__ == "__main__":
    raise SystemExit(main())
