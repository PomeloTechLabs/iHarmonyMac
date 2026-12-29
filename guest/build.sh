#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
set -euo pipefail
cd "$(dirname "$0")/.."
root=$PWD
dir="$root/guest"
out="$root/build/runtime"
work="$root/build/macos-container"
sdk="$work/macos-sdk/MacOSX26.1.sdk"
linker="$root/build/macos-linker/lld23/bin/ld64.lld"
[[ -d $sdk && -x $linker ]] || { echo 'Missing macOS SDK or ld64.lld' >&2; exit 2; }
mkdir -p "$out/mine-tlv" "$work"
cd "$work"
bash "$dir/build_callbacks.sh"
bash "$dir/build_audio_runtime.sh"
bash "$dir/build_video_runtime.sh"
for stem in minetlv minetlv_call minetlv_register cfabi sourceregister sourcecall swapabi swapcall swapregister \
            noteabi notecall noteregister pathabi pathcall pathregister auabi auregister caabi vtabi vtnative vtregister; do
  cp "guest-cxx/$stem.dylib" "$out/mine-tlv/"
done
bash "$dir/build_audio_driver.sh" "$root"
cp guest-audio/MineAudio.driver/Contents/MacOS/MineAudio "$out/mine-speaker"
cp guest-audio/MineAudio.driver/Contents/Info.plist "$out/mine-speaker.plist"
cp "$dir"/jobs/*.plist "$out/"
# Match the original iDroid license file's CRLF line endings in resfile.
sed 's/$/\r/' "$root/LICENSE" > "$out/iHarmony-LICENSE.txt"
clang -target arm64-apple-macos11 -Oz -ffreestanding -fno-stack-protector \
  -c "$root/tools/macos/mount_bindfs.c" -o mount_bindfs.o
"$linker" -arch arm64 -platform_version macos 11.0 27.2 -e _main \
  -o "$out/mine-mount-bindfs" mount_bindfs.o "$root/tools/macos/libSystem.tbd"
flags=(--target=arm64e-apple-macos15 -isysroot "$sdk" -O2 -fobjc-arc -Wall -Wextra -fuse-ld=lld --ld-path="$linker")
clang "${flags[@]}" -DMINE_BUNDLE_FILES "$dir/bundle_probe.m" \
  -framework Foundation -framework CoreServices -o "$out/mine-tlv/bundlefiles"
clang "${flags[@]}" -fblocks "$dir/desktop_network.m" -framework Foundation -framework SystemConfiguration \
  -framework CoreFoundation -framework Network -o "$out/mine-tlv/mine-desktop-network"
for check in check_icon_rep check_dock_window; do
  clang -std=c11 -Wall -Wextra -Werror "$dir/$check.c" -o "$work/$check"
  "$work/$check"
done
clang --target=arm64e-apple-macos15.4 -isysroot "$sdk" -O2 -fblocks -fobjc-arc \
  -Wall -Wextra -fuse-ld=lld --ld-path="$linker" "$dir/desktop_backdrop.m" \
  -framework AppKit -framework Foundation -framework CoreGraphics \
  -o "$out"/mine-desktop-backdrop
clang --target=arm64e-apple-macos12 -isysroot "$sdk" -O2 -fblocks -fobjc-arc \
  -Wall -Wextra -fuse-ld=lld --ld-path="$linker" "$dir/desktop_web_start.m" \
  -framework AppKit -framework Foundation -framework WebKit -framework CoreGraphics \
  -o "$out"/mine-web-start

mkdir -p "$work/portable"
bash "$dir/build_stream_probe.sh" "$work/portable"
cp portable/libmine_static_key.dylib portable/llvm-*-LICENSE.txt "$out/mine-tlv/"
cp portable/libmine_isolated.dylib "$out/mine-tlv/cxx.so"
