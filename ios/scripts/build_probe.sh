#!/bin/bash
set -euo pipefail
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"
repo=$(dirname "$SRCROOT")
build="$SRCROOT/build/probe/$CONFIGURATION"
frameworks="$TARGET_BUILD_DIR/$FRAMEWORKS_FOLDER_PATH"

cmake -S "$repo" -B "$build" -G Ninja \
    -DOGPLAY_IOS_PROBE=ON -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_SYSTEM_PROCESSOR=arm64 \
    -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_SYSROOT="$SDKROOT" \
    -DCMAKE_OSX_DEPLOYMENT_TARGET="$IPHONEOS_DEPLOYMENT_TARGET" \
    -DCMAKE_BUILD_TYPE="$CONFIGURATION"
cmake --build "$build" --target OGPlayProbe

mkdir -p "$frameworks"
for source in "$repo"/third_party/angle-prebuilt/ios-arm64/release/lib/{libEGL,libGLESv2}.framework; do
    dest="$frameworks/$(basename "$source")"
    ditto "$source" "$dest"
    if [[ "$CODE_SIGNING_ALLOWED" == YES ]]; then
        codesign --force --sign "$EXPANDED_CODE_SIGN_IDENTITY" "$dest"
    fi
done
