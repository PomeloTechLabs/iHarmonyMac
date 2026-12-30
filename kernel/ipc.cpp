// SPDX-License-Identifier: GPL-3.0-or-later

#include "signals.h"
#include "ipc.h"
#include "gen/mig_names.inc"

#include <cstdlib>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include "mac_pressure.h"
#include "mac_cancel.h"
#include "mac_host_memory.h"
#include "mac_idle_pageout.h"
#include "mac_host_devices.h"
#include "mac_boot.h"
#include "mac_reclaim.h"
#include "mac_exception.h"
#include "mac_drag.h"
#include "mac_ready_hooks.h"
#include "mac_fileport.h"
#if defined(MINE_MAC_FILEPORTS)
#include "mac_route.h"
#endif
#include "host_memory.h"
#if defined(MINE_DESKTOP_PROBE)
#include "mac_desktop_probe.h"
#endif
#if defined(MINE_ACCOUNT_WAITS)
#include "mac_account_wait.h"
#endif
#if defined(__OHOS__) && !defined(NDEBUG)
#include "mac_fault_trace.h"
#endif

#include <atomic>
#include <bit>
#include <climits>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>
#include <ctime>

#include "commpage.h"
#include "darwin.h"
#include "gpu.h"
#include "iosurface.h"
#include "iokit.h"
#include "loader.h"
#include "mac_inherited_text.h"
#include "lock.h"
#include "log.h"
#include "memobj.h"
#include "path.h"
#include "proc.h"
#include "shm.h"
#include "vm.h"
#include "mac_vm_read.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::ipc {
namespace {

// ---- shared tables ---------------------------------------------------------------------

enum class Kind : uint8_t { kNormal, kSet, kTimer, kKobj };

enum : uint8_t {  // right types carried by messages (as the receiver sees them)
  R_NONE = 0, R_RECEIVE = 16, R_SEND = 17, R_SEND_ONCE = 18,
};

constexpr uint32_t kDead = UINT32_MAX;

struct Desc {
  uint8_t type;      // 0 port, 1 OOL, 2 OOL ports, 3 OOL volatile, 4 guarded port
  uint8_t right;
  uint8_t copy, dealloc;
  uint32_t port;     // port id (0: null, kDead: dead)
  uint32_t count;
  uint32_t incarnation;  // in LP64 padding, for inline and guarded port rights
  uint64_t size;
  uint8_t* data;     // OOL bytes (shared arena)
  uint32_t* ports;   // OOL port IDs, followed by count incarnations in the same allocation
  uint32_t* versions() const { return ports + count; }
  uint8_t* rights;
  uint64_t guard_ctx;
  uint16_t guard_flags;
};

#if defined(__OHOS__) && !defined(NDEBUG)
// Set before any workers start. Forked senders inherit the session option.
bool g_drag_timing = false;
drag_meter::SenderLog g_sender_times;
thread_local drag_meter::LastCall last_worker_call;
// Measure the previous call on this worker, including receive-only
// calls and early returns. Sample clocks outside IpcHold. Avoid worker
// clock reads in normal sessions, idle periods and on the main thread.
struct WorkerCall {
  uint64_t epoch{}, start{};
  unsigned mode{};
  ~WorkerCall() {
    if (start) {
      const auto end=drag_meter::nanos(CLOCK_MONOTONIC);
      const auto cpu=drag_meter::nanos(CLOCK_THREAD_CPUTIME_ID);
      last_worker_call={epoch,start,end,cpu,mode};
    }
  }
};
#endif

struct Msg {
  Msg* next;
#if defined(__OHOS__) && !defined(NDEBUG)
  uint64_t enqueued_ns;
  // A kernel timer is never a local mach_msg send. Both use the same
  // debug word. A zero-filled message has neither timestamp.
  uint64_t self_enter_ns;
  uint64_t timing_ns;  // lock acquired if self_enter_ns, else timer lateness + 1
#endif
  uint32_t voucher_incarnation;
  uint32_t id;
  uint16_t voucher_port; // 65536 slots including null. No extra message bytes.
  uint8_t dest_right;
  bool complex;
  uint32_t reply_port;
  uint8_t reply_right;
  bool owns_dest_send;  // Ordinary COPY/MOVE/MAKE_SEND only. Timer messages are synthetic.
  // Internal origin only. Never copied from message bits, body or an app.
  bool lifecycle_notice;
  bool packed;  // In padding. Only the arena owns the trailing descriptors and body.
  uint32_t ndesc;
  Desc* descs;
  uint8_t* body;
  uint32_t body_len;
  int32_t sender_pid;
  uint32_t sender_pidversion;
  uint32_t sender_uid, sender_gid;  // effective, at send time
  uint32_t sender_ruid, sender_rgid;
  uint32_t sender_auid, sender_asid;
  uint32_t reply_incarnation;  // in LP64 tail padding
};

#if defined(__OHOS__) && !defined(NDEBUG)
// Keep the shared allocator's 128-byte class, including its block header.
static_assert(sizeof(Msg) <= 112);
#endif

// Match shm.cpp's Block and class_of for the small allocations below.
// LP64 Msg stays in the same 128-byte class with and without drag timing.
static_assert(sizeof(void*) == 8 && sizeof(Msg) <= 112 && sizeof(Msg) % alignof(Desc) == 0);
static constexpr size_t message_bucket(size_t bytes) {
  return bytes <= 16 ? 32 : std::bit_ceil(bytes + 16);
}

// tail is the wire size after the Mach header and optional descriptor count.
// Read each descriptor type only once, during copyin. Reserve for 12-byte
// descriptors but compare against the cheapest separate allocation (16-byte
// descriptors). Out-of-line data and port arrays always own their allocations.
static Msg* message_storage(uint32_t tail, uint32_t count = 0) {
  if (tail && count <= 4 && tail >= 12 * count && tail - 12 * count <= 512) {
    const size_t descriptors = sizeof(Desc) * count;
    const size_t least = tail > 16 * count ? tail - 16 * count : 0;
    const size_t separate = message_bucket(sizeof(Msg)) +
        (count ? message_bucket(descriptors) : 0) + (least ? message_bucket(least) : 0);
    const size_t bytes = sizeof(Msg) + descriptors + (tail - 12 * count);
    if (message_bucket(bytes) <= separate) {
      auto* m = static_cast<Msg*>(shm::alloc(bytes));
      m->packed = true;
      if (count) m->descs = reinterpret_cast<Desc*>(m + 1);
      if (tail > 12 * count) m->body = reinterpret_cast<uint8_t*>(m + 1) + descriptors;
      return m;
    }
  }
  return shm::make<Msg>();
}

// The number of successfully carried rights can be smaller than the
// descriptor capacity on error. Ownership never depends on that count.
static void free_message_block(Msg* m) {
  if (!m->packed) {
    if (m->descs) shm::free(m->descs);
    if (m->body) shm::free(m->body);
  }
  shm::free(m);
}

struct ExceptionAction;
constexpr uint32_t kDefaultQlimit=5, kMaxQlimit=1024;
struct Port {
  // Preserved atomically across LIFO port reuse: a thread waking from shm::wait(&seq)
  // may still touch seq/waiters after this slot is recycled.
  std::atomic<uint32_t> seq;      // bumped on every arrival (shared futex)
  std::atomic<uint32_t> waiters;  // receivers and semaphore waiters on &seq
  std::atomic<uint32_t> send_seq, send_waiters; // survive slot reuse as well
  bool used;
  bool alive;
  Kind kind;
  mig::Kobj kobj;
  uint32_t qlimit;
  uint64_t kobj_data;
  int32_t recv_task;    // task holding the receive right (-1: none, in transit or kernel)
  uint32_t receiver_epoch;  // protected by the IPC lock, fits before head on LP64
  Msg* head;
  Msg* tail;
  uint32_t count;
  uint32_t seqno;
  // Port sets. A port can be a member of several (CFRunLoop puts its wake-up port into
  // the set of every mode): `sets` lists them, and a set lists its `members`. Both lists
  // live in the shared arena and grow as needed.
  uint32_t* sets;
  uint32_t nsets, cap_sets;
  // A registry iterator is a kobject, never a set. Share the storage
  // without increasing the cost of every slot in the port table.
  // An eventlink is neither a port set nor a timer. Its count lives in
  // kobj_data. Keep the peer and thread incarnations in this same slot.
  union { uint32_t* members; int* io_items; uint64_t io_owner; ExceptionAction* thread_actions; uint64_t event_peer; };
  union { uint32_t nmembers; uint32_t io_count; uint32_t thread_voucher; uint32_t event_generation; };
  union { uint32_t cap_members; uint32_t io_cursor; uint32_t voucher_version; uint32_t event_mode; };
  int32_t srights;
  uint32_t mscount;
  uint32_t ns_notify;
  uint32_t once_head;  // list of installed send-once names, in LP64 padding
  uint64_t context;
  int32_t hook_task;          // task whose kevent watches this port (-1: none)
  uint32_t incarnation;       // unchanged on MOVE_RECEIVE, in LP64 padding
  uint64_t hook_cookie;
  bool hook_posted;           // it is in that task's ring, not yet taken out by the watcher
#if defined(MINE_ACCOUNT_WAITS)
  uint16_t account_job;       // launchd service category, in LP64 padding
#endif
  union { uint64_t deadline; uint64_t event_thread; };
  bool armed;
  uint32_t pd_version, ns_version;
  uint32_t pd_notify;  // MACH_NOTIFY_PORT_DESTROYED: where the receive right goes when it would die
  int32_t owner_task;  // kernel objects that are a task's (its threads, its semaphores): that
                       // task; they end with it. -1: none
  uint32_t owner_prev, owner_next;  // intrusive list on owner_task's owned_head
  uint32_t possible_armed;
  // Tasks currently holding a rev(t)[id] entry for this port. Most ports have 1-2 holders,
  // so kill_port() touches only those instead of scanning all task_hi rev tables.
  static constexpr uint8_t kInlineRefTasks = 8;
  int16_t ref_tasks[kInlineRefTasks];
  uint8_t nref_tasks;
  bool ref_overflow;
};

struct Entry {
  bool used, recv, pset;
  bool linked_once:1;
  uint8_t possible:2; // 0 none, 1 arm on timed out send, 2 waiting for space
  uint32_t port;
  uint32_t send_urefs;
  uint32_t sonce;
  uint32_t dead_urefs;
  // A standalone reply name uses these words for the life of its links.
  // Its optional dead-name subscription is stored separately in the task.
  union { uint32_t dn_notify = 0; uint32_t once_prev; };
  // The notification's generation is only live until port death.
  union { uint32_t was_port = 0; uint32_t once_next; uint32_t dn_version; };
};

constexpr uint32_t kMaxPorts = 1u << 16;
constexpr uint32_t kMaxNames = 1u << 16;
constexpr int kRing = 1024;

enum class MapState : uint8_t { kIdle, kQueued, kMapping, kDone };

struct RemoteMap {
  MapState state;
  uint64_t sender;
  uint32_t object_port;
  uint64_t addr, size, mask, offset;
  bool copy;
  int prot, max_prot, result;
};

struct RegisteredPort {
  uint32_t id, incarnation;
  // Called under the IPC lock. A receiver can move without replacing
  // the port. Its slot is also reusable after the port has died.
  uint32_t live(const Port* ports) const {
    if (!id || id == kDead) return 0;
    const auto& p = ports[id];
    return p.used && p.alive && p.incarnation == incarnation ? id : 0;
  }
};

// One task owns one send right per selected exception. Task port
// discovery and inheritance are independent of host signal delivery.
struct ExceptionAction {
  RegisteredPort right;
  uint32_t behavior, flavor;
};
constexpr unsigned kExceptionTypes=14;  // arm/exception.h, including unused slot 0
struct OnceNotice {
  OnceNotice* next;
  uint32_t index;
  RegisteredPort target;
};
struct Task {
  OnceNotice* reply_notices[16];
  ExceptionAction actions[kExceptionTypes];
  bool memory_listener;
  std::atomic<uint8_t> local_pressure;
  pressure::Pending memory_pending;
  bool used;
  int32_t pid;
  uint64_t identity;            // task slot and creation serial, independent of PID reuse
  uint64_t reclaim_addr, reclaim_size; // guest addresses, copied under the IPC lock
  uint32_t task_port;           // port id of its task port
  uint32_t name_port;           // allocated on first request for a task name right
  RegisteredPort special[16];  // special ports (a send right each)
  RegisteredPort registered[3];       // mach_ports_register / PSPA_REGISTERED_PORTS
  uint32_t name_next;
  uint32_t name_hi;             // one past highest name index ever allocated in this task
  std::atomic<uint32_t> events; // kevent notifications for this task (shared futex)
  std::atomic<uint32_t> waiters; // watch_main threads currently sleeping on &events
  bool ipc_watch_ready;
  bool reap_clients;
  std::atomic<bool> network_listener;
  bool network_pending;
#if defined(MINE_ACCOUNT_WAITS)
  uint8_t account_role;
#endif
  RemoteMap remote_map;
  std::atomic<uint32_t> map_changed;
  uint32_t ring[kRing];         // ports whose watcher must be told (by port id), each once
  uint32_t ring_head, ring_tail;
  bool ring_overflow;           // one did not fit: the watcher looks at every port it watches
  uint32_t owned;               // ports with owner_task == this task
  uint32_t owned_head;          // head of intrusive doubly-linked list of owned ports
};

// OSNotificationHeader64 followed by IOServiceInterestContent64, packed
// as in XNU and iDroid's battery service. Only the registrar supplies refs.
struct __attribute__((packed)) BatteryEvent {
  uint32_t size, type;
  uint64_t refs[8];
  uint32_t message;
  uint64_t argument;
};
static_assert(sizeof(BatteryEvent)==84);
struct BatteryInterest {
  RegisteredPort notifier, wake, service;
  BatteryEvent event;
  Msg* queued;
  uint32_t state;
  bool active;
};

#if defined(MINE_ACCOUNT_WAITS)
// Per-process send history. A collision loses a sample, never matches a
// different receive right. Keep no message IDs, contents or pointers.
struct AccountTransfer {
  RegisteredPort moved, carrier;
  uint32_t epoch;
  bool matches(uint32_t id, const Port& p) const {
    return moved.id==id && moved.incarnation==p.incarnation && epoch==p.receiver_epoch;
  }
};
struct AccountRoute {
  uint32_t reply, incarnation, epoch, sequence;
  unsigned target;
  RegisteredPort destination;
  AccountTransfer transfer;
  bool matches(uint32_t id, const Port& p) const {
    return reply==id && incarnation==p.incarnation && epoch==p.receiver_epoch && sequence==p.seqno;
  }
};
AccountRoute account_routes[64]{};
struct AccountWait {
  std::atomic<uint64_t> ticket;
  uint64_t owner, start, next;
  AccountRoute route;
};
#endif

struct Ipc {
  shm::Lock lock;
  // Only the original process owns the pressure channel. Interactive
  // descendants need fresh state after fork, including channel loss.
  std::atomic<uint32_t> host_pressure{0};
  std::atomic<uint64_t> guest_pressure{0};
  std::atomic<bool> trim_active{false};
  std::atomic<uint8_t> pte_pressure{0};
  std::atomic<uint64_t> pte_baseline_kib{0};
  std::atomic<uint64_t> pte_current_kib{0};
  std::atomic<uint32_t> pte_trim_gen{0};
  std::atomic<uint64_t> pte_trim_last_ns{0};
  idle_pageout::Gate idle_gate;
  std::atomic<uint64_t> hold_until{0}, tight_until{0}, volatile_advised{0};
  std::atomic<uint32_t> reclaim_registrations{0}, reclaim_slots{0}, reclaim_errors{0};
  std::atomic<uint64_t> reclaim_bytes{0}, reclaim_resident{0}, reclaim_unknown{0};
  std::atomic<uint32_t> owner_site;  // line of the IPC critical section on long waits
  uint32_t port_hi;             // one past highest port id ever allocated (1..kMaxPorts)
  uint32_t port_free_head;      // FIFO ring head of recycled port ids
  uint32_t port_free_tail;      // FIFO ring tail of recycled port ids
  uint32_t task_hi;             // one past highest task slot ever allocated
  uint64_t next_task_serial;
  uint32_t host_port, host_priv_port, clock_port, calendar_clock_port, processor_set_port;
  RegisteredPort host_special[64];  // host special ports set by launchd
  ExceptionAction host_actions[kExceptionTypes];  // guest host only
  BatteryInterest batteries[16];
  uint32_t port_free_q[kMaxPorts];  // O(1) FIFO reuse
  Port ports[kMaxPorts];
  Task tasks[kMaxTasks];
  pane_dependency::Binding pane_bindings[pane_dependency::Count][4];
  pane_dependency::Binding calendar_request;
  pane_dependency::CalendarActivity calendar_activity;
#if defined(MINE_ACCOUNT_WAITS)
  uint64_t wait_serial;
  AccountWait account_waits[32];
  AccountTransfer account_transfers[256];
  bool service_registered;
#endif
};

Ipc* g;                // shared
Entry* g_names_all;    // shared low indices, followed by each task's tail
uint16_t* g_rev_all;   // [kMaxTasks][kMaxPorts]: port id -> name index of its send/receive entry
int g_task = -1;       // this process's task

// Collects futex words to wake AFTER g->lock is released so SYS_futex(FUTEX_WAKE) never
// runs inside the global critical section and woken threads don't convoy onto g->lock.
struct WakeBatch {
  static constexpr int kMax = 32;
  struct Item { std::atomic<uint32_t>* addr; bool all; };
  Item items[kMax];
  int n = 0;
  void push(std::atomic<uint32_t>* w, bool all = true) {
    for (int i = 0; i < n; ++i) {
      if (items[i].addr == w) {
        if (all) items[i].all = true;
        return;
      }
    }
    if (n < kMax) items[n++] = {w, all};
    else if (all) shm::futex_wake_all(w);
    else shm::futex_wake_one(w);
  }
  void flush() {
    for (int i = 0; i < n; ++i) {
      if (items[i].all) shm::futex_wake_all(items[i].addr);
      else shm::futex_wake_one(items[i].addr);
    }
    n = 0;
  }
};
thread_local WakeBatch* g_wakes = nullptr;

// Collects IOSurface ids whose last send right vanished so iosurface::port_gone (which may
// invoke blocking GPU RPCs or fallocate) runs after g->lock is released.
struct GoneSurfaces {
  static constexpr int kInline = 16;
  uint32_t ids[kInline];
  int n = 0;
  std::vector<uint32_t> extra;
  void push(uint32_t id) {
    if (n < kInline) ids[n++] = id;
    else extra.push_back(id);
  }
  void flush() {
    for (int i = 0; i < n; ++i) iosurface::port_gone(ids[i]);
    for (uint32_t id : extra) iosurface::port_gone(id);
    n = 0;
    extra.clear();
  }
};
thread_local GoneSurfaces* g_gone_surfaces = nullptr;

struct IpcHold {
  WakeBatch batch;
  GoneSurfaces surfaces;
  IpcHold(uint32_t site = __builtin_LINE()) {
    g->lock.lock(&g->owner_site);
    g->owner_site.store(site, std::memory_order_relaxed);
    g_wakes = &batch;
    g_gone_surfaces = &surfaces;
  }
  ~IpcHold() {
    g_wakes = nullptr;
    g_gone_surfaces = nullptr;
    g->lock.unlock();
    batch.flush();
    surfaces.flush();
  }
  IpcHold(const IpcHold&) = delete;
  IpcHold& operator=(const IpcHold&) = delete;
};

// A task often touches the first few names in many other tasks. Keep
// those ranges together rather than one page-table leaf per peer.
// Entries have stable addresses for the lifetime of the shared arena.
static_assert(sizeof(Entry) == 28);
static_assert(kMaxNames - 1 <= UINT16_MAX);
struct NameTable {
  static constexpr uint32_t common = 512;
  static_assert(common < kMaxNames);
  Entry* low;
  Entry* tail;
  Entry& operator[](uint32_t index) const {
    return index < common ? low[index] : tail[index-common];
  }
  void clear(uint32_t count) const {
    shm::zero(low, sizeof(Entry) * (count < common ? count : common));
    if (count > common) shm::zero(tail, sizeof(Entry) * (count-common));
  }
};
NameTable names(int t) {
  const size_t k = static_cast<size_t>(t);
  constexpr auto n = NameTable::common;
  return {g_names_all + k*n, g_names_all + size_t(kMaxTasks)*n + k*(kMaxNames-n)};
}
uint16_t* rev(int t) { return g_rev_all + static_cast<size_t>(t) * kMaxPorts; }

// All operations hold the IPC lock. A send-once name is deliberately
// absent from rev(), since the same task can own many for a single port.
// Keep a per-port list without allocating or scanning task name tables.
static_assert(kMaxNames == 65536 && kMaxTasks <= 65536);
static Entry& once_entry(uint32_t key) {
  return names(int(key >> 16))[key & 65535u];
}
static void link_once(Port& port, int task, uint32_t index) {
  const uint32_t key = (uint32_t(task) << 16) | index;
  auto& e = once_entry(key);
  e.linked_once = true;
  e.once_prev = 0;
  e.once_next = port.once_head;
  if (port.once_head) once_entry(port.once_head).once_prev = key;
  port.once_head = key;
}
static void unlink_once(Port& port, Entry& e) {
  if (e.once_prev) once_entry(e.once_prev).once_next = e.once_next;
  else port.once_head = e.once_next;
  if (e.once_next) once_entry(e.once_next).once_prev = e.once_prev;
  e.linked_once = false;
  e.dn_notify = 0;
  e.was_port = 0;
}
// Only subscribed standalone reply rights pay for this storage. Do not
// enlarge the 28-byte Entry in every task's 65536-element name space.
static RegisteredPort notice_for(int t, uint32_t idx, const Entry& e) {
  if (!e.linked_once) return {e.dn_notify,e.dn_version};
  for (auto* n=g->tasks[t].reply_notices[idx&15]; n; n=n->next)
    if (n->index==idx) return n->target;
  return {};
}
static void set_notice(int t, uint32_t idx, Entry& e, RegisteredPort target) {
  if (e.possible==2) --g->ports[e.port].possible_armed;
  e.possible=0;
  if (!e.linked_once) {
    e.dn_notify=target.id;
    e.dn_version=target.incarnation;
    return;
  }
  auto** link=&g->tasks[t].reply_notices[idx&15];
  while (*link && (*link)->index!=idx) link=&(*link)->next;
  if (target.id) {
    if (!*link) {
      *link=shm::make<OnceNotice>();
      (*link)->index=idx;
    }
    (*link)->target=target;
  } else if (*link) {
    auto* old=*link;
    *link=old->next;
    shm::free(old);
  }
}
void notify(uint32_t notify_port, uint32_t msgid, uint32_t value);
uint32_t name_of(uint32_t index);
static void retire_once(Port& port, uint32_t id) {
  while (port.once_head) {
    const int t=int(port.once_head>>16);
    const uint32_t idx=port.once_head&65535u;
    auto& e = once_entry(port.once_head);
    const auto dn=notice_for(t,idx,e);
    if (dn.id) set_notice(t,idx,e,{});
    unlink_once(port,e);
    e.dead_urefs = e.sonce + (dn.id!=0);
    e.sonce = 0;
    e.was_port = id;
    e.port = kDead;
    if (dn.id) notify(dn.live(g->ports),72,name_of(idx));
  }
}

void note_rev_task(Port& p, int t) {
  if (p.ref_overflow) return;
  for (uint8_t i = 0; i < p.nref_tasks; ++i)
    if (p.ref_tasks[i] == t) return;
  if (p.nref_tasks < Port::kInlineRefTasks) {
    p.ref_tasks[p.nref_tasks++] = static_cast<int16_t>(t);
  } else {
    p.ref_overflow = true;
  }
}

void remove_rev_task(Port& p, int t) {
  if (p.ref_overflow) return;
  for (uint8_t i = 0; i < p.nref_tasks; ++i) {
    if (p.ref_tasks[i] == t) {
      p.ref_tasks[i] = p.ref_tasks[--p.nref_tasks];
      return;
    }
  }
}

void set_rev(int t, uint32_t id, uint32_t idx) {
  rev(t)[id] = static_cast<uint16_t>(idx);
  note_rev_task(g->ports[id], t);
}

void clear_rev(int t, uint32_t id, uint32_t expected_idx) {
  if (id && id != kDead && rev(t)[id] == expected_idx) {
    rev(t)[id] = 0;
    if (g->ports[id].used) remove_rev_task(g->ports[id], t);
  }
}

uint32_t name_of(uint32_t index) { return (index << 8) | 3; }
uint32_t index_of(uint32_t name) { return name >> 8; }

Entry* entry_in(int t, uint32_t name) {
  if (!name || name == kDead || (name & 0xFF) != 3) return nullptr;
  uint32_t i = index_of(name);
  return i < kMaxNames && names(t)[i].used ? &names(t)[i] : nullptr;
}
Entry* entry(uint32_t name) { return entry_in(g_task, name); }

void free_port(uint32_t id) {
  Port& p = g->ports[id];
  if (!p.used) return;
  p.used = false;
  g->port_free_q[g->port_free_tail] = id;
  g->port_free_tail = (g->port_free_tail + 1) & (kMaxPorts - 1);
}

uint32_t try_alloc_port(Kind kind) {
  uint32_t id = 0;
  if (g->port_hi < kMaxPorts) {
    id = g->port_hi++;
  } else if (g->port_free_head != g->port_free_tail) {
    id = g->port_free_q[g->port_free_head];
    g->port_free_head = (g->port_free_head + 1) & (kMaxPorts - 1);
  }
  if (id) {
    Port& p = g->ports[id];
    // Reset all non-atomic fields while leaving seq and waiters intact.
    const uint32_t next_epoch = p.receiver_epoch + 1;
    const uint32_t next_incarnation = p.incarnation + 1;
    memset(reinterpret_cast<uint8_t*>(&p) + offsetof(Port, used), 0, sizeof(Port) - offsetof(Port, used));
    p.receiver_epoch = next_epoch;
    p.incarnation = next_incarnation;
    p.seq.fetch_add(1, std::memory_order_release);
    p.used = true;
    p.alive = true;
    p.kind = kind;
    p.qlimit=kDefaultQlimit;
    p.recv_task = -1;
    p.hook_task = -1;
    p.owner_task = -1;
    return id;
  }
  return 0;
}

uint32_t alloc_port(Kind kind) {
  if (const uint32_t id = try_alloc_port(kind)) return id;
  // Who holds the table: ports by kind and kernel-object type, and those nobody can name.
  uint32_t by[4][16] = {}, orphans = 0;
  for (uint32_t pid = 1; pid < kMaxPorts; ++pid) {
    const Port& p = g->ports[pid];
    if (!p.used) continue;
    by[static_cast<int>(p.kind) & 3][static_cast<int>(p.kobj) & 15]++;
    if (p.srights == 0 && p.recv_task < 0) ++orphans;
  }
  for (int k = 0; k < 4; ++k)
    for (int o = 0; o < 16; ++o)
      if (by[k][o]) logf("ikernel: ports kind %d kobj %d: %u", k, o, by[k][o]);
  logf("ikernel: ports without a receiver or send rights: %u", orphans);
  fatal("ipc: out of ports");
}

uint32_t try_alloc_name_in(int t, uint32_t want = 0) {
  const auto tbl = names(t);
  Task& tk = g->tasks[t];
  if (want) {
    uint32_t idx = index_of(want);
    tbl[idx] = {};
    tbl[idx].used = true;
    if (idx + 1 > tk.name_hi) tk.name_hi = idx + 1;
    return want;
  }
  for (uint32_t n = 0; n < kMaxNames; ++n) {
    uint32_t i = tk.name_next++;
    if (tk.name_next >= kMaxNames) tk.name_next = 0x10;
    if (i < 0x10) continue;
    if (!tbl[i].used) {
      tbl[i] = {};
      tbl[i].used = true;
      if (i + 1 > tk.name_hi) tk.name_hi = i + 1;
      return name_of(i);
    }
  }
  return 0;
}

uint32_t alloc_name_in(int t, uint32_t want = 0) {
  if (const uint32_t name = try_alloc_name_in(t, want)) return name;
  fatal("ipc: out of names");
}

void owner_link(int t, uint32_t id) {
  Task& tk = g->tasks[t];
  Port& p = g->ports[id];
  p.owner_task = t;
  p.owner_prev = 0;
  p.owner_next = tk.owned_head;
  if (tk.owned_head) g->ports[tk.owned_head].owner_prev = id;
  tk.owned_head = id;
  tk.owned++;
}

void owner_unlink(uint32_t id) {
  Port& p = g->ports[id];
  int t = p.owner_task;
  if (t < 0) return;
  Task& tk = g->tasks[t];
  if (p.owner_prev) g->ports[p.owner_prev].owner_next = p.owner_next;
  else if (tk.owned_head == id) tk.owned_head = p.owner_next;
  if (p.owner_next) g->ports[p.owner_next].owner_prev = p.owner_prev;
  p.owner_prev = 0;
  p.owner_next = 0;
  p.owner_task = -1;
  if (tk.owned) tk.owned--;
}

// Carried port identities are snapped and resolved under the IPC lock.
// A dead destination can be reallocated while a reply, descriptor or
// notification is still pending. Moving a live receiver preserves its
// incarnation. Never insert or dispose a right against a later lifetime.
static uint32_t port_version(uint32_t id) {
  return id && id != kDead ? g->ports[id].incarnation : 0;
}
static uint32_t carried_port(uint32_t id, uint32_t version) {
  if (!id || id == kDead) return id;
  const auto& p = g->ports[id];
  return p.used && p.alive && p.incarnation == version ? id : kDead;
}

static void wake_senders(Port& p) {
  if (!p.send_waiters.load(std::memory_order_relaxed)) return;
  p.send_seq.fetch_add(1,std::memory_order_release);
  if (g_wakes) g_wakes->push(&p.send_seq);
  else shm::futex_wake_all(&p.send_seq);
}

static RegisteredPort detach_name(int t, uint32_t idx, Entry& e) {
  const auto dn=notice_for(t,idx,e);
  if (dn.id) set_notice(t,idx,e,{});
  if (e.port && e.port!=kDead && !e.linked_once) wake_senders(g->ports[e.port]);
  if (e.linked_once) {
    unlink_once(g->ports[e.port],e);
  }
  clear_rev(t,e.port,idx);
  e={};
  return dn;
}
void free_name_in(int t, uint32_t name) {
  if (auto* e=entry_in(t,name)) {
    const auto dn=detach_name(t,index_of(name),*e);
    if (dn.id) notify(dn.live(g->ports),65 /* MACH_NOTIFY_PORT_DELETED */,name);
  }
}
void free_name(uint32_t name) { free_name_in(g_task, name); }

void signal_task(Task& t) {
  t.events.fetch_add(1, std::memory_order_release);
  if (t.waiters.load(std::memory_order_relaxed) > 0) {
    if (g_wakes) g_wakes->push(&t.events);
    else shm::futex_wake_all(&t.events);
  }
}

void post_hook(Port& p, uint32_t id) {
  if (p.hook_task < 0) return;
  Task& t = g->tasks[p.hook_task];
  // A port is in the ring once however many messages arrive before the watcher runs (a
  // busy system keeps it waiting), and what does not fit is not forgotten: a message
  // whose arrival nobody hears of stays in its port for good.
  if (!p.hook_posted) {
    uint32_t next = (t.ring_tail + 1) % kRing;
    if (next != t.ring_head) {
      t.ring[t.ring_tail] = id;
      t.ring_tail = next;
      p.hook_posted = true;
    } else {
      t.ring_overflow = true;
    }
  }
  signal_task(t);
}

void wake(uint32_t id, bool all = true) {
  Port& p = g->ports[id];
  p.seq.fetch_add(1, std::memory_order_release);
  if (p.waiters.load(std::memory_order_relaxed) > 0) {
    if (g_wakes) g_wakes->push(&p.seq, all);
    else if (all) shm::futex_wake_all(&p.seq);
    else shm::futex_wake_one(&p.seq);
  }
  post_hook(p, id);
}

// Lists of port ids in the shared arena (a port's sets, a set's members).
void list_add(uint32_t*& list, uint32_t& n, uint32_t& cap, uint32_t v) {
  if (n == cap) {
    uint32_t grown_cap = cap ? cap * 2 : 4;
    uint32_t* grown = shm::make<uint32_t>(grown_cap);
    if (n) memcpy(grown, list, n * sizeof(uint32_t));
    if (list) shm::free(list);
    list = grown;
    cap = grown_cap;
  }
  list[n++] = v;
}

bool list_remove(uint32_t* list, uint32_t& n, uint32_t v) {
  for (uint32_t i = 0; i < n; ++i)
    if (list[i] == v) { list[i] = list[--n]; return true; }
  return false;
}

void list_free(uint32_t*& list, uint32_t& n, uint32_t& cap) {
  if (list) shm::free(list);
  list = nullptr;
  n = cap = 0;
}

bool in_set(const Port& p, uint32_t set_id) {
  for (uint32_t i = 0; i < p.nsets; ++i)
    if (p.sets[i] == set_id) return true;
  return false;
}

// Port `id` leaves every set it is a member of.
void leave_sets(uint32_t id) {
  Port& p = g->ports[id];
  for (uint32_t i = 0; i < p.nsets; ++i) {
    Port& s = g->ports[p.sets[i]];
    list_remove(s.members, s.nmembers, id);
  }
  list_free(p.sets, p.nsets, p.cap_sets);
}

// Receiver-local state ends on both MOVE_RECEIVE and port recovery.
// Keep the queue and any outstanding notification requests with the port.
void detach_receiver(uint32_t id) {
  auto& p = g->ports[id];
  wake_senders(p);
  leave_sets(id);
  p.recv_task = -1;
  p.hook_task = -1;
  p.hook_posted = false;
  p.mscount = 0;
  p.seqno = 0;
  p.context = 0;
  // A direct receiver can still be asleep when the right is transferred
  // or returned to a recovery port. Invalidate even a same-task round trip.
  ++p.receiver_epoch;
  if (p.waiters.load(std::memory_order_relaxed)) wake(id);
}

// A port set ends: its members are members of it no longer, its slot is free.
void destroy_set(uint32_t set_id, bool wake_self = true) {
  Port& s = g->ports[set_id];
  if (!s.used) return;
  for (uint32_t i = 0; i < s.nmembers; ++i) {
    Port& m = g->ports[s.members[i]];
    list_remove(m.sets, m.nsets, set_id);
  }
  list_free(s.members, s.nmembers, s.cap_members);
  s.alive = false;
  s.recv_task = -1;
  s.hook_task = -1;
  if (wake_self) wake(set_id);
  else s.seq.fetch_add(1, std::memory_order_release);
  free_port(set_id);
}

void destroy_msg(Msg* m);
void enqueue(uint32_t port_id, Msg* m);

// Only guest-kernel lifecycle paths may use this allocation. Mach sends
// from an application use copyin_msg, regardless of the message number.
static Msg* lifecycle_message(uint32_t id, uint32_t destination_right, uint32_t body = 0) {
  Msg* m = message_storage(body);
  m->body_len = body;
  if (body && !m->packed) m->body = static_cast<uint8_t*>(shm::alloc(body));
  m->lifecycle_notice = true;
  m->id = id;
  m->dest_right = destination_right;
  return m;
}

// A notification from the kernel: header + NDR + one u32 (mscount / name).
void notify(uint32_t notify_port, uint32_t msgid, uint32_t value) {
  if (!notify_port || notify_port == kDead || !g->ports[notify_port].used ||
      !g->ports[notify_port].alive) return;
  Msg* m = lifecycle_message(msgid, R_SEND_ONCE, 12);
  static const uint8_t kNdr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
  memcpy(m->body, kNdr, 8);
  memcpy(m->body + 8, &value, 4);
  enqueue(notify_port, m);
}

// Subscriptions share the dead-name slot. Detach before delivering the
// one-shot notification (the destination can be this very port).
static void fire_possible(int t, uint32_t idx, Entry& e) {
  const auto n=notice_for(t,idx,e);
  set_notice(t,idx,e,{});
  notify(n.live(g->ports),66,name_of(idx));
}

static void queue_space(uint32_t id) {
  auto& p=g->ports[id];
  if (!p.alive || p.count>=p.qlimit) return;
  wake_senders(p);
  if (!p.possible_armed) return;
  auto check=[&](int t, uint32_t idx) {
    if (!idx || !g->tasks[t].used) return;
    auto& e=names(t)[idx];
    if (e.used && e.port==id && e.possible==2) fire_possible(t,idx,e);
  };
  const unsigned tasks=p.ref_overflow ? g->task_hi : p.nref_tasks;
  for (unsigned i=0;i<tasks && p.possible_armed;++i) {
    const int t=p.ref_overflow ? int(i) : p.ref_tasks[i];
    check(t,rev(t)[id]);
  }
  for (auto key=p.once_head;key && p.possible_armed;key=once_entry(key).once_next)
    check(int(key>>16),key&65535u);
}

void kill_port(uint32_t id, bool wake_self = true);

// Kernel objects that exist only as the handle a task holds (the kernel keeps no id of
// its own to them): the port goes with its last send right.
#if defined(MINE_MAC_FILEPORTS)
struct Fileports : mac_fileport::Pool<128> {
  // SCM_RIGHTS preserves the open file, not its Darwin socket family.
  // Keep only the original inode with the queued right. Never classify
  // a received descriptor by its sender's process-local slot number.
  uint64_t route_ids[128]{};
  uint64_t put(int fd) {
    const auto route = mac_route::identity(fd);
    const auto token = Pool::put(fd);
    if (token) route_ids[token & 255] = route;
    return token;
  }
  int get(uint64_t token,int target=-1) const {
    const int fd = target<0 ? Pool::get(token) : Pool::receive_at(token,target);
    if (fd < 0) return fd;
    const auto route = route_ids[token & 255];
    if (route) {
      const auto key = macpipe::identity(fd);
      if (!key.socket() || key.inode != route) {
        close(fd);
        errno = EBADF;
        return -1;
      }
    }
    mac_route::install(fd, route);
    return fd;
  }
  void drop(uint64_t token) {
    Pool::drop(token);
    const auto i = token & 255;
    if (i < capacity && !tokens[i]) route_ids[i] = 0;
  }
#if defined(MINE_DESKTOP_PROBE)
  unsigned peak, attempts, failures;
  unsigned by_error[129];
#endif
};
Fileports* fileports;
#endif

bool handle_object(mig::Kobj k) {
#if defined(MINE_MAC_FILEPORTS)
  if (k==mig::Kobj::kFileport) return true;
#endif
  return k == mig::Kobj::kIoObject || k == mig::Kobj::kIoIterator || k == mig::Kobj::kIoConnect ||
         k == mig::Kobj::kIoInterest ||
         k == mig::Kobj::kIoMain || k == mig::Kobj::kMemEntry || k == mig::Kobj::kIoSurface ||
         k == mig::Kobj::kVoucher || k == mig::Kobj::kAuditSession || k == mig::Kobj::kTaskIdentityToken ||
         k == mig::Kobj::kTaskStats || k == mig::Kobj::kEventlink;
}

// Both directions must still identify the original pair. A reused port
// slot must never accept the previous endpoint's signal or teardown.
static uint64_t event_key(uint32_t id) {
  return (uint64_t(g->ports[id].incarnation) << 32) | id;
}
static Port* event_peer(const Port& p) {
  const auto id = uint32_t(p.event_peer);
  if (!id || id >= kMaxPorts || event_key(id) != p.event_peer) return nullptr;
  Port& q = g->ports[id];
  return q.used && q.alive && q.kind == Kind::kKobj && q.kobj == mig::Kobj::kEventlink &&
         q.event_peer == event_key(uint32_t(&p - g->ports)) ? &q : nullptr;
}
static void unlink_event(Port& p) {
  if (!p.event_peer) return;
  if (auto* peer = event_peer(p)) {
    peer->event_peer = 0;
    wake(uint32_t(peer - g->ports));
  }
  p.event_peer = 0;
  wake(uint32_t(&p - g->ports));
}

void drop_send(uint32_t id, uint32_t count=1) {
  if (!id || id == kDead || !count) return;
  Port& p = g->ports[id];
  if (int64_t(p.srights)>count) {
    p.srights-=int32_t(count);
  } else {
    p.srights = 0;
    if (p.ns_notify) {
      uint32_t n = carried_port(p.ns_notify,p.ns_version);
      p.ns_notify = 0;
      notify(n, 70 /*MACH_NOTIFY_NO_SENDERS*/, p.mscount);
    }
    if (p.used && p.kind == Kind::kKobj && handle_object(p.kobj)) {
#if defined(MINE_MAC_FILEPORTS)
      if (p.kobj==mig::Kobj::kFileport && p.alive) fileports->drop(p.kobj_data);
#endif
      if (p.kobj == mig::Kobj::kMemEntry && p.alive) memobj::port_gone(p.kobj_data);
      if (p.kobj == mig::Kobj::kIoSurface && p.alive) {
        uint32_t sid = static_cast<uint32_t>(p.kobj_data);
        if (g_gone_surfaces) g_gone_surfaces->push(sid);
        else iosurface::port_gone(sid);
      }
      // A shared event's port of the GPU's: its name goes with it.
      if (p.kobj == mig::Kobj::kIoConnect && p.alive && (p.kobj_data & gpu::kEventPortTag))
        gpu::event_port_gone(p.kobj_data & ~gpu::kEventPortTag);
      kill_port(id);
    }
  }
}

// A send-once right destroyed unused: its port gets MACH_NOTIFY_SEND_ONCE (a bare
// header), which ends a sync wait for a reply that will never come.
void notify_send_once(uint32_t id) {
  if (!id || id == kDead || !g->ports[id].used || !g->ports[id].alive) return;
  Msg* m = lifecycle_message(71, R_SEND_ONCE);
  m->body_len = 0;
  m->body = nullptr;
  enqueue(id, m);
}

void release_right(uint32_t id, uint8_t right) {
  if (!id || id == kDead) return;
  if (right == R_SEND) drop_send(id);
  else if (right == R_RECEIVE) kill_port(id);
  else if (right == R_SEND_ONCE) notify_send_once(id);
}

// A queued notification carries a weak reference until copyout. Holding
// a send right here would prevent the last client release from cancelling it.
static BatteryInterest* take_battery_event(const Msg* m) {
  if (!m->lifecycle_notice || m->id!=53 || !m->reply_port || m->reply_right) return nullptr;
  const auto id=carried_port(m->reply_port,m->reply_incarnation);
  if (id==kDead || g->ports[id].kobj!=mig::Kobj::kIoInterest) return nullptr;
  auto& b=g->batteries[g->ports[id].kobj_data];
  if (b.queued!=m) return nullptr;
  b.queued=nullptr;
  return &b;
}

void destroy_msg(Msg* m) {
  if (!m) return;
  take_battery_event(m);
  if (m->voucher_port) drop_send(carried_port(m->voucher_port,m->voucher_incarnation));
  release_right(carried_port(m->reply_port, m->reply_incarnation), m->reply_right);
  for (uint32_t i = 0; i < m->ndesc; ++i) {
    Desc& d = m->descs[i];
    if (d.type == 0 || d.type == 4) release_right(carried_port(d.port, d.incarnation), d.right);
    shm::free(d.data);
    if (d.ports) {
      for (uint32_t k = 0; k < d.count; ++k)
        release_right(carried_port(d.ports[k], d.versions()[k]), d.rights[k]);
      shm::free(d.ports);
      shm::free(d.rights);
    }
  }
  free_message_block(m);
}

// Do not dump IOKit method reply payloads even in a trap trace.
static bool trace_payload(const Msg& m) {
  return m.sender_pid != 0 || (m.id != 2965 && m.id != 2966);
}

void enqueue(uint32_t id, Msg* m) {
  Port& p = g->ports[id];
  if (!p.alive) {
    destroy_msg(m);
    return;
  }
  ILOG(kTrap, "  enqueue id %u -> port %u (recv task %d, hook task %d, in %u sets, queued %u)", m->id, id,
       p.recv_task, p.hook_task, p.nsets, p.count);
  if (log_on(Log::kTrap) && trace_payload(*m) && m->body && m->body_len) {
    // Readable strings in the message (XPC keys and values, service names).
    char out[4200];
    int n = 0;
    uint32_t run = 0;
    constexpr char kSetupSpringboard[] = "SetupAssistantSpringboard";
    const bool setup_launch = loader::macos_profile() &&
        memmem(m->body, m->body_len, kSetupSpringboard, sizeof kSetupSpringboard - 1);
    constexpr char kPasswordChange[] = "ODRecordChangePassword";
    const bool password_change =
        memmem(m->body, m->body_len, kPasswordChange, sizeof kPasswordChange - 1);
    const int kStop = password_change ? 0 : getenv("IDROID_LONG_STRINGS") || setup_launch ? 4100 : 180;
    if (password_change) logf("    OpenDirectory password change request (body omitted)");
    if (password_change && loader::macos_profile() && p.recv_task >= 0) {
      pthread_t sampler;
      const auto receiver = g->tasks[p.recv_task].pid;
      if (create_host_thread(&sampler, nullptr, [](void* arg) -> void* {
            sleep(3);
            proc::sample_directory_service(static_cast<int32_t>(reinterpret_cast<intptr_t>(arg)));
            return nullptr;
          }, reinterpret_cast<void*>(static_cast<intptr_t>(receiver))) == 0) {
        pthread_detach(sampler);
      }
    }
    for (uint32_t i = 0; i < m->body_len && n < kStop; ++i) {
      uint8_t ch = m->body[i];
      bool pr = ch >= 0x20 && ch < 0x7f;
      if (pr) ++run;
      if (!pr || i + 1 == m->body_len) {
        uint32_t end = pr ? i + 1 : i;
        if (run >= 5) {
          uint32_t len = run < 60 ? run : 60;
          n += snprintf(out + n, sizeof out - n, "%s%.*s", n ? "|" : "", static_cast<int>(len),
                        reinterpret_cast<const char*>(m->body + end - run));
          // An XPC dictionary key followed by an integer value (int64 0x3000, uint64
          // 0x4000): show the value, error codes travel this way.
          uint32_t v = (end + 4) & ~3u, type = 0;
          if (v + 12 <= m->body_len) memcpy(&type, m->body + v, 4);
          if ((type == 0x3000 || type == 0x4000) && n < kStop) {
            int64_t val;
            memcpy(&val, m->body + v + 4, 8);
            n += snprintf(out + n, sizeof out - n, "=%lld", static_cast<long long>(val));
          }
        }
        run = 0;
      }
    }
    if (n) logf("    strings: %s", out);
  }
  if (log_on(Log::kLoad) && (!loader::macos_profile() || log_on(Log::kMissing) || log_on(Log::kTrap))) {
    for (uint32_t i = 0; i < m->ndesc; ++i)
      if ((m->descs[i].type == 0 || m->descs[i].type == 4) && m->descs[i].right == R_RECEIVE)
        logf("ipc: msg id %#x from pid %d carries receive right of port %u to port %u (recv task %d, kind %d)",
             m->id, m->sender_pid, m->descs[i].port, id, p.recv_task, static_cast<int>(p.kind));
  }
#if defined(__OHOS__) && !defined(NDEBUG)
  // A message can arrive via a port set, whose waiters are on another port.
  m->enqueued_ns = g_drag_timing && (p.nsets || p.waiters.load(std::memory_order_relaxed))
      ? drag_meter::nanos(CLOCK_MONOTONIC) : 0;
#endif
  m->next = nullptr;
  if (p.tail) p.tail->next = m;
  else p.head = m;
  p.tail = m;
  ++p.count;
  if ((p.count == 64 || p.count == 512) && log_on(Log::kMissing)) {
    int32_t rp = p.recv_task >= 0 && g->tasks[p.recv_task].used ? g->tasks[p.recv_task].pid : -1;
    logf("ikernel: port %u backlog %u (receiver pid %d task %d, hook task %d, in %u sets, last id %#x)", id, p.count, rp,
         p.recv_task, p.hook_task, p.nsets, m->id);
  }
  wake(id);
  for (uint32_t i = 0; i < p.nsets; ++i) wake(p.sets[i]);
}

// The receive right is gone: queued messages are destroyed, names holding send rights
// in every task become dead names (with dead-name notifications where requested).
void kill_port(uint32_t id, bool wake_self) {
  Port& p = g->ports[id];
  if (!p.used || !p.alive) return;
  if (p.owner_task >= 0) owner_unlink(id);
  if (log_on(Log::kMissing) && p.srights > 1 && !p.pd_notify && p.recv_task >= 0) {
    logf("ikernel: port %u dies with %d send rights (receiver pid %d)", id, p.srights,
         g->tasks[p.recv_task].pid);
    if (p.srights > 20) {
      // Who destroys a widely used port: the host call chain (llvm-addr2line on ikernel).
      uint64_t fp = reinterpret_cast<uint64_t>(__builtin_frame_address(0));
      for (int i = 0; i < 8 && fp; ++i) {
        uint64_t f[2];
        memcpy(f, reinterpret_cast<void*>(fp), 16);
        logf("  kill_port caller %d %#llx", i, (unsigned long long)f[1]);
        if (f[0] <= fp) break;
        fp = f[0];
      }
    }
  }
  if (p.pd_notify) {
    // Port-destroyed request: the port lives on, its receive right travels to the notify
    // port in a MACH_NOTIFY_PORT_DESTROYED message (XPC recovers its connection this way).
    uint32_t n = carried_port(p.pd_notify,p.pd_version);
    p.pd_notify = 0;
    if (n != id && n != kDead) {
      detach_receiver(id);
      Msg* m = lifecycle_message(69, R_SEND_ONCE);
      m->complex = true;
      m->ndesc = 1;
      m->descs = shm::make<Desc>(1);
      m->descs[0].type = 0;
      m->descs[0].right = R_RECEIVE;
      m->descs[0].port = id;
      m->descs[0].incarnation = port_version(id);
      m->body_len = 0;
      m->body = nullptr;
      enqueue(n, m);
      return;
    }
  }
  if (p.kind == Kind::kKobj && p.kobj == mig::Kobj::kEventlink) unlink_event(p);
  p.alive = false;
  p.recv_task = -1;
  wake_senders(p);
  const RegisteredPort unused_ns{p.ns_notify,p.ns_version};
  p.ns_notify=0;
  if (p.kind==Kind::kKobj && p.kobj==mig::Kobj::kThread && p.thread_voucher) {
    drop_send(carried_port(p.thread_voucher,p.voucher_version));
    p.thread_voucher=0;
  }
  if (p.kind == Kind::kKobj && p.kobj == mig::Kobj::kThread && p.thread_actions) {
    auto* table = p.thread_actions;
    p.thread_actions = nullptr;
    for (unsigned i=1; i<kExceptionTypes; ++i) drop_send(table[i].right.live(g->ports));
    shm::free(table);
  }
  if (p.kind==Kind::kKobj && p.kobj==mig::Kobj::kIoInterest) {
    auto& b=g->batteries[p.kobj_data];
    if (const auto dest=b.wake.live(g->ports)) {
      auto& target=g->ports[dest];
      // Remove at most one unread callback, leaving unrelated messages in place.
      if (b.queued) {
        Msg* prev=nullptr;
        for (auto* msg=target.head;msg;prev=msg,msg=msg->next) {
          if (msg!=b.queued) continue;
          (prev ? prev->next : target.head)=msg->next;
          if (target.tail==msg) target.tail=prev;
          --target.count;
          queue_space(dest);
          destroy_msg(msg);
          break;
        }
      }
      drop_send(dest);
    }
    if (const auto service=b.service.live(g->ports)) drop_send(service);
    b={};
  }
  if (p.kind == Kind::kKobj && p.kobj == mig::Kobj::kIoIterator) {
    shm::free(p.io_items);
    p.io_items = nullptr;
    p.io_cursor = p.io_count = 0;
  }
  if (p.kind == Kind::kKobj && p.kobj == mig::Kobj::kIoConnect &&
      !(p.kobj_data & gpu::kEventPortTag)) {
    // No process-local work under the IPC lock or on behalf of a
    // different task. Coalesce releases and ignore recycled task slots.
    const auto slot = static_cast<uint32_t>(p.io_owner);
    if (slot < kMaxTasks) {
      auto& owner = g->tasks[slot];
      if (owner.used && owner.identity == p.io_owner && !owner.reap_clients) {
        owner.reap_clients = true;
        if (owner.ipc_watch_ready) signal_task(owner);
      }
    }
  }
  // A successful receive-right handoff returned above. Only actual
  // port death invalidates outstanding installed reply names.
  while (Msg* m = p.head) {
    p.head = m->next;
    destroy_msg(m);
  }
  p.tail = nullptr;
  p.count = 0;
  leave_sets(id);
  notify_send_once(unused_ns.live(g->ports));
  retire_once(p,id);
  auto kill_in_task = [&](uint32_t t) {
    if (!g->tasks[t].used) return;
    uint32_t idx = rev(t)[id];
    // Standalone reply names have already been retired. Handle only
    // coalesced rights here, including local MAKE_SEND_ONCE references.
    if (!idx) return;
    Entry& e = names(t)[idx];
    if (!e.used || e.port != id || e.recv) return;
    uint32_t refs = e.send_urefs + e.sonce;
    if (!refs) return;
    e.dead_urefs = refs;
    e.send_urefs = 0;
    e.sonce = 0;
    const uint32_t notice = e.dn_notify ? carried_port(e.dn_notify,e.dn_version) : 0;
    e.dn_notify = 0;
    e.possible = 0;
    e.was_port = id;
    e.port = kDead;
    rev(t)[id] = 0;
    if (notice) {
      // The notification holds a reference of its own on the dead name (XNU's
      // ipc_right_check): its receiver deallocates the name once for it.
      e.dead_urefs++;
      if (notice!=kDead) notify(notice, 72 /*MACH_NOTIFY_DEAD_NAME*/, name_of(idx));
    }
  };
  if (p.ref_overflow) {
    for (uint32_t t = 0; t < g->task_hi; ++t) kill_in_task(t);
  } else {
    int16_t snap[Port::kInlineRefTasks];
    uint8_t n = p.nref_tasks;
    for (uint8_t i = 0; i < n; ++i) snap[i] = p.ref_tasks[i];
    for (uint8_t i = 0; i < n; ++i) kill_in_task(static_cast<uint32_t>(snap[i]));
  }
  if (wake_self) wake(id);
  else p.seq.fetch_add(1, std::memory_order_release);
  free_port(id);
}

// This process's timer ports, by id: the timer thread looks at these and not at the whole
// port table, which it would walk with the lock held at every arming (a run loop arms
// its timer at every turn; the table is megabytes). Under g->lock. A port that ended, or
// that is another's by now, leaves the list when the thread next meets it. Past the
// array's end the thread walks the table as before.
constexpr uint32_t kTimerList = 256;
uint32_t g_timers[kTimerList];
uint32_t g_ntimers = 0;
bool g_timers_all = false;

// Inserts a right to port `id` into task t; returns the name.
uint32_t insert_in(int t, uint32_t id, uint8_t right) {
  if (!id) return 0;
  if (id == kDead || !g->ports[id].alive) return kDead;
  Port& p = g->ports[id];
  if (right == R_SEND_ONCE) {
    const uint32_t n = try_alloc_name_in(t);
    if (!n) {
      release_right(id, right);
      return kDead;
    }
    Entry* e = entry_in(t, n);
    e->port = id;
    e->sonce = 1;
    link_once(p,t,index_of(n));
    return n;
  }
  uint32_t idx = rev(t)[id];
  uint32_t n = idx ? name_of(idx) : 0;
  if (!n || !entry_in(t, n) || entry_in(t, n)->port != id) {
    n = try_alloc_name_in(t);
    if (!n) {
      release_right(id, right);
      return kDead;
    }
    entry_in(t, n)->port = id;
    set_rev(t, id, index_of(n));
  }
  Entry* e = entry_in(t, n);
  if (right == R_SEND) e->send_urefs++;
  else if (right == R_RECEIVE) {
    e->recv = true;
    p.recv_task = t;
    if (p.kind == Kind::kTimer && t == g_task) {
      if (g_ntimers < kTimerList) g_timers[g_ntimers++] = id;
      else g_timers_all = true;
    }
    if (!loader::macos_profile() || log_on(Log::kMissing) || log_on(Log::kTrap))
      ILOG(kLoad, "ipc: receive right of port %u arrives in task %d (pid %d) as %#x (queued %u)", id, t,
           g->tasks[t].pid, n, p.count);
  }
  return n;
}
uint32_t insert(uint32_t id, uint8_t right) { return insert_in(g_task, id, right); }

uint8_t result_type(uint32_t disposition) {
  switch (disposition) {
    case 16: return R_RECEIVE;
    case 18: case 21: return R_SEND_ONCE;
    default: return R_SEND;
  }
}

// Takes a right out of this task's space for a message.
bool copyin(uint32_t name, uint32_t disposition, uint32_t* id_out, uint8_t* right_out) {
  *id_out = 0;
  *right_out = R_NONE;
  if (!name) return true;
  if (name == kDead) { *id_out = kDead; return true; }
  Entry* e = entry(name);
  if (!e) return false;
  if (e->dead_urefs) {
    *id_out = kDead;
    if (disposition == 17 || disposition == 18) { if (--e->dead_urefs == 0) free_name(name); }
    return true;
  }
  uint32_t id = e->port;
  Port& p = g->ports[id];
  switch (disposition) {
    case 16:  // MOVE_RECEIVE
      if (!e->recv) return false;
      e->recv = false;
      if (!loader::macos_profile() || log_on(Log::kMissing) || log_on(Log::kTrap))
        ILOG(kLoad, "ipc: receive right of port %u leaves task %d (name %#x)", id, p.recv_task, name);
      detach_receiver(id);
      if (!e->send_urefs && !e->sonce) free_name(name);
      *right_out = R_RECEIVE;
      break;
    case 17:  // MOVE_SEND
      if (!e->send_urefs) return false;
      if (--e->send_urefs == 0 && !e->recv && !e->sonce) free_name(name);
      else if (!e->send_urefs) wake_senders(p);
      *right_out = R_SEND;
      break;
    case 18:  // MOVE_SEND_ONCE
      if (!e->sonce) return false;
      if (--e->sonce == 0 && !e->recv && !e->send_urefs) free_name(name);
      *right_out = R_SEND_ONCE;
      break;
    case 19:  // COPY_SEND
      if (!e->send_urefs && p.kind != Kind::kKobj) return false;
      p.srights++;
      *right_out = R_SEND;
      break;
    case 20:  // MAKE_SEND
      if (!e->recv && p.kind != Kind::kKobj) return false;
      p.srights++;
      p.mscount++;
      *right_out = R_SEND;
      break;
    case 21:  // MAKE_SEND_ONCE
      if (!e->recv && p.kind != Kind::kKobj) return false;
      *right_out = R_SEND_ONCE;
      break;
    default:
      return false;
  }
  *id_out = id;
  return true;
}

uint32_t trailer_size(uint64_t options) {
  static const uint32_t kSizes[8] = {8, 12, 20, 52, 60, 68, 68, 68};
  return kSizes[(options >> 24) & 7];
}

uint32_t desc_size(uint8_t type) { return type == 0 ? 12 : 16; }

uint32_t msg_size(const Msg* m) {
  uint32_t s = 24 + m->body_len;
  if (m->complex) {
    s += 4;
    for (uint32_t i = 0; i < m->ndesc; ++i) s += desc_size(m->descs[i].type);
  }
  return s;
}

// Destination send rights are borrowed by the queued message. Unlike
// descriptor and reply rights they are consumed, never inserted into the
// receiver's name space. All calls below are under the IPC lock.
void bind_destination(Msg* m, uint8_t right) {
  m->owns_dest_send = right == R_SEND;
  m->dest_right = right == R_RECEIVE ? R_SEND : right;
}

void release_destination(uint32_t id, bool owned) {
  if (owned && g->ports[id].used && g->ports[id].alive) drop_send(id);
}

#if defined(__OHOS__) && !defined(NDEBUG)
// Per-process history serialized by the IPC lock. A collision may
// evict a record but cannot alias a different port or lifetime.
struct ReplyRoute {
  uint64_t owner, target;
  uint32_t generation, reply, epoch, sequence, message, right, destination, dest_epoch;
  int task, pid;
  bool kernel;
  const char* lookup{};
};
struct Delivery {
  uint64_t owner;
  uint32_t generation, port, epoch, sequence, message, right;
  int sender;
  bool notice;
};
// A request to a port whose receive right is in transit has no
// recipient yet. Keep a separate record for the envelope carrying
// that receive right, never a pointer to the queued message.
struct Transfer {
  uint64_t owner;
  uint32_t generation, port, epoch, destination, dest_epoch, message;
  uint64_t handshake_us{};
};
static Transfer transfers[256]{};
static ReplyRoute routes[256]{};
static Delivery deliveries[256]{};
// Debug only, in the caller under the IPC lock. Recognize only exact
// MachServices from the firmware's launchd plists. Never log a request,
// a caller-supplied string, an unknown label or out-of-line data.
struct LookupResult {
  uint64_t owner;
  uint32_t generation, port, incarnation;
  const char* service;
};
static LookupResult lookups[256]{};
static const char* lookup_candidate(const Msg& m) {
  if (!m.body || !m.body_len || m.body_len>1024) return nullptr;
  static constexpr const char* names[]={
    "com.apple.cache_delete", "com.apple.cache_delete.public",
    "com.apple.devicecheckd", "com.apple.mobileactivationd", "com.apple.findmymacd",
    "com.apple.adid", "com.apple.campo", "com.apple.xpc.amsaccountsd",
    "com.apple.amsprivateidentifiers", "com.apple.askpermissiond",
    "com.apple.CryptoTokenKit.AuthenticationHintsProvider",
    "com.apple.PlatformSSO.daemon-xpc", "com.apple.siri.uaf.subscription.service"
  };
  const char* candidate=nullptr;
  for (auto name:names) {
    auto n=strlen(name)+1;
    auto* p=static_cast<const uint8_t*>(memmem(m.body,m.body_len,name,n));
    if (!p || (p!=m.body && p[-1])) continue;
    if (candidate) return nullptr;
    candidate=name;
  }
  return candidate;
}
static void record_delivery(uint32_t port, const Msg& m) {
  const unsigned generation = trap::startup_generation();
  if (!generation) return;
  const auto& p = g->ports[port];
  const auto& r=routes[port%256];
  if (m.sender_pid==1 && m.ndesc==1 && r.lookup && r.pid==1 &&
      r.owner==g->tasks[g_task].identity && r.generation==generation &&
      r.reply==port && r.epoch==p.receiver_epoch && r.sequence==p.seqno) {
    const auto& d=m.descs[0];
    if ((d.type==0 || d.type==4) && d.right==R_SEND && d.port && d.port<kMaxPorts &&
        g->ports[d.port].used && d.incarnation==g->ports[d.port].incarnation)
      lookups[d.port%256]={r.owner,generation,d.port,d.incarnation,r.lookup};
  }
  deliveries[port%256] = {g->tasks[g_task].identity, generation, port, p.receiver_epoch,
                          p.seqno, m.id, m.dest_right, m.sender_pid, m.lifecycle_notice};
}
static ReplyRoute* record_route(unsigned generation, uint32_t id, uint32_t message,
                         uint32_t reply, uint32_t right, bool kernel = false) {
  if (!reply || reply >= kMaxPorts || g->ports[reply].recv_task != g_task ||
      (right != R_SEND_ONCE && right != R_SEND)) return nullptr;
  const auto& dest = g->ports[id];
  const auto& p = g->ports[reply];
  const int task = kernel ? -1 : dest.recv_task;
  const bool known = task >= 0 && task < kMaxTasks && g->tasks[task].used;
  routes[reply%256] = {g->tasks[g_task].identity, known ? g->tasks[task].identity : 0,
      generation, reply, p.receiver_epoch, p.seqno, message, right, id, dest.receiver_epoch,
      known ? task : -1, known ? g->tasks[task].pid : 0, kernel};
  return &routes[reply%256];
}
static void record_request(uint32_t id, const Msg& m) {
  const unsigned generation = trap::startup_generation();
  if (!generation) return;
  auto note=[&](uint32_t port, uint32_t right) {
    auto* route=record_route(generation,id,m.id,port,right);
    if (route && route->pid==1) route->lookup=lookup_candidate(m);
  };
  note(m.reply_port,m.reply_right);
  for (unsigned i=0; i<m.ndesc && i<16; ++i) {
    const auto& d = m.descs[i];
    if (d.type != 0 && d.type != 4) continue;
    if (d.right == R_SEND_ONCE) note(d.port,d.right);
    if (d.right == R_RECEIVE && d.port && d.port < kMaxPorts) {
      // Timestamp only transfers to PID 1, for comparison with launchd's
      // wall-clock log. This clock never participates in scheduling.
      const int peer=g->ports[id].recv_task;
      timespec ts{};
      if (peer>=0 && peer<kMaxTasks && g->tasks[peer].used && g->tasks[peer].pid==1)
        clock_gettime(CLOCK_REALTIME,&ts);
      transfers[d.port%256] = {g->tasks[g_task].identity,generation,d.port,
          g->ports[d.port].receiver_epoch,id,g->ports[id].receiver_epoch,m.id,
          uint64_t(ts.tv_sec)*1000000ull+ts.tv_nsec/1000};
    }
  }
}
static void inspect_history(WaitPort& result, uint32_t id, unsigned generation) {
  const auto& root = g->ports[id];
  const auto owner = g->tasks[g_task].identity;
  result.kind = unsigned(root.kind);
  const auto& d = deliveries[id%256];
  if (d.generation == generation && d.owner == owner && d.port == id &&
      d.epoch == root.receiver_epoch && d.sequence+1 == root.seqno) {
    result.delivery = true;
    result.sender = d.sender;
    result.last_id = d.message;
    result.last_seq = d.sequence;
    result.last_right = d.right;
    result.notice = d.notice;
  }
  // Include forwarded rights even if the initial target was unknown.
  // Only installed names are counted. Messages still in transit are separate.
  unsigned scanned = 0;
  for (auto key = root.once_head; key; key = once_entry(key).once_next) {
    if (++scanned > 64) { result.truncated = true; break; }
    const int t = int(key >> 16);
    if (t == g_task) ++result.local_once;
    else {
      ++result.remote_once;
      if (!result.holder) result.holder = g->tasks[t].pid;
    }
  }
  const auto& r = routes[id%256];
  if (r.generation != generation || r.owner != owner || r.reply != id ||
      r.epoch != root.receiver_epoch) return;
  result.request = true;
  result.target = r.pid;
  result.kernel = r.kernel;
  result.message = r.message;
  result.seq_at_send = r.sequence;
  result.disposition = r.right;
  if (r.task >= 0) {
    const auto& peer = g->tasks[r.task];
    result.alive = peer.used && peer.identity == r.target;
  }
  const auto& dest = g->ports[r.destination];
  if (!dest.used || dest.receiver_epoch != r.dest_epoch || r.kernel) return;
  result.destination_valid = true;
  result.backlog = dest.count;
  auto pid = [](int t) {
    return t >= 0 && t < kMaxTasks && g->tasks[t].used ? g->tasks[t].pid : 0;
  };
  const int task = dest.recv_task;
  result.current = pid(task);
  result.same_receiver = result.alive && task == r.task;
  if (result.current && (r.task < 0 || result.same_receiver)) {
    if (task == g_task) result.once = result.local_once;
    else {
      unsigned visited = 0;
      for (auto key = root.once_head; key && visited++ < 64; key = once_entry(key).once_next)
        result.once += int(key >> 16) == task;
    }
  }
  const auto& x = transfers[r.destination%256];
  if (x.generation == generation && x.owner == owner && x.port == r.destination &&
      x.epoch == dest.receiver_epoch) {
    const auto& carrier = g->ports[x.destination];
    result.carrier_message = x.message;
    if (carrier.used && carrier.receiver_epoch == x.dest_epoch) {
      result.carrier_valid = true;
      result.carrier = pid(carrier.recv_task);
      const auto& hit=lookups[x.destination%256];
      if (hit.owner==owner && hit.generation==generation && hit.port==x.destination &&
          hit.incarnation==carrier.incarnation) result.service=hit.service;
      result.carrier_depth=carrier.count;
      unsigned inspected = 0;
      for (auto* m=carrier.head; m && inspected++<64; m=m->next) {
        if (m->sender_pid != g->tasks[g_task].pid || m->id != x.message) continue;
        for (unsigned i=0; i<m->ndesc && i<16; ++i) {
          const auto& item = m->descs[i];
          if ((item.type == 0 || item.type == 4) && item.right == R_RECEIVE &&
              item.port == r.destination) {
            ++result.transfers;
            result.carrier_position=inspected;
            result.handshake_us=x.handshake_us;
          }
        }
        result.truncated |= m->ndesc > 16;
      }
      result.truncated |= carrier.count > 64;
    }
  }
  unsigned n = 0;
  for (auto* m=dest.head; m && n++<64; m=m->next) {
    if (m->sender_pid != g->tasks[g_task].pid || m->id != r.message) continue;
    bool carries = m->reply_port == id;
    for (unsigned i=0; !carries && i<m->ndesc && i<16; ++i) {
      const auto& desc = m->descs[i];
      carries = (desc.type == 0 || desc.type == 4) && desc.right == R_SEND_ONCE && desc.port == id;
    }
    result.queued_reply += carries;
    result.truncated |= m->ndesc > 16;
  }
  result.truncated |= dest.count > 64;
}
#endif

void dequeue_destination(Port& port, uint32_t id, Msg* m) {
  port.head = m->next;
  if (!port.head) port.tail = nullptr;
  --port.count;
  release_destination(id, m->owns_dest_send);
  m->owns_dest_send = false;
  queue_space(id);
}

// OOL ranges to deallocate in the sender's address space after g->lock is released.
struct DeallocList {
  struct Range { uint64_t addr, size; };
  static constexpr int kInline = 16;
  Range items[kInline];
  int n = 0;
  std::vector<Range> extra;
  void add(uint64_t addr, uint64_t size) {
    if (n < kInline) items[n++] = {addr, size};
    else extra.push_back({addr, size});
  }
  void run() {
    for (int i = 0; i < n; ++i) vm::deallocate(items[i].addr, items[i].size);
    for (const auto& r : extra) vm::deallocate(r.addr, r.size);
    n = 0;
    extra.clear();
  }
};

uint64_t copyin_msg(const uint8_t* buf, uint32_t size, uint32_t bits, uint32_t local, uint32_t id,
                    Msg** out, DeallocList& deallocs) {
  if (!local) g->owner_site.store(__LINE__, std::memory_order_relaxed);
  const auto sender = g->tasks[g_task].pid;
  const auto credentials = proc::cred();
  if (!local) g->owner_site.store(__LINE__, std::memory_order_relaxed);
  const bool mac = loader::macos_profile();
  const auto audit = mac ? proc::audit_info() : proc::AuditInfo{};
  const auto version = mac ? proc::self_pidversion() : 0;
  if (!local) g->owner_site.store(__LINE__, std::memory_order_relaxed);
  const uint32_t local_disp = (bits >> 8) & 0x1F;
  uint32_t reply = 0;
  uint8_t right = R_NONE;
  if (local && !copyin(local, local_disp, &reply, &right)) return MACH_SEND_INVALID_RIGHT;
  const bool complex = bits & 0x80000000u;
  const uint32_t header = complex ? 28 : 24;
  uint32_t count = 0;
  if (complex && size >= header) memcpy(&count, buf + 24, 4);
  Msg* m = message_storage(size >= header ? size - header : 0, count);
  m->lifecycle_notice = false;
  m->complex = complex;
  m->id = id;
  m->sender_pid = sender;
  m->sender_uid = credentials.euid;
  m->sender_gid = credentials.egid;
  m->sender_ruid = credentials.ruid;
  m->sender_rgid = credentials.rgid;
  m->sender_pidversion = version;
  m->sender_auid = audit.audit_uid;
  m->sender_asid = audit.session;
  m->reply_port = reply;
  m->reply_right = local && right == R_NONE ? result_type(local_disp) : right;
  m->reply_incarnation = port_version(reply);
  if (size < header || count > 1024) {
    destroy_msg(m);
    return MACH_SEND_INVALID_DATA;
  }
  const uint8_t* p = buf + header;
  const uint8_t* end = buf + size;
  if (count) {
    if (!m->packed) m->descs = shm::make<Desc>(count);
    for (uint32_t i = 0; i < count; ++i) {
      Desc& d = m->descs[i];
      if (end - p < 12) {
        destroy_msg(m);
        return MACH_SEND_INVALID_DATA;
      }
      d.type = p[11];
      if (d.type && end - p < 16) {
        destroy_msg(m);
        return MACH_SEND_INVALID_DATA;
      }
      if (d.type == 0) {
        uint32_t name;
        memcpy(&name, p, 4);
        if (!copyin(name, p[10], &d.port, &d.right)) {
          m->ndesc = i;
          destroy_msg(m);
          return MACH_SEND_INVALID_RIGHT;
        }
        d.incarnation = port_version(d.port);
        if (d.right == R_NONE) d.right = result_type(p[10]);
        p += 12;
      } else if (d.type == 4) {
        uint32_t name;
        memcpy(&d.guard_ctx, p, 8);
        memcpy(&d.guard_flags, p + 8, 2);
        memcpy(&name, p + 12, 4);
        copyin(name, p[10], &d.port, &d.right);
        d.incarnation = port_version(d.port);
        if (d.right == R_NONE) d.right = result_type(p[10]);
        p += 16;
      } else if (d.type == 1 || d.type == 3) {
        uint64_t addr;
        uint32_t sz;
        memcpy(&addr, p, 8);
        memcpy(&sz, p + 12, 4);
        d.dealloc = p[8];
        d.copy = p[9];
        d.size = sz;
        if (sz) {
          if (!local) g->owner_site.store(__LINE__, std::memory_order_relaxed);
          d.data = shm::copy_payload(reinterpret_cast<void*>(addr), sz);
          if (d.dealloc) deallocs.add(addr, sz);
        }
        p += 16;
      } else if (d.type == 2) {
        uint64_t addr;
        uint32_t cnt;
        memcpy(&addr, p, 8);
        memcpy(&cnt, p + 12, 4);
        d.dealloc = p[8];
        d.count = cnt;
        d.ports = shm::make<uint32_t>(cnt ? size_t(cnt) * 2 : 1);
        d.rights = shm::make<uint8_t>(cnt ? cnt : 1);
        const uint32_t* nm = reinterpret_cast<const uint32_t*>(addr);
        for (uint32_t k = 0; k < cnt; ++k) {
          copyin(nm[k], p[10], &d.ports[k], &d.rights[k]);
          d.versions()[k] = port_version(d.ports[k]);
          if (d.rights[k] == R_NONE) d.rights[k] = result_type(p[10]);
        }
        if (d.dealloc && cnt) deallocs.add(addr, cnt * 4ull);
        p += 16;
      } else {
        m->ndesc = i;
        destroy_msg(m);
        return MACH_SEND_INVALID_DATA;
      }
      m->ndesc = i + 1;
    }
  }
  m->body_len = static_cast<uint32_t>(end - p);
  if (!m->body_len) {
    m->body = nullptr;
  } else {
    if (!local) g->owner_site.store(__LINE__, std::memory_order_relaxed);
    if (m->packed) memcpy(m->body, p, m->body_len);
    else m->body = shm::copy_payload(p, m->body_len);
  }
  *out = m;
  return MACH_MSG_SUCCESS;
}

// Frees message arena buffers once all carried port rights have been transferred out
// (runs outside g->lock so shm::free / madvise(MADV_REMOVE) never stall global IPC).
void free_msg_storage(Msg* m) {
  if (!m) return;
  for (uint32_t i = 0; i < m->ndesc; ++i) {
    Desc& d = m->descs[i];
    if (d.data) shm::free(d.data);
    if (d.ports) {
      shm::free(d.ports);
      shm::free(d.rights);
    }
  }
  free_message_block(m);
}

// The voucher is a guest IPC object, never a source of host credentials.
// In particular, accepting metadata must not switch UID or audit identity.
static bool valid_voucher(const MsgArgs& a, RegisteredPort& snapshot) {
  const auto disp=(a.bits>>16)&31;
  if (!disp) return true;
  if (disp!=17 && disp!=19) return false;
  if (!a.voucher) return true;
  const auto* e=entry(a.voucher);
  if (!e || !e->send_urefs || !e->port || e->port==kDead) return false;
  const auto& p=g->ports[e->port];
  if (!p.alive || p.kind!=Kind::kKobj || p.kobj!=mig::Kobj::kVoucher) return false;
  if (snapshot.id) return snapshot.live(g->ports)==e->port;
  snapshot={e->port,p.incarnation};
  return true;
}

static uint32_t received_voucher(uint32_t id, bool requested) {
  if (!id || id==kDead) return 0;
  if (!requested) {
    drop_send(id);
    return 0;
  }
  const auto own=proc::self_persona();
  if (g->ports[id].kobj_data!=own) {
    // Never adopt another task's identity from a message. Return only
    // the receiver's own existing persona, or no voucher if it has none.
    drop_send(id);
    if (own==proc::kNoPersona) return 0;
    id=try_alloc_port(Kind::kKobj);
    if (!id) return 0;
    auto& p=g->ports[id];
    p.kobj=mig::Kobj::kVoucher;
    p.kobj_data=own;
    p.srights=1;
  }
  auto name=insert(id,R_SEND);
  return name==kDead ? 0 : name;
}

struct CopyoutMeta {
  uint32_t size;
  uint32_t reply_name;
  uint32_t voucher_name;
  uint32_t local_name;
  uint32_t seqno;
  uint64_t context;
};

// Transfer inline rights and snapshot metadata. OOL arrays still own their
// rights until the receiver has a mapping to return their names in.
CopyoutMeta prepare_copyout_msg(Msg* m, uint32_t dest_id, uint64_t options) {
  CopyoutMeta meta{};
  meta.size = msg_size(m);
  if (take_battery_event(m)) {
    ++g->ports[m->reply_port].srights;
    m->reply_right=R_SEND;
  }
  meta.reply_name = insert(carried_port(m->reply_port, m->reply_incarnation), m->reply_right);
  m->reply_port = 0;
  if (m->voucher_port) {
    meta.voucher_name=received_voucher(carried_port(m->voucher_port,m->voucher_incarnation),
                                        options&0x800u /* MACH_RCV_VOUCHER */);
    m->voucher_port=0;
  }
  Port& dp = g->ports[dest_id];
  uint32_t idx = rev(g_task)[dest_id];
  meta.local_name = idx ? name_of(idx) : 0;
  meta.seqno = dp.seqno++;
  meta.context = dp.context;
  if (m->complex) {
    for (uint32_t i = 0; i < m->ndesc; ++i) {
      Desc& d = m->descs[i];
      if (d.type == 0 || d.type == 4) {
        const auto live=carried_port(d.port,d.incarnation);
        if (live && live!=kDead && g->ports[live].kind==Kind::kKobj &&
            g->ports[live].kobj==mig::Kobj::kIoInterest)
          g->batteries[g->ports[live].kobj_data].active=true;
        d.port = insert(live,d.right);
      }
    }
  }
  return meta;
}

void message_trailer(const Msg* m, const CopyoutMeta& meta, uint32_t tsize, uint8_t* tr) {
  memcpy(tr + 4, &tsize, 4);
  memcpy(tr + 8, &meta.seqno, 4);
  int32_t uid = static_cast<int32_t>(m->sender_uid), gid = static_cast<int32_t>(m->sender_gid);
  int32_t audit[8] = {-1, uid, gid, uid, gid, m->sender_pid, m->sender_pid, 1};
  if (loader::macos_profile()) {
    // The local guest kernel owns this lifecycle event. Serialize its own
    // trailer per mach/message.h. An ordinary message with the same ID
    // still has the app's effective and real IDs and audit session below.
    if (m->lifecycle_notice && !m->sender_pid) {
      constexpr uint32_t security[2] = {0, 1};
      memcpy(tr + 12, security, sizeof security);
      memset(tr + 20, 0, sizeof audit);
      memcpy(tr + 52, &meta.context, 8);
      return;
    }
    // mach_msg_security_trailer_t includes the sender's effective UID and GID.
    // The security token precedes, and is distinct from, the audit token.
    memcpy(tr + 12, &uid, sizeof uid);
    memcpy(tr + 16, &gid, sizeof gid);
    // Darwin Mach audit trailers keep the real and effective identities
    // separate, including when a daemon temporarily changes its effective UID.
    audit[3] = static_cast<int32_t>(m->sender_ruid);
    audit[4] = static_cast<int32_t>(m->sender_rgid);
    if (m->sender_asid) {
      audit[0] = static_cast<int32_t>(m->sender_auid);
      audit[6] = static_cast<int32_t>(m->sender_asid);
    }
    if (m->sender_pid) audit[7] = static_cast<int32_t>(m->sender_pidversion);
  }
  memcpy(tr + 20, audit, 32);
  memcpy(tr + 52, &meta.context, 8);
}

// Never call VM or touch guest buffers under the IPC lock. On a body
// error the remaining descriptors can still be consumed or destroyed.
uint64_t finish_copyout_msg(Msg* m, const CopyoutMeta& meta, uint8_t* out, uint64_t options) {
  uint64_t result = MACH_MSG_SUCCESS;
  auto map_ool = [&](uint64_t length) -> uint64_t {
    uint64_t addr = 0;
    if (length && (vm::map_anon(&addr, length, 0, 1, 3) || !addr)) {
      result = MACH_RCV_BODY_ERROR | MACH_MSG_VM_SPACE;
      return 0;
    }
    return addr;
  };
  uint32_t bits = (m->complex ? 0x80000000u : 0) | (static_cast<uint32_t>(m->dest_right) << 8) |
                  (meta.voucher_name ? (uint32_t(R_SEND)<<16) : 0) |
                  (meta.reply_name ? m->reply_right : 0);
  uint32_t h[6] = {bits, meta.size, meta.reply_name, meta.local_name, meta.voucher_name, m->id};
  memcpy(out, h, 24);
  uint8_t* p = out + 24;
  if (m->complex) {
    memcpy(p, &m->ndesc, 4);
    p += 4;
    for (uint32_t i = 0; i < m->ndesc; ++i) {
      Desc& d = m->descs[i];
      uint8_t raw[16] = {};
      if (d.type == 0 || d.type == 4) {
        uint32_t name = d.port;
        if (d.type == 0) {
          memcpy(raw, &name, 4);
          raw[10] = d.right;
        } else {
          memcpy(raw, &d.guard_ctx, 8);
          memcpy(raw + 8, &d.guard_flags, 2);
          raw[10] = d.right;
          raw[11] = 4;
          memcpy(raw + 12, &name, 4);
        }
      } else if (d.type == 1 || d.type == 3) {
        const uint64_t addr = map_ool(d.size);
        if (addr) memcpy(reinterpret_cast<void*>(addr), d.data, d.size);
        const uint32_t sz = addr ? static_cast<uint32_t>(d.size) : 0;
        memcpy(raw, &addr, 8);
        raw[9] = d.copy;
        raw[11] = d.type;
        memcpy(raw + 12, &sz, 4);
      } else if (d.type == 2) {
        const uint64_t addr = map_ool(d.count * 4ull);
        if (d.count) {
          IpcHold hold;
          for (uint32_t k = 0; k < d.count; ++k) {
            const auto live = carried_port(d.ports[k], d.versions()[k]);
            if (addr) d.ports[k] = insert(live, d.rights[k]);
            else release_right(live, d.rights[k]);
          }
        }
        if (addr) memcpy(reinterpret_cast<void*>(addr), d.ports, d.count * 4ull);
        memcpy(raw, &addr, 8);
        raw[10] = d.count ? d.rights[0] : R_SEND;
        raw[11] = 2;
        if (addr) memcpy(raw + 12, &d.count, 4);
      }
      memcpy(p, raw, desc_size(d.type));
      p += desc_size(d.type);
    }
  }
  if (m->body_len) memcpy(p, m->body, m->body_len);
  uint8_t tr[68] = {};
  uint32_t tsize = trailer_size(options);
  message_trailer(m, meta, tsize, tr);
  memcpy(out + meta.size, tr, tsize);
#if defined(__OHOS__) && !defined(NDEBUG)
  if (const auto generation=trap::startup_generation(); generation && loader::arm64_application()) {
    unsigned sends=0, receives=0, invalid=0, ool=0, other=0;
    for (unsigned i=0;i<m->ndesc;++i) {
      const auto& d=m->descs[i];
      if (d.type!=0 && d.type!=4) ++ool;
      else if (!d.port || d.port==kDead) ++invalid;
      else if (d.right==R_SEND) ++sends;
      else if (d.right==R_RECEIVE) ++receives;
      else ++other;
    }
    fault_trace::deliveries.push(generation,
        fault_trace::Deliveries::kind(m->sender_pid,m->id,m->lifecycle_notice),
        sends,receives,invalid,ool,other);
  }
#endif
#if !defined(NDEBUG)
  // Observe the disk handshake only. Do not print message bytes, paths,
  // UUIDs, arbitrary dictionary keys or any inline or OOL content.
  if (macos_identity_observer && m->sender_pid > 1 && log_on(Log::kLoad) &&
      (!strcmp(macos_identity_observer, "diskimagescontroller") ||
       !strcmp(macos_identity_observer, "diskimagesiod"))) {
    static std::atomic<unsigned> seen{0};
    if (seen.fetch_add(1, std::memory_order_relaxed) < 160) {
      auto error_number = [&](const char* field, size_t size) -> int {
        if (!m->body || m->body_len < size + 12) return -1;
        const auto* first = reinterpret_cast<const uint8_t*>(m->body);
        const auto* match = static_cast<const uint8_t*>(memmem(first, m->body_len, field, size));
        if (!match) return -1;
        const size_t at = (size_t(match - first) + size + 3) & ~size_t(3);
        if (at + 12 > m->body_len) return -1;
        uint32_t type;
        uint64_t value;
        memcpy(&type, first + at, 4);
        memcpy(&value, first + at + 4, 8);
        return (type == 0x3000 || type == 0x4000) && value <= 4095 ? int(value) : -1;
      };
      if (m->body && m->id == 0x20000000 && !strcmp(macos_identity_observer, "diskimagescontroller")) {
        constexpr const char* error_domains[] = {"NSPOSIXErrorDomain", "NSCocoaErrorDomain",
            "NSOSStatusErrorDomain", "NSMachErrorDomain", "com.apple.DiskImages", "DIErrorDomain",
            "DiskImages2", "NSXPCConnection", "NSError", "NSUnderlyingError", "NSCode", "bplist"};
        for (const char* domain : error_domains)
          if (memmem(m->body, m->body_len, domain, strlen(domain)))
            ILOG(kLoad, "macOS setup disk reply from %d field %s", m->sender_pid, domain);
      }
      ILOG(kLoad, "macOS setup disk IPC %s from %d id %u bytes %u desc %u reply %d posix %d mach %d",
           macos_identity_observer, m->sender_pid, m->id, m->body_len, m->ndesc, m->reply_port != 0,
           error_number("ErrorPOSIXErrno", sizeof("ErrorPOSIXErrno")),
           error_number("ErrorMach", sizeof("ErrorMach")));
    }
  }
#endif
  if (log_on(Log::kTrap) && trace_payload(*m)) {
    char hex[3 * 96 + 1] = {};
    uint32_t nshow = meta.size < 96 ? meta.size : 96;
    for (uint32_t i = 0; i < nshow; ++i) snprintf(hex + 3 * i, 4, "%02x ", out[i]);
    logf("  rcv id %u size %u: %s", m->id, meta.size, hex);
    // XPC errors: the keys with their values (type word + value) in hex.
    if (m->body && m->body_len > 16) {
      const char* key = "ErrorPOSIXErrno";
      for (uint32_t i = 0; i + 15 + 24 < m->body_len; ++i) {
        if (memcmp(m->body + i, "Error", 5) != 0) continue;
        char h[200];
        int k = 0;
        const uint8_t* q = m->body + i;
        uint32_t j = 0;
        while (j < 40 && q[j] >= 0x20 && q[j] < 0x7f) h[k++] = static_cast<char>(q[j++]);
        h[k++] = ' ';
        j = (j + 4) & ~3u;
        for (uint32_t z = 0; z < 16 && i + j + z < m->body_len; ++z) k += snprintf(h + k, sizeof h - k, "%02x", q[j + z]);
        h[k] = 0;
        logf("    xpc %s", h);
        i += 5;
      }
      (void)key;
    }
  }
  free_msg_storage(m);
  return result;
}

uint32_t ready_port(uint32_t name, bool* bad) {
  *bad = false;
  Entry* e = entry(name);
  if (!e) { *bad = true; return 0; }
  if (e->pset) {
    Port& s = g->ports[e->port];
    for (uint32_t i = 0; i < s.nmembers; ++i)
      if (g->ports[s.members[i]].head) return s.members[i];
    return 0;
  }
  if (!e->recv) { *bad = true; return 0; }
  return g->ports[e->port].head ? e->port : 0;
}

#if defined(MINE_DESKTOP_PROBE)
// Process local, under the existing IPC lock. Never change a message,
// create a right or allow an observation to affect service admission.
struct DesktopLookups {
  // A service receive right can be in transit from launchd to the daemon.
  // Track the lifetime of the port, not a transient PID or guest name.
  struct Binding {
    uint64_t owner;
    uint32_t port, incarnation;
    desktop_probe::Role role;
    unsigned service;
  } bindings[64]{};
  struct Ticket {
    uint64_t owner;
    uint32_t port, incarnation, epoch, sequence;
    desktop_probe::Role role;
    unsigned service;
    unsigned call;
    uint64_t started;
  } pending[32]{};
  enum ServiceStage : unsigned { Sent, Reply, Abandoned, Unclassified };
  unsigned calls[desktop_probe::Roles][std::size(desktop_probe::services)][4]{};
  static uint64_t now_ms() {
    timespec ts{};
    return clock_gettime(CLOCK_MONOTONIC, &ts) ? 0 :
           uint64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
  }
  void observe(Ticket& t, ServiceStage stage) {
    unsigned n = ++calls[t.role][t.service][stage];
    if (stage == Sent) {
      t.call = n;
      t.started = now_ms();
    }
    const auto end = stage == Sent ? t.started : now_ms();
    const auto elapsed = t.started && end >= t.started ? end - t.started : 0;
    if (desktop_probe::sample(n) || desktop_probe::sample(t.call))
      ILOG(kLoad, "macOS compat service role=%u service=%u stage=%u call=%u elapsedMs=%llu count=%u",
           unsigned(t.role), t.service, unsigned(stage), t.call, (unsigned long long)elapsed, n);
  }
  enum Stage : unsigned { Request, WithPort, WithoutPort, OtherReply };
  unsigned counts[desktop_probe::Roles][std::size(desktop_probe::services)][4]{};
  void record(desktop_probe::Role role, unsigned service, Stage stage) {
    const unsigned n = ++counts[role][service][stage];
    if (desktop_probe::sample(n))
      ILOG(kLoad, "macOS compat lookup role=%u service=%u stage=%u count=%u",
           unsigned(role), service, unsigned(stage), n);
  }
  void request(uint32_t destination, const Msg& m) {
    const auto& dest = g->ports[destination];
    const auto& binding = bindings[destination % std::size(bindings)];
    const auto owner = g->tasks[g_task].identity;
    const bool bound = binding.port == destination && binding.incarnation == dest.incarnation &&
                       binding.owner == owner && binding.service;
    if (!bound && (dest.recv_task < 0 || g->tasks[dest.recv_task].pid != 1)) return;
    const auto role = desktop_probe::role(g_exe_path);
    if (!role || (bound && binding.role != role)) return;
    const auto service = bound ? binding.service : desktop_probe::endpoint(m.body, m.body_len);
    if (!bound && service) record(role, service, Request);
    auto remember = [&](uint32_t id, uint32_t incarnation, unsigned right) {
      if (right != R_SEND_ONCE || !id || id >= kMaxPorts) return false;
      const auto& p = g->ports[id];
      if (p.recv_task != g_task || p.head || p.incarnation != incarnation) return false;
      auto& slot = pending[id % std::size(pending)];
      const bool ambiguous = slot.port == id && slot.owner == owner &&
          slot.incarnation == incarnation && slot.epoch == p.receiver_epoch && slot.sequence == p.seqno;
      slot = {owner, id, incarnation, p.receiver_epoch, p.seqno, role, ambiguous ? 0u : service, 0, 0};
      if (bound && !ambiguous) observe(slot, Sent);
      return true;
    };
    if (remember(m.reply_port, m.reply_incarnation, m.reply_right)) return;
    for (unsigned i = 0; i < m.ndesc && i < 8; ++i) {
      const auto& d = m.descs[i];
      if ((d.type == 0 || d.type == 4) && remember(d.port, d.incarnation, d.right)) return;
    }
  }
  void delivery(uint32_t id, const Port& p, const Msg& m) {
    auto& slot = pending[id % std::size(pending)];
    if (slot.port != id) return;
    slot.port = 0;
    if (!slot.service || slot.owner != g->tasks[g_task].identity ||
        slot.incarnation != p.incarnation || slot.epoch != p.receiver_epoch ||
        slot.sequence != p.seqno || slot.role != desktop_probe::role(g_exe_path)) return;
    if (slot.call) {
      // A notification also wakes a synchronous client. Only a real
      // send-once answer is evidence of a reply, never of business success.
      if (m.lifecycle_notice && m.id == 71 && m.dest_right == R_SEND_ONCE)
        observe(slot, Abandoned);
      else if (!m.lifecycle_notice && m.sender_pid > 0 && m.dest_right == R_SEND_ONCE)
        observe(slot, Reply);
      else
        observe(slot, Unclassified);
      return;
    }
    if (m.sender_pid != 1) return;
    auto stage = m.ndesc || m.reply_port ? OtherReply : WithoutPort;
    if (m.ndesc == 1) {
      const auto& d = m.descs[0];
      if ((d.type == 0 || d.type == 4) && d.right == R_SEND && d.port && d.port < kMaxPorts) {
        const auto& service = g->ports[d.port];
        if (service.used && service.alive && service.incarnation == d.incarnation) {
          stage = WithPort;
          auto& binding = bindings[d.port % std::size(bindings)];
          if (binding.port == d.port && binding.incarnation == d.incarnation &&
              binding.owner == slot.owner && binding.role == slot.role) {
            if (binding.service != slot.service) binding.service = 0;
          } else {
            binding = {slot.owner, d.port, d.incarnation, slot.role, slot.service};
          }
        }
      }
    }
    record(slot.role, slot.service, stage);
  }
};
static DesktopLookups desktop_lookups;
#endif

#if defined(__OHOS__)
// A virtual desktop has no guest Bluetooth controller. Keep the real
// launchd lookup and reply, but pace the route provider's repeated misses
// independently for each endpoint. Local to this process under g->lock.
struct RouteDiscovery {
  struct Request {
    uint64_t owner;
    uint32_t port, epoch, sequence, endpoint;
  } pending[16]{};
  struct Retry {
    uint64_t last;
    unsigned count, last_delay_ms;
  } retry[2]{};
  uint64_t owner = 0;
  unsigned requests = 0, misses = 0, waits = 0;

