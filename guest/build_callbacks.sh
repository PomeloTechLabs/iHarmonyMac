#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run from build/macos-container. Each ABI module links against its paired registrar.
set -euo pipefail
src="$PWD/../../guest"
sdk="$PWD/macos-sdk/MacOSX26.1.sdk"
lld="$PWD/../macos-linker/lld23/bin/ld64.lld"
out="$PWD/guest-cxx"
mkdir -p "$out"
cd "$out"

# tlv
flags=(-isysroot "$sdk" -fblocks -O2 -Wall -Wextra -fuse-ld=lld --ld-path="$lld")
plain=(clang --target=arm64-apple-macos15 "${flags[@]}")
native=(clang --target=arm64e-apple-macos15 "${flags[@]}")
clang --target=arm64-apple-macos15 -isysroot "$sdk" -O2 -Wall -Wextra \
  -Xclang -fptrauth-intrinsics -Xclang -fptrauth-auth-traps \
  -c "$src/dynamic_lookup.c" -o dynamic_lookup.o
"${plain[@]}" -DMINE_TLV_CALL -dynamiclib "$src/tlv_runtime.c" dynamic_lookup.o \
  -Wl,-install_name,@loader_path/minetlv_call.dylib -o minetlv_call.dylib
clang++ --target=arm64e-apple-macos15 -isysroot "$sdk" -std=c++17 -O2 -Wall -Wextra -fblocks -fno-rtti -fno-exceptions \
  -c "$src/notify_dispatch_register.cpp" -o notify_dispatch_register.o
clang++ --target=arm64e-apple-macos15 -isysroot "$sdk" -std=c++17 -O2 -Wall -Wextra -Werror \
  -fblocks -fno-objc-arc -fno-rtti -fno-exceptions -fno-objc-exceptions \
  -c "$src/metal_handler_register.mm" -o metal_handler_register.o
"${native[@]}" -DMINE_TLV_REGISTER -dynamiclib "$src/tlv_runtime.c" notify_dispatch_register.o \
  metal_handler_register.o minetlv_call.dylib -lobjc \
  -Wl,-install_name,@loader_path/minetlv_register.dylib -o minetlv_register.dylib
llvm-nm --defined-only --extern-only --just-symbol-name minetlv_register.dylib | grep -Fx '_OBJC_CLASS_$_MineMetalHandlersV1'
for operation in save invoke; do
  llvm-nm --format=darwin --undefined-only minetlv_register.dylib | grep "_mine_${operation}_metal_handler .*from minetlv_call"
done
"${plain[@]}" -dynamiclib "$src/tlv_runtime.c" minetlv_register.dylib minetlv_call.dylib \
  -Wl,-install_name,@loader_path/minetlv.dylib,-reexport-lSystem,-compatibility_version,1.0,-current_version,1359.40.3 -o minetlv.dylib
llvm-nm --defined-only --extern-only --just-symbol-name minetlv.dylib | grep -Fx _dlsym
llvm-nm --format=darwin --undefined-only minetlv_call.dylib | grep '_dlsym .*from libSystem'

# source
flags=(-fblocks -isysroot "$sdk" -O2 -Wall -Wextra -fuse-ld=lld --ld-path="$lld")
plain=(clang --target=arm64-apple-macos15 "${flags[@]}")
native=(clang --target=arm64e-apple-macos15 "${flags[@]}")
module=(-dynamiclib "$src/source_runtime.c" "$src/event_runtime.c" "$src/event_port_runtime.c")
"${plain[@]}" "${module[@]}" -DMINE_SOURCE_CALL -Wl,-install_name,@loader_path/sourcecall.dylib -o sourcecall.dylib
clang++ --target=arm64e-apple-macos15 -isysroot "$sdk" -std=c++17 -O2 -Wall -Wextra -fblocks \
  -fno-exceptions -fno-rtti -c "$src/event_block_register.cpp" -o event_block_register.o
