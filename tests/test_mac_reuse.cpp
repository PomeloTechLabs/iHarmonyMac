// SPDX-License-Identifier: GPL-3.0-or-later
#include "kernel/mac_reuse.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

using namespace idroid::reuse;

static void test_ranges_capacity_and_eviction() {
  Ranges r;
  // Fill all 4096 slots with non-contiguous 16 KiB writable spans.
  const uint64_t step = 0x10000;  // 64 KiB stride so spans don't coalesce
  for (unsigned i = 0; i < 4096; ++i) {
    const uint64_t lo = 0x100000000ull + uint64_t(i) * step;
    r.add(lo, lo + 0x4000, true);
  }
  assert(r.covers(0x100000000ull, 0x100004000ull, true));
  assert(r.covers(0x100000000ull + 4095ull * step, 0x100000000ull + 4095ull * step + 0x4000, true));

  // Inserting another 16 KiB span when full does not evict equal-size spans.
  const uint64_t small_extra = 0x200000000ull;
  r.add(small_extra, small_extra + 0x4000, true);
  assert(!r.covers(small_extra, small_extra + 0x4000, true));

  // Inserting a large 16 MiB heap arena MUST evict one 16 KiB span and succeed.
  const uint64_t big_lo = 0x300000000ull;
  const uint64_t big_hi = big_lo + (16ull << 20);
  r.add(big_lo, big_hi, true);
  assert(r.covers(big_lo, big_hi, true));

  // Splitting a tracked span by retiring the middle leaves both sides covered.
  const uint64_t mid_lo = big_lo + (4ull << 20);
  const uint64_t mid_hi = big_lo + (8ull << 20);
  r.retire(mid_lo, mid_hi);
  assert(r.covers(big_lo, mid_lo, true));
  assert(!r.covers(mid_lo, mid_hi, false));
  assert(r.covers(mid_hi, big_hi, true));

  // Re-adding the middle as read-only covers non-write queries, rejects write queries.
  r.add(mid_lo, mid_hi, false);
  assert(r.covers(big_lo, big_hi, false));
  assert(!r.covers(big_lo, big_hi, true));
  assert(!r.covers(mid_lo, mid_hi, true));
}

static void test_real_page_discard() {
  reset();
  enabled = true;
  const long page = sysconf(_SC_PAGESIZE);
  assert(page >= 4096);
  const size_t len = 256 * 1024;  // 256 KiB
  void* base = ::mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(base != MAP_FAILED);

  // Register via reuse::map(guest=true) just like kernel/vm.cpp & kernel/bsd.cpp.
  void* p = map(base, len, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0, true);
  assert(p == base);
  memset(p, 0x5a, len);

  auto count_resident = [&]() -> int {
    unsigned char vec[64]{};
    const size_t npages = len / static_cast<size_t>(page);
    assert(npages <= sizeof vec);
    if (::mincore(p, len, vec) != 0) return -1;
    int sum = 0;
    for (size_t i = 0; i < npages; ++i) sum += vec[i] & 1;
    return sum;
  };

  const int before = count_resident();
  assert(before > 0);

  // Tracked discard drops physical pages immediately.
  const bool dropped = discard(reinterpret_cast<uint64_t>(p), len, [&]() {
    return ::madvise(p, len, MADV_DONTNEED) == 0;
  });
  assert(dropped);
  const int after = count_resident();
  assert(after == 0);

  // Protecting to read-only must prevent reuse::discard from discarding.
  assert(protect(p, len, PROT_READ) == 0);
  assert(!discard(reinterpret_cast<uint64_t>(p), len, []() { return true; }));

  // Protecting back to RW re-enables discard cleanly.
  assert(protect(p, len, PROT_READ | PROT_WRITE) == 0);
  assert(discard(reinterpret_cast<uint64_t>(p), len, [&]() {
    return ::madvise(p, len, MADV_DONTNEED) == 0;
  }));

  assert(unmap(p, len) == 0);
  assert(!discard(reinterpret_cast<uint64_t>(p), len, []() { return true; }));
  reset();
  enabled = false;
}

int main() {
  test_ranges_capacity_and_eviction();
  test_real_page_discard();
  puts("Reuse ranges capacity 4096, eviction, protection transitions and real page discard passed");
  return 0;
}