  static unsigned endpoint(const uint8_t* body, size_t bytes) {
    if (!body || bytes > 1024) return 0;
    auto exact = [&](const char* name, size_t n) {
      if (bytes < n) return false;
      const auto* p = static_cast<const uint8_t*>(memmem(body, bytes, name, n));
      return p && (p == body || !p[-1]);
    };
    constexpr char services[] = "com.apple.BluetoothServices";
    constexpr char bluetooth[] = "com.apple.bluetooth.xpc";
    return exact(services, sizeof services) ? 1 : exact(bluetooth, sizeof bluetooth) ? 2 : 0;
  }
  void note(uint64_t task, uint32_t port, uint32_t epoch, uint32_t seq, unsigned service) {
    if (owner != task) {
      *this = {};
      owner = task;
    }
    pending[port % 16] = {task, port, epoch, seq, service};
    ++requests;
  }
  unsigned reply(uint64_t task, uint32_t port, uint32_t epoch, uint32_t seq,
                 bool from_launchd, bool has_rights, bool may_wait, uint64_t now,
                 bool sustained=false) {
    auto& r = pending[port % 16];
    if (!r.port || r.port != port) return 0;
    const auto q = r;
    r = {};
    if (q.owner != task || q.epoch != epoch || q.sequence != seq || !from_launchd) return 0;
    auto& state = retry[q.endpoint - 1];
    // A successful service lookup transfers a send right. Leave all
    // descriptor-bearing replies and timed/nonblocking receives alone.
    if (has_rights || !may_wait || !now) {
      state = {};
      return 0;
    }
    ++misses;
    // Ignore our own previous sleep when detecting a break in a sustained
    // run of misses. Keep the original timing for short bursts and control.
    const uint64_t idle=150000000ull+(sustained ? state.last_delay_ms*1000000ull : 0);
    if (now < state.last || now - state.last > idle) state.count = 0;
    state.last = now;
    if (state.count < (sustained ? 128u : 32u)) ++state.count;
    state.last_delay_ms=0;
    if (state.count < 8) return 0;
    ++waits;
    state.last_delay_ms=state.count<16 ? 2 : state.count<32 ? 8 :
                        state.count<64 ? 32 : state.count<128 ? 64 : 128;
    return state.last_delay_ms;
  }
};
static RouteDiscovery route_discovery;
static pane_dependency::PendingLookups pane_lookup;

static void note_pane_request(const Msg& m, std::string_view image) {
  const bool app=pane_dependency::app_path(image), desktop=pane_dependency::desktop_path(image);
  const bool disk_only=image==pane_dependency::thumbnails;
  const bool panel=image.starts_with(pane_dependency::extensions) || image==pane_dependency::manager;
  const bool calendar=image==pane_dependency::calendar_agent;
  if (!app && !calendar && !disk_only && !panel
#ifndef NDEBUG
      && !image.ends_with("/coreauthd")
#endif
  ) return;
  const auto kind=pane_dependency::endpoint(m.body,m.body_len,app,image);
  if (calendar && kind!=pane_dependency::CommunicationTrust) return;
  if (disk_only && kind!=pane_dependency::StorageKit) return;
#ifndef NDEBUG
  if (kind==pane_dependency::AuthenticationAgent || kind==pane_dependency::StorageKit || kind==pane_dependency::SpotlightIndex ||
      kind==pane_dependency::Cache || kind==pane_dependency::CommunicationTrust || pane_dependency::process_service(kind) ||
      kind==pane_dependency::Reminders || kind==pane_dependency::DeviceCheck) {
    static unsigned samples[pane_dependency::Count]{};
    if (++samples[kind]<=4)
      ILOG(kLoad,"macOS service lookup job=%u caller=%d app=%u desktop=%u",
           unsigned(kind),m.sender_pid,unsigned(app),unsigned(desktop));
  }
#endif
  if ((!app && !calendar && !disk_only && !panel) || !pane_dependency::matches_client(kind,app || calendar)) return;
  if (desktop && !pane_dependency::desktop_service(kind)) return;
  auto remember = [kind,desktop](uint32_t reply, unsigned right) {
    if (!reply || reply >= kMaxPorts || right != R_SEND_ONCE) return false;
    const auto& p = g->ports[reply];
    if (p.recv_task != g_task || p.head) return false;
    pane_lookup.remember(kind,{g->tasks[g_task].identity,reply,p.receiver_epoch,p.seqno,
                               desktop && kind==pane_dependency::Cache,
                               desktop && pane_dependency::catalog[kind].restore});
    return true;
  };
  if (remember(m.reply_port,m.reply_right)) return;
  for (unsigned i=0; i<m.ndesc && i<8; ++i) {
    const auto& d=m.descs[i];
    if ((d.type==0 || d.type==4) && remember(d.port,d.right)) return;
  }
}
#endif

#if defined(MINE_ACCOUNT_WAITS)
// All capture and sampling use the existing IPC lock. A split send /
// receive is common, and XPC can carry the reply in an inline descriptor.
void clear_account_waits(const Task& task) {
  if (account_wait::observe(task.account_role))
    for (auto& w:g->account_waits)
      if (w.owner==task.identity) w.ticket.store(0,std::memory_order_relaxed);
}

void account_request(uint32_t dest, const Msg& m) {
  if (!account_wait::observe(g->tasks[g_task].account_role)) return;
  const RegisteredPort destination{dest,g->ports[dest].incarnation};
  const auto& transfer=g->account_transfers[dest%256];
  const int peer=g->ports[dest].recv_task;
  const unsigned target=peer>=0 && peer<kMaxTasks && g->tasks[peer].used ?
      g->tasks[peer].account_role : 0;
  auto note=[&](uint32_t id, unsigned right) {
    if (right!=R_SEND_ONCE || !id || id>=kMaxPorts) return;
    const auto& p=g->ports[id];
    if (p.recv_task==g_task && !p.head)
      account_routes[id%64]={id,p.incarnation,p.receiver_epoch,p.seqno,target,destination,
                             transfer.matches(dest,g->ports[dest]) ? transfer : AccountTransfer{}};
  };
  note(m.reply_port,m.reply_right);
  for (unsigned i=0; i<m.ndesc && i<16; ++i) {
    const auto& d=m.descs[i];
    if (d.type!=0 && d.type!=4) continue;
    note(d.port,d.right);
    if (d.right==R_RECEIVE && d.port && d.port<kMaxPorts)
      g->account_transfers[d.port%256]={{d.port,d.incarnation},destination,g->ports[d.port].receiver_epoch};
  }
}

struct AccountPark {
  AccountWait* slot{};
  uint64_t ticket{};
  void begin(uint32_t id, const Port& p) {
    const auto& task=g->tasks[g_task];
    if (slot || !account_wait::observe(task.account_role)) return;
    const auto& route=account_routes[id%64];
    if (!route.matches(id,p)) return;
    for (auto& w:g->account_waits) {
      if (w.ticket.load(std::memory_order_relaxed)) continue;
      w.owner=task.identity;
      w.route=route;
      w.start=drag_meter::nanos(CLOCK_MONOTONIC);
      w.next=w.start+2000000000ull;
      slot=&w;
      ticket=++g->wait_serial;
      w.ticket.store(ticket,std::memory_order_relaxed);
      break;
    }
  }
  ~AccountPark() {
    // No lock on return, including timeout, port death and copyout errors.
    // A simultaneous exec or task teardown can already have reused this slot.
    if (slot) slot->ticket.compare_exchange_strong(ticket,0,std::memory_order_relaxed);
  }
};

struct AccountSamples {
  enum State : unsigned { NoName, LocalOnly, OneRemote, Multiple, Partial };
  enum Destination : unsigned { Gone, Moving, Self, Peer, Invalid };
  enum Queue : unsigned { Empty, Found, NotFound, Incomplete };
  struct Row {
    unsigned role,target,holder,state;
    uint64_t ms;
    unsigned dest,current,queued,carrier,transit,job,registered;
  };
  Row rows[4];
  unsigned count{};
  // Inspect only already copied right metadata. Do not dereference OOL
  // payloads or follow an unbounded queue under the shared lock.
  static Queue queued(const Port& p, RegisteredPort needle, unsigned right) {
    if (!p.head) return Empty;
    bool incomplete=false;
    unsigned n=0;
    for (auto* m=p.head; m; m=m->next) {
      if (++n>8) return Incomplete;
      if (m->reply_right==right && m->reply_port==needle.id &&
          m->reply_incarnation==needle.incarnation) return Found;
      incomplete|=m->ndesc>16;
      for (unsigned i=0; i<m->ndesc && i<16; ++i) {
        const auto& d=m->descs[i];
        incomplete|=d.type==2;
        if ((d.type==0 || d.type==4) && d.right==right && d.port==needle.id &&
            d.incarnation==needle.incarnation) return Found;
      }
    }
    return incomplete ? Incomplete : NotFound;
  }
  static void destination(Row& row, const AccountRoute& route, int owner) {
    row.registered=g->service_registered;
    // MOVE_RECEIVE changes receiver_epoch, but keeps the port incarnation.
    const auto id=route.destination.live(g->ports);
    if (!id) return;
    const auto& p=g->ports[id];
    row.job=p.account_job;
    row.queued=queued(p,{route.reply,route.incarnation},R_SEND_ONCE);
    const int peer=p.recv_task;
    if (peer>=0) {
      if (peer>=kMaxTasks || !g->tasks[peer].used) { row.dest=Invalid; return; }
      row.dest=peer==owner ? Self : Peer;
      row.current=g->tasks[peer].account_role;
      return;
    }
    row.dest=Moving;
    const auto& transfer=route.transfer.matches(id,p) ? route.transfer : g->account_transfers[id%256];
    if (!transfer.matches(id,p)) return;
    row.transit=NotFound;
    const auto carrier=transfer.carrier.live(g->ports);
    if (!carrier) return;
    const auto& via=g->ports[carrier];
    if (via.account_job) row.job=via.account_job;
    const int receiver=via.recv_task;
    if (receiver>=0 && receiver<kMaxTasks && g->tasks[receiver].used)
      row.carrier=g->tasks[receiver].account_role;
    const auto status=queued(via,transfer.moved,R_RECEIVE);
    if (status!=Empty) row.transit=status;
  }
  void collect(uint64_t now) {
    for (auto& w:g->account_waits) {
      if (count==4) break;
      if (!w.ticket.load(std::memory_order_relaxed) || now<w.next || !w.start) continue;
      const int owner=int(uint32_t(w.owner));
      const auto& task=g->tasks[owner];
      const auto& p=g->ports[w.route.reply];
      if (!task.used || task.identity!=w.owner || !p.used || !p.alive || p.recv_task!=owner ||
          !w.route.matches(w.route.reply,p) || p.head || !p.waiters.load(std::memory_order_relaxed)) {
        w.ticket.store(0,std::memory_order_relaxed);
        continue;
      }
      // Only installed names count. A request in transit (including a
      // forwarded one) may have none. Never substitute the original target.
      int remote=-1;
      State state=NoName;
      unsigned visited=0;
      for (auto key=p.once_head; key; key=once_entry(key).once_next) {
        if (++visited>8) { state=Partial; break; }
        const int peer=int(key>>16);
        if (peer>=kMaxTasks || !g->tasks[peer].used) { state=Partial; break; }
        if (peer==owner) {
          if (remote<0) state=LocalOnly;
        } else if (remote>=0 && remote!=peer) {
          state=Multiple;
          break;
        } else {
          remote=peer;
          state=OneRemote;
        }
      }
      const unsigned holder=state==OneRemote ? g->tasks[remote].account_role : 0;
      const uint64_t ms=(now-w.start)/1000000;
      auto& row=rows[count++];
      row={task.account_role,w.route.target,holder,state,ms,Gone,0,Empty,0,Empty,0,0};
      destination(row,w.route,owner);
      w.next=ms<10000 ? w.start+10000000000ull : now+30000000000ull;
    }
  }
};
#endif

bool retiring(const ThreadHost* th) {
  return th && __atomic_load_n(&th->exec_retired, __ATOMIC_SEQ_CST);
}

// Publish before rechecking retirement. Either we see the flag or the
// exec side sees the word and advances it before waking. Even a wake
// just before FUTEX_WAIT then causes an immediate retry. Both port
// sequences live across port reuse. Never publish a stack address here.
bool wait_on_port(ThreadHost* th, std::atomic<uint32_t>& word, uint32_t seq, int64_t left,
                  bool* interrupted = nullptr, bool condition = false) {
  if (!th) return shm::wait(&word, seq, left, interrupted);
  __atomic_store_n(&th->mach_wait_word, &word, __ATOMIC_SEQ_CST);
  const bool woke = retiring(th) || (condition && mac_cancel::abort_condition(th)) ||
                    shm::wait(&word, seq, left, interrupted);
  __atomic_store_n(&th->mach_wait_word, nullptr, __ATOMIC_SEQ_CST);
  return woke;
}

uint64_t receive(uint32_t name, uint64_t options, uint8_t* buf, uint32_t cap, int64_t timeout_ms,
                 uint32_t* out_size, [[maybe_unused]] int receive_tid = 0, PortEvent* event = nullptr,
                 ThreadHost* th = nullptr) {
#if defined(MINE_ACCOUNT_WAITS)
  AccountPark account_park{};
#endif
#if defined(__OHOS__)
  unsigned route_delay_ms = 0;
#endif
#if defined(__OHOS__) && !defined(NDEBUG)
  drag_meter::Sample first_park{};
  bool local_delivery=false;
  drag_meter::SenderWindow worker{};
#endif
  // Once blocked, the receive belongs to this right, not a new port
  // subsequently assigned the same local name. For a set, bind the set
  // itself so changes to individual members remain transparent.
  uint32_t waiting_on = 0, waiting_epoch = 0;
  struct timespec deadline{};
  if (timeout_ms > 0) {
    clock_gettime(CLOCK_MONOTONIC, &deadline);
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += (timeout_ms % 1000) * 1000000;
    if (deadline.tv_nsec >= 1000000000) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000; }
  }
  while (true) {
    uint32_t seq = 0;
    Port* waitp_ptr = nullptr;
    Msg* got = nullptr;
    CopyoutMeta meta{};
    {
      IpcHold h;
      if (retiring(th)) return MACH_RCV_INTERRUPTED;
      bool bad;
      uint32_t id = ready_port(name, &bad);
      // A stale knote, a dead port or a competing receiver taking the
      // message all mean no event, as in a readiness-only peek.
      if (event && !id) return MACH_RCV_TIMED_OUT;
      if (bad) return waiting_on ? MACH_RCV_PORT_DIED : MACH_RCV_INVALID_NAME;
      Entry* e = entry(name);
      Port& waitp = g->ports[e->port];
      if (waiting_on && (waiting_on != e->port || waiting_epoch != waitp.receiver_epoch))
        return MACH_RCV_PORT_DIED;
      if (id) {
        Port& p = g->ports[id];
        Msg* m = p.head;
        uint32_t need = msg_size(m) + trailer_size(options);
        if (need > cap) {
          if (options & 0x4 /*MACH_RCV_LARGE*/) {
            // The message stays queued. The header gets the size to come back with
            // (trailer included) and, with MACH_RCV_LARGE_IDENTITY, the name of the
            // port it waits on: a receiver on a port set retries on that port.
            if (cap >= 8) memcpy(buf + 4, &need, 4);
            if ((options & 0x8) && cap >= 16) {
              uint32_t idx = rev(g_task)[id];
              uint32_t on = idx ? name_of(idx) : 0;
              memcpy(buf + 12, &on, 4);
            }
            if (event) {
              const uint32_t idx = rev(g_task)[id];
              event->member = idx ? name_of(idx) : name;
              event->more = true;
            }
            *out_size = need;
            return MACH_RCV_TOO_LARGE;
          }
          dequeue_destination(p, id, m);
          destroy_msg(m);
          return MACH_RCV_TOO_LARGE;
        }
#if defined(MINE_DESKTOP_PROBE)
        desktop_lookups.delivery(id, p, *m);
#endif
#if defined(__OHOS__)
        if (m->sender_pid==1 && m->ndesc==1) {
          const auto hit=pane_lookup.consume(g->tasks[g_task].identity,id,p.receiver_epoch,p.seqno);
          if (const auto kind=hit.kind) {
            const auto& d=m->descs[0];
            if ((d.type==0 || d.type==4) && d.right==R_SEND && d.port && d.port<kMaxPorts) {
              const auto& service=g->ports[d.port];
              if (service.used && service.alive && service.incarnation==d.incarnation &&
                  service.recv_task>=0 && g->tasks[service.recv_task].pid==1) {
                timespec now{};
                const uint64_t bound = clock_gettime(CLOCK_MONOTONIC,&now) ? 0 :
                    uint64_t(now.tv_sec)*1000000000ull+now.tv_nsec;
                const pane_dependency::Binding link{g->tasks[g_task].identity,g_task,d.port,d.incarnation,
                    service.receiver_epoch,bound,hit.request.desktop_cache,hit.request.desktop_local};
                if (kind==pane_dependency::CommunicationTrust && g_exe_path==pane_dependency::calendar_agent)
                  g->calendar_request=link;
                else
                  pane_dependency::remember_binding(g->pane_bindings[kind],link);
              }
            }
          }
        }
        if (route_discovery.requests && route_discovery.pending[id % 16].port == id) {
          timespec now{};
          clock_gettime(CLOCK_MONOTONIC, &now);
#if defined(MINE_TRIAL_ROUTE_PACING)
          constexpr bool pace_routes=true;
#else
          constexpr bool pace_routes=false;
#endif
          route_delay_ms = route_discovery.reply(g->tasks[g_task].identity, id, p.receiver_epoch,
              p.seqno, m->sender_pid == 1, m->ndesc || m->reply_port,
              timeout_ms < 0 && !e->pset, uint64_t(now.tv_sec)*1000000000 + now.tv_nsec, pace_routes);
          const unsigned total = route_discovery.waits;
          if (route_delay_ms && !(total & (total-1)))
            ILOG(kLoad, "macOS audio discovery requests=%u misses=%u waits=%u delay_ms=%u",
                 route_discovery.requests, route_discovery.misses, total, route_delay_ms);
        }
#endif
        dequeue_destination(p, id, m);
#if defined(__OHOS__) && !defined(NDEBUG)
        if (first_park.start && m->sender_pid==g->tasks[g_task].pid && m->self_enter_ns) {
          local_delivery=true;
          worker=g_sender_times.take(reinterpret_cast<uintptr_t>(m),m->self_enter_ns,first_park.epoch);
        }
        record_delivery(id,*m);
#endif
        if (event && event->address) {
          // Use the actual trailer length from the admission check.
          // The caller excluded any unaligned prefix from the capacity.
          event->address = (event->address - need) & ~uint64_t{7};
          buf = reinterpret_cast<uint8_t*>(event->address);
        }
        meta = prepare_copyout_msg(m, id, options);
        // A port set can have a second ready member. Later arrivals
        // still activate the knote through the normal hook.
        if (event) event->more = ready_port(name, &bad) != 0;
        *out_size = meta.size;
        got = m;
      } else {
        if (!waitp.alive && !e->pset) return MACH_RCV_PORT_DIED;
        if (timeout_ms == 0) return MACH_RCV_TIMED_OUT;
        waiting_on = e->port;
        waiting_epoch = waitp.receiver_epoch;
#if defined(MINE_ACCOUNT_WAITS)
        if (!e->pset) account_park.begin(waiting_on,waitp);
#endif
        waitp_ptr = &waitp;
        seq = waitp.seq.load(std::memory_order_relaxed);
        waitp.waiters.fetch_add(1, std::memory_order_relaxed);
      }
    }
    if (got) {
#if defined(__OHOS__) && !defined(NDEBUG)
      if (first_park.start) {
        const bool local=got->self_enter_ns && local_delivery;
        const auto send=local ? drag_meter::SendTimes{got->self_enter_ns,got->timing_ns,worker}
                              : drag_meter::SendTimes{};
        drag_meter::meter.delivered(first_park, got->sender_pid, got->id, got->enqueued_ns,
                                     got->self_enter_ns ? 0 : got->timing_ns, send);
      }
#endif
      const auto result = finish_copyout_msg(got, meta, buf, options);
#if defined(__OHOS__)
      if (route_delay_ms) {
        const timespec delay{0, long(route_delay_ms) * 1000000L};
        nanosleep(&delay, nullptr);
      }
#endif
      return result;
    }
    int64_t left = -1;
    if (timeout_ms > 0) {
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      left = (deadline.tv_sec - now.tv_sec) * 1000000000ll + (deadline.tv_nsec - now.tv_nsec);
      if (left <= 0) {
        waitp_ptr->waiters.fetch_sub(1, std::memory_order_relaxed);
        return MACH_RCV_TIMED_OUT;
      }
    }
#if defined(__OHOS__) && !defined(NDEBUG)
    const auto park = drag_meter::meter.enter(receive_tid);
    if (!first_park.start) first_park = park;
#endif
    [[maybe_unused]] const bool woke = wait_on_port(th, waitp_ptr->seq, seq, left);
    waitp_ptr->waiters.fetch_sub(1, std::memory_order_relaxed);
#if defined(__OHOS__) && !defined(NDEBUG)
    if (park.start)
      drag_meter::meter.finish(park, woke ? drag_meter::Wake : drag_meter::TimedOut, 0);
#endif
  }
}

