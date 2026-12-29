// SPDX-License-Identifier: GPL-3.0-or-later
// One Linux pthread runs the production start, park, wake, reset and IPC
// paths. Substitute the ARM64 branch, event source and host stack setup.
#include <cassert>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>
#include "guest_context.h"
#include "threads.cpp"
#include "ipc.cpp"

namespace idroid {
thread_local ThreadHost host{};
char g_exe_path[1024]{};
int create_host_thread(pthread_t*,const pthread_attr_t*,void*(*)(void*),void*) { std::abort(); }
ThreadHost* thread_prepare(bool,stack_t*) { return &host; }
void stop_if_suspended(ThreadHost*,ucontext_t*) { std::abort(); }
void retire_previous_image_threads() {}
void threads_retired_reset() { std::abort(); } // exec is not a real fork
struct Done {};
[[noreturn]] void finish_host_thread() {
  threads::discard_exec_worker();
  assert(!threads::owned_worker);
  throw Done{};
}
namespace loader { bool macos_profile() { return true; } }
namespace proc {
uint32_t self_persona() { return 1000; }
unsigned count;
void publish_workqueue_count(uint32_t n) { count=n; }
Cred& cred() { static Cred c{}; return c; }
AuditInfo audit_info() { return {}; }
uint32_t self_pidversion() { return 1; }
}
namespace kevent {
int workloop_collect(uint64_t,uint64_t,int,uint64_t,uint64_t,uint64_t,uint64_t*,bool,uint32_t,uint64_t) { std::abort(); }
void workloop_retire(uint64_t,uint64_t) { std::abort(); }
void workq_apply(uint64_t,int) { std::abort(); }
int workq_collect(uint64_t,int,uint64_t,uint64_t,uint64_t,uint64_t*,bool) { std::abort(); }
bool workq_pending(bool) { std::abort(); }
}
namespace vm {
unsigned attempts;
int map_anon(uint64_t*,uint64_t,uint64_t,uint32_t,int) { ++attempts; return 3; }
int protect(uint64_t,uint64_t,int) { std::abort(); }
int deallocate(uint64_t,uint64_t) { std::abort(); }
}
namespace iosurface { void port_gone(uint32_t) { std::abort(); } }
namespace memobj { void port_gone(uint64_t) { std::abort(); } }
namespace gpu { void event_port_gone(uint64_t) { std::abort(); } }
}

using namespace idroid;
using namespace idroid::threads;
constexpr unsigned rounds=128;
unsigned reused;
uint32_t voucher;
extern "C" void idroid_enter_guest_regs(const uint64_t* regs) {
  assert(owned_worker && host.thread_key && regs[1]==host.thread_port);
  ucontext_t frame{};
  trap::Ctx c{&frame,&host};
  auto cwd=[](const char* want) {
    char buf[path::kMax]{}, guest[path::kMax]{};
    assert(!path::resolve(".",true,buf,guest) && !strcmp(guest,want));
  };
  for (;;) {
    assert(mac_qos::read(host)==(reused ? 6u : 0u));
    const uint64_t control[]={0x100,0x02ff,voucher,3};
    assert(!mac_qos::control(&host,control,ipc::set_self_voucher).err);
    assert(mac_qos::read(host)==2 && ipc::bound_voucher_key==host.thread_key);
    const uint64_t invalid[]={0x100,0,host.thread_port,3};
    assert(mac_qos::control(&host,invalid,ipc::set_self_voucher).err==94);
    assert(ipc::bound_voucher_key==host.thread_key);
    const uint64_t clear[]={0x100,0,0,2};
    assert(!mac_qos::control(&host,clear,ipc::set_self_voucher).err && !ipc::bound_voucher_key);
    assert(*reinterpret_cast<uint32_t*>(host.tsd+g_reg.mach_thread_self_offset)==host.thread_port);
    cwd("/base");
    assert(!path::chdir("/",true));
    cwd("/");
    {
      ipc::IpcHold h;
      auto& p=ipc::g->ports[ipc::owned_thread(host.thread_key)];
      assert(!p.thread_voucher && !ipc::bound_voucher_key);
      assert(!ipc::set_thread_voucher(&host,p,voucher,19));
      assert(p.thread_voucher && ipc::bound_voucher_key==host.thread_key);
    }
    const uint64_t args[]={4,0,0,0};
    auto rc=workq_kernreturn(c,args);
    assert(!rc.err && rc.v1==host.thread_port && frame.uc_mcontext.pc==g_reg.wqthread);
    assert((c.x()[4]&0x20000) && (c.x()[4]&0xfff)==4 && ++reused<=rounds);
  }
}
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

int main() {
  shm::init();
  ipc::init(25);
  char root[]="/tmp/hsm-wq-XXXXXX";
  assert(mkdtemp(root));
  const auto base=std::string(root)+"/base";
  assert(!mkdir(base.c_str(),0700));
  path::set_root(root);
  assert(!path::chdir("/base"));
  g_reg={0,0x123000,4096,64,16};
  std::vector<uint8_t> stack(kWqStackSize+vm::kPage+kPthreadTOffset+g_reg.pthread_size);
  voucher=ipc::kobject_port(mig::Kobj::kVoucher,1000);
  const auto id=ipc::entry(voucher)->port;
  auto prepare=[&] {
    auto* w=new Worker{};
    w->port=ipc::thread_port_create(w->thread_key);
    w->active=true;
    w->stack_base=reinterpret_cast<uint64_t>(stack.data());
    g_workers[g_nworkers++]=w;
    return claim_start(Start{{},w->port,w->thread_key,4,w});
  };
  auto run=[](StartSlot* slot) {
    try { host_thread_main(slot); std::abort(); }
    catch (Done&) { assert(!owned_worker); }
  };
  auto* slot=prepare();
  const uint32_t first=slot->value.port;
  std::thread t(run,slot);
  for (unsigned i=0;i<=rounds;++i) {
    for (;;) {
      {
        Hold h(g_wq_lock);
        if (g_idle) {
          assert(g_nworkers==1 && g_idle->port==first && !g_idle->active);
          assert(ipc::g->ports[id].srights==1 && reused==i);
          if (i<rounds) assert(start_worker(Request{0x4004,0,6}));
          break;
        }
      }
      std::this_thread::yield();
    }
  }
  kill_others();
  t.join();
  assert(!g_idle && !g_nworkers && !proc::count && !g_constrained && !g_npending);
  assert(ipc::entry(first)->dead_urefs && !ipc::port_deallocate(first));
  assert(ipc::g->ports[id].srights==1 && !ipc::port_deallocate(voucher));
  // Neither a manager nor an ordinary request can enter the unregistered image.
  kevent_request(true);
  workloop_request(1,0);
  assert(!vm::attempts && !g_kevent_requested[1]);
  registered();
  for (int i=0;i<2;++i) kevent_request(true);
  assert(vm::attempts==2 && !g_kevent_requested[1]);
  // A late host start must see exec even after the next registration.
  auto* late=prepare();
  const auto second=late->value.port;
  kill_others();
  registered();
  std::thread delayed(run,late);
  delayed.join();
  assert(reused==rounds && !ipc::port_deallocate(second));
  auto* caller=prepare();
  owned_worker=caller->value.worker;
  const auto third=caller->value.port;
  caller->owner.store(0);
  kill_others();
  assert(!owned_worker && !ipc::port_deallocate(third));
  assert(!rmdir(base.c_str()) && !rmdir(root));
  puts("PASS 128 real workqueue reuses, TSD, cwd, voucher, parked exec, late start, caller exec, registration and failed manager retry");
}
