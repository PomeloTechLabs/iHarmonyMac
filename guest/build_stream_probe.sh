#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run from the build/macos-container. The LLVM checkout is
# read-only. Optionally export the isolated runtime to the HAP inputs.
set -euo pipefail
root=$PWD
src=$(realpath ../../.cache/sources/llvm-project-llvmorg-20.1.8/libcxx)
sdk=$PWD/macos-sdk/MacOSX26.1.sdk
lld=$PWD/../macos-linker/lld23/bin/ld64.lld
[[ -x $lld && -d $sdk && -f $src/src/thread.cpp ]] || exit 2
mkdir -p guest-cxx
cd guest-cxx
flags=(--target=arm64-apple-macos15 -isysroot "$sdk" -nostdinc++ -isystem "$src/include" -isystem . -I"$src/../libcxxabi/include" -I"$src/src" -I"$src/../libc" -DLIBC_NAMESPACE=__llvm_libc -std=c++23 -fvisibility-inlines-hidden -D_LIBCPP_BUILDING_LIBRARY -DLIBCXX_BUILDING_LIBCXXABI -D_LIBCPP_DISABLE_AVAILABILITY -O2 -Wno-deprecated-declarations)

cp -u "$sdk/usr/include/c++/v1/"{__config_site,__assertion_handler} .
{
 echo 'rule compile'
 printf '  command = clang++ %s -MMD -MF $out.d -c $in -o $out\n' "${flags[*]}"
 echo '  depfile = $out.d'
 echo 'rule link'
 echo "  command = $lld -arch arm64 -platform_version macos 15.0 26.1 -syslibroot $sdk -dylib -install_name @rpath/libc++.1.dylib -current_version 2000.0 -compatibility_version 1.0 -o \$out \$in -reexport-lc++abi -lSystem"
 objects=()
 for file in "$src/src/"{,filesystem/,ryu/}*.cpp; do
   unit=$(basename "$file" .cpp)
   case "$unit" in int128_builtins|new|tzdb|tzdb_list|time_zone|time_zone_link|time_zone_database|experimental|include|vector_bool) continue;; esac
   echo "build $unit.o: compile $file"
   objects+=("$unit.o")
 done
 echo "build libc++.1.dylib: link ${objects[*]}"
} >build.ninja

ninja -j8 > compile.log 2>&1 || { tail -30 compile.log; exit 1; }
clang++ "${flags[@]}" --target=arm64e-apple-macos15 -fuse-ld=lld --ld-path="$lld" -dynamiclib "$root/../../guest/cxx_thread_key.cpp" -Wl,-install_name,@loader_path/libmine_thread.dylib -o libmine_thread.dylib
clang++ "${flags[@]}" -Dpthread_key_create=mine_cxx_thread_key -c "$src/src/thread.cpp" -o thread_key.o
# Same source set, with only the LLVM pthread key registration adapted.
objects=("${objects[@]/#thread.o/thread_key.o}")
mapfile -t objects < <(printf '%s\n' "${objects[@]}" | LC_ALL=C sort)
"$lld" -arch arm64 -platform_version macos 15.0 26.1 -syslibroot "$sdk" -dylib -install_name @rpath/libc++.1.dylib -current_version 2000.0 -compatibility_version 1.0 -o libmine_cxx.dylib "${objects[@]}" libmine_thread.dylib -reexport-lc++abi -lSystem

