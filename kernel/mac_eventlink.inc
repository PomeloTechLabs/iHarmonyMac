// SPDX-License-Identifier: GPL-3.0-or-later
// Included in ipc.cpp. Darwin mach_eventlink.defs 716200-716203 and
// iDroid's counted, paired events. The reply owns both rights until copyout.
namespace {
constexpr uint32_t kEventThread = 1, kEventOnWait = 2, kEventWaiting = 4;

Port* event_port(uint32_t name) {
  const Entry* e = entry(name);
  if (!e || !e->send_urefs || !e->port || e->port == kDead) return nullptr;
  Port& p = g->ports[e->port];
  return p.used && p.alive && p.kind == Kind::kKobj && p.kobj == mig::Kobj::kEventlink ? &p : nullptr;
}

Msg* create_event_pair() {
  const uint32_t first = try_alloc_port(Kind::kKobj);
  if (!first) return nullptr;
  const uint32_t second = try_alloc_port(Kind::kKobj);
  if (!second) {
    free_port(first);
    return nullptr;
  }
  auto* m = message_storage(24, 2);
  if (!m->packed) m->descs = shm::make<Desc>(2);
  m->complex = true;
  m->ndesc = 2;
  for (unsigned i = 0; i < 2; ++i) {
    const auto id = i ? second : first;
    auto& p = g->ports[id];
    p.kobj = mig::Kobj::kEventlink;
    p.srights = 1;
    p.event_peer = event_key(i ? first : second);
    p.event_thread = 0;
    p.event_generation = p.event_mode = 0;
    auto& d = m->descs[i];
    d.port = id;
    d.incarnation = p.incarnation;
    d.right = R_SEND;
  }
  return m;
}

int associate_event(Port& p, const uint32_t* args) {
  // One COPY_SEND thread descriptor, NDR, four 64-bit values and option.
  if (args[0] != 1 || args[3] != (19u << 16)) return -304;
  for (unsigned i = 6; i < 14; ++i) if (args[i]) return 4;  // no copyin counters
  const auto thread = args[1], option = args[14];
  if (option > 1 || bool(thread) == bool(option)) return 4;
  uint64_t key = 0;
  if (thread) {
    const auto* e = entry(thread);
    if (!e || !e->send_urefs || !e->port || e->port == kDead) return 4;
    key = event_key(e->port);
    if (!owned_thread(key)) return 4;
  }
  if (p.event_mode) return 13;  // KERN_NAME_EXISTS
  p.event_thread = key;
  p.event_mode = thread ? kEventThread : kEventOnWait;
  return 0;
}

uint64_t eventlink_rpc_locked(const MsgArgs& a, const Entry& remote) {
  using namespace gen;
  const bool create = a.id == MIG_mach_eventlink_create;
  const bool destroy = a.id == MIG_mach_eventlink_destroy;
  const bool associate = a.id == MIG_mach_eventlink_associate;
  const bool disassociate = a.id == MIG_mach_eventlink_disassociate;
  const auto dest = remote.port;
  Port& p = g->ports[dest];
  const bool endpoint = p.kobj == mig::Kobj::kEventlink;
  if (!remote.send_urefs || (a.bits & 31) != (destroy && endpoint ? 17u : 19u))
    return MACH_SEND_INVALID_DEST;
  uint32_t args[15]{};
  const bool valid = bool(a.bits >> 31) == associate &&
                     a.send_size == (associate ? 84u : destroy ? 24u : 36u);
  if (valid && !destroy && (!vm::range_in_guest(a.buf, a.send_size) ||
      copy_local(args, reinterpret_cast<const void*>(a.buf + 24), a.send_size - 24) != a.send_size - 24))
    return MACH_SEND_INVALID_DATA;
  uint32_t reply = 0;
  uint8_t right = R_NONE;
  if (a.local) {
    const auto* local = entry(a.local);
    const auto disp = (a.bits >> 8) & 31;
    if (!local || local->dead_urefs || !local->port || local->port == kDead ||
        g->ports[local->port].kind == Kind::kKobj || disp < 17 || disp > 21 ||
        !copyin(a.local, disp, &reply, &right) || !reply || reply == kDead)
      return MACH_SEND_INVALID_REPLY;
  }
  int32_t kr = 0;
  Msg* msg = nullptr;
  if (!create && !destroy && !associate && !disassociate) kr = -303;
  else if (!valid) kr = -304;
  else if (create) {
    if (p.kobj != mig::Kobj::kTask || dest != g->tasks[g_task].task_port) kr = 16;
    else if (args[2] & 2) kr = 46;  // MELC_OPTION_WITH_COPYIN
    else if (args[2] != 1) kr = 4;
    else if (reply && !(msg = create_event_pair())) kr = 6;
  } else if (!endpoint) kr = -303;
  else if (destroy) unlink_event(p);
  else if (!event_peer(p)) kr = 37;
  else if (associate) kr = associate_event(p, args);
  else if (args[2] || !p.event_mode) kr = 4;
  else {
    ++p.event_generation;
    p.event_thread = p.event_mode = 0;
    wake(dest);
  }
  // The destroy endpoint is MOVE_SEND. Consume only that one reference.
  if (destroy && endpoint) {
    uint32_t moved;
    uint8_t type;
    if (copyin(a.remote, 17, &moved, &type)) drop_send(moved);
  }
  if (reply) {
    if (!msg) {
      const int32_t body[] = {0, 1, kr};
      msg = message_storage(sizeof body);
      msg->body_len = sizeof body;
      if (!msg->packed) msg->body = shm::make<uint8_t>(sizeof body);
      memcpy(msg->body, body, sizeof body);
    }
    msg->id = a.id + 100;
    bind_destination(msg, right);
    enqueue(reply, msg);
  }
  return MACH_MSG_SUCCESS;
}
}  // namespace

