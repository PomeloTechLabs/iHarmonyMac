// SPDX-License-Identifier: GPL-3.0-or-later

#include "shm.h"

#include <fcntl.h>
#include <linux/futex.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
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

struct DeadHost {
  std::atomic<uint32_t> seq{0};
  std::atomic<uint32_t> pid{0};
};

struct Header {
  static constexpr uint32_t kDeadRing = 256;
  Lock lock;
  uint64_t bump;  // offset of the first unused byte
  Block* free_class[kClasses];
  Block* free_large;
  Block* cold[kClasses];  // already processed, reused after the warm list
  std::atomic<uint32_t> death_seq{1};
  DeadHost dead[kDeadRing];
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
#if defined(__aarch64__)
  uint64_t t;
  asm volatile("mrs %0, cntvct_el0" : "=r"(t));
  return t;
#else
  struct timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
#endif
}
inline uint64_t tick_rate() {
#if defined(__aarch64__)
  uint64_t f;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
  return f;
#else
  return 1000000000ull;
#endif
}
inline void cpu_yield() {
#if defined(__aarch64__)
  asm volatile("yield");
#elif defined(__x86_64__) || defined(__i386__)
  asm volatile("pause");
#else
  sched_yield();
#endif
}

// Process-private, TLS-free tracking of threads currently inside a shm::Lock
// critical section so SIGTERM can defer process death until the microsecond
// critical section finishes and releases the lock cleanly.
struct LockHolder {
  std::atomic<uint32_t> tid{0};
  std::atomic<uint32_t> depth{0};
};
constexpr int kMaxLockHolders = 64;
LockHolder g_lock_holders[kMaxLockHolders];
std::atomic<uint32_t> g_active_shm_locks{0};
std::atomic<int> g_pending_term{0};

[[noreturn]] void terminate_now() {
  struct sigaction dfl{};
  dfl.sa_handler = SIG_DFL;
  sigemptyset(&dfl.sa_mask);
  sigaction(SIGTERM, &dfl, nullptr);
  sigset_t unblock;
  sigemptyset(&unblock);
  sigaddset(&unblock, SIGTERM);
  sigprocmask(SIG_UNBLOCK, &unblock, nullptr);
  syscall(SYS_tgkill, getpid(), static_cast<pid_t>(syscall(SYS_gettid)), SIGTERM);
  kill(getpid(), SIGTERM);
  _exit(128 + SIGTERM);
}

void shm_term_handler(int) {
  g_pending_term.store(SIGTERM, std::memory_order_seq_cst);
  const uint32_t me = static_cast<uint32_t>(syscall(SYS_gettid));
  for (int i = 0; i < kMaxLockHolders; ++i) {
    if (g_lock_holders[i].tid.load(std::memory_order_seq_cst) == me) {
      // This thread holds a shared lock (or is in the acquire CAS window);
      // return so it unlocks and calls terminate_now() immediately after.
      return;
    }
  }
  // Wait briefly for any sibling thread holding a shared lock to finish.
  for (int i = 0; i < 50 && g_active_shm_locks.load(std::memory_order_seq_cst) > 0; ++i) {
    struct timespec ts{0, 1000000};
    nanosleep(&ts, nullptr);
  }
  terminate_now();
}

int term_guard_enter(uint32_t tid) {
  int slot = -1;
  uint32_t new_depth = 1;
  for (int i = 0; i < kMaxLockHolders; ++i) {
    if (g_lock_holders[i].tid.load(std::memory_order_relaxed) == tid) {
      new_depth = g_lock_holders[i].depth.fetch_add(1, std::memory_order_seq_cst) + 1;
      slot = i;
      break;
    }
  }
  if (slot < 0) {
    for (int i = 0; i < kMaxLockHolders; ++i) {
      uint32_t zero = 0;
      if (g_lock_holders[i].tid.compare_exchange_strong(zero, tid, std::memory_order_seq_cst)) {
        g_lock_holders[i].depth.store(1, std::memory_order_seq_cst);
        slot = i;
        break;
      }
    }
  }
  g_active_shm_locks.fetch_add(1, std::memory_order_seq_cst);
  if (g_pending_term.load(std::memory_order_seq_cst) != 0 && new_depth == 1) {
    const uint32_t prev = g_active_shm_locks.fetch_sub(1, std::memory_order_seq_cst);
    if (slot >= 0) {
      g_lock_holders[slot].depth.store(0, std::memory_order_seq_cst);
      g_lock_holders[slot].tid.store(0, std::memory_order_seq_cst);
    }
    if (prev == 1) terminate_now();
    for (;;) pause();
  }
  return slot;
}

