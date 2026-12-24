// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <sys/mman.h>
#include <unistd.h>
#include "host_memory.h"
#include "memobj.h"
#include "vm.h"

namespace idroid::reclaim {
// Shared by the guest capability query and the Mach service. Keep the
// existing PTY behavior and make desktop registration a session experiment.
inline bool desktop() {
#if defined(__OHOS__) && !defined(NDEBUG)
  static const bool enabled=std::getenv("MINE_TEST_DESKTOP_RECLAIM")!=nullptr;
  return enabled;
#else
  return false;
#endif
}
inline bool available(bool terminal) { return terminal || desktop(); }
inline bool drain_enabled() {
#if defined(__OHOS__) && !defined(NDEBUG)
  static const bool drain=desktop() && std::getenv("MINE_TEST_DRAIN_RECLAIM");
  return drain;
#else
  return false;
#endif
}

// The 26B131 libsystem_kernel ABI has a 128-byte header and 16-byte entries.
// The user allocator serializes producers. The consumer publishes busy before
// re-reading tail, so cancellation can take a pending entry back.
struct Entry {
  uint64_t addr;
  uint32_t size;
  uint8_t action, padding[3];
};
struct Header {
  uint64_t reserved[2];
  uint32_t capacity, maximum;
  uint64_t padding[8];
  uint64_t head, busy, tail;
  uint64_t unused[2];
};
static_assert(sizeof(Header) == 128 && sizeof(Entry) == 16);
static_assert(offsetof(Header, head) == 88 && offsetof(Header, tail) == 104);
struct State {
  uint64_t address, size;
  uint32_t capacity, maximum;
  uint64_t reclaimed{};
  bool failed{};
};
inline State state{};
inline std::atomic_flag lock = ATOMIC_FLAG_INIT;
struct Guard {
  Guard() { while (lock.test_and_set(std::memory_order_acquire)) {} }
  ~Guard() { lock.clear(std::memory_order_release); }
};

inline void reset() {
  // Exec replaces the guest mappings. A fork alone inherits a private copy.
  Guard guard;
  state = {};
}

// Registration, active() and reset() use the same lock even without draining.
// Take it before every fork so both return paths release their own copy.
// Otherwise a child can inherit a permanently locked flag from a sibling.
inline pid_t fork_guest() {
  Guard guard;
  const pid_t child=::fork();
  if (!child) state.reclaimed=0;
  return child;
}

inline bool accounting(uint64_t& bytes) {
  Guard guard;
  if (!state.address) return false;
  bytes=state.reclaimed;
  return true;
}

inline bool active() {
  Guard guard;
  return state.address != 0;
}

inline int allocate(uint32_t capacity, uint32_t maximum, uint64_t& address) {
  Guard guard;
  if (!capacity || maximum < capacity || maximum > 0x7ffff8 || state.address) return 4;
  const auto bytes = vm::round_up(sizeof(Header) + maximum * sizeof(Entry));
  address = 0;
  int kr = vm::map_anon(&address, bytes, 0, 1, PROT_READ | PROT_WRITE);
  if (kr) return kr;
  state = {address, bytes, capacity, maximum};
  // The allocator initializes the timing fields after receiving its reply.
  auto* h = reinterpret_cast<Header*>(address);
  h->capacity = capacity;
  h->maximum = maximum;
  return 0;
}

inline bool read_index(const uint64_t* p, uint64_t& value) {
  // OHOS uses a single aligned load/store for the whole index. Keep the
  // checked copy so a guest unmap can still be handled as an address error.
  if (copy_local(&value, p, 8) != 8) return false;
  std::atomic_thread_fence(std::memory_order_acquire);
  return true;
}
inline bool publish(uint64_t* p, uint64_t value) {
  std::atomic_thread_fence(std::memory_order_release);
  return copy_local(p, &value, 8) == 8;
}

// Accounting never takes ownership of queue entries.
inline bool queued(uint32_t& count) {
  Guard guard;
  if (!state.address) return false;
  auto* h=reinterpret_cast<Header*>(state.address);
  uint64_t head, tail;
  if (!read_index(&h->head,head) || !read_index(&h->tail,tail) ||
      tail<head || tail-head>state.capacity) return false;
  count=static_cast<uint32_t>(tail-head);
  return true;
}

inline bool valid_target(const Entry& e) {
  return e.size && vm::range_in_guest(e.addr, e.size) &&
         !((e.addr | e.size) & (vm::kPage - 1)) &&
         (e.addr >= state.address + state.size || e.addr + e.size <= state.address) &&
         (e.action == 1 || e.action == 2);
}

// Observations do not claim slots. The producer may cancel an entry even
// between two identical index reads. Never use this estimate to free pages.
struct Sample {
  uint32_t queued{}, scanned{}, cancelled{}, invalid{};
  uint64_t free_bytes{}, unmap_bytes{};
};
inline bool sample(Sample& out) {
  if (lock.test_and_set(std::memory_order_acquire)) return false;
  struct Unlock { ~Unlock() { lock.clear(std::memory_order_release); } } unlock;
  if (!state.address) return false;
  auto* h=reinterpret_cast<const Header*>(state.address);
  uint64_t head, tail, again;
  if (!read_index(&h->head,head) || !read_index(&h->tail,tail) ||
      tail<head || tail-head>state.capacity) return false;
  Sample s{};
  s.queued=static_cast<uint32_t>(tail-head);
  // Bounded even after a resize. The initial desktop capacity is 1016.
  const auto* slots=reinterpret_cast<const Entry*>(h+1);
  while (s.scanned<s.queued && s.scanned<1024) {
    Entry e{};
    if (copy_local(&e,slots+(head+s.scanned)%state.capacity,sizeof e)!=sizeof e) return false;
    ++s.scanned;
    if (!e.size && !e.addr) ++s.cancelled;
    else if (!valid_target(e)) ++s.invalid;
    else if (e.action==1) s.free_bytes+=e.size;
    else s.unmap_bytes+=e.size;
  }
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (!read_index(&h->tail,again) || again!=tail ||
      !read_index(&h->head,again) || again!=head) return false;
  out=s;
  return true;
}

inline int discard(const Entry& e) {
  if (!e.size && !e.addr) return 0;  // cancelled
  if (!valid_target(e)) return 4;
  if (e.action == 2) return vm::deallocate(e.addr, e.size);
  // VM_RECLAIM_FREE preserves the mapping. Try lazy discard first.
  auto* base = reinterpret_cast<void*>(e.addr);
#ifdef MADV_FREE
  if (!madvise(base, e.size, MADV_FREE)) return 0;
#endif
  return madvise(base, e.size, MADV_DONTNEED) == 0 ? 0 : 1;
}

// Count residency before publishing head, while the producer cannot reuse
// the range. Both readings cover the same pages. Do not fault them in.
inline bool resident(const Entry& e, uint64_t& bytes) {
  const long page=sysconf(_SC_PAGESIZE);
  if (page<4096 || e.size%page) return false;
  unsigned char pages[256];
  bytes=0;
  for (size_t at=0;at<e.size;) {
    size_t n=(e.size-at)/page;
    if (n>sizeof pages) n=sizeof pages;
    if (mincore(reinterpret_cast<void*>(e.addr+at),n*page,pages)) return false;
    for (size_t i=0;i<n;++i) if (pages[i]&1) bytes+=page;
    at+=n*page;
  }
  return true;
}
struct Batch {
  static constexpr uint64_t limit=16u<<20;
  uint64_t bytes{}, before{}, after{}, unmeasured{}, total{};
  uint32_t slots{}, cancelled{};
};

// The caller holds lock. Both paths publish busy, fence, recheck tail and
// consume in order. The watcher never splits an entry or skips a failed one.
inline int consume(uint32_t count, bool resize, uint64_t& bytes, Batch* batch) {
  bytes = 0;
  if (!state.address || !count || (resize && count > state.maximum)) return 4;
  if (state.failed) return 1;
  auto* h = reinterpret_cast<Header*>(state.address);
  uint64_t head, tail;
  if (!read_index(&h->head, head) || !read_index(&h->tail, tail)) return 1;
  if (tail < head || tail - head > state.capacity) return 4;
  if (batch) {
    if (tail==head) return 0;
    uint64_t busy;
    if (!read_index(&h->busy,busy) || busy!=head) return 14;
  }
  const uint64_t end = resize || count >= tail - head ? tail : head + count;
  if (!publish(&h->busy, end)) return 1;
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if (!read_index(&h->tail, tail) || tail < end || tail-head>state.capacity) {
    if (!publish(&h->busy, head)) state.failed=true;
    return 14;  // KERN_ABORTED, producer cancelled a pending operation
  }
  int kr = 0;
  while (head < end) {
    auto* slot = reinterpret_cast<Entry*>(h + 1) + head % state.capacity;
    Entry e{};
    if (copy_local(&e, slot, sizeof e) != sizeof e) { kr = 1; break; }
    if (batch && (e.addr || e.size)) {
      if (!valid_target(e)) { kr=4; break; }
      if (e.size>Batch::limit-bytes) break;
      int prot=0;
      bool backed=true;
      if (memobj::protection_info(e.addr,e.size,&prot,&backed) || backed ||
          prot!=(PROT_READ|PROT_WRITE)) { kr=2; break; }
      uint64_t before=0,after=0;
      const bool measured=resident(e,before);
      // A claimed FREE entry stays mapped. Drop private pages immediately
      // instead of leaving dirty pages to the host's lazy free policy.
      kr=e.action==1 ? (madvise(reinterpret_cast<void*>(e.addr),e.size,MADV_DONTNEED) ? 1 : 0)
                     : vm::deallocate(e.addr,e.size);
      if (!kr) {
        if (measured && resident(e,after)) {
          batch->before+=before;
          batch->after+=after;
        } else batch->unmeasured+=e.size;
        state.reclaimed+=e.size;
      }
    } else kr = discard(e);
    if (kr) break;
    bytes += e.size;
    ++head;
    if (!publish(&h->head, head)) {
      // A successful discard must never be repeated on a reused address.
      state.failed=true;
      return 1;
    }
    if (batch) {
      ++batch->slots;
      batch->cancelled+=e.size==0;
    }
  }
  if (!publish(&h->busy, head)) { state.failed=true; return 1; }
  if (!kr && resize) state.capacity = count;
  return kr;
}
inline int flush(uint32_t count, bool resize, uint64_t& bytes, uint64_t* total=nullptr) {
  Guard guard;
  int kr=consume(count,resize,bytes,nullptr);
  if (total) *total=state.reclaimed;
  return kr;
}
inline int drain(Batch& batch) {
  batch={};
  if (lock.test_and_set(std::memory_order_acquire)) return 14;
  struct Unlock { ~Unlock() { lock.clear(std::memory_order_release); } } unlock;
  if (!state.address) return 0;
  int kr=consume(4,false,batch.bytes,&batch);
  batch.total=state.reclaimed;
  return kr;
}
}  // namespace idroid::reclaim