// ---- per-process helper threads ---------------------------------------------------------
// Started lazily in each process (threads do not survive fork).

void futex_private_wait(std::atomic<uint32_t>* w, uint32_t v, const struct timespec* ts) {
  futex_call(w, FUTEX_WAIT_PRIVATE, static_cast<int>(v), ts);
}
void futex_private_wake(std::atomic<uint32_t>* w) { futex_call(w, FUTEX_WAKE_PRIVATE, 1); }

bool g_timer_started = false;
std::atomic<uint32_t> g_timer_seq{0};
// Whether port `id` is still a timer of this task; fires it, or lowers `next` to its
// deadline, if it is armed.
bool timer_look(uint32_t id, uint64_t now, uint64_t* next) {
  Port& p = g->ports[id];
  if (!p.used || p.kind != Kind::kTimer || p.recv_task != g_task) return false;
  if (!p.armed) return true;
  if (p.deadline <= now) {
    p.armed = false;
    Msg* m = message_storage(24);
#if defined(__OHOS__) && !defined(NDEBUG)
    // Record lateness at the timer scan. The tiny interval from scan to
    // enqueue is not attributed to timer oversleep. Do not change message
    // contents, timer policy, or resample time under the IPC lock.
    const auto late = static_cast<unsigned __int128>(now-p.deadline) *
                      commpage::g_timebase_numer / commpage::g_timebase_denom;
    m->timing_ns = late >= UINT64_MAX ? UINT64_MAX : uint64_t(late)+1;
#endif
    m->body_len = 24;  // mk_timer_expire_msg_t: header + 3 x uint64
    if (!m->packed) m->body = static_cast<uint8_t*>(shm::alloc(24));
    m->dest_right = R_SEND;
    enqueue(id, m);
  } else if (p.deadline < *next) {
    *next = p.deadline;
  }
  return true;
}
bool g_watch_started = false;
ReadyHook g_hook = nullptr;
ReadyHooks g_ready_hooks;
PressureHook g_pressure_hook = nullptr;
int pressure_input = -1;

