#!/bin/sh
set -eu

repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ "$(uname -s)" = Darwin ]; then
    default_sdk="$HOME/Library/Android/sdk"
else
    default_sdk="$HOME/Android/Sdk"
fi
android_sdk=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-$default_sdk}}

if [ -n "${ANDROID_NDK_HOME:-}" ] && [ -f "$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" ]; then
    ndk_dir="$ANDROID_NDK_HOME"
elif [ -f "$android_sdk/ndk/28.2.13676358/build/cmake/android.toolchain.cmake" ]; then
    ndk_dir="$android_sdk/ndk/28.2.13676358"
else
    ndk_dir=$(ls -1d "$android_sdk"/ndk/* 2>/dev/null | sort -V | tail -n 1 || true)
fi

if [ -x "$android_sdk/cmake/3.22.1/bin/cmake" ] && [ -x "$android_sdk/cmake/3.22.1/bin/ninja" ]; then
    cmake_exe="$android_sdk/cmake/3.22.1/bin/cmake"
    ninja_exe="$android_sdk/cmake/3.22.1/bin/ninja"
else
    cmake_exe=$(command -v cmake || true)
    ninja_exe=$(command -v ninja || true)
fi

if [ -z "$ndk_dir" ] || [ ! -f "$ndk_dir/build/cmake/android.toolchain.cmake" ]; then
    printf '%s\n' 'Set ANDROID_HOME or ANDROID_NDK_HOME to an Android NDK (recommended: 28.2.13676358).' >&2
    exit 1
fi
if [ -z "$cmake_exe" ] || [ -z "$ninja_exe" ]; then
    printf '%s\n' 'CMake (>= 3.22) and Ninja are required.' >&2
    exit 1
fi

build_dir="$repo_dir/build"
"$cmake_exe" -S "$repo_dir" -B "$build_dir/cmake" -G Ninja \
    "-DCMAKE_MAKE_PROGRAM=$ninja_exe" \
    "-DCMAKE_TOOLCHAIN_FILE=$ndk_dir/build/cmake/android.toolchain.cmake" \
    -DCMAKE_BUILD_TYPE=Release \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-35 -DANDROID_STL=c++_static >&2
"$cmake_exe" --build "$build_dir/cmake" --target hyperroundcorners system_packages hwui_cache >&2

staging_dir=$(mktemp -d "$build_dir/package.XXXXXX")
trap 'rm -rf -- "$staging_dir"' EXIT
trap 'exit 1' HUP INT TERM
"$cmake_exe" --install "$build_dir/cmake" --strip --prefix "$staging_dir/module" >&2

module_version=$(sed -n 's/^version=//p' "$repo_dir/module/module.prop")
archive_name="HyperRoundCorners-$module_version.zip"
(
    cd "$staging_dir/module"
    zip -q -X -r "$staging_dir/$archive_name" \
        module.prop customize.sh post-fs-data.sh service.sh system-packages hwui-cache zn_modules.txt skip_mount zygisk webroot licenses
)
mv -f -- "$staging_dir/$archive_name" "$build_dir/$archive_name"
printf '%s\n' "$build_dir/$archive_name"
