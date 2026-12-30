#!/usr/bin/env bash
# Build the in-process OHOS Vulkan presenter from pinned upstream sources.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
base="$root/build/gpu-src"
dest="$root/build/gpu-ohos"
patches="$root/gpu/patches"
sdk=${OHOS_NATIVE_SDK:-"/mnt/c/Program Files/Huawei/DevEco Studio/sdk/default/openharmony/native"}
target=aarch64-unknown-linux-ohos
export PATH="$HOME/.cargo/bin:$PATH" RUSTUP_TOOLCHAIN=stable
output=libreims_vgpu.so
unset MINE_TEST_GPU_CEILING MINE_TEST_GPU_STATIC_STATE MINE_TEST_GPU_RENDER_PASS MINE_TEST_GPU_MINIMAL MINE_TEST_X90_NOOPT
if [[ ${1:-} == --test-vulkan12 || ${1:-} == --test-x90 || ${1:-} == --test-x90-noopt ]]; then
  export MINE_TEST_GPU_CEILING=12 MINE_TEST_GPU_STATIC_STATE=1 MINE_TEST_GPU_RENDER_PASS=1
  output=libreims_vgpu-vulkan12-test.so
  if [[ $1 == --test-x90 ]]; then
    output=libreims_vgpu-x90-trace.so
  elif [[ $1 == --test-x90-noopt ]]; then
    export MINE_TEST_X90_NOOPT=1
    output=libreims_vgpu-x90-noopt.so
  fi
fi
# The third-party trees may be tarballs inside this checkout. Keep Git from
# finding the parent .git and silently skipping patches outside its current prefix.
export GIT_CEILING_DIRECTORIES="$base"
mkdir -p "$base" "$dest"
cd "$root"

# A fresh machine can use iHarmonyMac's pinned compatibility patches. Never
# overwrite an existing checkout. Incremental builds use only the local trees.
prepare_crate() {
  local name=$1 revision=$2 digest=$3 patch_digest=$4
  local tree="$base/$name" archive="$base/$name-$revision.tar.gz"
  local compat="$patches/$name.patch"
  if [[ -f "$tree/Cargo.toml" ]]; then return; fi
  sed 's/\r$//' "$compat" > "$base/$name.patch"
  printf '%s  %s\n' "$patch_digest" "$base/$name.patch" | sha256sum --check
  if [[ ! -f "$archive" ]]; then
    curl --fail --location --retry 3 "https://codeload.github.com/steelbrain/$name/tar.gz/$revision" -o "$archive.part"
    printf '%s  %s\n' "$digest" "$archive.part" | sha256sum --check
    mv "$archive.part" "$archive"
  fi
  printf '%s  %s\n' "$digest" "$archive" | sha256sum --check
  mkdir "$tree"
  tar -xzf "$archive" --strip-components=1 -C "$tree"
  (cd "$tree" && git apply --no-index "$base/$name.patch")
}

apply_once() (
  cd "$base/$1"
  local patch="$patches/$2.patch"
  shift 2
  if ! git apply --no-index "$@" --reverse --check "$patch" 2>/dev/null; then
    git apply --no-index "$@" --check "$patch"
    git apply --no-index "$@" "$patch"
  fi
)

