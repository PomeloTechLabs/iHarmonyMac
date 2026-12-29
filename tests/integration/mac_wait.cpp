// SPDX-License-Identifier: GPL-3.0-or-later
// Actual wait handlers, Linux child events and guest copyout with a small
// stand-in guest table. No process outside this test is waited on or signalled.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <thread>
#include <utility>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include "guest_context.h"
#include "proc.h"
#include "vm.h"
#include "shm.h"
#include "host_memory.h"
#include "darwin.h"
#include "mac_orphans.h"
#include "../sdk/include/mine/kinfo_abi.h"
#include "mac_process_list.h"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace idroid {
namespace vm { uint64_t g_heap_start, g_heap_end; }
namespace proc {
namespace d = idroid::darwin;
constexpr int kMaxProcs = 16, g_self = 0;
struct Proc {
  bool used, exited;
  int32_t pid, ppid, pgid, host_pid, status;
  Cred cred;
  mine::orphans::State orphan;
};
struct Table {
  shm::Lock lock, child_wait[kMaxProcs];
  std::atomic<uint32_t> child_changes[kMaxProcs], identity_epoch;
  int identity_pid;
  Proc procs[kMaxProcs];
};
Table table{}, *g=&table;
Proc& self() { return g->procs[0]; }
struct CoalitionNotifications {};
void mark_exited(Proc& p, CoalitionNotifications&) { assert(p.used); p.exited=true; }
int reap_locked(Proc& p) {
  assert(p.exited && p.used && !p.orphan.spawn_pending && !p.orphan.failed_spawn);
  p.used=false;
  shm::wake_all(&g->child_changes[0]);
  return p.pid+100;
}
std::atomic<int> destroyed{};
namespace ipc {
void task_destroy(int task, int pid) { assert(task==pid+100); ++destroyed; }
}
int linux_signal_to_darwin(int sig) {
  return sig==SIGSTOP ? 17 : sig==SIGCONT ? 19 : sig==SIGUSR1 ? 30 : sig;
}
#include "mac_wait.inc"
}
}
using namespace idroid;
using namespace idroid::proc;

