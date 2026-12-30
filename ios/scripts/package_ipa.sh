#!/usr/bin/env bash
# 默认打出普通版 .ipa（需自行重签）和 TrollStore/越狱版 .tipa。传 standard 或 trollstore 可单独打包。
# TrollStore 版默认使用 Dynarmic，OGPLAY_IOS_TROLLSTORE_CPU=jit 改用 FastArm JIT，文件名带 -jit。
# 测试版的 <版本> 形如 0.7.0-dev.57+b5b82aa5f（见 cmake/BuildVersion.cmake），Info.plist 始终只写纯数字 versionName。
#
# xcodebuild 不签名，随后用 codesign 自内向外签名：嵌入的 framework/dylib 只做 ad-hoc 签名，
# 仅 TrollStore 主程序写入 Entitlements/OGPlay.entitlements。依赖：Xcode。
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

case "$#:${1:-}" in
    0:) variants=(standard trollstore) ;;
    1:standard|1:trollstore) variants=("$1") ;;
    *) fail "用法：$0 [standard|trollstore]" ;;
esac
trollstore_cpu="${OGPLAY_IOS_TROLLSTORE_CPU:-dynarmic}"
[[ "$trollstore_cpu" == dynarmic || "$trollstore_cpu" == jit ]] ||
    fail "OGPLAY_IOS_TROLLSTORE_CPU 只能是 dynarmic 或 jit"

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

mkdir -p "$out_dir"
out_dir=$(cd "$out_dir" && pwd)

package_ipa() {
    local variant=$1 cpu=fastarm suffix=.ipa
    if [[ "$variant" == trollstore ]]; then
        cpu=$trollstore_cpu
        suffix=-trollstore.tipa
        [[ "$cpu" == dynarmic ]] || suffix=-trollstore-$cpu.tipa
    fi
    local xcode_dir="$build_dir/xcode/$cpu"
    local built_app stage app item signed key ipa

    xcodebuild \
        -project "$ios_dir/OGPlay.xcodeproj" \
        -target OGPlay \
        -configuration Release \
        -sdk iphoneos \
        SYMROOT="$xcode_dir" \
        OBJROOT="$xcode_dir/obj" \
        OGPLAY_CPU="$cpu" \
        CODE_SIGNING_ALLOWED=NO \
        MARKETING_VERSION="$version_name" \
        CURRENT_PROJECT_VERSION="$version_code" \
        -quiet build

    built_app="$xcode_dir/Release-iphoneos/OGPlay.app"
    [[ -d "$built_app" ]] || fail "未找到构建产物 $built_app"

    stage="$build_dir/ipa/$cpu"
    rm -rf "$stage"
    mkdir -p "$stage/Payload"
    ditto "$built_app" "$stage/Payload/OGPlay.app"
    app="$stage/Payload/OGPlay.app"

    if [[ -d "$app/Frameworks" ]]; then
        while IFS= read -r -d '' item; do
            codesign --force --sign - --timestamp=none "$item"
        done < <(find "$app/Frameworks" -mindepth 1 -maxdepth 1 \( -name '*.framework' -o -name '*.dylib' \) -print0)
    fi

    if [[ "$variant" == trollstore ]]; then
        codesign --force --sign - --timestamp=none --entitlements "$entitlements" "$app"
    else
        codesign --force --sign - --timestamp=none "$app"
    fi
    codesign --verify --strict --deep "$app"
    signed="$stage/signed.plist"
    codesign --display --entitlements - --xml "$app" >"$signed"
    if plutil -extract dynamic-codesigning raw -o - "$signed" >/dev/null 2>&1; then
        fail "发布包不能包含 dynamic-codesigning"
    fi
    if [[ "$variant" == standard && -s "$signed" ]]; then
        fail "普通版不应包含额外权限"
    fi
    if [[ "$variant" == trollstore ]]; then
        for key in get-task-allow com.apple.developer.kernel.extended-virtual-addressing com.apple.developer.kernel.increased-memory-limit; do
            [[ "$(/usr/libexec/PlistBuddy -c "Print :$key" "$signed")" == true ]] || fail "主程序缺少 $key"
        done
    fi

    ipa="$out_dir/OGPlay-v$build_version-ios-arm64$suffix"
    (cd "$stage" && zip -qry -X package.ipa Payload)
    mv -f "$stage/package.ipa" "$ipa"
    echo "$ipa"
}

for variant in "${variants[@]}"; do
    package_ipa "$variant"
done