void term_guard_leave_slot(int slot) {
  const uint32_t prev = g_active_shm_locks.fetch_sub(1, std::memory_order_seq_cst);
  if (slot >= 0) {
    if (g_lock_holders[slot].depth.fetch_sub(1, std::memory_order_seq_cst) == 1) {
      g_lock_holders[slot].tid.store(0, std::memory_order_seq_cst);
    }
  }
  if (prev == 1 && g_pending_term.load(std::memory_order_seq_cst) != 0) {
    terminate_now();
  }
}

void term_guard_leave_tid(uint32_t tid) {
  int slot = -1;
  for (int i = 0; i < kMaxLockHolders; ++i) {
    if (g_lock_holders[i].tid.load(std::memory_order_relaxed) == tid) {
      slot = i;
      break;
    }
  }
  term_guard_leave_slot(slot);
}

uint32_t current_death_seq() {
  if (!g_hdr) return 0;
  uint32_t s = g_hdr->death_seq.load(std::memory_order_acquire);
  return s ? s : 1;
}

bool is_host_marked_dead(uint32_t pid, uint32_t lock_seq) {
  if (!g_hdr || pid <= 1 || lock_seq == 0) return false;
  for (uint32_t i = 0; i < Header::kDeadRing; ++i) {
    const auto& slot = g_hdr->dead[i];
    const uint32_t s1 = slot.seq.load(std::memory_order_acquire);
    if (!s1 || static_cast<int32_t>(s1 - lock_seq) <= 0) continue;
    const uint32_t spid = slot.pid.load(std::memory_order_acquire);
    const uint32_t s2 = slot.seq.load(std::memory_order_acquire);
    if (s1 == s2 && spid == pid) return true;
  }
  return false;
}

int proc_stat_state(const char* path) {
  // Returns: 1 = alive, 0 = confirmed zombie/dead, -1 = unreadable/missing.
  char buf[256];
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  ssize_t n = read(fd, buf, sizeof buf - 1);
  close(fd);
  if (n <= 0) return -1;
  buf[n] = 0;
  const char* paren = strrchr(buf, ')');
  if (paren && paren[1] == ' ' && (paren[2] == 'Z' || paren[2] == 'X')) return 0;
  return 1;
}

