#!/usr/bin/env python3
"""Stage the DEB desktop assets or register the local release build for this user."""
import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
MARKER = "X-OGPlay-Development=true"


def desktop(destination: Path, executable: Path, icon: str, *, development=False):
    # Exec quotes are parsed after desktop-entry escapes and field codes.
    command = str(executable).replace("%", "%%")
    for char in ('\\', '"', '`', '$'):
        command = command.replace(char, '\\' + char)
    command = '"' + command.replace('\\', '\\\\') + '"'
    template = (ROOT / "assets/linux/ogplay.desktop.in").read_text(encoding="utf-8")
    content = template.replace("@EXEC@", command).replace("@ICON@", icon)
    if development:
        content += MARKER + "\n"
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as tmp:
        entry = Path(tmp) / "ogplay.desktop"
        entry.write_text(content, encoding="utf-8")
        subprocess.run(["desktop-file-validate", entry], check=True)
        entry.replace(destination)


def stage(root: Path):
    from PIL import Image

    share = root / "usr/share"
    desktop(share / "applications/ogplay.desktop", Path("/opt/OGPlay/bin/ogplay"), "ogplay")
    with Image.open(ROOT / "assets/icons/ogplay.png") as source:
        for size in (48, 128, 256, 512):
            folder = share / "icons/hicolor" / f"{size}x{size}" / "apps"
            folder.mkdir(parents=True, exist_ok=True)
            source.resize((size, size), Image.Resampling.LANCZOS).save(folder / "ogplay.png")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--stage", type=Path, help="package staging root")
    action.add_argument("--register", action="store_true", help="register build/release/ogplay")
    action.add_argument("--unregister", action="store_true", help="remove the development entry")
    args = parser.parse_args()
    if args.stage:
        stage(args.stage)
        return
    data = Path(os.environ.get("XDG_DATA_HOME") or Path.home() / ".local/share")
    entry = data / "applications/ogplay.desktop"
    if entry.is_symlink() or (entry.exists() and MARKER not in entry.read_text(encoding="utf-8").splitlines()):
        parser.error(f"refusing to replace an unrelated entry: {entry}")
    if args.unregister:
        entry.unlink(missing_ok=True)
    else:
        exe = ROOT / "build/release/ogplay"
        icon = ROOT / "assets/icons/ogplay.png"
        if not os.access(exe, os.X_OK) or not icon.is_file():
            parser.error("build the release launcher first")
        desktop(entry, exe, str(icon), development=True)
    print(entry)


if __name__ == "__main__":
    main()
