"""Build OGPlay's code-free API 19 Play services resource archive."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1] / "data/android/19"
APK = "priv-app/PrebuiltGmsCore.apk"
NS = 'xmlns:android="http://schemas.android.com/apk/res/android"'
MANIFEST = f"""<manifest {NS} package="com.google.android.gms">
    <uses-sdk android:minSdkVersion="19" android:targetSdkVersion="19"/>
    <application android:hasCode="false" android:label="Google Play services"/>
</manifest>"""
# Logical dimensions in dp for the original OGPlay replacement artwork.
SIZES = {"small": (24, 15), "medium": (32, 20), "standard": (38, 24), "tall": (50, 30)}


def button(width, height):
    # A white plus and numeral drawn with three inset rectangles.
    unit = height / 12
    layers = []
    for left, top, right, bottom in ((-6, 5, 0, 7), (-4, 3, -2, 9), (2, 3, 4, 9)):
        layers.append(f"""<item android:left="{width/2 + left*unit}dp" android:top="{top*unit}dp"
            android:right="{width/2 - right*unit}dp" android:bottom="{height - bottom*unit}dp">
            <shape><solid android:color="#ffffff"/></shape></item>""")
    states = [('android:state_enabled="false"', "#9e9e9e"), ('android:state_pressed="true"', "#963424"),
              ('android:state_checked="true"', "#b13a27"), ("", "#d54a36")]
    backgrounds = "".join(f"""<item {state}><shape>
        <size android:width="{width}dp" android:height="{height}dp"/>
        <corners android:radius="3dp"/><solid android:color="{color}"/>
    </shape></item>""" for state, color in states)
    return f"""<layer-list {NS}>
        <item><selector>{backgrounds}</selector></item>
        {''.join(layers)}
    </layer-list>"""


def bubble(width, height):
    return f"""<shape {NS}>
        <size android:width="{width}dp" android:height="{height}dp"/>
        <solid android:color="#fafafa"/><stroke android:width="1dp" android:color="#bdbdbd"/>
        <corners android:radius="3dp"/><padding android:left="4dp" android:right="4dp"/>
    </shape>"""


def main():
    sdk = Path(os.environ["ANDROID_HOME"])
    aapt = sdk / "build-tools/36.0.0" / ("aapt.exe" if os.name == "nt" else "aapt")
    with tempfile.TemporaryDirectory() as temp:
        work = Path(temp)
        (work / "AndroidManifest.xml").write_text(MANIFEST, encoding="utf-8")
        draw = work / "res/drawable"
        draw.mkdir(parents=True)
        for size, dims in SIZES.items():
            (draw / f"ic_plusone_{size}.xml").write_text(button(*dims), encoding="utf-8")
            (draw / f"global_count_bubble_{size}.xml").write_text(bubble(*dims), encoding="utf-8")
        subprocess.run([aapt, "package", "-M", "AndroidManifest.xml", "-S", "res",
                        "-I", ROOT / "framework/framework-res.apk", "-F", "res.apk"], cwd=work, check=True)
        # Fixed ZIP metadata and stored entries keep the payload reproducible.
        (ROOT / APK).parent.mkdir(exist_ok=True)
        with zipfile.ZipFile(work / "res.apk") as src, zipfile.ZipFile(ROOT / APK, "w") as dst:
            for name in sorted(src.namelist()):
                entry = zipfile.ZipInfo(name)
                entry.create_system = 3
                dst.writestr(entry, src.read(name))
    data = (ROOT / APK).read_bytes()
    path = ROOT / "manifest.json"
    manifest = json.loads(path.read_text(encoding="utf-8"))
    manifest["gms_resources"] = dict(path=APK, size=len(data), sha256=hashlib.sha256(data).hexdigest())
    path.write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