pressure::HostSample memory_snapshot() {
  const int fd=open("/proc/meminfo",O_RDONLY|O_CLOEXEC);
  if (fd<0) return {};
  char text[2048]{};
  const auto size=read(fd,text,sizeof(text)-1);
  close(fd);
  return size>0 ? pressure::HostSample::parse(text) : pressure::HostSample{};
}

static uint32_t battery_state() {
  return mac_hardware::battery_state(mac_hardware::read());
}

// One watcher for the session. Sample outside the IPC lock. Never share
// client callback pointers with another port or run guest code here.
static void poll_battery(uint32_t state) {
  IpcHold hold;
  for (auto& b:g->batteries) {
    if (!b.active || b.state==state) continue;
    const auto id=b.notifier.live(g->ports), dest=b.wake.live(g->ports), service=b.service.live(g->ports);
    if (!id || !dest || !service) continue;
    b.state=state;
    if (b.queued) continue; // client re-reads the current gauge
    auto* m=message_storage(12+sizeof b.event,1);
    m->lifecycle_notice=true;
    m->id=53;
    m->dest_right=R_SEND;
    m->complex=true;
    m->reply_port=id;
    m->reply_incarnation=b.notifier.incarnation;
    m->ndesc=1;
    m->body_len=sizeof b.event;
    if (!m->packed) {
      m->descs=shm::make<Desc>();
      m->body=static_cast<uint8_t*>(shm::alloc(sizeof b.event));
    }
    m->descs[0].port=service;
    m->descs[0].incarnation=b.service.incarnation;
    m->descs[0].right=R_SEND;
    ++g->ports[service].srights;
    memcpy(m->body,&b.event,sizeof b.event);
    b.queued=m;
    enqueue(dest,m);
  }
}

// Only the initial native child reads the dedicated session channel.
// Subscribers use their existing Mach watch thread, outside the IPC lock.
void* pressure_main(void*) {
  g->host_pressure.store(pressure::normal, std::memory_order_release);
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  const bool reduced = getenv("MINE_TEST_RESERVE_MEMORY") != nullptr;
  const bool budget = reduced || getenv("MINE_TEST_CACHE_PRESSURE") != nullptr;
  const bool survey = getenv("MINE_TEST_CACHE_SURVEY") != nullptr;
  const bool measured_pressure=budget && getenv("MINE_TEST_LOCAL_SERVICES");
  if (budget) ILOG(kLoad, "macOS desktop pressure enabled reduced=%d", int(reduced));
#else
  constexpr bool budget = false;
#endif
  pressure::DesktopPressure<kMaxTasks> local{};
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  {
    const char* pretrim = getenv("MINE_TEST_CACHE_PRETRIM");
    local.early = budget && (!pretrim || strcmp(pretrim, "0") != 0);
  }
  if (local.early) ILOG(kLoad,"macOS desktop pressure early enabled");
#endif
  unsigned cursor=0;
  using Probe=pressure::ResidentProbe;
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
  const bool ledger=measured_pressure && getenv("MINE_TEST_SERVICE_MEMORY");
#else
  constexpr bool ledger=false;
#endif
  const bool adaptive=ledger && local.early;
  const bool paging=adaptive && getenv("MINE_TEST_IDLE_PAGEOUT");
  pressure::SessionTrim trim{};
  unsigned fresh=0,reused=0,missing=0,notices=0,sustained_ticks=0,recovery_checks=0;
  bool host_normal=true;
  bool pte_logged=false;
  if (adaptive) {
    const auto initial=memory_snapshot();
    if (initial.valid_ptes) {
      g->pte_baseline_kib.store(initial.page_tables,std::memory_order_release);
      g->pte_current_kib.store(initial.page_tables,std::memory_order_release);
      const uint8_t init_pte=pressure::pte_pressure_level(initial.total,initial.page_tables);
      g->pte_pressure.store(init_pte,std::memory_order_release);
      ILOG(kLoad,"macOS pte pressure level=%u hostPteMiB=%llu capMiB=%llu baseMiB=%llu",
           unsigned(init_pte),(unsigned long long)(initial.page_tables>>10),
           (unsigned long long)(pressure::pte_cap_kib(initial.total)>>10),
           (unsigned long long)(initial.page_tables>>10));
      pte_logged=true;
    }
  }
  for (;;) {
    bool tick=false;
    uint8_t note=0;
    if (budget) {
      // Keep exit processing and ledger sampling alive during a host
      // event, and allow sustained healthy MemAvailable to clear a stale
      // warning/critical latch if the host never sends a follow-up NORMAL.
      iosurface::ClientExit::collect(true);
      pollfd input{pressure_input,POLLIN,0};
      int rc=poll(&input,1,500);
      if (rc<0 && errno==EINTR) continue;
      if (rc<0) break;
      tick=rc==0;
    }
    if (!tick) {
      ssize_t n = recv(pressure_input, &note, 1, 0);
      if (n < 0 && errno == EINTR) continue;
      if (n != 1) break;
      if (note != pressure::normal && note != pressure::warning && note != pressure::critical) continue;
      host_normal=note==pressure::normal;
      if (paging) g->idle_gate.until.store(0,std::memory_order_release);
      g->host_pressure.store(note, std::memory_order_release);
      g->guest_pressure.store(0, std::memory_order_release);
      g->trim_active.store(!host_normal && adaptive,std::memory_order_release);
      g->hold_until.store(0,std::memory_order_release);
      g->tight_until.store(0,std::memory_order_release);
      trim={};
      sustained_ticks=0;
      recovery_checks=0;
      local.host_event();
      fresh=reused=missing=notices=0;
      if (!host_normal) {
        (void)shm::trim_idle();
        if (budget) iosurface::ClientExit::collect(true);
      }
    }
    pressure::PoolOwner owner{};
    pressure::DesktopUsage footprint{};
    bool warned=false,subscribed=false;
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    const bool was_large=local.large;
    if (tick) owner=proc::sample_service_memory(footprint,adaptive);
    if (!measured_pressure) footprint={};
#endif
    if (tick && mac_hardware::source) {
      mac_hardware::drain();
      poll_battery(battery_state());
    }
    if (tick && !host_normal) {
      if (++sustained_ticks%4==0) {
        (void)shm::trim_idle();
        if (adaptive) {
          const auto host=memory_snapshot();
          if (host.valid_ptes) {
            const uint8_t prev_pte=g->pte_pressure.load(std::memory_order_relaxed);
            const uint8_t next_pte=pressure::pte_pressure_level(host.total,host.page_tables);
            const uint64_t base_pte=g->pte_baseline_kib.load(std::memory_order_relaxed);
            g->pte_current_kib.store(host.page_tables,std::memory_order_release);
            g->pte_pressure.store(next_pte,std::memory_order_release);
            if (!pte_logged || next_pte!=prev_pte) {
              pte_logged=true;
              ILOG(kLoad,"macOS pte pressure level=%u hostPteMiB=%llu capMiB=%llu baseMiB=%llu",
                   unsigned(next_pte),(unsigned long long)(host.page_tables>>10),
                   (unsigned long long)(pressure::pte_cap_kib(host.total)>>10),
                   (unsigned long long)(base_pte>>10));
            }
            if (next_pte>=2 && (next_pte>prev_pte || next_pte>=3))
              (void)request_pte_trim();
          }
          if (pressure::host_pressure_healthy(host)) {
            if (++recovery_checks>=5) {
              host_normal=true;
              recovery_checks=0;
              sustained_ticks=0;
              if (paging) g->idle_gate.until.store(0,std::memory_order_release);
              g->host_pressure.store(pressure::normal,std::memory_order_release);
              g->guest_pressure.store(0,std::memory_order_release);
              g->trim_active.store(false,std::memory_order_release);
              g->hold_until.store(0,std::memory_order_release);
              g->tight_until.store(0,std::memory_order_release);
              trim={};
              local.host_event();
              fresh=reused=missing=notices=0;
              ILOG(kLoad,"macOS host memory pressure recovered availMiB=%llu",
                   (unsigned long long)(host.available>>10));
              tick=false;
              note=pressure::normal;
            }
          } else {
            recovery_checks=0;
          }
        }
      }
      if (!host_normal) continue;
    }
    if (tick && adaptive) {
      const auto host=memory_snapshot();
      const auto now=drag_meter::nanos(CLOCK_MONOTONIC);
      const uint8_t prev_pte=g->pte_pressure.load(std::memory_order_relaxed);
      const uint8_t next_pte=host.valid_ptes ? pressure::pte_pressure_level(host.total,host.page_tables) : 0;
      uint64_t base_pte=g->pte_baseline_kib.load(std::memory_order_relaxed);
      if (host.valid_ptes) {
        g->pte_current_kib.store(host.page_tables,std::memory_order_release);
        if (!base_pte || (footprint.live<=5 && host.page_tables<base_pte)) {
          base_pte=host.page_tables;
          g->pte_baseline_kib.store(base_pte,std::memory_order_release);
        }
      }
      g->pte_pressure.store(next_pte,std::memory_order_release);
      if (host.valid_ptes && (!pte_logged || next_pte!=prev_pte)) {
        pte_logged=true;
        ILOG(kLoad,"macOS pte pressure level=%u hostPteMiB=%llu capMiB=%llu baseMiB=%llu",
             unsigned(next_pte),(unsigned long long)(host.page_tables>>10),
             (unsigned long long)(pressure::pte_cap_kib(host.total)>>10),
             (unsigned long long)(base_pte>>10));
      }
      if (next_pte>=2 && (next_pte>prev_pte || next_pte>=3))
        (void)request_pte_trim();
      const bool was_active=trim.active;
      const auto previous=trim.hold_until;
      trim.update(footprint,host,now);
      // Revalidate with this tick's host sample before touching any
      // subscriber. The early path never changes admission or suspension.
      if (!trim.allow_pool(owner,now)) owner={};
      // An incomplete read must not erase a recent observation or
      // refresh its timestamp. decode() expires it after two seconds.
      if (const auto sample=pressure::GuestPressure::encode(host, trim.active, now))
        g->guest_pressure.store(sample,std::memory_order_release);
      if (paging) {
        auto& gate=g->idle_gate;
        gate.update(footprint,host,now);
        if ((local.ticks+1)%60==0) {
          ILOG(kLoad,"macOS idle checks samples=%u idle=%u allowed=%u drained=%u resident=%u",
               gate.samples.load(),gate.idle.load(),gate.allowed.load(),gate.drained.load(),gate.resident.load());
          ILOG(kLoad,"macOS idle paging open=%d attempts=%u acceptedKiB=%u failed=%u slow=%u",
               int(gate.open(now)),gate.attempts.load(),gate.accepted_kib.load(),
               gate.failed.load(),gate.slow.load());
        }
      }
      g->trim_active.store(trim.active,std::memory_order_release);
      g->hold_until.store(trim.hold_until,std::memory_order_release);
      g->tight_until.store(trim.tight_until,std::memory_order_release);
      if (was_active!=trim.active || previous!=trim.hold_until ||
          (trim.active && (local.ticks+1)%20==0)) {
        const auto advised=g->volatile_advised.exchange(0,std::memory_order_relaxed);
        ILOG(kLoad,"macOS cache trim active=%d paced=%d live=%u measured=%u privateMiB=%llu pendingMiB=%llu availMiB=%llu freeMiB=%llu volatileKiB=%llu",
             int(trim.active),int(trim.held(trim.hold_until,now)),footprint.live,footprint.measured,
             (unsigned long long)(footprint.measured_kib()>>10),(unsigned long long)(footprint.pending_kib>>10),
             (unsigned long long)(host.available>>10),(unsigned long long)(host.free>>10),
             (unsigned long long)(advised>>10));
        if (reclaim::adaptive())
          ILOG(kLoad,"macOS reclaim totals rings=%u slots=%u errors=%u advisedKiB=%llu returnedKiB=%llu unknownKiB=%llu",
               g->reclaim_registrations.load(),g->reclaim_slots.load(),g->reclaim_errors.load(),
               (unsigned long long)(g->reclaim_bytes.load()>>10),
               (unsigned long long)(g->reclaim_resident.load()>>10),
               (unsigned long long)(g->reclaim_unknown.load()>>10));
      }
    }
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    iosurface::OwnerSample surface{};
    bool surface_subscriber=false,surface_warned=false;
    if (tick && adaptive && (local.ticks+1)%local.surface_interval==0)
      surface=iosurface::pressure_owner();
#endif
    // Snapshot a bounded group, read outside the IPC and process locks,
    // then revalidate each creation serial before requesting a hint.
    Probe probes[8]{};
    unsigned count=0;
    if (tick && local.high) {
      {
        shm::Hold hold(g->lock);
        count=local.select_probes(g->tasks,g->task_hi,cursor,probes);
      }
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
      if (ledger) proc::pressure_samples(probes,count);
#endif
      if (!ledger) for (unsigned j=0;j<count;++j) {
        auto& probe=probes[j];
        const int host=proc::host_pid_of(probe.pid);
        if (host<=0) continue;
        task_memory::Sample sample{};
        if (task_memory::read_status(host, sample) && (sample.anon >> 10) <= UINT32_MAX)
          probe.anon = static_cast<uint32_t>(sample.anon >> 10);
      }
    }
    unsigned occupied=0, restored=0, growth=0, largest=0;
    unsigned before=0,after=0,escalated=0;
    int32_t follow_pid=0;
    int32_t largest_pid=0;
    unsigned listeners = 0, sleeping = 0;
    // Task slots have a fixed address for the life of the shared mapping.
    // Update the sequence under the IPC lock, then wake outside it. A
    // recycled slot can get a harmless extra wake, never an old note.
    std::atomic<uint32_t>* wakes[kMaxTasks];
#if defined(MINE_ACCOUNT_WAITS)
    AccountSamples accounts;
    const auto account_now=tick ? drag_meter::nanos(CLOCK_MONOTONIC) : 0;
#endif
    {
      shm::Hold hold(g->lock);
      if (tick) {
#if defined(MINE_ACCOUNT_WAITS)
        accounts.collect(account_now);
#endif
        for (uint32_t i=0; i<g->task_hi; ++i) occupied+=g->tasks[i].used;
        local.tick(occupied,footprint,trim.active);
      }
      for (uint32_t i = 0; i < g->task_hi; ++i) {
        Task& task = g->tasks[i];
        if (!task.used || !task.memory_listener) continue;
        const Probe* probe=nullptr;
        for (unsigned j=0;j<count;++j)
          if (probes[j].slot==i && probes[j].identity==task.identity) { probe=&probes[j]; break; }
        if (probe && ledger) {
          if (local.distinct(*probe)) ++fresh;
          else {
            if (probe->stamp) ++reused;
            else ++missing;
            probe=nullptr;
          }
        }
        const unsigned anon=probe ? probe->anon : 0;
        auto level=tick ? local.take(i,task.identity,anon) : note;
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
        if (surface.task==int(i) && surface.pid==task.pid) {
          surface_subscriber=true;
          if (!level && local.surface_warning(i,task.identity,surface.epoch,
                                              surface.sole_kib,surface.active_kib)) {
            level=pressure::warning;
            surface_warned=true;
          }
        }
#endif
        if (tick && owner.task==int(i) && task.pid==owner.pid) {
          subscribed=true;
          uint8_t pool_level=pressure::warning;
          if (!level && local.pool_warning(i,task.identity,owner,&pool_level)) {
            level=pool_level;
            warned=true;
            if (pool_level==pressure::critical) escalated=task.pid;
          }
        }
        if (!level && probe && local.sample(i,task.identity,anon,&level,probe->idle_service)) {
          ++growth;
          if (level==pressure::critical) escalated=task.pid;
          if (anon>largest) { largest=anon; largest_pid=task.pid; }
        }
        if (!level) continue;
        if (tick && level==pressure::normal) {
          ++restored;
          if ((local.early || local.large) && anon) {
            before=local.clients[i].watermark;
            after=anon;
            follow_pid=task.pid;
          }
        }
        task.local_pressure.store(tick ? level : pressure::normal,std::memory_order_release);
        task.memory_pending.push(level);
        task.events.fetch_add(1, std::memory_order_release);
        if (task.waiters.load(std::memory_order_relaxed)) wakes[sleeping++] = &task.events;
        ++listeners;
      }
    }
    for (unsigned i = 0; i < sleeping; ++i) shm::futex_wake_all(wakes[i]);
    if (tick) {
#if defined(MINE_ACCOUNT_WAITS)
      for (unsigned i=0; i<accounts.count; ++i) {
        const auto& r=accounts.rows[i];
        ILOG(kLoad,"macOS account wait role=%u target=%u holder=%u state=%u ms=%llu "
             "dest=%u current=%u queued=%u carrier=%u transit=%u job=%u registered=%u",
             r.role,r.target,r.holder,r.state,(unsigned long long)r.ms,
             r.dest,r.current,r.queued,r.carrier,r.transit,r.job,r.registered);
      }
#endif
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
      if (warned || (adaptive && trim.active && local.ticks%20==0))
        ILOG(kLoad,"macOS pool trim pages=%u subscribed=%d warned=%d early=%d tight=%d missing=%u",
             owner.pages,subscribed,warned,owner.early,trim.held(trim.tight_until,drag_meter::nanos(CLOCK_MONOTONIC)),
             footprint.live-footprint.measured);
      if (surface.sole_kib>=128*1024 && (surface_warned || local.ticks%40==0))
        ILOG(kLoad,"macOS surface pressure guestPid=%d soleKiB=%llu activeKiB=%llu subscribed=%d warned=%d",
             surface.pid,(unsigned long long)surface.sole_kib,(unsigned long long)surface.active_kib,
             surface_subscriber,surface_warned);
#endif
#if defined(__OHOS__) && !defined(NDEBUG)
      if (survey) loader::sample_cache_residency();
      if (local.ticks && local.ticks%20==0) iosurface::report_owners();
      if (local.large!=was_large)
        ILOG(kLoad,"macOS desktop pressure footprint active=%d tasks=%u measured=%u live=%u KiB=%llu",
             int(local.large),occupied,footprint.measured,footprint.live,(unsigned long long)footprint.kib);
      if (escalated) ILOG(kLoad,"macOS desktop pressure critical guestPid=%u anonKiB=%u KiB=%llu",
                          escalated,largest,(unsigned long long)footprint.kib);
      if (warned || (owner.pid && local.ticks%20==0))
        ILOG(kLoad,"macOS desktop pressure pool guestPid=%d pages=%u KiB=%llu subscribed=%d warned=%d",
             owner.pid,owner.pages,(unsigned long long)owner.kib,subscribed,warned);
      if (follow_pid)
        ILOG(kLoad,"macOS desktop pressure follow guestPid=%d beforeKiB=%u afterKiB=%u",follow_pid,before,after);
#endif
      if (ledger) {
        notices+=growth;
        if (local.ticks%60==0 && (fresh || reused || missing || notices)) {
          ILOG(kLoad,"macOS resident samples fresh=%u reused=%u missing=%u notices=%u",
               fresh,reused,missing,notices);
          fresh=reused=missing=notices=0;
        }
      }
      if (local.ticks && local.ticks%60==0) loader::log_lazy_cache_stats();
      if (local.ticks && ((trim.active && local.ticks%4==0) ||
                          (local.busy && local.ticks%10==0) || local.ticks%20==0)) {
        const auto bytes=shm::trim_idle();
        if (bytes || (local.busy && local.ticks%120==0))
          ILOG(kLoad,"macOS idle IPC advisedKiB=%llu tasks=%u",(unsigned long long)(bytes>>10),occupied);
      }
      if (listeners) ILOG(kLoad,"macOS desktop pressure tasks=%u high=%d listeners=%u restored=%u growth=%u largestKiB=%u guestPid=%d",
                          occupied,int(local.high),listeners,restored,growth,largest,largest_pid);
    } else {
      ILOG(kLoad, "macOS memory pressure note=%u listeners=%u", unsigned(note), listeners);
    }
  }
  if (budget) iosurface::ClientExit::collect(false);
  g->idle_gate.until.store(0,std::memory_order_release);
  g->host_pressure.store(0, std::memory_order_release);
  g->guest_pressure.store(0, std::memory_order_release);
  g->trim_active.store(false,std::memory_order_release);
  g->hold_until.store(0,std::memory_order_release);
  g->tight_until.store(0,std::memory_order_release);
  return nullptr;
}

