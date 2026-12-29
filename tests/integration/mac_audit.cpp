// SPDX-License-Identifier: GPL-3.0-or-later
// Actual proc audit operations and OpenBSM stream against a small shared
// process table. Launch no host reader thread and store no event strings.
#include <cassert>
#include <cstdio>
#include <sys/mman.h>
#include <sys/wait.h>
#include "guest_context.h"
#include "mac_audit.h"
#include "audit_device.cpp"
#include "gen/trap_names.inc"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace idroid::vm { uint64_t g_heap_start,g_heap_end; }
namespace idroid::proc {
namespace d=darwin;
struct AuditSession { AuditInfo info; };
struct Proc {
  int32_t pid;
  bool exited,task_gone;
  Cred cred;
  std::atomic<uint32_t> execs;
  std::atomic<AuditSession*> audit;
};
struct Shared {
  shm::Lock lock,audit_lock;
  Proc procs[2];
  AuditSession sessions[2];
};
Shared* g;
Proc& self() { return g->procs[0]; }
Proc* by_pid(int32_t pid) {
  for (auto& p:g->procs) if (p.pid==pid) return &p;
  return nullptr;
}
Cred& cred() { return self().cred; }
#include "mac_audit_identity.inc"
}

int main() {
  using namespace idroid;
  namespace d=darwin;
  namespace a=mac_audit;
  static_assert(gen::B_getauid==353 && gen::B_setauid==354 && gen::B_audit==350 &&
                gen::B_record_system_event==552);
  shm::init();
  audit_device::init();
  proc::g=shm::make<proc::Shared>();
  auto& p=proc::self();
  p.pid=71;
  p.execs.store(42);
  auto& session=proc::g->sessions[0];
  session.info={UINT32_MAX,{0x12,0x34},16,16,{1,2,3,4},101,0x123456789abcdef0ULL};
  p.audit.store(&session);
  auto& second=proc::g->procs[1];
  second.pid=72;
  auto& different=proc::g->sessions[1];
  different.info=session.info;
  different.info.session=102;
  second.audit.store(&different);
  auto& reader=audit_device::table->readers[0];
  auto& foreign=audit_device::table->readers[1];
  reader.owner=foreign.owner=getpid();
  reader.session=101;
  foreign.session=102;
  auto* data=static_cast<char*>(mmap(nullptr,12288,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
  assert(data!=MAP_FAILED);
  const auto base=uintptr_t(data),bad=base+8192;
  vm::g_heap_start=base;
  vm::g_heap_end=base+12288;
  assert(!mprotect(data+8192,4096,PROT_NONE));
  auto& value=*reinterpret_cast<uint32_t*>(data);
  assert(!a::uid(base,false) && value==UINT32_MAX);
  assert(a::uid(1,false)==d::EFAULT_ && a::uid(bad,true)==d::EFAULT_);
  value=501;
  p.cred.euid=501;
  assert(a::uid(base,true)==d::EPERM_ && !reader.count);
  assert(a::audit(1)==d::EPERM_ && a::query(28,bad,56)==d::EPERM_);
  assert(a::query(37,base,4)==d::EPERM_);
  auto& masked=*reinterpret_cast<proc::AuditInfo*>(data+64);
  assert(!a::current(base+64,48));
  assert(masked.masks[0]==UINT32_MAX && masked.masks[1]==UINT32_MAX && masked.session==101);
  assert(session.info.masks[0]==0x12);
  p.cred.euid=0;
  assert(!a::audit(32767) && a::audit(32768)==d::EINVAL_);
  assert(!a::query(20,base,4) && value==2);
  assert(!a::query(37,base,8) && *reinterpret_cast<uint64_t*>(data)==2);
  assert(a::query(37,base,2)==d::EINVAL_ && a::query(37,bad,4)==d::EFAULT_);

  // Competing guest processes can set an unassigned UID once. The
  // update event is visible only to the joined session.
  pid_t kids[8];
  for (int i=0;i<8;++i) {
    kids[i]=fork();
    assert(kids[i]>=0);
    if (!kids[i]) {
      shm::reset_after_fork();
      value=501+i;
      const int rc=a::uid(base,true);
      _exit(rc==0 ? 0 : rc==d::EINVAL_ ? 1 : 2);
    }
  }
  unsigned wins=0;
  for (pid_t kid:kids) {
    int status;
    assert(waitpid(kid,&status,0)==kid && WIFEXITED(status) && WEXITSTATUS(status)<=1);
    wins+=!WEXITSTATUS(status);
  }
  assert(wins==1 && reader.count==1 && !foreign.count);
  assert(!a::uid(base,false) && value>=501 && value<=508);
  const uint32_t winner=value;
  assert(!a::uid(base,true) && reader.count==1);
  value=UINT32_MAX;
  assert(a::uid(base,true)==d::EINVAL_ && reader.count==1);
  assert(different.info.audit_uid==UINT32_MAX && session.info.audit_uid==winner);
  auto& record=reader.pending[0];
  assert(record.len>7 && (record.bytes[6]*256+record.bytes[7])==audit_device::Update);
  uint32_t token[8]{};
  assert(proc::task_audit_token(71,token) && token[0]==winner && token[1]==0 &&
         token[5]==71 && token[6]==101 && token[7]==43);
  auto& reply=*reinterpret_cast<a::Process*>(data+128);
  memset(data+128,0x55,64);
  reply.pid=71;
  assert(a::query(28,base+128,52)==d::EINVAL_);
  assert(!a::query(28,base+128,56));
  assert(reply.uid==winner && reply.pid==71 && !reply.pad && reply.flags==session.info.flags &&
         reply.masks[1]==0x34 && reply.address[3]==4 && reply.session==101 && data[184]==0x55);
  reply.pid=72;
  assert(!a::query(28,base+128,56) && reply.uid==UINT32_MAX && reply.session==102);
  second.task_gone=true;
  assert(a::query(28,base+128,56)==d::ESRCH_);
  second.task_gone=false;
  second.exited=true;
  assert(a::query(28,base+128,56)==d::ESRCH_);
  reply.pid=-1;
  assert(a::query(28,base+128,56)==d::EINVAL_);
  assert(a::query(28,bad,56)==d::EFAULT_);
  assert(!a::current(base+64,48) && !memcmp(&masked,&session.info,48));
  assert(!a::current(0,0) && a::current(bad,1)==d::EFAULT_);

  memset(data+4096,1,4096);
  data[8191]=0;
  assert(!a::system_event(bad-64,bad-96));
  assert(a::system_event(bad-65,bad-96)==d::ENAMETOOLONG_);
  assert(a::system_event(bad-64,bad-97)==d::ENAMETOOLONG_);
  assert(a::system_event(0,bad-1)==d::EFAULT_ && a::system_event(bad-1,1)==d::EFAULT_);
  assert(!a::system_event(bad-1,bad-1));
  data[8191]=1;
  assert(a::system_event(bad-1,bad-1)==d::EFAULT_);
  assert(!munmap(data,12288));
  puts("PASS Darwin audit UID, 8 forks, OpenBSM notification, token generation, masks, 56-byte process and bounded events");
}
