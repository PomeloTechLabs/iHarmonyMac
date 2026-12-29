// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <sys/mman.h>
#include <unistd.h>
#include "host_memory.h"
#include "mac_reuse.h"
#include "memobj.h"
#include "vm.h"

namespace idroid::reclaim {
// Diagnostic polling is independent of normal desktop pressure delivery.
inline bool desktop() {
#if defined(__OHOS__) && !defined(NDEBUG)
  static const bool enabled=std::getenv("MINE_TEST_DESKTOP_RECLAIM")!=nullptr;
  return enabled;
#else
  return false;
#endif
}
inline bool adaptive() {
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
  const auto on=[](const char* name) {
    const char* value=std::getenv(name);
    return value && value[0]=='1' && !value[1];
  };
  static const bool enabled=on("MINE_TEST_SERVICE_MEMORY") && on("MINE_TEST_TRACKED_REUSE") &&
      on("MINE_TEST_LOCAL_SERVICES") && on("MINE_TEST_VIRTUAL_DISPLAY");
  return enabled && !desktop();
#else
  return false;
#endif
}
inline bool available(bool terminal) { return terminal || desktop() || adaptive(); }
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
static_assert(offsetof(Header, capacity) == 16 && offsetof(Header, maximum) == 20);
static_assert(offsetof(Header, head) == 88 && offsetof(Header, busy) == 96 &&
              offsetof(Header, tail) == 104);
struct State {
  uint64_t address, size;
  uint32_t capacity, maximum;
  uint64_t reclaimed{}, reported{};
  bool failed{}, pressure_managed{};
};
inline State state{};
// The IPC watcher can survive exec. A delayed opportunity belongs to
// exactly one successfully registered desktop ring, even at the same VA.
inline std::atomic<uint64_t> published_generation{};
inline uint64_t next_generation{}; // serialized by Guard
inline uint64_t generation() { return published_generation.load(std::memory_order_acquire); }
inline bool retired(const uint32_t* flag) {
  return flag && __atomic_load_n(flag,__ATOMIC_ACQUIRE);
}
inline std::atomic_flag lock = ATOMIC_FLAG_INIT;
struct Guard {
  Guard() { while (lock.test_and_set(std::memory_order_acquire)) {} }
  ~Guard() { lock.clear(std::memory_order_release); }
};

inline void reset() {
  // Exec replaces the guest mappings. A fork alone inherits a private copy.
  Guard guard;
  published_generation.store(0,std::memory_order_release);
  state = {};
}

// Registration, active() and reset() use the same lock even without draining.
// Take it before every fork so both return paths release their own copy.
// Otherwise a child can inherit a permanently locked flag from a sibling.
inline pid_t fork_guest() {
  Guard guard;
  const pid_t child=::fork();
  if (!child) state.reclaimed=state.reported=0;
  return child;
}

// 26B131 subtracts the returned bytes even when the trap fails. Write the
// timestamp first so a failed timestamp cannot make a retry double-count.
inline int accounting(bool self, uint64_t bytes_out, uint64_t time_out, uint64_t now,
                      const uint32_t* retiring=nullptr) {
  if (!self) return 16;  // KERN_INVALID_TASK
  Guard guard;
  if (retired(retiring)) return 14;
  if (!state.address) return 56;  // KERN_NOT_FOUND
  auto put = [](uint64_t dst, uint64_t value) {
    return vm::range_in_guest(dst, sizeof value) &&
           copy_local(reinterpret_cast<void*>(dst), &value, sizeof value) == sizeof value;
  };
  if (time_out && !put(time_out, now)) return 1;
  if (bytes_out) {
    if (!put(bytes_out, state.reclaimed - state.reported)) return 1;
    state.reported = state.reclaimed;
  }
  return 0;
}

inline bool active() {
  Guard guard;
  return state.address != 0;
}

inline int allocate(uint32_t capacity, uint32_t maximum, uint64_t& address, bool managed=false,
                    const uint32_t* retiring=nullptr) {
  Guard guard;
  address = 0;
  if (retired(retiring)) return 14;
  if (!capacity || maximum < capacity) return 4;
  if (maximum > 0x7ffff8) return 3;
  if (state.address) return 0x20004006;  // VM_RECLAIM_RESOURCE_SHORTAGE
  const auto bytes = vm::round_up(sizeof(Header) + maximum * sizeof(Entry));
  uint64_t base = 0;
  int kr = vm::map_anon(&base, bytes, 0, 1, PROT_READ | PROT_WRITE);
  if (kr) return kr;
  // Keep the initial lengths for direct MIG users too. Publish only after
  // the checked write. The guest allocator sets its own timing fields.
  alignas(8) const uint32_t lengths[] = {capacity, maximum};
  auto* dst = reinterpret_cast<void*>(base + offsetof(Header, capacity));
  if (copy_local(dst, lengths, sizeof lengths) != sizeof lengths) {
    vm::deallocate(base, bytes);
    return 1;
  }
  state = {base, bytes, capacity, maximum};
  state.pressure_managed=managed;
  if (managed) published_generation.store(++next_generation,std::memory_order_release);
  address = base;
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
  return vm::reclaimable_range(e.addr, e.size) &&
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

inline int discard(const Entry& e, uint64_t& done) {
  done = 0;
  if (!e.size && !e.addr) return 0;  // cancelled
  if (!e.size || !vm::range_in_guest(e.addr, e.size)) return 4;
  // FREE keeps both partial pages. DEALLOCATE uses Mach page rounding.
  const bool free = e.action == 1;
  const auto lo = free ? vm::round_up(e.addr) : vm::round_down(e.addr);
  const auto hi = free ? vm::round_down(e.addr + e.size) : vm::round_up(e.addr + e.size);
  if (free && hi <= lo) return 0;
  if ((!free && e.action != 2) || !vm::reclaimable_range(lo, hi - lo) ||
      (lo < state.address + state.size && hi > state.address)) return 4;
  int kr = free ? (madvise(reinterpret_cast<void*>(lo), hi - lo, MADV_DONTNEED) ? 1 : 0)
                : vm::deallocate(lo, hi - lo);
  if (!kr) done = hi - lo;
  return kr;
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

// A producer cancelling the tail can win between our first read and the
// busy store. Relinquish the cancelled suffix and repeat the handshake
// for the shorter prefix. Never extend the claim to newly appended work.
template<class ReadTail>
inline int claim(Header* h,uint64_t head,uint64_t& end,ReadTail read_tail) {
  for (unsigned attempt=0;attempt<4;++attempt) {
    if (!publish(&h->busy,end)) {
      // No claim was made if the first store hit a read-only ring.
      if (!attempt) end=head;
      return 1;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    uint64_t tail;
    if (!read_tail(tail)) return 1;
    if (tail<head || tail-head>state.capacity) return 4;
    if (tail>=end) return 0;
    end=tail;
    if (end==head) {
      if (publish(&h->busy,head)) return 0;
      state.failed=true;
      return 1;
    }
  }
  return 14;
}

// The caller holds lock. Both paths publish busy, fence, recheck tail and
// consume in order. The watcher never splits an entry or skips a failed one.
inline int consume(uint32_t count, bool resize, uint64_t& bytes, Batch* batch) {
  bytes = 0;
  if (!count) return 4;
  if (!state.address) return resize ? 16 : 4;
  if (resize && count > state.maximum) return 3;
  if (state.failed) return 1;
  auto* h = reinterpret_cast<Header*>(state.address);
  uint64_t head, tail;
  if (!read_index(&h->head, head) || !read_index(&h->tail, tail)) return 1;
  if (tail < head || tail - head > state.capacity) return 4;
  uint64_t busy;
  if (!read_index(&h->busy, busy)) return 1;
  if (busy != head) return 14;
  uint64_t target = resize || count >= tail - head ? tail : head + count;
  uint64_t end = head;
  int kr = 0;
  while (head < target) {
    if (head == end) {
      // Do not take ownership of a whole large ring during a flush.
      end = target - head > 64 ? head + 64 : target;
      const uint64_t requested=end;
      kr=claim(h,head,end,[&](uint64_t& n) { return read_index(&h->tail,n); });
      if (kr || head==end) break;
      if (end<requested) target=end;
    }
    uint64_t ticket=0;
    if (batch && !reuse::snapshot(ticket)) { kr=14; break; }
    auto* slot = reinterpret_cast<Entry*>(h + 1) + head % state.capacity;
    Entry e{};
    if (copy_local(&e, slot, sizeof e) != sizeof e) { kr = 1; break; }
    const bool measure = batch && (e.addr || e.size);
    if (measure) {
      if (!valid_target(e)) { kr=4; break; }
      if (e.size>Batch::limit-bytes) break;
      int prot=0;
      bool backed=true;
      if (memobj::has_local_overlap(e.addr,e.size) ||
          memobj::protection_info(e.addr,e.size,&prot,&backed) || backed ||
          prot!=(PROT_READ|PROT_WRITE)) { kr=2; break; }
    }
    // Verify that the claimed slot can also be cleared before any irreversible
    // change. If the operation fails, put it back before releasing busy.
    constexpr Entry empty{};
    const auto written = copy_local(slot, &empty, sizeof empty);
    if (written != sizeof empty) {
      if (written > 0 && copy_local(slot, &e, sizeof e) != sizeof e) state.failed=true;
      kr = 1;
      break;
    }
    uint64_t before=0, after=0, done=0;
    const bool measured = measure && resident(e, before);
    if (measure) {
      kr=vm::reclaim_private(e.addr,e.size,ticket,e.action==2);
      if (!kr) done=e.size;
    } else kr = discard(e, done);
    if (kr) {
      if (copy_local(slot, &e, sizeof e) != sizeof e) { state.failed=true; kr=1; }
      break;
    }
    if (measure) {
      if (measured && resident(e,after)) {
        batch->before+=before;
        batch->after+=after;
      } else batch->unmeasured+=done;
      state.reclaimed+=done;
    }
    bytes += done;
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
  if (end != head && !publish(&h->busy, head)) { state.failed=true; return 1; }
  if (!kr && resize) state.capacity = count;
  return kr;
}
inline int flush(uint32_t count, bool resize, uint64_t& bytes,const uint32_t* retiring=nullptr) {
  Guard guard;
  if (retired(retiring)) { bytes=0; return 14; }
  const int kr=consume(count,resize,bytes,nullptr);
  // MIG sends only the status on failure. Credit an already consumed
  // prefix to the next accounting trap, never to a retried flush.
  if (kr) state.reclaimed+=bytes;
  return kr;
}
inline int drain(Batch& batch,bool pressure_only=false,uint64_t expected=0) {
  batch={};
  if (lock.test_and_set(std::memory_order_acquire)) return 14;
  struct Unlock { ~Unlock() { lock.clear(std::memory_order_release); } } unlock;
  if (!state.address || (pressure_only && !state.pressure_managed) ||
      (expected && expected!=generation())) return 0;
  int kr=consume(4,false,batch.bytes,&batch);
  batch.total=state.reclaimed;
  return kr;
}
}  // namespace idroid::reclaim
