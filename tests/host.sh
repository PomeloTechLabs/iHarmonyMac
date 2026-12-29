#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
root="$PWD"
out="$root/build/host-tests"
mkdir -p "$out"
# Clang with libstdc++ 16 rejects the recursive vector<pair<string, Val>>
# in codesign_der.h. Only two tests include it. Keep explicit CXX overrides.
der_cxx="${DER_CXX:-${CXX:-g++}}"
for test in tests/test_*.cpp; do
  name=$(basename "$test" .cpp)
  echo "$name"
  compiler="${CXX:-clang++}"
  if [[ "$name" == test_wechat_compat ]]; then compiler="$der_cxx"; fi
  "$compiler" -std=c++20 -pthread -Wall -Wextra -Werror -I. -Ikernel "$test" -o "$out/$name"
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
run_handler_test mac_resolver_events
run_handler_test mac_signal_frame
run_handler_test mac_stream_ready
run_handler_test mac_sendfile
run_handler_test mac_aio
run_handler_test mac_audit
run_handler_test mac_sysv_sem
run_handler_test mac_sysv_shm kernel/vm.cpp
run_handler_test mac_iosurface
run_handler_test mac_port_events
run_handler_test mac_memory_status src/bridge/ifaddrs.cpp
run_handler_test mac_reclaim kernel/vm.cpp
run_handler_test mac_share_retry kernel/vm.cpp
run_handler_test mac_vm_transfer kernel/vm.cpp
CXX="$der_cxx" run_handler_test mac_vm_mapping kernel/vm.cpp
run_handler_test mac_memory_control
run_handler_test mac_spawn_session
run_handler_test mac_wait
run_handler_test mac_workqueue
run_handler_test mac_worker_exec
run_handler_test mac_thread_policy
run_handler_test mac_image_paths
run_handler_test mac_thread_cwd kernel/system_jobs.cpp
run_handler_test mac_cache_dir
run_handler_test mac_openbyid_handlers -DMINE_TEST_VIRTUAL_LINKS tests/integration/mac_volumes.cpp kernel/system_jobs.cpp
run_handler_test mac_vector_io
run_handler_test mac_spawn_files tests/integration/mac_volumes.cpp kernel/system_jobs.cpp
# Clang with libstdc++ 16 rejects iokit.cpp's recursive vector<pair<string, Value>>.
CXX="${IOKIT_CXX:-g++}" run_handler_test mac_device_registry
python3 -B tests/check_preview_admission.py
python3 -B tests/check_exit_threads.py
python3 -B tests/check_fork_stacks.py
