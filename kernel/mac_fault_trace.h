// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include "mac_image.h"

namespace idroid::fault_trace {
// Only for a published text origin. Four-byte instruction indices fit the
// journal's signed integer fields even when the shared cache spans >2 GiB.
struct Site { unsigned kind{}, word{}; };
constexpr Site site(mac_abi::CodeOrigin origin,uint64_t pc,uint64_t cache_base) {
  const auto base=origin.cache ? cache_base : origin.header;
  if (!base || pc<base || ((pc|base)&3) || (pc-base)/4>INT32_MAX ||
      origin.image.arch==mac_abi::Architecture::Unknown) return {};
  return {origin.cache ? 1u : 2u,unsigned((pc-base)/4)};
}

// A stalled instruction fetch may not name a canonical code address.
// Compare the virtual address part with published text for diagnosis only.
// Return a relative index, never a pointer for resuming or calling code.
template<class Images, class Ranges>
Site stalled_hint(const Images& images,const Ranges& cache,uint64_t pc,uint64_t cache_base) {
  if (!(pc>>48)) return {};
  const auto value=pc & 0x0000ffffffffffffull;
  return site(mac_abi::origin(images,cache,value),value,cache_base);
}

// No inline data, port names, application message IDs or pointers.
// Count delivered rights after copyout, including empty/dead names.
// Keep only the public message classes needed to distinguish a launchd
// lookup from a port rendezvous or a send-once notification.
struct Deliveries {
  std::atomic<uint32_t> entries[4]{};
  std::atomic<unsigned> generation{}, count{};
  static constexpr unsigned kind(int sender, unsigned message, bool lifecycle) {
    if (lifecycle && !sender) return message==71 ? 1 : 2;
    if (sender==1) return 3;
    if (!sender) return 4;
    if (message==0x4d525a56) return 5; // Chromium MRZV
    return 6;
  }
  void push(unsigned id,unsigned type,unsigned sends,unsigned receives,unsigned invalid,
            unsigned ool,unsigned other) {
    if (!id) return;
    if (generation.load(std::memory_order_relaxed)!=id) {
      count.store(0,std::memory_order_relaxed);
      generation.store(id,std::memory_order_release);
    }
    const auto cap=[](unsigned n){ return n<32 ? n : 31u; };
    const auto k=count.load(std::memory_order_relaxed);
    entries[k%4].store((type&7)|(cap(sends)<<3)|(cap(receives)<<8)|(cap(invalid)<<13)|
                       (cap(ool)<<18)|(cap(other)<<23),std::memory_order_relaxed);
    count.store(k+1,std::memory_order_release);
  }
  template<class Visit> void recent(unsigned id,Visit visit) const {
    if (!id || generation.load(std::memory_order_acquire)!=id) return;
    const auto n=count.load(std::memory_order_acquire);
    for (unsigned i=0;i<4 && i<n;++i) {
      const auto m=entries[(n-1-i)%4].load(std::memory_order_relaxed);
      visit(m&7,(m>>3)&31,(m>>8)&31,(m>>13)&31,(m>>18)&31,(m>>23)&31);
    }
  }
};
inline thread_local Deliveries deliveries;

// Optional session observer. Compare opaque representations on the same
// thread only. Discard on sampling. The main thread may resolve a whole
// table before using its first function. Keep that history out of TLS.
// Do not read the target, print it or use it to make a dispatch decision.
struct LookupMasks { unsigned kinds_seen{}, matches{}; };
template<unsigned Depth> struct LookupHistory {
  static_assert(Depth && !(Depth & (Depth-1)));
  static constexpr unsigned kinds=7;
  std::atomic<uint64_t> results[kinds][Depth]{};
  std::atomic<unsigned> next[kinds]{};
  std::atomic<unsigned> generation{}, seen{};
  bool note(unsigned id, uint64_t value, uint64_t kind) {
    if (!id || !(value>>48) || !kind || kind>kinds) return false;
    if (generation.load(std::memory_order_relaxed)!=id) {
      generation.store(0,std::memory_order_release);
      seen=0;
      for (auto& row:results) for (auto& slot:row) slot=0;
      for (auto& index:next) index=0;
      generation.store(id,std::memory_order_release);
    }
    const unsigned index = Depth==1 ? 0 : next[kind-1].fetch_add(1,std::memory_order_relaxed) & (Depth-1);
    results[kind-1][index].store(value,std::memory_order_release);
    seen.fetch_or(1u<<(kind-1),std::memory_order_release);
    return true;
  }
  using Sample = LookupMasks;
  Sample take(unsigned id,uint64_t pc) {
    if (!id || generation.load(std::memory_order_acquire)!=id) return {};
    Sample sample{seen.exchange(0),0};
    for (unsigned i=0;i<kinds;++i) {
      if (!(sample.kinds_seen & (1u<<i))) continue;
      for (auto& slot:results[i]) {
        const auto value=slot.exchange(0);
        if (value && value==pc) sample.matches|=1u<<i;
      }
    }
    return sample;
  }
};
using LookupResults = LookupHistory<1>;
inline thread_local LookupResults lookups;

// One exec thread writes and samples this task-local slot. Do not depend
// on the dynamic TLS resolver inside a signal handler. The IPC watcher
// receives only the masks after progress::ready.
struct LookupSample {
  static_assert(std::atomic<unsigned>::is_always_lock_free);
  static_assert(std::atomic<uint64_t>::is_always_lock_free);
  static_assert(LookupResults::kinds<=16);
  std::atomic<unsigned> masks{};
  LookupHistory<64> main;
  bool note(int owner,int tid,unsigned id,uint64_t value,uint64_t kind) {
    return owner>0 && tid==owner && main.note(id,value,kind);
  }
  void capture(unsigned id,uintptr_t pc) {
    const auto sample=main.take(id,pc);
    masks.store(sample.kinds_seen|(sample.matches<<16),std::memory_order_relaxed);
  }
  LookupResults::Sample consume() {
    const auto value=masks.exchange(0,std::memory_order_relaxed);
    return {value&65535,value>>16};
  }
};
inline LookupSample lookup_sample;

// For the debug log only. A match against the guest virtual-address
// portion of an LR is a hint, never a callable pointer or ABI decision.
// Keep it separate from the exact code origin, and never interpret the
// high bits of an unmapped PC. Subtract one instruction before lookup.
struct Caller {
  uint64_t offset{};
  mac_abi::Architecture arch{};
  bool same_image{}, cache{}, partial{};
};
template<class Images, class Ranges>
Caller caller(const Images& images, const Ranges& ranges, uint64_t header, uint64_t lr) {
  const auto value=lr & 0x0000ffffffffffffull;
  if (value<4 || (value&3)) return {};
  const auto site=value-4;
  const auto match=mac_abi::origin(images,ranges,site);
  if (match.image.arch==mac_abi::Architecture::Unknown) return {};
  return {match.header ? site-match.header : 0,match.image.arch,
          match.header && header==match.header,match.cache,lr!=value};
}

// One writer on the trapping thread. Use a bounded, lock-free snapshot:
// a fatal signal can interrupt publication. Never keep arguments, syscall
// return values, message IDs or pointers. Collapse consecutive identical
// events so a poll loop does not obscure the preceding request.
struct Calls {
  static_assert(std::atomic<uint64_t>::is_always_lock_free);
  static constexpr unsigned limit=24;
  std::atomic<uint64_t> records[limit]{};
  std::atomic<unsigned> generation{}, count{};
  void push(unsigned id,bool mach,int n,unsigned error) {
    if (!id || n<0 || n>=1024) return;
    if (generation.load(std::memory_order_relaxed)!=id) {
      count.store(0,std::memory_order_relaxed);
      generation.store(id,std::memory_order_release);
    }
    const auto mark=uint64_t(n) | (uint64_t(mach)<<10) | (uint64_t(error)<<11);
    const auto k=count.load(std::memory_order_relaxed);
    if (k && records[(k-1)%limit].load(std::memory_order_relaxed)==mark) return;
    records[k%limit].store(mark,std::memory_order_relaxed);
    count.store(k+1,std::memory_order_release);
  }
  template<class Visit>
  void recent(unsigned id,Visit visit) const {
    if (!id || generation.load(std::memory_order_acquire)!=id) return;
    const auto k=count.load(std::memory_order_acquire);
    for (unsigned i=0;i<k && i<limit;++i) {
      const auto mark=records[(k-i-1)%limit].load(std::memory_order_relaxed);
      visit(bool(mark&1024),int(mark&1023),unsigned(mark>>11));
    }
  }
};
} // namespace idroid::fault_trace
