#!/usr/bin/env python3
"""Regenerates the Probe 3D benchmark assets in samples/probe/assets/bench.

Needs Blender (BLENDER or /Applications/Blender.app) and the SDK etc1tool (ANDROID_SDK_ROOT or
ANDROID_HOME). The probe build itself only packs the committed output and checks manifest.json.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SCRIPTS = Path(__file__).resolve().parent / "bench_assets"
OUTPUT = ROOT / "assets/bench"
GENERATED = ("scene.ogpak",)
PARTS = 4


def blender_path() -> Path:
    if "BLENDER" in os.environ:
        return Path(os.environ["BLENDER"])
    for candidate in (Path("/Applications/Blender.app/Contents/MacOS/Blender"), shutil.which("blender")):
        if candidate and Path(candidate).exists():
            return Path(candidate)
    raise SystemExit("Blender not found; set BLENDER")


def etc1tool_path() -> Path:
    sdk = os.environ.get("ANDROID_SDK_ROOT") or os.environ.get("ANDROID_HOME")
    if not sdk:
        raise SystemExit("set ANDROID_SDK_ROOT")
    tool = Path(sdk) / "platform-tools" / ("etc1tool.exe" if os.name == "nt" else "etc1tool")
    if not tool.exists():
        raise SystemExit(f"missing {tool}")
    return tool


def encode_texture(etc1tool: Path, png_dir: Path, name: str, out: Path) -> None:
    """Packs every mip level as ETC1 into an OGTX file: 'OGTX', format 1, w, h, levels, then per
    level w, h, byte count and the raw blocks."""
    levels = sorted(png_dir.glob(f"{name}_m[0-9]*.png"), key=lambda p: int(p.stem.rsplit("_m", 1)[1]))
    body = b""
    first = None
    for png in levels:
        pkm = png.with_suffix(".pkm")
        subprocess.run([str(etc1tool), str(png), "--encode", "-o", str(pkm)], check=True,
                       stdout=subprocess.DEVNULL)
        data = pkm.read_bytes()
        if data[:6] != b"PKM 10":
            raise RuntimeError(f"bad PKM from {png}")
        width, height = struct.unpack(">HH", data[12:16])
        blocks = data[16:]
        if len(blocks) != ((width + 3) // 4) * ((height + 3) // 4) * 8:
            raise RuntimeError(f"unexpected ETC1 size in {pkm}")
        first = first or (width, height)
        body += struct.pack("<3I", width, height, len(blocks)) + blocks
    # Mipmapped textures need the chain down to 1x1; below one block it repeats the 4x4 level.
    count = len(levels)
    while count > 1 and max(width, height) > 1:
        width, height, count = max(width // 2, 1), max(height // 2, 1), count + 1
        body += struct.pack("<3I", width, height, 8) + blocks[-8:]
    out.write_bytes(b"OGTX" + struct.pack("<4I", 1, first[0], first[1], count) + body)


def write_manifest() -> None:
    files = sorted([*(OUTPUT / g for g in GENERATED), *OUTPUT.glob("*.ogtx"), *(OUTPUT / "scripts").glob("*.lua")])
    manifest = {
        "schema": "ogplay.bench.assets/1",
        "files": {p.relative_to(OUTPUT).as_posix(): {"size": p.stat().st_size,
                                                      "sha256": hashlib.sha256(p.read_bytes()).hexdigest()}
                  for p in files},
    }
    (OUTPUT / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    total = sum(entry["size"] for entry in manifest["files"].values())
    print(f"wrote manifest for {len(files)} files, {total / 1e6:.2f} MB, in {OUTPUT}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--keep", type=Path,
                        help="keep Blender output in this directory and reuse the meshes and sprites in its cache/")
    parser.add_argument("--manifest-only", action="store_true",
                        help="only rewrite manifest.json, e.g. after editing the Lua scripts")
    args = parser.parse_args()
    if args.manifest_only:
        write_manifest()
        return 0
    blender, etc1tool = blender_path(), etc1tool_path()
    work = Path(tempfile.mkdtemp(prefix="ogbench-assets-")) if not args.keep else args.keep
    work.mkdir(parents=True, exist_ok=True)

    def bake(*share: str) -> None:
        subprocess.run([str(blender), "--background", "--factory-startup", "--python-exit-code", "1", "--python",
                        str(SCRIPTS / "build.py"), "--", str(work), *share], check=True)

    with ThreadPoolExecutor(PARTS) as pool:
        list(pool.map(lambda k: bake(f"{k}/{PARTS}"), range(PARTS)))
    bake()
    OUTPUT.mkdir(parents=True, exist_ok=True)
    for old in OUTPUT.glob("*.ogtx"):
        old.unlink()
    shutil.copyfile(work / "scene.ogpak", OUTPUT / "scene.ogpak")
    names = sorted({p.stem.rsplit("_m", 1)[0] for p in (work / "png").glob("*_m0.png")})
    with ThreadPoolExecutor() as pool:
        list(pool.map(lambda name: encode_texture(etc1tool, work / "png", name, OUTPUT / f"{name}.ogtx"), names))
    write_manifest()
    if not args.keep:
        shutil.rmtree(work)
    return 0


if __name__ == "__main__":
    sys.exit(main())
