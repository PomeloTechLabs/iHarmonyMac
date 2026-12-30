// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "mac_task_memory.h"
#include <cstdlib>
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
constexpr bool tablet_12g_tier(uint64_t physical) {
  return physical >= (10ull << 30) && physical < (14ull << 30);
}
constexpr bool compact_16g_tier(uint64_t physical) {
  return physical >= (14ull << 30) && physical < (20ull << 30);
}
constexpr bool pro_s_tier(uint64_t physical) {
  return physical >= (20ull << 30) && physical < (28ull << 30);
}
constexpr bool compact_desktop_tier(uint64_t physical) {
  return physical >= (10ull << 30) && physical < (28ull << 30);
}
// Compact imported desktops (12 GB tablets, 16 GB laptops, 24 GB Pro S)
// benefit from the longer file-backed cache runs and capped guest RAM view.
constexpr bool long_cache_runs(uint64_t physical, bool force_long, bool force_short) {
  return force_long || (compact_desktop_tier(physical) && !force_short);
}
// HarmonyOS runs every guest task in the same app memory group. Advertise
// a stable virtual machine size to guest allocators, never the changing
// MemAvailable value. 12-16 GB hosts advertise 3 GiB; 24 GB hosts advertise
// 4 GiB. It is neither a host quota nor an allocation limit.
constexpr Capacity desktop_capacity(uint64_t physical, bool local) {
  constexpr uint64_t gib=1ull<<30;
  if (!local) return {physical, 0};
  if (tablet_12g_tier(physical) || compact_16g_tier(physical)) return {physical, 3*gib};
  if (compact_desktop_tier(physical)) return {physical, 4*gib};
  return {physical, 0};
}
inline Capacity capacity(uint64_t physical) {
#if defined(MINE_GUEST_RAM_GIB)
  static_assert(MINE_GUEST_RAM_GIB >= 4 && MINE_GUEST_RAM_GIB <= 16);
  return {physical, uint64_t(MINE_GUEST_RAM_GIB) << 30};
#elif defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
  static const bool local=std::getenv("MINE_TEST_VIRTUAL_DISPLAY") &&
                          std::getenv("MINE_TEST_LOCAL_SERVICES") &&
                          std::getenv("MINE_TEST_WINDOW_RESERVE");
  return desktop_capacity(physical,local);
#else
  return {physical, 0};
#endif
}
inline Capacity capacity() {
  struct sysinfo si{};
  if (sysinfo(&si)) return {};
  return capacity(uint64_t(si.totalram) * si.mem_unit);
}

// Darwin's per-process availability query is advisory. Use the same
// visible RAM as the other guest interfaces, never host swap or the
// session's launch reservation. A valid low-memory sample can only
// lower the estimate. Missing RSS is handled by the caller.
constexpr uint64_t remaining_bytes(Capacity ram, uint64_t rss, uint64_t available = UINT64_MAX) {
  const uint64_t total = ram.visible();
  constexpr uint64_t floor = 1536ull << 20;
  uint64_t limit = total / 2;
  if (limit < floor) limit = floor;
  if (limit > total) limit = total;
  const auto remaining = rss >= limit ? 0 : limit - rss;
  return available < remaining ? available : remaining;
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

// Darwin xsw_usage. Scale the host counters like HOST_VM_INFO on compact
// desktops. This describes backing store, never extra launch headroom.
struct SwapUsage {
  uint64_t total{}, available{}, used{};
  uint32_t page_size{16384}, encrypted{};
};
static_assert(sizeof(SwapUsage) == 32);
inline bool swap_usage(const struct sysinfo& si, Capacity ram, SwapUsage& out) {
  if (!si.mem_unit || si.freeswap > si.totalswap || si.totalswap > UINT64_MAX / si.mem_unit)
    return false;
  auto bytes = [&](uint64_t units) {
    return ram.project(units * si.mem_unit) & ~uint64_t(16383);
  };
  const auto total = bytes(si.totalswap), available = bytes(si.freeswap);
  out = {total, available, total - available};
  return true;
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
inline int read_level_text(const char* text) {
  uint64_t total = 0, available = 0;
  unsigned seen = 0;
  bool bad = false;
  task_memory::for_each_line(text, [&](const char* line) {
    if (!strncmp(line,"MemTotal:",9)) {
      if ((seen & 1) || !task_memory::kib(line+9,total)) { bad = true; return false; }
      seen |= 1;
    } else if (!strncmp(line,"MemAvailable:",13)) {
      if ((seen & 2) || !task_memory::kib(line+13,available)) { bad = true; return false; }
      seen |= 2;
    }
    return true;
  });
  return !bad && seen == 3 ? percent(available,total) : -1;
}
inline int level() {
  char buf[8192];
  size_t len = 0;
  if (task_memory::read_proc_file("/proc/meminfo", buf, sizeof buf, len)) {
    const int result = read_level_text(buf);
    if (result >= 0) return result;
  }
  // sysinfo.freeram excludes reclaimable pages. Never use it as a
  // substitute for MemAvailable when a desktop read is incomplete.
  return 80;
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
inline bool parse_text(const char* text, Counts& out) {
  constexpr const char* names[] = {
    "MemFree:", "Active:", "Inactive:", "Unevictable:",
    "Active(file):", "Inactive(file):", "Active(anon):", "Inactive(anon):"
  };
  uint64_t bytes[8]{};
  unsigned seen = 0;
  bool bad = false;
  task_memory::for_each_line(text, [&](const char* line) {
    for (unsigned i = 0; i < 8; ++i) {
      size_t n = strlen(names[i]);
      if (strncmp(line, names[i], n)) continue;
      if ((seen & (1u << i)) || !task_memory::kib(line+n, bytes[i])) { bad = true; return false; }
      seen |= 1u << i;
      break;
    }
    return true;
  });
  if (bad || (seen & 7) != 7 ||
      bytes[4] > UINT64_MAX - bytes[5] || bytes[6] > UINT64_MAX - bytes[7]) return false;
  out = {pages(bytes[0]), pages(bytes[1]), pages(bytes[2]), pages(bytes[3]),
         (seen & 48) == 48 ? pages(bytes[4]+bytes[5]) : 0,
         (seen & 192) == 192 ? pages(bytes[6]+bytes[7]) : 0};
  return true;
}
inline Counts read_counts() {
  Counts c{};
  char buf[8192];
  size_t len = 0;
  const bool ok = task_memory::read_proc_file("/proc/meminfo", buf, sizeof buf, len) &&
                  parse_text(buf, c);
  if (!ok) c.free = free_pages();
#if defined(MINE_GUEST_RAM_GIB) || (defined(__OHOS__) && defined(MINE_TECH_PREVIEW))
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
