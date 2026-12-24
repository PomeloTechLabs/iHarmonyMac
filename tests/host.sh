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
python3 -B tests/check_preview_admission.py
python3 -B tests/check_exit_threads.py