uint64_t now_abs() {
  return commpage::absolute_time();
}

void* timer_main(void*) {
  while (true) {
    uint32_t seq = g_timer_seq.load();
    uint64_t next = UINT64_MAX;
    {
      IpcHold h;
      uint64_t now = now_abs();
      if (g_timers_all) {
        for (uint32_t id = 1; id < g->port_hi; ++id) timer_look(id, now, &next);
      } else {
        uint32_t kept = 0;
        for (uint32_t k = 0; k < g_ntimers; ++k)
          if (timer_look(g_timers[k], now, &next)) g_timers[kept++] = g_timers[k];
        g_ntimers = kept;
      }
    }
    struct timespec ts, *tp = nullptr;
    if (next != UINT64_MAX) {
      uint64_t now = now_abs();
      uint64_t ns = next > now ? commpage::to_ns(next - now) : 0;
      ts = {static_cast<time_t>(ns / 1000000000), static_cast<long>(ns % 1000000000)};
      tp = &ts;
    }
    futex_private_wait(&g_timer_seq, seq, tp);
  }
  return nullptr;
}

void kick_timer() {
  if (!g_timer_started) {
    g_timer_started = true;
    pthread_t t;
    create_host_thread(&t, nullptr, timer_main, nullptr);
  }
  g_timer_seq.fetch_add(1);
  futex_private_wake(&g_timer_seq);
}

// Delivers this task's port notifications to kevent (in this process).
void* watch_main(void*) {
  Task& t = g->tasks[g_task];
  // One process-local buffer, bounded by the total knote count. No
  // allocation or TLS initialization under the global IPC lock.
  static ReadyHooks::Batch batch;
  const bool observe=reclaim::desktop(), drain=reclaim::drain_enabled();
  time_t next_sample=0, next_report=0;
  bool had_slots=false;
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
  const bool report=loader::macos_profile() && getenv("MINE_TEST_SERVICE_MEMORY");
  const bool paging=report && getenv("MINE_TEST_IDLE_PAGEOUT");
  uint64_t report_at=0, reclaim_due=0;
  int pte_trim_eligible=-1;  // -1 unknown, 0 skip (launchd/WindowServer/Dock), 1 eligible
  uint64_t pte_last_cpu_ns=0, pte_last_sample_ns=0, pte_next_trim_ns=0;
  unsigned pte_quiet_ticks=0;
  uint32_t pte_trim_seen=0;
  bool pte_trim_init=false;
#endif
#if defined(__OHOS__) && !defined(NDEBUG)
  // One staggered opportunity per watcher. Never inherit a parent's timer.
  uint64_t due=getenv("MINE_TEST_CACHE_SURVEY") ?
      drag_meter::nanos(CLOCK_MONOTONIC)+(30+getpid()%11)*1000000000ull : 0;
#endif
  while (true) {
    batch.count = 0;
    pressure::Pending pending{};
    PressureHook pressure_hook = nullptr;
    ReadyHook ready_hook = nullptr;
    uint32_t seq = 0;
    bool sleep_now = false, reap = false, network = false;
    RemoteMap map{};
    uint64_t object = 0;
    {
      // Draining the notification ring does not release ports or queue
      // wakeups. Mapping completion below still uses the full IpcHold.
      shm::Hold hold(g->lock);
      g->owner_site.store(__LINE__, std::memory_order_relaxed);
      if (t.remote_map.state == MapState::kQueued) {
        t.remote_map.state = MapState::kMapping;
        map = t.remote_map;
        object = g->ports[map.object_port].kobj_data;
      }
      if (t.ring_overflow) {
        // The full scan includes the queued subset. Drain that subset
        // here to avoid delivering a second copy from the ring.
        t.ring_overflow = false;
        t.ring_head = t.ring_tail;
        for (uint32_t id = 1; id < g->port_hi; ++id) {
          auto& p = g->ports[id];
          if (!p.used || p.hook_task != g_task) continue;
          if (p.hook_posted || p.head || p.kind == Kind::kSet)
            g_ready_hooks.capture(id, p.hook_cookie, batch);
          p.hook_posted = false;
        }
      }
      while (batch.count < 32 && t.ring_head != t.ring_tail) {
        uint32_t id = t.ring[t.ring_head];
        t.ring_head = (t.ring_head + 1) % kRing;
        Port& p = g->ports[id];
        if (p.used && p.hook_task == g_task && p.hook_posted) {
          p.hook_posted = false;
          g_ready_hooks.capture(id, p.hook_cookie, batch);
        }
      }
      ready_hook = g_hook;
      reap = t.reap_clients;
      t.reap_clients = false;
      network = t.network_pending;
      t.network_pending = false;
      if (t.memory_pending.count) {
        pending = t.memory_pending;
        t.memory_pending = {};
        pressure_hook = g_pressure_hook;
      }
      if (!pressure_hook && !object && batch.count == 0 && t.ring_head == t.ring_tail && !t.ring_overflow) {
        seq = t.events.load(std::memory_order_relaxed);
        t.waiters.fetch_add(1, std::memory_order_relaxed);
        sleep_now = true;
      }
    }
    if (object) {
      int kr = memobj::map_entry(object, &map.addr, map.size, map.mask, 1, map.offset, map.copy, map.prot, map.max_prot);
      IpcHold h;
      drop_send(map.object_port);
      t.remote_map.object_port = 0;
      t.remote_map.addr = map.addr;
      t.remote_map.result = kr;
      t.remote_map.state = MapState::kDone;
      shm::wake_all(&t.map_changed);
    }
    // Deliver guest pressure notifications first so latency stays minimal, then run
    // a bounded, re-validated volatile-object purge batch.
    if (pressure_hook) pressure_hook(pending);
    if (pending.latest(pressure::warning | pressure::critical)) {
      const auto bytes=vm::purge_volatile();
      if (bytes) g->volatile_advised.fetch_add(bytes,std::memory_order_relaxed);
    }
    if (ready_hook)
      for (uint32_t i = 0; i < batch.count; ++i) ready_hook(batch.cookies[i]);
    // A client close can call the GPU and VM. Deliver queued kevents
    // first and never enter IOKit with the IPC lock held.
    if (reap) iokit::reap_clients();
    // No socket, monitor or interface locks while holding the IPC lock.
    if (network) trap::net_resolver_changed();
    // Sample after
    // deliveries, outside g->lock. A concurrent flush/exec wins the lock.
    if (observe) {
      timespec now{};
      if (!clock_gettime(CLOCK_MONOTONIC,&now) && now.tv_sec>=next_sample) {
        next_sample=now.tv_sec+5;
        reclaim::Sample q{};
        if (drain) {
          reclaim::Batch b;
          int kr=reclaim::drain(b);
          if (b.slots || ((kr || b.total) && now.tv_sec>=next_report)) {
            next_report=now.tv_sec+30;
            ILOG(kLoad,"macOS deferred drain host=%d slots=%u cancelled=%u requestedKiB=%llu beforeKiB=%llu afterKiB=%llu unknownKiB=%llu totalKiB=%llu kr=%d",
                 int(getpid()),b.slots,b.cancelled,(unsigned long long)(b.bytes>>10),
                 (unsigned long long)(b.before>>10),(unsigned long long)(b.after>>10),
                 (unsigned long long)(b.unmeasured>>10),(unsigned long long)(b.total>>10),kr);
          }
        } else if (reclaim::sample(q) && (q.queued || had_slots || now.tv_sec>=next_report)) {
          had_slots=q.queued!=0;
          next_report=now.tv_sec+30;
          ILOG(kLoad,"macOS deferred poll task=%d host=%d queued=%u scanned=%u cancelled=%u invalid=%u freeKiB=%llu unmapKiB=%llu",
               int(g_task),int(getpid()),q.queued,q.scanned,q.cancelled,q.invalid,
               (unsigned long long)(q.free_bytes>>10),(unsigned long long)(q.unmap_bytes>>10));
        }
      }
    }
    int64_t timeout=observe ? 5000000000LL : -1;
    if (inherited_text::slot.deadline.load(std::memory_order_relaxed)) {
      inherited_text::slot.expire(inherited_text::now());
      if (timeout<0 || timeout>1000000000ll) timeout=1000000000ll;
    }
#if defined(__OHOS__) && !defined(NDEBUG)
    if (due && sleep_now) {
      const auto now=drag_meter::nanos(CLOCK_MONOTONIC);
      if (now<due) {
        if (timeout<0 || uint64_t(timeout)>due-now) timeout=due-now;
      } else {
        due=0;
        // No smaps walk on the notification thread. Include a small
        // service sample alongside the specific UI processes.
        bool selected=getpid()%32==0;
        {
          char name[32]{};
          size_t nlen = 0;
          if (task_memory::read_proc_file("/proc/self/comm", name, sizeof name, nlen)) {
            name[strcspn(name,"\n")]=0;
            for (auto s:{"Finder","WindowServer","launchd","Safari","Terminal","Dock"})
              if (!strcmp(s,name)) selected=true;
          }
        }
        pthread_t th;
        if (selected && !create_host_thread(&th,nullptr,loader::account_cache_view,nullptr))
          pthread_detach(th);
      }
    }
#endif
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
    // A busy notification ring can go longer than the 12 s sample
    // lifetime without sleeping. Check the same staggered deadline after
    // dispatch, outside the IPC lock, even if the next batch is ready.
    if (report) {
      const uint64_t now=drag_meter::nanos(CLOCK_MONOTONIC);
      const bool report_due=now>=report_at;
      if (report_due) {
        if (g->trim_active.load(std::memory_order_acquire) &&
            !pending.latest(pressure::warning | pressure::critical)) {
          const auto bytes=vm::purge_volatile();
          if (bytes) g->volatile_advised.fetch_add(bytes,std::memory_order_relaxed);
        }
      }
      // One opportunity per staggered report. If an event wins, let the
      // next natural idle point take it. Do not accumulate work or wake
      // the watcher just for reclamation. Zero means channel unavailable.
      if (report_due || reclaim_due) {
        const auto level=g->host_pressure.load(std::memory_order_acquire);
        const bool pressure_now=level==pressure::warning || level==pressure::critical ||
            (level==pressure::normal && trimming_caches());
        if (!pressure_now || !reclaim::adaptive()) reclaim_due=0;
        else if (report_due) reclaim_due=reclaim::generation();
        if (reclaim_due && sleep_now && t.events.load(std::memory_order_acquire)==seq) {
          reclaim::Batch b{};
          const int kr=reclaim::drain(b,true,reclaim_due);
          reclaim_due=0;
          if (kr && kr!=14) g->reclaim_errors.fetch_add(1,std::memory_order_relaxed);
          if (b.slots) {
            g->reclaim_slots.fetch_add(b.slots,std::memory_order_relaxed);
            g->reclaim_bytes.fetch_add(b.bytes,std::memory_order_relaxed);
            g->reclaim_unknown.fetch_add(b.unmeasured,std::memory_order_relaxed);
            if (b.before>b.after)
              g->reclaim_resident.fetch_add(b.before-b.after,std::memory_order_relaxed);
          }
        }
      }
      if (report_due) {
        proc::publish_service_memory();
        trap::net_poll_link();
      }
      if (!pte_trim_init) {
        pte_trim_seen = g->pte_trim_gen.load(std::memory_order_acquire);
        pte_trim_init = true;
      }
      const uint32_t trim_gen = g->pte_trim_gen.load(std::memory_order_acquire);
      const bool urgent_trim = (trim_gen != pte_trim_seen);
      if (report_due || urgent_trim) {
        // Reclaim lazy_rx and file_ro VmPTEs in CPU-idle processes.
        // Core interactive processes (WindowServer/Dock) stay hot.
        if (pte_trim_eligible < 0) {
          pte_trim_eligible = 1;
          if (proc::self_pid() <= 1) {
            pte_trim_eligible = 0;
          } else {
            char name[32]{};
            size_t nlen = 0;
            if (task_memory::read_proc_file("/proc/self/comm", name, sizeof name, nlen)) {
              name[strcspn(name, "\n")] = 0;
              if (!strcmp(name, "launchd") || !strcmp(name, "WindowServer") || !strcmp(name, "Dock"))
                pte_trim_eligible = 0;
            }
          }
        }
        const uint8_t pte_lvl = g->pte_pressure.load(std::memory_order_acquire);
        const bool tight_12g = pressure::runtime_tier().floor_kib == (2048ull << 10);
        const bool trim_allowed = (pte_trim_eligible == 1) ||
                                  (pte_lvl >= 1 && proc::self_pid() == 1);
        const uint32_t min_chunks =
            (pte_trim_eligible == 0)
                ? (pte_lvl >= 2 ? 8u : 32u)
                : ((tight_12g || pte_lvl >= 1) ? 4u : 6u);
        const unsigned need_ticks =
            (pte_trim_eligible == 0) ? 1u
                                     : ((tight_12g || pte_lvl >= 1) ? 1u : 2u);
        const uint64_t cpu_limit_ns =
            (pte_lvl >= 2) ? 40000000ull
                           : (pte_lvl >= 1 ? 20000000ull : 15000000ull);
        const uint64_t cooldown_ns =
            (pte_trim_eligible == 0)
                ? (pte_lvl >= 3 ? 2000000000ull : (pte_lvl >= 2 ? 4000000000ull : 12000000000ull))
                : (pte_lvl >= 3 ? 2000000000ull
                                : (pte_lvl >= 2 ? 3500000000ull
                                                : (pte_lvl >= 1 ? 8000000000ull
                                                                : (tight_12g ? 15000000000ull : 25000000000ull))));
        if (urgent_trim) pte_trim_seen = trim_gen;
        if (trim_allowed && loader::lazy_mapped_chunks() >= min_chunks) {
          timespec cts{};
          if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &cts) == 0) {
            const uint64_t cpu_ns = uint64_t(cts.tv_sec) * 1000000000ull + uint64_t(cts.tv_nsec);
            const uint64_t wall_dt = (pte_last_sample_ns && now >= pte_last_sample_ns)
                                         ? (now - pte_last_sample_ns)
                                         : 0;
            const uint64_t cpu_dt = (pte_last_sample_ns && cpu_ns >= pte_last_cpu_ns)
                                        ? (cpu_ns - pte_last_cpu_ns)
                                        : UINT64_MAX;
            const bool quiet_now =
                urgent_trim
                    ? (wall_dt >= 250000000ull && cpu_dt <= wall_dt / 10)
                    : (wall_dt >= 250000000ull && cpu_dt < cpu_limit_ns);
            if (quiet_now) {
              ++pte_quiet_ticks;
            } else if (report_due) {
              pte_quiet_ticks = 0;
            }
            if (report_due || wall_dt >= 250000000ull) {
              pte_last_cpu_ns = cpu_ns;
              pte_last_sample_ns = now;
            }
            const bool ready_to_trim = urgent_trim ? quiet_now : (pte_quiet_ticks >= need_ticks);
            if (ready_to_trim && now >= pte_next_trim_ns &&
                sleep_now && t.events.load(std::memory_order_acquire) == seq) {
              (void)loader::trim_idle_ptes();
              pte_quiet_ticks = 0;
              pte_next_trim_ns = now + cooldown_ns;
            }
          }
        } else if (trim_allowed && report_due) {
          pte_quiet_ticks = 0;
        }
      }
      if (report_due) {
        // Never page out on the exec path, in the admission queue or
        // while delivering events. A concurrent wake takes precedence.
        if (paging && sleep_now && t.events.load(std::memory_order_acquire)==seq)
          proc::pageout_idle_service(g->idle_gate,t.events,seq);
        const uint8_t cadence_pte = g->pte_pressure.load(std::memory_order_acquire);
        report_at=now+(cadence_pte>=1 ? 1500000000ull+(getpid()%500)*1000000ull
                                      : 3500000000ull+(getpid()%1000)*1000000ull);
      }
      if (timeout<0 || uint64_t(timeout)>report_at-now) timeout=report_at-now;
    }
#endif
    if (sleep_now) {
      shm::wait(&t.events, seq, timeout);
      t.waiters.fetch_sub(1, std::memory_order_relaxed);
    }
  }
  return nullptr;
}

// With g->lock held, publish readiness only after the worker starts.
void start_watch() {
  if (g_watch_started) return;
  pthread_t th;
  if (create_host_thread(&th, nullptr, watch_main, nullptr) != 0) return;
  pthread_detach(th);
  g_watch_started = true;
  g->tasks[g_task].ipc_watch_ready = true;
}

int new_task(int32_t pid) {
  for (int t = 0; t < kMaxTasks; ++t) {
    Task& tk = g->tasks[t];
    if (tk.used) continue;
    // task_destroy has cleared the names before releasing the slot.
    memset(static_cast<void*>(&tk), 0, sizeof tk);
    tk.used = true;
    tk.pid = pid;
    tk.identity = (++g->next_task_serial << 32) | static_cast<uint32_t>(t);
    tk.name_next = 0x10;
    tk.name_hi = 0x10;
    if (static_cast<uint32_t>(t + 1) > g->task_hi) g->task_hi = static_cast<uint32_t>(t + 1);
    // Fixed names: task, host, host_priv, clock.
    tk.task_port = alloc_port(Kind::kKobj);
    g->ports[tk.task_port].kobj = mig::Kobj::kTask;
    g->ports[tk.task_port].kobj_data = static_cast<uint64_t>(t);
    struct { uint32_t name, id; } fixed[] = {{kTaskName, tk.task_port}, {kHostName, g->host_port},
                                             {kHostPrivName, g->host_priv_port}, {kClockName, g->clock_port}};
    for (auto& f : fixed) {
      alloc_name_in(t, f.name);
      Entry* e = entry_in(t, f.name);
      e->port = f.id;
      e->send_urefs = 1;
      set_rev(t, f.id, index_of(f.name));
      g->ports[f.id].srights++;
    }
    return t;
  }
  return -1;
}

}  // namespace

// ---- public -------------------------------------------------------------------------------

void bind_pressure_input(int fd) { pressure_input = fd; }
bool report_login_stall(bool window) { return boot::notify_login_stall(pressure_input,window); }
void report_boot_failure() {
  const bool sent = boot::report(pressure_input);
  logf("macOS first child unavailable, recovery notice sent=%d", int(sent));
}
bool host_memory_normal() {
  return g && g->host_pressure.load(std::memory_order_acquire)==pressure::normal;
}
bool pace_new_window(uint64_t now) {
  return g && pressure::SessionTrim::held(g->hold_until.load(std::memory_order_acquire),now);
}
bool trimming_caches() {
  return g && g->trim_active.load(std::memory_order_acquire);
}
bool launch_headroom_low(uint64_t now) {
  return g && (!host_memory_normal() ||
               pressure::SessionTrim::held(g->tight_until.load(std::memory_order_acquire),now));
}
static pressure::GuestPressure guest_memory_sample() {
  const auto word = g ? g->guest_pressure.load(std::memory_order_acquire) : 0;
  if (word) {
    auto sample = pressure::GuestPressure::decode(word, drag_meter::nanos(CLOCK_MONOTONIC));
    if (sample.available >= 0) return sample;
  }
  // Before the first tick or if the watcher stops, read a fresh sample.
  // MemFree alone does not include reclaimable pages and must not raise
  // a critical pressure indication when MemAvailable cannot be read.
  const auto host = memory_snapshot();
  const int pct = host_memory_stats::percent(host.available,host.total);
  return {pct>=0 ? pct : host_memory_stats::level(),false};
}
static uint32_t memory_notification() {
  uint32_t note = g ? g->host_pressure.load(std::memory_order_acquire) : 0;
  if (note == pressure::normal && unsigned(g_task) < kMaxTasks)
    note = g->tasks[g_task].local_pressure.load(std::memory_order_acquire);
  return note;
}
int memory_available_percent() {
  return guest_memory_sample().reported(memory_notification());
}
uint64_t memory_available_bytes(uint64_t resident) {
  const auto ram = host_memory_stats::capacity();
  const auto word = g ? g->guest_pressure.load(std::memory_order_acquire) : 0;
  const auto sample = pressure::GuestPressure::decode(word, drag_meter::nanos(CLOCK_MONOTONIC));
  if (sample.available < 0 || sample.level(memory_notification()) != pressure::normal) {
    // Use exact bytes under pressure. A rounded percentage (even 0%)
    // cannot tell us how many bytes are still available.
    const auto host = memory_snapshot();
    if (host.total && host.available <= (UINT64_MAX >> 10))
      return host_memory_stats::remaining_bytes(ram, resident, host.available << 10);
  }
  return host_memory_stats::remaining_bytes(ram, resident);
}
uint64_t self_memory_available_bytes() {
  task_memory::Sample s{};
  return task_memory::read_status(getpid(), s) ? memory_available_bytes(s.rss) : 0;
}
uint32_t memory_pressure_level() {
  return guest_memory_sample().level(memory_notification());
}
uint8_t pte_pressure_level() {
  return g ? g->pte_pressure.load(std::memory_order_acquire) : 0;
}
uint64_t pte_current_kib() {
  return g ? g->pte_current_kib.load(std::memory_order_acquire) : 0;
}
uint64_t pte_baseline_kib() {
  return g ? g->pte_baseline_kib.load(std::memory_order_acquire) : 0;
}
bool request_pte_trim() {
  if (!g) return false;
  const uint64_t now = drag_meter::nanos(CLOCK_MONOTONIC);
  const uint8_t lvl = g->pte_pressure.load(std::memory_order_acquire);
  const uint64_t min_gap = lvl >= 3 ? 1000000000ull : 2000000000ull;
  uint64_t prev = g->pte_trim_last_ns.load(std::memory_order_acquire);
  if (prev && now >= prev && now - prev < min_gap) return false;
  if (!g->pte_trim_last_ns.compare_exchange_strong(prev, now, std::memory_order_acq_rel)) return false;
  g->pte_trim_gen.fetch_add(1, std::memory_order_release);
  std::atomic<uint32_t>* wakes[kMaxTasks];
  unsigned nw = 0;
  {
    shm::Hold hold(g->lock);
    const unsigned lim = g->task_hi < kMaxTasks ? g->task_hi : kMaxTasks;
    for (unsigned i = 0; i < lim; ++i) {
      auto& tk = g->tasks[i];
      if (!tk.used || !tk.waiters.load(std::memory_order_acquire)) continue;
      tk.events.fetch_add(1, std::memory_order_release);
      wakes[nw++] = &tk.events;
    }
  }
  for (unsigned i = 0; i < nw; ++i) shm::wake_all(wakes[i]);
  return true;
}

// Snapshot before acquiring the process-table lock. Multiple eligible
// requestors fall back to ordinary launchd scheduling.
pane_dependency::Caller queued_pane_client(pane_dependency::Service kind, uint64_t now) {
  if (!kind || kind>=pane_dependency::Count) return {};
  if (pane_dependency::check_first_message(kind)) {
    auto& links=g->pane_bindings[kind];
    pane_dependency::FirstMessage pending{};
    {
      shm::Hold hold(g->lock);
      const auto client=pane_dependency::service_client(*g,g_task,links,now,kind);
      if (client.pid) return client;
      pending=pane_dependency::FirstMessage::snapshot(*g,g_task,links,now,true);
    }
    if (!pending.pid) return {};
    // Neither the IPC nor the process lock is held. No polling or
    // renewed deadline. An interruption leaves scheduling to launchd.
    const timespec delay{0,1000000L};
    if (nanosleep(&delay,nullptr)) return {};
    shm::Hold hold(g->lock);
    timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC,&ts)) return {};
    const auto after=uint64_t(ts.tv_sec)*1000000000ull+ts.tv_nsec;
    if (after<now) return {};
    return pending.finish(*g,g_task,links,after);
  }
  shm::Hold hold(g->lock);
  const auto& bindings=g->pane_bindings[kind];
  const auto caller=kind==pane_dependency::CommunicationTrust
      ? pane_dependency::trust_client(*g,g_task,bindings,g->calendar_request,g->calendar_activity,now)
      : pane_dependency::service_client(*g,g_task,bindings,now,kind);
#ifndef NDEBUG
  if (kind==pane_dependency::CommunicationTrust) {
    static unsigned attempts{};
    if (++attempts<=6) {
      const auto agent=g->calendar_request.queued(*g,g_task);
      ILOG(kLoad,"macOS service lookup job=%u attempt=%u sender=%d via=%d queued=%d",
           unsigned(kind),attempts,caller.pid,caller.via_pid,agent.pid);
    }
  }
  if (kind==pane_dependency::Reminders) {
    static unsigned attempts{};
    if (++attempts<=24) {
      for (const auto& link:bindings) {
        if (!link.identity) continue;
        const auto queued=link.queued(*g,g_task);
        ILOG(kLoad,"macOS service pending job=%u attempt=%u task=%d queued=%d work=%d chosen=%d ageMs=%llu",
             unsigned(kind),attempts,link.task,queued.pid,link.queued(*g,g_task,true).pid,caller.pid,
             (unsigned long long)(now>=link.bound_ns ? (now-link.bound_ns)/1000000 : 0));
      }
    }
  }
#endif
  return caller;
}

#if defined(MINE_ACCOUNT_WAITS)
void account_wait_image(std::string_view image) {
  const auto role=account_wait::role(image);
  shm::Hold hold(g->lock);
  auto& task=g->tasks[g_task];
  clear_account_waits(task);
  if (account_wait::observe(role))
    for (auto& route:account_routes) route={};
  task.account_role=role;
}
#endif

bool watch_pressure(PressureHook hook) {
  shm::Hold hold(g->lock);
  start_watch();
  if (!g_watch_started) return false;
  g_pressure_hook = hook;
  g->tasks[g_task].memory_listener = true;
  return true;
}

// Subscribe before sampling the route. Keep the task subscribed until
// exec: a concurrent query can consume the first change before delivery.
// Never create a thread just to serve a poll-only client.
void watch_network() {
  auto& listener = g->tasks[g_task].network_listener;
  if (listener.load(std::memory_order_acquire)) return;
  shm::Hold hold(g->lock);
  listener.store(true, std::memory_order_release);
}

void network_changed() {
  IpcHold hold;
  for (uint32_t slot = 0; slot < g->task_hi; ++slot) {
    Task& task = g->tasks[slot];
    if (!task.used || !task.network_listener.load(std::memory_order_relaxed) || task.network_pending) continue;
    task.network_pending = true;
    if (task.ipc_watch_ready) signal_task(task);
  }
}

#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
// Simple periodic daemons may never register a knote. Their exec sample
// otherwise expires even when every other task can report its own usage.
// Reuse the normal per-task watcher, with the same fork reset and lock.
void watch_service_sleep() {
  if (!loader::macos_profile() || !getenv("MINE_TEST_SERVICE_MEMORY")) return;
  shm::Hold hold(g->lock);
  start_watch();
}
#endif

void init(int32_t pid) {
#if defined(__OHOS__) && !defined(NDEBUG)
  g_drag_timing = getenv("MINE_TEST_DRAG_TIMING") != nullptr;
#endif
  g = shm::make<Ipc>();
#if defined(MINE_MAC_FILEPORTS)
  fileports=shm::make<Fileports>();
  fileports->init();
  ILOG(kLoad,"macOS fileports available=%u",fileports->capacity);
#endif
  g_names_all = shm::make<Entry>(static_cast<size_t>(kMaxTasks) * kMaxNames);
  g_rev_all = shm::make<uint16_t>(static_cast<size_t>(kMaxTasks) * kMaxPorts);
  g->port_hi = 1;
  g->port_free_head = 0;
  g->port_free_tail = 0;
  struct { uint32_t* slot; mig::Kobj kind; } globals[] = {
      {&g->host_port, mig::Kobj::kHost}, {&g->host_priv_port, mig::Kobj::kHostPriv},
      {&g->clock_port, mig::Kobj::kClock}, {&g->calendar_clock_port, mig::Kobj::kClock},
      {&g->processor_set_port, mig::Kobj::kProcessorSet}};
  for (auto& x : globals) {
    *x.slot = alloc_port(Kind::kKobj);
    g->ports[*x.slot].kobj = x.kind;
  }
  g->ports[g->calendar_clock_port].kobj_data=1;
  {
    IpcHold h;
    g_task = new_task(pid);
  }
  if (pressure_input >= 0) {
    pthread_t th;
    if (create_host_thread(&th, nullptr, pressure_main, nullptr) == 0) {
      pthread_detach(th);
      ILOG(kLoad, "macOS memory pressure listener ready");
    } else {
      close(pressure_input);
      pressure_input = -1;
    }
  }
}

int current_task() { return g_task; }

void publish_reclaim_buffer(int32_t expected_pid) {
  // The query reads the published pair only. Never enter the process's
  // VM or take its private ring lock from an IPC critical section.
  reclaim::Guard guard;
  shm::Hold hold(g->lock);
  auto& task=g->tasks[g_task];
  if (!task.used || task.pid!=expected_pid) return;
  if (!task.reclaim_addr && reclaim::state.address && reclaim::state.pressure_managed)
    g->reclaim_registrations.fetch_add(1,std::memory_order_relaxed);
  task.reclaim_addr=reclaim::state.address;
  task.reclaim_size=reclaim::state.size;
}

