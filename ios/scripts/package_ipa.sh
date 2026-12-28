#!/usr/bin/env bash
# 构建 Release 并打出 TrollStore 与越狱共用的 OGPlay-v<版本>-ios-arm64.ipa，
# 测试版的 <版本> 形如 0.7.0-dev.57+b5b82aa5f（见 cmake/BuildVersion.cmake），Info.plist 始终只写纯数字 versionName。
#
# xcodebuild 不签名，随后用 codesign 自内向外签名：嵌入的 framework/dylib 只做 ad-hoc 签名，
# 主程序写入 Entitlements/OGPlay.entitlements。依赖：Xcode。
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

export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"
for tool in cmake xcodebuild codesign zip ditto plutil; do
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
build_version=$(cmake -DROOT="$repo_dir" -P "$repo_dir/cmake/BuildVersion.cmake")

xcodebuild \
    -project "$ios_dir/OGPlay.xcodeproj" \
    -target OGPlay \
    -configuration Release \
    -sdk iphoneos \
    SYMROOT="$build_dir/xcode" \
    OBJROOT="$build_dir/xcode/obj" \
    OGPLAY_CPU=dynarmic \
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

if [[ -d "$app/Frameworks" ]]; then
    while IFS= read -r -d '' item; do
        codesign --force --sign - --timestamp=none "$item"
    done < <(find "$app/Frameworks" -mindepth 1 -maxdepth 1 \( -name '*.framework' -o -name '*.dylib' \) -print0)
fi

# Sign the entire bundle so Info.plist and resources are sealed as well as executable pages.
codesign --force --sign - --timestamp=none --entitlements "$entitlements" "$app"
codesign --verify --strict --deep "$app"
signed="$stage/signed.plist"
codesign --display --entitlements - --xml "$app" >"$signed"
if plutil -extract dynamic-codesigning raw -o - "$signed" >/dev/null 2>&1; then
    fail "TrollStore 包不能包含 dynamic-codesigning"
fi
for key in get-task-allow com.apple.developer.kernel.extended-virtual-addressing com.apple.developer.kernel.increased-memory-limit; do
    [[ "$(/usr/libexec/PlistBuddy -c "Print :$key" "$signed")" == true ]] || fail "主程序缺少 $key"
done

mkdir -p "$out_dir"
ipa="$out_dir/OGPlay-v$build_version-ios-arm64.ipa"
rm -f "$ipa"
(cd "$stage" && zip -qry -X "$ipa" Payload)
echo "$ipa"
