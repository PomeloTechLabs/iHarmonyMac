// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <sys/mman.h>

namespace idroid::reuse {

// A bounded positive cache. A miss leaves the normal lazy-free hint alone.
// Only the anonymous guest allocator and private anonymous BSD mmap can
// introduce a new range. A protection change can never create ownership.
class Ranges {
  struct Span { uint64_t lo, end; bool writable; };
  // Busy macOS apps (Safari/WebContent/WindowServer/Finder) routinely hold
  // >512 anonymous mappings. Keep 4096 slots in lazy BSS (untouched pages
  // cost no RAM) and evict the smallest span on overflow so multi-MiB heap
  // arenas remain trackable and reclaimable.
  static constexpr unsigned capacity = 4096;
  Span spans[capacity]{};
  unsigned count{};

  // First range ending strictly after this address.
  unsigned first(uint64_t addr) const {
    unsigned l=0, r=count;
    while (l<r) {
      unsigned m=l+(r-l)/2;
      if (spans[m].end<=addr) l=m+1;
      else r=m;
    }
    return l;
  }
  void erase(unsigned i,unsigned n) {
    if (!n) return;
    memmove(spans+i,spans+i+n,(count-i-n)*sizeof(Span));
    count-=n;
  }
  void insert(unsigned i,Span s) {
    if (count==capacity) {
      const uint64_t want=s.end-s.lo;
      unsigned victim=capacity;
      uint64_t smallest=want;
      for (unsigned k=0;k<count;++k) {
        const uint64_t len=spans[k].end-spans[k].lo;
        if (len<smallest) {
          smallest=len;
          victim=k;
        }
      }
      if (victim==capacity) return;
      erase(victim,1);
      if (victim<i) --i;
    }
    memmove(spans+i+1,spans+i,(count-i)*sizeof(Span));
    spans[i]=s;
    ++count;
  }
public:
  void clear() { count=0; }
  // Return only a piece of a tracked private RW mapping inside the
  // requested arena. Bound the search while holding the allocator gate.
  size_t next_writable(uint64_t& cursor,uint64_t end,size_t limit) const {
    if (cursor>=end || !limit) return 0;
    unsigned examined=0;
    for (unsigned i=first(cursor);i<count && spans[i].lo<end;++i) {
      const auto& s=spans[i];
      if (examined++==32) return 0;
      if (!s.writable) { cursor=s.end; continue; }
      if (cursor<s.lo) cursor=s.lo;
      const uint64_t room=(s.end<end ? s.end : end)-cursor;
      return room<limit ? size_t(room) : limit;
    }
    cursor=end;
    return 0;
  }
  bool covers(uint64_t lo,uint64_t end,bool write) const {
    if (lo>=end) return false;
    for (unsigned i=first(lo);i<count;++i) {
      const auto& s=spans[i];
      if (s.lo>lo || (write && !s.writable)) break;
      if (s.end>=end) return true;
      lo=s.end;
    }
    return false;
  }
  void retire(uint64_t lo,uint64_t end) {
    if (lo>=end) return;
    unsigned i=first(lo);
    if (i==count || spans[i].lo>=end) return;
    if (spans[i].lo<lo) {
      const auto old=spans[i];
      spans[i++].end=lo;
      if (old.end>end) {
        insert(i,{end,old.end,old.writable});
        return;
      }
    }
    unsigned j=i;
    while (j<count && spans[j].end<=end) ++j;
    if (j<count && spans[j].lo<end) spans[j].lo=end;
    erase(i,j-i);
  }
  // Called only for an already retired interval.
  void add(uint64_t lo,uint64_t end,bool writable) {
    if (lo>=end) return;
    unsigned i=first(lo);
    if (i && spans[i-1].end==lo && spans[i-1].writable==writable) {
      spans[i-1].end=end;
      if (i<count && spans[i].lo==end && spans[i].writable==writable) {
        spans[i-1].end=spans[i].end;
        erase(i,1);
      }
    } else if (i<count && spans[i].lo==end && spans[i].writable==writable) {
      spans[i].lo=lo;
    } else insert(i,{lo,end,writable});
  }
};

inline bool enabled{};
inline Ranges ranges;
inline std::atomic_flag busy=ATOMIC_FLAG_INIT;
inline unsigned writers{};
inline uint64_t serial{};
inline void reset() {
  // Exec and the single surviving thread after fork start without hints.
  ranges.clear();
  writers=0;
  serial=0;
  busy.clear(std::memory_order_release);
}

struct Guard {
  Guard() { while (busy.test_and_set(std::memory_order_acquire)) {} }
  ~Guard() { busy.clear(std::memory_order_release); }
};

// Retire before entering the host kernel, even on failure. No lock held
// across a mapping operation. Overlapping writers suppress both publications.
class Change {
  uint64_t lo, end, ticket;
  bool known;
public:
  Change(void* p,size_t bytes,bool preserve=false)
      : lo(reinterpret_cast<uintptr_t>(p)),end(lo+bytes) {
    Guard hold;
    ticket=++serial;
    known=!writers && (!preserve || ranges.covers(lo,end,false));
    ++writers;
    if (end<lo) ranges.clear();
    else ranges.retire(lo,end);
  }
  Change(const Change&)=delete;
  void finish(bool publish,int prot) {
    Guard hold;
    --writers;
    if (publish && known && ticket==serial && !(prot&PROT_EXEC))
      ranges.add(lo,end,prot==(PROT_READ|PROT_WRITE));
  }
};

inline void* map(void* p,size_t bytes,int prot,int flags,int fd,off_t off,bool guest=false) {
  if (!enabled || !p) return ::mmap(p,bytes,prot,flags,fd,off);
  Change op(p,bytes);
  void* result=::mmap(p,bytes,prot,flags,fd,off);
  op.finish(guest && result==p && (flags&MAP_ANONYMOUS) && (flags&MAP_PRIVATE) &&
            !(flags&MAP_SHARED) && fd==-1,prot);
  return result;
}

inline void* move(void* from,size_t original,size_t bytes,int flags,void* to) {
  if (!enabled) return ::mremap(from,original,bytes,flags,to);
  Change dest(to,bytes);
  // The zero-length form aliases a shared object without removing the source.
  if (original) {
    Guard hold;
    const uint64_t lo=reinterpret_cast<uintptr_t>(from);
    ranges.retire(lo,lo+original);
  }
  void* result=::mremap(from,original,bytes,flags,to);
  dest.finish(false,0);
  return result;
}

inline int protect(void* p,size_t bytes,int prot) {
  if (!enabled) return ::mprotect(p,bytes,prot);
  Change op(p,bytes,true);
  int rc=::mprotect(p,bytes,prot);
  op.finish(!rc,prot);
  return rc;
}

inline int unmap(void* p,size_t bytes) {
  if (!enabled) return ::munmap(p,bytes);
  Change op(p,bytes);
  int rc=::munmap(p,bytes);
  op.finish(false,0);
  return rc;
}

// Never defer a discard. A second thread cannot replace any covered page
// between this lookup and the host hint. Under contention just skip it.
inline bool snapshot(uint64_t& ticket) {
  if (!enabled || busy.test_and_set(std::memory_order_acquire)) return false;
  const bool ready=!writers;
  ticket=serial;
  busy.clear(std::memory_order_release);
  return ready;
}

template<class Drop>
inline bool discard(uint64_t lo,size_t bytes,Drop drop) {
  if (!enabled || !bytes || lo+bytes<lo || busy.test_and_set(std::memory_order_acquire)) return false;
  const bool result=ranges.covers(lo,lo+bytes,true) && drop();
  busy.clear(std::memory_order_release);
  return result;
}
}  // namespace idroid::reuse
