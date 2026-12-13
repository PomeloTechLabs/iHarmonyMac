#!/usr/bin/env bash
set -euo pipefail

repo=$(cd "$(dirname "$0")/.." && pwd)
out="$repo/build/gpu-ohos"
src="$repo/build/gpu-src"
mkdir -p "$out" "$src"

while read -r name rev hash; do
    archive="$src/$name-$rev.tar.gz"
    tree="$src/$name"
    patch="$repo/gpu/patches/$name.patch"
    if [ ! -f "$archive" ]; then
        curl --fail --location --retry 3 \
            "https://codeload.github.com/steelbrain/$name/tar.gz/$rev" -o "$archive.part"
        mv "$archive.part" "$archive"
    fi
    printf '%s  %s\n' "$hash" "$archive" | sha256sum --check --status
    stamp=$(sha256sum "$patch" | cut -d ' ' -f1)
    if [ "$(cat "$tree/.iharmonymac-patch" 2>/dev/null || true)" != "$stamp" ]; then
        # Reset only the generated tree from this script's fixed output path.
        case "$(realpath -m "$tree")" in
            "$repo"/build/gpu-src/reims-vgpu|"$repo"/build/gpu-src/metal2vulkan) ;;
            *) echo "Unexpected GPU source directory" >&2; exit 1 ;;
        esac
        rm -rf -- "$tree"
        mkdir -p "$tree"
        tar -xzf "$archive" --strip-components=1 -C "$tree"
        (
            cd "$tree"
            git apply --no-index --check "$patch"
            git apply --no-index "$patch"
        )
        printf '%s\n' "$stamp" > "$tree/.iharmonymac-patch"
    fi
done <<'SOURCES'
reims-vgpu abc5591f05303feed659d4236edfdef15c03aec7 81e8d69daa936369f26b4efc193229b6b9c085201441b92d4408cc2b6a148d1f
metal2vulkan ea3ae5c095719234b213ec521b67e16b5dffc6d5 5fb1d7e0d8fb1f2ecf321e7cf66f4ad92541b2735759680b6fce170ee724530a
SOURCES

if [ "${1:-}" = --prepare-only ]; then exit 0; fi
: "${OHOS_NATIVE_SDK:?Set OHOS_NATIVE_SDK to the HarmonyOS native SDK directory}"
target=aarch64-unknown-linux-ohos
resource=$(find "$OHOS_NATIVE_SDK/llvm/lib/clang" -mindepth 1 -maxdepth 1 -type d | sort -V | tail -n 1)
test -n "$resource"
export OHOS_NATIVE_SDK
export IHARMONY_CLANG_RESOURCE="$resource"

cat > "$out/ohos-clang" <<'CLANG'
#!/usr/bin/env bash
exec clang --target=aarch64-unknown-linux-ohos --sysroot="$OHOS_NATIVE_SDK/sysroot" \
    -resource-dir "$IHARMONY_CLANG_RESOURCE" -L "$OHOS_NATIVE_SDK/llvm/lib/aarch64-linux-ohos" \
    --rtlib=compiler-rt -fuse-ld=lld "$@"
CLANG
chmod +x "$out/ohos-clang"
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_OHOS_LINKER="$out/ohos-clang"
export CC_aarch64_unknown_linux_ohos="$out/ohos-clang"
export AR_aarch64_unknown_linux_ohos=llvm-ar
export CARGO_TARGET_DIR="$repo/build/gpu-target"
export CARGO_PROFILE_RELEASE_LTO=false CARGO_PROFILE_RELEASE_DEBUG=0 CARGO_PROFILE_RELEASE_CODEGEN_UNITS=12

rv="$src/reims-vgpu"
cargo rustc --manifest-path "$rv/Cargo.toml" --release --target "$target" \
    -p reims-vgpu-c --lib --crate-type cdylib --no-default-features --features vulkan \
    -- -C link-arg=-Wl,-soname,libreims_vgpu.so > "$out/build.log" 2>&1 || {
    tail -n 35 "$out/build.log" >&2
    exit 1
}
llvm-strip --strip-unneeded "$CARGO_TARGET_DIR/$target/release/libreims_vgpu_c.so" -o "$out/libreims_vgpu.so"
mkdir -p "$out/include"
cp "$rv/crates/reims-vgpu-c/include/reims_vgpu.h" "$out/include/"
cp "$rv"/guest/kext/src/*.hpp "$out/include/"
cp "$rv"/crates/reims-vgpu-graphics/include/reims_graphics_wire*.h "$out/include/"
