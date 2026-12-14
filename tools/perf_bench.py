#!/usr/bin/env python3
"""Fixed-window frame-rate benchmark for OGPlay sessions.

desktop: starts `ogplay-cli run-apk ... --mcp`, waits for a ready log line,
         optionally clicks through to the measured screen, discards a warm-up,
         then samples the Dashboard `session` and `perf` sections once per
         second. Rates are counter deltas over host monotonic time. Probe 3D
         benchmark pass summaries in the session log are kept as well.
android: measures an OGPlay game already running on the attached device from
         SurfaceFlinger present timestamps of the GameActivity layer.

The JSON result keeps every sample so later runs can be compared offline.
Run without a profiler attached; a sampler changes the numbers it measures.
"""

from __future__ import annotations

import argparse
import json
import re
import shlex
import signal
import statistics
import subprocess
import sys
import time
from pathlib import Path
from urllib.request import Request, urlopen

ROOT = Path(__file__).resolve().parents[1]
DASH = "http://127.0.0.1:{port}/dash/rpc"
MCP = "http://127.0.0.1:{port}/mcp"


def rpc(url: str, method: str, params: dict) -> dict:
    body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params}).encode()
    with urlopen(Request(url, body, {"Content-Type": "application/json"}), timeout=10) as response:
        reply = json.load(response)
    if "error" in reply:
        raise RuntimeError(f"{method}: {reply['error']}")
    return reply["result"]


def percentile(values: list[float], fraction: float) -> float:
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, max(0, round(fraction * (len(ordered) - 1))))]


def summarize_desktop(samples: list[dict]) -> dict:
    first, last = samples[0], samples[-1]
    seconds = last["time"] - first["time"]
    presents = last["session"]["successful_presents"] - first["session"]["successful_presents"]
    per_second = [
        (b["session"]["successful_presents"] - a["session"]["successful_presents"]) / (b["time"] - a["time"])
        for a, b in zip(samples, samples[1:])
    ]
    perf = {key: last["perf"][key] - first["perf"][key] for key in last["perf"]}
    frames = max(presents, 1)
    return {
        "seconds": seconds,
        "presents": presents,
        "fps": presents / seconds,
        "fps_per_second": {"min": min(per_second), "p50": statistics.median(per_second), "max": max(per_second)},
        "per_frame": {
            "cpu_runs": perf["cpu_runs"] / frames,
            "host_call_exits": perf["cpu_exit_host_call"] / frames,
            "budget_exits": perf["cpu_exit_budget"] / frames,
            "fast_host_calls": perf["fast_host_calls"] / frames,
            "native_calls": perf["native_calls"] / frames,
            "native_ms": perf["native_call_ns"] / frames / 1e6,
            "readback_ms": perf["present_readback_ns"] / max(perf["present_readbacks"], 1) / 1e6,
            "upload_ms": perf["present_upload_ns"] / max(perf["present_uploads"], 1) / 1e6,
        },
        "perf_delta": perf,
    }


def bench_passes(log: str) -> list[dict]:
    """Probe 3D benchmark pass summaries (`OGBench` lines of kind "pass") found in a session log."""
    passes = []
    for line in log.splitlines():
        start = line.find("OGBench: {")
        if start >= 0 and '"kind":"pass"' in line:
            try:
                passes.append(json.loads(line[start + len("OGBench: "):]))
            except json.JSONDecodeError:
                continue
    return passes