bool is_current_task_port(uint32_t name) {
  if (name == kTaskName) return true;
  uint64_t data = 0;
  return kobject_of(name, &data, true) == mig::Kobj::kTask &&
         static_cast<int>(data) == g_task;
}

int task_create_for_spawn(int32_t pid, int parent, unsigned* inherited_mask) {
  if (inherited_mask) *inherited_mask=0;
  IpcHold h;
  // Snapshot parent validity before a new task can reuse its slot.
  const bool inherit = parent >= 0 && parent < kMaxTasks && g->tasks[parent].used;
  int t = new_task(pid);
  if (t < 0 || !inherit) return t;
  // Special and registered ports are inherited: each copy holds a send right.
  for (unsigned i=1; i<kExceptionTypes; ++i) {
    const auto& action=g->tasks[parent].actions[i];
    if (const auto id=action.right.live(g->ports)) {
      ++g->ports[id].srights;
      g->tasks[t].actions[i]=action;
    }
  }
  for (int i = 0; i < 3; ++i) {
    const auto right = g->tasks[parent].registered[i];
    if (const uint32_t id = right.live(g->ports)) {
      g->tasks[t].registered[i] = right;
      if (inherited_mask) *inherited_mask |= 1u << i;
      g->ports[id].srights++;
    }
  }
  for (int i = 0; i < 16; ++i) {
    const auto right = g->tasks[parent].special[i];
    if (const uint32_t id = right.live(g->ports)) {
      g->tasks[t].special[i] = right;
      g->ports[id].srights++;
    }
  }
  return t;
}

void become_task(int t) {
  // In a new process (after fork): this process is task t; helper threads restart.
  g_task = t;
  mac_hardware::after_fork();
  if (pressure_input >= 0) {
    close(pressure_input);
    pressure_input = -1;
  }
  g_pressure_hook = nullptr;
  g_wakes = nullptr;
  g_gone_surfaces = nullptr;
  g_timer_started = false;
  g_watch_started = false;
  g_ntimers = 0;
  g_timers_all = false;
}

// All paths below hold the IPC lock. A receive handoff resets mscount;
// save the original count and consume the last sender notification only
// after the recovery message has taken ownership of the receive right.
static void release_sends(RegisteredPort port, uint32_t count) {
  if (count) drop_send(port.live(g->ports),count);
}

static void release_receiver(RegisteredPort port, uint32_t sends, bool wake_self=true) {
  if (!port.live(g->ports)) return;
  auto& p=g->ports[port.id];
  const auto mscount=p.mscount;
  RegisteredPort final{};
  if (sends && p.ns_notify && int64_t(p.srights)<=sends) {
    final={p.ns_notify,p.ns_version};
    p.ns_notify=0;
  }
  release_sends(port,sends);
  if (port.live(g->ports)) kill_port(port.id,wake_self);
  if (final.id) notify(final.live(g->ports),70,mscount);
}

// Detach first: recursively destroying queued descriptors may invalidate
// other names, including coalesced rights in the very same task.
static void destroy_name_locked(int t, uint32_t index, Entry& e, bool exiting) {
  const Entry old=e;
  const RegisteredPort port{old.port,port_version(old.port)};
  const auto dn=detach_name(t,index,e);
  if (port.live(g->ports)) {
    if (old.pset) destroy_set(port.id,!exiting);
    else if (old.recv) release_receiver(port,old.send_urefs,!exiting);
    else release_sends(port,old.send_urefs);
    if (old.sonce && port.live(g->ports))
      for (uint32_t i=0;i<old.sonce;++i) notify_send_once(port.id);
  }
  if (const auto target=dn.live(g->ports); target && (!exiting || g->ports[target].recv_task!=t))
    notify(target,65,name_of(index));
}

// Call under the same IPC lock as destruction. Never schedule a later
// discard against an address that a newly allocated task can already own.
// Only already-cleared, whole pages can be returned. A refused hint
// must not dirty a sparse reverse table just to write more zeroes.
template<class Remove>
static size_t release_task_pages(int t, uint32_t high, size_t page, Remove remove) {
  if (high <= 4096 || high > kMaxNames || (page != 4096 && page != 16384)) return 0;
  size_t total = 0;
  auto interior = [&](void* base, size_t length) {
    const auto p = reinterpret_cast<uintptr_t>(base);
    const auto start = (p + page-1) & ~(page-1);
    const auto end = (p + length) & ~(page-1);
    if (end > start && remove(reinterpret_cast<void*>(start), end-start)) total += end-start;
  };
  const auto list = names(t);
  interior(list.low, sizeof(Entry)*NameTable::common);
  interior(list.tail, sizeof(Entry)*(high-NameTable::common));
  interior(rev(t), sizeof(uint16_t)*kMaxPorts);
  return total;
}

void task_destroy(int t, int32_t expected_pid) {
  if (t<0 || t>=kMaxTasks) return;
  iosurface::ClientExit mappings; // destruct after h flushes port drops
  IpcHold h;
  Task& tk = g->tasks[t];
  // A second faulting thread or a reaper may finish after the slot
  // has been recycled. Guest PIDs are unique for this session. Check
  // the owner while holding the same IPC lock used by new_task().
  if (!tk.used || tk.pid != expected_pid) return;
#if defined(MINE_ACCOUNT_WAITS)
  clear_account_waits(tk);
#endif
  drop_send(tk.remote_map.object_port);
  tk.remote_map = {};
  shm::wake_all(&tk.map_changed);
  const auto tbl = names(t);
  uint32_t hi = tk.name_hi;
  if (hi > kMaxNames) hi = kMaxNames;
  for (uint32_t i = 0x10; i < hi; ++i) {
    Entry& e = tbl[i];
    if (!e.used) continue;
    destroy_name_locked(t,i,e,true);
  }
  for (uint32_t i = 0; i < 0x10; ++i) {
    Entry& e = tbl[i];
    if (!e.used) continue;
    destroy_name_locked(t,i,e,true);
  }
  for (const auto& right : tk.special) drop_send(right.live(g->ports));
  for (const auto& right : tk.registered) drop_send(right.live(g->ports));
  for (const auto& action : tk.actions) drop_send(action.right.live(g->ports));
  // Its threads and semaphores go with it (whoever else holds a right has a dead name).
  while (uint32_t id = tk.owned_head) {
    owner_unlink(id);
    kill_port(id);
  }
  tk.owned = 0;
  if (tk.name_port) kill_port(tk.name_port);
  kill_port(tk.task_port);
  tk.reclaim_addr=tk.reclaim_size=0;
  mappings.take(t,true);
  if (hi > 4096) {
    const auto bytes = release_task_pages(t,hi,sysconf(_SC_PAGESIZE),[](void* address, size_t length) {
      return madvise(address,length,MADV_REMOVE)==0;
    });
#if defined(__OHOS__) && !defined(NDEBUG)
    ILOG(kLoad, "macOS IPC exit names=%u releasedRangeKiB=%zu",hi,bytes>>10);
#else
    (void)bytes;
#endif
  }
  tk.used = false;
}

// Inspect receive rights, not the kernel objects owned by this task.
// The process table is unlocked here. Verify the slot and guest PID again.
template<class Table, class Entries, class NamedSends>
static ServiceQueues inspect_service_queues(const Table& table, int t, int32_t pid, const Entries& names, NamedSends named_sends) {
  ServiceQueues out{};
  const auto& task = table.tasks[t];
  if (!task.used || task.pid != pid || task.name_hi > kMaxNames || task.name_hi < 0x10) return out;
  out.pending = task.remote_map.state != MapState::kIdle || task.ring_overflow || task.ring_head != task.ring_tail;
  for (uint32_t i = 0x10; i < task.name_hi; ++i) {
    const auto& e = names[i];
    if (!e.used || !e.recv || e.pset) continue;
    if (!e.port || e.port >= table.port_hi) return {};
    const auto& port = table.ports[e.port];
    if (!port.used || !port.alive || port.recv_task != t) return {};
    if (port.head || port.count || port.hook_posted) out.pending = true;
    const uint32_t notify = port.pd_notify;
    bool backed = false;
    if (notify && notify != e.port && notify < table.port_hi) {
      const auto& dest = table.ports[notify];
      const int receiver = dest.recv_task;
      backed = dest.used && dest.alive && dest.incarnation == port.pd_version &&
               receiver >= 0 && receiver < kMaxTasks &&
               table.tasks[receiver].used && table.tasks[receiver].pid == 1;
    }
    out.recoverable |= backed;
    if (backed || port.srights <= 0 || uint32_t(port.srights) <= e.send_urefs) continue;
    out.unbacked = true;
    // Rights carried by queued messages and kernel-held references have
    // no ordinary name in another task. Count only proven senders here.
    uint64_t resolved = e.send_urefs;
    if (!port.ref_overflow) {
      for (unsigned j = 0; j < port.nref_tasks; ++j) {
        const int holder = port.ref_tasks[j];
        if (holder == t || holder < 0 || holder >= kMaxTasks || !table.tasks[holder].used) continue;
        const uint32_t n = named_sends(holder, e.port);
        if (!n) continue;
        resolved += n;
        if (table.tasks[holder].pid == 1) out.manager = true;
        else out.client = true;
      }
    }
    if (resolved != uint32_t(port.srights)) out.unresolved = true;
  }
  out.valid = true;
  return out;
}

ServiceQueues service_queues(int t, int32_t pid, unsigned max_names) {
  if (t < 0 || t >= kMaxTasks || pid <= 1) return {};
  shm::Hold hold(g->lock);
  if (g->tasks[t].name_hi>max_names) return {};
  return inspect_service_queues(*g, t, pid, names(t), [](int peer, uint32_t id) -> uint32_t {
    const uint32_t idx = rev(peer)[id];
    if (!idx || idx >= g->tasks[peer].name_hi || idx >= kMaxNames) return 0;
    const Entry& e = names(peer)[idx];
    return e.used && e.port == id ? e.send_urefs : 0;
  });
}

#if defined(__OHOS__) && !defined(NDEBUG)
// A send right is evidence of a possible producer, not a pending RPC.
// Restrict work under the IPC lock and never inspect the message body.
WaitPort inspect_wait(uint32_t name) {
  WaitPort result{};
  shm::Hold hold(g->lock);
  const auto* e = entry(name);
  if (!e || (!e->recv && !e->pset) || !e->port || e->port >= kMaxPorts) return {};
  const auto& root = g->ports[e->port];
  result.valid = true;
  result.set = e->pset;
  result.members = e->pset ? root.nmembers : 1;
  result.waiters = root.waiters.load(std::memory_order_relaxed);
  const auto generation = trap::startup_generation();
  if (!e->pset && generation) {
    result.local_once = e->sonce;
    inspect_history(result,e->port,generation);
  }
  result.truncated |= result.members > 32;
  for (uint32_t i=0; i<result.members && i<32; ++i) {
    const auto id = e->pset ? root.members[i] : e->port;
    if (!id || id >= kMaxPorts) { result.truncated = true; continue; }
    const auto& p = g->ports[id];
    result.queued += p.count;
    result.delivered += p.seqno;
    if (p.srights > 0) result.sends += p.srights;
    result.truncated |= p.ref_overflow;
    for (unsigned j=0; j<p.nref_tasks && j<Port::kInlineRefTasks; ++j) {
      const int t = p.ref_tasks[j];
      if (t == g_task || t<0 || t>=kMaxTasks || !g->tasks[t].used) continue;
      const auto idx = rev(t)[id];
      if (!idx || idx>=g->tasks[t].name_hi || idx>=kMaxNames) continue;
      const auto& ref = names(t)[idx];
      if (!ref.used || !ref.send_urefs || ref.port != id) continue;
      if (result.clients < 4) result.peers[result.clients] = g->tasks[t].pid;
      ++result.clients;
    }
  }
  return result;
}
#endif

int32_t pid_of_task(int t) {
  IpcHold h;
  if (t < 0 || t >= kMaxTasks || !g->tasks[t].used) return -1;
  return g->tasks[t].pid;
}

uint32_t task_port_name(int t) {
  // A send right to task t's task port in this task's space.
  IpcHold h;
  if (t < 0 || t >= kMaxTasks || !g->tasks[t].used) return 0;
  uint32_t id = g->tasks[t].task_port;
  g->ports[id].srights++;
  return insert(id, R_SEND);
}

int task_create_identity_token(int t, uint32_t* name) {
  IpcHold h;
  if (t < 0 || t >= kMaxTasks || !g->tasks[t].used) return 4;  // KERN_INVALID_ARGUMENT
  uint32_t id = alloc_port(Kind::kKobj);
  if (!id) return 6;  // KERN_RESOURCE_SHORTAGE
  Port& port = g->ports[id];
  if (t == g_task) start_watch();
  port.kobj = mig::Kobj::kTaskIdentityToken;
  port.kobj_data = g->tasks[t].identity;
  port.srights = 1;
  *name = insert(id, R_SEND);
  return 0;
}

int task_identity_token_get_task_port(uint64_t identity, uint32_t flavor, uint32_t* name) {
  constexpr uint32_t kControl = 0, kName = 3;
  if (flavor > kName) return 4;  // KERN_INVALID_ARGUMENT
  const uint32_t t = static_cast<uint32_t>(identity);
  if (flavor == kControl && t != static_cast<uint32_t>(g_task)) {
    // For this guest service, use the system image and the entitlement shipped
    // with its executable. The guest signature reader is not a trust evaluator
    // for executables from writable application or data paths.
    char value[8];
    if (proc::cred().euid != 0 ||
        strcmp(g_exe_path, "/System/Library/CoreServices/coreservicesd") != 0 ||
        !trap::entitlement(g_exe_path, "com.apple.system-task-ports.token.control", value, sizeof value) ||
        strcmp(value, "true") != 0)
      return 53;  // KERN_DENIED
  }
  IpcHold h;
  if (t >= kMaxTasks || !g->tasks[t].used || g->tasks[t].identity != identity)
    return 56;  // KERN_NOT_FOUND
  Task& task = g->tasks[t];
  uint32_t id;
  if (flavor == kControl) {
    id = task.task_port;
  } else if (flavor == kName) {
    if (!task.name_port) {
      const uint32_t port = alloc_port(Kind::kKobj);
      if (!port) return 6;  // KERN_RESOURCE_SHORTAGE
      g->ports[port].kobj = mig::Kobj::kTaskNameOnly;
      g->ports[port].kobj_data = t;
      task.name_port = port;
    }
    id = task.name_port;
  } else {
    // A limited port for read and inspect needs its own set of allowed operations.
    return 46;  // KERN_NOT_SUPPORTED
  }
  g->ports[id].srights++;
  *name = insert(id, R_SEND);
  return 0;
}

// Resolve both names in the same IPC critical section. Identity tokens
// outlive tasks, so matching the low task-slot bits alone is insufficient.
MemoryRights memory_ownership_rights(uint32_t destination, uint64_t handle, uint32_t owner) {
  IpcHold h;
  auto sent = [](uint32_t name) -> const Port* {
    const auto* e = entry(name);
    if (!e || !e->send_urefs || e->dead_urefs || !e->port || e->port == kDead) return nullptr;
    const auto& p = g->ports[e->port];
    return p.used && p.alive ? &p : nullptr;
  };
  MemoryRights rights{MemoryOwner::None};
  if (owner) {
    const auto* p = sent(owner);
    if (!p) return {};
    if (p->kind == Kind::kKobj &&
        (p->kobj == mig::Kobj::kTask || p->kobj == mig::Kobj::kTaskIdentityToken)) {
      const auto t = static_cast<uint32_t>(p->kobj_data);
      if (t >= kMaxTasks || !g->tasks[t].used) return {};
      const auto& task = g->tasks[t];
      if (p->kobj == mig::Kobj::kTaskIdentityToken) {
        if (task.identity != p->kobj_data) return {};
      } else if (p->kobj_data != t || &g->ports[task.task_port] != p) return {};
      rights.owner = t == unsigned(g_task) ? MemoryOwner::Self : MemoryOwner::Other;
    }
  }
  const auto* p = sent(destination);
  if (p && p->kind == Kind::kKobj && p->kobj == mig::Kobj::kMemEntry && p->kobj_data == handle)
    rights.ledger = memobj::named_ledger(handle);
  return rights;
}

int task_map_memory_entry(uint32_t task, uint32_t object, uint64_t* addr, uint64_t size,
                          uint64_t mask, uint64_t offset, bool copy, int prot, int max_prot) {
  int target;
  uint64_t target_identity;
  {
    IpcHold h;
    Entry* task_right = entry(task);
    Entry* memory_right = entry(object);
    if (!task_right || !task_right->send_urefs || !memory_right || !memory_right->send_urefs)
      return 4;  // KERN_INVALID_ARGUMENT
    const Port& task_port = g->ports[task_right->port];
    Port& memory = g->ports[memory_right->port];
    if (task_port.kobj != mig::Kobj::kTask || memory.kobj != mig::Kobj::kMemEntry)
      return 4;
    target = static_cast<int>(task_port.kobj_data);
    Task& t = g->tasks[target];
    if (!t.ipc_watch_ready) return 46;  // KERN_NOT_SUPPORTED
    target_identity = t.identity;
    RemoteMap& request = t.remote_map;
    if (request.state == MapState::kDone) {
      const Task& sender = g->tasks[static_cast<uint32_t>(request.sender)];
      if (!sender.used || sender.identity != request.sender) request = {};
    }
    if (request.state != MapState::kIdle) return 6;  // KERN_RESOURCE_SHORTAGE
    memory.srights++;
    request = {MapState::kQueued, g->tasks[g_task].identity, memory_right->port,
               *addr, size, mask, offset, copy, prot, max_prot, 0};
    shm::wake_all(&t.events);
  }

  Task& t = g->tasks[target];
  bool waited = false;
  while (true) {
    uint32_t seq;
    {
      IpcHold h;
      if (!t.used || t.identity != target_identity) return 37;  // KERN_TERMINATED
      RemoteMap& request = t.remote_map;
      if (request.state == MapState::kDone) {
        *addr = request.addr;
        int kr = request.result;
        request = {};
        return kr;
      }
      if (waited && request.state == MapState::kQueued) {
        drop_send(request.object_port);
        request = {};
        return 49;  // KERN_OPERATION_TIMED_OUT
      }
      seq = t.map_changed.load(std::memory_order_relaxed);
    }
    waited = !shm::wait(&t.map_changed, seq, 1000000000);
  }
}

int special_port_get(int t, int which, uint32_t* name) {
  IpcHold h;
  *name = 0;
  if (t < 0 || t >= kMaxTasks || which < 0 || which >= 16) return 4;
  const auto& special = g->tasks[t].special[which];
  uint32_t id = carried_port(special.id,special.incarnation);
  // TASK_KERNEL_PORT, TASK_NAME_PORT, TASK_INSPECT_PORT, TASK_READ_PORT: the task port
  if (which == 1 || which == 3 || which == 5 || which == 6) id = g->tasks[t].task_port;
  if (which == 2) id = g->host_port;           // TASK_HOST_PORT
  if (!id) return 0;
  if (id == kDead || !g->ports[id].alive) { *name = kDead; return 0; }
  g->ports[id].srights++;
  *name = insert(id, R_SEND);
  return 0;
}

int special_port_set(int t, int which, uint32_t name) {
  IpcHold h;
  if (t < 0 || t >= kMaxTasks || which < 0 || which >= 16) return 4;
  uint32_t id = 0;
  if (name && name != kDead) {
    Entry* e = entry(name);
    if (!e || (!e->send_urefs && !e->recv)) return 17;
    id = e->port;
    g->ports[id].srights++;
  }
  drop_send(g->tasks[t].special[which].live(g->ports));
  g->tasks[t].special[which] = {id,port_version(id)};
  return 0;
}

int host_special_get(int which, uint32_t* name) {
  IpcHold h;
  *name = 0;
  uint32_t id = 0;
  if (which == 1) id = g->host_port;
  else if (which == 2) id = g->host_priv_port;
  else if (which > 0 && which < 64) {
    const auto& special = g->host_special[which];
    id = carried_port(special.id,special.incarnation);
  }
  else return 4;
  if (!id) return 0;
  if (id == kDead || !g->ports[id].alive) { *name = kDead; return 0; }
  g->ports[id].srights++;
  *name = insert(id, R_SEND);
  return 0;
}

// Public coalition_notification.defs: one-way message 5300, NDR,
// 64-bit coalition id and 32-bit flags, packed on four-byte boundaries.
static void pack_coalition_notice(uint8_t* body, uint64_t id) {
  constexpr uint8_t ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
  const uint32_t flags = 0;
  memcpy(body, ndr, sizeof ndr);
  memcpy(body + 8, &id, sizeof id);
  memcpy(body + 16, &flags, sizeof flags);
}

void coalition_empty(uint64_t id) {
  IpcHold h;
  constexpr unsigned kHostCoalition = 22;
  const auto dest = g->host_special[kHostCoalition].live(g->ports);
  if (!dest || dest >= g->port_hi) return;
  const Port& p = g->ports[dest];
  if (!p.used || !p.alive || p.recv_task < 0 || p.recv_task >= kMaxTasks ||
      !g->tasks[p.recv_task].used || g->tasks[p.recv_task].pid != 1) return;
  Msg* m = lifecycle_message(5300, R_SEND, 20);
  pack_coalition_notice(m->body, id);
  enqueue(dest, m);
}

int host_special_set(int which, uint32_t name) {
  IpcHold h;
  if (which <= 2 || which >= 64) return 4;
  uint32_t id = 0;
  if (name && name != kDead) {
    Entry* e = entry(name);
    if (!e || (!e->send_urefs && !e->recv)) return 17;
    id = e->port;
    g->ports[id].srights++;
  }
  drop_send(g->host_special[which].live(g->ports));
  g->host_special[which] = {id,port_version(id)};
  return 0;
}

// Recheck the destination name after MIG dispatch drops the IPC lock.
static bool registered_target(int t, uint32_t remote) {
  const Entry* e = entry(remote);
  return t >= 0 && t < kMaxTasks && g->tasks[t].used && e && e->send_urefs &&
         e->port == g->tasks[t].task_port;
}

int registered_lookup(int t, uint32_t remote, uint32_t names[3]) {
  IpcHold h;
  if (!registered_target(t, remote)) return 4;
  for (int i = 0; i < 3; ++i) {
    const auto right = g->tasks[t].registered[i];
    const auto id = right.live(g->ports);
    if (!id) {
      names[i] = right.id ? kDead : 0;
      continue;
    }
    ++g->ports[id].srights;
    names[i] = insert(id, R_SEND);
  }
  return 0;
}

// Resolve the entire request first, take the new references, then
// publish and release the old set. Repeated names hold one send per
// slot. A bad name must leave the previous version and counts intact.
static int registered_update_locked(int t, int first, const uint32_t* names,
                                    uint32_t count, int length) {
  RegisteredPort next[3]{}, old[3]{};
  for (uint32_t i = 0; i < count; ++i) {
    if (!names[i] || names[i] == kDead) continue;
    const Entry* e = entry(names[i]);
    if (!e || !e->port || e->port == kDead || (!e->send_urefs && !e->recv)) return 17;
    const Port& p = g->ports[e->port];
    if (!p.used || !p.alive) return 17;
    next[i] = {e->port, p.incarnation};
  }
  for (int i = 0; i < length; ++i) {
    if (next[i].id) ++g->ports[next[i].id].srights;
    old[i] = g->tasks[t].registered[first + i];
    g->tasks[t].registered[first + i] = next[i];
  }
  for (int i = 0; i < length; ++i) drop_send(old[i].live(g->ports));
  return 0;
}

int registered_replace(int t, uint32_t remote, const uint32_t* names, uint32_t count) {
#if defined(__OHOS__) && !defined(NDEBUG)
  // Only report changes in slot occupancy. Never log names, port IDs
  // or message data. Emit after unlocking, at most eight per process.
  static const bool observe=getenv("MINE_TEST_PORT_LIFECYCLE")!=nullptr;
  static unsigned notes=0;
  unsigned before=0, after=0;
  int32_t target=0;
  const auto mask=[t]() {
    unsigned bits=0;
    for (unsigned i=0;i<3;++i)
      if (g->tasks[t].registered[i].live(g->ports)) bits |= 1u<<i;
    return bits;
  };
#endif
  {
    IpcHold h;
    if (count > 3 || (count && !names) || !registered_target(t, remote)) return 4;
#if defined(__OHOS__) && !defined(NDEBUG)
    if (observe && notes<8) before=mask();
#endif
    if (int rc=registered_update_locked(t, 0, names, count, 3)) return rc;
#if defined(__OHOS__) && !defined(NDEBUG)
    if (observe && notes<8 && before!=(after=mask())) {
      target=g->tasks[t].pid;
      ++notes;
    }
#endif
  }
#if defined(__OHOS__) && !defined(NDEBUG)
  if (target) ILOG(kLoad,"macOS port register pid=%d before=%u after=%u",target,before,after);
#endif
  return 0;
}

int registered_set(int t, int which, uint32_t name) {
  IpcHold h;
  if (t < 0 || t >= kMaxTasks || !g->tasks[t].used || which < 0 || which >= 3) return 4;
  return registered_update_locked(t, which, &name, 1, 1);
}

#if defined(MINE_MAC_FILEPORTS)
// Called under the IPC lock. A failed copyout must leave neither a usable
// Mach name nor a reference in the bounded file queue.
static int publish_fileport(int fd, uint64_t name_out) {
  if (!vm::range_in_guest(name_out, sizeof(uint32_t))) return EFAULT;
  const auto token=fileports->put(fd);
  if (!token) return errno;
  const auto id=alloc_port(Kind::kKobj);
  auto& p=g->ports[id];
  p.kobj=mig::Kobj::kFileport;
  p.kobj_data=token;
  p.srights=1;
  const auto name=insert(id,R_SEND);
  if (!name) { drop_send(id); return ENFILE; }
  if (copy_local(reinterpret_cast<void*>(name_out), &name, sizeof name) != sizeof name) {
    free_name(name);
    drop_send(id);
    return EFAULT;
  }
  return 0;
}

int fileport_create(int fd, uint64_t name_out) {
#if defined(MINE_DESKTOP_PROBE)
  unsigned used = 0, peak, capacity, attempts, failures;
  bool report;
  int error;
  {
    IpcHold h;
    error = publish_fileport(fd, name_out);
    capacity = fileports->capacity;
    for (unsigned i = 0; i < capacity; ++i) used += fileports->tokens[i] != 0;
    attempts = ++fileports->attempts;
    failures = error ? ++fileports->failures : fileports->failures;
    // Account separately so a run of bad copyouts cannot hide the
    // first exhausted pool. Keep the aggregate counters in the log.
    const unsigned bucket = unsigned(error) < 128 ? unsigned(error) : 128u;
    report = desktop_probe::sample(++fileports->by_error[bucket]) ||
             (used > fileports->peak && (used == capacity || !(used % 8)));
    if (used > fileports->peak) fileports->peak = used;
    peak = fileports->peak;
  }
  if (report)
    ILOG(kLoad, "macOS compat fileport used=%u peak=%u capacity=%u attempts=%u failures=%u errno=%d",
         used, peak, capacity, attempts, failures, error);
  return error;
#else
  IpcHold h;
  return publish_fileport(fd, name_out);
#endif
}

int fileport_take(uint32_t name) {
  IpcHold h;
  Entry* e=entry(name);
  if (!e || e->dead_urefs || !e->send_urefs || !e->port || e->port==kDead) { errno=EINVAL; return -1; }
  const auto& p=g->ports[e->port];
  if (!p.alive || p.kind!=Kind::kKobj || p.kobj!=mig::Kobj::kFileport) { errno=EINVAL; return -1; }
  return fileports->get(p.kobj_data);
}
#endif

int fileport_for_spawn(uint32_t name,uint64_t& token) {
  token=0;
#if defined(MINE_MAC_FILEPORTS)
  IpcHold h;
  const auto* e=entry(name);
  if (!e || e->dead_urefs || !e->send_urefs || !e->port || e->port==kDead)
    return darwin::EINVAL_;
  const auto& p=g->ports[e->port];
  if (!p.alive || p.kind!=Kind::kKobj || p.kobj!=mig::Kobj::kFileport ||
      !fileports->valid(p.kobj_data)) return darwin::EINVAL_;
  token=p.kobj_data;
  return 0;
#else
  (void)name;
  return darwin::ENOTSUP_;
#endif
}

int install_spawn_fileport(uint64_t token,int target,bool setexec) {
#if defined(MINE_MAC_FILEPORTS)
  if (unsigned(target)>=macpipe::limit || trap::reserved_endpoint(target)) return darwin::EBADF_;
  if (setexec) {
    // Check before vacating an occupied target. Keep monitor/close paths
    // outside the IPC lock and recheck the generation at actual reception.
    {
      IpcHold h;
      if (!fileports->valid(token)) return darwin::EINVAL_;
    }
    if (trap::net_close_fd(target)<0 && errno!=EBADF) return darwin::err(errno);
  }
  int from;
  {
    IpcHold h;
    from=fileports->get(token,setexec ? target : -1);
    if (from<0) return darwin::err(errno);
  }
  macpipe::forget(from);
  if (from==target) return fcntl(from,F_SETFD,0)<0 ? darwin::err(errno) : 0;
  // SETEXEC can only miss its slot if the host descriptor table changed.
  // Never silently replace an unrelated descriptor in that case.
  const int error=setexec ? darwin::EBUSY_ :
      (trap::net_duplicate_fd(from,target,-1)<0 ? darwin::err(errno) : 0);
  trap::net_close_fd(from);
  return error;
#else
  (void)token; (void)target; (void)setexec;
  return darwin::ENOTSUP_;
#endif
}

static uint32_t create_object_port(mig::Kobj kind, uint64_t data, uint64_t* thread_key) {
  if (kind == mig::Kobj::kIoIterator || kind == mig::Kobj::kIoInterest ||
      (kind == mig::Kobj::kIoConnect && !(data & gpu::kEventPortTag))) return 0;
  IpcHold h;
  uint32_t id = kind==mig::Kobj::kTaskStats || kind==mig::Kobj::kVoucher ?
                try_alloc_port(Kind::kKobj) : alloc_port(Kind::kKobj);
  if (!id) return 0;
  g->ports[id].kobj = kind;
  if (kind == mig::Kobj::kThread) data = (uint64_t(port_version(id)) << 32) | id;
  g->ports[id].kobj_data = data;
  g->ports[id].srights = 1;
  const bool owned = kind == mig::Kobj::kThread || kind == mig::Kobj::kSemaphore;
  if (owned) owner_link(g_task, id);
  const uint32_t name = insert(id, R_SEND);
  if (thread_key && name != kDead) __atomic_store_n(thread_key, data, __ATOMIC_RELEASE);
  // insert released the send right. Handle-backed ports already ran their
  // release hook. A thread or semaphore has no such hook and still owns a port.
  if (!owned || name != kDead) return name;
  kill_port(id);
  return 0;
}

uint32_t kobject_port(mig::Kobj kind, uint64_t data) {
  return create_object_port(kind, data, nullptr);
}

uint32_t thread_port_create(uint64_t& key) {
  __atomic_store_n(&key, 0, __ATOMIC_RELEASE);
  return create_object_port(mig::Kobj::kThread, 0, &key);
}

static uint32_t owned_thread(uint64_t key) {
  const auto id = uint32_t(key);
  if (!id || id >= kMaxPorts || carried_port(id, uint32_t(key >> 32)) != id) return 0;
  const auto& p = g->ports[id];
  return p.kind == Kind::kKobj && p.kobj == mig::Kobj::kThread && p.owner_task == g_task ? id : 0;
}

// Only the calling thread may update its binding. The stable IPC key
// survives deallocation and reuse of its task-local thread name.
static thread_local uint64_t bound_voucher_key=0;

static void bind_thread_voucher(Port& thread, uint32_t voucher) {
  const auto prev=carried_port(thread.thread_voucher,thread.voucher_version);
  thread.thread_voucher=voucher;
  thread.voucher_version=port_version(voucher);
  bound_voucher_key=voucher ? thread.kobj_data : 0;
  drop_send(prev);
}

void clear_worker_voucher(uint64_t key) {
  if (!key || key!=bound_voucher_key) return;
  IpcHold hold;
  if (const auto id=owned_thread(key)) bind_thread_voucher(g->ports[id],0);
  else bound_voucher_key=0;
}

static int set_thread_voucher(ThreadHost* caller, Port& dest, uint32_t name, uint32_t disp) {
  uint32_t id=0;
  uint8_t right=R_NONE;
  if ((disp!=17 && disp!=19 && disp!=20) || !copyin(name,disp,&id,&right)) return 17;
  if (id==kDead) id=0;
  if (id && (g->ports[id].kind!=Kind::kKobj || g->ports[id].kobj!=mig::Kobj::kVoucher)) {
    release_right(id,right);
    id=0;
  }
  const auto key=caller ? __atomic_load_n(&caller->thread_key,__ATOMIC_ACQUIRE) : 0;
  const auto thread=owned_thread(key);
  if (!thread || &dest!=&g->ports[thread] ||
      (id && g->ports[id].kobj_data!=proc::self_persona())) {
    drop_send(id);
    return 4;
  }
  bind_thread_voucher(dest,id);
  return 0;
}

bool set_self_voucher(ThreadHost* caller,uint32_t name) {
  if (!caller) return false;
  IpcHold hold;
  const auto id=owned_thread(__atomic_load_n(&caller->thread_key,__ATOMIC_ACQUIRE));
  if (!id) return false;
  if (name) {
    const auto* e=entry(name);
    if (!e || !e->send_urefs || !e->port || e->port>=kMaxPorts) return false;
    const auto& p=g->ports[e->port];
    if (!p.alive || p.kind!=Kind::kKobj || p.kobj!=mig::Kobj::kVoucher) return false;
  }
  return !set_thread_voucher(caller,g->ports[id],name,19 /* COPY_SEND */);
}

