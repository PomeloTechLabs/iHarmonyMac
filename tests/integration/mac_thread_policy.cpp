// SPDX-License-Identifier: GPL-3.0-or-later
// Darwin thread policies and bsdthread_ctl with real MIG wire parsing.
// Substitute the live-thread and processor-set lookup, never a host scheduler.
#include <cassert>
#include <cstdio>
#include <thread>
#include "guest_context.h"
#include "mig.cpp"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace idroid {
ThreadHost worker{};
int thread_policy_port(uint64_t key,const qos_nice::PolicyAction* action,int rel,uint32_t& state) {
  if (key!=worker.thread_key) return 4;
  if (action) mac_qos::apply(worker,*action,rel);
  state=mac_qos::read(worker);
  return 0;
}
namespace ipc {
mig::Kobj kobject_of(uint32_t name,uint64_t*,bool require_send) {
  assert(require_send);
  return name==63 ? mig::Kobj::kProcessorSet : mig::Kobj::kTask;
}
}
}

int main() {
  using namespace idroid;
  using namespace idroid::mig;
  namespace q=qos_nice;
  namespace m=mac_qos;
  worker.thread_key=(11ull<<32)|23;
  assert(q::main_priority(false)==0x8ff && q::main_priority(true)==0x20ff);
  assert(m::priority(m::initial(q::kPthreadStartSetSched|56))==56);
  const auto initial=m::initial(q::kPthreadStartQosClass|0x10fc);
  assert(m::relative(initial)==-3 && (initial&7)==5);
  const uint32_t pp=q::kPrioOverrideQosFlag|(32<<14)|0x08fc;
  const auto w=q::decode_workq_request_qos(pp);
  assert(w.upcall_qos==4 && w.sched_qos==6);
  auto ctl=[&](uint64_t a,uint64_t b,uint64_t c,uint64_t d) {
    const uint64_t args[]={a,b,c,d};
    return m::control(&worker,args,[](ThreadHost*,uint32_t v){return v==11;});
  };
  for (unsigned i=1;i<=6;++i) {
    assert(ctl(0x800,i,0,0).v0>0 && ctl(0x800,i,1,0).v0>0);
    assert(m::parallelism(i,0,0,cpu_topo::classify(12,nullptr,0)).v0==12);
  }
  assert(m::parallelism(1,1,0,cpu_topo::classify(-1,nullptr,0)).v0==1);
  assert(ctl(0x800,0,2,0).v0>0 && ctl(0x800,1,2,0).err==22);
  assert(ctl(0x800,0,0,0).err==22 && ctl(0x800,7,0,0).err==22 && ctl(0x800,1,0,1).err==22);
  assert(ctl(0x800,1,4,0).err==45 && ctl(0x800,1,8,0).err==22);
  assert(ctl(0x100,pp,0,1).err==22 && ctl(0x100,pp,0,0x40).err==22);
  assert(ctl(0x100,0,77,3).err==94 && ctl(0x100,pp,77,0x43).err==2);
  assert((m::read(worker)&7)==6 && m::relative(m::read(worker))==-3);
  uint32_t output[24]{};
  auto submit=[&](uint32_t id,std::initializer_list<int32_t> data,unsigned pset=0,
                  unsigned disposition=19,bool stale=false) {
    uint32_t words[32]{};
    if (pset) { words[0]=1; words[1]=pset; words[3]=disposition<<16; }
    const unsigned args=pset ? 6 : 2;
    memcpy(words+args,data.begin(),4*data.size());
    Request rq{pset ? 0x80000013u : 19u,24u+4u*unsigned(args+data.size()),5,6,0,id,
               reinterpret_cast<uint8_t*>(words)};
    rq.kobj_data=worker.thread_key+(stale ? (1ull<<32) : 0);
    assert(parse(rq));
    memset(words,0x55,sizeof words);  // Only the validated copy is authoritative.
    memset(output,0xdd,sizeof output);
    Reply r(rq,reinterpret_cast<uint8_t*>(output),sizeof output);
    auto size=policy_call(Kobj::kThread,rq,r);
    assert(size==output[1] && output[5]==id+100 && size>=36);
    if (output[8]) assert(size==36);
    return output[8];
  };
  assert(!submit(3618,{9,2,0}) && output[9]==2 && output[10]==6 && int(output[11])==-3 && !output[12]);
  assert(!submit(3618,{9,2,1}) && !output[10] && !output[11] && output[12]==1);
  assert(submit(3618,{9,1,0})==4 && submit(3618,{9,2})==4);
  assert(submit(3617,{9,2,7,0})==4 && submit(3617,{9,2,0,-1})==4);
  assert(submit(3617,{9,2,1,-16})==4 && submit(3617,{9,2,1})==4);
  assert(submit(3617,{9,-1})==4 && submit(3617,{9,2,4,0},0,19,true)==4);
  assert(!submit(3617,{9,2,3,-1}) && m::priority(m::read(worker))==19);
  assert(!submit(3617,{5,1,0x1000}) && m::priority(m::read(worker))==4);
  assert(!submit(3618,{5,1,0}) && output[10]==0x1000);
  assert(!submit(3617,{5,1,0}));
  assert(!submit(3617,{3,1,-10}) && m::priority(m::read(worker))==21);
  assert(!submit(3618,{3,1,0}) && int(output[10])==-10);
  assert(submit(3616,{3,1,10,1})==28 && submit(3616,{1,1,128,1})==4);
  assert(!submit(3616,{1,1,43,0}) && m::priority(m::read(worker))==43);
  assert(submit(3624,{1,1,33,1,63})==4 && submit(3624,{1,1,33,1,63},64)==4);
  assert(submit(3624,{1,1,33,1,63},63,17)==4 && submit(3624,{1,1,33,1},63)==4);
  assert(submit(3624,{1,1,33,1,128},63)==4 && submit(3624,{1,1,33,-1,63},63)==4);
  assert(!submit(3624,{2,2,42,5,1,63},63) && m::priority(m::read(worker))==42);
  assert(submit(3617,{2,4,10,12,9,1})==4);
  assert(!submit(3617,{2,4,10,6,9,1}) && (m::read(worker)&q::kStateRealtimeBit));
  assert(!submit(3618,{2,4,0}) && output[14]==1);
  assert(!ctl(0x100,0,0,8).err && !(m::read(worker)&q::kStateRealtimeBit));
  int calls=0;
  m::reset(worker,2);
  m::sync_with(worker,{0,20},[](int) { std::abort(); return true; });
  m::sync_with(worker,{0,0},[&](int target){ ++calls; assert(target==6); return true; });
  m::sync_with(worker,{0,0},[](int){ std::abort(); return false; });
  m::reset(worker,6);
  m::sync_with(worker,{0,-2},[&](int target){ ++calls; assert(target==(calls==2 ? -2 : 0)); return target==0; });
  assert(calls==3);
  for (int i=0;i<64;++i) {
    m::reset(worker,0);
    std::thread t([&]{ m::apply(worker,{0,q::PolicyOp::kSetBackground,1},0); });
    assert(!ctl(0x100,0x10fd,11,3).err);
    t.join();
    assert(m::read(worker)==m::with_relative(q::kStateBackgroundBit|5,-2));
  }
  puts("PASS Darwin thread policy 3616 3617 3618 3624, SET_SELF, parallelism and 64 races");
}
