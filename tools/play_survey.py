#!/usr/bin/env python3
"""List the Google Play client libraries each APK embeds.

Scans classes*.dex for the interface descriptors and package names the Play
clients bind or call, so a change to the simulated Play environment can be
weighed against the titles it reaches. Arguments are APK files or directories;
a directory is searched for `*.apk` (an OGPlay library entry keeps its APK at
`<entry>/app/base.apk`).

    python3 tools/play_survey.py ~/Library/Application\\ Support/OGPlay/library
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys
import zipfile

# Column -> byte patterns; any match marks the library as present. Obfuscated
# clients keep the AIDL descriptor strings, so dotted names are listed too.
LIBRARIES: dict[str, tuple[bytes, ...]] = {
    "iab_v3": (b"com.android.vending.billing.IInAppBillingService", b"vending/billing/IInAppBillingService"),
    "iab_v2": (b"com.android.vending.billing.IMarketBillingService", b"MarketBillingService"),
    "lvl": (b"com.android.vending.licensing.ILicensingService", b"ILicensingService"),
    "gms": (b"com/google/android/gms/common",),
    "games": (b"com/google/android/gms/games", b"com.google.android.gms.games.service.START"),
    "gcm": (b"com.google.android.c2dm.intent.REGISTER",),
    "ads": (b"com/google/android/gms/ads",),
}


def apk_paths(arguments: list[str]) -> list[Path]:
    paths: list[Path] = []
    for argument in arguments:
        path = Path(argument).expanduser()
        if path.is_dir():
            paths.extend(sorted(path.rglob("*.apk")))
        elif path.is_file():
            paths.append(path)
        else:
            raise SystemExit(f"not an APK or directory: {argument}")
    return paths


def survey(apk: Path) -> dict[str, bool]:
    with zipfile.ZipFile(apk) as archive:
        dex = b"".join(
            archive.read(name) for name in archive.namelist() if name.startswith("classes") and name.endswith(".dex")
        )
    return {column: any(pattern in dex for pattern in patterns) for column, patterns in LIBRARIES.items()}


def label(apk: Path) -> str:
    # Library entries are <package>/app/base.apk.
    return apk.parent.parent.name if apk.name == "base.apk" and apk.parent.name == "app" else apk.name


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("paths", nargs="+", help="APK files or directories to search")
    parser.add_argument("--json", action="store_true", help="print one JSON object per APK")
    args = parser.parse_args(argv)
    rows = []
    for apk in apk_paths(args.paths):
        try:
            rows.append((label(apk), survey(apk)))
        except (OSError, zipfile.BadZipFile) as error:
            print(f"{apk}: {error}", file=sys.stderr)
    if args.json:
        for name, found in rows:
            print(json.dumps({"apk": name, **found}))
        return 0
    width = max([len(name) for name, _ in rows] + [3])
    print(f"{'apk':<{width}} " + " ".join(f"{column:>6}" for column in LIBRARIES))
    for name, found in rows:
        print(f"{name:<{width}} " + " ".join(f"{'Y' if found[column] else '.':>6}" for column in LIBRARIES))
    totals = {column: sum(found[column] for _, found in rows) for column in LIBRARIES}
    any_play = sum(any(found.values()) for _, found in rows)
    print(f"{'total':<{width}} " + " ".join(f"{totals[column]:>6}" for column in LIBRARIES))
    print(f"{any_play} of {len(rows)} APKs embed at least one Play client")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
