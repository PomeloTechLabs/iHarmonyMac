// SPDX-License-Identifier: GPL-3.0-or-later
// Included in ipc.cpp. Serve the three exception-port interfaces under the
// IPC lock: no numeric task slot or user name is retained across a lock drop.
static bool exception_rpc(uint32_t id) {
  return (id >= gen::MIG_host_set_exception_ports && id <= gen::MIG_host_swap_exception_ports) ||
         (id >= gen::MIG_task_set_exception_ports && id <= gen::MIG_task_swap_exception_ports) ||
         (id >= gen::MIG_thread_set_exception_ports && id <= gen::MIG_thread_swap_exception_ports);
}

namespace {
constexpr unsigned kExceptionDescriptors = 32;
struct ExceptionSnapshot {
  uint32_t count{};
  uint32_t masks[kExceptionTypes]{};
  ExceptionAction groups[kExceptionTypes]{};

  void append(uint32_t bit, ExceptionAction action) {
    if (!action.right.live(g->ports)) action = {};
    unsigned i=0;
    for (; i<count; ++i) {
      const auto& prev=groups[i];
      if (prev.right.id==action.right.id && prev.behavior==action.behavior &&
          prev.flavor==action.flavor) break;
    }
    if (i==count) {
      groups[count++]=action;
      if (action.right.id) ++g->ports[action.right.id].srights;
    }
    masks[i]|=bit;
  }
};

// A grouped reply carries its own rights, even if a swap clears the last
// registration before the caller reads it. destroy_msg handles cancellation.
Msg* exception_reply(uint32_t id, uint32_t kr, const ExceptionSnapshot* snapshot) {
  const auto n = snapshot ? snapshot->count : 0;
  const uint32_t bytes = 12 + 12*n;
  auto* m = message_storage(bytes + (snapshot ? 12*kExceptionDescriptors : 0),
                            snapshot ? kExceptionDescriptors : 0);
  m->id = id+100;
  m->body_len = bytes;
  if (!m->packed) m->body = shm::make<uint8_t>(bytes);
  uint32_t words[3+3*kExceptionTypes] = {0,1,snapshot ? n : kr};
  if (snapshot) {
    m->complex = true;
    m->ndesc = kExceptionDescriptors;
    m->descs = shm::make<Desc>(m->ndesc);
    for (unsigned i=0;i<m->ndesc;++i) {
      auto& d=m->descs[i];
      d.right=R_SEND;
      if (i>=n) continue;
      const auto& action=snapshot->groups[i];
      d.port=action.right.id;
      d.incarnation=action.right.incarnation;
      words[3+i]=snapshot->masks[i];
      words[3+n+i]=action.behavior;
      words[3+2*n+i]=action.flavor;
    }
  }
  memcpy(m->body,words,bytes);
  return m;
}

int change_exception_ports(Port& p, uint32_t id, uint32_t mask, bool update, uint32_t handler,
                           uint32_t behavior, uint32_t flavor, ExceptionSnapshot* snapshot) {
  constexpr uint32_t valid=(1u<<kExceptionTypes)-2;
  if (mask & ~valid) return 4;
  const bool host = id <= gen::MIG_host_swap_exception_ports;
  const bool thread = id >= gen::MIG_thread_set_exception_ports;
  ExceptionAction* table=nullptr;
  if (host) {
    if ((p.kobj!=mig::Kobj::kHost && p.kobj!=mig::Kobj::kHostPriv) ||
        proc::cred().euid!=0) return 4;
    table=g->host_actions;
  } else if (thread) {
    if (p.kobj!=mig::Kobj::kThread || p.owner_task<0) return 4;
    table=p.thread_actions;
  } else {
    if (p.kobj!=mig::Kobj::kTask || p.kobj_data>=kMaxTasks) return 16;
    auto& task=g->tasks[p.kobj_data];
    if (!task.used || &p!=&g->ports[task.task_port]) return 16;
    table=task.actions;
  }
  ExceptionAction next{};
  if (update && handler) {
    const uint32_t base=behavior & 0x1fffffffu;
    if (base<1 || base>5 || ((base==4 || (behavior&0x20000000u)) &&
                             !(behavior&0x80000000u))) return 4;
    const auto* e=entry(handler);
    if (!e || !e->send_urefs || e->dead_urefs || !e->port || e->port==kDead) return 17;
    const auto& dest=g->ports[e->port];
    if (!dest.used || !dest.alive) return 17;
    next={{e->port,dest.incarnation},behavior,flavor};
    if (!table && mask) table=p.thread_actions=shm::make<ExceptionAction>(kExceptionTypes);
  }
  if (!table) return 0;
  for (unsigned i=1;i<kExceptionTypes;++i) {
    const auto bit=1u<<i;
    if (!(mask & bit)) continue;
    if (snapshot) snapshot->append(bit,table[i]);
    if (update) {
      const auto old=table[i].right.live(g->ports);
      if (next.right.id) ++g->ports[next.right.id].srights;
      table[i]=next;
      drop_send(old);
    }
  }
  if (thread && update && !handler) {
    for (unsigned i=1;i<kExceptionTypes;++i)
      if (table[i].right.live(g->ports)) return 0;
    p.thread_actions=nullptr;
    shm::free(table);
  }
  return 0;
}
}  // namespace

[[gnu::noinline]] static uint64_t exception_ports_locked(const MsgArgs& a, const Entry& remote) {
  const bool update=a.id!=gen::MIG_thread_get_exception_ports_from_user &&
                    a.id!=gen::MIG_task_get_exception_ports_from_user &&
                    a.id!=gen::MIG_host_get_exception_ports;
  const bool query=a.id!=gen::MIG_thread_set_exception_ports &&
                   a.id!=gen::MIG_task_set_exception_ports &&
                   a.id!=gen::MIG_host_set_exception_ports;
  if (!remote.send_urefs || !remote.port || (a.bits&31)!=19) return MACH_SEND_INVALID_DEST;
  auto& dest=g->ports[remote.port];
  uint32_t words[9]{};
  const uint32_t bytes=update ? 36 : 12;
  bool valid=a.send_size==24+bytes && bool(a.bits&0x80000000u)==update;
  if (valid) {
    if (!vm::range_in_guest(a.buf,a.send_size) ||
        copy_local(words,reinterpret_cast<const void*>(a.buf+24),bytes)!=bytes)
      return MACH_SEND_INVALID_DATA;
    // One regular COPY_SEND descriptor, then NDR and three arguments.
    if (update) valid=words[0]==1 && (words[3]>>16)==19;
  }
  uint32_t reply=0;
  uint8_t right=R_NONE;
  if (a.local) {
    const auto* local=entry(a.local);
    const uint32_t disp=(a.bits>>8)&31;
    if (!local || local->dead_urefs || !local->port || local->port==kDead ||
        g->ports[local->port].kind==Kind::kKobj || disp<17 || disp>21 ||
        !copyin(a.local,disp,&reply,&right) || !reply || reply==kDead)
      return MACH_SEND_INVALID_REPLY;
  }
  ExceptionSnapshot old{};
  auto* out=query && reply ? &old : nullptr;
  const int kr=valid ? change_exception_ports(dest,a.id,words[update?6:2],update,
                                             words[1],words[7],words[8],out)
                     : -304; // MIG_BAD_ARGUMENTS
  if (reply) {
    auto* m=exception_reply(a.id,kr,kr ? nullptr : out);
    bind_destination(m,right);
    enqueue(reply,m);
  }
  return MACH_MSG_SUCCESS;
}
