#!/usr/bin/env bash
# 构建 Release 并打出 TrollStore 与越狱共用的 OGPlay-v<versionName>-ios-arm64.ipa。
#
# xcodebuild 不签名，随后用 ldid 自内向外签名：嵌入的 framework/dylib 只做 ad-hoc 签名，
# 主程序写入 Entitlements/OGPlay.entitlements。依赖：Xcode、ldid（brew install ldid）。
# 输出目录默认 ios/build/outputs，可用 OGPLAY_IOS_OUT 覆盖。
set -euo pipefail

script_dir=$(cd "$(dirname "$0")" && pwd)
ios_dir=$(dirname "$script_dir")
repo_dir=$(dirname "$ios_dir")
build_dir="$ios_dir/build"
out_dir="${OGPLAY_IOS_OUT:-$build_dir/outputs}"
entitlements="$ios_dir/Entitlements/OGPlay.entitlements"

fail() {
    echo "package_ipa: $*" >&2
    exit 1
}

for tool in xcodebuild ldid zip ditto plutil; do
    command -v "$tool" >/dev/null || fail "缺少 $tool"
done

read_property() {
    local value
    value=$(sed -n "s/^$1=//p" "$repo_dir/version.properties" | tr -d '[:space:]')
    [[ -n "$value" ]] || fail "version.properties 缺少 $1"
    printf '%s' "$value"
}
version_name=$(read_property versionName)
version_code=$(read_property versionCode)

xcodebuild \
    -project "$ios_dir/OGPlay.xcodeproj" \
    -target OGPlay \
    -configuration Release \
    -sdk iphoneos \
    SYMROOT="$build_dir/xcode" \
    OBJROOT="$build_dir/xcode/obj" \
    CODE_SIGNING_ALLOWED=NO \
    MARKETING_VERSION="$version_name" \
    CURRENT_PROJECT_VERSION="$version_code" \
    -quiet build

built_app="$build_dir/xcode/Release-iphoneos/OGPlay.app"
[[ -d "$built_app" ]] || fail "未找到构建产物 $built_app"

stage="$build_dir/ipa"
rm -rf "$stage"
mkdir -p "$stage/Payload"
ditto "$built_app" "$stage/Payload/OGPlay.app"
app="$stage/Payload/OGPlay.app"

bundle_executable() {
    plutil -extract CFBundleExecutable raw -o - "$1/Info.plist"
}

if [[ -d "$app/Frameworks" ]]; then
    while IFS= read -r -d '' item; do
        if [[ -d "$item" ]]; then
            ldid -S "$item/$(bundle_executable "$item")"
        else
            ldid -S "$item"
        fi
    done < <(find "$app/Frameworks" -mindepth 1 -maxdepth 1 \( -name '*.framework' -o -name '*.dylib' \) -print0)
fi

main_binary="$app/$(bundle_executable "$app")"
bundle_id=$(plutil -extract CFBundleIdentifier raw -o - "$app/Info.plist")
ldid -S"$entitlements" -I"$bundle_id" "$main_binary"
ldid -e "$main_binary" | grep -q '<key>dynamic-codesigning</key>' ||
    fail "主程序未写入 dynamic-codesigning"

mkdir -p "$out_dir"
ipa="$out_dir/OGPlay-v$version_name-ios-arm64.ipa"
rm -f "$ipa"
(cd "$stage" && zip -qry -X "$ipa" Payload)
echo "$ipa"
