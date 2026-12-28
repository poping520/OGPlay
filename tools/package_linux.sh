#!/usr/bin/env bash
# Ubuntu 24.04 amd64. Build the release targets, or package a freshly built tree with --skip-build.
set -euo pipefail
umask 022
cd "$(dirname "$0")/.."
root=$PWD
revision=${OGPLAY_DEB_REVISION:-1}
[[ $revision =~ ^[1-9][0-9]*$ ]] || { echo "Invalid OGPLAY_DEB_REVISION" >&2; exit 1; }
[[ $(dpkg --print-architecture) == amd64 ]] || { echo "Expected amd64" >&2; exit 1; }
out=$root/out/releases
if [[ $# == 0 ]]; then
    CC=${CC:-clang-18} CXX=${CXX:-clang++-18} cmake --preset release -DOGPLAY_BUILD_GUI=ON -DOGPLAY_BUILD_WEBUI=ON
    cmake --build --preset release --target ogplay ogplay-cli --parallel "${CMAKE_BUILD_PARALLEL_LEVEL:-2}"
elif [[ $# != 1 || $1 != --skip-build ]]; then
    echo "Usage: $0 [--skip-build]" >&2
    exit 2
fi
# Release "0.7.0" or test build "0.7.0-dev.57+b5b82aa5f"; the binaries below must report the same.
version=$(cmake -DROOT="$root" -P cmake/BuildVersion.cmake)
[[ $version =~ ^[0-9]+\.[0-9]+\.[0-9]+(-dev\.[0-9]+\+[0-9a-f]+(\.dirty)?)?$ ]]
# dpkg sorts "~" before the end of the version, so 0.7.0 upgrades 0.7.0~dev.
export OGPLAY_DEB_VERSION="$(tr - "~" <<<"$version")-$revision"
name=ogplay_${OGPLAY_DEB_VERSION}_amd64.deb
grep -qx 'CMAKE_BUILD_TYPE:STRING=Release' build/release/CMakeCache.txt
cmake -DWEBUI_ROOT="$root/data/webui/gui" -DWEBUI_PLATFORM=Linux -P cmake/CheckWebUi.cmake
for part in dashboard controls; do
    cmake -DWEBUI_ROOT="$root/data/webui/$part" -P cmake/CheckWebUi.cmake
done
mkdir -p "$out"
work=$(mktemp -d "$out/.linux-deb.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT
export OGPLAY_DEB_ROOT="$work/debian/ogplay"
app=$OGPLAY_DEB_ROOT/opt/OGPlay
cmake --install build/release --component Runtime --prefix "$app"
for exe in ogplay ogplay-cli; do
    [[ $("$app/bin/$exe" --version) == "OGPlay $version" ]] || { echo "Stale $exe" >&2; exit 1; }
    mkdir -p "$OGPLAY_DEB_ROOT/usr/bin"
    ln -s "../../opt/OGPlay/bin/$exe" "$OGPLAY_DEB_ROOT/usr/bin/$exe"
done
install -Dm644 LICENSE "$OGPLAY_DEB_ROOT/usr/share/doc/ogplay/copyright"
python3 tools/linux_desktop.py --stage "$OGPLAY_DEB_ROOT"
python3 - "$app/bin/data" <<'PY'
import hashlib, json, sys
from pathlib import Path
data = Path(sys.argv[1])
android = data / "android/19"
manifest = json.loads((android / "manifest.json").read_text(encoding="utf-8"))
for item in [manifest[k] for k in ("boot_classpath", "framework_resources", "icu", "tzdata")] + manifest["libraries"]:
    path = android / item["path"]
    if hashlib.sha256(path.read_bytes()).hexdigest() != item["sha256"]:
        raise SystemExit(f"Android runtime digest mismatch: {path}")
for project in json.loads((data / "credits.json").read_text(encoding="utf-8"))["projects"]:
    for notice in project["notices"]:
        if "path" in notice and not (data / notice["path"]).is_file():
            raise SystemExit(f"Missing notice: {notice['path']}")
PY
cd "$work"
printf 'Source: ogplay\n\nPackage: ogplay\nArchitecture: amd64\n' > debian/control
# Scan host binaries only. Guest ARM ELF files in bin/data are not Debian dependencies.
base=debian/ogplay/opt/OGPlay
libs=()
for file in "$base"/lib/*.so*; do
    if [[ ! -L $file ]]; then libs+=("$file"); fi
done
mkdir debian/ogplay/DEBIAN
deps=$(dpkg-shlibdeps --warnings=1 -O -Sdebian/ogplay -l"$base/lib" \
    "$base"/bin/{ogplay,ogplay-cli,libvk_swiftshader.so} "${libs[@]}")
rmdir debian/ogplay/DEBIAN
[[ $deps == shlibs:Depends=?* ]]
export OGPLAY_DEB_DEPENDS="${deps#shlibs:Depends=}"
cpack --config "$root/cmake/LinuxPackaging.cmake"
dpkg-deb --info "$name"
sha256sum "$name" > "$name.sha256"
mv "$name" "$name.sha256" "$out/"
echo "$out/$name"
