// SPDX-License-Identifier: GPL-3.0-or-later

#include "signals.h"
#include "mac_qos.h"
#include "threads.h"
#include "mac_thread_exit.h"
#include "mac_cancel.h"
#include "mac_exception.h"
#include "mac_signal.h"
#include "mac_async_signal.h"

#include <cstdint>
#include <cstdio>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <fcntl.h>
#include <time.h>
#include <cstdlib>
#include <signal.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cerrno>
#include <cstring>
#include <initializer_list>
#include <linux/futex.h>
#include "host_memory.h"

#include "isa_compat.h"
#include "ipc.h"
#include "kevent.h"
#include "loader.h"
#include "log.h"
#include "memobj.h"
#include "proc.h"
#include "shm.h"
#include "trap.h"
#include "vm.h"

extern "C" void idroid_signal_entry(int, siginfo_t*, void*);

namespace idroid {

#if defined(__OHOS__)
// Optional direct-mapped accelerator for the OHOS SVC entry. Threads which
// collide continue through the normal breakpoint path. Only the owning
// thread can remove its mapping, and no other thread dereferences its th.
struct TlsSlot {
  std::atomic<uintptr_t> key;
  ThreadHost* th;
};
static_assert(sizeof(TlsSlot) == 16 && offsetof(TlsSlot, th) == 8);
extern "C" {
__attribute__((visibility("hidden"))) TlsSlot idroid_svc_tls[2048]{};
}
static TlsSlot& svc_slot(uint64_t tp) {
  return idroid_svc_tls[((tp >> 12) ^ (tp >> 23)) & 2047];
}
static void register_svc_thread(ThreadHost* th) {
  if (!loader::g_tls_svc || !th->host_tpidr) return;
  auto& s = svc_slot(th->host_tpidr);
  uintptr_t free = 0;
  if (s.key.compare_exchange_strong(free, 1, std::memory_order_acquire)) {
    s.th = th;
    s.key.store(th->host_tpidr, std::memory_order_release);
  }
}
#endif

namespace {
// Host-TLS mirror of this thread's ThreadHost so idroid_enter_guest_regs can load
// ThreadHost* into TPIDR_EL0 even when called from a regular host pthread stack.
thread_local ThreadHost* g_tls_th = nullptr;
}  // namespace

int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg) {
  sigset_t set, old;
  sigemptyset(&set);
  sigaddset(&set, kDumpSignal);
  sigaddset(&set, kSuspendSignal);
  pthread_sigmask(SIG_BLOCK, &set, &old);
  int r = pthread_create(t, attr, main, arg);
  pthread_sigmask(SIG_SETMASK, &old, nullptr);
  return r;
}

// kDumpSignal reaches guest threads only: the signal entry finds a thread's block from its
// alternate stack, which the kernel's own threads (timers, the panel's link) do not have.
// The process starts with it blocked, and a thread takes it while it can run guest code.
static void dump_signal_mask(int how) {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, kDumpSignal);
  sigaddset(&set, kSuspendSignal);
  pthread_sigmask(how, &set, nullptr);
}
extern char g_exe_path[1024];

namespace {

// The blocks (a thread's ThreadHost and the stack its traps run on) of threads that have
// ended. A thread cannot unmap the stack it is ending on, so its block waits here until
// the thread is gone and the next new thread takes it over.
struct Retired {
  uint64_t base;
  int32_t tid;
};
constexpr int kMaxRetired = 256;
Retired g_retired[kMaxRetired];
int g_nretired = 0;
std::atomic<int> g_retired_lock{0};

struct RetiredHold {
  RetiredHold() { while (g_retired_lock.exchange(1, std::memory_order_acquire)) sched_yield(); }
  ~RetiredHold() { g_retired_lock.store(0, std::memory_order_release); }
};

bool thread_gone(int32_t tid) { return syscall(SYS_tgkill, getpid(), tid, 0) != 0 && errno == ESRCH; }

// A retired block whose thread is gone (0: none).
uint64_t take_retired() {
  RetiredHold h;
  for (int i = 0; i < g_nretired; ++i)
    if (thread_gone(g_retired[i].tid)) {
      uint64_t base = g_retired[i].base;
      g_retired[i] = g_retired[--g_nretired];
      return base;
    }
  return 0;
}

// The threads that can run guest code, for thread_suspend_port to find by their ports.
constexpr int kMaxLive = 1024;
std::atomic<ThreadHost*> g_live[kMaxLive];

void live_add(ThreadHost* th) {
  for (auto& slot : g_live) {
    ThreadHost* none = nullptr;
    if (slot.compare_exchange_strong(none, th)) return;
  }
  logf("ikernel: more than %d threads: thread_suspend will not find thread %d", kMaxLive, th->host_tid);
}

void live_remove(ThreadHost* th) {
  for (auto& slot : g_live) {
    ThreadHost* was = th;
    if (slot.compare_exchange_strong(was, nullptr)) return;
  }
}

// Hold RetiredHold for the duration of any access through this pointer.
ThreadHost* live_find(uint64_t key) {
  if (!key) return nullptr;
  for (auto& slot : g_live) {
    ThreadHost* th = slot.load(std::memory_order_acquire);
    if (th && __atomic_load_n(&th->thread_key, __ATOMIC_ACQUIRE) == key) return th;
  }
  return nullptr;
}

long futex(int32_t* word, int op, int32_t val, const struct timespec* ts = nullptr) {
  return syscall(SYS_futex, word, op, val, ts, nullptr, 0);
}

int32_t load(const int32_t* w) { return __atomic_load_n(w, __ATOMIC_SEQ_CST); }

// Stands still with the guest registers `uc` while the thread is suspended.
void park(ThreadHost* th, ucontext_t* uc) {
  int saved = errno;
  for (;;) {
    th->stopped_uc = uc;
    __atomic_store_n(&th->stopped, 1, __ATOMIC_SEQ_CST);
    futex(&th->stopped, FUTEX_WAKE_PRIVATE, INT32_MAX);
    for (int32_t c; (c = load(&th->suspend_count)) > 0;) futex(&th->suspend_count, FUTEX_WAIT_PRIVATE, c);
    __atomic_store_n(&th->stopped, 0, __ATOMIC_SEQ_CST);
    // A suspend between the count reaching 0 and `stopped` clearing saw the thread stopped:
    // it stays so.
    if (load(&th->suspend_count) == 0) break;
  }
  errno = saved;
}

// Guest exec replaces the mappings without a host exec. A worker blocked
// in read() must never re-enter userspace on its old, now unmapped stack.
std::atomic<uint32_t> image_epoch{1};
inline void check_exec_epoch(ThreadHost* th) {
  if (th->exec_epoch == image_epoch.load(std::memory_order_acquire)) return;
  ILOG(kLoad, "macOS PTY retired thread on exec tid %d", th->host_tid);
  if (gettid() == getpid()) { while (true) pause(); }
  finish_host_thread();
}

// The system call a thread is in: entered, and left (where it stops if suspended meanwhile).
// call_state is 1 in a call, 2 once a suspender has taken the call's registers as the
// thread's (the thread is then stopped without a signal, which would interrupt the call).
inline void call_enter(ThreadHost* th, ucontext_t* uc) {
  check_exec_epoch(th);
  th->in_call = uc;
  __atomic_store_n(&th->call_state, 1, __ATOMIC_SEQ_CST);
}

inline void call_leave(ThreadHost* th, ucontext_t* uc,bool syscall_return=true) {
  check_exec_epoch(th);
  if (syscall_return) mac_qos::sync_host(*th);
  // Defer asynchronous guest callbacks until all trap locks have been
  // released. A guest default termination must never raise a host signal.
  if (syscall_return && (th->suspended_signal || mac_signal::armed.load(std::memory_order_relaxed) ||
                         (mac_signal::pending(*th)&~th->signals.mask))) {
    const auto n=mac_signal::dispatch(*th,uc->uc_mcontext,uc==&th->fast_uc ? th->fast_q : nullptr);
    if (n) {
      if (n == 6) {
        logf("ikernel: guest abort (%s pid %d): pc %#llx lr %#llx",
             g_exe_path, proc::self_pid(),
             static_cast<unsigned long long>(uc->uc_mcontext.pc),
             static_cast<unsigned long long>(uc->uc_mcontext.regs[30]));
        log_guest_frames(uc->uc_mcontext.regs[29]);
        log_crash_messages();
      }
      proc::on_exit(int(n));
      _exit(128+int(n));
    }
  }
  int32_t was = __atomic_exchange_n(&th->call_state, 0, __ATOMIC_SEQ_CST);
  if (was == 2 || load(&th->suspend_count) > 0) park(th, uc);
  th->in_call = nullptr;
}

}  // namespace

void stop_if_suspended(ThreadHost* th, ucontext_t* uc) {
  if (load(&th->suspend_count) > 0) park(th, uc);
}

