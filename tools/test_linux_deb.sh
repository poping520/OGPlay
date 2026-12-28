#!/usr/bin/env bash
# Exercise the actual package manager without touching the host's package database or game library.
set -euo pipefail
deb=$(realpath "${1:?Usage: test_linux_deb.sh package.deb}")
version=$(dpkg-deb -f "$deb" Version)
[[ $(dpkg-deb -f "$deb" Package) == ogplay && $(dpkg-deb -f "$deb" Architecture) == amd64 ]]
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
root=$work/root
mkdir -p "$root/var/lib/dpkg/info" "$root/var/log"
# Copy dependency facts only, not host maintainer scripts or triggers.
cp /var/lib/dpkg/status "$root/var/lib/dpkg/status"
cp /var/lib/dpkg/info/*.list "$root/var/lib/dpkg/info/"
# The host may already have OGPlay installed. Start with a clean fixture.
sed -i '/^Package: ogplay$/,/^$/d' "$root/var/lib/dpkg/status"
package() { unshare -Ur dpkg --root="$root" --log="$work/dpkg.log" "$@"; }
export XDG_DATA_HOME="$root/home/test/.local/share"
data=$XDG_DATA_HOME/OGPlay
save=$data/library/org.ogplay.sweetshop/storage/data/save
mkdir -p "$(dirname "$save")"
printf 'save fixture\n' > "$save"
printf '# settings fixture\n' > "$data/config.toml"
sha256sum "$save" "$data/config.toml" > "$work/user.sha256"

# A previous install with an obsolete file and a replaced launcher.
old=$work/previous
mkdir -p "$old/DEBIAN" "$old/opt/OGPlay/bin"
dpkg-deb -f "$deb" | sed "s/^Version:.*/Version: $version~previous/" > "$old/DEBIAN/control"
touch "$old/opt/OGPlay/bin/obsolete" "$old/opt/OGPlay/bin/ogplay"
dpkg-deb --root-owner-group --build "$old" "$work/previous.deb"
package --install "$work/previous.deb"
test -f "$root/opt/OGPlay/bin/obsolete"
package --install "$deb"
(cd "$root" && md5sum --quiet --check var/lib/dpkg/info/ogplay.md5sums)
test ! -e "$root/opt/OGPlay/bin/obsolete"
[[ $(dpkg-query --admindir="$root/var/lib/dpkg" -W -f='${Version}' ogplay) == "$version" ]]
desktop=$root/usr/share/applications/ogplay.desktop
desktop-file-validate "$desktop"
grep -Fx 'Exec="/opt/OGPlay/bin/ogplay"' "$desktop"
grep -Fx 'Icon=ogplay' "$desktop"
for size in 48 128 256 512; do
    test -s "$root/usr/share/icons/hicolor/${size}x${size}/apps/ogplay.png"
done
for exe in ogplay ogplay-cli; do
    [[ $(realpath "$root/usr/bin/$exe") == "$root/opt/OGPlay/bin/$exe" ]]
    [[ $("$root/usr/bin/$exe" --version) == "OGPlay $(tr "~" - <<<"${version%-*}")" ]]
done
timeout 30 "$root/usr/bin/ogplay" --library-root "$work/smoke" --smoke-frames 3
test -s "$work/smoke/gui-smoke.png"
sha256sum --check "$work/user.sha256"
package --purge ogplay
test ! -e "$root/opt/OGPlay"
test ! -L "$root/usr/bin/ogplay"
test ! -e "$desktop"
sha256sum --check "$work/user.sha256"
