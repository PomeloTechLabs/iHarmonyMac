// SPDX-License-Identifier: GPL-3.0-or-later

// XNU-compatible initial main-stack string and pointer layout (bsd/kern/kern_exec.c).
// Separated into a header so kernel/loader.cpp and host unit tests share one implementation.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace idroid::loader {

inline constexpr uint64_t kStackTopZeroPad = 16;

// Populates KernelArgs and the XNU-ordered string area inside [lo, hi), returning the
// 16-byte-aligned initial sp or 0 if the arguments do not fit.
//
// Matching XNU's exec_copyout_strings, strings are placed in ascending address order
// from string_area toward hi:
//   [executable_path\0 + 8B NUL pad]
//   [argv[0]\0 ... argv[argc-1]\0]
//   [envp[0]\0 ... envp[nenv-1]\0 + 8B NUL pad]
//   [apple[0]\0 ... apple[napple-1]\0 + 8B NUL pad]
//   [16 zero bytes up to hi]
//
// Keeping strings in ascending order places envp[1..] and apple[] above envp[0] as on Darwin,
// and the trailing 16 zero bytes ensure callers scanning forward from environ[0] with 8-byte
// or 16-byte loads until a zero word (e.g. WeChat/QQ envV2 scans) stop inside the main stack
// instead of faulting into the guard page mapped immediately above kMainStackTop.
inline uint64_t layout_stack_args(uint64_t lo, uint64_t hi, uint64_t exe_mh,
                                  const char* exec_apple, int argc, const char* const* argv,
                                  int nenv, const char* const* envp, int napple,
                                  const char* const* apple) {
  if (lo >= hi || (hi & 15ull) != 0 || !exec_apple || argc < 0 || nenv < 0 || napple < 0)
    return 0;
  if ((argc > 0 && !argv) || (nenv > 0 && !envp) || (napple > 0 && !apple)) return 0;
  const uint64_t stack_size = hi - lo;
  constexpr uint64_t kMaxU64 = ~uint64_t{0};

  auto add_checked = [](uint64_t& dst, uint64_t delta) -> bool {
    if (delta > kMaxU64 - dst) return false;
    dst += delta;
    return true;
  };
  auto align8_checked = [](uint64_t v, uint64_t& out) -> bool {
    if (v > kMaxU64 - 7ull) return false;
    out = (v + 7ull) & ~7ull;
    return true;
  };

  uint64_t pos = strlen(exec_apple) + 1;
  uint64_t argv_off = 0;
  if (!align8_checked(pos, argv_off)) return 0;
  pos = argv_off;
  for (int i = 0; i < argc; ++i) {
    if (!argv[i] || !add_checked(pos, strlen(argv[i]) + 1)) return 0;
  }
  for (int i = 0; i < nenv; ++i) {
    if (!envp[i] || !add_checked(pos, strlen(envp[i]) + 1)) return 0;
  }
  uint64_t apple_off = 0;
  if (!align8_checked(pos, apple_off)) return 0;
  pos = apple_off;
  for (int i = 0; i < napple; ++i) {
    if (!apple[i] || !add_checked(pos, strlen(apple[i]) + 1)) return 0;
  }
  uint64_t string_size = 0;
  if (!align8_checked(pos, string_size)) return 0;

  uint64_t top_reserved = string_size;
  if (!add_checked(top_reserved, kStackTopZeroPad) || top_reserved > stack_size) return 0;

  // Pointer block: mh, argc, argv[0..argc-1], 0, envp[0..nenv-1], 0,
  //                exec_apple, apple[0..napple-1], 0.
  const uint64_t np = 6ull + static_cast<uint64_t>(argc) + static_cast<uint64_t>(nenv) +
                      static_cast<uint64_t>(napple);
  if (np > (stack_size - top_reserved) / sizeof(uint64_t)) return 0;
  const uint64_t ptr_bytes = np * sizeof(uint64_t);

  const uint64_t string_area = hi - top_reserved;
  const uint64_t raw_sp = string_area - ptr_bytes;
  const uint64_t sp = raw_sp & ~15ull;
  if (sp < lo) return 0;

  memset(reinterpret_cast<void*>(sp), 0, static_cast<size_t>(hi - sp));

  auto put_str = [](uint64_t& cursor, const char* s) -> uint64_t {
    const size_t n = strlen(s) + 1;
    const uint64_t addr = cursor;
    memcpy(reinterpret_cast<void*>(addr), s, n);
    cursor += n;
    return addr;
  };

  uint64_t* p = reinterpret_cast<uint64_t*>(sp);
  uint64_t exec_cur = string_area;
  const uint64_t exec_addr = put_str(exec_cur, exec_apple);
  uint64_t arg_cur = string_area + argv_off;
  *p++ = exe_mh;
  *p++ = static_cast<uint64_t>(argc);
  for (int i = 0; i < argc; ++i) *p++ = put_str(arg_cur, argv[i]);
  *p++ = 0;
  for (int i = 0; i < nenv; ++i) *p++ = put_str(arg_cur, envp[i]);
  *p++ = 0;
  *p++ = exec_addr;
  uint64_t apple_cur = string_area + apple_off;
  for (int i = 0; i < napple; ++i) *p++ = put_str(apple_cur, apple[i]);
  *p++ = 0;
  return sp;
}

}  // namespace idroid::loader
