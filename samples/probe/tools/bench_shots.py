#!/usr/bin/env python3
"""Capture Probe 3D's eight keyframes in one release CLI session, or --frame N for one PNG."""

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

PROBE = Path(__file__).resolve().parents[1]
ROOT = PROBE.parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from run_scenario import McpClient, _free_port

# Zero-based loop frames that match the approved key frames where there is one.
SHOTS = [(200, "Clouds"), (450, "City"), (750, "Plaza"), (1130, "Descent"),
         (1390, "Lift-off"), (1640, "Dogfight"), (1880, "Skyway"), (2170, "Shield")]


def wait_for_frame(process, client, log, frame, previous):
    deadline = time.monotonic() + 60
    step_target = 0
    marker = re.compile(rf"OGBenchShot: frame={frame} shot=(\d+)")
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"CLI exited with {process.returncode}, see {log}")
        text = log.read_text(encoding="utf-8", errors="replace")
        if "OGBenchShot: failed" in text or re.search(r"^error .* OGBench:", text, re.M):
            raise RuntimeError(f"Bench render failed, see {log}")
        if "APK guest execution started" in text:
            state = client.structured("session_state")
            if state["guestFault"] is not None:
                raise RuntimeError(f"guestFault {state['guestFault']}, see {log}")
            match = marker.search(text)
            if match and (state["presentedFrame"] or 0) > previous:
                return int(match[1])
            # These are host session ticks. The GL thread owns the separate bench frame number.
            if state["frame"] >= step_target:
                step_target = client.structured("step", {"frames": 128})["targetFrame"]
        time.sleep(0.1)
    raise TimeoutError(f"Waiting for frame {frame}, see {log}")


def capture(cli, out, temp, frames, hud):
    external = temp / "external"
    config = external / "OGPlayProbe/bench.json"
    config.parent.mkdir(parents=True)
    config.write_text(json.dumps({"frame": frames[0], "next": frames[1:], "hud": hud}), encoding="utf-8")
    port = _free_port()
    client = McpClient(f"http://127.0.0.1:{port}/mcp")
    log = out / "cli.log"
    # Manual stepping reads back the frozen frame synchronously. Live GPU capture needs another swap.
    command = [cli, "run-apk", PROBE / "out/ogplay-probe.apk", "--sandbox-dir", temp / "sandbox",
               "--external-dir", external, "--mcp-port", str(port), "--mcp-manual-step"]
    with log.open("wb") as stream, subprocess.Popen(
            command, cwd=ROOT, stdout=stream, stderr=subprocess.STDOUT) as process:
        try:
            previous = 0
            for index, frame in enumerate(frames):
                if index:
                    client.structured("click", {"x": info["width"] // 2, "y": info["height"] // 2})
                shot = wait_for_frame(process, client, log, frame, previous)
                if len(frames) > 1 and shot != index + 1:
                    raise RuntimeError(f"Frame {frame} belongs to shot {shot}, expected {index + 1}")
                # The log line can precede the first presented frame of the landscape surface.
                for _ in range(50):
                    info, png = client.capture_png()
                    if info["sequence"] > previous and info["width"] > info["height"]:
                        break
                    client.structured("step", {"frames": 1})
                    time.sleep(0.1)
                if info["sequence"] <= previous or info["width"] <= info["height"]:
                    raise RuntimeError(f"Unexpected capture at frame {frame}: {info}")
                previous = info["sequence"]
                path = out / f"{frame:04}.png"
                path.write_bytes(png)
                print(f"{shot}  {path}", flush=True)
            state = client.structured("session_state")
            if state["guestFault"] is not None:
                raise RuntimeError(f"guestFault {state['guestFault']}")
        finally:
            if process.poll() is None:
                try:
                    client.structured("shutdown")
                    process.wait(timeout=20)
                finally:
                    if process.poll() is None:
                        process.kill()
        if process.returncode:
            raise RuntimeError(f"CLI exited with {process.returncode}, see {log}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--hud", choices=["off", "compact", "full"], default="compact")
    parser.add_argument("--frame", type=int, help="single loop frame (0..2399)")
    parser.add_argument("--cli", type=Path, default=ROOT / (
        "build/windows-msvc/Release/ogplay-cli.exe" if os.name == "nt" else "build/release/ogplay-cli"))
    args = parser.parse_args()
    if args.frame is not None and not 0 <= args.frame < 2400:
        parser.error("--frame must be in 0..2399")
    frames = [args.frame] if args.frame is not None else [frame for frame, _ in SHOTS]
    base = ROOT / ".local/bench"
    base.mkdir(parents=True, exist_ok=True)
    out = Path(tempfile.mkdtemp(prefix="shots-", dir=base))
    print(out, flush=True)
    with tempfile.TemporaryDirectory(dir=out) as temp:
        capture(args.cli.resolve(), out, Path(temp), frames, args.hud)
    if args.frame is None:
        java = Path(os.environ["JAVA_HOME"]) / "bin/java" if "JAVA_HOME" in os.environ else "java"
        sheet = out / "shots.png"
        pairs = [item for frame, name in SHOTS for item in (name, out / f"{frame:04}.png")]
        subprocess.run([java, "-Djava.awt.headless=true", PROBE / "tools/BenchSheet.java",
                        sheet, *pairs], check=True)
        print(sheet)


if __name__ == "__main__":
    main()