# Build an isolated ARM64 executable with LLVM's exception runtime and
# unwinder in its main image. No system-wide search paths or cache changes.
abi="$src/../libcxxabi"
unw="$src/../libunwind"
mkdir -p exceptions
common=(--target=arm64-apple-macos15 -isysroot "$sdk" -I"$unw/include" -I"$unw/src" -O2 -D_LIBUNWIND_IS_NATIVE_ONLY)
{
  echo 'rule compile'
  printf '  command = clang++ %s %s -MMD -MF $out.d -c $in -o $out\n' "${flags[*]}" "${common[*]}"
  echo '  depfile = $out.d'
  echo 'rule plain'
  printf '  command = clang %s -MMD -MF $out.d -c $in -o $out\n' "${common[*]}"
  echo '  depfile = $out.d'
  for unit in abort_message cxa_{aux_runtime,default_handlers,demangle,exception,exception_storage,guard,handlers,personality,vector,virtual} fallback_malloc private_typeinfo stdlib_{exception,new_delete,stdexcept,typeinfo}; do
    echo "build exceptions/$unit.o: compile $abi/src/$unit.cpp"
  done
  echo "build exceptions/unwind.o: compile $unw/src/libunwind.cpp"
  for unit in UnwindLevel1.c UnwindLevel1-gcc-ext.c UnwindRegistersSave.S UnwindRegistersRestore.S; do
    echo "build exceptions/$unit.o: plain $unw/src/$unit"
  done
} >exceptions/build.ninja
ninja -j6 -f exceptions/build.ninja >exceptions/compile.log 2>&1 || { grep -E 'error:|FAILED:' exceptions/compile.log | head -15; exit 1; }
clang++ --target=arm64e-apple-macos15 -isysroot "$sdk" -DMINE_MAIN_RUNTIME -O2 -dynamiclib -nostdlib++ -fuse-ld=lld --ld-path="$lld" -Wl,-U,_mine_destroy_thread,-install_name,@loader_path/libmine_static_key.dylib "$root/../../guest/cxx_thread_key.cpp" -o libmine_static_key.dylib
clang++ "${flags[@]}" -DMINE_THREAD_OWNER -c "$root/../../guest/cxx_thread_key.cpp" -o exceptions/owner.o
clang++ "${flags[@]}" -c "$root/../../guest/stream_probe.cpp" -o probe_main.o
mapfile -t runtime < <(awk '/^build exceptions\// { sub(/:$/, "", $2); print $2 }' exceptions/build.ninja)
runtime+=(exceptions/owner.o)
"$lld" -arch arm64 -platform_version macos 15.0 26.1 -syslibroot "$sdk" -dead_strip -o mine-cxx-test "${objects[@]}" "${runtime[@]}" probe_main.o libmine_static_key.dylib -exported_symbol _mine_destroy_thread -lSystem
"$lld" -arch arm64 -platform_version macos 15.0 26.1 -syslibroot "$sdk" -dylib -install_name @loader_path/libmine_runtime.dylib -current_version 2000.0 -compatibility_version 1.0 -o libmine_runtime.dylib "${objects[@]}" "${runtime[@]}" libmine_static_key.dylib -lSystem
sha256sum mine-cxx-test libmine_runtime.dylib libmine_static_key.dylib

# Keep weak LLVM definitions local to the ARM64 library. Preserve the SDK
# names for two-level imports, but bind the library's own references to
# private symbols so they cannot coalesce with a different C++ ABI.
export LC_ALL=C
mkdir -p isolated
llvm-nm -m libmine_runtime.dylib | awk '/ weak external / {print $NF}' > weak.names
test -s weak.names
awk '{print $1,"_mine"$1}' weak.names > weak.aliases
awk '{print $2}' weak.aliases > isolated/internal
aliases=()
while read -r original local; do aliases+=(-alias "$local" "$original"); done < weak.aliases
isolated=()
for obj in "${objects[@]}" "${runtime[@]}"; do
  out="isolated/${obj//\//_}"
  llvm-objcopy --redefine-syms=weak.aliases "$obj" "$out"
  isolated+=("$out")
done
"$lld" -arch arm64 -platform_version macos 15.0 26.1 -syslibroot "$sdk" -dylib \
  -current_version 2000.0 -compatibility_version 1.0 -install_name @loader_path/libmine_isolated.dylib \
  "${aliases[@]}" -unexported_symbols_list isolated/internal -o libmine_isolated.dylib \
  "${isolated[@]}" libmine_static_key.dylib -lSystem
llvm-nm -gjU libmine_runtime.dylib | sort -u > isolated/expected
llvm-nm -gjU libmine_isolated.dylib | sort -u > isolated/public
cmp isolated/expected isolated/public
sha256sum libmine_isolated.dylib

cd "$root"
flags=(--target=arm64-apple-macos15 -isysroot "$sdk" -std=c++17 -O2 -Wall -Wextra -fuse-ld=lld --ld-path="$lld")
clang++ "${flags[@]}" ../../guest/stream_probe.cpp -o guest-cxx/streamsdk
clang++ "${flags[@]}" --target=arm64e-apple-macos15 ../../guest/stream_probe.cpp -o guest-cxx/streamsdk_e
clang++ "${flags[@]}" ../../guest/stream_probe.cpp -nostdlib++ guest-cxx/libmine_runtime.dylib -o guest-cxx/streamlinked
clang++ "${flags[@]}" ../../guest/stream_probe.cpp -nostdlib++ -Lguest-cxx -lc++.1 -Wl,-rpath,@executable_path -o guest-cxx/streamalt

sha256sum guest-cxx/{streamsdk,streamsdk_e,streamlinked,streamalt,libmine_cxx.dylib,libmine_thread.dylib,libc++.1.dylib}
if [[ -n ${1:-} ]]; then
  [[ $1 = /* && -d $1 ]] || exit 2
  for project in libcxx libcxxabi libunwind; do
    cp "$src/../$project/LICENSE.TXT" "$1/llvm-$project-LICENSE.txt"
  done
  cp guest-cxx/{libmine_isolated.dylib,libmine_static_key.dylib} "$1/"
fi
