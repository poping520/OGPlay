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
import shlex
import subprocess
import time


def check_profiles(adb, output: Path, package: str) -> None:
    """Cold-start production registry checks, restricted to fixture-owned sandbox directories."""
    private = f"/data/user/0/{package}"
    fixture = private + "/files/user/webview-profile-selftest"
    registry = private + "/files/webview-profile-registry.json"

    def shell(*argv: str, check: bool = True) -> str:
        return adb("shell", shlex.join(argv), check=check).stdout

    def phase(mode: str) -> dict:
        if shell("pidof", package + ":game", check=False).strip():
            raise RuntimeError("A :game process is already running; leave it untouched")
        report = private + f"/files/user/webview-profile-selftest-{mode}.json"
        shell("rm", "-f", report)
        shell("am", "start", "-n", package + "/.game.WebContentProfileSelfTestActivity", "--es", "mode", mode)
        deadline = time.monotonic() + 40
        while time.monotonic() < deadline:
            try:
                data = json.loads(shell("cat", report, check=False))
            except json.JSONDecodeError:
                time.sleep(0.2)
                continue
            (output / f"profiles-{mode}.json").write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
            if not data.get("finished") or not all(data["checks"].values()):
                raise RuntimeError(f"Profile fixture failed: {data}")
            while shell("pidof", package + ":game", check=False).strip():
                if time.monotonic() >= deadline:
                    raise RuntimeError("Profile fixture did not retire")
                time.sleep(0.2)
            return data
        raise RuntimeError("Profile fixture timed out")

    seeded = phase("seed")
    before = json.loads(shell("cat", private + "/app_webview_ogplay-game/pref_store"))
    paths = {entry["name"]: entry["path"] for entry in before["profile"]["list"]}
    directory = paths[seeded["A"]]
    if not directory.startswith("Profile ") or not directory[8:].isdigit():
        raise RuntimeError("Unexpected WebView data directory")
    data_directory = private + "/app_webview_ogplay-game/" + directory
    if adb("shell", shlex.join(["test", "-d", data_directory]), check=False).returncode != 0:
        raise RuntimeError("Seeded profile data directory missing")
    backup = shell("cat", registry)
    (output / "registry-before.json").write_text(backup, encoding="utf-8")
    # Make A stale while the registry is corrupt: every persistent profile must be retained.
    shell("rm", "-r", fixture + "/A")
    shell("cp", "-p", registry, registry + ".selftest-backup")
    try:
        shell("sh", "-c", "printf '{broken' > " + shlex.quote(registry))
        corrupt = phase("corrupt")
        old_persistent = {name for name in seeded["profiles"] if name.startswith("ogplay-sbx-")}
        if not old_persistent.issubset(corrupt["profiles"]):
            raise RuntimeError("Corrupt registry removed a persistent profile")
        if seeded["temporary"] in corrupt["profiles"]:
            raise RuntimeError("Temporary residue survived cold startup")
    finally:
        shell("mv", registry + ".selftest-backup", registry)
    verified = phase("verify")
    if seeded["A"] in verified["profiles"] or seeded["B"] not in verified["profiles"]:
        raise RuntimeError("Stale-profile cleanup removed the wrong profile")
    deadline = time.monotonic() + 10
    while adb("shell", shlex.join(["test", "-e", data_directory]), check=False).returncode == 0:
        if time.monotonic() >= deadline:
            raise RuntimeError("Deleted profile directory still exists")
        time.sleep(0.2)
    verdict = {"stale_profile_absent": True, "stale_directory_absent": True,
               "persistent_B_intact": verified["checks"]["B_storage"], "corrupt_registry_retains_profiles": True,
               "temporary_residue_removed": True}
    (output / "profiles-verdict.json").write_text(json.dumps(verdict, indent=2) + "\n", encoding="utf-8")
    print("cold profile cleanup, corrupt registry and persistence: PASS", flush=True)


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
        log_start = adb("shell", "date", "+%s.%N").stdout.strip()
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
        if mode == "online":
            logs = adb("logcat", "-d", "-v", "epoch", "-t", log_start, "OGPlayWebView:I", "*:S").stdout
            (args.out / "auth-logcat.txt").write_text(logs, encoding="utf-8")
            attempts: dict[str, list[bool]] = {}
            for line in logs.splitlines():
                start = line.find('{"event":"webview.proxy.auth"')
                if start >= 0:
                    event = json.loads(line[start:])
                    attempts.setdefault(event["profile"], []).append(event["first_attempt"])
            # Two independent successful caches; a third responds once, then cancels the rejected credentials.
            verdict = len(attempts) == 3 and sorted(attempts.values(), key=len) == [[True], [True], [True, False]]
            (args.out / "auth-verdict.json").write_text(json.dumps({"profiles": attempts, "passed": verdict}, indent=2) + "\n", encoding="utf-8")
            if not verdict:
                raise RuntimeError(f"Unexpected per-profile proxy auth attempts: {attempts}")
            print("per-profile auth and rejected-credential loop guard: PASS", flush=True)
    if args.mode == "both":
        check_profiles(adb, args.out, package)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
