#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
src=$PWD/../../guest
out=$PWD/guest-cxx
sdk=$PWD/macos-sdk/MacOSX26.1.sdk
lld=$PWD/../macos-linker/lld23/bin/ld64.lld
mkdir -p "$out"
cd "$out"
flags=(-dynamiclib -isysroot "$sdk" -O2 -Wall -Wextra -Werror -fuse-ld=lld --ld-path="$lld" "$src/video_runtime.c")
clang --target=arm64e-apple-macos15 "${flags[@]}" -DMINE_VIDEO_REGISTER -framework VideoToolbox \
  -framework CoreMedia -framework CoreFoundation \
  -Wl,-install_name,@loader_path/vtregister.dylib -o vtregister.dylib
clang --target=arm64-apple-macos15 "${flags[@]}" vtregister.dylib \
  -Wl,-install_name,@loader_path/vtabi.dylib,-reexport_framework,VideoToolbox,-compatibility_version,1.0,-current_version,3285.11.5 -o vtabi.dylib
clang --target=arm64e-apple-macos15 "${flags[@]}" -DMINE_VIDEO_NATIVE vtregister.dylib \
  -Wl,-install_name,@loader_path/vtnative.dylib,-reexport_framework,VideoToolbox,-compatibility_version,1.0,-current_version,3285.11.5 -o vtnative.dylib
llvm-nm --defined-only --format=darwin vtabi.dylib | grep '_VTDecompressionSessionCreate$'
llvm-nm --defined-only --format=darwin vtnative.dylib | grep '_VTDecompressionSessionCreate$'
llvm-nm --undefined-only --format=darwin vtnative.dylib | grep '_mine_video_native_create .*from vtregister'
llvm-nm --undefined-only --format=darwin vtregister.dylib | grep '_VTDecompressionSessionCreate .*from VideoToolbox'
if [[ -n ${1:-} ]]; then
  [[ $1 = /* && -d $1 ]] || exit 2
  for file in vtabi.dylib vtregister.dylib vtnative.dylib; do
    cp "$file" "$1/"
    cmp "$file" "$1/$file"
  done
fi