// Does lock owner (thread `tid` in host process `pid`) still run?
// Production HarmonyOS NEXT can hide /proc/<other_pid>/stat and reject
// cross-process kill(0) with EPERM, while unreaped zombies return 0 from
// kill(0). Check in order:
//   1. Same host process: tgkill + /proc/self/task/<tid>/stat.
//   2. Shared dead-host ring recorded by parent waitid/waitpid.
//   3. pidfd_open(pid) + poll(POLLIN): detects both reaped (ESRCH) and
//      unreaped zombie (POLLIN) processes without needing /proc.
//   4. Non-consuming waitid(P_PID, ..., WNOWAIT) for our own zombie children.
//   5. /proc/<tid>/stat and kill(0) == -1/ESRCH fallback.
// Never steal a live thread's lock when liveness cannot be disproved.
bool owner_alive(uint32_t tid, uint32_t pid, uint32_t death_seq) {
  const uint32_t self_pid = static_cast<uint32_t>(getpid());

  if (pid == self_pid) {
    if (syscall(SYS_tgkill, static_cast<pid_t>(self_pid), static_cast<pid_t>(tid), 0) < 0 &&
        errno == ESRCH) {
      return false;
    }
    char path[64];
    snprintf(path, sizeof path, "/proc/self/task/%u/stat", tid);
    if (proc_stat_state(path) == 0) return false;
    return true;
  }

  if (pid > 1 && is_host_marked_dead(pid, death_seq)) return false;

  const uint32_t check_pid = pid > 1 ? pid : tid;
  if (check_pid > 1) {
    int pfd = static_cast<int>(syscall(SYS_pidfd_open, static_cast<pid_t>(check_pid), 0));
    if (pfd >= 0) {
      struct pollfd pf{pfd, POLLIN, 0};
      int pr;
      do { pr = poll(&pf, 1, 0); } while (pr < 0 && errno == EINTR);
      close(pfd);
      if (pr > 0 && (pf.revents & (POLLIN | POLLHUP))) return false;
      // Host process is alive. If procfs is visible for this process and the
      // specific worker thread is gone or zombie, treat the owner as dead.
      if (pid > 1 && tid != pid) {
        char ppath[48], tpath[64];
        snprintf(ppath, sizeof ppath, "/proc/%u/stat", pid);
        if (proc_stat_state(ppath) == 1) {
          snprintf(tpath, sizeof tpath, "/proc/%u/task/%u/stat", pid, tid);
          const int tst = proc_stat_state(tpath);
          if (tst == 0 || (tst < 0 && errno == ENOENT)) return false;
        }
      }
      return true;
    }
    if (errno == ESRCH) return false;
    siginfo_t si{};
    if (waitid(P_PID, static_cast<id_t>(check_pid), &si, WEXITED | WNOHANG | WNOWAIT) == 0 &&
        si.si_pid == static_cast<pid_t>(check_pid)) {
      if (pid > 1) note_host_dead(static_cast<pid_t>(pid));
      return false;
    }
  }

  char path[48];
  snprintf(path, sizeof path, "/proc/%u/stat", tid);
  if (int st = proc_stat_state(path); st >= 0) return st == 1;
  if (pid > 1 && pid != tid) {
    snprintf(path, sizeof path, "/proc/%u/stat", pid);
    if (int st = proc_stat_state(path); st >= 0) return st == 1;
  }
  if (check_pid > 1 && kill(static_cast<pid_t>(check_pid), 0) < 0 && errno == ESRCH) return false;
  if (check_pid != tid && kill(static_cast<pid_t>(tid), 0) < 0 && errno == ESRCH) return false;
  return true;
}

}  // namespace

void install_term_guard() {
  struct sigaction sa{};
  sa.sa_handler = shm_term_handler;
  sa.sa_flags = SA_RESTART | SA_ONSTACK;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGTERM, &sa, nullptr);
}

void reset_after_fork() {
  for (int i = 0; i < kMaxLockHolders; ++i) {
    g_lock_holders[i].depth.store(0, std::memory_order_relaxed);
    g_lock_holders[i].tid.store(0, std::memory_order_relaxed);
  }
  g_active_shm_locks.store(0, std::memory_order_relaxed);
  g_pending_term.store(0, std::memory_order_relaxed);
  note_host_alive(getpid());
}

void note_host_dead(pid_t pid) {
  if (!g_hdr || pid <= 1) return;
  uint32_t seq = g_hdr->death_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
  if (seq == 0) seq = g_hdr->death_seq.fetch_add(1, std::memory_order_acq_rel) + 1;
  auto& slot = g_hdr->dead[(seq - 2) % Header::kDeadRing];
  slot.seq.store(0, std::memory_order_release);
  slot.pid.store(static_cast<uint32_t>(pid), std::memory_order_relaxed);
  slot.seq.store(seq, std::memory_order_release);
}

void note_host_alive(pid_t pid) {
  if (!g_hdr || pid <= 1) return;
  const uint32_t target = static_cast<uint32_t>(pid);
  for (uint32_t i = 0; i < Header::kDeadRing; ++i) {
    auto& slot = g_hdr->dead[i];
    if (slot.pid.load(std::memory_order_relaxed) == target) {
      slot.seq.store(0, std::memory_order_release);
      slot.pid.store(0, std::memory_order_relaxed);
    }
  }
  g_hdr->death_seq.fetch_add(1, std::memory_order_acq_rel);
}

