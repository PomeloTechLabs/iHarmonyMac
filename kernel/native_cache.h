// SPDX-License-Identifier: GPL-3.0-or-later
// Private mappings only. Restore dyld_cache_slide_info5 chains at the
// actual slot addresses. No pointer written here is saved to disk.
#pragma once

#include <cstdint>
#include <cstring>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace idroid::native_cache {

struct Counts { uint64_t maps = 0, plain = 0, code = 0, data = 0; };

template<class T> inline T load(const uint8_t* p) {
  T v;
  memcpy(&v, p, sizeof v);
  return v;
}

// Unlike per-image chained fixups, slide v5 uses only the two A keys.
inline uint64_t sign(uint64_t address, uint64_t slot, uint64_t word) {
  uint64_t discriminator = (word >> 34) & 0xffff;
  if ((word >> 50) & 1)
    discriminator = (slot & 0xffffffffffffULL) | (discriminator << 48);
  if ((word >> 51) & 1)
    asm volatile(".arch_extension pauth\n pacda %0, %1" : "+r"(address) : "r"(discriminator));
  else
    asm volatile(".arch_extension pauth\n pacia %0, %1" : "+r"(address) : "r"(discriminator));
  return address;
}

inline bool rebase(int fd, uint64_t addr, uint64_t size, uint64_t file_offset, int prot,
                   Counts& counts) {
  uint32_t table[2];
  struct stat st{};
  if (fstat(fd, &st) || st.st_size < 0x200 ||
      pread(fd, table, sizeof table, 0x138) != sizeof table || !table[0] || table[1] > 128)
    return false;
  const auto file_size = static_cast<uint64_t>(st.st_size);
  if (file_offset > file_size || size > file_size - file_offset) return false;
  for (uint32_t i = 0; i < table[1]; ++i) {
    uint64_t record[7];
    if (pread(fd, record, sizeof record, uint64_t(table[0]) + i * sizeof record) != sizeof record)
      return false;
    if (record[0] != addr) continue;
    if (record[1] != size || record[2] != file_offset) return false;
    const uint64_t offset = record[3], bytes = record[4];
    if (!bytes) return true;
    if (bytes < 24 || bytes > (1u << 20) || offset > file_size || bytes > file_size - offset ||
        (prot & PROT_EXEC) || (addr & 7)) return false;
    std::vector<uint8_t> info(bytes);
    if (pread(fd, info.data(), bytes, offset) != static_cast<ssize_t>(bytes)) return false;
    const auto* header = info.data();
    uint64_t page = load<uint32_t>(header + 4), count = load<uint32_t>(header + 8);
    if (load<uint32_t>(header) != 5 || page != 16384 || page * count != size ||
        count * 2 > bytes - 24) return false;
    const uint64_t base = load<uint64_t>(header + 16);
    if (base != 0x180000000ULL) return false;
    void* mapping = reinterpret_cast<void*>(addr);
    if (!(prot & PROT_WRITE) && mprotect(mapping, size, PROT_READ | PROT_WRITE)) return false;
    for (uint64_t j = 0; j < count; ++j) {
      uint64_t cursor = load<uint16_t>(header + 24 + j * 2);
      if (cursor == 0xffff) continue;
      for (;;) {
        if ((cursor & 7) || cursor > page - 8) return false;
        uint64_t slot = addr + page * j + cursor;
        auto* p = reinterpret_cast<uint64_t*>(slot);
        uint64_t word = *p, next = (word >> 52) & 2047;
        uint64_t value = base + (word & ((1ULL << 34) - 1));
        if (word >> 63) {
          *p = sign(value, slot, word);
          if (word & (1ULL << 51)) ++counts.data;
          else ++counts.code;
        } else {
          *p = value | (((word >> 34) & 255) << 56);
          ++counts.plain;
        }
        if (!next) break;
        cursor += next * 8;
      }
    }
    ++counts.maps;
    return (prot & PROT_WRITE) || !mprotect(mapping, size, prot);
  }
  return false;
}

}  // namespace idroid::native_cache
