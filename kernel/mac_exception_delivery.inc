// SPDX-License-Identifier: GPL-3.0-or-later
// Guest exception delivery. Protocol reference: tiann/iDroid 39a7f0e3.
// Included in ipc.cpp. Registration and in-flight requests own separate
// rights, so changing a handler cannot invalidate a message in its queue.
namespace {
struct ExceptionCall {
  RegisteredPort handler{}, reply{};
  uint32_t id{};
  bool needs_state{};
};

const ExceptionAction* handler_for(unsigned level, uint32_t thread, uint32_t type) {
  const auto* table=level==0 ? (thread ? g->ports[thread].thread_actions : nullptr)
                             : level==1 ? g->tasks[g_task].actions : g->host_actions;
  if (!table) return nullptr;
  const uint32_t dest=table[type].right.live(g->ports);
  return dest && g->ports[dest].kind==Kind::kNormal ? &table[type] : nullptr;
}

bool post_exception(ExceptionCall& call, const ExceptionAction& act, uint32_t thread,
                    uint64_t thread_id, const mac_exception::Fault& fault,
                    const mac_exception::State& state) {
  const auto base=act.behavior&0x1fffffffu;
  const bool token=base==4 || base==5;
  const bool wide=token || (act.behavior&0x80000000u);
  call.needs_state=base==2 || base==3 || base==5;
  if (!base || base>5 || (call.needs_state && act.flavor!=1 && act.flavor!=6)) return false;
  constexpr uint32_t wide_ids[]={0, gen::MIG_mach_exception_raise,
    gen::MIG_mach_exception_raise_state,gen::MIG_mach_exception_raise_state_identity,
    gen::MIG_mach_exception_raise_identity_protected,gen::MIG_mach_exception_raise_state_identity_protected};
  constexpr uint32_t narrow_ids[]={0,gen::MIG_exception_raise,gen::MIG_exception_raise_state,
                                 gen::MIG_exception_raise_state_identity};
  call.id=wide ? wide_ids[base] : narrow_ids[base];
  call.handler=act.right;
  const auto reply=try_alloc_port(Kind::kNormal);
  if (!reply) return false;
  call.reply={reply,port_version(reply)};
  owner_link(g_task,reply);

  // exc.defs and mach_exc.defs use 4-byte packing even for 64-bit codes.
  uint32_t data[14+mac_exception::words]={0,1}; // NDR
  unsigned n=2;
  auto pair=[&](uint64_t x) { data[n++]=uint32_t(x); data[n++]=uint32_t(x>>32); };
  if (token) pair(thread_id);
  data[n++]=fault.type;
  data[n++]=2;
  for (auto code:fault.code) {
    if (wide) pair(static_cast<uint64_t>(code));
    else data[n++]=uint32_t(code);
  }
  if (call.needs_state) {
    data[n++]=act.flavor;
    if (act.flavor==1) {
      data[n++]=mac_exception::words+2;
      data[n++]=6;
    }
    data[n++]=mac_exception::words;
    memcpy(data+n,&state,sizeof state);
    n+=mac_exception::words;
  }
  uint32_t ports[2]={thread,g->tasks[g_task].task_port};
  const uint32_t count=token ? 1 : (base==2 ? 0 : 2);
  if (token) {
    const auto id=try_alloc_port(Kind::kKobj);
    if (!id) { kill_port(reply); return false; }
    g->ports[id].kobj=mig::Kobj::kTaskIdentityToken;
    g->ports[id].kobj_data=g->tasks[g_task].identity;
    ports[0]=id;
  }
  auto* m=message_storage(n*4+12*count,count);
  m->id=call.id;
  m->reply_port=reply;
  m->reply_incarnation=call.reply.incarnation;
  m->reply_right=R_SEND_ONCE;
  m->body_len=n*4;
  if (!m->packed) m->body=shm::make<uint8_t>(m->body_len);
  memcpy(m->body,data,m->body_len);
  if (count) {
    m->complex=true;
    m->ndesc=count;
    if (!m->packed) m->descs=shm::make<Desc>(count);
    for (unsigned i=0;i<count;++i) {
      auto& d=m->descs[i];
      d.port=ports[i];
      d.incarnation=port_version(d.port);
      d.right=R_SEND;
      ++g->ports[d.port].srights;
    }
  }
  ++g->ports[call.handler.id].srights;
  bind_destination(m,R_SEND);
  enqueue(call.handler.id,m);
  return true;
}

// Called with the IPC lock. A receiver may already have collected the
// message. Only remove a still-queued request with this exact reply right.
void withdraw_exception(const ExceptionCall& call) {
  const auto dest=call.handler.live(g->ports);
  if (!dest) return;
  auto& port=g->ports[dest];
  Msg* prev=nullptr;
  for (auto* m=port.head;m;prev=m,m=m->next) {
    if (m->reply_port!=call.reply.id || m->reply_incarnation!=call.reply.incarnation ||
        m->id!=call.id) continue;
    (prev ? prev->next : port.head)=m->next;
    if (port.tail==m) port.tail=prev;
    --port.count;
    release_destination(dest,m->owns_dest_send);
    m->reply_port=0;
    destroy_msg(m);
    return;
  }
}

int64_t exception_clock() {
  timespec now{};
  clock_gettime(CLOCK_MONOTONIC,&now);
  return int64_t(now.tv_sec)*1000000000+now.tv_nsec;
}

// The handler may itself be waiting for this thread. Keep each wait bounded
// and recheck thread retirement during exec. Never sleep with IPC held.
bool deliver_exception(uint64_t key, uint64_t tid, const mac_exception::Fault& fault,
                       mac_exception::State& state, int64_t timeout_ns) {
  if (!g || g_task<0 || !fault.type || fault.type>=kExceptionTypes) return false;
  for (unsigned level=0;level<3;++level) {
    ExceptionCall call;
    {
      IpcHold hold;
      const auto thread=owned_thread(key);
      if (!thread) return false;
      const auto* action=handler_for(level,thread,fault.type);
      if (!action || !post_exception(call,*action,thread,tid,fault,state)) continue;
    }
    const int64_t deadline=exception_clock()+timeout_ns;
    auto& port=g->ports[call.reply.id];
    for (;;) {
      uint32_t seq;
      int64_t left;
      {
        IpcHold hold;
        if (!call.reply.live(g->ports)) return false;
        const bool retired=!owned_thread(key);
        left=deadline-exception_clock();
        if (retired || port.head || left<=0) {
          const auto* m=port.head;
          const bool ok=!retired && m && m->id==call.id+100 && !m->complex &&
              mac_exception::decode(m->body,m->body_len,call.needs_state,state);
          if (!m) withdraw_exception(call);
          kill_port(call.reply.id);
          if (retired || ok) return ok;
          break;
        }
        seq=port.seq.load(std::memory_order_relaxed);
        port.waiters.fetch_add(1,std::memory_order_relaxed);
      }
      shm::wait(&port.seq,seq,left<50000000 ? left : 50000000);
      port.waiters.fetch_sub(1,std::memory_order_relaxed);
    }
  }
  return false;
}
} // namespace

bool exception_has_handler(uint64_t key,uint32_t type) {
  if (!g || g_task<0 || !type || type>=kExceptionTypes) return false;
  IpcHold hold;
  const auto thread=owned_thread(key);
  if (key && !thread) return false;
  for (unsigned level=0;level<3;++level)
    if (handler_for(level,thread,type)) return true;
  return false;
}

bool exception_raise(uint64_t key, uint64_t tid, const mac_exception::Fault& fault,
                     mac_exception::State& state) {
  return deliver_exception(key,tid,fault,state,2000000000);
}
