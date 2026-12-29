// SPDX-License-Identifier: GPL-3.0-or-later

#include "threads.h"
#include "mac_thread_exit.h"
#include "mac_qos.h"
#include "path.h"
#include "loader.h"
#include "proc.h"

#include <linux/futex.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <new>
#include <cerrno>
#include <climits>
#include <cstring>
#include <ctime>
#include <cstdlib>

#include "darwin.h"
#include "log.h"
#include "signals.h"
#include "vm.h"
#include "ipc.h"
#include "lock.h"
#include "kevent.h"


namespace idroid { extern char g_exe_path[1024]; }
namespace idroid::threads {

Registration g_reg;

namespace {

long futex(void* addr, int op, int val, const struct timespec* ts = nullptr) {
  return futex_call(addr, op, val, ts);
}

struct Worker;
thread_local Worker* owned_worker = nullptr;
bool exec_detached(const Worker* w);
struct Start {
  GuestRegs regs;
  uint32_t port;
  uint64_t thread_key;
  uint32_t kevent_flags = 0;  // workqueue start: registers are built on the new thread
  Worker* worker = nullptr;
  bool suspended = false;
  bool publish_port = false;
  uint32_t signal_mask = 0;
  uint32_t initial_qos = 0;
};
void reset_worker_policy(ThreadHost& th,const Worker& w);
bool park_until_request(Worker* w);
void exit_worker(Worker* w, bool reuse, GuestRegs* r);
bool wq_start_regs(Worker* w, uint32_t flags, GuestRegs* r);

// Only the handoff is bounded, not the lifetime of a pthread. A child of
// fork can reclaim inherited slots because no other parent thread survives.
// After an in-place exec a pending starter still owns its slot until copied.
struct StartSlot {
  std::atomic<pid_t> owner{0};
  std::atomic<int> published{0};
  Start value;
};
StartSlot g_starts[kWorkqueueMaxThreads];

StartSlot* claim_start(const Start& start) {
  const pid_t me = getpid();
  for (auto& slot : g_starts) {
    pid_t old = slot.owner.load(std::memory_order_relaxed);
    if (old == me || !slot.owner.compare_exchange_strong(old, me, std::memory_order_acquire)) continue;
    if (start.publish_port) slot.published.store(0, std::memory_order_relaxed);
    slot.value = start;
    return &slot;
  }
  return nullptr;
}

void* host_thread_main(void* arg) {
  auto* slot = static_cast<StartSlot*>(arg);
  Start s = slot->value;
  if (!s.publish_port) slot->owner.store(0, std::memory_order_release);
#if defined(__OHOS__)
  mac_thread_exit::ReturnPoint point;
  ThreadHost* th = thread_prepare(true, &point.previous);
  if (loader::macos_profile()) {
    // Save the original pthread frame before entering the guest. On exit
    // keep the signal mask set by thread_retire, including blocked dumps.
    if (sigsetjmp(point.target, 0)) {
      if (!point.restore()) fatal("restore host signal stack");
      return nullptr;
    }
    th->host_return = &point;
  }
#else
  ThreadHost* th = thread_prepare();
#endif
  th->signals.mask=s.signal_mask;
  if (loader::macos_profile()) {
    th->qos_applied=UINT32_MAX;
    if (!s.worker) {
      mac_qos::reset(*th,s.initial_qos);
      mac_qos::sync_host(*th);
    }
  }
  if (s.suspended) __atomic_store_n(&th->suspend_count, 1, __ATOMIC_SEQ_CST);
  // An immediate thread_info must see both the port and its guest TSD.
  if (s.publish_port) th->tsd = s.regs.x18;
  __atomic_store_n(&th->thread_port, s.port, __ATOMIC_RELEASE);
  __atomic_store_n(&th->thread_key, s.thread_key, __ATOMIC_RELEASE);
  ILOG(kTrap, "  thread port %#x is host tid %d", s.port, th->host_tid);
  // XNU writes the thread's port into its TSD slot along with the TSD base.
  auto set_port_slot = [&](const GuestRegs& r) {
    *reinterpret_cast<uint32_t*>(r.x18 + g_reg.mach_thread_self_offset) = s.port;
  };
  if (s.worker) {
    owned_worker = s.worker;
    if (exec_detached(s.worker)) finish_host_thread();
    // A new workqueue thread: build its upcall here, where waiting is allowed.
    while (!wq_start_regs(s.worker, s.kevent_flags, &s.regs)) {
      if (!park_until_request(s.worker)) {
        exit_worker(s.worker, false, &s.regs);
        break;
      }
      s.kevent_flags = 0;
    }
    if (exec_detached(owned_worker)) finish_host_thread();
    if (owned_worker) reset_worker_policy(*th,*owned_worker);
  }
  if (!s.publish_port) th->tsd = s.regs.x18;
  set_port_slot(s.regs);
  if (s.publish_port) {
    // The creator can immediately resume this port. Publish the initial
    // hold first. A resume before park consumes it without losing a wake.
    slot->published.store(1, std::memory_order_release);
    futex(&slot->published, FUTEX_WAKE_PRIVATE, 1);
    if (s.suspended) stop_if_suspended(th, nullptr);
  }
  idroid_enter_guest_regs(&s.regs.x[0]);
}

// pthread_create publishes the initialized record to the new thread.
// Darwin callers may query a new pthread as soon as creation returns.
// Keep its slot on the creator until the port is live. Workqueue and
// raw Mach starts keep their asynchronous handoff on the child.
int launch_thread(const Start& start) {
  auto* slot = claim_start(start);
  if (!slot) return EAGAIN;
  pthread_attr_t attr;
  int err = pthread_attr_init(&attr);
  if (!err) {
    err = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (!err) err = pthread_attr_setstacksize(&attr, 64 * 1024);
    pthread_t t;
    if (!err) err = create_host_thread(&t, &attr, host_thread_main, slot);
    pthread_attr_destroy(&attr);
  }
  if (!err && start.publish_port) {
    while (!slot->published.load(std::memory_order_acquire))
      futex(&slot->published, FUTEX_WAIT_PRIVATE, 0);
  }
  if (err || start.publish_port) slot->owner.store(0, std::memory_order_release);
  return err;
}

// ---- workqueue ------------------------------------------------------------------

constexpr uint64_t kWqStackSize = 512 * 1024;
constexpr uint64_t kPthreadTOffset = 12 * 1024;

struct Request {
  uint32_t upcall_flags;  // priority and overcommit bits; KEVENT for event delivery
  uint64_t wl_id = 0;     // WORKLOOP: the workloop to serve
  uint32_t sched_qos = 0; // effective priority, including a transient override
};
constexpr uint32_t kFlagWorkloop = 0x00400000;  // WQ_FLAG_THREAD_WORKLOOP
constexpr uint32_t kFlagKevent = 0x00080000;
constexpr uint32_t kFlagManager = 0x00100000;  // WQ_FLAG_THREAD_EVENT_MANAGER
constexpr uint64_t kKeventListLen = 16, kKevSize = 72, kKeventDataSize = 32 * 1024;
std::atomic<bool> g_kevent_requested[2];  // [0] normal, [1] manager
std::atomic<bool> g_manager_busy{false};  // one event manager thread at a time

struct Worker {
  uint64_t stack_base;  // guard page at stack_base
  uint64_t thread_key;
  uint32_t port;
  std::atomic<int> wake{0};
  Request req{};
  Worker* next_idle = nullptr;
  uint64_t serving_wl = 0;
  bool manager = false;      // Independent of every legal workloop ID.
  bool constrained = false;  // counted in g_constrained while it runs its request
  bool active = false;       // serving an assigned request, under g_wq_lock
};

void reset_worker_policy(ThreadHost& th,const Worker& w) {
  if (!loader::macos_profile()) return;
  const auto flags=w.req.upcall_flags;
  const uint32_t qos=!(flags&0x4000) ? 0 : w.req.sched_qos ? w.req.sched_qos : flags&0xfff;
  mac_qos::reset(th,qos_nice::pack_state(qos,false,false));
  mac_qos::sync_host(th);
}

Lock g_wq_lock;
bool g_exec_draining = false;  // protected by g_wq_lock
constexpr int kExecWake = -1;
bool exec_detached(const Worker* w) {
  return w && w->wake.load(std::memory_order_acquire) == kExecWake;
}
Worker* g_idle = nullptr;
constexpr int kMaxWorkers = 4096;
Worker* g_workers[kMaxWorkers];
int g_nworkers = 0;

// XNU's admission: constrained requests (neither overcommit nor event delivery) run on
// at most wq_max_constrained_threads (WORKQUEUE_MAXTHREADS / 8) threads, blocked ones
// included; the rest wait until one of those threads returns. Without the bound a work
// item that keeps re-queueing itself while others block starts a thread each time.
constexpr int kMaxConstrained = 64;
int g_constrained = 0;
unsigned g_narrow_calls = 0, g_narrow_yes = 0;
constexpr int kMaxPending = 1024;
Request g_pending[kMaxPending];
int g_npending = 0;

bool is_constrained(const Request& rq) {
  return !(rq.upcall_flags & (0x00010000 /*OVERCOMMIT*/ | kFlagKevent | kFlagWorkloop | kFlagManager));
}

// Work handed straight from one cooperative worker to another can circulate
// across threads. Measure re-requests per process, independently of thread
// reuse. Never postpone the first request or a kevent handoff.
struct CoopBurst {
  uint64_t last = 0;
  unsigned score = 0;
  uint64_t window = 0;
  unsigned chain = 0;
  bool sustained = false;
  uint64_t sustained_since = 0;
  // A short burst still gets the original 3 ms pacing. Only back off
  // once peer traffic has persisted for seconds. Keep the existing
  // per-call maximum, including any reservations by concurrent workers.
  unsigned interval(uint64_t now) const {
    const uint64_t elapsed = now - sustained_since;
    return elapsed >= 20000000000ull ? 12000000u :
           elapsed >= 5000000000ull ? 6000000u : 3000000u;
  }
  uint64_t next_slot = 0;
  unsigned kept = 0;
  // Only a service can become sustained. A busy LIFO pool may leave its
  // older workers untouched just long enough to retire and recreate them
  // on each burst. Keep a bounded reserve while the service is still hot.
  bool keep_warm(int count, uint64_t now) {
    if (!sustained || count > 10 || count < 2 || now - last >= 100000000) return false;
    ++kept;
    return true;
  }
  // A single service can ask its own workers to wake one another forever.
  // A normal incoming request must not pay for peer traffic or erase the
  // rate history of concurrent peer requests. Decay after a genuine lull.
  unsigned wait_ns(uint64_t now, bool peer, bool service, unsigned qos) {
    if (now-last > 100000000) {
      chain=0;
      next_slot=0;
      sustained_since=0;
      sustained=false;
    }
    if (!peer || qos>4) return 0;
    const auto base = admit_later(now) ? 500000u : 0u;
    if (!service) return base;
    if (!sustained) {
      if (!chain || now-window>2000000000) {
        window=now;
        chain=0;
      }
      sustained=++chain>=1024;
      if (sustained) sustained_since=now;
    }
    if (!sustained) return base;
    // Multiple workers can overlap individual sleeps. Bound the process
    // handoff rate too, without delaying an external/interactive wake.
    const uint64_t earliest = next_slot > now ? next_slot : now;
    const uint64_t ceiling = now + 12000000;
    const uint64_t reserved = earliest + interval(now);
    next_slot = reserved < ceiling ? reserved : ceiling;
    return unsigned(next_slot - now);
  }
  bool admit_later(uint64_t now) {
    const auto gap = now-last;
    last=now;
    if (gap>20000000) score=0;
    else if (gap<300000) { if (score<1024) ++score; }
    else if (gap>3000000 && score) --score;
    return score>=512;
  }
};
// Called under g_wq_lock. Only count assigned cooperative work; idle
// workers still carry the previous request. An in-flight peer can be
// waiting on the submitting worker to finish a libdispatch handoff.
template <class W>
static unsigned handoff_delay(CoopBurst& burst, unsigned delay, W* const* pool,
                              int count, uint32_t caller) {
  if (delay < 3000000 || !caller) return delay;
  for (int i=0; i<count; ++i) {
    const W& peer = *pool[i];
    if (!peer.active || peer.port == caller || !(peer.req.upcall_flags & 0x01000000)) continue;
    // A reserved slot was not consumed. Do not leave it as debt for
    // the next solitary worker, which retains the normal backoff.
    burst.next_slot = 0;
    // An already-running peer can be waiting for dispatch to finish
    // submitting. Avoid a timed sleep while that peer is spinning.
    return 0;
  }
  return delay;
}
CoopBurst g_coop;
thread_local bool g_serving_coop;
std::atomic<uint64_t> g_peer_activity{0};

// Only the six requested QoS bits are a class. A scheduler priority
// and an event-manager priority have a different representation.
static unsigned requested_qos(uint64_t priority) {
  if (priority & (0x20000000u | 0x02000000u)) return 0;
  return static_cast<unsigned>(__builtin_ffs(int((priority >> 8) & 0x3fu)));
}

// Query only, under g_wq_lock. The current request must not count
// against itself. Without host scheduler callbacks we use the scheduled
// constrained set as an estimate of runnable and recently busy workers.
// An idle worker's saved request is stale even if its priority is high.
template<class W>
static int narrow_at_qos(W* const* workers, int n, uint32_t port, unsigned qos, unsigned capacity) {
  if (!qos || qos > 6 || !capacity) return -1;
  bool valid = false;
  unsigned peers = 0;
  for (int i = 0; i < n; ++i) {
    const W& w = *workers[i];
    if (!w.active) continue;
    const uint32_t flags = w.req.upcall_flags;
    if (w.port == port) {
      if (flags & 0x00010000u) return -1;
      valid = true;
    } else if (w.constrained && (flags & 0xfffu) >= qos) {
      ++peers;
    }
  }
  return valid ? int(peers >= capacity) : -1;
}

uint32_t upcall_from_priority(uint64_t pp, bool cooperative) {
  const unsigned requested = requested_qos(pp);
  uint32_t qos = requested ? requested : 4;
  uint32_t f = 0x00040000 /*NEWSPI*/ | 0x00004000 /*PRIO_QOS*/ | (qos & 0xfff);
  if (pp & 0x80000000ull) f |= 0x00010000;  // OVERCOMMIT
  // The cooperative pool (Swift concurrency): the worker must come up marked as such,
  // or libdispatch drains the ordinary root queue of that QoS and the tasks never run.
  // WQOPS_QUEUE_REQTHREADS2 designates the cooperative pool even when
  // libpthread omits the cooperative priority bit.
  if (cooperative || (pp & 0x08000000ull)) f |= 0x01000000;
  return f;
}

// Registers for entering _pthread_wqthread on a worker's stack. For a KEVENT upcall the
// events go below the pthread_t, their message data below them (xnu's layout), and
// `changes` (from THREAD_KEVENT_RETURN) are applied first. Returns false when a KEVENT
// upcall finds nothing to deliver.
bool wq_regs(Worker& w, uint32_t flags, bool reuse, GuestRegs* out, uint64_t changes = 0,
             int nchanges = 0) {
  g_serving_coop = (flags & 0x01000000) != 0;
  uint64_t self = w.stack_base + kWqStackSize + vm::kPage + kPthreadTOffset;
  GuestRegs r{};
  r.pc = g_reg.wqthread;
  r.x[0] = self;
  r.x[1] = w.port;
  r.x[2] = w.stack_base + vm::kPage;  // stack bottom (above the guard)
  r.x[3] = 0;
  r.x[5] = 0;
  r.sp = self & ~15ull;
  if (flags & kFlagWorkloop) {
    uint64_t list = self - kKeventListLen * kKevSize;
    uint64_t data = list - kKeventDataSize - 16;
    uint64_t left = 0;
    uint64_t id = w.serving_wl ? w.serving_wl : w.req.wl_id;
    int n = kevent::workloop_collect(id, changes, nchanges, list, data, kKeventDataSize, &left,
                                     reuse && w.serving_wl == id, w.port, w.thread_key);
    if (n <= 0) {
      w.serving_wl = 0;
      return false;
    }
    w.serving_wl = id;
    r.x[3] = list;
    r.x[5] = static_cast<uint64_t>(n);
    r.sp = (data + left) & ~15ull;
  } else if (flags & kFlagKevent) {
    bool manager = flags & kFlagManager;
    uint64_t list = self - kKeventListLen * kKevSize;
    uint64_t data = list - kKeventDataSize;
    uint64_t left = 0;
    int n;
    if (manager) {
      // The event manager is exclusive: the thread that holds it
      // keeps it until a collection finds nothing; others deliver nothing.
      if (!w.manager) {
        bool expected = false;
        if (!g_manager_busy.compare_exchange_strong(expected, true)) {
          // The busy manager rescans when it finishes; this request is spent (left set,
          // it would swallow every later manager request).
          g_kevent_requested[1].store(false);
          return false;
        }
      }
      w.manager = true;
      g_kevent_requested[1].store(false);
      n = kevent::workq_collect(changes, nchanges, list, data, kKeventDataSize, &left, true);
      if (n <= 0) {
        w.manager = false;
        g_manager_busy.store(false);
        if (kevent::workq_pending(true)) kevent_request(true);
        return false;
      }
    } else {
      g_kevent_requested[0].store(false);
      n = kevent::workq_collect(changes, nchanges, list, data, kKeventDataSize, &left, false);
      if (kevent::workq_pending(false)) kevent_request(false);
      if (n <= 0) return false;
    }
    r.x[3] = list;
    r.x[5] = static_cast<uint64_t>(n);
    r.sp = (data + left) & ~15ull;
  } else if (nchanges) {
    kevent::workq_apply(changes, nchanges);
  }
  r.x[4] = flags | 0x00200000 /*TSD_BASE_SET*/ | (reuse ? 0x00020000 /*REUSE*/ : 0);
  r.x18 = self + g_reg.tsd_offset;
  *out = r;
  return true;
}

Worker* new_worker() {
  uint64_t size = kWqStackSize + vm::kPage + kPthreadTOffset + g_reg.pthread_size;
  uint64_t base = 0x170000000ull;
  if (g_nworkers >= kMaxWorkers) return nullptr;
  if (vm::map_anon(&base, size, 0, 1 /*ANYWHERE*/, 3) != 0) return nullptr;
  vm::protect(base, vm::kPage, 0);  // guard
  auto* w = new Worker;
  w->stack_base = base;
  w->port = ipc::thread_port_create(w->thread_key);
  if (!w->port) {
    vm::deallocate(base, size);
    delete w;
    return nullptr;
  }
  g_workers[g_nworkers++] = w;
  return w;
}

// Called with g_wq_lock held: hands the request to an idle worker or starts one.
bool start_worker(const Request& rq) {
  if (g_exec_draining) return false;
  bool constrained = is_constrained(rq);
  if (constrained && g_constrained >= kMaxConstrained) {
    if (g_npending < kMaxPending) g_pending[g_npending++] = rq;
    else logf("ikernel: workqueue: constrained request dropped (queue full)");
    return false;
  }
  if (!g_idle && g_nworkers >= kWorkqueueMaxThreads) {
    if (g_npending < kMaxPending) g_pending[g_npending++] = rq;
    return false;
  }
  if (constrained) ++g_constrained;
  if (Worker* w = g_idle) {
    g_idle = w->next_idle;
    w->next_idle = nullptr;
    w->constrained = constrained;
    w->active = true;
    w->req = rq;
    w->wake.store(1, std::memory_order_release);
    futex(&w->wake, FUTEX_WAKE_PRIVATE, 1);
    return true;
  }
  Worker* w = new_worker();
  if (!w) {
    if (constrained) --g_constrained;
    logf("ikernel: workqueue: no worker available");
    return false;
  }
  w->constrained = constrained;
  w->active = true;
  w->req = rq;
  if (int err = launch_thread(Start{{}, w->port, w->thread_key, rq.upcall_flags, w})) {
    // new_worker appended the last entry under g_wq_lock.
    g_workers[--g_nworkers] = nullptr;
    if (constrained) --g_constrained;
    ipc::thread_port_destroy(w->thread_key, w->port);
    vm::deallocate(w->stack_base, kWqStackSize + vm::kPage + kPthreadTOffset + g_reg.pthread_size);
    delete w;
    logf("ikernel: workqueue: thread failed %d", err);
    return false;
  }
  if (loader::macos_profile()) proc::publish_workqueue_count(g_nworkers);
  ILOG(kTrap, "  workq: new worker port %#x flags %#x", w->port, rq.upcall_flags);
  return true;
}

// All worker handoffs (including futex wakes) finish under g_wq_lock.
// A retiring worker must leave both lists before releasing this lock.
void remove_worker_locked(int index) {
  Worker* w = g_workers[index];
  if (!w->active) {
    Worker** link = &g_idle;
    while (*link && *link != w) link = &(*link)->next_idle;
    if (!*link) fatal("workqueue: missing idle worker");
    *link = w->next_idle;
  }
  if (w->constrained) --g_constrained;
  g_workers[index] = g_workers[--g_nworkers];
  g_workers[g_nworkers] = nullptr;
  if (loader::macos_profile()) proc::publish_workqueue_count(g_nworkers);
}

int runnable_pending_locked() {
  for (int i = 0; i < g_npending; ++i)
    if (g_constrained < kMaxConstrained || !is_constrained(g_pending[i])) return i;
  return -1;
}

void remove_pending_locked(int index) {
  for (int i = index + 1; i < g_npending; ++i) g_pending[i - 1] = g_pending[i];
  --g_npending;
}

// Never take the kevent lock under g_wq_lock. A manager may have
// suppressed new notifications while it was running, so rescan on release.
void release_delivery(Worker& w) {
  if (w.manager) {
    w.manager = false;
    g_manager_busy.store(false, std::memory_order_release);
    if (kevent::workq_pending(true)) kevent_request(true);
  }
  if (w.serving_wl) {
    kevent::workloop_retire(w.serving_wl, w.thread_key);
    w.serving_wl = 0;
  }
}

void retire_worker(uint64_t key) {
  if (!key) return;
  Worker* leaving = nullptr;
  {
    Hold h(g_wq_lock);
    for (int i = 0; i < g_nworkers; ++i) {
      if (g_workers[i]->thread_key != key) continue;
      leaving = g_workers[i];
      remove_worker_locked(i);
      // A direct termination bypasses park_until_request. Use this one
      // free slot for the oldest eligible request. Leave it queued if
      // the host cannot allocate a replacement yet.
      int index = runnable_pending_locked();
      if (index >= 0 && start_worker(g_pending[index])) remove_pending_locked(index);
      break;
    }
  }
  if (!leaving) return;  // ordinary pthread or already retired on idle timeout
  if (owned_worker == leaving) owned_worker = nullptr;
  release_delivery(*leaving);
  delete leaving;
}

Worker* worker_of(const ThreadHost& th) {
  Hold h(g_wq_lock);
  for (int i = 0; i < g_nworkers; ++i) {
    auto* w = g_workers[i];
    if (w->thread_key != th.thread_key) continue;
    w->port = th.thread_port;
    return w;
  }
  return nullptr;
}

// Hand cleanup back to libpthread, including TSD destructors and
// bsdthread_terminate. Even a worker with no first delivery needs setup.
void exit_worker(Worker* w, bool reuse, GuestRegs* r) {
  // The old pthread entry, TSD and stack no longer belong to this image.
  // The host exit path releases the detached record after the last wake.
  if (exec_detached(w)) finish_host_thread();
  if (owned_worker == w) owned_worker = nullptr;
  wq_regs(*w, 0x00040000 | 0x00004000 | 4, reuse, r);
  r->x[5] = UINT32_MAX;  // WORKQ_EXIT_THREAD_NKEVENT (-1)
  delete w;
}

// Return false only after removing the idle worker from both lists.
bool park_until_request(Worker* w) {
  if (exec_detached(w)) return false;
  release_delivery(*w);
  {
    Hold h(g_wq_lock);
    if (exec_detached(w)) return false;
    if (w->constrained) {
      --g_constrained;
      w->constrained = false;
    }
    // A waiting request this thread may run: take it instead of parking.
    if (int i = runnable_pending_locked(); i >= 0) {
      bool c = is_constrained(g_pending[i]);
      w->req = g_pending[i];
      remove_pending_locked(i);
      if (c) ++g_constrained;
      w->constrained = c;
      return true;
    }
    w->active = false;
    w->wake.store(0);
    w->next_idle = g_idle;
    g_idle = w;
  }
#if defined(__OHOS__)
  // Keep one worker warm through short gaps. Hundreds of otherwise dormant
  // desktop services should not each retain a worker for the entire boot.
  const timespec idle{2, 0};
  const auto* timeout = getenv("MINE_TEST_VIRTUAL_DISPLAY") ? &idle : nullptr;
#else
  const timespec* timeout = nullptr;
#endif
  unsigned lone_timeouts = 0;
  while (!w->wake.load(std::memory_order_acquire)) {
    if (futex(&w->wake, FUTEX_WAIT_PRIVATE, 0, timeout) != -1 || errno != ETIMEDOUT) continue;
    Hold h(g_wq_lock);
    // A concurrent handoff owns the worker even when the wait timed out.
    if (w->wake.load(std::memory_order_acquire)) return !exec_detached(w);
    // Never leave a pending handoff without a worker. A new request after
    // removal takes the same lock and creates a worker through start_worker.
    if (!g_idle || (!g_idle->next_idle && (g_npending || ++lone_timeouts < 3))) continue;
    if (g_coop.sustained) {
      timespec now{};
      if (!clock_gettime(CLOCK_MONOTONIC, &now) &&
          g_coop.keep_warm(g_nworkers, uint64_t(now.tv_sec) * 1000000000 + now.tv_nsec)) continue;
    }
    int i = 0;
    while (i < g_nworkers && g_workers[i] != w) ++i;
    if (i == g_nworkers) fatal("workqueue: unregistered idle worker");
    remove_worker_locked(i);
    return false;
  }
  return !exec_detached(w);
}

bool wq_start_regs(Worker* w, uint32_t flags, GuestRegs* r) {
  if (!flags) flags = w->req.upcall_flags;
  return wq_regs(*w, flags, false, r);
}

void restart(trap::Ctx& c, const GuestRegs& r) {
  if (exec_detached(owned_worker)) finish_host_thread();
  if (owned_worker) reset_worker_policy(*c.th,*owned_worker);
  auto& m = c.uc->uc_mcontext;
  for (int i = 0; i < 31; ++i) m.regs[i] = 0;
  for (int i = 0; i < 8; ++i) m.regs[i] = r.x[i];
  m.regs[18] = r.x18;
  m.sp = r.sp;
  m.pc = r.pc;
  c.th->tsd = r.x18;
  *reinterpret_cast<uint32_t*>(r.x18 + g_reg.mach_thread_self_offset) = c.th->thread_port;
}

// WQOPS_THREAD_RETURN / THREAD_KEVENT_RETURN: apply returned changes, deliver more
// events at once if there are some, else park until a request arrives and restart
// _pthread_wqthread with REUSE by rewriting the saved context.
void park_worker(trap::Ctx& c, uint64_t changes, int nchanges, bool kevent_thread, bool workloop = false) {
  // A reused host worker must not give its next dispatch item a private cwd.
  path::clear_thread_cwd();
  ipc::clear_worker_voucher(__atomic_load_n(&c.th->thread_key,__ATOMIC_ACQUIRE));
  if (loader::macos_profile()) mac_qos::reset(*c.th,0);
  Worker* w = worker_of(*c.th);
  if (exec_detached(owned_worker)) finish_host_thread();
  if (!w) fatal("workqueue: unknown worker %#x", c.th->thread_port);
  GuestRegs r;
  if (workloop) {
    // Same workloop again if it still has work (its changes applied first).
    if (wq_regs(*w, w->req.upcall_flags | kFlagWorkloop | kFlagKevent, true, &r, changes, nchanges)) {
      restart(c, r);
      return;
    }
    w->serving_wl = 0;
    while (true) {
      if (!park_until_request(w)) { exit_worker(w, true, &r); break; }
      if (wq_regs(*w, w->req.upcall_flags, true, &r)) break;
    }
    restart(c, r);
    return;
  }
  if (kevent_thread && wq_regs(*w, w->req.upcall_flags | kFlagKevent, true, &r, changes, nchanges)) {
    // more events of the same kind: deliver at once
    restart(c, r);
    return;
  }
  if (!kevent_thread && nchanges) {
    GuestRegs ignored;
    wq_regs(*w, 0, true, &ignored, changes, nchanges);
  }
  while (true) {
    if (!park_until_request(w)) { exit_worker(w, true, &r); break; }
    if (wq_regs(*w, w->req.upcall_flags, true, &r)) break;
  }
  restart(c, r);
}

}  // namespace

uint64_t cooperative_service_activity() {
  return g_peer_activity.load(std::memory_order_relaxed);
}

void workloop_request(uint64_t id, int32_t qos) {
  // Called with the kevent lock held; one request per idle workloop (it is marked as
  // being served when a thread collects it).
  const auto priority=qos_nice::decode_workq_request_qos(uint32_t(qos));
  const auto q=priority.upcall_qos;
  ILOG(kTrap, "  workq: workloop %#llx request qos %u", (unsigned long long)id, q);
  Hold h(g_wq_lock);
  Request rq{0x00040000 | 0x00004000 | q | kFlagKevent | kFlagWorkloop,id,priority.sched_qos};
  start_worker(rq);
}

static void reset_workers() {
  g_idle = nullptr;
  g_coop = {};
  g_peer_activity.store(0, std::memory_order_relaxed);
  g_serving_coop = false;
  g_nworkers = 0;
  if (loader::macos_profile()) proc::publish_workqueue_count(0);
  g_constrained = 0;
  g_narrow_calls = g_narrow_yes = 0;
  g_npending = 0;
  g_kevent_requested[0].store(false);
  g_kevent_requested[1].store(false);
  // The parent's event manager is absent from this new workqueue.
  // A stale busy flag would suppress every subsequent manager request.
  g_manager_busy.store(false);
}

void reset_after_fork() {
  new (&g_wq_lock) Lock();
  owned_worker = nullptr;
  g_exec_draining = false;
  reset_workers();
  threads_retired_reset();
}

void registered() {
  Hold h(g_wq_lock);
  g_exec_draining = false;
}

void discard_exec_worker() {
  if (!owned_worker) return;
  {
    // Never free the futex address while the exec thread can still use it.
    Hold h(g_wq_lock);
    if (!exec_detached(owned_worker)) return;
  }
  delete owned_worker;
  owned_worker = nullptr;
}

void kill_others() {
  if (loader::macos_profile()) {
    {
      Hold h(g_wq_lock);
      g_exec_draining = true;
      // The worker may still be starting, in a trap, or asleep in its
      // own futex. Hand its record back to that host thread. A real
      // fork has no peers and must never signal inherited workers.
      for (int i = 0; i < g_nworkers; ++i) {
        Worker* w = g_workers[i];
        g_workers[i] = nullptr;
        w->wake.store(kExecWake, std::memory_order_release);
        if (!w->active) futex(&w->wake, FUTEX_WAKE_PRIVATE, 1);
      }
      reset_workers();
    }
    discard_exec_worker();  // exec may itself be called from a worker
    retire_previous_image_threads();
    ipc::thread_ports_exec();
  }
  else {
    ILOG(kMissing, "execve: other threads of the old image are not stopped");
    reset_after_fork();
  }
}

void kevent_request(bool manager) {
  if (manager && g_manager_busy.load()) return;  // the busy manager collects on return
  if (g_kevent_requested[manager].load()) return;
  Hold h(g_wq_lock);
  if (g_exec_draining || g_kevent_requested[manager].exchange(true)) return;
  ILOG(kTrap, "  workq: kevent request%s", manager ? " (manager)" : "");
  // The manager thread carries no QoS; a kevent thread runs at default QoS (4).
  const int pending = g_npending;
  if (!start_worker(Request{manager ? (0x00040000 | kFlagKevent | kFlagManager)
                                     : (0x00040000 | 0x00004000 | 4 | kFlagKevent)}) &&
      pending == g_npending)
    g_kevent_requested[manager].store(false);
}

int spawn(const GuestRegs& r, uint32_t port) {
  uint64_t key = 0;
  if (ipc::kobject_of(port, &key, true) != mig::Kobj::kThread) return EINVAL;
  return launch_thread(Start{r, port, key});
}

// bsdthread_create(func, func_arg, stack, pthread, flags)
trap::Sys bsdthread_create(trap::Ctx& c, const uint64_t* a) {
  uint32_t flags = static_cast<uint32_t>(a[4]);
  const bool publish_port = loader::macos_profile();
  const bool suspended = publish_port && (flags & 0x20000000u);
  if (!(flags & 0x01000000)) return trap::Sys::fail(darwin::EINVAL_);  // PTHREAD_START_CUSTOM
  flags &= ~0x20000000u;                                               // SUSPENDED
  flags |= 0x10000000;                                                 // TSD_BASE_SET
  uint64_t key = 0;
  uint32_t port = ipc::thread_port_create(key);
  if (!port) return trap::Sys::fail(darwin::EAGAIN_);
  GuestRegs r{};
  r.pc = g_reg.thread_start;
  r.x[0] = a[3];  // pthread_t
  r.x[1] = port;
  r.x[2] = a[0];  // func
#if defined(__OHOS__) && defined(__aarch64__)
  // Darwin 26 libpthread in the arm64e cache uses an authenticated
  // pthread start routine. Plain arm64 clients supply a C function pointer.
  // Adapt only the matching, unsigned callback in the new pthread record.
  if (loader::arm64_application() && vm::range_in_guest(a[3], 0xa0)) {
    auto* routine = reinterpret_cast<uint64_t*>(a[3] + 0x90);
    const uint64_t fn = *routine;
    static std::atomic<unsigned> samples;
    if (samples.fetch_add(1, std::memory_order_relaxed) < 3)
      ILOG(kLoad, "macOS pthread pid %d exact %d plain %d argument %d", proc::self_pid(),
           fn == a[0], vm::in_guest(fn), routine[1] == a[1]);
    // Resolve the owner of the entry point, not just the process ABI.
    // Leave native library entries and unknown callbacks to libpthread.
    if (fn == a[0] && routine[1] == a[1] && loader::application_text(fn)) {
      uint64_t callback = fn;
      asm volatile(".arch_extension pauth\n paciza %0" : "+r"(callback));
      *routine = r.x[2] = callback;
    }
  }
#endif
  r.x[3] = a[1];  // arg
  r.x[4] = a[2];  // stack
  r.x[5] = flags;
  r.sp = a[2];
  r.x18 = a[3] + g_reg.tsd_offset;
  // The port is in the new thread's TSD before the call returns: pthread_join reads it
  // to tell a running thread from an exited one.
  auto* port_slot = reinterpret_cast<uint32_t*>(r.x18 + g_reg.mach_thread_self_offset);
  *port_slot = port;
  const uint32_t mask=c.th ? c.th->signals.mask : 0;
  if (launch_thread(Start{r,port,key,0,nullptr,suspended,publish_port,mask,mac_qos::initial(flags)})) {
    *port_slot = 0;
    ipc::thread_port_destroy(key, port);
    return trap::Sys::fail(darwin::EAGAIN_);
  }
  ILOG(kTrap, "  bsdthread_create: port %#x pthread %#llx sig %#llx flags %#x", port,
       (unsigned long long)a[3], (unsigned long long)*reinterpret_cast<uint64_t*>(a[3]), flags);
  return trap::Sys::ok(a[3]);
}

// bsdthread_terminate(stackaddr, size, kthport, sem)
trap::Sys bsdthread_terminate(trap::Ctx& c, const uint64_t* a) {
  if (a[0] && a[1]) vm::deallocate(a[0], a[1]);
  if (a[3]) ipc::semaphore_signal(static_cast<uint32_t>(a[3]), false);
  // The thread is gone: so is its port, and the right libpthread kept for it (a[2]) is
  // released, as XNU does here.
  if (c.th) {
    const auto key = __atomic_exchange_n(&c.th->thread_key, 0, __ATOMIC_ACQ_REL);
    retire_worker(key);
    ipc::thread_port_destroy(key, static_cast<uint32_t>(a[2]));
  }
  if (gettid() == getpid()) {
    // The main thread (dispatch_main): a host leader that exits turns the process into
    // a zombie in /proc while its threads run on. Park it instead.
    while (true) pause();
  }
  finish_host_thread();
}

// workq_kernreturn(options, item, affinity, prio)
trap::Sys workq_kernreturn(trap::Ctx& c, const uint64_t* a) {
  uint32_t op = static_cast<uint32_t>(a[0]);
  switch (op) {
    case 0x020:  // WQOPS_QUEUE_REQTHREADS(n = a[2], priority = a[3])
    case 0x030: {  // WQOPS_QUEUE_REQTHREADS2
      int n = static_cast<int>(a[2]);
      if (n <= 0 || n > 65535 || (loader::macos_profile() && !requested_qos(a[3])))
        return trap::Sys::fail(darwin::EINVAL_);
      const bool cooperative = op == 0x030;
      if (cooperative && n > 1) return trap::Sys::fail(darwin::ENOTSUP_);
      if (cooperative && (a[3] & 0x80000000ull)) return trap::Sys::fail(darwin::EINVAL_);
      Request rq{upcall_from_priority(a[3],cooperative),0,qos_nice::decode_workq_request_qos(a[3]).sched_qos};
#if defined(__OHOS__)
      if (cooperative && loader::macos_profile()) {
        const bool service = !strncmp(g_exe_path, "/usr/libexec/", 13) && !trap::has_terminal();
        unsigned ns;
        {
          Hold h(g_wq_lock);
          timespec now{};
          clock_gettime(CLOCK_MONOTONIC,&now);
          ns = g_coop.wait_ns(uint64_t(now.tv_sec)*1000000000+now.tv_nsec,
                              g_serving_coop,service,rq.upcall_flags & 0xfff);
          if (service && g_serving_coop) {
            static uint32_t requests, paced, overlap;
            if (ns >= 3000000) {
              ns = handoff_delay(g_coop, ns, g_workers, g_nworkers, c.th->thread_port);
              if (!ns) ++overlap;
              else { ++paced; g_peer_activity.store(g_coop.last, std::memory_order_relaxed); }

            }
            if (++requests >= 1024 && !(requests & (requests - 1)) && requests <= 524288)
              ILOG(kLoad, "macOS cooperative service %s qos %u requests %u paced %u workers %d overlap %u kept %u interval_us %u",
                   g_exe_path, rq.upcall_flags & 0xfff, requests, paced, g_nworkers, overlap, g_coop.kept,
                   g_coop.sustained ? g_coop.interval(g_coop.last) / 1000 : 0);
          }
        }
        if (ns) {
          const timespec delay{0,static_cast<long>(ns)};
          nanosleep(&delay,nullptr);
        }
      }
#endif
      Hold h(g_wq_lock);
      for (int i = 0; i < n; ++i) start_worker(rq);
      return trap::Sys::ok();
    }
    case 0x004:  // WQOPS_THREAD_RETURN: park; never returns to the caller
      park_worker(c, 0, 0, false);
      return trap::Sys::ok(c.x()[0], c.x()[1]);  // keeps the new x0/x1
    case 0x100:  // WQOPS_THREAD_WORKLOOP_RETURN(eventlist, nevents)
      park_worker(c, a[1], static_cast<int>(a[2]), false, true);
      return trap::Sys::ok(c.x()[0], c.x()[1]);
    case 0x040:  // WQOPS_THREAD_KEVENT_RETURN(eventlist, nevents)
      park_worker(c, a[1], static_cast<int>(a[2]), true);
      return trap::Sys::ok(c.x()[0], c.x()[1]);
    case 0x010:  // QUEUE_NEWSPISUPP
    case 0x080:  // SET_EVENT_MANAGER_PRIORITY
    case 0x400:  // SETUP_DISPATCH
      return trap::Sys::ok();
    case 0x200: { // WQOPS_SHOULD_NARROW, priority in arg2
      if (!loader::macos_profile()) return trap::Sys::ok(0);
      const auto qos = requested_qos(a[2]);
      if (!qos) return trap::Sys::fail(darwin::EINVAL_);
      static const unsigned capacity = [] {
        const long n = sysconf(_SC_NPROCESSORS_ONLN);
        return unsigned(n > 0 && n < kMaxConstrained ? n : kMaxConstrained);
      }();
      unsigned count, shrinks;
      int decision;
      {
        Hold h(g_wq_lock);
        decision = narrow_at_qos(g_workers, g_nworkers, c.th->thread_port, qos, capacity);
        if (decision < 0) return trap::Sys::fail(darwin::EINVAL_);
        count = ++g_narrow_calls;
        shrinks = g_narrow_yes += unsigned(decision);
      }
      if (count == 1 || (count >= 1024 && !(count & (count - 1))) || (decision && shrinks == 1))
        ILOG(kLoad, "macOS cooperative narrow %s calls %u yes %u capacity %u", g_exe_path,
             count, shrinks, capacity);
      return trap::Sys::ok(decision);
    }
    default:
      ILOG(kMissing, "workq_kernreturn op %#x", op);
      return trap::Sys::fail(darwin::ENOTSUP_);
  }
}

}  // namespace idroid::threads
