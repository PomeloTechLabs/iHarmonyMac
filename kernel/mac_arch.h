// SPDX-License-Identifier: GPL-3.0-or-later
// Darwin spawn preferences apply to one main image only. The selected
// Mach-O bytes, dyld's library grading and the signature range stay intact.
#pragma once
#include <cstdint>
#include <cstring>
#include <unistd.h>
#include "mac_image.h"

namespace idroid::mac_arch {
constexpr uint32_t arm64 = 0x0100000c, any = 0xffffffff, subtype_mask = mac_abi::subtype_bits;
constexpr int bad_format = 8, bad_arch = 86;
constexpr size_t attr_size = 128;

struct Preferences {
  uint32_t cpu[4]{};
  uint32_t sub[4]{any, any, any, any};
  bool explicit_request() const { return cpu[0] && cpu[0] != any; }

  // A preference position always outweighs the machine's default grade.
  // Zero ends an explicit list. A wildcard restores normal grading there.
  unsigned rank(uint32_t subtype) const {
    subtype &= subtype_mask;
    const auto abi=mac_abi::architecture(subtype);
    if (abi==mac_abi::Architecture::Unknown) return 0;
    const unsigned grade = abi==mac_abi::Architecture::Arm64e ? 3 : subtype == 0 ? 2 : 1;
    if (!cpu[0]) return grade;
    for (unsigned i = 0; i != 4 && cpu[i]; ++i) {
      const auto wanted = sub[i] & subtype_mask;
      if (cpu[i] == any || (cpu[i] == arm64 && (wanted == subtype_mask || wanted == subtype)))
        return (4 - i) * 4 + grade;
    }
    return 0;
  }
};

// Snapshot from the caller's own attribute length. Old binpref-only
// callers supply no subtypes and therefore accept all supported slices.
inline Preferences preferences(const uint8_t* attr, size_t bytes) {
  Preferences p;
  if (bytes >= 16 + sizeof p.cpu) memcpy(p.cpu, attr + 16, sizeof p.cpu);
  if (bytes >= 112 + sizeof p.sub) memcpy(p.sub, attr + 112, sizeof p.sub);
  return p;
}

struct Slice {
  uint64_t base, length;
};

inline uint32_t word(const uint8_t* p) {
  uint32_t v;
  memcpy(&v, p, sizeof v);
  return v;
}

enum class Purpose { Execute, SystemCache };

inline int thin(const uint8_t* h, const Preferences& p, Purpose purpose = Purpose::Execute) {
  const auto kind = word(h + 12);
  if (word(h) != 0xfeedfacf ||
      (kind != 2 && !(purpose == Purpose::SystemCache && (kind == 6 || kind == 7 || kind == 8))))
    return bad_format;
  return word(h + 4) == arm64 && p.rank(word(h + 8)) ? 0 : bad_arch;
}

// hdr is the caller's existing 32-byte read. Thin images incur no new I/O.
// FAT32 and FAT64 use the same selection rules and one bounded table read.
inline int select_slice(int fd, uint64_t size, const Preferences& p, uint8_t* hdr, Slice& slice,
                        Purpose purpose = Purpose::Execute) {
  if (size < 32) return bad_format;
  slice = {0, size};
  const auto magic = word(hdr);
  const bool wide = magic == 0xbfbafeca || magic == 0xcafebabf;
  if (!wide && magic != 0xbebafeca && magic != 0xcafebabe) return thin(hdr, p, purpose);
  const bool swap = magic == 0xbebafeca || magic == 0xbfbafeca;
  auto u32 = [swap](const uint8_t* ptr) {
    auto v = word(ptr);
    return swap ? __builtin_bswap32(v) : v;
  };
  auto u64 = [swap](const uint8_t* ptr) {
    uint64_t v;
    memcpy(&v, ptr, sizeof v);
    return swap ? __builtin_bswap64(v) : v;
  };
  const uint32_t count = u32(hdr + 4), stride = wide ? 32 : 20;
  if (!count || count > 64 || 8 + count * stride > size) return bad_format;
  uint8_t table[64 * 32];
  const uint32_t bytes = count * stride;
  if (pread(fd, table, bytes, 8) != ssize_t(bytes)) return bad_format;
  unsigned best = 0, seen = 0;
  uint32_t chosen = 0;
  Slice ranges[64];
  for (uint32_t i = 0; i < count; ++i) {
    const auto* row = table + i * stride;
    const auto cpu = u32(row), subtype = u32(row + 4) & subtype_mask;
    const uint64_t off = wide ? u64(row + 8) : u32(row + 8);
    const uint64_t len = wide ? u64(row + 16) : u32(row + 12);
    const auto align = u32(row + (wide ? 24 : 16));
    if (off < 8 + bytes || off > size || !len || len > size - off ||
        align >= 63 || (off & ((uint64_t{1} << align) - 1))) return bad_format;
    for (uint32_t j = 0; j < i; ++j)
      if (off < ranges[j].base + ranges[j].length && ranges[j].base < off + len) return bad_format;
    ranges[i] = {off, len};
    if (cpu != arm64 || mac_abi::architecture(subtype)==mac_abi::Architecture::Unknown) continue;
    if ((seen & (1u << subtype)) || (off & 4095) || len < 32) return bad_format;
    seen |= 1u << subtype;
    const auto rank = p.rank(subtype);
    if (rank > best) {
      best = rank;
      chosen = subtype;
      slice = ranges[i];
    }
  }
  if (!best) return bad_arch;
  if (pread(fd, hdr, 32, slice.base) != 32 || word(hdr + 4) != arm64 ||
      (word(hdr + 8) & subtype_mask) != chosen) return bad_format;
  return thin(hdr, p, purpose);
}
}  // namespace idroid::mac_arch
