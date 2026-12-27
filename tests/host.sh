#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
root="$PWD"
out="$root/build/host-tests"
mkdir -p "$out"
for test in tests/test_*.cpp; do
  name=$(basename "$test" .cpp)
  echo "$name"
  "${CXX:-clang++}" -std=c++20 -pthread -Wall -Wextra -Werror -I. -Ikernel "$test" -o "$out/$name"
  (cd "$out" && "./$name" "$out")
done
# Link actual kernel paths, discarding unrelated ARM64 code. Tests use
# private temporary guest roots or an in-memory registry on the Linux host.
run_handler_test() {
  local name="$1"
  shift
  echo "$name"
  "${CXX:-clang++}" -std=c++20 -O1 -pthread -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -Ikernel "tests/integration/$name.cpp" "$@" kernel/{path,darwin,host_memory,shm,log}.cpp -o "$out/$name"
  timeout 20 "$out/$name"
}
run_handler_test mac_socket_handlers
run_handler_test mac_port_events
run_handler_test mac_image_paths
run_handler_test mac_cache_dir
run_handler_test mac_openbyid_handlers tests/integration/mac_volumes.cpp kernel/system_jobs.cpp
# Clang with libstdc++ 16 rejects iokit.cpp's recursive vector<pair<string, Value>>.
CXX="${IOKIT_CXX:-g++}" run_handler_test mac_device_registry
python3 -B tests/check_preview_admission.py
python3 -B tests/check_exit_threads.py
python3 -B tests/check_fork_stacks.py