bool thread_mark_cancel(uint32_t port) {
  uint64_t key = 0;
  if (ipc::kobject_of(port, &key, true) != mig::Kobj::kThread) return false;
  RetiredHold hold;
  auto* th = live_find(key);
  if (!th || __atomic_load_n(&th->exec_epoch, __ATOMIC_ACQUIRE) != image_epoch.load()) return false;
  mac_cancel::mark(*th);
  return true;
}

bool thread_port_live(uint32_t port) {
  uint64_t key = 0;
  if (ipc::kobject_of(port, &key, true) != mig::Kobj::kThread) return false;
  // A retiring thread leaves the live table before publishing its block
  // under this lock. Keep the block mapped until the lookup is finished.
  RetiredHold hold;
  return live_find(key) != nullptr;
}

int thread_post_signal(uint32_t port,unsigned number) {
  if (!mac_signal::valid(number)) return darwin::EINVAL_;
  uint64_t key=0;
  if (ipc::kobject_of(port,&key,true)!=mig::Kobj::kThread) return darwin::ESRCH_;
  Hold actions(mac_signal::gate);
  RetiredHold hold;
  auto* th=live_find(key);
  if (!th || __atomic_load_n(&th->exec_epoch,__ATOMIC_ACQUIRE)!=image_epoch.load())
    return darwin::ESRCH_;
  return mac_signal::post_locked(number,th,nullptr);
}

// Called under mac_signal::gate, with the same lock order as a post.
void discard_directed_signals(uint32_t bits) {
  RetiredHold hold;
  for (auto& slot:g_live) {
    auto* th=slot.load(std::memory_order_acquire);
    if (th && (__atomic_load_n(&th->pending_signals,__ATOMIC_RELAXED)&bits))
      __atomic_fetch_and(&th->pending_signals,~bits,__ATOMIC_RELEASE);
  }
}

uint32_t live_thread_keys(uint64_t* keys, uint32_t capacity) {
  RetiredHold hold;
  const auto epoch = image_epoch.load(std::memory_order_acquire);
  uint32_t count = 0;
  for (auto& slot : g_live) {
    if (count == capacity) break;
    ThreadHost* th = slot.load(std::memory_order_acquire);
    if (!th) continue;
    const auto key = __atomic_load_n(&th->thread_key, __ATOMIC_ACQUIRE);
    if (key && __atomic_load_n(&th->exec_epoch, __ATOMIC_ACQUIRE) == epoch)
      keys[count++] = key;
  }
  return count;
}

int thread_suspend_port(uint64_t key) {
  for (int tries = 0; tries < 500; ++tries) {
    int32_t* stopped;
    {
      RetiredHold hold;
      ThreadHost* th = live_find(key);
      if (!th) return 4;
      if (!tries) {
        if (__atomic_fetch_add(&th->suspend_count, 1, __ATOMIC_SEQ_CST) > 0) return 0;
        // call_leave parks a self-hold after the reply has been posted.
        if (th == g_tls_th) return 0;
      }
      if (load(&th->stopped)) return 0;
      int32_t in = 1;
      if (__atomic_compare_exchange_n(&th->call_state, &in, 2, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST) ||
          in == 2)
        return 0;
      if (syscall(SYS_tgkill, getpid(), th->host_tid, kSuspendSignal) != 0 && errno == ESRCH) return 0;
      stopped = &th->stopped;
    }
    // The host futex syscall may fail if the stack retired. Re-resolve the
    // key before dereferencing any fields. Never block stack reuse here.
    struct timespec ts = {0, 2 * 1000 * 1000};
    futex(stopped, FUTEX_WAIT_PRIVATE, 0, &ts);
  }
  RetiredHold hold;
  ThreadHost* th = live_find(key);
  if (!th) return 4;
  logf("ikernel: thread_suspend: thread %d did not stop in a second", th->host_tid);
  __atomic_fetch_sub(&th->suspend_count, 1, __ATOMIC_SEQ_CST);
  futex(&th->suspend_count, FUTEX_WAKE_PRIVATE, INT32_MAX);
  return 5;  // KERN_FAILURE
}

