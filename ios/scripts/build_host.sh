#!/bin/bash
set -euo pipefail
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"
repo=$(dirname "$SRCROOT")
build="$OGPLAY_NATIVE_DIR"
case "$OGPLAY_CPU" in
    fastarm) preset=ios-fastarm ;;
    jit) preset=ios-fastarm-jit ;;
    dynarmic) preset=ios-arm64 ;;
    *) echo "error: unknown OGPLAY_CPU $OGPLAY_CPU" >&2; exit 1 ;;
esac
frameworks="$TARGET_BUILD_DIR/$FRAMEWORKS_FOLDER_PATH"
resources="$TARGET_BUILD_DIR/$UNLOCALIZED_RESOURCES_FOLDER_PATH"

cd "$repo"
cmake --preset "$preset" -B "$build" -DCMAKE_OSX_SYSROOT="$SDKROOT" \
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$IPHONEOS_DEPLOYMENT_TARGET" \
    -DCMAKE_BUILD_TYPE="$CONFIGURATION" -DOGPLAY_IOS_PROBE=OFF \
    -DOGPLAY_IOS_HOST_SELFTEST="${OGPLAY_IOS_HOST_SELFTEST:-OFF}"
cmake --build "$build" --target OGPlayHost

for file in bootdex.jar framework-res.apk; do
    if [[ ! -s "$build/data/android/19/framework/$file" ]]; then
        echo "error: missing API 19 $file, see tools/README.md" >&2
        exit 1
    fi
done
mkdir -p "$frameworks" "$resources/data"
rsync -a --delete "$build/data/" "$resources/data/"
for source in "$build/OGPlayHost.framework" \
    "$repo/third_party/ffmpeg-prebuilt/ios-arm64/lib/ogplay_ffmpeg.framework" \
    "$repo"/third_party/angle-prebuilt/ios-arm64/release/lib/{libEGL,libGLESv2}.framework; do
    dest="$frameworks/$(basename "$source")"
    ditto "$source" "$dest"
    if [[ "$CODE_SIGNING_ALLOWED" == YES ]]; then
        codesign --force --sign "$EXPANDED_CODE_SIGN_IDENTITY" "$dest"
    fi
done
