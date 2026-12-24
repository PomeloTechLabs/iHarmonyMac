// SPDX-License-Identifier: GPL-3.0-or-later

#include "shm.h"

#include <fcntl.h>
#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <signal.h>

#include <cerrno>
#include <cstdio>
#include <cstddef>
#include <climits>
#include <cstring>
#include <new>
#include <ctime>

#include "log.h"

namespace idroid::shm {
namespace {

// Arena: a header, then memory handed out in size classes (powers of two from 32 bytes to
// 1 MiB, each with a free list) and, above that, whole runs of pages from a bump pointer
// (large blocks are kept on their own free list by exact page count).
constexpr uint64_t kArenaSize = 8ull << 30;  // virtual; pages are allocated on touch
constexpr int kClasses = 16;                 // 32 << 0 .. 32 << 15 (1 MiB)

struct Block {  // header in front of every allocation
  uint64_t size;  // class size or page-run size
  Block* next;    // free list link
};

struct Header {
  Lock lock;
  uint64_t bump;  // offset of the first unused byte
  Block* free_class[kClasses];
  Block* free_large;
  Block* cold[kClasses];  // already processed, reused after the warm list
};

Header* g_hdr;
uint8_t* g_base;

int class_of(size_t n) {
  size_t c = 32;
  for (int i = 0; i < kClasses; ++i, c <<= 1)
    if (n <= c) return i;
  return -1;
}

}  // namespace

namespace {

constexpr uint32_t kWaiters = FUTEX_WAITERS, kTid = FUTEX_TID_MASK;
// How long a locker sleeps before it looks whether the owner still exists.
constexpr long kOwnerCheckNs = 100 * 1000 * 1000;
constexpr uint64_t kLookUs = 4;  // brief spin for short critical sections without starving preempted holders

inline uint64_t ticks() {
  uint64_t t;
  asm volatile("mrs %0, cntvct_el0" : "=r"(t));
  return t;
}
inline uint64_t tick_rate() {
  uint64_t f;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
  return f;
}

// Does thread `tid` (of any process) still run? /proc/<tid>/stat: "pid (comm) state ...";
// a zombie (a main thread that ended, a process nobody has reaped yet) holds nothing.
bool thread_alive(uint32_t tid) {
  char path[40], buf[256];
  snprintf(path, sizeof path, "/proc/%u/stat", tid);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  // Hidden procfs entries can return ENOENT for a live owner. Never
  // steal a live thread's lock. Signal zero is only an existence check.
  if (fd < 0) return kill(static_cast<pid_t>(tid), 0) == 0 || errno != ESRCH;
  ssize_t n = read(fd, buf, sizeof buf - 1);
  close(fd);
  if (n <= 0) return kill(static_cast<pid_t>(tid), 0) == 0 || errno != ESRCH;
  buf[n] = 0;
  const char* paren = strrchr(buf, ')');
  return !(paren && paren[1] == ' ' && (paren[2] == 'Z' || paren[2] == 'X'));
}

}  // namespace

void Lock::lock(const std::atomic<uint32_t>* site) {
  uint32_t tid = static_cast<uint32_t>(gettid());
  bool waited = false, looked = false;
  uint32_t last_owner = 0, consecutive_timeouts = 0;
  while (true) {
    uint32_t v = s_.load(std::memory_order_relaxed);
    if ((v & kTid) == 0) {
      // Free: take it. After a wait keep the waiters bit, others may still sleep on it.
      uint32_t nv = tid | (waited || (v & kWaiters) ? kWaiters : 0);
      if (s_.compare_exchange_weak(v, nv, std::memory_order_acquire)) return;
      continue;
    }
    if (!looked) {
      // Short spin for uncontended-microsecond critical sections; sleep quickly if the
      // holder is preempted or doing heavier work.
      looked = true;
      static const uint64_t kLimit = [] {
        uint64_t l = tick_rate() * kLookUs / 1000000;
        return l ? l : 1;
      }();
      uint64_t t0 = ticks();
      do {
        asm volatile("yield");
        v = s_.load(std::memory_order_relaxed);
      } while ((v & kTid) != 0 && ticks() - t0 < kLimit);
      continue;
    }
    if (!(v & kWaiters)) {
      if (!s_.compare_exchange_weak(v, v | kWaiters, std::memory_order_relaxed)) continue;
      v |= kWaiters;
    }
    struct timespec ts = {0, kOwnerCheckNs};
    long r = syscall(SYS_futex, &s_, FUTEX_WAIT, v, &ts, nullptr, 0);
    waited = true;
    if (r < 0 && errno == ETIMEDOUT) {
      const uint32_t owner = v & kTid;
      if (owner != last_owner) {
        last_owner = owner;
        consecutive_timeouts = 0;
      }
      if (++consecutive_timeouts == 50 && (log_on(Log::kFrames) || log_on(Log::kLoad))) {
        const auto caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
        const auto anchor = reinterpret_cast<uintptr_t>(&wake_all);
        logf("ikernel: shared lock wait tid=%u owner=%u lock=%p owner_site=%u caller_delta=%lld",
             tid, owner, static_cast<void*>(this), site ? site->load(std::memory_order_relaxed) : 0,
             static_cast<long long>(caller - anchor));
      }
      if (thread_alive(owner)) continue;
      // The owner died holding it (SIGKILL from launchd, a crash inside the kernel):
      // whoever replaces the dead owner's word has the lock.
      if (s_.compare_exchange_strong(v, tid | kWaiters, std::memory_order_acquire)) {
        logf("ikernel: recovered a lock whose owner (thread %u) died", v & kTid);
        return;
      }
    }
  }
}

void Lock::unlock() {
  uint32_t v = s_.exchange(0, std::memory_order_release);
  if (v & kWaiters) syscall(SYS_futex, &s_, FUTEX_WAKE, 1, nullptr, nullptr, 0);
}

void futex_wake_one(std::atomic<uint32_t>* w) {
  syscall(SYS_futex, w, FUTEX_WAKE, 1, nullptr, nullptr, 0);
}

void futex_wake_all(std::atomic<uint32_t>* w) {
  syscall(SYS_futex, w, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
}

void wake_all(std::atomic<uint32_t>* w) {
  w->fetch_add(1, std::memory_order_release);
  futex_wake_all(w);
}

bool wait(std::atomic<uint32_t>* w, uint32_t expect, int64_t timeout_ns) {
  struct timespec ts, *tp = nullptr;
  if (timeout_ns >= 0) {
    ts = {static_cast<time_t>(timeout_ns / 1000000000), static_cast<long>(timeout_ns % 1000000000)};
    tp = &ts;
  }
  long r = syscall(SYS_futex, w, FUTEX_WAIT, expect, tp, nullptr, 0);
  return !(r < 0 && errno == ETIMEDOUT);
}

void init() {
  int fd = static_cast<int>(syscall(SYS_memfd_create, "ikernel-shared", 1 /*MFD_CLOEXEC*/));
  if (fd < 0 || ftruncate(fd, static_cast<off_t>(kArenaSize)) != 0) fatal("shared arena: memfd");
  void* p = mmap(nullptr, kArenaSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, fd, 0);
  if (p == MAP_FAILED) fatal("shared arena: mmap");
  close(fd);
  g_base = static_cast<uint8_t*>(p);
  g_hdr = reinterpret_cast<Header*>(g_base);
  new (g_hdr) Header();
  g_hdr->bump = (sizeof(Header) + 63) & ~63ull;
}

// The allocation remains private until its owner publishes the message.
// Copy and zero initialization both happen after releasing the arena lock.
template<bool copying>
static uint8_t* acquire(size_t n, const void* source) {
  int c = class_of(n + sizeof(Block));
  Block* b;
  bool fresh = false;  // fresh arena memory is already zero (memfd pages)
  {
    Hold h(g_hdr->lock);
    if (c >= 0) {
      uint64_t size = 32ull << c;
      if ((b = g_hdr->free_class[c])) {
        g_hdr->free_class[c] = b->next;
      } else if ((b = g_hdr->cold[c])) {
        g_hdr->cold[c] = b->next;
      } else {
        fresh = true;
        if (g_hdr->bump + size > kArenaSize) fatal("shared arena exhausted");
        b = reinterpret_cast<Block*>(g_base + g_hdr->bump);
        g_hdr->bump += size;
      }
      b->size = size;
    } else {
      uint64_t size = (n + sizeof(Block) + 4095) & ~4095ull;
      Block** prev = &g_hdr->free_large;
      for (b = g_hdr->free_large; b; prev = &b->next, b = b->next)
        if (b->size == size) { *prev = b->next; break; }
      if (!b) {
        fresh = true;
        g_hdr->bump = (g_hdr->bump + 4095) & ~4095ull;
        if (g_hdr->bump + size > kArenaSize) fatal("shared arena exhausted");
        b = reinterpret_cast<Block*>(g_base + g_hdr->bump);
        g_hdr->bump += size;
      }
      b->size = size;
    }
  }
  // The block is the caller's alone by now: cleared without the arena's lock, which every
  // message of every process takes.
  b->next = nullptr;
  auto* r = reinterpret_cast<uint8_t*>(b + 1);
  if constexpr (copying) {
    // IPC always carries an explicit byte count. Do not fault in unused
    // size-class capacity or write the same payload twice on reuse.
    if (n) memcpy(r, source, n);
  } else if (!fresh) {
    memset(r, 0, b->size - sizeof(Block));
  }
  return r;
}

// Preserve the two most recently freed blocks per class. Take ownership
// of one more block at a time under the lock. Never fault, discard or
// clear any payload while holding the allocator lock. No live neighbor,
// header or partial page may be included in MADV_REMOVE.
size_t trim_idle() {
  const long page=sysconf(_SC_PAGESIZE);
  if (page!=4096 && page!=16384) return 0;
  const uintptr_t mask=static_cast<uintptr_t>(page)-1;
  size_t advised=0;
  for (int c=kClasses-1; c>=11; --c) { // 1 MiB down to 64 KiB
    for (int n=0;n<4;++n) {
      Block* b;
      {
        Hold h(g_hdr->lock);
        Block* head=g_hdr->free_class[c];
        if (!head || !head->next || !(b=head->next->next)) break;
        head->next->next=b->next;
      }
      const auto begin=(reinterpret_cast<uintptr_t>(b+1)+mask)&~mask;
      const auto end=(reinterpret_cast<uintptr_t>(b)+b->size)&~mask;
      if (end>begin && !madvise(reinterpret_cast<void*>(begin),end-begin,MADV_REMOVE))
        advised+=end-begin;
      {
        Hold h(g_hdr->lock);
        b->next=g_hdr->cold[c];
        g_hdr->cold[c]=b;
      }
    }
  }
  return advised;
}

void* alloc(size_t n) { return acquire<false>(n, nullptr); }
uint8_t* copy_payload(const void* source, size_t n) { return acquire<true>(n, source); }

void zero(void* p, size_t len) {
  uintptr_t a = reinterpret_cast<uintptr_t>(p), e = a + len;
  uintptr_t pa = (a + 4095) & ~uintptr_t{4095}, pe = e & ~uintptr_t{4095};
  if (pe <= pa) { memset(p, 0, len); return; }
  memset(p, 0, pa - a);
  if (madvise(reinterpret_cast<void*>(pa), pe - pa, MADV_REMOVE) != 0)
    memset(reinterpret_cast<void*>(pa), 0, pe - pa);
  memset(reinterpret_cast<void*>(pe), 0, e - pe);
}

void free(void* p) {
  if (!p) return;
  Block* b = static_cast<Block*>(p) - 1;
  int c = class_of(b->size);
  const bool small = c >= 0 && (32ull << c) == b->size;
  // Give a large block's pages back to the memfd (before the lock: it is still the
  // caller's alone); the block stays reusable.
  if (!small) madvise(reinterpret_cast<uint8_t*>(b) + 4096, b->size > 4096 ? b->size - 4096 : 0, MADV_REMOVE);
  Hold h(g_hdr->lock);
  if (small) {
    b->next = g_hdr->free_class[c];
    g_hdr->free_class[c] = b;
  } else {
    b->next = g_hdr->free_large;
    g_hdr->free_large = b;
  }
}

}  // namespace idroid::shm
