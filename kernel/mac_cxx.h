// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "mac_image.h"
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace idroid::mac_cxx {

inline constexpr char system_name[] = "/usr/lib/libc++.1.dylib";
inline constexpr char arm64_name[] = "/Library/Mine/c++.dylib";
inline constexpr char packaged_name[] = "/Library/MineTLV/cxx.so";
static_assert(sizeof(system_name) == sizeof(arm64_name));
static_assert(sizeof(system_name) == sizeof(packaged_name));

// The opt-in belongs to one exec. Keep the cache, arm64e frameworks,
// disk files, function bodies and the original dependency ordinals intact.
inline bool requested(const char* const* env, unsigned uid, unsigned euid) {
  if (!env || uid != 501 || euid != uid) return false;
  for (; *env; ++env)
    if (!strcmp(*env, "MINE_CXX_ABI=arm64")) return true;
  return false;
}

inline uint32_t word(const unsigned char* p) {
  uint32_t value;
  memcpy(&value, p, sizeof(value));
  return value;
}

// Select a separate C++ ABI only while constructing an anonymous private
// image. dyld resolves the library and its normal two-level imports. Check
// all load commands before selecting a dependency, including trailing ones.
inline bool select_runtime(void* image, size_t bytes, bool main, bool packaged = false) {
  auto* p = static_cast<unsigned char*>(image);
  if (!mac_abi::identify(p, bytes).matches(mac_abi::Architecture::Arm64, main)) return false;
  const auto count = word(p+16), size = word(p+20);
  if (size > bytes - 32 || size > (1u << 22) || count > size / 8) return false;
  size_t offset = 0;
  unsigned char* name = nullptr;
  for (uint32_t i = 0; i < count; ++i) {
    if (size - offset < 8) return false;
    auto* command = p + 32 + offset;
    const auto length = word(command+4);
    if (length < 8 || length % 8 || length > size - offset) return false;
    if (word(command) == 0xc) { // LC_LOAD_DYLIB
      if (length < 24) return false;
      const auto start = word(command+8);
      if (start < 24 || start >= length) return false;
      if (length - start >= sizeof(system_name) &&
          !memcmp(command + start, system_name, sizeof(system_name))) {
        if (name) return false;
        name = command + start;
      }
    }
    offset += length;
  }
  if (offset != size || !name) return false;
  memcpy(name, packaged ? packaged_name : arm64_name, sizeof(arm64_name));
  return true;
}

}  // namespace idroid::mac_cxx
