#!/usr/bin/env python3
"""Run the debug-only host WebView fixture on an explicitly selected userdebug AVD.

Build/install the debug APK first. This does not import or run guest APKs. Reports
are machine checked; a running :game process is never replaced by this runner.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import shutil
import subprocess
import time


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", required=True, help="AVD serial (emulator-...)")
    parser.add_argument("--mode", choices=("online", "offline", "both"), default="both")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--adb", default=shutil.which("adb") or str(Path.home() / "Library/Android/sdk/platform-tools/adb"))
    args = parser.parse_args()
    if not args.serial.startswith("emulator-"):
        parser.error("This fixture is restricted to an AVD; physical devices are not supported")
    args.out.mkdir(parents=True, exist_ok=True)
    package = "org.poping520.ogplay"

    def adb(*arguments: str, check: bool = True) -> subprocess.CompletedProcess[str]:
        return subprocess.run([args.adb, "-s", args.serial, *arguments], check=check,
                              capture_output=True, text=True, encoding="utf-8")

    if adb("shell", "id", "-u").stdout.strip() != "0":
        parser.error("A userdebug AVD with adb root is required to launch the non-exported fixture Activity")
    for mode in (("online", "offline") if args.mode == "both" else (args.mode,)):
        if adb("shell", "pidof", package + ":game", check=False).stdout.strip():
            raise RuntimeError("A :game process is already running; leave it untouched and close it first")
        report_path = f"/data/user/0/{package}/files/user/webview-selftest-{mode}.json"
        adb("shell", "rm", "-f", report_path)
        adb("shell", "am", "start", "-n", package + "/.game.GameActivity", "--esa",
            package + ".extra.ARGUMENTS", "--webview-selftest=" + mode)
        deadline = time.monotonic() + 120
        while time.monotonic() < deadline:
            raw = adb("shell", "cat", report_path, check=False).stdout
            try:
                report = json.loads(raw)
            except json.JSONDecodeError:
                time.sleep(0.2)
                continue
            if "finished" not in report:
                time.sleep(0.2)
                continue
            (args.out / f"selftest-{mode}.json").write_text(raw, encoding="utf-8")
            if not report["finished"] or not report.get("checks") or not all(report["checks"].values()):
                raise RuntimeError(f"{mode} failed: {report.get('error', 'failed assertion')}")
            print(f"{mode}: PASS ({len(report['checks'])} assertions)", flush=True)
            break
        else:
            raise RuntimeError(f"{mode} timed out; retain the process and inspect logcat")
        deadline = time.monotonic() + 20
        while adb("shell", "pidof", package + ":game", check=False).stdout.strip():
            if time.monotonic() >= deadline:
                raise RuntimeError(f"{mode} fixture did not retire its process")
            time.sleep(0.2)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
