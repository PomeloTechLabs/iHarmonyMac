#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
src=$PWD/../../guest
out=$PWD/guest-cxx
sdk=$PWD/macos-sdk/MacOSX26.1.sdk
lld=$PWD/../macos-linker/lld23/bin/ld64.lld
mkdir -p "$out"
cd "$out"
flags=(-dynamiclib -isysroot "$sdk" -O2 -Wall -Wextra -Werror -fuse-ld=lld --ld-path="$lld" "$src/audio_runtime.c")
clang --target=arm64e-apple-macos15 "${flags[@]}" -framework AudioToolbox -framework CoreAudio \
  -Wl,-install_name,@loader_path/auregister.dylib -o auregister.dylib
clang --target=arm64-apple-macos15 "${flags[@]}" auregister.dylib \
  -Wl,-install_name,@loader_path/auabi.dylib,-reexport_framework,AudioToolbox,-compatibility_version,1.0,-current_version,1000.0 -o auabi.dylib
clang --target=arm64-apple-macos15 "${flags[@]}" -DMINE_CORE_AUDIO auregister.dylib \
  -Wl,-install_name,@loader_path/caabi.dylib,-reexport_framework,CoreAudio,-compatibility_version,1.0,-current_version,1000.0 -o caabi.dylib
llvm-nm --defined-only --format=darwin caabi.dylib | grep '_AudioDeviceCreateIOProcID$'
llvm-nm --undefined-only --format=darwin auregister.dylib | grep '_AudioDeviceCreateIOProcID .*from CoreAudio'
llvm-nm --defined-only --format=darwin auabi.dylib | grep '_AudioUnitSetProperty$'
llvm-nm --undefined-only --format=darwin auregister.dylib | grep '_AudioUnitSetProperty .*from AudioToolbox'
if [[ -n ${1:-} ]]; then
  [[ $1 = /* && -d $1 ]] || exit 2
  for file in auabi.dylib auregister.dylib caabi.dylib; do
    cp "$file" "$1/"
    cmp "$file" "$1/$file"
  done
fi