# Some overlays replace hunks of earlier ones in the same stack. Resume
# after the newest installed overlay so the earlier checks see their own base.
apply_stack() {
  local crate=$1
  shift
  local stack=("$@") start=0 i
  for ((i=${#stack[@]}-1; i>=0; --i)); do
    if (cd "$base/$crate" &&
        git apply --no-index --reverse --check "$patches/${stack[i]}.patch" 2>/dev/null); then
      start=$((i+1))
      break
    fi
  done
  for ((i=start; i<${#stack[@]}; ++i)); do
    apply_once "$crate" "${stack[i]}"
  done
}

# The writer probe adds state to every command buffer. Keep release and
# normal development builds free of it, even after an incremental probe.
writer_probe() (
  case ${MINE_BUILD_GPU_TIMING:-0} in
    1) apply_once "$1" "$2" --ignore-space-change ;;
    0)
      cd "$base/$1"
      local patch="$patches/$2.patch"
      if ! git apply --no-index --ignore-space-change --check "$patch" 2>/dev/null; then
        git apply --no-index --ignore-space-change --reverse --check "$patch"
        git apply --no-index --ignore-space-change --reverse "$patch"
      fi ;;
    *) echo "MINE_BUILD_GPU_TIMING must be 0 or 1" >&2; exit 2 ;;
  esac
)
prepare_crate reims-vgpu abc5591f05303feed659d4236edfdef15c03aec7 \
  81e8d69daa936369f26b4efc193229b6b9c085201441b92d4408cc2b6a148d1f \
  db63a124d6739b1c756368c4fde912eaf06be7b7f36202792559d616e188d7de
prepare_crate metal2vulkan ea3ae5c095719234b213ec521b67e16b5dffc6d5 \
  5fb1d7e0d8fb1f2ecf321e7cf66f4ad92541b2735759680b6fce170ee724530a \
  896b88298cb7c7405cbf539388da1b91725b4bf131fd8f140192d054ca14abc9
# The final overlays touch command recording, prewarming and page tracking.
# Peel each independently before checking that earlier layers are intact.
for crate in metal2vulkan reims-vgpu; do
  patch="$patches/$crate-ohos-readonly.patch"
  if (cd "$base/$crate" && git apply --no-index --reverse --check "$patch" 2>/dev/null); then
    (cd "$base/$crate" && git apply --no-index --reverse "$patch")
  fi
done
for pair in metal2vulkan:metal2vulkan-ohos-prewarm reims-vgpu:reims-ohos-prewarm; do
  crate=${pair%%:*}
  patch="$patches/${pair#*:}.patch"
  if (cd "$base/$crate" && git apply --no-index --reverse --check "$patch" 2>/dev/null); then
    (cd "$base/$crate" && git apply --no-index --reverse "$patch")
  fi
done
apply_stack metal2vulkan metal2vulkan-ohos-int64 metal2vulkan-ohos-int64-narrow \
  metal2vulkan-ohos-int64-carry
# Imported Windows checkouts can have CRLF on Cargo.toml only.
if [[ ${MINE_BUILD_GPU_TIMING:-0} == 1 ]]; then
  if ! (cd "$base/metal2vulkan" && git apply --no-index --ignore-space-change --reverse --check "$patches/metal2vulkan-ohos-timing-defaults.patch" 2>/dev/null); then
    if (cd "$base/metal2vulkan" && git apply --no-index --reverse --check "$patches/metal2vulkan-ohos-perf-defaults.patch" 2>/dev/null); then
      (cd "$base/metal2vulkan" && git apply --no-index --reverse "$patches/metal2vulkan-ohos-perf-defaults.patch")
    fi
    apply_once metal2vulkan metal2vulkan-ohos-pool
    writer_probe metal2vulkan metal2vulkan-ohos-duration
    writer_probe metal2vulkan metal2vulkan-ohos-writer
    writer_probe metal2vulkan metal2vulkan-ohos-timing-defaults
  fi
else
  if (cd "$base/metal2vulkan" && git apply --no-index --ignore-space-change --reverse --check "$patches/metal2vulkan-ohos-timing-defaults.patch" 2>/dev/null); then
    (cd "$base/metal2vulkan" && git apply --no-index --ignore-space-change --reverse "$patches/metal2vulkan-ohos-timing-defaults.patch")
  fi
  if ! (cd "$base/metal2vulkan" && git apply --no-index --reverse --check "$patches/metal2vulkan-ohos-perf-defaults.patch" 2>/dev/null); then
    writer_probe metal2vulkan metal2vulkan-ohos-duration
  fi
  writer_probe metal2vulkan metal2vulkan-ohos-writer
  apply_stack metal2vulkan metal2vulkan-ohos-pool metal2vulkan-ohos-perf-defaults
fi
# Some existing GPU worktrees came from a Windows checkout.
runtime="$base/metal2vulkan/crates/metal2vulkan-runtime"
for source in "$runtime/Cargo.toml" "$runtime"/src/{lib,instance,floor,device,error,error/basis,pipeline,cache,reaper,render,render_pass,render_encoder,depth_stencil,own,blit/samples,memory,texture,surface,tests/floor,tests/feature_enables,tests/chroma_makes,tests/validation,tests/layouts,tests/draw,tests/render,tests/subgroup_sizes,arrays,encoder,tests/arrays,kernel_map,tests/kernel_map}.rs \
  "$runtime"/src/tests/{mod,cube_views,storage_levels}.rs \
  "$base/metal2vulkan/crates/metal2vulkan/src"/{lower/texture/slot,lower/texture/emit,pipeline/api_tests,pipeline/interface,cache/mod,cache/codec}.rs; do
  if grep -q $'\r$' "$source"; then sed -i 's/\r$//' "$source"; fi
done
# Keep overlapping runtime overlays in order for incremental and clean builds.
apply_stack metal2vulkan metal2vulkan-ohos-workgroup metal2vulkan-ohos-log \
  metal2vulkan-ohos-compile metal2vulkan-ohos-large metal2vulkan-ohos-vulkan12-report \
  metal2vulkan-ohos-gpu-profiles \
  metal2vulkan-ohos-static-state metal2vulkan-ohos-resource-queries metal2vulkan-ohos-bound-textures \
  metal2vulkan-ohos-defer-static-pipelines metal2vulkan-ohos-typed-slots \
  metal2vulkan-ohos-direct-slots metal2vulkan-ohos-storage-alias metal2vulkan-ohos-sample-pass \
  metal2vulkan-ohos-static-discard metal2vulkan-ohos-sampled-views metal2vulkan-ohos-direct-shapes \
  metal2vulkan-ohos-guarded-write metal2vulkan-ohos-nil-read-test metal2vulkan-ohos-guarded-direct
apply_stack metal2vulkan metal2vulkan-ohos-checkpoint metal2vulkan-ohos-checkpoint-refresh \
  metal2vulkan-ohos-static-cache metal2vulkan-ohos-static-cache-opt metal2vulkan-ohos-cache-persist
apply_stack metal2vulkan metal2vulkan-ohos-test-ceiling metal2vulkan-ohos-icd-fixture \
  metal2vulkan-ohos-icd-layouts metal2vulkan-ohos-icd-counters metal2vulkan-ohos-icd-minimal \
  metal2vulkan-ohos-icd-profile metal2vulkan-ohos-icd-image-query
apply_once metal2vulkan metal2vulkan-ohos-icd-full-features
cp "$patches/metal2vulkan-ohos-vulkan12.rs" "$runtime/src/ohos_vulkan12.rs"
apply_stack reims-vgpu reims-ohos-startup reims-ohos-gpu-profiles
x90_perf_applied() (
  cd "$base/reims-vgpu"
  git apply --no-index --reverse --check "$patches/reims-ohos-x90-perf.patch" 2>/dev/null
)
perf_memory_applied() (
  cd "$base/reims-vgpu"
  git apply --no-index --reverse --check "$patches/reims-ohos-perf-memory.patch" 2>/dev/null \
    || git apply --no-index --reverse --check "$patches/reims-ohos-x90-perf.patch" 2>/dev/null
)
apply_once reims-vgpu reims-ohos-cache
apply_once reims-vgpu reims-ohos-window
apply_once reims-vgpu reims-ohos-pacing
apply_once reims-vgpu reims-ohos-pool
apply_once reims-vgpu reims-ohos-pretransform
apply_once reims-vgpu reims-ohos-refresh
if ! perf_memory_applied; then
  apply_once reims-vgpu reims-ohos-queue
fi
if ! x90_perf_applied; then
  apply_once reims-vgpu reims-ohos-walk
  apply_once reims-vgpu reims-ohos-parts
fi
if ! perf_memory_applied; then
  apply_once reims-vgpu reims-ohos-whole
fi
writer_probe reims-vgpu reims-ohos-writer
# Check the stack together, as each overlay extends the earlier hunks.
page_stack_ready() (
  cd "$base/reims-vgpu"
  local stack=("$patches"/reims-ohos-{pages,merge,neon}.patch)
  if [[ ${1:-} == sparse ]]; then stack+=("$patches/reims-ohos-sparse.patch"); fi
  cat "${stack[@]}" | git apply --no-index --reverse --check -
)
if ! perf_memory_applied; then
  if ! page_stack_ready sparse 2>/dev/null; then
    if ! page_stack_ready 2>/dev/null; then
      if ! (cd "$base/reims-vgpu" && git apply --no-index --reverse --check "$patches/reims-ohos-merge.patch" 2>/dev/null); then
        apply_once reims-vgpu reims-ohos-pages
        apply_once reims-vgpu reims-ohos-merge
      fi
      apply_once reims-vgpu reims-ohos-neon
      page_stack_ready
    fi
    apply_once reims-vgpu reims-ohos-sparse
    page_stack_ready sparse
  fi
  apply_once reims-vgpu reims-ohos-perf-memory
fi
if ! x90_perf_applied; then
  apply_once reims-vgpu reims-ohos-control
fi
# rt_window's successful swap branch builds on the draw diagnostics.
# The release overlay extends the swap hunks in present.rs only. On a
# prepared checkout verify the independent window and draw hunks too.
if (cd "$base/reims-vgpu" && git apply --no-index --reverse --check "$patches/reims-ohos-frames.patch" 2>/dev/null); then
  # Frame tracing extends the release and swap callbacks in present.rs.
  (cd "$base/reims-vgpu" && git apply --no-index --reverse --check \
    --exclude=crates/reims-vgpu/src/graphics/present.rs "$patches/reims-ohos-swap.patch")
  if x90_perf_applied; then
    (cd "$base/reims-vgpu" && git apply --no-index --reverse --check \
      --exclude=crates/reims-vgpu/src/graphics/rt_window.rs \
      --exclude=crates/reims-vgpu/src/lib.rs \
      --exclude=crates/reims-vgpu-c/src/lib.rs "$patches/reims-ohos-draw.patch")
  else
    (cd "$base/reims-vgpu" && git apply --no-index --reverse --check \
      --exclude=crates/reims-vgpu/src/graphics/rt_window.rs "$patches/reims-ohos-draw.patch")
  fi
elif (cd "$base/reims-vgpu" && git apply --no-index --reverse --check "$patches/reims-ohos-release.patch" 2>/dev/null); then
  (cd "$base/reims-vgpu" && git apply --no-index --reverse --check \
    --exclude=crates/reims-vgpu/src/graphics/present.rs "$patches/reims-ohos-swap.patch")
  (cd "$base/reims-vgpu" && git apply --no-index --reverse --check \
    --exclude=crates/reims-vgpu/src/graphics/rt_window.rs "$patches/reims-ohos-draw.patch")
elif (cd "$base/reims-vgpu" && git apply --no-index --reverse --check "$patches/reims-ohos-swap.patch" 2>/dev/null); then
  (cd "$base/reims-vgpu" && git apply --no-index --reverse --check \
    --exclude=crates/reims-vgpu/src/graphics/rt_window.rs "$patches/reims-ohos-draw.patch")
else
  apply_once reims-vgpu reims-ohos-draw
  apply_once reims-vgpu reims-ohos-swap
fi
if ! (cd "$base/reims-vgpu" && git apply --no-index --reverse --check "$patches/reims-ohos-frames.patch" 2>/dev/null); then
  apply_once reims-vgpu reims-ohos-release
  apply_once reims-vgpu reims-ohos-frames
fi
if (cd "$base/reims-vgpu" && git apply --no-index --reverse --check "$patches/reims-ohos-reuse.patch" 2>/dev/null); then
  # The desktop overlay extends sink.rs from the video overlay. Verify
  # both together on an incremental build, including unchanged cursor hunks.
  (cd "$base/reims-vgpu"
   stack=("$patches/reims-ohos-video.patch")
   if git apply --no-index --reverse --check "$patches/reims-ohos-desktop.patch" 2>/dev/null; then
     stack+=("$patches/reims-ohos-desktop.patch")
   fi
   cat "${stack[@]}" | git apply --no-index --reverse --check \
     --exclude=crates/reims-vgpu/src/lib.rs --exclude=crates/reims-vgpu-c/src/lib.rs -)
else
  apply_once reims-vgpu reims-ohos-video
  apply_once reims-vgpu reims-ohos-reuse
fi
apply_once reims-vgpu reims-ohos-desktop
reims_refusal="$base/reims-vgpu/crates/reims-vgpu-vulkan/src/rt_platform/unbuilt.rs"
if grep -q $'\r$' "$reims_refusal"; then sed -i 's/\r$//' "$reims_refusal"; fi
apply_stack reims-vgpu reims-ohos-render-refusal reims-ohos-surface-refusal reims-ohos-dispatch-refusal
apply_once reims-vgpu reims-ohos-compute-diagnostics
# Only the explicit Vulkan 1.2 trials include extra HiLog events. Remove
# a leftover overlay before a normal build, including after interruption.
x90_patch="$patches/metal2vulkan-ohos-x90-trial.patch"
x90_unpatch() (
  cd "$base/metal2vulkan"
  git apply --no-index --reverse "$x90_patch"
)
if (cd "$base/metal2vulkan" && git apply --no-index --reverse --check "$x90_patch" 2>/dev/null); then
  x90_unpatch
fi
apply_stack metal2vulkan metal2vulkan-ohos-vertex-half \
  metal2vulkan-ohos-legacy-fastpath metal2vulkan-ohos-static-opt \
  metal2vulkan-ohos-static-stencil-fix metal2vulkan-ohos-dynamic-dedup
apply_stack reims-vgpu reims-ohos-vertex-half reims-ohos-vertex-half-v200
apply_once reims-vgpu reims-ohos-x90-perf
apply_once metal2vulkan metal2vulkan-ohos-prewarm
apply_once reims-vgpu reims-ohos-prewarm
# Keep the experimental worker out of the ordinary library, including
# on incremental builds following an interrupted experiment.
page_scan_patch="$patches/reims-ohos-par-scan.patch"
page_scan_unpatch() (
  cd "$base/reims-vgpu"
  git apply --no-index --reverse "$page_scan_patch"
)
if [[ ${1:-} == --test-page-scan ]]; then
  output=libreims_vgpu-page-scan.so
  apply_once reims-vgpu reims-ohos-par-scan
  trap page_scan_unpatch EXIT
  python3 -B "$root/tools/macos/check_reims_page_scan.py" "$base/reims-vgpu" --check-ohos
elif (cd "$base/reims-vgpu" && git apply --no-index --reverse --check "$page_scan_patch" 2>/dev/null); then
  page_scan_unpatch
fi
if [[ ${1:-} != --test-page-scan ]] &&
   grep -q 'MINE_PANEL_PAR_SCAN' "$base/reims-vgpu/crates/reims-vgpu-vulkan/src/rt_platform/copied.rs"; then
  echo 'Unrecognized experimental page scan overlay. Check the prepared reims-vgpu tree.' >&2
  exit 1
fi
cp "$patches/metal2vulkan-ohos-vertex-half.rs" "$runtime/src/ohos_vertex_half.rs"
if [[ ${1:-} == --test-x90 || ${1:-} == --test-x90-noopt ]]; then
  apply_once metal2vulkan metal2vulkan-ohos-x90-trial
  trap x90_unpatch EXIT
fi
# Keep the parallel scan experiment on its own baseline. Both halves of
# the binding optimization are required, including for --prepare-only.
if [[ ${1:-} != --test-page-scan ]]; then
  case ${MINE_BUILD_GPU_READONLY:-1} in
    1)
      apply_once metal2vulkan metal2vulkan-ohos-readonly
      apply_once reims-vgpu reims-vgpu-ohos-readonly ;;
    0) ;;
    *) echo 'MINE_BUILD_GPU_READONLY must be 0 or 1' >&2; exit 2 ;;
  esac
