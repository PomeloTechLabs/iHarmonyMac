// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <cstdio>
#include <thread>
#include <sys/mman.h>
#include <sys/wait.h>
#include "guest_context.h"
#include "sysv_sem.cpp"
#include "gen/trap_names.inc"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace idroid {
thread_local ThreadHost* active;
ThreadHost* current_thread() { return active; }
namespace vm { uint64_t g_heap_start, g_heap_end; }
namespace proc {
int32_t pid=50;
int32_t self_pid() { return pid; }
Cred& cred() { static Cred c{501,501,501,20,20,20}; return c; }
bool exiting=false;
bool ending() { return exiting; }
}
}

int main() {
  using namespace idroid;
  using namespace sysv_sem;
  namespace d=darwin;
  static_assert(gen::B_semctl==254 && gen::B_semget==255 && gen::B_semop==256);
  shm::init();
  init();
  auto* data=static_cast<char*>(mmap(nullptr,8192,PROT_READ|PROT_WRITE,MAP_ANONYMOUS|MAP_PRIVATE,-1,0));
  assert(data!=MAP_FAILED && !mprotect(data+4096,4096,PROT_NONE));
  const auto base=uintptr_t(data),bad=base+4096;
  vm::g_heap_start=base;
  vm::g_heap_end=bad+4096;
  auto& info=*reinterpret_cast<Info*>(data);
  auto* v=reinterpret_cast<uint16_t*>(data+128);
  auto* op=reinterpret_cast<Op*>(data+256);
  auto good=[](trap::Sys r,uint64_t want=0) { assert(!r.err && r.v0==want); };
  assert(get(41,2,0600).err==d::ENOENT_ && get(0,65,0600).err==d::EINVAL_);
  auto created=get(41,2,kCreate|0640);
  assert(!created.err);
  int id=created.v0;
  good(get(41,0,0400),id);
  assert(get(41,2,kCreate|kExclusive).err==d::EEXIST_);
  auto ctl=[&](int cmd,int idx=0,uint64_t arg=0){ return control(id,idx,cmd,arg); };
  auto batch=[&](int n=1){ return operate(id,base+256,n); };
  good(ctl(Stat,0,base));
  assert(info.uid==501 && info.gid==20 && info.mode==0640 && info.count==2 && info.key==41 && info.seq);
  assert(ctl(GetVal,2).err==d::EINVAL_ && ctl(SetVal,0,32768).err==d::ERANGE_);
  assert(ctl(Stat,0,bad).err==d::EFAULT_ && ctl(SetAll,0,bad).err==d::EFAULT_);
  assert(batch(33).err==7 && operate(id,bad,1).err==d::EFAULT_);
  info.uid=502;
  assert(ctl(Set,0,base).err==d::EPERM_);
  proc::cred().euid=503;
  good(ctl(GetVal));
  op[0]={0,0,kNowait};
  good(batch());
  op[0]={0,1,0};
  assert(batch().err==d::EACCES_);
  assert(ctl(Remove).err==d::EPERM_);
  proc::cred().egid=123;
  assert(ctl(GetVal).err==d::EACCES_);
  proc::cred().egid=20;
  proc::cred().euid=501;
  v[0]=5; v[1]=1;
  good(ctl(SetAll,0,base+128));
  v[0]=7; v[1]=32768;
  assert(ctl(SetAll,0,base+128).err==d::ERANGE_);
  good(ctl(GetAll,0,base+128));
  assert(v[0]==5 && v[1]==1);
  op[0]={0,-2,kUndo}; op[1]={1,-2,kNowait};
  assert(batch(2).err==d::EAGAIN_);
  op[1]={2,1,0};
  assert(batch(2).err==27);
  op[1]={1,32767,0};
  assert(batch(2).err==d::ERANGE_);
  release(50);
  good(ctl(GetVal),5);
  good(ctl(GetVal,1),1);
  op[1]={1,2,kUndo};
  good(batch(2));
  good(ctl(GetVal),3);
  good(ctl(GetVal,1),3);
  good(ctl(SetVal,1,7));
  release(50);
  good(ctl(GetVal),5);
  good(ctl(GetVal,1),7);
  auto await=[&](int cmd,int n) {
    auto until=mac_signal::ticks(0)+2000000;
    for (;;) {
      auto r=ctl(cmd);
      assert(!r.err);
      if (r.v0==unsigned(n)) return;
      assert(mac_signal::ticks(0)<until);
      usleep(100);
    }
  };
  auto reap=[](pid_t child) {
    int status;
    assert(child>0 && waitpid(child,&status,0)==child && !status);
  };
  for (int i=0;i<8;++i) {
    good(ctl(SetVal,0,0));
    op[0]={0,-1,kUndo};
    const auto child=fork();
    assert(child>=0);
    if (!child) {
      shm::reset_after_fork();
      proc::pid=101+i;
      good(batch());
      // Simulate host exit without normal guest cleanup.
      _exit(0);
    }
    await(GetNcnt,1);
    good(ctl(SetVal,0,1));
    reap(child);
    good(ctl(GetVal),0);
    good(ctl(GetPid),101+i);
    release(101+i);
    release(101+i);
    good(ctl(GetVal),1);
    good(ctl(GetNcnt));
    op[0]={0,0,0};
    const auto waiter=fork();
    assert(waiter>=0);
    if (!waiter) {
      shm::reset_after_fork();
      proc::pid=201+i;
      _exit(batch().err==(i%2 ? kRemoved : 0) ? 0 : 1);
    }
    await(GetZcnt,1);
    if (i%2) {
      const auto before=id;
      good(ctl(Remove));
      created=get(41,2,kCreate|0600);
      assert(!created.err && created.v0!=unsigned(before));
      id=created.v0;
      assert(control(before,0,GetVal,0).err==d::EINVAL_);
    } else good(ctl(SetVal,0,0));
    reap(waiter);
    good(ctl(GetZcnt));
  }
  for (bool exec:{true,false}) {
    ThreadHost th{};
    op[0]={0,-1,0};
    int err=0;
    std::thread w([&]{ active=&th; err=batch().err; });
    await(GetNcnt,1);
    if (exec) {
      __atomic_store_n(&th.exec_retired,1u,__ATOMIC_SEQ_CST);
      if (auto* ptr=__atomic_load_n(&th.mach_wait_word,__ATOMIC_SEQ_CST)) shm::wake_all(ptr);
    } else assert(!mac_signal::post(30,&th));
    w.join();
    assert(err==d::EINTR_ && !th.mach_wait_word);
    good(ctl(GetNcnt));
  }
  proc::exiting=true;
  assert(batch().err==d::EINTR_ && get(0,1,0600).err==d::EINTR_ && ctl(Remove).err==d::EINTR_);
  proc::exiting=false;
  good(ctl(Remove));
  // Exhaust undo records without allowing a failed batch to commit.
  int ids[17];
  for (int i=0;i<32;++i) op[i]={uint16_t(i),1,kUndo};
  for (int i=0;i<17;++i) {
    created=get(0,64,0600);
    assert(!created.err);
    ids[i]=id=created.v0;
    assert(batch(32).err==(i==16 ? d::ENOSPC_ : 0));
    if (i==16) { good(ctl(GetVal)); break; }
    for (int j=0;j<32;++j) op[j].index+=32;
    good(batch(32));
    for (int j=0;j<32;++j) op[j].index-=32;
  }
  release(50);
  for (int k:ids) {
    id=k;
    good(ctl(GetVal));
    good(ctl(GetVal,63));
    good(ctl(Remove));
  }
  assert(!munmap(data,8192));
  puts("PASS SysV semaphores 254-256, 16 forks, atomic batches, 1024 undo records, stale IDs, removal, exit and exec");
}
