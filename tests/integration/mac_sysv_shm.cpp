// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise Darwin IDs, the actual guest VM and per-boot files without
// allocating a host System V object or touching an existing guest volume.
#include <cassert>
#include <cstdio>
#include <sys/wait.h>
#include "guest_context.h"
#include "sysv_shm.cpp"
#include "memobj.cpp"
#include "gen/trap_names.inc"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace idroid {
ThreadHost* current_thread() { return nullptr; }
namespace loader {
bool macos_profile() { return true; }
bool arm64_application() { return false; }
void bind_cfstrings(uint64_t, uint64_t) { std::abort(); }
void forget_application_text(uint64_t, uint64_t) {}
bool snapshot_mapping(uint64_t,uint64_t,uint64_t,unsigned,unsigned,uint64_t) { return false; }
}
namespace proc {
int32_t pid=50;
int32_t self_pid() { return pid; }
Cred& cred() { static Cred c{501,501,501,20,20,20}; return c; }
bool exiting=false;
bool ending() { return exiting; }
int host_pids(int32_t* out, int cap) { assert(cap>0); out[0]=getpid(); return 1; }
}
}

int main() {
  using namespace idroid;
  using namespace sysv_shm;
  namespace d=darwin;
  static_assert(gen::B_shmat==262 && gen::B_shmctl==263 && gen::B_shmdt==264 && gen::B_shmget==265);
  char tmp[]="/tmp/ihmac-sysv-XXXXXX";
  assert(mkdtemp(tmp));
  path::set_shm_parent(tmp);
  shm::init();
  memobj::init();
  init();
  const auto page=vm::kPage, lo=vm::kAllocHint;
  const auto span=(kAttaches+16)*page;
  auto* area=mmap(reinterpret_cast<void*>(lo),span,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE,-1,0);
  assert(area==reinterpret_cast<void*>(lo));
  const auto base=lo+span-page;
  assert(!mprotect(reinterpret_cast<void*>(base),page,PROT_READ|PROT_WRITE));
  vm::mark(base,page,true,3);
  auto& info=*reinterpret_cast<Info*>(base);
  auto good=[](trap::Sys r,uint64_t want=0) { assert(!r.err && r.v0==want); };
  assert(get(41,page,0600).err==d::ENOENT_ && get(0,0,0600).err==d::EINVAL_);
  assert(get(0,kMaxSize+1,0600).err==d::EINVAL_);
  auto created=get(41,page+1,kCreate|0640);
  assert(!created.err && created.v0>0 && temporary_fd.load()==-1);
  int id=created.v0;
  good(get(41,0,0400),id);
  assert(get(41,2,kCreate|kExclusive).err==d::EEXIST_);
  assert(get(41,2*page,0400).err==d::EINVAL_);
  auto ctl=[&](int cmd,uint64_t arg=base){ return control(id,cmd,arg); };
  auto count=[&](int n){ good(ctl(Stat)); assert(info.nattch==n); };
  count(0);
  assert(info.creator==501 && info.uid==501 && info.gid==20 && info.mode==0640 && info.key==41);
  assert(info.cpid==50 && info.segsz==page+1 && info.seq && !info.internal);
  assert(ctl(Stat,lo).err==d::EFAULT_ && ctl(Set,lo).err==d::EFAULT_ && ctl(Stat,UINT64_MAX).err==d::EFAULT_);
  assert(ctl(1000).err==d::EINVAL_);
  info.uid=502;
  assert(ctl(Set).err==d::EPERM_);
  info.uid=501;
  info.mode=0644;
  good(ctl(Set));
  count(0);
  assert(info.mode==0644);
  info.mode=0640;
  good(ctl(Set));
  char hp[path::kMax+96];
  assert(backing_path(id&65535,info.seq,hp,sizeof hp));
  assert(private_name(strrchr(hp,'/')+1) && !private_name("sysv-shmuser"));
  struct stat st{};
  assert(!stat(hp,&st) && st.st_size==off_t(page*2) && (st.st_mode&0777)==0600);
  assert(!truncate(hp,page));
  assert(attach(id,lo,0).err==d::EIO_ && !table->used && temporary_fd.load()==-1);
  assert(!truncate(hp,page*2));
  assert(attach(id,1,0).err==d::EINVAL_ && attach(id,UINT64_MAX,kShmRnd).err==d::EINVAL_);
  assert(attach(id,base,0).err==d::EINVAL_ && !table->used);
  assert(attach(id,lo,1).err==d::EINVAL_ && !vm::sysv_change.load());
  good(attach(id,0,0),lo);
  assert(attach(id,lo+page,0).err==d::EINVAL_);
  count(1);
  assert(info.lpid==50 && info.atime && !info.dtime);
  const auto ro=lo+page*2;
  proc::cred().euid=502;
  assert(ctl(Remove).err==d::EPERM_ && attach(id,ro,0).err==d::EACCES_);
  good(attach(id,ro+20,kShmRdonly|kShmRnd),ro);
  proc::cred().egid=123;
  assert(ctl(Stat).err==d::EACCES_ && attach(id,0,kShmRdonly).err==d::EACCES_);
  proc::cred().egid=20;
  proc::cred().euid=501;
  count(2);
  auto* a=reinterpret_cast<uint8_t*>(lo);
  auto* b=reinterpret_cast<uint8_t*>(ro);
  a[page]=9;
  assert(b[page]==9 && copy_local(b,a,1)<0 && vm::mach_protect(ro,page,false,3)==2);
  assert(detach(lo+page).err==d::EINVAL_);
  assert(before_fork(55));
  errno=EAGAIN;
  after_fork(55,-1);
  assert(errno==EAGAIN);
  count(2);
  assert(!info.dtime && info.lpid==50);
  auto start=[](int pid) {
    assert(before_fork(pid));
    const auto child=fork();
    assert(child>=0);
    after_fork(pid,child);
    if (!child) {
      shm::reset_after_fork();
      proc::pid=pid ? pid : 99;
    }
    return child;
  };
  auto reap=[](pid_t child) {
    int status;
    assert(child>0 && waitpid(child,&status,0)==child && !status);
  };
  for (int i=0;i<8;++i) {
    const auto child=start(101+i);
    if (!child) {
      count(4);
      assert(local_pid.load()==101+i && local_count==2);
      a[page]=10+i;
      assert(b[page]==10+i);
      if (i%3==0) {
        good(detach(lo));
        good(detach(ro));
        assert(!vm::sysv_change.load());
      } else if (i%3==1) {
        sysv_shm::exec();
        assert(!vm::sysv_change.load() && detach(lo).err==d::EINVAL_);
      } // Otherwise the parent performs abnormal exit cleanup.
      _exit(0);
    }
    reap(child);
    assert(b[page]==10+i);
    count(i%3==2 ? 4 : 2);
    release(101+i);
    count(2);
    assert(local_count==2 && vm::sysv_change.load());
  }
  const auto spawned=start(0);
  if (!spawned) {
    assert(!vm::sysv_change.load() && !local_count && detach(ro).err==d::EINVAL_);
    count(2);
    _exit(0);
  }
  reap(spawned);
  good(ctl(Remove));
  assert(access(hp,F_OK) && errno==ENOENT);
  assert(ctl(Stat).err==d::EINVAL_ && attach(id,0,0).err==d::EINVAL_);
  assert(get(41,page,0).err==d::ENOENT_);
  a[0]=95;
  assert(b[0]==95);
  const auto removed=start(110);
  if (!removed) {
    assert(lookup_slot(id)->info.nattch==4);
    a[0]=88;
    sysv_shm::exec();
    _exit(0);
  }
  reap(removed);
  assert(b[0]==88);
  good(detach(ro));
  assert(lookup_slot(id)->info.nattch==1);
  good(detach(lo));
  assert(!lookup_slot(id) && !vm::sysv_change.load() && !table->used && !local_count);
  auto replacement=get(41,page,kCreate|0600);
  assert(!replacement.err && (replacement.v0&65535)==unsigned(id&65535) && replacement.v0!=unsigned(id));
  assert(attach(id,0,0).err==d::EINVAL_);
  id=replacement.v0;
  good(attach(id,lo,0),lo);
  assert(!a[0]);
  uint64_t addr=lo;
  assert(!vm::map_anon(&addr,page,0,0x4000,3));
  a[0]=71;
  assert(detach(lo).err==d::EINVAL_ && a[0]==71 && !vm::sysv_change.load());
  vm::release(lo,page);
  count(0);
  good(attach(id,lo,0),lo);
  vm::release(lo,page);
  assert(detach(lo).err==d::EINVAL_ && !table->used && !vm::sysv_change.load());
  for (int k=0;k<kAttaches-1;++k) good(attach(id,lo+k*page,0),lo+k*page);
  assert(!before_fork(200) && errno==EAGAIN);
  count(kAttaches-1);
  good(attach(id,lo+(kAttaches-1)*page,0),lo+(kAttaches-1)*page);
  assert(attach(id,0,0).err==d::EMFILE_ && temporary_fd.load()==-1);
  count(kAttaches);
  vm::release(lo,page*kAttaches);
  count(0);
  assert(!vm::sysv_change.load() && !local_count && !table->used);
  proc::exiting=true;
  assert(get(0,page,0600).err==d::EINTR_ && attach(id,lo,0).err==d::EINTR_);
  assert(ctl(Remove).err==d::EINTR_);
  proc::exiting=false;
  good(ctl(Remove));
  int segments[kSegs];
  for (auto& seg:segments) {
    auto next=get(0,page,0600);
    assert(!next.err);
    seg=next.v0;
  }
  assert(get(0,page,0600).err==d::ENOSPC_);
  for (int seg:segments) good(control(seg,Remove,0));
  assert(!munmap(area,span));
  assert(!rmdir(path::shm_dir()) && !rmdir(tmp));
  puts("PASS SysV shared memory 262-265, 10 forks, 128 segments, 2048 attachments");
}
