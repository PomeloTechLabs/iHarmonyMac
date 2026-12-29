// SPDX-License-Identifier: GPL-3.0-or-later

#include "vm.h"
#include "mac_reuse.h"
#include "mac_zero.h"
#include <cstdlib>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <map>
#include <mutex>
#include <new>

#include "host_memory.h"

#include "log.h"
#include "loader.h"
#include "memobj.h"
#include "shm.h"

namespace idroid::vm {
uint64_t g_heap_start = 0, g_heap_end = 0;

namespace {

constexpr uint64_t kPages = (kGuestHi - kGuestLo) / kPage;
constexpr uint64_t kMacHeapLo = 0x7180000000ull;
constexpr uint64_t kMacHeapHi = 0x8000000000ull;
uint64_t g_bits[(kMacHeapHi - kGuestLo) / kPage / 64];  // 1 = used
// tiann/iDroid bdfd9de, bounded to the ordinary guest window. The
// separate wide and macOS arenas are reclaimed by reset_macos_heap().
// Raise under the allocator lock; lower only on exclusive exec reset.
uint64_t g_clear_end = kGuestLo;
bool g_macos_heap_enabled = false;
std::atomic_flag g_lock = ATOMIC_FLAG_INIT;
uint64_t g_alloc_cur = 0;  // next-fit page cursor for kAllocHint
uint64_t g_heap_cur = 0;   // next-fit page cursor for kHeapRangeLo

// Maximum rights are sparse change points. With no explicit limit the maximum
// is VM_PROT_ALL. Serialize protection and mapping transitions with make_shareable.
std::mutex g_share_lock;
std::map<uint64_t, int> g_limits;
std::atomic<bool> g_has_limits{false};
// Only VM_FLAGS_PURGABLE private anonymous objects are eligible. A
// partial replacement retires the whole object rather than accidentally
// discarding a new allocation which occupies part of the old range.
struct Purgable { uint64_t end; int32_t state; };
std::map<uint64_t, Purgable> g_purgable;
std::atomic<bool> g_has_purgable{};
void retire_locked(uint64_t lo, uint64_t hi) {
  auto i = g_purgable.lower_bound(lo);
  if (i != g_purgable.begin() && std::prev(i)->second.end > lo) --i;
  while (i != g_purgable.end() && i->first < hi) i = g_purgable.erase(i);
  g_has_purgable.store(!g_purgable.empty(), std::memory_order_release);
}
std::atomic<uint64_t> g_protection_version{0};

// Low half: pages mapped as data. High half: a page has ever had an
// executable or untyped mapping. Never clear the latter, even on reuse:
// an overlapping mapper or delayed CoW restoration cannot reinstate a
// stale data hint. Unknown pages always take the host mapping walk.
// This is lazy BSS; large data reservations do not need to populate it.
using HistoryWord = std::atomic<uint64_t>;
static_assert(HistoryWord::is_always_lock_free);
HistoryWord g_page_history[(kMacHeapHi - kGuestLo) / kPage / 32]{};

enum class PageHistory { Data, Uncertain, Check };
template<PageHistory action>
bool page_history(uint64_t addr, uint64_t length) {
  if (!length || addr < kGuestLo || addr >= kMacHeapHi || length > kMacHeapHi - addr)
    return false;
  if (action != PageHistory::Uncertain &&
      (length > (16ull << 20) || ((addr | length) & (kPage - 1)))) return false;
  uint64_t p = (addr - kGuestLo) / kPage;
  const uint64_t end = round_up(addr + length - kGuestLo) / kPage;
  while (p < end) {
    const auto n = std::min(end - p, 32 - (p & 31));
    const uint64_t mask = ((uint64_t(1) << n) - 1) << (p & 31);
    auto& word = g_page_history[p >> 5];
    if constexpr (action == PageHistory::Check) {
      const uint64_t history = word.load(std::memory_order_acquire);
      if ((history & (mask | (mask << 32))) != mask) return false;
    } else {
      const uint64_t bits = action == PageHistory::Uncertain ? mask << 32 : mask;
      if ((word.load(std::memory_order_relaxed) & bits) != bits)
        word.fetch_or(bits, std::memory_order_release);
    }
    p += n;
  }
  return true;
}


int limit_before(std::map<uint64_t, int>::const_iterator it) {
  return it == g_limits.begin() ? 7 : std::prev(it)->second;
}

void set_limit(uint64_t lo, uint64_t hi, int value) {
  if (lo >= hi) return;
  auto first = g_limits.lower_bound(lo), last = g_limits.upper_bound(hi);
  const int left = limit_before(first), right = limit_before(last);
  g_limits.erase(first, last);
  if (left != value) g_limits.emplace(lo, value);
  if (right != value) g_limits.emplace(hi, right);
  g_has_limits.store(!g_limits.empty(), std::memory_order_release);
  g_protection_version.fetch_add(1, std::memory_order_release);
}

int allowed(uint64_t lo, uint64_t hi) {
  auto it = g_limits.upper_bound(lo);
  int mask = limit_before(it);
  for (; it != g_limits.end() && it->first < hi; ++it) mask &= it->second;
  return mask;
}

void reset_limits() {
  reset_protection_lock();
  g_limits.clear();
  g_purgable.clear();
  g_has_purgable.store(false, std::memory_order_release);
  g_protection_version.fetch_add(1, std::memory_order_release);
  g_has_limits.store(false, std::memory_order_relaxed);
}

constexpr int kMaxRoRanges = 256;
Range g_ro_ranges[kMaxRoRanges];
int g_nro_ranges = 0;
uint64_t g_ro_lo = 0, g_ro_hi = 0;
std::atomic<bool> g_ro_dirty{false};

bool overlaps_ro_cache(uint64_t addr, uint64_t len) {
  int n = g_nro_ranges;
  if (!n || !len) return false;
  uint64_t end = addr + len;
  if (end <= g_ro_lo || addr >= g_ro_hi) return false;
  int lo = 0, hi = n;
  while (lo < hi) {
    int mid = (lo + hi) >> 1;
    if (g_ro_ranges[mid].hi <= addr) lo = mid + 1;
    else hi = mid;
  }
  return lo < n && g_ro_ranges[lo].lo < end;
}

bool any_used(uint64_t lo_addr, uint64_t hi_addr) {
  if (hi_addr <= lo_addr) return false;
  uint64_t p = (lo_addr - kGuestLo) / kPage;
  uint64_t end = (hi_addr - kGuestLo) / kPage;
  uint64_t w = p >> 6, w_end = end >> 6;
  if (w == w_end) {
    uint64_t mask = ((1ull << (end - p)) - 1) << (p & 63);
    return (g_bits[w] & mask) != 0;
  }
  if (p & 63) {
    if (g_bits[w] & (~0ull << (p & 63))) return true;
    ++w;
  }
  for (; w < w_end; ++w)
    if (g_bits[w]) return true;
  if (end & 63) {
    if (g_bits[w_end] & ((1ull << (end & 63)) - 1)) return true;
  }
  return false;
}

struct Guard {
  Guard() { while (g_lock.test_and_set(std::memory_order_acquire)) {} }
  ~Guard() { g_lock.clear(std::memory_order_release); }
};

// Returns the first used page index in [p, p + n), or UINT64_MAX if all n pages are free.
uint64_t first_used_in_range(uint64_t p, uint64_t n) {
  uint64_t end = p + n;
  uint64_t w = p >> 6, w_end = end >> 6;
  if (w == w_end) {
    uint64_t mask = ((1ull << n) - 1) << (p & 63);
    uint64_t v = g_bits[w] & mask;
    return v ? (w << 6) + static_cast<uint64_t>(__builtin_ctzll(v)) : UINT64_MAX;
  }
  if (p & 63) {
    uint64_t mask = ~0ull << (p & 63);
    uint64_t v = g_bits[w] & mask;
    if (v) return (w << 6) + static_cast<uint64_t>(__builtin_ctzll(v));
    ++w;
  }
  for (; w < w_end; ++w) {
    if (g_bits[w]) return (w << 6) + static_cast<uint64_t>(__builtin_ctzll(g_bits[w]));
  }
  if (end & 63) {
    uint64_t mask = (1ull << (end & 63)) - 1;
    uint64_t v = g_bits[w_end] & mask;
    if (v) return (w_end << 6) + static_cast<uint64_t>(__builtin_ctzll(v));
  }
  return UINT64_MAX;
}

// Returns the last used page index in [p, p + n), or UINT64_MAX if all n pages are free.
uint64_t last_used_in_range(uint64_t p, uint64_t n) {
  if (!n) return UINT64_MAX;
  const uint64_t last = p + n - 1;
  const uint64_t w_lo = p >> 6, w_hi = last >> 6;
  if (w_lo == w_hi) {
    const uint64_t mask = (n == 64 ? ~0ull : ((1ull << n) - 1)) << (p & 63);
    const uint64_t v = g_bits[w_hi] & mask;
    return v ? (w_hi << 6) + (63u - static_cast<uint64_t>(__builtin_clzll(v))) : UINT64_MAX;
  }
  const uint64_t hi_cnt = (last & 63) + 1;
  const uint64_t hi_mask = hi_cnt == 64 ? ~0ull : ((1ull << hi_cnt) - 1);
  if (uint64_t v = g_bits[w_hi] & hi_mask)
    return (w_hi << 6) + (63u - static_cast<uint64_t>(__builtin_clzll(v)));
  for (uint64_t w = w_hi; w-- > w_lo + 1;) {
    if (g_bits[w]) return (w << 6) + (63u - static_cast<uint64_t>(__builtin_clzll(g_bits[w])));
  }
  const uint64_t lo_mask = ~0ull << (p & 63);
  if (uint64_t v = g_bits[w_lo] & lo_mask)
    return (w_lo << 6) + (63u - static_cast<uint64_t>(__builtin_clzll(v)));
  return UINT64_MAX;
}

void set_range_bits(uint64_t p, uint64_t n, bool v) {
  if (!n) return;
  uint64_t end = p + n;
  uint64_t w = p >> 6, w_end = end >> 6;
  if (w == w_end) {
    uint64_t mask = ((1ull << (end - p)) - 1) << (p & 63);
    if (v) { if ((g_bits[w] & mask) != mask) g_bits[w] |= mask; }
    else { if (g_bits[w] & mask) g_bits[w] &= ~mask; }
    return;
  }
  if (p & 63) {
    uint64_t mask = ~0ull << (p & 63);
    if (v) { if ((g_bits[w] & mask) != mask) g_bits[w] |= mask; }
    else { if (g_bits[w] & mask) g_bits[w] &= ~mask; }
    ++w;
  }
  const uint64_t fill = v ? ~0ull : 0ull;
  for (; w < w_end; ++w)
    if (g_bits[w] != fill) g_bits[w] = fill;
  if (end & 63) {
    uint64_t mask = (1ull << (end & 63)) - 1;
    if (v) { if ((g_bits[w_end] & mask) != mask) g_bits[w_end] |= mask; }
    else { if (g_bits[w_end] & mask) g_bits[w_end] &= ~mask; }
  }
}

void set_range(uint64_t p, uint64_t n, bool v) {
  if (v && n && p < kPages) {
    const uint64_t end = kGuestLo + std::min(p + n, kPages) * kPage;
    if (end > g_clear_end && (end > kNestingEnd || kGuestLo + p * kPage < kNestingStart))
      g_clear_end = end;
  }
  set_range_bits(p, n, v);
}

// Clears allocator bits in [lo, hi) while leaving [kNestingStart, kNestingEnd) marked used,
// keeping the nesting range's bitmap pages untouched and shared across forks.
void clear_outside_nesting(uint64_t lo, uint64_t hi) {
  hi = std::min(hi, g_clear_end);
  if (lo >= hi) return;
  if (lo < kNestingStart) {
    uint64_t end = hi < kNestingStart ? hi : kNestingStart;
    set_range((lo - kGuestLo) / kPage, (end - lo) / kPage, false);
  }
  if (hi > kNestingEnd) {
    uint64_t start = lo > kNestingEnd ? lo : kNestingEnd;
    set_range((start - kGuestLo) / kPage, (hi - start) / kPage, false);
  }
}

// Pick a separate window at startup so the process and its children keep a
// stable layout. NOREPLACE may act as a hint on old kernels. Never publish
// such a relocated result. The 4 GiB granularity matches the PC classifier.
// Prefer 256 GiB starting at 128 GiB (0x2000000000) so V8 CagedHeap (128 GiB)
// + Chromium PartitionAlloc/Oilpan fit simultaneously while leaving [96 GiB, 128 GiB)
// free for LazyCache RX shadow aliases.
void reserve_wide() {
  constexpr uint64_t step = 4ull << 30;
  constexpr uint64_t kPreferBase = 128ull << 30;  // 0x2000000000 (128 GiB aligned)
  static_assert(kGuestHi % step == 0 && kMaxWideSize % step == 0);
  auto attempt = [](uint64_t addr, uint64_t sz) {
    void* base = reinterpret_cast<void*>(addr);
    void* p = reuse::map(base, sz, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return false;
    if (p != base) {
      munmap(p, sz);
      return false;
    }
    wide_start = addr;
    wide_size = sz;
    ILOG(kLoad, "macOS wide VA window %#llx+%llu GiB",
         (unsigned long long)addr, (unsigned long long)(sz >> 30));
    return true;
  };
  constexpr uint64_t kSizes[] = {256ull << 30, 192ull << 30, 128ull << 30};
  for (uint64_t sz : kSizes) {
    if (kMacHeapLo < kGuestHi + sz) continue;
    // Prefer 128 GiB-aligned starts >= 128 GiB first (keeps [96 GiB, 128 GiB) open for aliases).
    for (uint64_t a = kPreferBase; a <= kMacHeapLo - sz; a += kPreferBase)
      if (attempt(a, sz)) return;
    // Then any 4 GiB-aligned start >= 128 GiB, then [kGuestHi, 128 GiB).
    for (uint64_t a = kPreferBase; a <= kMacHeapLo - sz; a += step)
      if ((a % kPreferBase) && attempt(a, sz)) return;
    for (uint64_t a = kGuestHi; a < kPreferBase && a <= kMacHeapLo - sz; a += step)
      if (attempt(a, sz)) return;
  }
}

void reset_macos_heap() {
  if (wide_active.exchange(false, std::memory_order_acq_rel)) {
    void* base = reinterpret_cast<void*>(wide_start);
    if (reuse::map(base, wide_size, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) != base)
      fatal("cannot reset large guest reservation");
    set_range((wide_start - kGuestLo) / kPage, wide_size / kPage, false);
  }
  if (g_heap_start == 0) return;
  const uint64_t size = g_heap_end - g_heap_start;
  if (reuse::unmap(reinterpret_cast<void*>(g_heap_start), size) != 0)
    fatal("unmap macOS pointer arena: %s", strerror(errno));
  set_range((g_heap_start - kGuestLo) / kPage, size / kPage, false);
  g_heap_start = g_heap_end = 0;
}

}  // namespace

bool try_pointer_heap(uint64_t& start,uint64_t& end) {
  if (g_lock.test_and_set(std::memory_order_acquire)) return false;
  start=g_heap_start;
  end=g_heap_end;
  g_lock.clear(std::memory_order_release);
  return start>=kMacHeapLo && end<=kMacHeapHi && end>start;
}

void enable_macos_heap() {
  const char* tracked_reuse = getenv("MINE_TEST_TRACKED_REUSE");
#ifdef __OHOS__
  reuse::enabled = !tracked_reuse || strcmp(tracked_reuse, "0") != 0;
#else
  reuse::enabled = tracked_reuse != nullptr && strcmp(tracked_reuse, "0") != 0;
#endif
  if (g_macos_heap_enabled) return;
  reserve_wide();
  g_macos_heap_enabled = true;
}

void reserve_all() {
  void* r = reuse::map(reinterpret_cast<void*>(kGuestLo), kGuestHi - kGuestLo, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
  if (r != reinterpret_cast<void*>(kGuestLo)) {
    const int error = r == MAP_FAILED ? errno : EADDRNOTAVAIL;
    if (r != MAP_FAILED) munmap(r, kGuestHi - kGuestLo);
    if (error == EEXIST) {
      if (FILE* maps = fopen("/proc/self/maps", "r")) {
        char line[512];
        while (fgets(line, sizeof(line), maps)) {
          unsigned long long start, end;
          if (sscanf(line, "%llx-%llx", &start, &end) != 2 || end <= kGuestLo || start >= kGuestHi)
            continue;
          line[strcspn(line, "\n")] = 0;
          logf("guest reservation overlaps host mapping: %s", line);
        }
        fclose(maps);
      }
    }
    fatal("cannot reserve the guest range %#llx..%#llx: %s", (unsigned long long)kGuestLo,
          (unsigned long long)kGuestHi, strerror(error));
  }
  // Keep the commpage nesting area out of the allocator.
  set_range((kNestingStart - kGuestLo) / kPage, (kNestingEnd - kNestingStart) / kPage, true);
}

void reset() {
  reset_limits();
  memobj::reset_local();
  reset_macos_heap();
  reuse::map(reinterpret_cast<void*>(kGuestLo), kGuestHi - kGuestLo, PROT_NONE,
       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  // (Not memset: untouched pages of the map stay shared with the parent.)
  clear_outside_nesting(kGuestLo, kGuestHi);
  g_clear_end = kGuestLo;
  set_range((kNestingStart - kGuestLo) / kPage, (kNestingEnd - kNestingStart) / kPage, true);
  g_alloc_cur = 0;
  g_heap_cur = 0;
  g_lock.clear();
}

void reset_keeping(const Range* kept, int nkept) {
  reset_limits();
  memobj::reset_local();
  reset_macos_heap();
  uint64_t cur = kGuestLo;
  for (int i = 0; i < nkept; ++i) {
    if (kept[i].lo > cur) {
      if (any_used(cur, kept[i].lo)) {
        reuse::map(reinterpret_cast<void*>(cur), kept[i].lo - cur, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
      }
      clear_outside_nesting(cur, kept[i].lo);
    }
    if (kept[i].hi > cur) cur = kept[i].hi;
  }
  if (cur < kGuestHi) {
    if (any_used(cur, kGuestHi)) {
      reuse::map(reinterpret_cast<void*>(cur), kGuestHi - cur, PROT_NONE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    }
    clear_outside_nesting(cur, kGuestHi);
  }
  g_clear_end = kGuestLo;  // set_range rebuilds the bound from kept below
  g_alloc_cur = 0;
  g_heap_cur = 0;
  g_lock.clear();
  set_range((kNestingStart - kGuestLo) / kPage, (kNestingEnd - kNestingStart) / kPage, true);
  for (int i = 0; i < nkept; ++i)
    set_range((kept[i].lo - kGuestLo) / kPage, (kept[i].hi - kept[i].lo) / kPage, true);
}

void set_ro_cache_ranges(const Range* ranges, int nranges) {
  g_nro_ranges = nranges > kMaxRoRanges ? 0 : nranges;
  for (int i = 0; i < g_nro_ranges; ++i) g_ro_ranges[i] = ranges[i];
  g_ro_lo = g_nro_ranges ? g_ro_ranges[0].lo : 0;
  g_ro_hi = g_nro_ranges ? g_ro_ranges[g_nro_ranges - 1].hi : 0;
  g_ro_dirty.store(false, std::memory_order_relaxed);
}

bool reclaimable_range(uint64_t addr, uint64_t len) {
  return len && range_in_guest(addr, len) &&
         (addr >= kNestingEnd || addr + len <= kNestingStart) &&
         !overlaps_ro_cache(addr, len);
}

void note_ro_cache_write(uint64_t addr, uint64_t len) {
  if (overlaps_ro_cache(addr, len)) g_ro_dirty.store(true, std::memory_order_relaxed);
}

bool ro_cache_dirty() { return g_ro_dirty.load(std::memory_order_relaxed); }
void clear_ro_cache_dirty() { g_ro_dirty.store(false, std::memory_order_relaxed); }

uint64_t protection_version() { return g_protection_version.load(std::memory_order_acquire); }

int region_maximum(uint64_t at, uint64_t& lo, uint64_t& hi) {
  if (!g_has_limits.load(std::memory_order_acquire)) return 7;
  std::lock_guard lock(g_share_lock);
  auto it = g_limits.upper_bound(at);
  if (it != g_limits.end()) hi = std::min(hi, it->first);
  if (it != g_limits.begin()) lo = std::max(lo, std::prev(it)->first);
  return limit_before(it);
}

// Only for a newly allocated memory entry. map_entry has already checked
// current <= maximum. Do not perform a second mprotect or break a CoW guard.
void entry_maximum(uint64_t addr, uint64_t len, int maximum) {
  std::lock_guard lock(g_share_lock);
  set_limit(addr,addr+len,allowed(addr,addr+len)&maximum);
}

int inherit_maximum(uint64_t src, uint64_t len, uint64_t dst) {
  if (!g_has_limits.load(std::memory_order_acquire)) return 7;
  std::lock_guard lock(g_share_lock);
  const int mask = allowed(src, src + len);
  for (uint64_t p = src; p < src + len;) {
    auto it = g_limits.upper_bound(p);
    const uint64_t next = it == g_limits.end() ? src + len : std::min(src + len, it->first);
    const int rights = limit_before(it);
    if (rights != 7) set_limit(dst + (p - src), dst + (next - src), rights);
    p = next;
  }
  return mask;
}

void note_may_execute(uint64_t addr, uint64_t len) {
  page_history<PageHistory::Uncertain>(addr, len);
}

void retire_purgable(uint64_t addr, uint64_t len) {
  if (!len || !g_has_purgable.load(std::memory_order_acquire)) return;
  std::lock_guard lock(g_share_lock);
  retire_locked(addr, addr+len);
}

int purgable_control(uint64_t addr, int control, int32_t& state) {
  // The top bits of SET select the ageing policy. Never interpret
  // them as part of the state, and never honor kernel-only operations.
  constexpr unsigned masks = 0x13773;
  if (control != 0 && control != 1) return 4;
  if (!control && (uint32_t(state) & ~masks)) return 4;
  if (!range_in_guest(addr,1)) return 1;
  std::lock_guard lock(g_share_lock);
  auto i = g_purgable.upper_bound(addr);
  if (i == g_purgable.begin() || (--i)->second.end <= addr) return 4;
  auto& obj = i->second;
  const int32_t old = obj.state;
  if (!control) {
    const uint64_t base = i->first, bytes = obj.end-base;
    const int32_t next = state & 3;
    if (old == 3 && next != 3) return 4;
    if (next == 2 || (next == 1 && old != 2 && (bytes >= 64*1024 || (state & 0x1000)))) {
      // Never discard RAM that has since become shared, file-backed,
      // executable or a CoW snapshot. Do not raise page protections.
      int prot = 0;
      bool backed = true;
      if (memobj::protection_info(base, bytes, &prot, &backed) || backed || (prot & PROT_EXEC)) return 2;
      if (madvise(reinterpret_cast<void*>(base), bytes, MADV_DONTNEED)) return 5;
      obj.state = 2;
#ifndef NDEBUG
      static uint64_t dropped = 0;
      const uint64_t before = dropped;
      dropped += bytes;
      if (!before || (before >> 24) != (dropped >> 24))
        ILOG(kLoad, "macOS purgable pid=%d discardKiB=%llu advisedKiB=%llu", getpid(),
             (unsigned long long)(bytes >> 10), (unsigned long long)(dropped >> 10));
#endif
    } else if (next != 1 || old != 2) {
      obj.state = next;
    }
  }
  state = old;
  return 0;
}

size_t purge_volatile(size_t max_bytes, unsigned max_objects) {
  if (!g_has_purgable.load(std::memory_order_acquire) || !max_bytes || !max_objects) return 0;
  struct Candidate { uint64_t base, end; };
  Candidate batch[16];
  const unsigned cap = max_objects < 16 ? max_objects : 16;
  unsigned count = 0;
  size_t planned = 0;
  {
    std::lock_guard lock(g_share_lock);
    for (const auto& [base, obj] : g_purgable) {
      if (obj.state != 1 || obj.end <= base) continue;
      const uint64_t bytes = obj.end - base;
      if (count && planned + bytes > max_bytes) break;
      batch[count++] = {base, obj.end};
      planned += static_cast<size_t>(bytes);
      if (count >= cap || planned >= max_bytes) break;
    }
  }
  size_t discarded = 0;
  for (unsigned i = 0; i < count; ++i) {
    // Re-validate each candidate under g_share_lock before advising so concurrent
    // retire_purgable / unmap / state change can never be raced.
    std::lock_guard lock(g_share_lock);
    auto it = g_purgable.find(batch[i].base);
    if (it == g_purgable.end() || it->second.end != batch[i].end || it->second.state != 1)
      continue;
    const uint64_t bytes = it->second.end - it->first;
    int prot = 0;
    bool backed = true;
    if (memobj::protection_info(it->first, bytes, &prot, &backed) || backed || (prot & PROT_EXEC))
      continue;
    if (madvise(reinterpret_cast<void*>(it->first), bytes, MADV_DONTNEED) == 0) {
      it->second.state = 2;
      discarded += static_cast<size_t>(bytes);
    }
  }
  return discarded;
}

void discard_reusable(uint64_t addr, uint64_t len) {
  if (!len || !range_in_guest(addr, len)) return;
  const long granule = sysconf(_SC_PAGESIZE);
  if (granule < 4096 || (granule & (granule - 1))) return;
  const uint64_t mask = static_cast<uint64_t>(granule) - 1;
  const uint64_t plo = (addr + mask) & ~mask;
  const uint64_t phi = (addr + len) & ~mask;
  if (plo >= phi) return;
  auto* start = reinterpret_cast<void*>(plo);
  const uint64_t bytes = phi - plo;
  if (reuse::enabled && bytes >= kPage && loader::macos_profile()) {
    // Immediately return tracked private writable anonymous pages via MADV_DONTNEED.
    // All immediate MADV_DONTNEED discards are strictly gated behind reuse::enabled
    // and reuse::ranges ownership so MINE_TEST_TRACKED_REUSE=0 cleanly disables them.
    if (reuse::discard(plo, bytes, [&]() {
          return madvise(start, bytes, MADV_DONTNEED) == 0;
        })) {
      return;
    }
  }
  // Best-effort advisory fallback only (never untracked MADV_DONTNEED).
  (void)madvise(start, bytes, MADV_FREE);
}

int zero_range(uint64_t addr, uint64_t len) {
  if (!len) return static_cast<int>(zero::Result::Ok);
  if (len > UINT64_MAX - addr || !range_in_guest(addr, len))
    return static_cast<int>(zero::Result::InvalidAddress);
  const auto r = zero::zero_range(
      addr, len,
      [](uint64_t lo, uint64_t bytes) { return memobj::has_local_overlap(lo, bytes); },
      [](uint64_t page_addr) { return is_free(round_down(page_addr), kPage); },
      [](void* dst, const void* src, size_t n) {
        return copy_local(dst, src, n) == static_cast<ssize_t>(n);
      });
  return static_cast<int>(r);
}

void mark(uint64_t addr, uint64_t len, bool v, int prot) {
  if (auto changed=sysv_change.load(std::memory_order_acquire)) changed(addr,len);
#if defined(__OHOS__) && !defined(NDEBUG)
  if (v && len >= (128ull << 20) && addr < kHeapRangeHi && addr + len > kHeapRangeLo &&
      loader::arm64_application() && getenv("MINE_TEST_UI_WAITS")) {
    static std::atomic<unsigned> mappings{0};
    if (mappings.fetch_add(1,std::memory_order_relaxed)<8)
      ILOG(kLoad,"macOS heap span host=%d size=%llu prot=%d full=%d",getpid(),
           (unsigned long long)len,prot,int(addr<=kHeapRangeLo && addr+len>=kHeapRangeHi));
  }
#endif
  // Untyped registrations include executable and shared cache segments.
  if (v) {
    if (prot < 0 || (prot & PROT_EXEC)) note_may_execute(addr, len);
    else page_history<PageHistory::Data>(addr, len);
  }
  // Both release and a successful fixed-address replacement retire the old mapping.
  if (g_has_limits.load(std::memory_order_acquire) || g_has_purgable.load(std::memory_order_acquire)) {
    std::lock_guard lock(g_share_lock);
    if (!g_purgable.empty() && len) retire_locked(addr, addr + len);
    if (allowed(addr, addr + len) != 7) set_limit(addr, addr + len, 7);
  }
  Guard g;
  uint64_t p = (addr - kGuestLo) / kPage, n = round_up(len) / kPage;
  set_range(p, n, v);
  if (!v) {
    if (g_alloc_cur == p + n) g_alloc_cur = p;
    if (g_heap_cur == p + n) g_heap_cur = p;
  }
}

bool is_free(uint64_t addr, uint64_t len) {
  if (!range_in_guest(addr, len)) return false;
  Guard g;
  uint64_t p = (addr - kGuestLo) / kPage, n = round_up(len) / kPage;
  return n == 0 || first_used_in_range(p, n) == UINT64_MAX;
}

bool claim_if_free(uint64_t addr,uint64_t len) {
  if (!len || ((addr|len)&(kPage-1)) || addr<kGuestLo || addr>=kMacHeapHi ||
      len>kMacHeapHi-addr || !range_in_guest(addr,len)) return false;
  Guard guard;
  const auto p=(addr-kGuestLo)/kPage,n=len/kPage;
  if (first_used_in_range(p,n)!=UINT64_MAX) return false;
  set_range(p,n,true);
  return true;
}

// The bitmap starts at 4 GiB. For alignments larger than that base,
// rounding a bitmap index would produce a misaligned guest address.
constexpr uint64_t aligned_page(uint64_t index, uint64_t step) {
  const uint64_t base = kGuestLo / kPage;
  return ((base + index + step - 1) & ~(step - 1)) - base;
}

constexpr uint64_t aligned_page_down(uint64_t index, uint64_t step) {
  const uint64_t base = kGuestLo / kPage;
  const uint64_t aligned = (base + index) & ~(step - 1);
  return aligned >= base ? aligned - base : UINT64_MAX;
}

// Mach VM_FLAGS_ANYWHERE has a preferred address as well as a legal
// window. Wrap within that window under the bitmap lock. Reserving a
// spill and then rejecting it can hide every free page below the hint.
uint64_t allocate(uint64_t len, uint64_t hint, uint64_t align,
                  uint64_t floor, uint64_t ceiling) {
  uint64_t n = round_up(len) / kPage;
  if (n == 0) return 0;
  if (align < kPage || align > kMaxWideSize || (align & (align - 1))) return 0;
  uint64_t step = align / kPage;
  Guard g;
  auto search = [&](uint64_t from, uint64_t to) -> uint64_t {
    uint64_t p = aligned_page(from, step);
    while (p + n <= to) {
      uint64_t w = p >> 6;
      uint64_t bit = p & 63;
      uint64_t rem = g_bits[w] >> bit;
      if (rem == (~0ull >> bit)) {
        uint64_t next_p = (w + 1) << 6;
        while (next_p + n <= to && g_bits[next_p >> 6] == ~0ull) next_p += 64;
        p = aligned_page(next_p, step);
        continue;
      }
      if (rem & 1) {
        uint64_t next_p = p + static_cast<uint64_t>(__builtin_ctzll(~rem));
        p = aligned_page(next_p, step);
        continue;
      }
      uint64_t hit = first_used_in_range(p, n);
      if (hit == UINT64_MAX) {
        set_range(p, n, true);
        return kGuestLo + p * kPage;
      }
      uint64_t next_p = hit + 1;
      p = aligned_page(next_p, step);
    }
    return UINT64_MAX;
  };
  auto search_high = [&](uint64_t from, uint64_t to) -> uint64_t {
    if (to < from || n > to - from) return UINT64_MAX;
    uint64_t p = aligned_page_down(to - n, step);
    while (p != UINT64_MAX && p >= from) {
      uint64_t hit = last_used_in_range(p, n);
      if (hit == UINT64_MAX) {
        set_range(p, n, true);
        return kGuestLo + p * kPage;
      }
      if (hit < n || hit - n < from) break;
      p = aligned_page_down(hit - n, step);
    }
    return UINT64_MAX;
  };
  auto search_wide = [&]() -> uint64_t {
    if (!wide_start || !wide_size || len > wide_size) return 0;
    const uint64_t first = (wide_start - kGuestLo) / kPage;
    const uint64_t last = first + wide_size / kPage;
    // Pack sub-128 GiB Chromium/PartitionAlloc/Oilpan cages top-down when the wide
    // window is >= 192 GiB so the naturally 128 GiB-aligned bottom stays free for V8.
    const bool high_to_low = len < (128ull << 30) && wide_size >= (192ull << 30);
    uint64_t found = high_to_low ? search_high(first, last) : search(first, last);
    if (found != UINT64_MAX) wide_active.store(true, std::memory_order_release);
    return found == UINT64_MAX ? 0 : found;
  };
  // Use the high window for reservations at least as large as the contiguous
  // gap above the commpage (e.g. 32 GiB+ address cages), or when an explicit
  // wide hint is requested. Do not expand normal heaps.
  const bool bounded = floor != kGuestLo || ceiling != kGuestHi;
  const bool wide_eligible = !bounded && g_macos_heap_enabled && hint != kHeapRangeLo;
  if (wide_eligible &&
      (len >= kGuestHi - kNestingEnd ||
       (wide_start && wide_size && hint >= wide_start && hint < wide_start + wide_size &&
        (len >= (4ull << 30) || wide_base())))) {
    return search_wide();
  }
  // A large, unconstrained reservation can otherwise cover the entire
  // data window before the first framework allocation. Respect a usable
  // explicit high hint. Never let this preference affect fixed mappings.
  if (wide_eligible && len >= (4ull << 30) &&
      (hint < kHeapRangeHi || hint > kGuestHi - len)) {
    const uint64_t high = search((kNestingEnd-kGuestLo)/kPage,kPages);
    if (high!=UINT64_MAX) return high;
    if (wide_start) {
      const uint64_t wide=search_wide();
      if (wide) return wide;
    }
  }
  uint64_t h = hint < kGuestLo ? 0 : (round_down(hint) - kGuestLo) / kPage;
  const uint64_t bottom = (floor - kGuestLo) / kPage;
  const uint64_t top = bounded ? (ceiling - kGuestLo) / kPage : kPages;
  if (bounded && (h < bottom || h >= top || n > top - bottom)) return 0;
  uint64_t* cur = hint == kAllocHint ? &g_alloc_cur : (hint == kHeapRangeLo ? &g_heap_cur : nullptr);
  // Keep default-range allocations in [kAllocHint, kDefaultRangeEnd) before spilling above,
  // and heap-range allocations in [kHeapRangeLo, kHeapRangeHi) before spilling.
  uint64_t pref_hi = hint == kAllocHint ? (kDefaultRangeEnd - kGuestLo) / kPage
                   : (hint == kHeapRangeLo ? (kHeapRangeHi - kGuestLo) / kPage : top);
  uint64_t r = UINT64_MAX;
  if (cur && *cur >= h && *cur < pref_hi) {
    r = search(*cur, pref_hi);
    if (r == UINT64_MAX && *cur > h) {
      uint64_t wrap_hi = *cur + n < pref_hi ? *cur + n : pref_hi;
      r = search(h, wrap_hi);
    }
  } else {
    r = search(h, pref_hi);
  }
  if (r == UINT64_MAX && pref_hi < top) r = search(pref_hi, top);
  if (r == UINT64_MAX && h > bottom) r = search(bottom, h + n < top ? h + n : top);
  if (r == UINT64_MAX) {
    if (wide_eligible && len >= (4ull << 30)) return search_wide();
    return 0;
  }
  if (cur) {
    uint64_t end_p = (r - kGuestLo) / kPage + n;
    if (end_p >= h && end_p <= pref_hi) *cur = end_p;
  }
  return r;
}

uint64_t allocate(uint64_t len, uint64_t hint, uint64_t align) {
  return allocate(len, hint, align, kGuestLo, kGuestHi);
}

void release(uint64_t addr, uint64_t len) {
  len = round_up(len);
  loader::forget_application_text(addr, len);
  retire_purgable(addr, len);
  memobj::on_unmap(addr, len);
  note_ro_cache_write(addr, len);
  ILOG(kVm, "release %#llx+%#llx", (unsigned long long)addr, (unsigned long long)len);
  reuse::map(reinterpret_cast<void*>(addr), len, PROT_NONE,
       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  mark(addr, len, false);
}

// The background consumer has no authority to drop a replacement
// mapping. Never call release() or enter memobj while holding reuse::busy.
// Complex mappings remain queued for the application's synchronous flush.
int reclaim_private(uint64_t addr,uint64_t len,uint64_t ticket,bool unmap) {
  if (!len || len>(16ull<<20) || ((addr|len)&(kPage-1)) ||
      !reclaimable_range(addr,len)) return 4;
  std::unique_lock shared(g_share_lock,std::try_to_lock);
  if (!shared || g_lock.test_and_set(std::memory_order_acquire)) return 14;
  struct Unlock { ~Unlock() { g_lock.clear(std::memory_order_release); } } unlock;
  const auto end=addr+len;
  auto it=g_purgable.lower_bound(addr);
  if ((it!=g_purgable.end() && it->first<end) ||
      (it!=g_purgable.begin() && std::prev(it)->second.end>addr)) return 14;
  if (unmap && (sysv_change.load(std::memory_order_acquire) ||
                allowed(addr,end)!=7 || !page_history<PageHistory::Check>(addr,len))) return 14;
  void* base=reinterpret_cast<void*>(addr);
  int kr=14;
  const bool accepted=reuse::discard(addr,len,[&] {
    if (reuse::writers || ticket!=reuse::serial) return false;
    kr=1;
    if (!unmap) return ::madvise(base,len,MADV_DONTNEED)==0;
    // Replace, retire ownership and clear the allocation bits together.
    // No bitmap, cursor or accounting change on a refused host mapping.
    if (::mmap(base,len,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_NORESERVE|MAP_FIXED,-1,0)!=base)
      return false;
    ++reuse::serial;
    reuse::ranges.retire(addr,end);
    const uint64_t p=(addr-kGuestLo)/kPage, n=len/kPage;
    set_range(p,n,false);
    if (g_alloc_cur==p+n) g_alloc_cur=p;
    if (g_heap_cur==p+n) g_heap_cur=p;
    return true;
  });
  return accepted ? 0 : kr;
}

static bool report_reservations;
void trace_reservations(bool enabled) { report_reservations = enabled; }

bool is_heap_tag(uint32_t tag) {
  switch (tag) {
    case 2: case 3: case 4: case 7: case 9: case 12: case 13: case 42: case 43: case 45:
    case 51: case 53: case 70: case 88: case 89: case 100:
      return true;
    default:
      return false;
  }
}

int map_anon(uint64_t* addr_io, uint64_t size, uint64_t mask, uint32_t flags, int prot) {
  uint64_t len = round_up(size);
  if (!len) return 4;  // KERN_INVALID_ARGUMENT
  uint64_t addr = *addr_io;
  if (report_reservations && !(flags & 1) && len >= (1ull<<26))
    ILOG(kLoad, "macOS launch pid %d fixed %#llx+%#llx mask %#llx flags %#x prot %d",getpid(),
         (unsigned long long)addr,(unsigned long long)len,(unsigned long long)mask,flags,prot);
  if (g_macos_heap_enabled && addr >= kMacHeapLo && addr < kMacHeapHi &&
      len <= kMacHeapHi - addr && (addr & (kPage - 1)) == 0 && flags == 0 && prot == PROT_NONE) {
    Guard lock;
    if (g_heap_start == 0) {
      void* mapping = reuse::map(reinterpret_cast<void*>(addr), len, PROT_NONE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0, true);
      if (mapping == MAP_FAILED) return 3;
      if (mapping != reinterpret_cast<void*>(addr)) {
        munmap(mapping, len);
        return 3;
      }
      g_heap_start = addr;
      g_heap_end = addr + len;
      set_range((addr - kGuestLo) / kPage, len / kPage, true);
      ILOG(kLoad, "macOS pointer arena %#llx+%#llx", (unsigned long long)addr,
           (unsigned long long)len);
      return 0;
    }
  }
  uint64_t align = kPage;
  if (mask >= kPage) align = mask + 1;
  if (flags & 1) {  // VM_FLAGS_ANYWHERE
    bool heap = is_heap_tag(flags >> 24);
    // Aligned data reservations can be larger than the default range.
    // Use the upper window for non-heap data, preserving requested rights.
    const bool large_data = prot == (PROT_READ | PROT_WRITE) && align >= (1ull << 30) &&
                            len >= (1ull << 30);
    const bool upper = g_macos_heap_enabled && !heap &&
                       (large_data || (prot == PROT_NONE &&
                        (align > kGuestLo || len > kDefaultRangeEnd - kAllocHint)));
    const uint64_t lo = upper ? kNestingEnd : (heap ? kHeapRangeLo : kGuestLo);
    const bool wide_upper = upper && wide_start && wide_size && len >= (4ull << 30);
    const uint64_t hi = upper ? (wide_upper ?
                                wide_start + wide_size : kGuestHi)
                              : (heap ? kHeapRangeHi : kDefaultRangeEnd);
    const uint64_t start = upper ? kNestingEnd : (heap ? kHeapRangeLo : kAllocHint);
    uint64_t hint = (addr >= lo && addr < hi && len <= hi - addr) ? addr : start;
    addr = g_macos_heap_enabled && !upper
               ? allocate(len, hint, align, lo, hi) : allocate(len, hint, align);
    if (addr && addr < lo && wide_upper) {
      mark(addr, len, false);
      addr = allocate(len, wide_start, align);
    }
    if (addr && (addr < lo || addr + len > hi)) {  // spilled out of its range
      mark(addr, len, false);
      addr = 0;
    }
    if (!addr) {
#if defined(__OHOS__) && !defined(NDEBUG)
      if (loader::arm64_application() && getenv("MINE_TEST_UI_WAITS")) {
        static std::atomic<unsigned> misses{0};
        if (misses.fetch_add(1,std::memory_order_relaxed)<3)
          ILOG(kLoad,"macOS VM exhausted host=%d heap=%d align=%llu size=%llu tag=%u",
               getpid(),int(heap),(unsigned long long)align,(unsigned long long)len,flags>>24);
      }
#endif
      return 3;  // KERN_NO_SPACE
    }
  } else if (!range_in_guest(addr, len) || (addr & (kPage - 1))) {
    return 1;  // KERN_INVALID_ADDRESS
  } else if (!(flags & 0x4000) && !is_free(addr, len)) {
    return 3;
  }
  if (prot & PROT_EXEC) note_may_execute(addr, len);
  if (!(flags & 1)) note_ro_cache_write(addr, len);
  if (!(flags & 1)) retire_purgable(addr, len);
  memobj::on_unmap(addr, len);
  // Darwin virtual allocations are demand-paged without Linux commit accounting;
  // omitting MAP_NORESERVE causes multi-GiB reservations (e.g. WebKit Gigacage)
  // to inflate /proc/meminfo Committed_AS past the host kernel OOM threshold.
  const int mflags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE;
  if (reuse::map(reinterpret_cast<void*>(addr), len, prot, mflags, -1, 0, true) == MAP_FAILED) {
#if defined(__OHOS__) && !defined(NDEBUG)
    if (loader::arm64_application() && getenv("MINE_TEST_UI_WAITS"))
      ILOG(kLoad,"macOS VM map error host=%d err=%d size=%llu tag=%u",getpid(),errno,
           (unsigned long long)len,flags>>24);
#endif
    if (flags & 1) mark(addr, len, false);
    return 3;
  }
  // Mach fixed overwrite also reserves the destination for memory entries and remap.
  if (!(flags & 1) && (flags & 0x4000)) loader::forget_application_text(addr, len);
  mark(addr, len, true, prot);
  if ((flags & 2) && !(prot & PROT_EXEC) && loader::macos_profile()) {
    std::lock_guard lock(g_share_lock);
    g_purgable.emplace(addr, Purgable{addr+len, 0});
    g_has_purgable.store(true, std::memory_order_release);
  }
  *addr_io = addr;
  ILOG(kVm, "vm_map anon %#llx+%#llx flags %#x prot %d", (unsigned long long)addr,
       (unsigned long long)len, flags, prot);
  return 0;
}

int protect(uint64_t a, uint64_t size, int prot) {
  if (!size) return 0;
  if (size > UINT64_MAX - a) return 1;
  uint64_t addr = round_down(a), len = round_up(a + size - addr);
  if (!len) return 0;
  if (!range_in_guest(addr, len)) return 1;
#if defined(__OHOS__)
  if ((prot & PROT_WRITE) && loader::shared_cache_text(addr, len)) return 2;
  if (prot & (PROT_READ | PROT_WRITE)) {
    if (!loader::prepare_lazy_ro_protect(addr, len, (prot & PROT_WRITE) != 0)) return 2;
  }
#endif
  if (prot & PROT_WRITE) note_ro_cache_write(addr, len);
  if (prot == PROT_READ && loader::arm64_application()) loader::bind_cfstrings(addr, len);
  if (memobj::apply_protection(addr, len, prot) != 0) return 2;
  if (!(prot & PROT_EXEC)) page_history<PageHistory::Data>(addr, len);
  g_protection_version.fetch_add(1, std::memory_order_release);
  return 0;
}

int deallocate(uint64_t a, uint64_t size) {
  if (!size) return 0;
  if (size > UINT64_MAX - a) return 1;
  uint64_t addr = round_down(a), len = round_up(a + size - addr);
  if (len && range_in_guest(addr, len)) release(addr, len);
  return 0;
}

bool write_code(uint64_t addr, const void* bytes, size_t n) {
  uint64_t page = round_down(addr), len = round_up(addr + n) - page;
  note_may_execute(page, len);
#if defined(__OHOS__)
  if (!loader::prepare_lazy_ro_protect(page, len, true)) return false;
#endif
  memobj::prepare_write(page, len);
  note_ro_cache_write(page, len);
  void* at = reinterpret_cast<void*>(page);
  if (reuse::protect(at, len, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
    memcpy(reinterpret_cast<void*>(addr), bytes, n);
    reuse::protect(at, len, PROT_READ | PROT_EXEC);
  } else {
    void* copy = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (copy == MAP_FAILED) return false;
    memcpy(copy, at, len);
    memcpy(static_cast<char*>(copy) + (addr - page), bytes, n);
    if (reuse::protect(copy, len, PROT_READ | PROT_EXEC) != 0 ||
        reuse::move(copy, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, at) == MAP_FAILED) {
      munmap(copy, len);
      return false;
    }
  }
  __builtin___clear_cache(reinterpret_cast<char*>(addr), reinterpret_cast<char*>(addr + n));
  return true;
}

// ---- memory mapped twice -------------------------------------------------------------------------

namespace {

// The range whose writers make_shareable holds, and when it let them go: a write fault
// taken while it held may reach its handler after.
std::atomic<uint64_t> g_held_lo{0}, g_held_hi{0};
std::atomic<uint32_t> g_holding{0};  // 1 while the range is held
std::atomic<int64_t> g_released_ns{0};

int64_t monotonic_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

}  // namespace

void reset_protection_lock() {
  reuse::reset();
  // Only the calling thread survives fork. Keep inherited maximum permissions.
  new (&g_share_lock) std::mutex();
  g_holding = 0;
  g_held_lo = g_held_hi = 0;
  g_released_ns = 0;
}

bool make_shareable(uint64_t addr, uint64_t len, int prot) {
  retire_purgable(addr, len);
  if (prot & PROT_EXEC) note_may_execute(addr, len);
#if defined(__OHOS__)
  if (!loader::prepare_lazy_ro_protect(addr, len, true)) return false;
#endif
  memobj::prepare_write(addr, len);
  note_ro_cache_write(addr, len);
  int fd = static_cast<int>(syscall(SYS_memfd_create, "ikernel-twice", 1 /*MFD_CLOEXEC*/));
  if (fd < 0) return false;
  if (ftruncate(fd, static_cast<off_t>(len)) != 0) {
    close(fd);
    return false;
  }
  void* at = reinterpret_cast<void*>(addr);
  std::lock_guard<std::mutex> hold(g_share_lock);
  g_held_lo = addr;
  g_held_hi = addr + len;
  g_holding = 1;
  // Read-only while its bytes move, so they are the same in the file as in the memory it
  // replaces.
  reuse::protect(at, len, PROT_READ);
  if (pwrite(fd, at, len, 0) != static_cast<ssize_t>(len)) {
    // Some of it cannot be read: page by page, and such a page stays zero.
    for (uint64_t o = 0; o < len; o += kPage)
      (void)!pwrite(fd, reinterpret_cast<void*>(addr + o), kPage, static_cast<off_t>(o));
  }
  const bool ok = reuse::map(at, len, prot, MAP_SHARED | MAP_FIXED, fd, 0) != MAP_FAILED;
  if (!ok) reuse::protect(at, len, prot);
  close(fd);
  g_released_ns = monotonic_ns();
  g_holding = 0;
  syscall(SYS_futex, &g_holding, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
  return ok;
}

namespace {

// A private anonymous mapping already has the desired semantics. Only detach
// shared or file-backed data. Build a complete snapshot before publishing it.
int private_data(uint64_t addr, uint64_t len, int current, int target) {
  void* at = reinterpret_cast<void*>(addr);
  void* temp = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
  if (temp == MAP_FAILED) return 6;
  const bool freeze = current & PROT_WRITE;
  if (freeze) {
    g_held_lo = addr;
    g_held_hi = addr + len;
    g_holding = 1;
  }
  int kr = 2;
  if (!freeze || reuse::protect(at, len, PROT_READ) == 0) {
    if (copy_local(temp, at, len) == static_cast<ssize_t>(len) &&
        reuse::protect(temp, len, target) == 0 &&
        memobj::install_private(addr, len, temp)) {
      g_protection_version.fetch_add(1, std::memory_order_release);
      note_ro_cache_write(addr, len);
      kr = 0;
    } else if (freeze) {
      reuse::protect(at, len, current);
    }
  }
  if (kr) munmap(temp, len);
  if (freeze) {
    g_released_ns = (kr || (target & PROT_WRITE)) ? monotonic_ns() : 0;
    g_holding = 0;
    syscall(SYS_futex, &g_holding, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
  }
  return kr;
}

bool allocated(uint64_t addr, uint64_t len) {
  Guard guard;
  uint64_t p = (addr - kGuestLo) / kPage, end = p + len / kPage;
  while (p < end) {
    const uint64_t n = std::min(end - p, 64 - (p & 63));
    const uint64_t bits = (~0ull >> (64 - n)) << (p & 63);
    if ((g_bits[p >> 6] & bits) != bits) return false;
    p += n;
  }
  return true;
}

}  // namespace

int mach_protect(uint64_t a, uint64_t size, bool maximum, int flags) {
  constexpr int kCopy = 0x10;  // VM_PROT_COPY
  const int prot = flags & 7;
  if (!loader::macos_profile()) return maximum ? 0 : protect(a, size, prot);
  if ((flags & ~(7 | kCopy)) || size > UINT64_MAX - a) return 4;
  if (!size) return 0;
  if (!range_in_guest(a, size)) return 1;
  const uint64_t lo = round_down(a), end = round_up(a + size), len = end - lo;
  const bool copy = flags & kCopy;
  if (!allocated(lo, len)) return 1;
#if defined(__OHOS__)
  if (copy && loader::shared_cache_text(lo, len)) return 2;
#endif
  std::lock_guard lock(g_share_lock);
  const int previous = allowed(lo, end);
  if (prot & ~(previous | (copy ? PROT_WRITE : 0))) return 2;
  if (!maximum && !copy) return protect(lo, len, prot);
  // For these two masks, current & prot is independent of the mapping
  // layout. ALL is already allowed on every page (checked above). NONE
  // still needs the real host protection change and CoW bookkeeping.
  if (!copy && prot == 7) return 0;
  // For a maximum of RW the only possible clipping is removal of X.
  // When all pages are known data, preserve each page's actual access
  // (including R, NONE and pending CoW) and change only the ceiling.
  if (!copy && prot == (PROT_READ | PROT_WRITE) &&
      page_history<PageHistory::Check>(lo, len)) {
    set_limit(lo, end, prot);
    return 0;
  }
  if (!copy && prot == 0) {
    if (int kr = protect(lo, len, PROT_NONE)) return kr;
    set_limit(lo, end, 0);
    return 0;
  }

  int host = 0;
  bool backed = false;
#if defined(__OHOS__)
  if (!loader::prepare_lazy_ro_protect(lo, len, (prot & PROT_WRITE) != 0 || copy)) return 2;
#endif
  if (int kr = memobj::protection_info(lo, len, &host, &backed)) {
    // Reusing a former code address forces a full walk, but should not
    // make a combination of R, RW and NONE pages behave differently.
    if (kr != 2 || copy || prot != (PROT_READ | PROT_WRITE) ||
        !memobj::entirely_non_executable(lo, len)) return kr;
    set_limit(lo, end, prot);
    return 0;
  }
  if (copy && (!(host & PROT_READ) || ((host | prot) & PROT_EXEC))) return 2;
  const int current = memobj::logical_prot(lo, host);
  const int target = maximum ? current & prot : prot;
  if (copy && backed) {
    if (int kr = private_data(lo, len, host, target)) return kr;
  } else if (target != current || (maximum && !(prot & PROT_WRITE))) {
    if (int kr = protect(lo, len, target)) return kr;
  }
  if (maximum) {
    set_limit(lo, end, prot);
  } else if (copy && !(previous & PROT_WRITE)) {
    // Only the detached mapping may acquire write permission.
    for (uint64_t p = lo; p < end;) {
      auto it = g_limits.upper_bound(p);
      uint64_t next = it == g_limits.end() ? end : std::min(end, it->first);
      set_limit(p, next, limit_before(it) | PROT_WRITE);
      p = next;
    }
  }
  return 0;
}

bool share_at(uint64_t src, uint64_t len, uint64_t dst) {
  note_may_execute(dst, len);
  retire_purgable(dst, len);
  memobj::on_unmap(dst, len);
  note_ro_cache_write(dst, len);
  // An old size of 0 maps a shared mapping's pages again and leaves the mapping where it is.
  return reuse::move(reinterpret_cast<void*>(src), 0, len, MREMAP_MAYMOVE | MREMAP_FIXED,
                reinterpret_cast<void*>(dst)) != MAP_FAILED;
}

bool write_held(uint64_t addr) {
  if (addr < g_held_lo.load() || addr >= g_held_hi.load()) return false;
  while (g_holding.load() == 1) shm::wait(&g_holding, 1, 100 * 1000000ll);
  // A delayed fault may arrive after the mapping was replaced. Each writer
  // can have at most one such fault per release. A second fault belongs to
  // the new mapping and must reach CoW or the guest's exception handler.
  const auto released=g_released_ns.load();
  static thread_local int64_t retried=0;
  if (!released || released==retried || addr<g_held_lo.load() || addr>=g_held_hi.load() ||
      monotonic_ns()-released>=2000000000ll) return false;
  retried=released;
  return true;
}

}  // namespace idroid::vm
