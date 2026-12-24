#!/usr/bin/env bash
# Reuse the prepared gpu/build-ohos.sh tree, guest SDK and Mach-O linker.
# The bundle is consumed by the local resource installer.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
export GIT_CEILING_DIRECTORIES="$root/build/gpu-src"
z="$root/build/macos-container"
src="$root/build/gpu-src/reims-vgpu/guest/bundle"
sdk="$z/macos-sdk/MacOSX26.1.sdk"
linker="$root/build/macos-linker/lld23/bin/ld64.lld"
out="$z/macos-metal"
dest="$root/build/runtime/arm64e/reims-graphics.bundle/Contents/MacOS"
patches="$root/gpu/patches"
[[ -d $sdk && -x $linker && -f $src/Makefile ]] || {
  echo 'Need prepared reims-vgpu, MacOSX26.1.sdk and lld23' >&2
  exit 1
}
cd "$src"
# Applying or reversing the overlay updates source mtimes, including on
# incremental switches back from QA. Refuse a partially applied patch.
overlay() {
  local file="$patches/$1.patch" wanted=$2
  if git apply --no-index --reverse --check "$file" 2>/dev/null; then
    if [[ $wanted == 0 ]]; then git apply --no-index --reverse "$file"; fi
  else
    git apply --no-index --check "$file"
    if [[ $wanted == 1 ]]; then git apply --no-index "$file"; fi
  fi
}
# The original universal plugin serves plain ARM64 clients. Native ARM64e
# uses a separate build with callback registration enabled.
legacy="$root/build/runtime/reims-graphics.bundle/Contents"
mkdir -p "$dest" "$legacy/MacOS"
for dir in "$legacy" "$(dirname "$dest")"; do
  mkdir -p "$dir/Resources"
  cp Info.plist "$dir/"
  : > "$dir/Resources/wire-version-3"
done
# An older diagnostic build may have left extra logging in this local tree.
if git apply --no-index --reverse --check "$patches/reims-guest-abba.patch" 2>/dev/null; then
  overlay reims-guest-abba 0
fi
overlay reims-guest-shapes 0
overlay reims-guest-metrics 0
overlay reims-guest-handlers 0
for arch in arm64 arm64e; do
  make -j6 bundle ARCH="$arch" SDK="$sdk" BUILD="$out-$arch" \
    CXX="clang++ --target=$arch-apple-macos11 -Wno-unused-command-line-argument -fuse-ld=lld -mlinker-version=1000 --ld-path=$linker" \
    BUNDLE_LDFLAGS= >"$z/guest-$arch.log" 2>&1 || { tail -20 "$z/guest-$arch.log" >&2; exit 1; }
done
llvm-lipo -create "$out-arm64/reims-graphics.bundle" "$out-arm64e/reims-graphics.bundle" \
  -output "$legacy/MacOS/reims-graphics"
overlay reims-guest-handlers 1
mkdir -p "$out" "$dest"
make -j6 bundle ARCH=arm64e SDK="$sdk" BUILD="$out" \
  CXX="clang++ --target=arm64e-apple-macos11 -Wno-unused-command-line-argument -fuse-ld=lld -mlinker-version=1000 --ld-path=$linker" \
  BUNDLE_LDFLAGS= >"$z/guest-metal-build.log" 2>&1 || {
  tail -20 "$z/guest-metal-build.log" >&2
  exit 1
}
bin=reims-graphics.bundle
python3 - "$out/$bin" <<'PY'
from pathlib import Path
import struct, sys
data = Path(sys.argv[1]).read_bytes()
magic, cpu, subtype, kind = struct.unpack_from("<4I", data)
if (magic, cpu, subtype & 0xffffff, kind) != (0xfeedfacf, 0x100000c, 2, 8):
    sys.exit("Expected a thin ARM64e bundle")
if b"MineMetalHandlersV1\0" not in data:
    sys.exit("Metal handler adapter missing from the guest bundle")
if b"/private/tmp/mine-metal-counts" in data:
    sys.exit("Unexpected Metal diagnostics")

PY
cp "$out/$bin" "$dest/reims-graphics"
sha256sum "$dest/reims-graphics"
