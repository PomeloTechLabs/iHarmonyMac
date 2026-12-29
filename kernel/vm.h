// SPDX-License-Identifier: GPL-3.0-or-later

// The guest's address space: the iOS user range, reserved in the host process at start,
// at the addresses the guest knows. Guest pages are 16 KiB (iOS); the host may use 4 KiB.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace idroid::vm {

inline constexpr uint64_t kPage = 0x4000;
inline constexpr uint64_t kGuestLo = 0x100000000ull;    // 4 GiB: end of __PAGEZERO
// Keep the original window for ordinary allocations. The optional macOS
// window is reserved before fork, but belongs to a guest only after that
// process makes a large allocation. The gap is always host address space.
inline constexpr uint64_t kGuestHi = 0x1800000000ull;  // 96 GiB
inline constexpr uint64_t kMaxWideSize = 256ull << 30;
inline uint64_t wide_start = 0;  // immutable after macOS initialization
inline uint64_t wide_size = 0;   // 256/192/128 GiB when reserved, 0 otherwise
inline std::atomic<bool> wide_active{false};
inline uint64_t wide_base() {
  return wide_active.load(std::memory_order_acquire) ? wide_start : 0;
}
inline constexpr uint64_t kSharedRegionBase = 0x180000000ull;
inline constexpr uint64_t kCommpage = 0xFFFFFC000ull;
inline constexpr uint64_t kCommpageRo = 0xFFFFF4000ull;
inline constexpr uint64_t kNestingStart = 0xFC0000000ull;
inline constexpr uint64_t kNestingEnd = 0x1000000000ull;
// iOS user ranges (CONFIG_MAP_RANGES): allocations tagged with a heap VM tag
// (malloc's small/large/tiny/..., IOSurface, CoreGraphics, ...) go to the heap range;
// everything else to the default range. vm.malloc_ranges reports the holes.
inline constexpr uint64_t kDefaultRangeEnd = 0x400000000ull;  // ~ARM64_MAX_OFFSET_DEVICE_LARGE
inline constexpr uint64_t kHeapRangeLo = 0x500000000ull;   // 10 GiB data range, as XNU carves it
inline constexpr uint64_t kHeapRangeHi = 0x780000000ull;
inline constexpr uint64_t kAllocHint = 0x310000000ull;     // default range, above the cache
bool is_heap_tag(uint32_t tag);

inline uint64_t round_up(uint64_t v) { return (v + kPage - 1) & ~(kPage - 1); }
inline uint64_t round_down(uint64_t v) { return v & ~(kPage - 1); }
// macOS's allocator reserves a randomized fixed pointer arena above the iOS user range.
void enable_macos_heap();
void trace_reservations(bool enabled);
extern uint64_t g_heap_start, g_heap_end;
bool try_pointer_heap(uint64_t& start,uint64_t& end);
inline bool in_guest(uint64_t a) {
  if (a >= kGuestLo && a < kGuestHi) return true;
  const uint64_t base = wide_base();
  return (base && a >= base && a - base < wide_size) || (a >= g_heap_start && a < g_heap_end);
}
inline bool range_in_guest(uint64_t a, uint64_t len) {
  if (a >= kGuestLo && a <= kGuestHi && len <= kGuestHi - a) return true;
  const uint64_t base = wide_base();
  return (base && a >= base && a <= base + wide_size && len <= base + wide_size - a) ||
         (g_heap_start != 0 && a >= g_heap_start && a <= g_heap_end && len <= g_heap_end - a);
}

// Reserves the initial range PROT_NONE before other mappings.
void reserve_all();

// Drops every guest mapping and starts over (exec).
void reset();

struct Range { uint64_t lo, hi; };  // page-aligned [lo, hi)
// Drops every guest mapping except the sorted, non-overlapping `kept` ranges (inherited
// read-only shared cache segments) and starts over.
void reset_keeping(const Range* kept, int nkept);
// Registers the immutable read-only shared cache ranges so any subsequent write/unmap
// overlapping them forces a full remap on the next exec.
void set_ro_cache_ranges(const Range* ranges, int nranges);
bool reclaimable_range(uint64_t addr, uint64_t len);
// Only tracked private data, with an unchanged mapping generation.
int reclaim_private(uint64_t addr,uint64_t len,uint64_t ticket,bool unmap);
void note_ro_cache_write(uint64_t addr, uint64_t len);
bool ro_cache_dirty();
void clear_ro_cache_dirty();

// Marks [addr, addr+len) used or free in the allocator (no host mapping change).
void mark(uint64_t addr, uint64_t len, bool used, int prot = -1);
// Before installing a potentially executable replacement outside protect().
void note_may_execute(uint64_t addr, uint64_t len);
bool is_free(uint64_t addr, uint64_t len);
bool claim_if_free(uint64_t addr, uint64_t len);
// Installed while the current process has SysV attachments to retire.
inline std::atomic<void(*)(uint64_t,uint64_t)> sysv_change{};

// Finds a free, page-aligned range of len bytes at or above hint (first fit), marks it
// used and returns it; 0 if none. align is a power of two >= kPage.
uint64_t allocate(uint64_t len, uint64_t hint = kAllocHint, uint64_t align = kPage);

// Returns a range to PROT_NONE reservation and marks it free.
void release(uint64_t addr, uint64_t len);

// mach_vm_allocate / mach_vm_map of anonymous memory. *addr in/out; flags are VM_FLAGS_*
// (ANYWHERE 0x1, OVERWRITE 0x4000); mask is the alignment mask. Returns a kern_return_t.
int map_anon(uint64_t* addr, uint64_t size, uint64_t mask, uint32_t flags, int prot);
int protect(uint64_t addr, uint64_t size, int prot);
int mach_protect(uint64_t addr, uint64_t size, bool maximum, int flags);
int purgable_control(uint64_t addr, int control, int32_t& state);
void retire_purgable(uint64_t addr, uint64_t len);
size_t purge_volatile(size_t max_bytes = 16u << 20, unsigned max_objects = 16);
void discard_reusable(uint64_t addr, uint64_t len);
int zero_range(uint64_t addr, uint64_t len);
uint64_t protection_version();
int region_maximum(uint64_t at, uint64_t& lo, uint64_t& hi);
void entry_maximum(uint64_t addr, uint64_t len, int maximum);
int inherit_maximum(uint64_t src, uint64_t len, uint64_t dst);
void reset_protection_lock();
int deallocate(uint64_t addr, uint64_t size);

// Writes n bytes over executable guest code and leaves the pages readable and executable.
// In place where the host lets a mapping be writable and executable at once; else the
// pages become memory of the process's own with the same bytes, put there in one step
// (other threads may be running in them). False if neither can be done.
bool write_code(uint64_t addr, const void* bytes, size_t n);

// Makes the private anonymous memory [addr, addr + len) memory that can be mapped a second
// time (share_at): its bytes go into a memory file, which takes their place at the same
// addresses with protection `prot`. Threads that write there meanwhile wait (their write
// faults are held: write_held), so no write is lost. False if the host refuses.
bool make_shareable(uint64_t addr, uint64_t len, int prot);
// Maps the shared memory at [src, src + len) (one host mapping) again at dst, over what is
// there: the same pages at both. False if src is not shared memory.
bool share_at(uint64_t src, uint64_t len, uint64_t dst);
// In the fault handler: whether a write fault at `addr` is one make_shareable caused. It
// returns once the memory is writable again, and the instruction is to be run again.
bool write_held(uint64_t addr);

}  // namespace idroid::vm