uint32_t thread_port_copyout(uint64_t key) {
  IpcHold hold;
  const auto id = owned_thread(key);
  if (!id) return 0;
  ++g->ports[id].srights;
  const auto name = insert(id, R_SEND);
  return name == kDead ? 0 : name;
}

// Reserve bit 63 for shared events. A lifetime token must survive
// transfer but not the recycling of either a task or a port.
uint32_t io_client_port(uint64_t* token, bool* sweep) {
  static_assert(kMaxPorts == 65536);
  IpcHold h;
  auto& t = g->tasks[g_task];
  // Do not start a new watcher just to collect abandoned clients.
  *sweep = !t.ipc_watch_ready && t.reap_clients;
  if (*sweep) t.reap_clients = false;
  const auto id = alloc_port(Kind::kKobj);
  auto& p = g->ports[id];
  p.kobj = mig::Kobj::kIoConnect;
  p.kobj_data = (uint64_t(p.incarnation) << 16) | id;
  p.io_owner = t.identity;
  p.srights = 1;
  *token = p.kobj_data;
  return insert(id, R_SEND);
}

bool io_client_alive(uint64_t token) {
  const auto id = static_cast<uint16_t>(token);
  if (!id || token >> 48) return false;
  IpcHold h;
  const auto& p = g->ports[id];
  return p.used && p.alive && p.kind == Kind::kKobj &&
         p.kobj == mig::Kobj::kIoConnect && p.kobj_data == token &&
         p.io_owner == g->tasks[g_task].identity;
}

uint64_t battery_interest(uint32_t wake, uint32_t service, uint64_t node, const uint64_t (&refs)[8]) {
  const auto state=battery_state();
  IpcHold hold;
  auto* w=entry(wake);
  auto* s=entry(service);
  if (!w || w->dead_urefs || (!w->recv && !w->send_urefs) ||
      g->ports[w->port].kind!=Kind::kNormal || !s || s->dead_urefs || !s->send_urefs) return 0;
  const auto& source=g->ports[s->port];
  if (source.kind!=Kind::kKobj || source.kobj!=mig::Kobj::kIoObject || source.kobj_data!=node) return 0;
  for (auto& b:g->batteries) {
    if (b.notifier.id) continue;
    const auto id=try_alloc_port(Kind::kKobj);
    if (!id) break;
    auto& p=g->ports[id];
    p.kobj=mig::Kobj::kIoInterest;
    p.kobj_data=&b-g->batteries;
    p.srights=1;
    ++g->ports[w->port].srights;
    ++g->ports[s->port].srights;
    b.notifier={id,p.incarnation};
    b.wake={w->port,port_version(w->port)};
    b.service={s->port,port_version(s->port)};
    b.event={12,160,{},0xe0024100,0}; // kIOPMMessageBatteryStatusHasChanged
    memcpy(b.event.refs,refs,sizeof refs);
    b.state=state;
    return (uint64_t(p.incarnation)<<32)|id;
  }
  return 0;
}

// Copy the immutable result before taking the IPC lock. No private
// pointers cross tasks. Only the cursor and the last-right release
// need to serialize with a read; no object ports are made inside it.
uint32_t io_iterator_port(const int* items, size_t count) {
  if (count > UINT32_MAX || (count && !items)) return 0;
  auto* copy = count ? shm::make<int>(count) : nullptr;
  if (count) memcpy(copy, items, count * sizeof(int));
  IpcHold h;
  const uint32_t id = alloc_port(Kind::kKobj);
  auto& p = g->ports[id];
  p.kobj = mig::Kobj::kIoIterator;
  p.kobj_data = (uint64_t(p.incarnation) << 32) | id;
  p.io_items = copy;
  p.io_count = static_cast<uint32_t>(count);
  p.io_cursor = 0;
  p.srights = 1;
  return insert(id, R_SEND);
}

// MIG looked up the destination under an earlier lock. Recheck the
// incarnation even when its slot has been reused for another iterator.
static Port* io_iterator_locked(uint64_t token) {
  const auto id = static_cast<uint32_t>(token);
  if (!id || id >= kMaxPorts) return nullptr;
  auto& p = g->ports[id];
  return p.used && p.alive && p.kind == Kind::kKobj &&
         p.kobj == mig::Kobj::kIoIterator && p.kobj_data == token ? &p : nullptr;
}

int io_iterator_next(uint64_t token) {
  IpcHold h;
  auto* p = io_iterator_locked(token);
  return p && p->io_cursor < p->io_count ? p->io_items[p->io_cursor++] : -1;
}

bool io_iterator_reset(uint64_t token) {
  IpcHold h;
  auto* p = io_iterator_locked(token);
  if (!p) return false;
  p->io_cursor = 0;
  return true;
}

bool io_iterator_valid(uint64_t token) {
  IpcHold h;
  return io_iterator_locked(token) != nullptr;
}

void thread_port_destroy(uint64_t key, uint32_t name) {
  IpcHold h;
  const auto id = owned_thread(key);
  if (!id) return;
  const auto* e = entry(name);
  const bool consume = e && e->port == id && e->send_urefs;
  kill_port(id);
  if (consume) {
    auto* dead = entry(name);
    if (dead && dead->dead_urefs && --dead->dead_urefs == 0) free_name(name);
  }
}

void retire_mach_wait(ThreadHost& th) {
  __atomic_store_n(&th.exec_retired, 1u, __ATOMIC_SEQ_CST);
  mac_cancel::retire(th);
  if (auto* word = __atomic_load_n(&th.mach_wait_word, __ATOMIC_SEQ_CST))
    shm::wake_all(word);
}

void thread_ports_exec() {
  IpcHold hold;
  g->tasks[g_task].network_listener.store(false, std::memory_order_release);
  g->tasks[g_task].network_pending = false;
  // An in-place exec keeps the task and its semaphores. Outstanding
  // rights to old threads must become dead, including in other tasks.
  for (uint32_t id = g->tasks[g_task].owned_head; id;) {
    const auto& p = g->ports[id];
    const auto next = p.owner_next;
    if (p.kobj == mig::Kobj::kThread) kill_port(id);
    id = next;
  }
}

mig::Kobj kobject_of(uint32_t name, uint64_t* data, bool require_send) {
  IpcHold h;
  Entry* e = entry(name);
  if (!e || e->dead_urefs || e->port == kDead || (require_send && !e->send_urefs))
    return mig::Kobj::kNone;
  Port& p = g->ports[e->port];
  if (p.kind != Kind::kKobj) return mig::Kobj::kNone;
  if (data) *data = p.kobj_data;
  return p.kobj;
}

// WebKit passes semaphore send rights between WebContent and the GPU process.
// Keep the count on their shared port and use its normal wait and death notifications.
uint32_t semaphore_create(int32_t value) {
  return kobject_port(mig::Kobj::kSemaphore, value > 0 ? static_cast<uint64_t>(value) : 0);
}

static Port* semaphore_port(uint32_t name) {
  Entry* e = entry(name);
  if (!e || !e->send_urefs || e->port == kDead) return nullptr;
  Port& p = g->ports[e->port];
  return p.used && p.alive && p.kind == Kind::kKobj && p.kobj == mig::Kobj::kSemaphore ? &p : nullptr;
}

uint64_t semaphore_destroy(uint32_t name) {
  IpcHold h;
  Port* p = semaphore_port(name);
  if (!p || p->owner_task != g_task) return 15;
  kill_port(static_cast<uint32_t>(p - g->ports));
  // The request moves the caller's send right (now a dead name after kill_port).
  Entry* e = entry(name);
  if (e && e->dead_urefs && --e->dead_urefs == 0) free_name(name);
  return 0;
}

static uint64_t semaphore_error(uint32_t name) {
  const Entry* e = entry(name);
  if (!e || e->port == kDead || e->dead_urefs) return 15; // KERN_INVALID_NAME
  return e->send_urefs ? 20 : 17; // KERN_INVALID_CAPABILITY or KERN_INVALID_RIGHT
}

static void post_token(Port& p) {
  ++p.kobj_data;
  wake(static_cast<uint32_t>(&p - g->ports), false);
}

uint64_t semaphore_signal(uint32_t name, bool all) {
  IpcHold h;
  Port* p = semaphore_port(name);
  if (!p) return semaphore_error(name);
  if (all) {
    // Advance the broadcast generation (seqno is unused on kobject ports) so all current
    // waiters wake without leaving excess count behind for future waiters.
    p->seqno++;
    wake(static_cast<uint32_t>(p - g->ports), true);
  } else {
    post_token(*p);
  }
  return 0;
}

uint64_t semaphore_wait(uint32_t name, int64_t timeout_ns, ThreadHost* th,
                        std::optional<uint32_t> signal) {
  auto now = [] {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<int64_t>(t.tv_sec) * 1000000000ll + t.tv_nsec;
  };
  int64_t deadline = 0;
  if (timeout_ns >= 0) {
    int64_t t = now();
    deadline = timeout_ns > INT64_MAX - t ? INT64_MAX : t + timeout_ns;
  }
  Port* p = nullptr;
  uint32_t incarnation = 0, broadcast = 0;
  bool interrupted = false;
  while (true) {
    uint32_t seq;
    int64_t left = -1;
    {
      IpcHold h;
      if (retiring(th)) return 14; // KERN_ABORTED
      if (!p) {
        // Validate both names before publishing anything. A zero-time
        // poll observes the count before its own handoff, even on self.
        Port* other = signal ? semaphore_port(*signal) : nullptr;
        if (signal && !other) return semaphore_error(*signal);
        p = semaphore_port(name);
        if (!p) return semaphore_error(name);
        if (other) {
          const bool missed = !timeout_ns && !p->kobj_data;
          post_token(*other);
          if (missed) return 49;
        }
        incarnation = p->incarnation;
        broadcast = p->seqno;
      }
      // A signal followed immediately by destroy still completes this
      // wait. Never consume a token from a recycled slot or a new name.
      if (p->incarnation != incarnation) return 37;
      if (p->seqno != broadcast) return 0;
      if (p->kobj_data) {
        --p->kobj_data;
        return 0;
      }
      if (!p->used || !p->alive) return 37;
      if (interrupted || mac_cancel::abort_condition(th)) return 14;
      if (timeout_ns >= 0 && (left = deadline - now()) <= 0) return 49;
      seq = p->seq.load(std::memory_order_relaxed);
      p->waiters.fetch_add(1, std::memory_order_relaxed);
    }
    wait_on_port(th, p->seq, seq, left, &interrupted, true);
    p->waiters.fetch_sub(1, std::memory_order_relaxed);
    if (interrupted && p->seq.load(std::memory_order_acquire) == seq) return 14;
  }
}

namespace {

constexpr int kPortNoSpace = 3;          // KERN_NO_SPACE: task name namespace
constexpr int kPortInvalidArgument = 4;  // KERN_INVALID_ARGUMENT
constexpr int kPortResourceShortage = 6; // KERN_RESOURCE_SHORTAGE: shared table

uint32_t new_port_locked(Kind kind, int& result) {
  const uint32_t id = try_alloc_port(kind);
  if (!id) {
    result = kPortResourceShortage;
    return 0;
  }
  uint32_t name;
  if (kind == Kind::kSet) {
    name = try_alloc_name_in(g_task);
    if (!name) {
      kill_port(id);
      result = kPortNoSpace;
      return 0;
    }
    entry(name)->port = id;
    entry(name)->pset = true;
    set_rev(g_task, id, index_of(name));
    g->ports[id].recv_task = g_task;
  } else {
    name = insert(id, R_RECEIVE);
    if (name == kDead) {
      // The failed receive insertion already destroyed the new port.
      result = kPortNoSpace;
      return 0;
    }
  }
  result = 0;
  return name;
}

}  // namespace

uint32_t port_allocate(uint32_t right, int* kr_out) {
  IpcHold h;
  int result = kPortInvalidArgument;
  uint32_t name = 0;
  if (right == 1 || right == 3) {
    name = new_port_locked(right == 1 ? Kind::kNormal : Kind::kSet, result);
  } else if (right == 4) {
    name = try_alloc_name_in(g_task);
    result = name ? 0 : kPortNoSpace;
    if (name) {
      entry(name)->dead_urefs = 1;
      entry(name)->port = kDead;
    }
  }
  if (kr_out) *kr_out = result;
  return name;
}

#if defined(MINE_ACCOUNT_WAITS)
// macOS 26.1 SDK mach/port.h: LP64 mach_port_options.service_port_info at +8,
// pointing to a 255-byte name and one domain byte. Never retain the name.
static unsigned launchd_service_job(uint64_t options, uint32_t flags, bool& registered) {
  if ((flags & 0x1dc00u)!=0x400u || proc::self_pid()!=1 || !loader::macos_profile() ||
      strcmp(g_exe_path,"/sbin/launchd") || !vm::range_in_guest(options,16)) return 0;
  uint64_t info=0;
  char name[255];
  if (copy_local(&info,reinterpret_cast<const void*>(options+8),sizeof info)!=sizeof info ||
      !vm::range_in_guest(info,sizeof name) ||
      copy_local(name,reinterpret_cast<const void*>(info),sizeof name)!=sizeof name) return 0;
  const auto len=strnlen(name,sizeof name);
  if (!len || len==sizeof name) return 0;
  registered=true;
  return account_wait::endpoint({name,len});
}
#endif

uint32_t port_construct(uint64_t options_ptr, uint64_t context, int* kr_out) {
  uint32_t flags=0, limit=kDefaultQlimit;
  if (options_ptr &&
      (copy_local(&flags,reinterpret_cast<const void*>(options_ptr),4)!=4 ||
       ((flags & 2) && copy_local(&limit,reinterpret_cast<const void*>(options_ptr+4),4)!=4))) {
    if (kr_out) *kr_out=1;
    return 0;
  }
  if (limit>kMaxQlimit) {
    if (kr_out) *kr_out=18;
    return 0;
  }
#if defined(MINE_ACCOUNT_WAITS)
  const int saved=errno;
  bool registered=false;
  const auto job=launchd_service_job(options_ptr,flags,registered);
  errno=saved;
#endif
  IpcHold h;
  int result = 0;
  const uint32_t n = new_port_locked(Kind::kNormal, result);
  if (kr_out) *kr_out = result;
  if (!n) return 0;
  Entry* e = entry(n);
  const uint32_t id = e->port;
  g->ports[id].context = context;
  g->ports[id].qlimit=limit;
#if defined(MINE_ACCOUNT_WAITS)
  if (registered) {
    g->service_registered=true;
    g->ports[id].account_job=job;
  }
#endif
  if (flags & 0x10 /*MPO_INSERT_SEND_RIGHT*/) {
    e->send_urefs = 1;
    g->ports[id].srights++;
    g->ports[id].mscount++;
  }
  return n;
}

// Resolve the task right while holding the lock for the entire operation.
// A recycled task slot, task-name right or host port grants no control.
static int target_space(uint32_t task) {
  if (task==kTaskName) return g_task;
  const auto* e=entry(task);
  if (!e || !e->send_urefs || !e->port || e->port==kDead) return -1;
  const auto& p=g->ports[e->port];
  if (!p.used || !p.alive || p.kind!=Kind::kKobj || p.kobj!=mig::Kobj::kTask ||
      p.kobj_data>=kMaxTasks) return -1;
  const auto& tk=g->tasks[p.kobj_data];
  return tk.used && tk.task_port==e->port ? int(p.kobj_data) : -1;
}

static int destruct_locked(int t, uint32_t name, int32_t srdelta) {
  Entry* e=entry_in(t,name);
  if (!e || !e->recv) return 17;
  const uint32_t delta=srdelta<0 ? 0u-uint32_t(srdelta) : 0;
  const uint32_t removed=delta<=e->send_urefs ? delta : 0;
  e->send_urefs-=removed;
  e->recv=false;
  release_receiver({e->port,port_version(e->port)},removed);
  if (!e->send_urefs && !e->sonce && !e->dead_urefs) free_name_in(t,name);
  return 0;
}

int port_destruct(uint32_t name, int32_t srdelta, uint64_t, uint32_t task) {
  IpcHold h;
  const int t=target_space(task);
  return t<0 ? 16 : destruct_locked(t,name,srdelta);
}

bool fixed_kobj(const Port& p) {
  // These services persist without a permanent name in any task.
  if ((p.kobj==mig::Kobj::kClock && p.kobj_data==1) || p.kobj==mig::Kobj::kProcessorSet) return false;
  return p.kind == Kind::kKobj && p.kobj != mig::Kobj::kThread && p.kobj != mig::Kobj::kSemaphore &&
         !handle_object(p.kobj);
}

// The two reserved names are values, not entries. A queued send right
// whose receiver has disappeared is delivered as MACH_PORT_DEAD. Darwin
// reports one synthetic uref for either send flavor on these names.
// No table slot or live send capability is created by this operation.
static int reserved_port_refs(uint32_t right, uint32_t* refs) {
  if (right >= 6) return 18;  // MACH_PORT_RIGHT_NUMBER
  if (right != 0 && right != 2) return 15;
  if (refs) *refs = 1;
  return 0;
}

int port_deallocate(uint32_t name, uint32_t task) {
  IpcHold h;
  const int t=target_space(task);
  if (t<0) return 16;
  if ((!name || name == kDead) && loader::macos_profile()) return 0;
  Entry* e = entry_in(t,name);
  if (!e) return 15;
  if (e->dead_urefs) {
    if (--e->dead_urefs == 0) free_name_in(t,name);
    return 0;
  }
  if (e->send_urefs) {
    uint32_t id = e->port;
    if (fixed_kobj(g->ports[id]) && e->send_urefs == 1) return 0;  // keep the task's own ports
    --e->send_urefs;
    if (!e->send_urefs) wake_senders(g->ports[id]);
    drop_send(id);
    if (!e->send_urefs && !e->recv && !e->sonce) free_name_in(t,name);
    return 0;
  }
  if (e->sonce) {
    // Given up unused: its port is told (MACH_NOTIFY_SEND_ONCE). Core Animation's render
    // server answers a commit's sync request this way, by letting go of the right.
    uint32_t id = e->port;
    if (--e->sonce == 0 && !e->recv && !e->send_urefs) free_name_in(t,name);
    notify_send_once(id);
    return 0;
  }
  return 17;
}

int port_peek(uint32_t name, uint32_t options, uint32_t requested, uint32_t capacity, PeekInfo& info) {
  // Format 0 with NULL, SEQNO, SENDER or AUDIT trailer, in bytes.
  if (options & ~0x03000000u) return 4;
  IpcHold h;
  const Entry* e = entry(name);
  if (!e) return 15;
  if (!e->recv || e->pset || e->port == kDead) return 17;
  const Port& p = g->ports[e->port];
  // Zero means the head. Unsigned subtraction also handles a wrapped seqno.
  const uint32_t offset = requested ? requested - p.seqno : 0;
  if (offset >= p.count) return 5; // KERN_FAILURE, no message at this sequence
  const Msg* m = p.head;
  for (uint32_t i = 0; m && i < offset; ++i) m = m->next;
  if (!m) return 5;
  uint32_t size = trailer_size(options);
  if (capacity < size) return 4;
  info.seqno = p.seqno + offset;
  info.size = msg_size(m);
  info.id = m->id;
  info.count = size;
  CopyoutMeta meta{};
  meta.seqno = info.seqno;
  message_trailer(m, meta, size, info.trailer);
  return 0;
}

int port_get_refs(int task, uint32_t name, uint32_t right, uint32_t* refs) {
  IpcHold h;
  if (task < 0 || task >= kMaxTasks || !g->tasks[task].used) return 4;
  if ((!name || name == kDead) && loader::macos_profile()) {
    if (name == kDead && right == 0 && log_on(Log::kLoad)) {
      static int32_t reported_pid = -1;  // serialized by IpcHold
      if (reported_pid != g->tasks[task].pid) {
        reported_pid = g->tasks[task].pid;
        ILOG(kLoad, "macOS IPC expired send query pid=%d", reported_pid);
      }
    }
    return reserved_port_refs(right, refs);
  }
  Entry* e = entry_in(task, name);
  if (!e) return 15;
  // An existing name can lack the requested right. WebKit checks SEND, then DEAD_NAME.
  switch (right) {
    case 0: *refs = e->send_urefs; break;
    case 1: *refs = e->recv; break;
    case 2: *refs = e->sonce; break;
    case 3: *refs = e->pset; break;
    case 4: *refs = e->dead_urefs; break;
    default: return 18;  // KERN_INVALID_VALUE
  }
  return 0;
}

int port_mod_refs(uint32_t name, uint32_t right, int32_t delta, uint32_t task) {
  IpcHold h;
  const int t=target_space(task);
  if (t<0) return 16;
  if (right>4) return 18;
  if ((!name || name==kDead) && loader::macos_profile()) return reserved_port_refs(right,nullptr);
  Entry* e=entry_in(t,name);
  if (!e) return name ? 15 : 0;
  if (right==0 || right==4) {
    auto& refs=right==0 ? e->send_urefs : e->dead_urefs;
    if (!refs) return 17;
    constexpr int32_t limit=0xffff;
    if (delta>limit || delta<-limit || int64_t(refs)+delta<0) return 18;
    // A pegged name stays pegged unless all references are given up.
    uint32_t next=refs>=uint32_t(limit) ? (delta==-limit ? 0 : refs)
                                        : std::min(uint32_t(limit),refs+uint32_t(delta));
    const auto old=refs;
    if (right==0) {
      auto& p=g->ports[e->port];
      if (!next && fixed_kobj(p)) next=1;
      if (next>old && p.srights>INT32_MAX-int32_t(next-old)) return 18;
      refs=next;
      if (!next) wake_senders(p);
      if (next>old) p.srights+=int32_t(next-old);
      if (next<old) release_sends({e->port,p.incarnation},old-next);
    } else refs=next;
    if (!refs && !e->recv && !e->sonce && !e->pset) free_name_in(t,name);
    return 0;
  }
  const bool held=right==1 ? e->recv : right==2 ? e->sonce!=0 : e->pset;
  if (!held) return 17;
  if (!delta) return 0;
  if (delta!=-1) return 18;
  if (right==1) return destruct_locked(t,name,0);
  const auto id=e->port;
  if (right==2) {
    if (!--e->sonce && !e->recv && !e->send_urefs) free_name_in(t,name);
    notify_send_once(id);
  } else {
    destroy_set(id);
    free_name_in(t,name);
  }
  return 0;
}

int port_insert_right(uint32_t name, uint32_t poly, uint32_t disposition) {
  IpcHold h;
  Entry* e = entry(name);
  if (!e) return 15;
  if (disposition == 20 || disposition == 19 || disposition == 17) {
    if (name != poly) return 4;
    // A send right is made from the receive right and copied from a send right: a name
    // that holds neither (a dead name, a port set) has no port to count them on.
    if (disposition == 19 ? !e->send_urefs : !e->recv) return 17;  // KERN_INVALID_RIGHT
    if (disposition == 20) {
      g->ports[e->port].srights++;
      g->ports[e->port].mscount++;
      e->send_urefs++;
    } else if (disposition == 19) {
      g->ports[e->port].srights++;
      e->send_urefs++;
    }
    return 0;
  }
  if (disposition == 21) {
    if (!e->recv) return 17;
    e->sonce++;
    return 0;
  }
  return 4;
}

// mach_port_insert_member: the port becomes a member of this set too (it stays in the
// sets it is in already).
int port_insert_member(uint32_t name, uint32_t pset) {
  IpcHold h;
  Entry* e = entry(name);
  Entry* s = entry(pset);
  if (!e || !s || !s->pset || !e->recv) return 15;
  Port& set = g->ports[s->port];
  Port& p = g->ports[e->port];
  if (in_set(p, s->port)) return 0;
  list_add(set.members, set.nmembers, set.cap_members, e->port);
  list_add(p.sets, p.nsets, p.cap_sets, s->port);
  if (p.head) wake(s->port);
  return 0;
}

int port_extract_member(uint32_t name, uint32_t pset) {
  IpcHold h;
  Entry* e = entry(name);
  Entry* s = entry(pset);
  if (!e || !s || !s->pset || !e->recv) return 15;
  Port& set = g->ports[s->port];
  Port& p = g->ports[e->port];
  if (!list_remove(p.sets, p.nsets, s->port)) return 12;  // KERN_NOT_IN_SET
  list_remove(set.members, set.nmembers, e->port);
  return 0;
}

// mach_port_move_member: out of every set it is in, then into `after` (0: into none).
int port_move_member(uint32_t member, uint32_t after) {
  IpcHold h;
  Entry* e = entry(member);
  if (!e || !e->recv) return 15;
  Entry* s = nullptr;
  if (after) {
    s = entry(after);
    if (!s || !s->pset) return 15;
  }
  if (!after && !g->ports[e->port].nsets) return 12;  // KERN_NOT_IN_SET
  leave_sets(e->port);
  if (!after) return 0;
  Port& set = g->ports[s->port];
  Port& p = g->ports[e->port];
  if (!in_set(p, s->port)) {
    list_add(set.members, set.nmembers, set.cap_members, e->port);
    list_add(p.sets, p.nsets, p.cap_sets, s->port);
    if (p.head) wake(s->port);
  }
  return 0;
}

int port_type(uint32_t name, uint32_t* type) {
  IpcHold h;
  Entry* e = entry(name);
  if (!e) return 15;
  uint32_t t = 0;
  if (e->send_urefs) t |= TYPE_SEND;
  if (e->recv) t |= TYPE_RECEIVE;
  if (e->sonce) t |= TYPE_SEND_ONCE;
  if (e->pset) t |= TYPE_PORT_SET;
  if (e->dead_urefs) t |= TYPE_DEAD_NAME;
  *type = t;
  return 0;
}

// Returning the previous request transfers its send-once right. If the
// caller has run out of names, leave the old request armed.
static bool return_previous(RegisteredPort old, uint32_t* previous) {
  if (!old.id) return true;
  if (!old.live(g->ports)) {
    *previous=kDead;
    return true;
  }
  const auto name=try_alloc_name_in(g_task);
  if (!name) return false;
  auto* e=entry(name);
  e->port=old.id;
  e->sonce=1;
  link_once(g->ports[old.id],g_task,index_of(name));
  *previous=name;
  return true;
}

int port_request_notification(uint32_t name, int32_t msgid, uint32_t sync, uint32_t notify_name,
                              uint32_t disposition, uint32_t* previous, uint32_t task) {
  IpcHold h;
  *previous=0;
  const int t=target_space(task);
  if (t<0) return 16;
  uint32_t nid=0;
  uint8_t right=R_NONE;
  if (notify_name) {
    if (notify_name==kDead) return 20;
    if (result_type(disposition)!=R_SEND_ONCE ||
        !copyin(notify_name,disposition,&nid,&right)) return 17;
    if (!nid || nid==kDead) return 20;
  }
  const RegisteredPort target{nid,port_version(nid)};
  auto fail=[&](int kr) {
    notify_send_once(target.live(g->ports));
    return kr;
  };
  // MOVE_SEND_ONCE can consume the very name being watched. Look it up
  // after copyin and before allocating the previous right in our space.
  if (!name || name==kDead) return fail(4);
  Entry* e=entry_in(t,name);
  if (!e) return fail(15);
  switch (msgid) {
    case 69:  // PORT_DESTROYED
    case 70: {  // NO_SENDERS
      if (!e->recv) return fail(17);
      auto& p=g->ports[e->port];
      auto& id=msgid==69 ? p.pd_notify : p.ns_notify;
      auto& version=msgid==69 ? p.pd_version : p.ns_version;
      if (!return_previous({id,version},previous)) return fail(kPortNoSpace);
      id=nid;
      version=target.incarnation;
      if (msgid==70 && nid && !p.srights && sync<=p.mscount) {
        id=0;
        notify(nid,70,p.mscount);
      }
      return 0;
    }
    case 66:  // SEND_POSSIBLE
    case 72: {  // DEAD_NAME
      if (e->dead_urefs || e->port==kDead) {
        if (nid && msgid==72) return fail(4);
        if (nid) {
          ++e->dead_urefs;
          notify(nid,72,name);
        }
        return 0;
      }
      if (!e->send_urefs && !e->recv && !e->sonce) return fail(17);
      const auto idx=index_of(name);
      if (!return_previous(notice_for(t,idx,*e),previous)) return fail(kPortNoSpace);
      set_notice(t,idx,*e,target);
      if (msgid==66 && nid) {
        auto& p=g->ports[e->port];
        if (!sync) e->possible=1;
        else if (p.kind!=Kind::kNormal || p.count<p.qlimit) fire_possible(t,idx,*e);
        else { e->possible=2; ++p.possible_armed; }
      }
      return 0;
    }
    case 74:
      return fail(0); // no persistent subscription for this extension
    default:
      return fail(4);
  }
}

int port_get_attributes(uint32_t name, int32_t flavor, uint64_t info, uint64_t count_ptr, uint32_t task) {
  IpcHold h;
  const int t=target_space(task);
  if (t<0) return 16;
  Entry* e = entry_in(t,name);
  if (!e) return 15;
  uint32_t cnt;
  if (copy_local(&cnt,reinterpret_cast<void*>(count_ptr),4)!=4) return 1;
  int32_t out[10] = {};
  uint32_t n = 1;
  Port& p = g->ports[e->port == kDead ? 0 : e->port];
  switch (flavor) {
    case 1: out[0] = int32_t(p.qlimit); break;
    case 2:
      out[0] = static_cast<int32_t>(p.nsets);  // mps_pset: how many sets contain it
      out[1] = static_cast<int32_t>(p.seqno);
      out[2] = static_cast<int32_t>(p.mscount); out[3] = int32_t(p.qlimit); out[4] = static_cast<int32_t>(p.count);
      out[6] = p.srights > 0;
      out[7] = p.pd_notify && carried_port(p.pd_notify,p.pd_version) != kDead;
      out[8] = p.ns_notify && carried_port(p.ns_notify,p.ns_version) != kDead;
      n = 10;
      break;
    default: break;
  }
  if (n > cnt) n = cnt;
  if ((n && copy_local(reinterpret_cast<void*>(info),out,n*4)!=n*4) ||
      copy_local(reinterpret_cast<void*>(count_ptr),&n,4)!=4) return 1;
  return 0;
}

static int set_attributes_locked(int t, uint32_t name, int32_t flavor, const int32_t* info, uint32_t count) {
  if (t<0) return 16;
  auto* e=entry_in(t,name);
  if (!e) return 15;
  if (!e->recv) return 17;
  if (flavor!=1) return 0;
  if (!info || !count) return 4;
  const auto limit=uint32_t(info[0]);
  if (limit>kMaxQlimit) return 18;
  auto& p=g->ports[e->port];
  const auto old=p.qlimit;
  p.qlimit=limit;
  if (old<limit) queue_space(e->port);
  return 0;
}

int port_set_attributes(uint32_t name, int32_t flavor, const int32_t* info, uint32_t count) {
  IpcHold h;
  return set_attributes_locked(g_task,name,flavor,info,count);
}

int port_get_context(uint32_t name, uint64_t* context) {
  IpcHold h;
  Entry* e = entry(name);
  if (!e || !e->recv) return 15;
  *context = g->ports[e->port].context;
  return 0;
}

int port_set_context(uint32_t name, uint64_t context) {
  IpcHold h;
  Entry* e = entry(name);
  if (!e || !e->recv) return 15;
  g->ports[e->port].context = context;
  return 0;
}

bool port_is_receive(uint32_t name) {
  IpcHold h;
  Entry* e = entry(name);
  return e && (e->recv || e->pset);
}

// Generic MIG services run outside the IPC lock. Capture the actual
// destination right before the service runs. The name can be reused
// immediately and a receiver can move to another task.
struct KernelReply {
  RegisteredPort port{};
  uint8_t right = R_NONE;

  bool claim(uint32_t name, uint32_t disp) {
    const Entry* e = entry(name);
    if (!e || e->dead_urefs || !e->port || e->port == kDead ||
        g->ports[e->port].kind == Kind::kKobj || disp < 17 || disp > 21 ||
        !copyin(name, disp, &port.id, &right) || !port.id || port.id == kDead) return false;
    port.incarnation = port_version(port.id);
    return true;
  }
  void release() const { release_right(port.live(g->ports), right); }
};

// These are trusted kernel-generated replies. A cancelled reply must
// consume MOVE rights, but must never copy a potentially large OOL byte
// buffer into the IPC arena simply to free it again.
static void discard_reply_locked(const uint8_t* msg, uint32_t size, DeallocList& deallocs) {
  if (!msg || size < 28 || !(msg[3] & 0x80)) return;
  uint32_t count;
  memcpy(&count, msg + 24, 4);
  const auto* p = msg + 28;
  const auto* end = msg + size;
  auto drop = [](const uint8_t* where, uint8_t disp) {
    if (disp < 16 || disp > 18) return;
    uint32_t name, id;
    uint8_t carried;
    memcpy(&name, where, 4);
    if (copyin(name, disp, &id, &carried)) release_right(id, carried);
  };
  for (uint32_t i = 0; i < count; ++i) {
    if (end - p < 12) return;
    const auto type = p[11];
    if (type && end - p < 16) return;
    if (!type || type == 4) {
      drop(p + (type ? 12 : 0), p[10]);
    } else if (type <= 3) {
      uint64_t addr;
      uint32_t len;
      memcpy(&addr, p, 8);
      memcpy(&len, p + 12, 4);
      if (type == 2 && addr) {
        for (uint32_t k = 0; k < len; ++k)
          drop(reinterpret_cast<const uint8_t*>(addr) + 4ull*k, p[10]);
      }
      if (addr && len && p[8]) deallocs.add(addr, type == 2 ? 4ull*len : len);
    } else return;
    p += desc_size(type);
  }
}