fi
rv="$base/reims-vgpu"
mkdir -p "$dest/include"
cp "$rv/crates/reims-vgpu-c/include/reims_vgpu.h" "$dest/include/"
cp "$rv"/guest/kext/src/*.hpp "$dest/include/"
cp "$rv"/crates/reims-vgpu-graphics/include/reims_graphics_wire*.h "$dest/include/"
if [[ ${1:-} == --prepare-only ]]; then exit 0; fi

resource=$(find "$sdk/llvm/lib/clang" -mindepth 1 -maxdepth 1 -type d | sort -V | tail -1)
test -n "$resource"
cat > "$base/ohos-clang" <<EOF
#!/bin/sh
exec clang --target=$target --sysroot="$sdk/sysroot" -resource-dir "$resource" -L "$sdk/llvm/lib/aarch64-linux-ohos" --rtlib=compiler-rt -fuse-ld=lld "\$@"
EOF
chmod +x "$base/ohos-clang"
export CARGO_TARGET_AARCH64_UNKNOWN_LINUX_OHOS_LINKER="$base/ohos-clang"
export CC_aarch64_unknown_linux_ohos="$base/ohos-clang"
export AR_aarch64_unknown_linux_ohos=llvm-ar
export CARGO_TARGET_DIR="$base/target"
export CARGO_PROFILE_RELEASE_LTO=false CARGO_PROFILE_RELEASE_DEBUG=0 CARGO_PROFILE_RELEASE_CODEGEN_UNITS=12
# Run outside the crate to avoid loading its nightly-only Cargo config.
cargo rustc --manifest-path "$base/reims-vgpu/Cargo.toml" --release --target "$target" \
  -p reims-vgpu-c --lib --crate-type cdylib --no-default-features --features vulkan \
  -- -C link-arg=-Wl,-soname,libreims_vgpu.so >"$dest/macos-gpu-build.log" 2>&1 || {
    tail -35 "$dest/macos-gpu-build.log" >&2
    exit 1
  }
so="$base/target/$target/release/libreims_vgpu_c.so"
for symbol in rvg_ohos_control_submit_offset rvg_ohos_set_native_window rvg_ohos_presented rvg_ohos_wait_presented \
              rvg_ohos_draw_progress rvg_ohos_draw_ticket rvg_ohos_wait_draw rvg_ohos_video \
              rvg_ohos_compiling rvg_ohos_session_idle; do
  llvm-nm -D --defined-only "$so" | grep -E " T $symbol$"
done
llvm-strip --strip-unneeded "$so" -o "$dest/$output"
sha256sum "$dest/$output"