uint64_t eventlink_signal(uint32_t name) {
  IpcHold lock;
  auto* p = event_port(name);
  if (!p) return semaphore_error(name);
  auto* peer = event_peer(*p);
  if (!peer) return 37;
  post_token(*peer);
  return 0;
}

uint64_t eventlink_wait(uint32_t name, uint64_t& count, bool signal, int64_t timeout_ns, ThreadHost* th) {
  const auto now = []() -> int64_t {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return int64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
  };
  const auto start = timeout_ns > 0 ? now() : 0;
  const int64_t deadline = timeout_ns > INT64_MAX - start ? INT64_MAX : start + timeout_ns;
  Port* p = nullptr;
  uint32_t incarnation = 0, generation = 0;
  uint64_t initial = 0;
  bool interrupted = false, parked = false;
  for (;;) {
    uint32_t seq;
    int64_t left = -1;
    {
      IpcHold lock;
      if (!p) {
        p = event_port(name);
        if (!p) return semaphore_error(name);
        auto* peer = event_peer(*p);
        if (!peer || retiring(th)) return 37;
        if (p->event_mode == kEventThread) {
          if (!th || __atomic_load_n(&th->thread_key, __ATOMIC_ACQUIRE) != p->event_thread ||
              !owned_thread(p->event_thread)) return 4;
        } else if (p->event_mode != kEventOnWait) return 4;
        p->event_mode |= kEventWaiting;
        incarnation = p->incarnation;
        generation = p->event_generation;
        initial = p->kobj_data;
        if (signal) post_token(*peer);
      }
      // A delayed waiter must not release a new association's claim.
      if (!p->used || !p->alive || p->incarnation != incarnation ||
          p->event_generation != generation) {
        count = initial;
        return 37;
      }
      const auto finish = [&](uint64_t kr) {
        p->event_mode &= ~kEventWaiting;
        if (kr) count = initial;
        return kr;
      };
      if (retiring(th) || !p->event_peer) return finish(37);
      if (p->kobj_data > count) {
        // A blocking wake acknowledges one crossing. Preserve any later
        // signals for the next call, even when they beat our reacquisition.
        count = parked ? count + 1 : p->kobj_data;
        return finish(0);
      }
      if (interrupted) return finish(14);
      if (!timeout_ns || (timeout_ns > 0 && (left = deadline - now()) <= 0)) {
        return finish(49);
      }
      parked = true;
      seq = p->seq.load(std::memory_order_relaxed);
      p->waiters.fetch_add(1, std::memory_order_relaxed);
    }
    wait_on_port(th, p->seq, seq, left, &interrupted);
    p->waiters.fetch_sub(1, std::memory_order_relaxed);
  }
}