void Lock::lock(const std::atomic<uint32_t>* site) {
  const uint32_t tid = static_cast<uint32_t>(gettid());
  const uint32_t self_pid = static_cast<uint32_t>(getpid());
  bool waited = false, looked = false;
  uint32_t last_owner = 0, consecutive_timeouts = 0;
  while (true) {
    uint32_t v = s_.load(std::memory_order_relaxed);
    if ((v & kTid) == 0) {
      // Free: take it. After a wait keep the waiters bit, others may still sleep on it.
      const uint32_t my_dseq = current_death_seq();
      const uint32_t nv = tid | (waited || (v & kWaiters) ? kWaiters : 0);
      const int slot = term_guard_enter(tid);
      if (s_.compare_exchange_weak(v, nv, std::memory_order_acquire)) {
        owner_death_seq_.store(my_dseq, std::memory_order_relaxed);
        owner_pid_.store(self_pid, std::memory_order_release);
        return;
      }
      term_guard_leave_slot(slot);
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
        cpu_yield();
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
      // Snapshot (owner, owner_pid, owner_death_seq) consistently.
      const uint32_t cur1 = s_.load(std::memory_order_acquire);
      if ((cur1 & kTid) != owner) continue;
      const uint32_t opid = owner_pid_.load(std::memory_order_acquire);
      const uint32_t oseq = owner_death_seq_.load(std::memory_order_relaxed);
      const uint32_t cur2 = s_.load(std::memory_order_acquire);
      if ((cur2 & kTid) != owner) continue;
      if (++consecutive_timeouts == 50 && (log_on(Log::kFrames) || log_on(Log::kLoad))) {
        const auto caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
        const auto anchor = reinterpret_cast<uintptr_t>(&wake_all);
        logf("ikernel: shared lock wait tid=%u owner=%u owner_pid=%u lock=%p owner_site=%u caller_delta=%lld",
             tid, owner, opid, static_cast<void*>(this), site ? site->load(std::memory_order_relaxed) : 0,
             static_cast<long long>(caller - anchor));
      }
      if (owner_alive(owner, opid, oseq)) continue;
      // The owner died holding it (SIGKILL from launchd, a crash inside the kernel):
      // whoever replaces the dead owner's word has the lock.
      const uint32_t my_dseq = current_death_seq();
      const int slot = term_guard_enter(tid);
      uint32_t expected = cur2;
      if (s_.compare_exchange_strong(expected, tid | kWaiters, std::memory_order_acquire)) {
        owner_death_seq_.store(my_dseq, std::memory_order_relaxed);
        owner_pid_.store(self_pid, std::memory_order_release);
        logf("ikernel: recovered a lock whose owner (thread %u, pid %u) died", owner, opid);
        return;
      }
      term_guard_leave_slot(slot);
    }
  }
}

void Lock::unlock() {
  const uint32_t tid = static_cast<uint32_t>(gettid());
  owner_pid_.store(0, std::memory_order_relaxed);
  owner_death_seq_.store(0, std::memory_order_relaxed);
  uint32_t v = s_.exchange(0, std::memory_order_release);
  if (v & kWaiters) syscall(SYS_futex, &s_, FUTEX_WAKE, 1, nullptr, nullptr, 0);
  term_guard_leave_tid(tid);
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

bool wait(std::atomic<uint32_t>* w, uint32_t expect, int64_t timeout_ns, bool* interrupted) {
  struct timespec ts, *tp = nullptr;
  if (timeout_ns >= 0) {
    ts = {static_cast<time_t>(timeout_ns / 1000000000), static_cast<long>(timeout_ns % 1000000000)};
    tp = &ts;
  }
  long r = syscall(SYS_futex, w, FUTEX_WAIT, expect, tp, nullptr, 0);
  if (interrupted) *interrupted = r < 0 && errno == EINTR;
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
