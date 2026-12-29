// SPDX-License-Identifier: GPL-3.0-or-later
// Use actual scheduler, worker retirement and bsdthread_terminate. Substitute
// the guest CPU switch and IPC, plus a deterministic event source.
#include <cassert>
#include <cstdio>
#include <thread>
#include <barrier>
#include "guest_context.h"
#include "threads.cpp"
namespace idroid {
int create_host_thread(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*) { std::abort(); }
ThreadHost* thread_prepare(bool, stack_t*) { std::abort(); }
void stop_if_suspended(ThreadHost*,ucontext_t*) { std::abort(); }
[[noreturn]] void finish_host_thread() { throw 17; }
namespace loader { bool macos_profile() { return true; } }
namespace proc {
unsigned count;
void publish_workqueue_count(uint32_t n) { count=n; }
}
namespace ipc {
unsigned destroyed;
uint64_t last;
uint32_t thread_port_create(uint64_t&) { std::abort(); }
void thread_port_destroy(uint64_t key,uint32_t name) { assert(name==77); ++destroyed; last=key; }
uint64_t semaphore_signal(uint32_t,bool) { std::abort(); }
}
namespace kevent {
bool pending;
int delivered;
uint64_t gone;
int workloop_collect(uint64_t, uint64_t, int, uint64_t, uint64_t, uint64_t,
                     uint64_t*, bool, uint32_t, uint64_t) { return 1; }
void workloop_retire(uint64_t id, uint64_t key) {
  Hold h(threads::g_wq_lock); // no inverted lock order
  assert(id==UINT64_MAX && !gone);
  gone=key;
}
void workq_apply(uint64_t,int) { std::abort(); }
int workq_collect(uint64_t,int,uint64_t,uint64_t,uint64_t,uint64_t*,bool manager) {
  assert(manager);
  return delivered;
}
bool workq_pending(bool manager) {
  Hold h(threads::g_wq_lock);
  assert(manager);
  return pending;
}
}
namespace vm {
unsigned denied;
int map_anon(uint64_t*,uint64_t,uint64_t,uint32_t,int) { ++denied; return 3; }
int protect(uint64_t,uint64_t,int) { std::abort(); }
int deallocate(uint64_t,uint64_t) { std::abort(); }
}
}
extern "C" void idroid_enter_guest_regs(const uint64_t*) { std::abort(); }
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace idroid::threads {
Worker* install(uint64_t key, bool active=true, bool constrained=false) {
  auto* w=new Worker{};
  w->thread_key=key;
  w->port=77;
  w->active=active;
  w->constrained=constrained;
  g_constrained+=constrained;
  if (!active) { w->next_idle=g_idle; g_idle=w; }
  g_workers[g_nworkers++]=w;
  proc::publish_workqueue_count(g_nworkers);
  return w;
}
void terminate(uint64_t key) {
  // Run off the group leader, as the production main thread parks.
  std::thread host([=]{
    ThreadHost th{};
    th.thread_key=key;
    th.thread_port=77;
    trap::Ctx ctx{nullptr,&th};
    uint64_t args[]={0,0,77,0};
    try { bsdthread_terminate(ctx,args); assert(false); }
    catch (int done) { assert(done==17 && !th.thread_key); }
  });
  host.join();
  assert(ipc::last==key);
}
void empty() {
  assert(!g_nworkers && !g_idle && !g_constrained && !g_npending && !proc::count);
  assert(!g_manager_busy && !g_kevent_requested[1] && !g_workers[0]);
}
void exercise() {
  install(101,true,true);
  terminate(102); // ordinary pthread, even the same port is not the same thread
  assert(g_nworkers==1 && g_constrained==1);
  auto* idle=install(103,false);
  g_pending[g_npending++]={4};
  terminate(101);
  assert(g_nworkers==1 && proc::count==1 && !g_npending && g_workers[0]==idle);
  assert(idle->wake==1 && idle->active && idle->constrained && g_constrained==1);
  terminate(103);
  retire_worker(103);
  empty();

  auto* old=install(201);
  auto* alt=install(202);
  auto* next=install(203,false);
  GuestRegs regs{};
  constexpr uint32_t manager=kFlagManager|kFlagKevent;
  kevent::delivered=1;
  assert(wq_regs(*old,manager,false,&regs) && old->manager && g_manager_busy);
  assert(!wq_regs(*alt,manager,false,&regs) && !alt->manager);
  alt->req={kFlagWorkloop|kFlagKevent,UINT64_MAX};
  assert(wq_regs(*alt,alt->req.upcall_flags,false,&regs));
  terminate(202);
  assert(kevent::gone==202 && g_manager_busy && !g_kevent_requested[1]);
  kevent::pending=true;
  terminate(201);
  assert(!g_manager_busy && g_kevent_requested[1] && next->wake==1 && !g_idle);
  assert(wq_regs(*next,next->req.upcall_flags,true,&regs) && g_manager_busy);
  kevent::pending=false;
  kevent::delivered=0;
  assert(!wq_regs(*next,manager,true,&regs) && !g_manager_busy && !next->manager);
  terminate(203);
  empty();

  // Admission limit remains in force. Only the overcommit request fits
  // when a non-constrained worker exits while 64 constrained jobs run.
  for (int i=0;i<kMaxConstrained;++i) install(300+i,true,true);
  install(400);
  next=install(401,false);
  g_pending[g_npending++]={4};
  g_pending[g_npending++]={0x10004};
  terminate(400);
  assert(g_constrained==kMaxConstrained && g_npending==1 && !next->constrained);
  assert(next->req.upcall_flags==0x10004 && g_pending[0].upcall_flags==4);
  terminate(300);
  assert(vm::denied==1 && g_npending==1 && g_constrained==kMaxConstrained-1);
  assert(park_until_request(next) && next->constrained && !g_npending);
  for (int i=1;i<kMaxConstrained;++i) retire_worker(300+i);
  retire_worker(401);
  empty();

  // Timeout path already unlinked and freed its worker before libpthread exits.
  auto* timed=install(501,false);
  { Hold h(g_wq_lock); remove_worker_locked(0); }
  exit_worker(timed,true,&regs);
  assert(regs.x[5]==UINT32_MAX);
  terminate(501);
  assert(ipc::destroyed==9);
  empty();

  for (int i=0;i<128;++i) {
    const auto key=600+i;
    install(key,true,true);
    std::barrier sync(2);
    std::thread peer([&]{ sync.arrive_and_wait(); retire_worker(key); });
    sync.arrive_and_wait();
    retire_worker(key);
    peer.join();
    empty();
  }
  puts("PASS workqueue terminate, manager handoff, workloop identity, pending requests, failed replacement, idle exit and 128 competing retirements");
}
}
int main() { idroid::threads::exercise(); }