int thread_resume_port(uint64_t key) {
  RetiredHold hold;
  ThreadHost* th = live_find(key);
  if (!th) return 4;
  for (int32_t c = load(&th->suspend_count);;) {
    if (c <= 0) return 5;  // KERN_FAILURE: not suspended
    if (__atomic_compare_exchange_n(&th->suspend_count, &c, c - 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
      if (c == 1) futex(&th->suspend_count, FUTEX_WAKE_PRIVATE, INT32_MAX);
      return 0;
    }
  }
}

int thread_policy_port(uint64_t key,const qos_nice::PolicyAction* change,int rel,uint32_t& state) {
  RetiredHold hold;
  auto* th=live_find(key);
  if (!th || __atomic_load_n(&th->exec_epoch,__ATOMIC_ACQUIRE)!=image_epoch.load() ||
      __atomic_load_n(&th->exec_retired,__ATOMIC_ACQUIRE)) return 4;
  if (change) mac_qos::apply(*th,*change,rel);
  state=mac_qos::read(*th);
  return 0;
}

int thread_info_port(uint64_t key, uint32_t flavor, uint32_t* out, uint32_t* count) {
  int tid;
  {
    RetiredHold hold;
    ThreadHost* th = live_find(key);
    if (!th || th->host_tid <= 0) return 4;
    tid = th->host_tid;
    if (flavor == 4 && *count >= 6) {  // THREAD_IDENTIFIER_INFO
      // thread_selfid() uses the same host tid. Only expose the guest TSD.
      const uint64_t fields[3] = {static_cast<uint64_t>(tid), th->tsd, 0};
      memcpy(out, fields, sizeof fields);
      *count = 6;
      return 0;
    }
    if (flavor == 10) {  // THREAD_SCHED_TIMESHARE_INFO, policy_timeshare_info
      // Report the requested Mach priority independently of host nice.
      if (*count < 5) return 4;
      const uint32_t max_user = 63, base = mac_qos::priority(mac_qos::read(*th));
      const uint32_t fields[5] = {max_user, base, base, 0, 0};
      memcpy(out, fields, sizeof fields);
      *count = 5;
      return 0;
    }
    if (flavor != 3 || *count < 10) return 4;  // THREAD_BASIC_INFO
  }
  char name[64], line[1024];
  snprintf(name, sizeof name, "/proc/self/task/%d/stat", tid);
  int fd = open(name, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 5;
  ssize_t n = read(fd, line, sizeof line - 1);
  close(fd);
  if (n <= 0) return 5;
  line[n] = 0;
  const char* end = strrchr(line, ')');
  char state;
  unsigned long long user, system;
  if (!end || sscanf(end + 1, " %c %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %llu %llu",
                     &state, &user, &system) != 3) return 5;
  const long hz = sysconf(_SC_CLK_TCK);
  RetiredHold hold;
  ThreadHost* th = live_find(key);
  if (hz <= 0 || !th || th->host_tid != tid) return 5;
  uint32_t suspended = std::max(0, load(&th->suspend_count));
  out[0] = user / hz;
  out[1] = user % hz * 1000000 / hz;
  out[2] = system / hz;
  out[3] = system % hz * 1000000 / hz;
  out[4] = 0;  // no decayed CPU usage sample
  out[5] = 1;  // POLICY_TIMESHARE
  out[6] = suspended || state == 'T' || state == 't' ? 2 : state == 'R' ? 1 :
           state == 'D' ? 4 : state == 'Z' || state == 'X' ? 5 : 3;
  out[7] = 0;
  out[8] = suspended;
  out[9] = 0;
  *count = 10;
  return 0;
}

int thread_get_state_port(uint64_t key, uint32_t flavor, uint32_t* out, uint32_t* count) {
  RetiredHold hold;
  ThreadHost* th = live_find(key);
  if (!th) return 4;
  constexpr uint32_t kWords = 68;  // ARM_THREAD_STATE64_COUNT
  uint32_t head = flavor == 1 ? 2 : 0;
  if ((flavor != 6 && flavor != 1) || *count < head + kWords) {
    logf("ikernel: thread_get_state: flavor %u count %u", flavor, *count);
    return 4;
  }
  ucontext_t* uc = nullptr;
  if (th == g_tls_th) {
    uc = th->in_call;
  } else {
    if (load(&th->suspend_count) <= 0) {
      logf("ikernel: thread_get_state of thread %d, which is not suspended", th->host_tid);
      return 5;
    }
    uc = load(&th->stopped) ? th->stopped_uc : __atomic_load_n(&th->in_call, __ATOMIC_ACQUIRE);
  }
  if (!uc) return 5;
  auto& m = uc->uc_mcontext;
  // arm_thread_state64: x0..x28, fp, lr, sp, pc, cpsr, flags (NO_PTRAUTH: plain pointers)
  uint64_t st[34];
  for (int i = 0; i < 29; ++i) st[i] = m.regs[i];
  st[29] = m.regs[29];
  st[30] = m.regs[30];
  st[31] = m.sp;
  st[32] = m.pc;
  uint32_t tail[2] = {static_cast<uint32_t>(m.pstate), 1};
  memcpy(&st[33], tail, 8);
  if (head) {
    out[0] = 6;  // ARM_THREAD_STATE64
    out[1] = kWords;
  }
  memcpy(out + head, st, sizeof st);
  *count = head + kWords;
  return 0;
}

void thread_retire() {
  // A worker can be withdrawn on its original pthread stack, before
  // the first guest instruction has switched to the alternate stack.
  ThreadHost* th = g_tls_th ? g_tls_th : current_thread();
  if (!th) return;
  dump_signal_mask(SIG_BLOCK);
  threads::discard_exec_worker();
  live_remove(th);
#if defined(__OHOS__)
  if (loader::g_tls_svc && th->host_tpidr) {
    auto& s = svc_slot(th->host_tpidr);
    uintptr_t key = th->host_tpidr;
    s.key.compare_exchange_strong(key, 0, std::memory_order_release);
  }
#endif
  RetiredHold h;
  if (g_nretired == kMaxRetired) {
    // Full: give back the ones whose threads are gone.
    for (int i = 0; i < g_nretired;) {
      if (thread_gone(g_retired[i].tid)) {
        munmap(reinterpret_cast<void*>(g_retired[i].base), ThreadHost::kStackSize);
        g_retired[i] = g_retired[--g_nretired];
      } else {
        ++i;
      }
    }
  }
  if (g_nretired < kMaxRetired) g_retired[g_nretired++] = {reinterpret_cast<uint64_t>(th), static_cast<int32_t>(gettid())};
}

[[noreturn]] void finish_host_thread() {
#if defined(__OHOS__)
  auto* target = g_tls_th ? g_tls_th->host_return : nullptr;
  if (target) g_tls_th->host_return = nullptr;
#endif
  // Retire while SP still identifies the ThreadHost. No kernel locks or
  // RAII guards may remain live across the return to host_thread_main.
  thread_retire();
#if defined(__OHOS__)
  if (target) target->resume();
#endif
  pthread_exit(nullptr);
}

void retire_previous_image_threads() {
  if (!g_tls_th) return;
  RetiredHold hold;
  const auto epoch = image_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
  __atomic_store_n(&g_tls_th->exec_epoch, epoch, __ATOMIC_RELEASE);
  // Thread stacks cannot be recycled under this lock. Make blocked Mach
  // calls reach call_leave even when their ports survive the exec.
  for (auto& slot : g_live) {
    auto* th = slot.load(std::memory_order_acquire);
    if (th && __atomic_load_n(&th->exec_epoch, __ATOMIC_ACQUIRE) != epoch)
      ipc::retire_mach_wait(*th);
  }
}

void discard_inherited_thread_stacks() {
  // A real fork leaves one thread. An in-place guest exec can still have
  // siblings inside traps, so this must stay separate from threads_retired_reset.
  constexpr uintptr_t size = ThreadHost::kStackSize;
  constexpr uintptr_t offset = ThreadHost::kAltStackOffset;
  const auto self = reinterpret_cast<uintptr_t>(g_tls_th);
  const auto frame = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
  const auto tls = reinterpret_cast<uintptr_t>(__builtin_thread_pointer());
  if (!self || (self & (size - 1)) || frame - self >= size || frame - self < offset) return;
  const int saved = errno;
  stack_t ss{};
  if (!sigaltstack(nullptr, &ss) && !(ss.ss_flags & SS_DISABLE) &&
      reinterpret_cast<uintptr_t>(ss.ss_sp) == self + offset && ss.ss_size == size - offset &&
      g_tls_th->magic == ThreadHost::kMagic && g_tls_th->host_tpidr == tls) {
    // live_add publishes only initialized private mappings. live_remove precedes
    // retirement, reuse and munmap. Linux serializes mapping changes with
    // dup_mmap, so even a racing reuse can only be another private stack here.
    // Never walk the non-atomic retired cache or wait for a parent's lock.
    for (auto& slot : g_live) {
      ThreadHost* th = slot.load(std::memory_order_acquire);
      const auto base = reinterpret_cast<uintptr_t>(th);
      if (!th || th == g_tls_th || (base & (size - 1)) || base > UINTPTR_MAX - size ||
          tls - base < size || reinterpret_cast<uintptr_t>(&g_tls_th) - base < size ||
          vm::in_guest(base) || vm::in_guest(base + size - 1)) continue;
      uint64_t magic;
      if (copy_local(&magic, th, sizeof magic) != sizeof magic || magic != ThreadHost::kMagic) continue;
      slot.store(nullptr, std::memory_order_release);
      // Discard only our copy. Preserve the address reservation and the parent.
      madvise(th, size, MADV_DONTNEED);
    }
  }
  errno = saved;
}

void threads_retired_reset() {
  // After fork: the list's lock may have been held by a thread that is not here. The
  // blocks listed are threads' of the parent, gone here: the next new threads take them.
  g_retired_lock.store(0);
  // The threads of the parent but this one are not here.
  for (auto& slot : g_live)
    if (slot.load() != g_tls_th) slot.store(nullptr);
#if defined(__OHOS__)
  if (loader::g_tls_svc) {
    for (auto& slot : idroid_svc_tls) slot.key.store(0, std::memory_order_relaxed);
    if (g_tls_th) {
      g_tls_th->host_tpidr = reinterpret_cast<uintptr_t>(__builtin_thread_pointer());
      register_svc_thread(g_tls_th);
    }
  }
#endif
}

ThreadHost* thread_prepare(bool disable_address_pac, stack_t* previous) {
  // 256 KiB, aligned to its size so the handler finds the block from sp.
  constexpr uint64_t kSize = ThreadHost::kStackSize;
  uint64_t base = take_retired();
  if (!base) {
    auto* raw = static_cast<uint8_t*>(mmap(nullptr, 2 * kSize, PROT_READ | PROT_WRITE,
                                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (raw == MAP_FAILED) fatal("alt stack");
    base = (reinterpret_cast<uint64_t>(raw) + kSize - 1) & ~(kSize - 1);
    if (base > reinterpret_cast<uint64_t>(raw)) munmap(raw, base - reinterpret_cast<uint64_t>(raw));
    uint64_t end = reinterpret_cast<uint64_t>(raw) + 2 * kSize;
    if (end > base + kSize) munmap(reinterpret_cast<void*>(base + kSize), end - base - kSize);
  }
  auto* th = reinterpret_cast<ThreadHost*>(base);
  memset(th, 0, offsetof(ThreadHost, fast_q));
  th->fast_uc.uc_mcontext.fault_address = 0;
  th->exec_epoch = image_epoch.load(std::memory_order_acquire);
  th->thread_key = 0;
  th->magic = ThreadHost::kMagic;
  uint64_t x18;
  asm volatile("mov %0, x18" : "=r"(x18));
  th->host_x18 = x18;
  uint64_t tpidr;
  asm volatile("mrs %0, tpidr_el0" : "=r"(tpidr));
  th->host_tpidr = tpidr;
  th->host_tid = static_cast<int32_t>(gettid());
  th->suspend_count = 0;
  th->stopped = 0;
  th->stopped_uc = nullptr;
  th->call_state = 0;
  th->mach_wait_word = nullptr;
  th->exec_retired = 0;
  th->cancel_flags = 0;
  th->qos_policy=0;
  th->qos_applied=UINT32_MAX;
  th->pending_signals=th->suspended_signal=th->suspended_mask=0;
  th->signals = {};
  g_tls_th = th;
  live_add(th);
#if defined(__OHOS__)
  th->host_return = nullptr;
  register_svc_thread(th);
#endif
  stack_t ss{};
  ss.ss_sp = reinterpret_cast<void*>(base + ThreadHost::kAltStackOffset);
  ss.ss_size = kSize - ThreadHost::kAltStackOffset;
  if (sigaltstack(&ss, previous) != 0) fatal("sigaltstack");
  dump_signal_mask(SIG_UNBLOCK);
  // Apple's code signs pointers; with the address keys off every PAC* leaves the
  // pointer as it is and every AUT* passes, as the preprocessed cache expects.
  // A processor without PAuth has no keys (its PAC instructions trap: isa_compat.cpp); one
  // with them cannot run the cache with its keys on, which needs Linux 5.13 to turn off.
  if (disable_address_pac && !isa_compat::uses_native_pauth() && !isa_compat::uses_rewritten_pauth() &&
      prctl(60 /* PR_PAC_SET_ENABLED_KEYS */, 0xf, 0, 0, 0) != 0 &&
      (getauxval(AT_HWCAP) & HWCAP_PACA))
    fatal("the processor has pointer authentication, and its keys cannot be turned off "
          "(PR_PAC_SET_ENABLED_KEYS needs Linux 5.13 or later)");
  return th;
}

ThreadHost* current_thread() {
  uint64_t sp = reinterpret_cast<uint64_t>(__builtin_frame_address(0));
  auto* th = reinterpret_cast<ThreadHost*>(sp & ~(ThreadHost::kStackSize - 1));
  return th->magic == ThreadHost::kMagic ? th : nullptr;
}

void log_guest_frames(uint64_t fp) {
  // Frame-pointer walk through guest frames.
  for (int i = 0; i < 32 && (fp & 7) == 0 && vm::range_in_guest(fp,16); ++i) {
    // A damaged stack can point at a hole or straddle an unmapped page.
    // Do not turn the original exception into a second fault in the reporter.
    uint64_t pair[2];
    if (copy_local(pair,reinterpret_cast<const void*>(fp),sizeof pair)!=sizeof pair) break;
    const auto next=pair[0], ret=pair[1];
    logf("  frame %2d %#llx", i, (unsigned long long)(ret & 0x0000007FFFFFFFFFull));
    if (next <= fp) break;
    fp = next;
  }
}

namespace {

// Reads guest memory that may not be mapped: false where any of it is not.
bool read_guest(uint64_t addr, void* out, size_t n) {
  return copy_local(out, reinterpret_cast<const void*>(addr), n) == static_cast<ssize_t>(n);
}

// A C string of the guest's, for the log: up to cap - 1 bytes, as far as it can be read.
void read_guest_string(uint64_t addr, char* out, size_t cap) {
  size_t n = 0;
  while (n + 1 < cap) {
    // To the end of the page, so that a string that ends before unmapped memory is read.
    size_t want = std::min<size_t>(cap - 1 - n, vm::kPage - (addr + n) % vm::kPage);
    if (!read_guest(addr + n, out + n, want)) break;
    if (void* nul = memchr(out + n, 0, want)) {
      n = static_cast<char*>(nul) - out;
      break;
    }
    n += want;
  }
  out[n] = 0;
  for (char* c = out; *c; ++c)
    if (*c == '\n') *c = ' ';
}

}  // namespace

// What the process's libraries left for the crash reporter: each image of the shared cache
// may have a __crash_info section (crashreporter_annotations_t: a version, then pointers to
// a message, a signature, a backtrace and a second message), where abort(), assertions,
// the Swift runtime, libdispatch and others put the reason before they stop the process.
// On a phone the reason is in the crash log; here it is logged with the fault.
void log_crash_messages() {
  const uint64_t base = loader::g_cache.base;
  uint32_t images[2];  // imagesOffset, imagesCount
  if (!base || !read_guest(base + 0x1c0, images, sizeof images) || images[1] > 20000) return;
  constexpr size_t kCmdBuf = 1u << 16;
  auto* cmds = static_cast<uint8_t*>(
      mmap(nullptr, kCmdBuf, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (cmds == MAP_FAILED) return;
  for (uint32_t i = 0; i < images[1]; ++i) {
    struct { uint64_t address, mod_time, inode; uint32_t path_offset, pad; } info;
    if (!read_guest(base + images[0] + i * sizeof info, &info, sizeof info)) break;
    uint32_t mh[8];  // mach_header_64: magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds
    if (!read_guest(info.address, mh, sizeof mh) || mh[0] != 0xfeedfacf || mh[5] > (1u << 20)) continue;
    const uint32_t size = std::min<uint32_t>(mh[5], static_cast<uint32_t>(kCmdBuf));
    if (!read_guest(info.address + sizeof mh, cmds, size)) continue;
    for (uint32_t at = 0, k = 0; k < mh[4] && at + 8 <= size; ++k) {
      uint32_t cmd, len;
      memcpy(&cmd, cmds + at, 4);
      memcpy(&len, cmds + at + 4, 4);
      if (len < 8 || len > size - at) break;
      if (cmd == 0x19 && len >= 72) {  // LC_SEGMENT_64, its sections after 72 bytes, 80 each
        uint32_t nsects;
        memcpy(&nsects, cmds + at + 64, 4);
        for (uint32_t n = 0; n < nsects && 72 + (n + 1) * 80ull <= len; ++n) {
          const uint8_t* sect = cmds + at + 72 + n * 80;
          if (strncmp(reinterpret_cast<const char*>(sect), "__crash_info", 16) != 0) continue;
          uint64_t addr, fields[5];
          memcpy(&addr, sect + 32, 8);
          if (!read_guest(addr, fields, sizeof fields)) continue;
          static const char* const kNames[] = {nullptr, "message", "signature", "backtrace", "message 2"};
          for (int f = 1; f < 5; ++f) {
            if (!fields[f]) continue;
            char text[1024], path[256];
            read_guest_string(fields[f], text, sizeof text);
            read_guest_string(base + info.path_offset, path, sizeof path);
            const char* name = strrchr(path, '/');
            if (text[0]) logf("  %s's %s: %s", name ? name + 1 : path, kNames[f], text);
          }
        }
      }
      at += len;
    }
  }
  munmap(cmds, kCmdBuf);
}

namespace {

// Fork-safe single-crasher serialization: packs host PID in the upper 32 bits
// and crashing TID in the lower 32 bits so a forked child never inherits a
// parent's crash claim, concurrent secondary faults never race log_crash_messages
// or double-run proc::on_exit/ipc::task_destroy, and a re-entrant fault terminates.
std::atomic<uint64_t> g_crash_owner{0};
std::atomic<uint32_t> g_secondary_faults{0};

int claim_crash_owner() {
  const uint64_t pid = static_cast<uint32_t>(getpid());
  const uint64_t tid = static_cast<uint32_t>(gettid());
  const uint64_t mine = (pid << 32) | tid;
  uint64_t cur = g_crash_owner.load(std::memory_order_acquire);
  for (;;) {
    if (cur == mine) return 2;  // re-entrant fault on the primary crashing thread
    if ((cur >> 32) == pid && (cur & 0xffffffffu) != 0) return 1;  // secondary thread
    if (g_crash_owner.compare_exchange_weak(cur, mine, std::memory_order_acq_rel)) {
      g_secondary_faults.store(0, std::memory_order_relaxed);
      return 0;  // primary crasher
    }
  }
}

[[noreturn]] void wait_for_primary_crash(int sig) {
  timespec ts{0, 200000000};
  for (int i = 0; i < 15; ++i) nanosleep(&ts, nullptr);
  signal(sig, SIG_DFL);
  raise(sig);
  _exit(128 + sig);
}

// --probe: debugging breakpoints in guest code. A probe logs the registers when its
// address is reached, up to its hit limit. The instruction is put back to run; a second
// breakpoint on the next instruction re-arms the probe (not after a branch: one hit).
struct Probe {
  uint64_t addr;
  uint32_t orig, next_orig;
  int hits_left;
  bool armed, rearm_armed;
  int reg;         // -1, or: also log the 8 bytes at x[reg] + off
  int64_t off;
  int64_t off2;    // INT64_MIN, or: and the 8 bytes at that value + off2
};
Probe g_probes[64];
int g_nprobes = 0;
constexpr uint32_t kProbeBrk = 0xD420FA00, kRearmBrk = 0xD420FA20;  // brk #0x7d0 / #0x7d1

bool poke(uint64_t addr, uint32_t insn) { return vm::write_code(addr, &insn, 4); }

bool is_branch(uint32_t i) {
  return (i & 0x7C000000) == 0x14000000 ||  // b, bl
         (i & 0xFF000010) == 0x54000000 ||  // b.cond
         (i & 0x7E000000) == 0x34000000 ||  // cbz, cbnz
         (i & 0x7E000000) == 0x36000000 ||  // tbz, tbnz
         (i & 0xFE000000) == 0xD6000000;    // br, blr, ret (and the authenticated forms)
}

bool probe_hit(ucontext_t* uc) {
  auto& m = uc->uc_mcontext;
  for (int k = 0; k < g_nprobes; ++k) {
    Probe& p = g_probes[k];
    if (m.pc == p.addr && p.armed) {
      logf("probe %#llx tid %d: x0 %#llx x1 %#llx x2 %#llx x3 %#llx x8 %#llx x9 %#llx x19 %#llx x20 %#llx lr %#llx",
           (unsigned long long)p.addr, static_cast<int>(gettid()), (unsigned long long)m.regs[0],
           (unsigned long long)m.regs[1], (unsigned long long)m.regs[2], (unsigned long long)m.regs[3],
           (unsigned long long)m.regs[8], (unsigned long long)m.regs[9], (unsigned long long)m.regs[19],
           (unsigned long long)m.regs[20], (unsigned long long)m.regs[30]);
      if (p.reg >= 0) {
        uint64_t a = m.regs[p.reg] + p.off, v = 0, v2 = 0;
        if (vm::range_in_guest(a, 8)) memcpy(&v, reinterpret_cast<void*>(a), 8);
        if (p.off2 != INT64_MIN && vm::range_in_guest(v + p.off2, 8))
          memcpy(&v2, reinterpret_cast<void*>(v + p.off2), 8);
        logf("  [x%d+%#llx] = %#llx%s%#llx", p.reg, (unsigned long long)p.off, (unsigned long long)v,
             p.off2 != INT64_MIN ? " -> " : " ", (unsigned long long)v2);
      }
      poke(p.addr, p.orig);
      p.armed = false;
      if (--p.hits_left > 0 && !is_branch(p.orig)) {
        memcpy(&p.next_orig, reinterpret_cast<void*>(p.addr + 4), 4);
        p.rearm_armed = poke(p.addr + 4, kRearmBrk);
      }
      return true;
    }
    if (m.pc == p.addr + 4 && p.rearm_armed) {
      poke(p.addr + 4, p.next_orig);
      p.rearm_armed = false;
      p.armed = poke(p.addr, kProbeBrk);
      return true;
    }
  }
  return false;
}

void crash_report(int sig, siginfo_t* si, ucontext_t* uc, const char* why) {
  const int claim = claim_crash_owner();
  if (claim == 2) {
    signal(sig, SIG_DFL);
    raise(sig);
    _exit(128 + sig);
  }
  auto& m = uc->uc_mcontext;
  if (claim == 1) {
    const uint32_t n = g_secondary_faults.fetch_add(1, std::memory_order_relaxed);
    if (n < 4) {
#if defined(__OHOS__) && !defined(NDEBUG)
      loader::report_fault_abi(proc::self_pid(), m.pc, m.regs[30], false, sig, si->si_code);
#elif defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
      loader::report_preview_fault(g_exe_path,proc::self_pid(),m.pc,m.regs[30],
                                   reinterpret_cast<uint64_t>(si->si_addr),sig,si->si_code,false);
#endif
    }
    wait_for_primary_crash(sig);
  }
#if defined(__OHOS__) && !defined(NDEBUG)
  // Use only published text ranges. No guest memory reads or new mappings.
  loader::report_fault_abi(proc::self_pid(), m.pc, m.regs[30], false, sig, si->si_code);
  trap::report_recent_calls();
#elif defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
  loader::report_preview_fault(g_exe_path,proc::self_pid(),m.pc,m.regs[30],
                               reinterpret_cast<uint64_t>(si->si_addr),sig,si->si_code,true);
#endif
#if defined(__OHOS__)
  // Keep the Finder backtrace together, even under heavy concurrent
  // logging. No argument values, directory names or message contents.
  if (macos_sample_program && !strcmp(macos_sample_program, "Finder") &&
      getenv("MINE_TEST_VIRTUAL_DISPLAY")) {
    char frames[352] = {};
    size_t used = 0;
    uint64_t fp = m.regs[29];
    for (int i = 0; i < 20 && !(fp & 7) && vm::range_in_guest(fp, 16); ++i) {
      uint64_t pair[2];
      if (!read_guest(fp, pair, sizeof pair)) break;
      uint64_t ret = pair[1] & 0x7fffffffffULL;
      if (!vm::in_guest(ret)) break;
      int n = snprintf(frames + used, sizeof frames - used, " %#llx", (unsigned long long)ret);
      if (n <= 0 || size_t(n) >= sizeof frames - used || pair[0] <= fp) break;
      used += size_t(n);
      fp = pair[0];
    }
    logf("macOS Finder fault pid %d sig %d pc %#llx lr %#llx frames%s",
         proc::self_pid(), sig, (unsigned long long)m.pc,
         (unsigned long long)(m.regs[30] & 0x7fffffffffULL), frames);
  }
#endif
  logf("ikernel: guest %s (%s pid %d): signal %d code %d pc %#llx lr %#llx sp %#llx fault %#llx", why,
       g_exe_path, proc::self_pid(), sig, si->si_code, (unsigned long long)m.pc, (unsigned long long)m.regs[30],
       (unsigned long long)m.sp, (unsigned long long)reinterpret_cast<uint64_t>(si->si_addr));
  if (sig == SIGTRAP || sig == SIGSEGV) kevent::dump_recent();
  for (int i = 0; i < 30; i += 4)
    logf("  x%-2d %016llx x%-2d %016llx x%-2d %016llx x%-2d %016llx", i,
         (unsigned long long)m.regs[i], i + 1, (unsigned long long)m.regs[i + 1], i + 2,
         (unsigned long long)(i + 2 < 31 ? m.regs[i + 2] : 0), i + 3,
         (unsigned long long)(i + 3 < 31 ? m.regs[i + 3] : 0));
  log_guest_frames(m.regs[29]);
  log_crash_messages();
}

// Apple implementation-defined system registers some cache code touches; emulated
// here because the host CPU has none of them.
#if defined(__OHOS__)
// __shared_weak_count::__release_weak in the 26B131 mixed-ABI cache.
// For an arm64e control block require both the original AUTDA and BRAA
// signatures. Plain ARM64 control blocks continue through the normal path.
bool native_weak_release(mcontext_t& m, uintptr_t fault) {
  if (m.pc != 0x185563550 || !loader::native_block_abi() || fault != m.regs[16] + 32) return false;
  constexpr uint32_t pattern[] = {0xf9400010, 0xaa0003f1, 0xf2ec69f1, 0xd503201f,
                                  0xf8420e01, 0xf2f3fc10, 0xd61f0020};
  uint32_t observed[7];
  if (!read_guest(m.pc - 16, observed, sizeof observed) ||
      memcmp(observed, pattern, sizeof pattern)) return false;
  constexpr uint64_t mask = 0x0000ffffffffffffULL;
  const uint64_t modifier = (m.regs[0] & mask) | (0x634fULL << 48);
  if (m.regs[17] != modifier || !(m.regs[16] & ~mask)) return false;
  uint64_t table = m.regs[16];
  asm volatile(".arch_extension pauth\n\tautda %0, %1" : "+r"(table) : "r"(modifier));
  if ((table & ~mask) || !vm::range_in_guest(table, 40)) return false;
  uint64_t method;
  if (!read_guest(table + 32, &method, sizeof method)) return false;
  const uint64_t slot = (table + 32) | (0x9fe0ULL << 48);
  asm volatile(".arch_extension pauth\n\tautia %0, %1" : "+r"(method) : "r"(slot));
  if ((method & ~mask) || (method & 3) || !vm::range_in_guest(method, 4)) return false;
  m.regs[16] = slot;
  m.regs[1] = method;
  m.pc += 8;  // the prepared BR x1, preserving LR
  return true;
}

// In the prepared 26B131 Objective-C dispatch path, an arm64e stack block
// may still have its native signed isa. Validate the complete saved value
// against the single known class and the object's address. No guest pointer
// is normalized on mismatch. Normal Objective-C dispatch takes no extra work.
bool native_stack_block(mcontext_t& m, uintptr_t fault) {
  constexpr uintptr_t kLoad = 0x188000820, kStackClass = 0x1ed88f8f0;
  // The second 26B131 path inspects class flags (ldrsh w8, [x17, #30]).
  // Its native autda uses the same class and object discriminator as dispatch.
  constexpr uintptr_t kFlags = 0x18041fa84;
  if (m.pc == kFlags && loader::native_block_abi() &&
      fault == m.regs[17] + 30 && m.regs[16] == m.regs[17] &&
      (m.regs[8] & 0x007ffffffffffff8ULL) == m.regs[16] &&
      m.regs[16] != kStackClass && vm::range_in_guest(m.regs[0], 32)) {
    uint32_t op = 0;
    memcpy(&op, reinterpret_cast<void*>(kFlags), sizeof op);
    if (op != 0x79c03e28) return false;
    const uintptr_t modifier = m.regs[0] | (uintptr_t{0x6ae1} << 48);
    uintptr_t expected = kStackClass;
    asm volatile(".arch_extension pauth\n\tpacda %0, %1" : "+r"(expected) : "r"(modifier));
    if (m.regs[16] != expected) return false;
    m.regs[16] = m.regs[17] = kStackClass;
    return true;
  }
  if (m.pc != kLoad || !loader::native_block_abi() ||
      fault != m.regs[16] + 16 || m.regs[15] != m.regs[16] ||
      m.regs[14] != m.regs[16] || m.regs[16] == kStackClass ||
      !vm::range_in_guest(m.regs[0], 32)) return false;
  const uintptr_t modifier = m.regs[0] | (uintptr_t{0x6ae1} << 48);
  if (m.regs[10] != modifier) return false;
  uintptr_t expected = kStackClass;
  // Verify by comparison so FPAC CPUs cannot trap recursively in the handler.
  asm volatile(".arch_extension pauth\n\tpacda %0, %1" : "+r"(expected) : "r"(modifier));
  if (m.regs[14] != expected) return false;
  m.regs[15] = m.regs[16] = kStackClass;
  return true;  // retry the class cache load
}
#endif

bool emulate_sysreg(ucontext_t* uc) {
  auto& m = uc->uc_mcontext;
  uint32_t insn;
  memcpy(&insn, reinterpret_cast<void*>(m.pc), 4);
  if ((insn & 0xFFD00000) != 0xD5100000) return false;  // MSR/MRS (op0=2/3)
  bool read = insn & (1u << 21);
  uint32_t reg = (insn >> 5) & 0xFFFF;
  uint32_t rt = insn & 31;
  uint64_t value = 0;
  switch (reg) {
    case 0xF78D:  // S3_6_C15_C1_5: SPRR/TPRO permission (JIT write protect): no-op
    case 0xDE85:  // S3_3_C13_C0_5: TPIDR2_EL0 (SME) when the host lacks it
      break;
    case 0xE7D6:  // S3_4_C15_C10_6: ACNTPCT_EL0 -> CNTVCT
    case 0xE7D5:  // S3_4_C15_C10_5
      asm volatile("isb; mrs %0, cntvct_el0" : "=r"(value));
      break;
    default:
      return false;
  }
  if (read && rt != 31) m.regs[rt] = value;
  m.pc += 4;
  return true;
}

// kDumpSignal. The thread the process's signal reaches sends it on to each of the others,
// one at a time so that their lines do not mix, and then answers for itself.
void dump_guest_threads(siginfo_t* si, ucontext_t* uc) {
  int saved = errno;
  int self = static_cast<int>(gettid());
#if defined(__OHOS__) && !defined(NDEBUG)
  // Collect only ABI origins, never guest data or argument registers.
  if (si->si_code == SI_TKILL && self == getpid() && loader::arm64_application() &&
      trap::startup_generation()) {
    loader::report_fault_abi(proc::self_pid(),uc->uc_mcontext.pc,uc->uc_mcontext.regs[30],true);
    errno = saved;
    return;
  }
#endif
  if (si->si_code == SI_USER) {
    int fd = open("/proc/self/task", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    char buf[4096];
    for (long n; fd >= 0 && (n = syscall(SYS_getdents64, fd, buf, sizeof buf)) > 0;) {
      for (long at = 0; at < n;) {
        // linux_dirent64: ino, off, reclen (u16 at 16), type, name (at 19)
        uint16_t len;
        memcpy(&len, buf + at + 16, 2);
        int tid = atoi(buf + at + 19);
        at += len;
        if (tid <= 0 || tid == self) continue;
        if (syscall(SYS_tgkill, syscall(SYS_getpid), tid, kDumpSignal) == 0) {
          struct timespec ts = {0, 20 * 1000 * 1000};
          nanosleep(&ts, nullptr);
        }
      }
    }
    if (fd >= 0) close(fd);
  }
  ThreadHost* th = current_thread();
  ucontext_t* g = vm::in_guest(uc->uc_mcontext.pc) ? uc : th ? th->in_call : nullptr;
  if (macos_sample_program && strcmp(macos_sample_program, "rootless-init")) {
    // Never log the contents of an authentication request or data registers.
    const auto& machine = uc->uc_mcontext;
    logf("macOS timer sample %s tid %d pc %#llx lr %#llx guest %#llx return %#llx sampler %#llx",
         macos_sample_program, self, (unsigned long long)machine.pc, (unsigned long long)machine.regs[30],
         (unsigned long long)(g ? g->uc_mcontext.pc : 0),
         (unsigned long long)(g ? g->uc_mcontext.regs[30] : 0),
         (unsigned long long)reinterpret_cast<uintptr_t>(&dump_guest_threads));
    // When the main thread is waiting on a pthread mutex, identify its
    // owner from the 64-bit Darwin mutex ABI and sample that guest only.
    if (g && th && th->in_call == g && self == getpid() &&
        !strcmp(macos_sample_program, "loginwindow") &&
        g->uc_mcontext.regs[16] == 301 /* psynch_mutexwait */) {
      const uint64_t m = g->uc_mcontext.regs[0];
      uint64_t state[2]{};
      if (vm::range_in_guest(m, 48) && read_guest((m + 31) & ~7ULL, state, sizeof state)) {
        logf("macOS workspace mutex tid %d lock %#llx owner %lld L %#x U %#x",
             self, (unsigned long long)m, (long long)state[0], uint32_t(state[1]), uint32_t(state[1] >> 32));
        for (auto& slot : g_live) {
          auto* worker = slot.load(std::memory_order_acquire);
          if (worker && state[0] > 0 && state[0] < INT32_MAX && int(state[0]) != self &&
              __atomic_load_n(&worker->host_tid, __ATOMIC_ACQUIRE) == int(state[0])) {
            syscall(SYS_tgkill, getpid(), int(state[0]), kDumpSignal);
            break;
          }
        }
      }
    }
    const bool shell_app = !strcmp(macos_sample_program, "Finder") || !strcmp(macos_sample_program, "Dock") ||
                           !strcmp(macos_sample_program, "MenuBarAgent") || !strcmp(macos_sample_program, "System Settings") ||
                           !strcmp(macos_sample_program, "lsd") || !strcmp(macos_sample_program, "iconservicesagent");
    const bool updater = !strcmp(macos_sample_program, "UserAccountUpdater") ||
                         !strcmp(macos_sample_program, "ScreenTimeUAUTool") ||
                         !strcmp(macos_sample_program, "ScreenTimeAgent") ||
                         !strcmp(macos_sample_program, "ScreenTimeSettingsAgent") ||
                         !strcmp(macos_sample_program, "dasd") ||
                         !strcmp(macos_sample_program, "UsageTrackingAgent");
    if ((shell_app || updater) && self == getpid()) {
      static std::atomic<int> ticks{0};
      const int tick = ticks.fetch_add(1);
      if ((!strcmp(macos_sample_program, "dasd") ? tick == 5 : tick == 2 || tick == 6)) {
        for (auto& slot : g_live) {
          auto* worker = slot.load(std::memory_order_acquire);
          if (!worker) continue;
          int tid = __atomic_load_n(&worker->host_tid, __ATOMIC_ACQUIRE);
          if (tid > 0 && tid != self) syscall(SYS_tgkill, getpid(), tid, kDumpSignal);
        }
      }
    }
    if (g && (shell_app || updater || !strcmp(macos_sample_program, "pboard") || !strcmp(macos_sample_program, "SecurityAgent") ||
              !strcmp(macos_sample_program, "loginwindow"))) {
      uint64_t fp = g->uc_mcontext.regs[29];
      for (unsigned depth = 0; depth < 18 && !(fp & 7) && vm::range_in_guest(fp, 16); ++depth) {
        uint64_t pair[2];
        if (!read_guest(fp, pair, sizeof pair) || pair[0] <= fp) break;
        uint64_t pc = pair[1] & 0x7fffffffffULL;
        if (!vm::in_guest(pc)) break;
        logf("macOS timer sample %s depth %u pc %#llx tid %d",
             shell_app ? "desktop" : updater ? "updater" :
             !strcmp(macos_sample_program, "loginwindow") ? "workspace" : "UI", depth,
             (unsigned long long)pc, self);
        fp = pair[0];
      }
    }
    errno = saved;
    return;
  }
  if (!g) {
    const auto& machine = uc->uc_mcontext;
    logf("ikernel: thread %d (%s pid %d): host pc %#llx lr %#llx x16 %#llx sampler %#llx",
         self, g_exe_path, proc::self_pid(),
         static_cast<unsigned long long>(machine.pc), static_cast<unsigned long long>(machine.regs[30]),
         static_cast<unsigned long long>(machine.regs[16]),
         static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(&dump_guest_threads)));
    memobj::log_host_mapping(machine.pc);
    memobj::log_host_mapping(machine.regs[16]);
  } else {
    auto& m = g->uc_mcontext;
    logf("ikernel: thread %d (%s pid %d): %s pc %#llx lr %#llx x16 %lld x0 %#llx x1 %#llx x2 %#llx", self,
         g_exe_path, proc::self_pid(), g == uc ? "running" : "in a call", (unsigned long long)m.pc,
         (unsigned long long)m.regs[30], (long long)m.regs[16], (unsigned long long)m.regs[0],
         (unsigned long long)m.regs[1], (unsigned long long)m.regs[2]);
    log_guest_frames(m.regs[29]);
  }
  errno = saved;
}

}  // namespace

extern "C" ThreadHost* idroid_thread_host_for_enter() {
  // Always prefer host TLS (set in thread_prepare): calling current_thread() from a
  // regular bionic pthread stack could probe its guard page at (sp & ~(256KiB - 1)).
  if (g_tls_th) return g_tls_th;
  return current_thread();
}

extern "C" void idroid_fast_svc_dispatch(ThreadHost* th, ucontext_t* uc) {
  call_enter(th, uc);
  trap::dispatch(uc);
  call_leave(th, uc);
}

// Enter only for a synchronous fault in the guest after local recovery and
// instruction emulation have declined it. Do not route a host signal frame.
static bool offer_guest_exception(int sig, const siginfo_t* si, ucontext_t* uc) {
  auto& m=uc->uc_mcontext;
  if (si->si_code<=0 || !loader::macos_profile() || !vm::range_in_guest(m.pc,4) ||
      !vm::in_guest(m.sp)) return false;
  auto* th=current_thread();
  if (!th || __atomic_load_n(&th->call_state,__ATOMIC_ACQUIRE)) return false;
  uint32_t instruction=0;
  if (sig==SIGILL || sig==SIGFPE) read_guest(m.pc,&instruction,sizeof instruction);
  const auto fault=mac_exception::describe(sig,si->si_code,
      reinterpret_cast<uint64_t>(si->si_addr),m.pc,instruction);
  const auto key=__atomic_load_n(&th->thread_key,__ATOMIC_ACQUIRE);
  const bool mach=ipc::exception_has_handler(key,fault.type);
  call_enter(th,uc);
  bool handled=false;
  if (mach) {
    if (!key) th->thread_port=ipc::thread_port_create(th->thread_key);
    if (th->thread_key) {
      auto state=mac_exception::capture(m);
      handled=ipc::exception_raise(th->thread_key,th->host_tid,fault,state);
      if (handled) mac_exception::resume(m,state);
    }
  }
  proc::stay_if_ending();
  if (!handled) {
    const auto address=reinterpret_cast<uint64_t>(si->si_addr);
    unsigned number=proc::linux_signal_to_darwin(sig);
    int code=si->si_code;
    // XNU reports a protection failure on an allocated page as SIGBUS.
    // OHOS can use MAPERR even for write-protected allocated pages.
    if (sig==SIGSEGV && (code==SEGV_ACCERR || code==SEGV_MAPERR) &&
        address>=vm::kGuestLo && address<vm::kGuestHi &&
        !vm::is_free(vm::round_down(address),vm::kPage)) {
      number=10;
      code=BUS_ADRERR;
    }
    handled=mac_signal::deliver(th->signals,m,number,code,address);
  }
  call_leave(th,uc,false);
  return handled;
}

extern "C" void idroid_signal_dispatch(int sig, siginfo_t* si, void* ctx) {
  auto* uc = static_cast<ucontext_t*>(ctx);
#if defined(__OHOS__)
#if !defined(NDEBUG)
  if ((sig==SIGSEGV || sig==SIGBUS) && loader::arm64_application() && trap::startup_generation()) {
    static thread_local unsigned total;
    if (++total<=4194304 && total>=16384 && !(total&(total-1))) {
      const int saved=errno;
      logf("macOS ABI memory pid=%d tid=%d signal=%d code=%d count=%u guest=%d",
           proc::self_pid(),int(gettid()),sig,si->si_code,total,int(vm::in_guest(uc->uc_mcontext.pc)));
      errno=saved;
    }
  }
#endif
  if ((sig == SIGSEGV || sig == SIGBUS) && macos_sample_program && log_on(Log::kFrames)) {
    static thread_local unsigned faults;
    if (++faults <= 4 || (faults < 131071 * 65 && !(faults % 131071)))
      logf("macOS memory sample %s tid %d code %d count %u pc %#llx lr %#llx",
           macos_sample_program, int(gettid()), si->si_code, faults,
           (unsigned long long)uc->uc_mcontext.pc, (unsigned long long)uc->uc_mcontext.regs[30]);
  }
  if (sig == SIGSEGV &&
      (si->si_code == SEGV_ACCERR || si->si_code == SEGV_MAPERR) &&
      loader::fault_lazy_cache(reinterpret_cast<uint64_t>(si->si_addr), uc->uc_mcontext.pc))
    return;
  if (sig == SIGSEGV && si->si_code == SEGV_MAPERR &&
      (native_stack_block(uc->uc_mcontext, reinterpret_cast<uintptr_t>(si->si_addr)) ||
       native_weak_release(uc->uc_mcontext, reinterpret_cast<uintptr_t>(si->si_addr)))) return;
  if ((sig == SIGSEGV || sig == SIGBUS) && si->si_code > 0 && recover_local_copy(uc->uc_mcontext))
    return;
#endif
  uint64_t pc = uc->uc_mcontext.pc;
  if (macos_sample_program && log_on(Log::kFrames)) {
    static thread_local uint64_t traps;
    if ((++traps % 131071) == 0 && traps < 131071 * 129)
      logf("macOS signal sample %s tid %d signal %d count %llu pc %#llx",
           macos_sample_program, int(gettid()), sig, (unsigned long long)traps, (unsigned long long)pc);
  }
  if (sig == kDumpSignal) {
    dump_guest_threads(si, uc);
    return;
  }
  if (sig == kSuspendSignal) {
    // thread_suspend_port: in guest code the thread stands here; in a call the suspender
    // takes the call's registers (call_state); elsewhere (on the way in or out of a call)
    // the suspender sends again.
    ThreadHost* th = current_thread();
    if (th && vm::in_guest(pc)) stop_if_suspended(th, uc);
#if defined(__OHOS__)
    // A stalled guest call can have a noncanonical PC. For suspension
    // only, require the guest stack and an independently known return
    // site. Save the original context without ever changing its PC.
    else if (th && (pc >> 48) && !(pc & 3) && !(uc->uc_mcontext.sp & 15) &&
             vm::in_guest(uc->uc_mcontext.sp) && load(&th->suspend_count) > 0) {
      const auto lr = uc->uc_mcontext.regs[30];
      if (lr >= 4 && !(lr & 3) && vm::range_in_guest(lr - 4, 4) &&
          (loader::shared_cache_text(lr - 4, 4) || loader::application_text(lr - 4)))
        stop_if_suspended(th, uc);
    }
#endif
    return;
  }
  // A write into memory that is being made shareable: it waited, and goes again.
  if (sig == SIGSEGV && vm::write_held(reinterpret_cast<uint64_t>(si->si_addr))) return;
  // A write into a write-protected CoW snapshot range: restore writability and retry.
  // HongMeng kernel can deliver SEGV_MAPERR (1) for write faults on PROT_READ pages;
  // on_write_fault() verifies g_cow_count > 0 and an active writable cow_ro range.
  if (sig == SIGSEGV &&
      (si->si_code == SEGV_ACCERR
#if defined(__OHOS__)
       || si->si_code == SEGV_MAPERR
#endif
       ) &&
      pc != reinterpret_cast<uint64_t>(si->si_addr) &&
      memobj::on_write_fault(reinterpret_cast<uint64_t>(si->si_addr))) return;
  if (!vm::in_guest(pc)) {
    // A fault in the kernel itself: report and die with the default action.
    logf("ikernel: host fault signal %d pc %#llx lr %#llx addr %#llx (%s)", sig, (unsigned long long)pc,
         (unsigned long long)uc->uc_mcontext.regs[30],
         (unsigned long long)reinterpret_cast<uint64_t>(si->si_addr), g_exe_path);
#if defined(__OHOS__)
    logf("  host copy_local anchor %#llx", (unsigned long long)reinterpret_cast<uintptr_t>(&copy_local));
#endif
    // Host frame chain (symbolize with llvm-addr2line -e build/android/ikernel).
    uint64_t fp = uc->uc_mcontext.regs[29];
    for (int i = 0; i < 12 && fp && !(fp & 7); ++i) {
      uint64_t f[2];
      if (copy_local(f, reinterpret_cast<void*>(fp), sizeof f) != sizeof f) break;
      logf("  host frame %d %#llx", i, (unsigned long long)f[1]);
      if (f[0] <= fp) break;
      fp = f[0];
    }
    if (si->si_code <= 0) kevent::dump_recent();  // sent by kill(1): a state dump was asked for
    signal(sig, SIG_DFL);
    return;
  }
  switch (sig) {
    case SIGSYS: {
      ThreadHost* th = current_thread();
      if (th) call_enter(th, uc);
      trap::dispatch(uc);
      if (th) call_leave(th, uc);
      return;
    }
    case SIGILL:
      if ((si->si_code == ILL_ILLOPC ||
           (si->si_code == ILL_ILLOPN && isa_compat::uses_rewritten_pauth())) &&
          isa_compat::emulate(uc))
        return;
      if (emulate_sysreg(uc)) return;
#if defined(__OHOS__) && defined(__aarch64__)
      // 26B131 system C library (bsearch, qsort, qsort_r) and
      // pthread_once / libc++ __call_once take plain arm64 callbacks from non-arm64e clients.
      // Only convert a raw application text address for this C function
      // pointer ABI. Existing signed pointers are never re-signed.
      if (loader::arm64_application() &&
          ((pc >= 0x1805a5000 && pc < 0x180628000) || pc == 0x185561458 || pc == 0x180588c6c) &&
          loader::shared_cache_text(pc, 4)) {
        uint32_t word = 0;
        if (read_guest(pc, &word, 4) && (word & ~0x3e0u) == 0xd63f081fu &&
            ((word >> 5) & 31) < 31 &&
            loader::application_text(uc->uc_mcontext.regs[(word >> 5) & 31])) {
          const unsigned reg = (word >> 5) & 31;
          uint64_t callback = uc->uc_mcontext.regs[reg];
          asm volatile(".arch_extension pauth\n paciza %0" : "+r"(callback));
          if (callback != uc->uc_mcontext.regs[reg]) {
            uc->uc_mcontext.regs[reg] = callback;
            return;
          }
        }
      }
#endif
      if (offer_guest_exception(sig,si,uc)) return;
      if (loader::macos_profile()) {
        uint32_t word = 0;
        if (read_guest(pc, &word, sizeof word)) {
          logf("macOS illegal instruction pid %d pc %#llx word %08x image %s",
               proc::self_pid(), (unsigned long long)pc, word, g_exe_path);
#if !defined(NDEBUG)
          if (pc == 0x185507dac && word == 0xdac11230 && loader::arm64_application()) {
            // This instruction authenticates the invoke field using its slot as modifier.
            struct BlockPrefix { uint64_t isa; uint32_t flags, reserved; uint64_t invoke, descriptor; };
            const auto slot = uc->uc_mcontext.regs[17];
            BlockPrefix block{};
            if (slot >= 16 && vm::range_in_guest(slot - 16, sizeof block) &&
                read_guest(slot - 16, &block, sizeof block)) {
              const char* shape = "unknown";
              if (!(block.flags & (1u << 22)) && (block.flags & (1u << 30)) &&
                  vm::range_in_guest(block.descriptor, 48)) {
                uint64_t signature = 0;
                const uint64_t index = (block.flags & (1u << 25)) ? 32 : 16;
                if (read_guest(block.descriptor + index, &signature, sizeof signature) &&
                    vm::range_in_guest(signature, 32)) {
                  char encoding[32];
                  read_guest_string(signature, encoding, sizeof encoding);
                  if (!strcmp(encoding, "v8@?0")) shape = "void-block";
                  else if (!strcmp(encoding, "v12@?0i8") || !strcmp(encoding, "v16@?0i8")) shape = "void-int";
                  else if (!strcmp(encoding, "v16@?0@8")) shape = "void-object";
                  else if (!strcmp(encoding, "i12@?0i8") || !strcmp(encoding, "i16@?0i8")) shape = "int-int";
                }
              }
              logf("macOS Block retain shape pid=%d flags=%#x invoke_plain=%d same_slot=%d signature=%s",
                   proc::self_pid(), block.flags, loader::application_text(block.invoke),
                   block.invoke == uc->uc_mcontext.regs[16], shape);
            }
          }
          // Classify the failed dispatch callback without logging a Block's
          // contents. No emulation or change to the original fault path.
          if (pc == 0x1855265a0 && word == 0xd61f0a1fu) {
            const uint64_t target = uc->uc_mcontext.regs[16];
            const uint64_t context = uc->uc_mcontext.regs[0];
            uint64_t invoke = 0;
            const bool readable = context && context + 16 > context &&
                vm::range_in_guest(context, 24) && read_guest(context + 16, &invoke, sizeof invoke);
            constexpr uint64_t mask = 0x0000ffffffffffffULL;
            const bool same = readable && (target & mask) == (invoke & mask);
            const bool shared = loader::shared_cache_text(target & mask, 4);
            logf("macOS indirect call dispatch pid %d cache %d offset %#llx same_code %d same_slot %d",
                 proc::self_pid(), shared, shared ? (unsigned long long)((target & mask) - 0x180000000ULL) : 0ULL,
                 same, same && target == invoke);
          }
#endif
          if ((word & 0xffdff800u) == 0xd71f0800u) {
            unsigned rn = (word >> 5) & 31;
            if (rn < 31) {
              auto target = uc->uc_mcontext.regs[rn];
              logf("macOS indirect call pid %d reg %u compat %d null %d aligned %d guest %d high_bits %d",
                   proc::self_pid(), rn, isa_compat::uses_rewritten_pauth(), target == 0,
                   !(target & 3), vm::range_in_guest(target, 4), (target >> 48) != 0);
            }
          }
        }
      }
      crash_report(sig, si, uc, "illegal instruction");
      break;
    case SIGTRAP:
      if (loader::g_breakpoint_svc && si->si_code > 0) {
        uint32_t word = 0;
        if (read_guest(pc, &word, sizeof word) && word == loader::kGuestSvcBreak) {
          uc->uc_mcontext.pc += 4;
          ThreadHost* th = current_thread();
          if (th) call_enter(th, uc);
          trap::dispatch(uc);
          if (th) call_leave(th, uc);
          return;
        }
      }
      if (probe_hit(uc)) return;
      if (offer_guest_exception(sig,si,uc)) return;
      crash_report(sig, si, uc, "breakpoint (brk)");
      break;
    default:
      if (offer_guest_exception(sig,si,uc)) return;
      crash_report(sig, si, uc, "fault");
      break;
  }
  trap::guest_crashed(sig);
}

void probe_add(uint64_t addr, int hits, int reg, int64_t off, int64_t off2) {
  if (g_nprobes < 64) g_probes[g_nprobes++] = {addr, 0, 0, hits, false, false, reg, off, off2};
}

bool g_probes_on = false;
std::atomic<uint32_t> g_probe_traps{0};
uint32_t g_probe_after = 2000;  // --probe-after N: arm at the program's Nth trap
extern int g_npokes;
void probes_arm();
void probes_enable(bool on) {
  g_probes_on = on;
  g_probe_traps = 0;  // counted from this program's start
}
void probe_tick() {
  if (g_probes_on && (g_nprobes || g_npokes) && g_probe_traps.fetch_add(1) == g_probe_after) probes_arm();
}

// --poke ADDR=INSN: an instruction written over guest code (experiments before a patch
// goes into tools/fwprep/cache.go); applied with the probes.
struct Poke { uint64_t addr; uint32_t insn; };
Poke g_pokes[16];
int g_npokes = 0;
void poke_add(uint64_t addr, uint32_t insn) {
  if (g_npokes < 16) g_pokes[g_npokes++] = {addr, insn};
}

void probes_arm() {
  for (int k = 0; k < g_npokes; ++k)
    logf("ikernel: poke %#llx = %#x: %s", (unsigned long long)g_pokes[k].addr, g_pokes[k].insn,
         poke(g_pokes[k].addr, g_pokes[k].insn) ? "done" : "cannot write");
  for (int k = 0; k < g_nprobes; ++k) {
    Probe& p = g_probes[k];
    memcpy(&p.orig, reinterpret_cast<void*>(p.addr), 4);
    p.armed = poke(p.addr, kProbeBrk);
    logf("ikernel: probe %#llx (%#x): %s", (unsigned long long)p.addr, p.orig, p.armed ? "armed" : "cannot write");
  }
}

void install_signal_handlers() {
  isa_compat::init();
  struct sigaction sa{};
  sa.sa_sigaction = reinterpret_cast<void (*)(int, siginfo_t*, void*)>(idroid_signal_entry);
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
  sigemptyset(&sa.sa_mask);
  for (int s : {SIGSYS, SIGSEGV, SIGBUS, SIGILL, SIGTRAP, SIGFPE})
    if (sigaction(s, &sa, nullptr) != 0) fatal("sigaction %d", s);
  sa.sa_flags |= SA_RESTART;
  if (sigaction(kDumpSignal, &sa, nullptr) != 0) fatal("sigaction %d", kDumpSignal);
  if (sigaction(kSuspendSignal, &sa, nullptr) != 0) fatal("sigaction %d", kSuspendSignal);
  shm::install_term_guard();
  dump_signal_mask(SIG_BLOCK);
}

void install_seccomp() {
  // Both reservations are inherited unchanged across guest fork/exec.
  // When no large reservation exists its interval is empty.
  const auto wide_lo = static_cast<uint32_t>(vm::wide_start >> 32);
  const auto wide_hi = wide_lo ? wide_lo + static_cast<uint32_t>(vm::wide_size >> 32) : 0u;
  struct sock_filter f[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, static_cast<uint32_t>(vm::kGuestLo >> 32), 0, 4),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, static_cast<uint32_t>(vm::kGuestHi >> 32), 0, 2),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, wide_lo, 0, 2),
      BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, wide_hi, 1, 0),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  struct sock_fprog prog = {sizeof f / sizeof f[0], f};
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) fatal("no_new_privs");
  // TSYNC: every thread of the process gets the filter.
  if (syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog) != 0)
    fatal("seccomp: %s", strerror(errno));
}

}  // namespace idroid