static uint64_t kernel_send_locked(const KernelReply& to, const uint8_t* msg,
                                   uint32_t size, DeallocList& deallocs) {
  const auto dest_id = to.port.live(g->ports);
  if (!dest_id) {
    discard_reply_locked(msg, size, deallocs);
    return MACH_SEND_INVALID_DEST;
  }
  if (!msg || size < 24) {
    to.release();
    return MACH_SEND_INVALID_DATA;
  }
  uint32_t bits, id;
  memcpy(&bits, msg, 4);
  memcpy(&id, msg + 20, 4);
  Msg* m;
  g->owner_site.store(__LINE__, std::memory_order_relaxed);
  uint64_t r = copyin_msg(msg, size, bits & ~0x1F1F1Fu, 0, id, &m, deallocs);
  if (r) {
    to.release();
    return r;
  }
  m->sender_pid = 0;
  m->sender_uid = m->sender_gid = 0;
  m->sender_ruid = m->sender_rgid = 0;
  m->sender_asid = 0;
  bind_destination(m, to.right);
  enqueue(dest_id, m);
  return MACH_MSG_SUCCESS;
}

uint64_t kernel_send(uint32_t dest_name, uint32_t dest_disposition, const uint8_t* msg, uint32_t size) {
  DeallocList deallocs;
  uint64_t result;
  {
    IpcHold h;
    KernelReply to;
    if (!to.claim(dest_name, dest_disposition)) {
      discard_reply_locked(msg, size, deallocs);
      result = MACH_SEND_INVALID_DEST;
    } else result = kernel_send_locked(to, msg, size, deallocs);
  }
  // A VM release can re-enter IPC.
  deallocs.run();
  return result;
}

// Transfer a single kernel-owned send right. Do not create a temporary
// name in the caller's space. Cancellation also covers a failed reply.
static uint64_t send_interest_locked(uint64_t token,const KernelReply& to,uint32_t msgid) {
  const uint32_t id=uint32_t(token);
  if (!id || id>=kMaxPorts || carried_port(id,uint32_t(token>>32))!=id ||
      g->ports[id].kobj!=mig::Kobj::kIoInterest) {
    to.release();
    return MACH_SEND_INVALID_DEST;
  }
  const auto target = to.port.live(g->ports);
  if (!target) {
    drop_send(id);
    return MACH_SEND_INVALID_DEST;
  }
  auto* m=message_storage(12,1);
  if (!m->packed) m->descs=shm::make<Desc>();
  m->id=msgid;
  m->complex=true;
  m->ndesc=1;
  m->descs[0].port=id;
  m->descs[0].right=R_SEND;
  m->descs[0].incarnation=port_version(id);
  bind_destination(m,to.right);
  enqueue(target,m);
  return MACH_MSG_SUCCESS;
}

// task_threads and host_processor_sets have no input payload. Transfer send rights
// directly to the message under the same lock that checked the task and
// reply port. Never stage a list of reusable names in the sender's space.
[[gnu::noinline]] static uint64_t send_port_list_locked(const MsgArgs& a, const Entry& remote) {
  if (!a.local) return MACH_MSG_SUCCESS;
  KernelReply reply;
  if (!reply.claim(a.local,(a.bits >> 8) & 31)) return MACH_SEND_INVALID_REPLY;
  const bool sets = a.id == gen::MIG_host_processor_sets;
  const bool allowed = sets ? (remote.port == g->host_port || remote.port == g->host_priv_port) &&
                              (loader::macos_profile() || proc::cred().euid == 0)
                            : remote.port == g->tasks[g_task].task_port;
  const bool valid = allowed && remote.send_urefs &&
                     (a.bits & 31) == 19 && !(a.bits & 0x80000000u) && a.send_size == 24;
  uint32_t body[3] = {0, 1, 4};  // NDR then count or KERN_INVALID_ARGUMENT
  auto* m = message_storage(valid ? 16 + sizeof body : sizeof body, valid ? 1 : 0);
  m->id = a.id + 100;
  if (valid) {
    uint64_t keys[1024];
    uint32_t count = 0;
    if (sets) {
      keys[count++] = (uint64_t(port_version(g->processor_set_port)) << 32) | g->processor_set_port;
    } else {
      const auto n = live_thread_keys(keys, 1024);
      for (uint32_t i = 0; i < n; ++i)
        if (owned_thread(keys[i])) keys[count++] = keys[i];
    }
    m->complex = true;
    m->ndesc = 1;
    if (!m->packed) m->descs = shm::make<Desc>();
    auto& d = m->descs[0];
    d.type = 2;
    d.count = count;
    if (count) {
      d.ports = shm::make<uint32_t>(count * 2);
      d.rights = shm::make<uint8_t>(count);
      for (uint32_t i = 0; i < count; ++i) {
        d.ports[i] = uint32_t(keys[i]);
        d.versions()[i] = uint32_t(keys[i] >> 32);
        d.rights[i] = R_SEND;
        ++g->ports[d.ports[i]].srights;
      }
    }
    body[2] = count;
  }
  m->body_len = sizeof body;
  if (!m->packed) m->body = shm::make<uint8_t>(sizeof body);
  memcpy(m->body, body, sizeof body);
  bind_destination(m, reply.right);
  enqueue(reply.port.id, m);
  return MACH_MSG_SUCCESS;
}

// mach_port_destroy (MIG 3205) acts on all rights for the name, unlike
// mach_port_destruct. Resolve both the task and reply under the same lock
// as teardown. A reply port may itself be the subject of the request.
static int destroy_port_locked(int t, uint32_t name) {
  if (t<0) return 16;
  if (!name || name==kDead) return 0;
  auto* e=entry_in(t,name);
  if (!e) return 15;
  if (name==kTaskName) return 20;
  if (name==kHostName || name==kHostPrivName || name==kClockName) {
    if (e->send_urefs>1) {
      release_sends({e->port,port_version(e->port)},e->send_urefs-1);
      e->send_urefs=1;
    }
    return 0;
  }
  destroy_name_locked(t,index_of(name),*e,false);
  return 0;
}

// A kernel-owned clock or voucher right is in transit until copyout.
// A successful voucher query may return a null descriptor.
static Msg* send_right_reply(uint32_t port) {
  auto* msg=message_storage(12,1);
  if (!msg->packed) msg->descs=shm::make<Desc>();
  msg->complex=true;
  msg->ndesc=1;
  auto& d=msg->descs[0];
  d.port=port;
  d.incarnation=port_version(port);
  d.right=R_SEND;
  if (port) ++g->ports[port].srights;
  return msg;
}

// XNU ipc_kobject_type_t. An ordinary right, a dead name, or a locally
// defined service with no matching guest type reports IKOT_NONE.
static uint32_t object_type_locked(const Entry& e) {
  if (e.dead_urefs || !e.port || e.port==kDead) return 0;
  const auto& p=g->ports[e.port];
  if (!p.used || !p.alive || p.kind!=Kind::kKobj) return 0;
  using mig::Kobj;
  switch (p.kobj) {
    case Kobj::kThread: return 1;
    case Kobj::kTask: return 2;
    case Kobj::kHost: return 3;
    case Kobj::kHostPriv: return 4;
    case Kobj::kClock: return 25;
    case Kobj::kSemaphore: return 27;
    case Kobj::kIoMain: case Kobj::kIoObject:
    case Kobj::kIoIterator: case Kobj::kIoConnect: return 29;
    case Kobj::kMemEntry: return 32;
    case Kobj::kTaskNameOnly: return 37;
    case Kobj::kVoucher: return 39;
    case Kobj::kTaskIdentityToken: return 50;
    default: return 0;
  }
}

// Read-only queries stay under the lock that resolved the task and its
// names. In particular a retired task slot cannot be queried after reuse.
static uint64_t statistics_rpc_locked(const MsgArgs& a, const Entry& remote) {
  if (!remote.send_urefs || (a.bits&31)!=19) return MACH_SEND_INVALID_DEST;
  const auto& dest=g->ports[remote.port];
  const bool space=a.id==gen::MIG_mach_port_space_basic_info;
  const bool ring=a.id==gen::MIG_mach_vm_deferred_reclamation_buffer_query;
  const bool statistics=a.id==gen::MIG_processor_set_statistics;
  const bool unsupported=(!statistics && dest.kobj!=mig::Kobj::kTask) || (ring && !loader::macos_profile());
  const bool valid=!(a.bits>>31) && a.send_size==((space || ring) ? 24u : statistics ? 40u : 36u);
  uint32_t args[2]{};
  if (!unsupported && valid && !space && !ring && (!vm::range_in_guest(a.buf,a.send_size) ||
      copy_local(args,reinterpret_cast<const void*>(a.buf+32),a.send_size-32)!=a.send_size-32))
    return MACH_SEND_INVALID_DATA;
  if (!a.local) return MACH_MSG_SUCCESS;
  KernelReply reply;
  if (!reply.claim(a.local,(a.bits>>8)&31)) return MACH_SEND_INVALID_REPLY;
  uint32_t body[9]={0,1,0}; // NDR, result, up to six natural_t words
  uint32_t length=12;
  if (unsupported) body[2]=uint32_t(-303);
  else if (!valid) body[2]=uint32_t(-304);
  else if (!statistics) {
    const int t=target_space(a.remote);
    if (t<0 || remote.port!=g->tasks[t].task_port ||
        (t!=g_task && ((!space && !ring) || proc::cred().euid!=0))) body[2]=ring ? 16 : 4;
    else if (ring) {
      const auto& task=g->tasks[t];
      memcpy(body+3,&task.reclaim_addr,8);
      memcpy(body+5,&task.reclaim_size,8);
      length=28;
    }
    else if (space) {
      const auto hi=g->tasks[t].name_hi;
      const auto table=names(t);
      body[4]=std::max(hi,64u);
      for (uint32_t i=1;i<hi && i<kMaxNames;++i) body[6]+=table[i].used;
      length=36;
    } else if (const auto* e=entry(args[0])) {
      body[3]=object_type_locked(*e);
      length=a.id==3225 ? 20 : 24; // zero 32/64-bit address, never a host pointer
    } else body[2]=15;
  } else if (remote.port!=g->processor_set_port || args[0]!=4 || args[1]<4) body[2]=4;
  else {
    body[3]=4; // PROCESSOR_SET_LOAD_INFO. No synthetic load or Mach factor.
    for (uint32_t i=0;i<g->task_hi;++i) {
      const auto& task=g->tasks[i];
      if (!task.used) continue;
      ++body[4];
      for (auto id=task.owned_head;id;id=g->ports[id].owner_next) {
        const auto& p=g->ports[id];
        if (p.alive && p.kind==Kind::kKobj && p.kobj==mig::Kobj::kThread) ++body[5];
      }
    }
    length=32;
  }
  auto* msg=message_storage(length);
  msg->id=a.id+100;
  msg->body_len=length;
  if (!msg->packed) msg->body=shm::make<uint8_t>(length);
  memcpy(msg->body,body,length);
  bind_destination(msg,reply.right);
  enqueue(reply.port.id,msg);
  return MACH_MSG_SUCCESS;
}

static uint64_t port_rpc_locked(const MsgArgs& a, const Entry& remote, ThreadHost* caller) {
  if (!remote.send_urefs || (a.bits&31)!=19) return MACH_SEND_INVALID_DEST;
  auto& dest=g->ports[remote.port];
  const bool get_time=a.id==gen::MIG_clock_get_time;
  const bool attributes=a.id==gen::MIG_mach_port_set_attributes;
  const bool set=a.id==gen::MIG_thread_set_mach_voucher;
  const bool swap=a.id==gen::MIG_thread_swap_mach_voucher;
  int32_t args[13]{};
  const uint32_t offset=(set || swap) ? 24 : 32;
  bool valid=bool(a.bits&0x80000000u)==(set || swap) && (attributes ?
      (a.send_size>=44 && a.send_size<=32+sizeof args) :
      a.send_size==(get_time ? 24u : set ? 40u : swap ? 52u : 36u));
  if (valid && !get_time && (!vm::range_in_guest(a.buf,a.send_size) ||
                copy_local(args,reinterpret_cast<const void*>(a.buf+offset),a.send_size-offset)!=a.send_size-offset))
    return MACH_SEND_INVALID_DATA;
  if (attributes && valid) valid=uint32_t(args[2])<=10 && a.send_size==44+4*uint32_t(args[2]);
  if (set || swap) valid=valid && args[0]==(set ? 1 : 2) && !(uint32_t(args[3])>>24) &&
                         (!swap || !(uint32_t(args[6])>>24));
  const auto arg=uint32_t(args[0]);
  KernelReply reply;
  if (a.local && !reply.claim(a.local,(a.bits>>8)&31)) return MACH_SEND_INVALID_REPLY;
  uint32_t body[5]={0,1,0}; // NDR, result, optional mach_timespec_t
  uint32_t length=12, object=0;
  bool descriptor=false;
  if (!valid) body[2]=uint32_t(-304);
  else if (a.id==gen::MIG_mach_port_destroy) {
    body[2]=uint32_t(destroy_port_locked(target_space(a.remote),arg));
  } else if (attributes) {
    body[2]=uint32_t(set_attributes_locked(target_space(a.remote),arg,args[1],args+3,uint32_t(args[2])));
  } else if (a.id==gen::MIG_host_get_clock_service) {
    if ((dest.kobj!=mig::Kobj::kHost && dest.kobj!=mig::Kobj::kHostPriv) || arg>1)
      body[2]=4;
    else {
      object=arg ? g->calendar_clock_port : g->clock_port;
      descriptor=true;
    }
  } else if (set) {
    body[2]=uint32_t(set_thread_voucher(caller,dest,uint32_t(args[1]),uint32_t(args[3])>>16));
  } else if (swap || a.id==gen::MIG_thread_get_mach_voucher) {
    if (dest.kobj!=mig::Kobj::kThread || dest.owner_task!=g_task) body[2]=4;
    else if (swap) body[2]=46; // KERN_NOT_SUPPORTED
    else {
      object=RegisteredPort{dest.thread_voucher,dest.voucher_version}.live(g->ports);
      descriptor=true;
    }
  } else {
    timespec ts{};
    if (dest.kobj!=mig::Kobj::kClock || dest.kobj_data>1) body[2]=4;
    else if (clock_gettime(dest.kobj_data ? CLOCK_REALTIME : CLOCK_MONOTONIC,&ts)) body[2]=5;
    else {
      body[3]=uint32_t(ts.tv_sec);
      body[4]=uint32_t(ts.tv_nsec);
      length=sizeof body;
    }
  }
  if (const auto id=reply.port.live(g->ports)) {
    auto* msg=descriptor ? send_right_reply(object) : message_storage(length);
    msg->id=a.id+100;
    if (!descriptor) {
      msg->body_len=length;
      if (!msg->packed) msg->body=shm::make<uint8_t>(length);
      memcpy(msg->body,body,length);
    }
    bind_destination(msg,reply.right);
    enqueue(id,msg);
  }
  return MACH_MSG_SUCCESS;
}

#include "mac_eventlink.inc"
#include "mac_exception_ports.inc"
#include "mac_exception_delivery.inc"

// A full destination must not take any rights or allocate out-of-line
// payloads. Validate the shape before sleeping, then re-read on admission.
static bool queued_shape(const MsgArgs& a) {
  if (!(a.bits&0x80000000u)) return true;
  uint32_t n=0, off=28;
  if (a.send_size<off || copy_local(&n,reinterpret_cast<void*>(a.buf+24),4)!=4 || n>1024)
    return false;
  for (uint32_t i=0;i<n;++i) {
    uint8_t type=0;
    if (a.send_size-off<12 || copy_local(&type,reinterpret_cast<void*>(a.buf+off+11),1)!=1 ||
        type>4 || a.send_size-off<desc_size(type)) return false;
    off+=desc_size(type);
  }
  return true;
}

struct SendWait {
  RegisteredPort waited{};
  uint32_t seq=0;
  int64_t deadline=0;

  static int64_t now() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return int64_t(ts.tv_sec)*1000000000+ts.tv_nsec;
  }
  explicit SendWait(const MsgArgs& a) {
    if ((a.options&0x10) && a.timeout_ms)
      deadline=now()+int64_t(std::min<uint64_t>(a.timeout_ms,UINT32_MAX))*1000000;
  }

  // Only a normal send can wait for space. A send-once reply or a kernel
  // notification must remain deliverable when the ordinary queue is full.
  uint64_t check(const MsgArgs& a, Entry* e, uint32_t disposition, bool& sleep) {
    sleep=false;
    if (disposition!=17 && disposition!=19 && disposition!=20) return 0;
    const bool held=e && e->port && e->port!=kDead &&
                    (disposition==20 ? e->recv : e->send_urefs!=0);
    if (waited.id && (!held || e->port!=waited.id || !waited.live(g->ports)))
      return MACH_SEND_INVALID_DEST;
    if (!held) return 0;
    auto& p=g->ports[e->port];
    if (p.kind!=Kind::kNormal) return 0;
    const bool full=p.count>=p.qlimit;
    if (!full && !waited.id) return 0;
    if (!waited.id && !queued_shape(a)) return MACH_SEND_INVALID_DATA;
    if ((a.options&0x10) && (!deadline || now()>=deadline)) {
      if ((a.options&0x80) && e->possible==1) {
        if (!full) fire_possible(g_task,index_of(a.remote),*e);
        else { e->possible=2; ++p.possible_armed; }
      }
      return MACH_SEND_TIMED_OUT;
    }
    if (!full) return 0;
    waited={e->port,p.incarnation};
    seq=p.send_seq.load(std::memory_order_acquire);
    p.send_waiters.fetch_add(1,std::memory_order_relaxed);
    sleep=true;
    return 0;
  }

  // Called outside IpcHold. The wait word and counter are never reset on
  // reuse. Every wake, even a timeout, goes back through check under lock.
  bool interrupted(ThreadHost* th) const {
    auto& p=g->ports[waited.id];
    const auto left=deadline ? deadline-now() : -1;
    bool interrupted=false;
    if (!deadline || left>0) {
      const int saved=errno;
      wait_on_port(th,p.send_seq,seq,left,&interrupted);
      errno=saved;
    }
    p.send_waiters.fetch_sub(1,std::memory_order_relaxed);
    return interrupted;
  }
};

uint64_t mach_msg(trap::Ctx& c, const MsgArgs& a) {
#if defined(__OHOS__) && !defined(NDEBUG)
  WorkerCall call{};
  const int main_tid=g_drag_timing ? drag_meter::meter.main.load(std::memory_order_acquire) : 0;
  if (main_tid && c.th && c.th->host_tid!=main_tid) {
    call.epoch=drag_meter::meter.epoch.load(std::memory_order_acquire);
    call.mode=unsigned(a.options & 3);
    call.start=drag_meter::nanos(CLOCK_MONOTONIC);
  }
#endif
  if (a.options & 1) {
    uint8_t* buf = reinterpret_cast<uint8_t*>(a.buf);
    uint32_t remote_disp = a.bits & 0x1F;
    if (a.send_size<24) return MACH_SEND_MSG_TOO_SMALL;
    if (a.send_size>48u*1024*1024-68) return MACH_SEND_TOO_LARGE;
    if (remote_disp==16 || ((a.bits>>8)&31)==16) return MACH_SEND_INVALID_HEADER;
    mig::Kobj kind = mig::Kobj::kNone;
    uint64_t kdata = 0;
    uint64_t send_err = MACH_MSG_SUCCESS;
    DeallocList deallocs;
    SendWait pending(a);
    RegisteredPort voucher{};
    KernelReply to;
    for (;;) {
      if (pending.waited.id && pending.interrupted(c.th)) return MACH_SEND_INTERRUPTED;
#if defined(__OHOS__) && !defined(NDEBUG)
      const auto ticks=call.start ? drag_meter::nanos(CLOCK_THREAD_CPUTIME_ID) : 0;
      const auto entering=main_tid ? drag_meter::nanos(CLOCK_MONOTONIC) : 0;
      const auto worker=ticks ? last_worker_call.until(call.epoch,ticks,entering) : drag_meter::SenderWindow{};
#endif
      IpcHold h;
#if defined(__OHOS__) && !defined(NDEBUG)
      const auto locked = entering ? drag_meter::nanos(CLOCK_MONOTONIC) : 0;
#endif
      if (retiring(c.th)) return MACH_SEND_INTERRUPTED;
      Entry* re = entry(a.remote);
      if (!valid_voucher(a,voucher)) return MACH_SEND_INVALID_VOUCHER;
      bool sleep=false;
      if (const auto err=pending.check(a,re,remote_disp,sleep)) return err;
      if (sleep) continue;
      constexpr uint32_t kHIDEventSystemConnect = 70000;
      if (a.id == kHIDEventSystemConnect && (a.options & 3) == 3 &&
          remote_disp == 19 && re && re->send_urefs && re->port != kDead &&
          path::has_macos_firmlinks() &&
          strcmp(g_exe_path, "/System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer") == 0) {
        const Port& service = g->ports[re->port];
        // Before WindowServer checks in, a synchronous connect to its own service
        // would wait for the same thread to finish startup. libIOKit retries on notify.
        if (service.recv_task >= 0 && g->tasks[service.recv_task].pid == 1 && service.hook_task < 0) {
          ILOG(kLoad, "macOS HID: defer WindowServer client connect until service check-in");
          return MACH_SEND_INVALID_DEST;
        }
      }
      if (re && !re->dead_urefs && re->port != kDead && g->ports[re->port].kind == Kind::kKobj) {
#if defined(__OHOS__) && !defined(NDEBUG)
        const auto generation = trap::startup_generation();
        if (generation && a.local) {
          const auto* local = entry(a.local);
          if (local && local->recv)
            record_route(generation,re->port,a.id,local->port,result_type((a.bits>>8)&31),true);
        }
#endif
        kind = g->ports[re->port].kobj;
        kdata = g->ports[re->port].kobj_data;
        if (voucher.id && ((a.bits>>16)&31)==17) {
          uint32_t id=0;
          uint8_t right=0;
          if (!copyin(a.voucher,17,&id,&right)) return MACH_SEND_INVALID_VOUCHER;
          drop_send(id);
        }
        if ((a.id == gen::MIG_task_threads_from_user && kind == mig::Kobj::kTask) ||
            (a.id == gen::MIG_host_processor_sets && kind != mig::Kobj::kProcessorSet)) {
          send_err = send_port_list_locked(a, *re);
          kind = mig::Kobj::kNone;
        } else if (kind==mig::Kobj::kEventlink ||
                   (a.id>=gen::MIG_mach_eventlink_create && a.id<=gen::MIG_mach_eventlink_disassociate)) {
          send_err=eventlink_rpc_locked(a,*re);
          kind=mig::Kobj::kNone;
        } else if (kind==mig::Kobj::kProcessorSet || a.id==gen::MIG_processor_set_statistics ||
                   a.id==gen::MIG_mach_port_space_basic_info || a.id==3225 ||
                   a.id==gen::MIG_mach_vm_deferred_reclamation_buffer_query ||
                   a.id==gen::MIG_mach_port_kobject_from_user) {
          send_err=statistics_rpc_locked(a,*re);
          kind=mig::Kobj::kNone;
        } else if (a.id==gen::MIG_mach_port_destroy || a.id==gen::MIG_mach_port_set_attributes ||
                   a.id==gen::MIG_host_get_clock_service ||
                   (a.id>=gen::MIG_thread_get_mach_voucher && a.id<=gen::MIG_thread_swap_mach_voucher) ||
                   a.id==gen::MIG_clock_get_time) {
          send_err=port_rpc_locked(a,*re,c.th);
          kind=mig::Kobj::kNone;
        } else if (exception_rpc(a.id)) {
          send_err = exception_ports_locked(a, *re);
          kind = mig::Kobj::kNone;
        } else if (a.local && !to.claim(a.local, (a.bits >> 8) & 31)) {
          return MACH_SEND_INVALID_REPLY;
        }
      } else {
        uint32_t dest_id;
        uint8_t right;
        if (!copyin(a.remote, remote_disp, &dest_id, &right) || !dest_id || dest_id == kDead) {
          Entry* de = entry(a.remote);
          ILOG(kMissing, "ikernel: pid %d send id %#x to %#x: invalid dest (%s, was port %u)",
               g->tasks[g_task].pid, a.id, a.remote,
               !de ? "no such name" : de->dead_urefs ? "dead name" : "no send right",
               de && de->dead_urefs ? de->was_port : 0);
          send_err = MACH_SEND_INVALID_DEST;
        } else {
          Msg* m=nullptr;
          uint32_t carried=0;
          uint8_t type=R_NONE;
          if (voucher.id && !copyin(a.voucher,(a.bits>>16)&31,&carried,&type))
            send_err=MACH_SEND_INVALID_VOUCHER;
          if (!send_err) send_err=copyin_msg(buf,a.send_size,a.bits,a.local,a.id,&m,deallocs);
          if (!send_err) {
            static_assert(kMaxPorts==UINT16_MAX+1u);
            m->voucher_port=uint16_t(carried);
            m->voucher_incarnation=voucher.incarnation;
            bind_destination(m, right);
#if defined(__OHOS__)
            const int peer = g->ports[dest_id].recv_task;
            if (peer>=0 && g->tasks[peer].pid==1 && loader::macos_profile())
              note_pane_request(*m,g_exe_path);
            else if (peer>=0 && peer!=g_task && m->sender_uid==501 && m->sender_asid &&
                     g_exe_path==pane_dependency::calendar_app && loader::macos_profile()) {
              timespec now{};
              if (!clock_gettime(CLOCK_MONOTONIC,&now))
                g->calendar_activity.sent(g->tasks[g_task].identity,g_task,g->tasks[peer].identity,
                                           m->sender_asid,uint64_t(now.tv_sec)*1000000000ull+now.tv_nsec);
            }
            if (peer >= 0 && g->tasks[peer].pid == 1 && loader::macos_profile() &&
                !strcmp(g_exe_path, "/usr/libexec/audiomxd")) {
              const unsigned endpoint = RouteDiscovery::endpoint(m->body, m->body_len);
#if !defined(NDEBUG)
              static unsigned submissions, identified;
              identified += endpoint != 0;
              ++submissions;
              if (!(submissions & (submissions-1)))
                ILOG(kLoad, "macOS routing submits=%u identified=%u tracked=%u misses=%u waits=%u",
                     submissions, identified, route_discovery.requests, route_discovery.misses, route_discovery.waits);
#endif
              if (endpoint) {
                auto remember = [&](uint32_t reply, unsigned disposition) {
                  if (!reply || reply >= kMaxPorts || disposition != R_SEND_ONCE) return false;
                  const auto& p = g->ports[reply];
                  if (p.recv_task != g_task || p.head) return false;
                  route_discovery.note(g->tasks[g_task].identity, reply, p.receiver_epoch, p.seqno, endpoint);
                  return true;
                };
                if (!remember(m->reply_port, m->reply_right)) {
                  for (unsigned i = 0; i < m->ndesc && i < 8; ++i) {
                    const auto& d = m->descs[i];
                    if ((d.type == 0 || d.type == 4) && remember(d.port, d.right)) break;
                  }
                }
              }
            }
#endif
#if defined(__OHOS__) && !defined(NDEBUG)
            if (peer == g_task && entering && locked >= entering) {
              m->self_enter_ns = entering;
              m->timing_ns = locked;
              if (worker.mode)
                g_sender_times.record(reinterpret_cast<uintptr_t>(m),entering,call.epoch,worker);
            }
            record_request(dest_id,*m);
#endif
#if defined(MINE_ACCOUNT_WAITS)
            account_request(dest_id,*m);
#endif
#if defined(MINE_DESKTOP_PROBE)
            desktop_lookups.request(dest_id, *m);
#endif
            enqueue(dest_id, m);
          } else {
            if (carried) drop_send(carried_port(carried,voucher.incarnation));
            release_destination(dest_id, right == R_SEND);
          }
        }
      }
      break;
    }
    deallocs.run();
    if (send_err) return send_err;
    if (kind != mig::Kobj::kNone) {
      mig::Request rq{a.bits, a.send_size, a.remote, a.local, a.voucher, a.id, buf + 24};
      rq.kobj_data = kdata;
      if (!mig::parse(rq)) {
        IpcHold hold;
        to.release();
        return MACH_SEND_INVALID_DATA;
      }
      uint8_t reply[4096];
      uint32_t rsize = 0;
      uint64_t interest=0;
      mig::ReadBuffer storage;
      mig::serve(c, kind, rq, reply, sizeof reply, &rsize, interest, storage);
      ILOG(kTrap, "  kobject %d id %u -> reply %u", static_cast<int>(kind), a.id, rsize);
      {
        IpcHold hold;
        if (interest) {
          if (rsize != 40) to.release();
          send_err = send_interest_locked(interest, rsize == 40 ? to : KernelReply{}, a.id + 100);
        } else if (rsize && rsize <= sizeof reply) {
          send_err = kernel_send_locked(to, reply, rsize, deallocs);
        } else {
          to.release();
          if (rsize) {
            // Only the encoded prefix is present when the body overflowed.
            discard_reply_locked(reply, sizeof reply, deallocs);
            send_err = MACH_SEND_INVALID_DATA;
          }
        }
      }
      deallocs.run();
      if (a.local && send_err) return MACH_SEND_INVALID_REPLY;
    }
  }
  if (a.options & 2) {
    int64_t timeout = (a.options & 0x100) ? static_cast<int64_t>(a.timeout_ms) : -1;
    uint32_t out_size = 0;
    int receive_tid = 0;
#if defined(__OHOS__) && !defined(NDEBUG)
    if (!(a.options & 1) && c.th) receive_tid = c.th->host_tid;
#endif
    return receive(a.rcv_name, a.options, reinterpret_cast<uint8_t*>(a.buf), a.rcv_size, timeout,
                   &out_size, receive_tid, nullptr, c.th);
  }
  return MACH_MSG_SUCCESS;
}

bool peek(uint32_t name, uint32_t* size, uint32_t* member_name) {
  IpcHold h;
  bool bad;
  uint32_t id = ready_port(name, &bad);
  if (!id) return false;
  if (size) *size = msg_size(g->ports[id].head);
  if (member_name) {
    uint32_t idx = rev(g_task)[id];
    *member_name = idx ? name_of(idx) : name;
  }
  return true;
}

uint64_t receive_into(uint32_t name, uint64_t options, uint64_t buf, uint32_t size, PortEvent& event,
                      uint64_t stack_top) {
  event = {};
  if (stack_top) {
    const uint64_t prefix = (-buf) & 7;
    if (stack_top <= buf || stack_top - buf <= prefix) size = 0;
    else if (stack_top - buf - prefix < size) size = uint32_t(stack_top - buf - prefix);
    event.address = stack_top;
  }
  return receive(name, options | 0x4 /* MACH_RCV_LARGE */, reinterpret_cast<uint8_t*>(buf),
                 size, 0, &event.size, 0, &event);
}

bool set_ready_hook(uint32_t name, ReadyHook hook, uint64_t cookie,
                    const std::atomic<uint32_t>& generation) {
  bool ready = false;
  {
    IpcHold h;
    // Match publication to the original EV_ADD while serialized with
    // clear_ready_hook. Never acquire the event lock inside IPC.
    if (generation.load(std::memory_order_acquire) != (cookie >> 32)) return true;
    Entry* e = entry(name);
    // MOVE_RECEIVE can leave a valid send name in the previous task.
    // Check ownership in the same critical section that publishes the
    // listener. Its subsequent close cannot disturb the new receiver.
    if (!e || e->port == kDead || (!e->recv && !e->pset)) return false;
    Port& p = g->ports[e->port];
    if (!p.used || !p.alive || p.recv_task != g_task ||
        (p.kind == Kind::kSet) != bool(e->pset)) return false;
    if (!g_ready_hooks.attach(g->ports, e->port, g_task, cookie)) return false;
    g_hook = hook;
    ready = p.head != nullptr;
    if (p.kind == Kind::kSet)
      for (uint32_t i = 0; i < p.nmembers; ++i) ready |= g->ports[p.members[i]].head != nullptr;
    start_watch();
  }
  if (ready) hook(cookie);
  return true;
}

void clear_ready_hook(uint32_t, uint64_t cookie) {
  IpcHold h;
  g_ready_hooks.detach(g->ports, g_task, cookie);
}

uint32_t mk_timer_create() {
  IpcHold h;
  int result = 0;
  return new_port_locked(Kind::kTimer, result);
}

int mk_timer_destroy(uint32_t name) {
  IpcHold h;
  Entry* e = entry(name);
  if (!e || g->ports[e->port].kind != Kind::kTimer) return 4;
  e->recv = false;
  kill_port(e->port);
  free_name(name);
  return 0;
}

int mk_timer_arm(uint32_t name, uint64_t deadline) {
  {
    IpcHold h;
    Entry* e = entry(name);
    if (!e || g->ports[e->port].kind != Kind::kTimer) return 4;
    g->ports[e->port].deadline = deadline;
    g->ports[e->port].armed = true;
  }
  kick_timer();
  return 0;
}

int mk_timer_cancel(uint32_t name, uint64_t* result_time) {
  IpcHold h;
  Entry* e = entry(name);
  if (!e || g->ports[e->port].kind != Kind::kTimer) return 4;
  Port& p = g->ports[e->port];
  if (result_time) *result_time = p.armed ? p.deadline : 0;
  p.armed = false;
  return 0;
}

}  // namespace idroid::ipc