"${native[@]}" "${module[@]}" -DMINE_SOURCE_REGISTER event_block_register.o sourcecall.dylib -framework CoreFoundation \
  -Wl,-install_name,@loader_path/sourceregister.dylib -o sourceregister.dylib
"${plain[@]}" "${module[@]}" sourceregister.dylib \
  -Wl,-install_name,@loader_path/cfabi.dylib,-reexport_framework,CoreFoundation,-compatibility_version,150.0,-current_version,4109.1.255 -o cfabi.dylib

# swap
flags=(-I"$out" -isysroot "$sdk" -O2 -Wall -Wextra -fuse-ld=lld --ld-path="$lld")
printf 'SLOT(%d)\n' {0..511} > swap_slots.inc
plain=(clang --target=arm64-apple-macos15 "${flags[@]}")
native=(clang --target=arm64e-apple-macos15 "${flags[@]}")
module=(-dynamiclib "$src/objc_swap_runtime.c")
entries="$src/objc_swap_entries.S"
"${plain[@]}" "${module[@]}" "$entries" -DMINE_SWAP_CALL -Wl,-install_name,@loader_path/swapcall.dylib -o swapcall.dylib
"${native[@]}" "${module[@]}" "$entries" -DMINE_SWAP_REGISTER swapcall.dylib -lobjc \
  -Wl,-install_name,@loader_path/swapregister.dylib -o swapregister.dylib
"${plain[@]}" "${module[@]}" swapregister.dylib swapcall.dylib minetlv_register.dylib \
  -Wl,-install_name,@loader_path/swapabi.dylib,-reexport-lobjc,-compatibility_version,1.0,-current_version,228.0 -o swapabi.dylib
llvm-nm --defined-only --extern-only --just-symbol-name swapabi.dylib | grep -Fx _objc_retainBlock

# notification
flags=(-isysroot "$sdk" -fobjc-arc -O2 -Wall -Wextra -fuse-ld=lld --ld-path="$lld")
plain=(clang --target=arm64-apple-macos15 "${flags[@]}")
native=(clang --target=arm64e-apple-macos15 "${flags[@]}")
module=(-dynamiclib "$src/notification_runtime.m")
entry="$src/notification_entry.S"
"${plain[@]}" "${module[@]}" "$entry" -DMINE_NOTICE_CALL -lobjc \
  -Wl,-install_name,@loader_path/notecall.dylib -o notecall.dylib
"${native[@]}" "${module[@]}" -DMINE_NOTICE_REGISTER notecall.dylib minetlv_call.dylib -framework Foundation -lobjc \
  -Wl,-install_name,@loader_path/noteregister.dylib -o noteregister.dylib
"${plain[@]}" "${module[@]}" "$entry" noteregister.dylib notecall.dylib minetlv_register.dylib minetlv_call.dylib \
  -Wl,-install_name,@loader_path/noteabi.dylib,-reexport_library,swapabi.dylib,-compatibility_version,1.0,-current_version,228.0 -o noteabi.dylib

# monitor
flags=(-isysroot "$sdk" -O2 -fobjc-arc -Wall -Wextra -fuse-ld=lld --ld-path="$lld")
plain=(clang --target=arm64-apple-macos15 "${flags[@]}")
native=(clang --target=arm64e-apple-macos15 "${flags[@]}")
module=(-dynamiclib "$src/monitor_runtime.m")
"${plain[@]}" "${module[@]}" -DMINE_PATH_CALL -Wl,-install_name,@loader_path/pathcall.dylib -o pathcall.dylib
"${native[@]}" "${module[@]}" -DMINE_PATH_REGISTER pathcall.dylib notecall.dylib -framework Foundation -framework Network \
  -Wl,-install_name,@loader_path/pathregister.dylib -o pathregister.dylib
"${plain[@]}" "${module[@]}" pathregister.dylib \
  -Wl,-install_name,@loader_path/pathabi.dylib,-reexport_framework,Network,-compatibility_version,1.0,-current_version,5569.41.1 -o pathabi.dylib