def desktop(args: argparse.Namespace) -> dict:
    run_args = list(args.run_args)
    if run_args and run_args[0] == "--":
        run_args = run_args[1:]
    if "--mcp" not in run_args and "--mcp-port" not in run_args:
        run_args.append("--mcp")
    port = int(run_args[run_args.index("--mcp-port") + 1]) if "--mcp-port" in run_args else 15971
    command = [str(args.cli), "run-apk", *run_args]
    log_path = args.out.with_suffix(".log")
    log = log_path.open("w", encoding="utf-8")
    process = subprocess.Popen(command, stdout=log, stderr=subprocess.STDOUT, cwd=ROOT)

    def alive() -> None:
        if process.poll() is not None:
            raise RuntimeError(f"session exited with {process.returncode} before the benchmark finished")

    def click() -> None:
        for point in args.click:
            x, y = (int(v) for v in point.split(","))
            rpc(MCP.format(port=port), "tools/call", {"name": "click", "arguments": {"x": x, "y": y}})

    def wait_for(text: str, deadline: float, retry_clicks: bool = False) -> None:
        # A click sent before the target screen is drawn is lost, so repeat
        # the clicks until the screen that marks readiness appears.
        next_click = time.monotonic()
        while text not in log_path.read_text(encoding="utf-8", errors="replace"):
            alive()
            if time.monotonic() > deadline:
                raise TimeoutError(f"timed out waiting for log text: {text}")
            if retry_clicks and time.monotonic() >= next_click:
                click()
                next_click = time.monotonic() + 3.0
            time.sleep(0.25)

    samples: list[dict] = []
    skipped = 0
    try:
        deadline = time.monotonic() + args.ready_timeout
        wait_for("APK guest execution started", deadline)
        if args.ready_log:
            wait_for(args.ready_log, deadline, retry_clicks=True)
        else:
            click()
        print(f"warming up {args.warmup}s", flush=True)
        time.sleep(args.warmup)
        for index in range(args.seconds + 1):
            alive()
            now = time.monotonic()
            result = rpc(DASH.format(port=port), "dash.snapshot", {"sections": ["session", "perf"]})
            session, perf = result["session"]["data"], result["perf"]["data"]
            # A busy section reports unavailable with null data; rates span the gap.
            if session is None or perf is None:
                skipped += 1
            else:
                samples.append({"time": now, "session": session, "perf": perf})
            if index < args.seconds:
                time.sleep(1.0)
    finally:
        if process.poll() is None:
            process.send_signal(signal.SIGINT)
        try:
            process.wait(timeout=20)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
        log.close()
    if len(samples) < 2:
        raise RuntimeError(f"only {len(samples)} usable Dashboard samples ({skipped} unavailable)")
    summary = summarize_desktop(samples)
    passes = bench_passes(log_path.read_text(encoding="utf-8", errors="replace"))
    if passes:
        scored = [p["fps"] for p in passes if not p.get("warmup")]
        summary["bench"] = {"workload": passes[-1].get("workload"), "passes": len(passes),
                            "score_fps": statistics.mean(scored) if scored else None}
    return {"mode": "desktop", "command": command, "exit_code": process.returncode, "summary": summary,
            "bench_passes": passes, "unavailable_samples": skipped, "samples": samples}


def android(args: argparse.Namespace) -> dict:
    adb = [args.adb, *(["-s", args.serial] if args.serial else [])]
    layers = subprocess.check_output([*adb, "shell", "dumpsys SurfaceFlinger --list"], text=True).splitlines()
    pattern = re.compile(r"SurfaceView\[org\.poping520\.ogplay/[^\]]*GameActivity\]\(BLAST\)#\d+")
    candidates = [match[0] for line in layers if (match := pattern.search(line))]
    if not candidates:
        raise RuntimeError("no OGPlay GameActivity BLAST SurfaceView layer; start the game first")
    layer = candidates[-1]
    print(f"warming up {args.warmup}s on {layer}", flush=True)
    time.sleep(args.warmup)
    presents: dict[int, list[int]] = {}
    start = time.monotonic()
    while time.monotonic() - start < args.seconds:
        raw = subprocess.check_output([*adb, "shell", "dumpsys SurfaceFlinger --latency " + shlex.quote(layer)],
                                      text=True)
        for line in raw.splitlines()[1:]:
            fields = line.split()
            if len(fields) == 3:
                row = [int(value) for value in fields]
                if 0 < row[1] < (1 << 63) - 1:
                    presents[row[1]] = row
        time.sleep(0.5)
    stamps = sorted(presents)
    if len(stamps) < 2:
        raise RuntimeError("SurfaceFlinger reported fewer than two presents")
    intervals = [(b - a) / 1e6 for a, b in zip(stamps, stamps[1:])]
    seconds = (stamps[-1] - stamps[0]) / 1e9
    return {"mode": "android", "layer": layer,
            "summary": {"seconds": seconds, "presents": len(stamps), "fps": (len(stamps) - 1) / seconds,
                        "frame_ms": {"p50": statistics.median(intervals), "p95": percentile(intervals, 0.95),
                                     "p99": percentile(intervals, 0.99), "max": max(intervals)}},
            "rows": [presents[stamp] for stamp in stamps]}


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--out", type=Path, required=True, help="result JSON path; desktop also writes <out>.log")
    parser.add_argument("--warmup", type=int, default=10, help="seconds discarded before the window")
    parser.add_argument("--seconds", type=int, default=30, help="measured window length")
    sub = parser.add_subparsers(dest="mode", required=True)
    d = sub.add_parser("desktop", help="launch ogplay-cli run-apk and sample the Dashboard")
    d.add_argument("--cli", type=Path, default=ROOT / "build/release/ogplay-cli")
    d.add_argument("--click", action="append", default=[], help="x,y clicked once the guest starts")
    d.add_argument("--ready-log", default="", help="log text that marks the measured screen")
    d.add_argument("--ready-timeout", type=float, default=120.0)
    d.add_argument("run_args", nargs=argparse.REMAINDER, help="-- <run-apk arguments>")
    a = sub.add_parser("android", help="measure a running OGPlay game on the attached device")
    a.add_argument("--adb", default="adb")
    a.add_argument("--serial", default="")
    args = parser.parse_args()
    args.out.parent.mkdir(parents=True, exist_ok=True)
    result = desktop(args) if args.mode == "desktop" else android(args)
    args.out.write_text(json.dumps(result, indent=2), encoding="utf-8")
    print(json.dumps(result["summary"], indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
