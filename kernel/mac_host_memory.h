// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "mac_task_memory.h"
#include <sys/sysinfo.h>

namespace idroid::host_memory_stats {
// The guest sees one scale across commpage, sysctl, HOST_BASIC_INFO and
// host statistics. Host pressure and service admission always use real
// host measurements. No mappings, reservations or limits are changed.
struct Capacity {
  uint64_t physical{}, ceiling{};
  constexpr uint64_t visible() const {
    return ceiling && ceiling < physical ? ceiling : physical;
  }
  constexpr uint64_t project(uint64_t amount) const {
    if (!physical || visible() == physical) return amount;
    return static_cast<uint64_t>(static_cast<__uint128_t>(amount) * visible() / physical);
  }
};
inline Capacity capacity(uint64_t physical) {
#if defined(MINE_GUEST_RAM_GIB)
  static_assert(MINE_GUEST_RAM_GIB >= 4 && MINE_GUEST_RAM_GIB <= 16);
  return {physical, uint64_t(MINE_GUEST_RAM_GIB) << 30};
#else
  return {physical, 0};
#endif
}
inline Capacity capacity() {
  struct sysinfo si{};
  if (sysinfo(&si)) return {};
  return capacity(uint64_t(si.totalram) * si.mem_unit);
}
// Counts are in guest pages, regardless of the host page size. These are
// device statistics, never a headroom estimate for the application group.
inline uint32_t pages(uint64_t bytes) {
  auto count = bytes / 16384;
  return count > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(count);
}
inline uint32_t free_pages() {
  struct sysinfo si{};
  if (sysinfo(&si)) return 0;
  return pages(capacity(uint64_t(si.totalram)*si.mem_unit).project(uint64_t(si.freeram)*si.mem_unit));
}

// Estimate the host's available percentage from reclaimable and free
// memory together. This value is not the application group's quota.
inline int percent(uint64_t available, uint64_t total) {
  if (!total || available > total) return -1;
  return int((static_cast<__uint128_t>(available) * 100) / total);
}
inline int read_level(FILE* f) {
  uint64_t total = 0, available = 0;
  unsigned seen = 0;
  char line[256];
  while (fgets(line, sizeof line, f)) {
    if (!strncmp(line,"MemTotal:",9)) {
      if ((seen & 1) || !task_memory::kib(line+9,total)) return -1;
      seen |= 1;
    } else if (!strncmp(line,"MemAvailable:",13)) {
      if ((seen & 2) || !task_memory::kib(line+13,available)) return -1;
      seen |= 2;
    }
  }
  return !ferror(f) && seen == 3 ? percent(available,total) : -1;
}
inline int level() {
  if (FILE* f = fopen("/proc/meminfo","re")) {
    const int result = read_level(f);
    fclose(f);
    if (result >= 0) return result;
  }
  struct sysinfo si{};
  if (!sysinfo(&si)) {
    const int result = percent(si.freeram,si.totalram);
    if (result >= 0) return result;
  }
  return 80;  // Preserve the previous fallback when both sources fail.
}

struct Counts {
  uint32_t free{}, active{}, inactive{}, unevictable{}, file{}, anon{};
  Counts project(Capacity ram) const {
    auto scale=[ram](uint32_t count) { return static_cast<uint32_t>(ram.project(count)); };
    return {scale(free),scale(active),scale(inactive),scale(unevictable),scale(file),scale(anon)};
  }
};

inline bool parse(FILE* f, Counts& out) {
  constexpr const char* names[] = {
    "MemFree:", "Active:", "Inactive:", "Unevictable:",
    "Active(file):", "Inactive(file):", "Active(anon):", "Inactive(anon):"
  };
  uint64_t bytes[8]{};
  unsigned seen = 0;
  char line[256];
  while (fgets(line, sizeof line, f)) {
    for (unsigned i = 0; i < 8; ++i) {
      size_t n = strlen(names[i]);
      if (strncmp(line, names[i], n)) continue;
      if ((seen & (1u << i)) || !task_memory::kib(line+n, bytes[i])) return false;
      seen |= 1u << i;
      break;
    }
  }
  if (ferror(f) || (seen & 7) != 7 ||
      bytes[4] > UINT64_MAX - bytes[5] || bytes[6] > UINT64_MAX - bytes[7]) return false;
  // The file/anon LRU lists omit pages outside those lists. Do not add
  // Shmem or Cached again, or equate reclaimable memory with free pages.
  out = {pages(bytes[0]), pages(bytes[1]), pages(bytes[2]), pages(bytes[3]),
         (seen & 48) == 48 ? pages(bytes[4]+bytes[5]) : 0,
         (seen & 192) == 192 ? pages(bytes[6]+bytes[7]) : 0};
  return true;
}
inline Counts read_counts() {
  Counts c{};
  FILE* f = fopen("/proc/meminfo", "re");
  bool ok = f && parse(f, c);
  if (f) fclose(f);
  if (!ok) c.free = free_pages();
#if defined(MINE_GUEST_RAM_GIB)
  else c = c.project(capacity());
#endif
  return c;
}
// Darwin host_info.h counts integer_t words. Emit complete revisions
// only. Unavailable lifetime and compressor counters remain zero.
inline uint32_t encode(const Counts& c, bool wide, int32_t* out, uint32_t cap) {
  const uint32_t n = wide ? (cap >= 40 ? 40 : cap >= 38 ? 38 : cap >= 24 ? 24 : 0)
                          : (cap >= 15 ? 15 : cap >= 14 ? 14 : cap >= 12 ? 12 : 0);
  if (!n) return 0;
  uint32_t words[40]{c.free, c.active, c.inactive, c.unevictable};
  if (n >= 38) {
    words[34] = c.file;
    words[35] = c.anon;
  }
  memcpy(out, words, n * sizeof(*out));
  return n;
}
}  // namespace idroid::host_memory_stats