namespace {
struct Memory {
  uint64_t a;
  ChildInfo info;
  uint64_t b;
  GuestUsage usage;
  uint64_t c;
  int status;
  uint32_t d;
};
Memory* mem;
uint64_t bad;
int spawned=0;
trap::Sys w4(int selector, int flags=0, uint64_t status=0, uint64_t usage=0) {
  uint64_t a[]={uint64_t(selector),status,uint64_t(flags),usage};
  return wait_children(a,false);
}
trap::Sys wid(int type, int id, int flags, uint64_t address=0) {
  uint64_t a[]={uint64_t(type),uint64_t(id),address ? address : uintptr_t(&mem->info),uint64_t(flags)};
  return wait_id(a);
}
void ready(int host, int kind=WEXITED) {
  siginfo_t si{};
  assert(!waitid(P_PID,host,&si,kind|WNOWAIT) && si.si_pid==host);
}
struct Child {
  int fd=-1;
  Proc& p;
  Child(int slot, int pid, int group, int code, bool held=false) : p(g->procs[slot]) {
    assert(!p.used);
    int fds[2];
    assert(!pipe(fds));
    auto host=::fork();
    assert(host>=0);
    if (!host) {
      close(fds[1]);
      char b;
      if (held && read(fds[0],&b,1)!=1) _exit(123);
      _exit(code);
    }
    ++spawned;
    close(fds[0]);
    if (held) fd=fds[1];
    else { close(fds[1]); ready(host); }
    p={true,false,pid,self().pid,group,host,0,{},{}};
    p.cred.ruid=501;
  }
  void finish() { assert(fd>=0 && write(fd,"x",1)==1); close(fd); fd=-1; }
  ~Child() {
    if (fd>=0) close(fd);
    assert(!p.used);
    assert(waitpid(p.host_pid,nullptr,WNOHANG)==-1 && errno==ECHILD);
  }
};

void groups() {
  Child a(1,31,30,10,true), b(2,32,32,20);
  auto st=uintptr_t(&mem->status);
  mem->status=123;
  for (int sel : {0,-30,31}) {
    auto r=w4(sel,1,st);
    assert(!r.err && !r.v0 && mem->status==123);
  }
  assert(w4(INT32_MIN,1).err==darwin::ECHILD_ && w4(-91,1).err==darwin::ECHILD_);
  mem->info.pid=77;
  assert(!wid(2,30,5).err && !mem->info.pid);
  assert(!wid(0,0,36).err && mem->info.pid==32);
  assert(!wid(2,32,36).err && mem->info.pid==32 && mem->info.signo==20 &&
         mem->info.code==1 && mem->info.uid==501 && mem->info.status==20);
  assert(w4(-32,0,st).v0==32 && mem->status==(20<<8));
  assert(w4(-32,1).err==darwin::ECHILD_);
  a.finish();
  assert(w4(0,0,st).v0==31 && mem->status==(10<<8));
  assert(w4(-1,1).err==darwin::ECHILD_);
}
void copyout() {
  Child a(1,38,0,14), b(2,39,39,15);
  auto st=uintptr_t(&mem->status), ru=uintptr_t(&mem->usage);
  assert(wid(2,1,4,bad).err==darwin::EFAULT_);
  assert(wid(1,38,36,1).err==darwin::EFAULT_);
  assert(w4(38,0,bad).err==darwin::EFAULT_);
  assert(w4(38,0,st,bad).err==darwin::EFAULT_);
  assert(!wid(2,1,36).err && mem->info.pid==38 && mem->info.status==14);
  assert(w4(38,0,st,ru).v0==38 && mem->status==(14<<8));
  assert(mem->usage.minflt>0 && !(mem->usage.maxrss%1024) && !mem->usage.user.pad);
  assert(!wid(0,0,4).err && mem->info.pid==39 && mem->info.status==15);
  assert(wid(1,39,5).err==darwin::ECHILD_);
  for (int flags : {0,2,32,64,-1}) assert(wid(0,0,flags).err==darwin::EINVAL_);
  assert(wid(3,1,4).err==darwin::EINVAL_ && wid(1,0,4).err==darwin::EINVAL_);
  assert(wid(2,-1,4).err==darwin::EINVAL_);
}
void states() {
  Child a(1,45,45,9,true);
  assert(!kill(a.p.host_pid,SIGSTOP));
  ready(a.p.host_pid,WSTOPPED);
  assert(!wid(1,45,40).err && mem->info.code==5 && mem->info.status==17);
  assert(!wid(1,45,5).err && !mem->info.pid);
  assert(w4(45,2,uintptr_t(&mem->status)).v0==45 && mem->status==(17<<8|127));
  assert(a.p.used && !a.p.exited);
  assert(!kill(a.p.host_pid,SIGCONT));
  ready(a.p.host_pid,WCONTINUED);
  assert(!wid(2,45,16).err && mem->info.code==6 && mem->info.status==19 && a.p.used);
  assert(!kill(a.p.host_pid,SIGUSR1));
  ready(a.p.host_pid);
  assert(!wid(1,45,36).err && mem->info.code==2 && mem->info.status==30);
  assert(w4(45,0,uintptr_t(&mem->status)).v0==45 && mem->status==30);
}
void publication() {
  Child a(1,53,53,10), b(2,54,54,127);
  a.p.orphan.spawn_pending=true;
  b.p.orphan.failed_spawn=true;
  assert(w4(54,1).err==darwin::ECHILD_);
  auto check=w4(-1,1);
  assert(!check.err && !check.v0);
  b.p.exited=true;
  assert(mine::orphans::collect(b.p,self().pid,54,b.p.host_pid,0));
  b.p.used=false;
  g->child_changes[0].store(0);
  trap::Sys result;
  std::thread t([&]{result=w4(-1);});
  while (!g->child_changes[0].load()) std::this_thread::yield();
  {
    shm::Hold lock(g->lock);
    a.p.orphan.spawn_pending=false;
    shm::wake_all(&g->child_changes[0]);
  }
  t.join();
  assert(!result.err && result.v0==53);
}
void adopted() {
  self().pid=1;
  Child a(1,61,30,1);
  a.p.exited=true;
  a.p.status=0x12340100;
  a.p.ppid=58;
  g->identity_pid=61;
  assert(w4(-1,1).err==darwin::ECHILD_);
  a.p.orphan.spawn_pending=true;
  assert(mine::orphans::adopt(g->procs,58)==1 && !a.p.orphan.spawn_pending);
  assert(!wid(1,61,36).err && mem->info.status==0x123401);
  assert(w4(-30,0,uintptr_t(&mem->status)).v0==61 && mem->status==a.p.status);
  assert(!g->identity_pid && g->identity_epoch.load());
  Child b(2,62,30,127);
  b.p.exited=true;
  b.p.status=6;
  assert(!wid(1,62,4).err && mem->info.status==6 && mem->info.code==2);
  self().pid=30;
}
void race(int pid) {
  Child a(1,pid,41,42,true);
  trap::Sys x,y;
  std::thread one([&]{x=w4(-41);});
  std::thread two([&]{y=w4(pid);});
  a.finish();
  one.join();
  two.join();
  if (x.err) std::swap(x,y);
  assert(x.v0==unsigned(pid) && !x.err && y.err==darwin::ECHILD_);
}
}
int main() {
  auto page=size_t(sysconf(_SC_PAGESIZE));
  void* base=mmap(nullptr,page*2,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(base!=MAP_FAILED);
  vm::g_heap_start=uintptr_t(base);
  vm::g_heap_end=uintptr_t(base)+2*page;
  bad=uintptr_t(base)+page;
  assert(!mprotect(reinterpret_cast<void*>(bad),page,PROT_NONE));
  mem=static_cast<Memory*>(base);
  mem->a=mem->b=mem->c=mem->d=0xcafef00d;
  self().used=true;
  self().pid=self().pgid=30;
  groups();
  copyout();
  states();
  publication();
  adopted();
  for (int i=0;i<64;++i) race(80+i);
  assert(destroyed==spawned-1 && spawned==73);
  assert(mem->a==mem->b && mem->b==mem->c && mem->c==mem->d && mem->d==0xcafef00d);
  assert(!munmap(base,page*2));
  puts("PASS 73 forks, guest groups, wait4/waitid, stop, resume, peek, rusage, bad outputs, adoption, pending, failed and 64 competing waits");
}
