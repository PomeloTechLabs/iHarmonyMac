#!/usr/bin/env bash
# Build from the standalone project, with Go 1.26 and Linux Clang in PATH.
set -euo pipefail
if [[ $# != 3 ]]; then
    echo "usage: build_restore_library.sh OHOS_NATIVE REPO_ROOT OUTPUT_DIR" >&2
    exit 2
fi
native=$(realpath "$1")
staged=$(realpath "$2")
out=$(realpath "$3")
test -f "$native/sysroot/usr/include/pthread.h"
test -f "$staged/tools/fwprep/restore_library.go"
export MINE_RESTORE_SYSROOT="$native/sysroot"
export MINE_RESTORE_LLVM="$native/llvm/lib"
export MINE_RESTORE_CLANG="$(find "$MINE_RESTORE_LLVM/clang" -mindepth 1 -maxdepth 1 -type d | sort -V | tail -1)"
export CGO_ENABLED=1 GOOS=linux GOARCH=arm64
export CC="$out/mine-restore-cc"
cat >"$CC" <<'EOF'
#!/bin/sh
exec clang --target=aarch64-linux-ohos --sysroot="$MINE_RESTORE_SYSROOT" \
    -resource-dir "$MINE_RESTORE_CLANG" -L"$MINE_RESTORE_LLVM/aarch64-linux-ohos" \
    -fuse-ld=lld -nostartfiles -Qunused-arguments "$@"
EOF
chmod 755 "$CC"
python3 "$(dirname "$0")/restore_tls_overlay.py" "$(go env GOROOT)" "$out"
cd "$staged/tools/fwprep"
go build -overlay="$out/overlay.json" -trimpath -tags mine_restore_library -buildmode=c-shared \
    -ldflags='-s -w -extldflags=-Wl,-soname,libmine_restore.so,-z,max-page-size=16384' \
    -o "$out/libmine_restore.so" .
readelf -rW "$out/libmine_restore.so" > "$out/restore-relocations.txt"
grep -q AARCH64_TLSDESC "$out/restore-relocations.txt"
if grep -q AARCH64_TLS_TPREL "$out/restore-relocations.txt"; then
    echo "Initial-exec TLS is incompatible with the HarmonyOS child loader" >&2
    exit 1
fi
rm -f "$out/restore-relocations.txt"
