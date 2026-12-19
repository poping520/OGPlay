#!/bin/bash
# Builds, installs and runs the Release benchmark app on a connected device with Xcode automatic signing.
# Usage: run_device.sh <device udid> <team id> [benchmark arguments]
# Registers the device with the team if needed. The developer must be trusted once on the device:
# Settings > General > VPN & Device Management. BUNDLE_ID overrides the bundle identifier.
set -euo pipefail

if [ $# -lt 2 ]; then
    sed -n '2,5p' "$0"
    exit 2
fi
device="$1"
team="$2"
shift 2
bundle="${BUNDLE_ID:-org.poping520.fastarm.bench}"
source_dir="$(cd "$(dirname "$0")/../.." && pwd)"
build_dir="${FASTARM_IOS_BUILD:-$source_dir/../../build/fastarm-ios}"

cmake -S "$source_dir" -B "$build_dir" -G Xcode -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_ARCHITECTURES=arm64 \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=14.0 -DFASTARM_IOS_TEAM="$team" -DFASTARM_IOS_BUNDLE_ID="$bundle" >/dev/null
xcodebuild -project "$build_dir/FastArm.xcodeproj" -scheme fastarm_ios_bench -configuration Release \
    -destination "id=$device" -allowProvisioningUpdates -allowProvisioningDeviceRegistration -quiet
xcrun devicectl device install app --device "$device" "$build_dir/Release-iphoneos/fastarm_ios_bench.app"

# devicectl launches without a debugger and only forwards stdout. The app stays open when it is done.
log="$(mktemp)"
trap 'rm -f "$log"' EXIT
xcrun devicectl device process launch --console --terminate-existing --device "$device" "$bundle" "$@" >"$log" 2>&1 &
launcher=$!
printed=0
while true; do
    running=1
    kill -0 "$launcher" 2>/dev/null || running=0
    total=$(wc -l <"$log")
    if [ "$total" -gt "$printed" ]; then
        sed -n "$((printed + 1)),${total}p" "$log"
        printed=$total
    fi
    if grep -q '^done:' "$log"; then
        kill "$launcher" 2>/dev/null || true
        grep -q '^done: ok' "$log"
        exit
    fi
    [ "$running" = 1 ] || exit 1
    sleep 1
done
