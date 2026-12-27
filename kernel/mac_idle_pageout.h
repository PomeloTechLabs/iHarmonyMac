// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "mac_pressure.h"
#include "mac_reuse.h"
#include <atomic>
#include <cstdint>
#include <string_view>

// Experimental, opt-in. Reversible OS paging of a sleeping service's own
// heap only. A successful hint is never credit against the launch budget.
namespace idroid::idle_pageout {
constexpr uint64_t second=1000000000ull;
constexpr size_t chunk=64u<<10, maximum=2u<<20;

inline bool service(std::string_view path) {
  // Match the executable paths in 26B131. Short names are ambiguous.
  return path=="/System/Library/CoreServices/iconservicesagent" ||
         path=="/System/Library/CoreServices/iconservicesd" ||
         path=="/System/Library/Frameworks/ApplicationServices.framework/Versions/A/"
               "Frameworks/ATS.framework/Versions/A/Support/fontworker" ||
         path=="/usr/libexec/colorsyncd" || path=="/usr/libexec/mobileassetd" ||
         path=="/System/Library/PrivateFrameworks/CascadeSets.framework/Versions/A/"
               "XPCServices/SetStoreUpdateService.xpc/Contents/MacOS/SetStoreUpdateService";
}

// The session owner renews this lease on fresh measured pressure only.
// Leave room for ordinary cache trimming and cancel during launch bursts.
struct Gate {
  std::atomic<uint64_t> until{}, last{};
  // Cumulative observations, not unique services or reclaimed memory.
  std::atomic<unsigned> samples{}, idle{}, allowed{}, drained{}, resident{};
  std::atomic<unsigned> attempts{}, accepted_kib{}, failed{}, slow{};
  void update(const pressure::DesktopUsage& u,pressure::HostSample host,uint64_t now) {
    const auto tier=pressure::host_ram_tier(host.total);
    const auto limit=pressure::SessionTrim::window_limit(tier);
    const bool tight=tier.floor_kib && host.valid_free && host.available>=tier.floor_kib &&
        host.available<tier.expand_avail_kib && host.free<tier.expand_free_kib/2;
    const bool fresh=u.newest_ns && u.newest_ns<=now && now-u.newest_ns<6*second;
    const bool ready=tight && fresh && !u.pending_kib && u.live && u.live==u.measured &&
        u.measured_kib()>=limit-384*1024;
    until.store(ready ? now+second : 0,std::memory_order_release);
  }
  bool open(uint64_t now) const {
    const auto expires=until.load(std::memory_order_acquire);
    return expires>now && expires-now<=second;
  }
  bool claim(uint64_t now) {
    auto prev=last.load(std::memory_order_relaxed);
    // At most one 64 KiB attempt per 50 ms across the desktop.
    return open(now) && now>=prev && now-prev>=second/20 &&
           last.compare_exchange_strong(prev,now,std::memory_order_relaxed);
  }
};

// Owned by one task watcher. Count only time observed in this exact image.
// A new image resets all limits. Waking up after the first hint stops
// further paging of that image, even if the service goes idle again.
struct Watch {
  uint64_t since{}, cpu_base{}, last{}, cursor{}, initial_swap{}, peak_swap{}, empty_at{};
  size_t sent{};
  bool done{};
  bool observe(uint64_t now,uint64_t cpu,uint64_t swap,bool idle) {
    if (done) return false;
    if (!idle || !now || !cpu || !last || now<last || now-last>=12*second ||
        cpu<cpu_base || cpu-cpu_base>second/10) {
      if (sent) done=true;
      since=last=idle && cpu ? now : 0;
      empty_at=0;
      cpu_base=cpu;
      return false;
    }
    last=now;
    if (sent) {
      if (swap>peak_swap) peak_swap=swap;
      // Do not repeatedly request an ineffective operation or chase
      // pages that have already faulted back into the working set.
      if (peak_swap-swap>=chunk || (sent>=4*chunk && peak_swap-initial_swap<chunk))
        done=true;
    }
    return !done && now-since>=60*second;
  }
  // A dormant IPC connection can retain send rights indefinitely. For a
  // reversible hint, require two consecutive empty queues rather than
  // treating an outstanding reference as active work.
  bool drained(uint64_t now,bool empty) {
    const auto prior=empty_at;
    empty_at=empty ? now : 0;
    return empty && prior && now>prior && now-prior<6*second;
  }
  void result(Gate& gate,size_t bytes,uint64_t swap,bool ok,uint64_t elapsed) {
    gate.attempts.fetch_add(1,std::memory_order_relaxed);
    if (!ok) {
      gate.failed.fetch_add(1,std::memory_order_relaxed);
      done=true;
      return;
    }
    gate.accepted_kib.fetch_add(bytes>>10,std::memory_order_relaxed);
    if (!sent) initial_swap=peak_swap=swap;
    sent+=bytes;
    if (sent>=maximum) done=true;
    if (elapsed>=2*second/1000) {
      gate.slow.fetch_add(1,std::memory_order_relaxed);
      done=true;
    }
  }
};

// Snapshot the range and the mapping generation together. mincore neither
// faults in absent pages nor proves ownership. Do it outside the spinlock.
struct Candidate {
  static constexpr size_t scan=16*chunk;
  uint64_t address{}, generation{};
  size_t bytes{};
  bool find(Watch& w,uint64_t lo,uint64_t end) {
    if (w.done || w.sent>=maximum || !lo || lo>=end || !reuse::enabled ||
        reuse::busy.test_and_set(std::memory_order_acquire)) return false;
    if (w.cursor<lo) w.cursor=lo;
    bytes=reuse::writers ? 0 : reuse::ranges.next_writable(w.cursor,end,scan);
    address=w.cursor;
    generation=reuse::serial;
    reuse::busy.clear(std::memory_order_release);
    w.cursor+=bytes;
    if (!bytes && w.cursor>=end) w.done=true;
    return bytes && !((address|bytes)&4095);
  }
  // One mincore per turn. Skip untouched holes without waiting a full
  // reporting period per 64 KiB. Only submit contiguous resident pages.
  bool resident(Watch& w,long page) {
    unsigned char vec[scan/4096]{};
    if ((page!=4096 && page!=16384) || !bytes || bytes>scan || w.sent>=maximum ||
        (address|bytes)%page || mincore(reinterpret_cast<void*>(address),bytes,vec)) return false;
    const auto pages=bytes/page;
    size_t first=0;
    while (first<pages && !(vec[first]&1)) ++first;
    if (first==pages) return false;
    size_t run=0;
    const auto limit=(maximum-w.sent<chunk ? maximum-w.sent : chunk)/page;
    while (run<limit && first+run<pages && (vec[first+run]&1)) ++run;
    address+=first*page;
    bytes=run*page;
    w.cursor=address+bytes;
    return bytes!=0;
  }
  template<class Hint>
  bool submit(Hint hint) const {
    // One bounded call only. No IPC, VM or process table lock here.
    return bytes && bytes<=chunk && reuse::discard(address,bytes,[&] {
      return !reuse::writers && generation==reuse::serial &&
             hint(reinterpret_cast<void*>(address),bytes);
    });
  }
};
}  // namespace idroid::idle_pageout
