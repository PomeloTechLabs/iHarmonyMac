// SPDX-License-Identifier: GPL-3.0-or-later
// Real guest copy routines, shared lock, memory and dirty control handlers.
// Use a smaller stand-in process table, a controlled entitlement and clock.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <sys/mman.h>
#include <sys/wait.h>
#include "guest_context.h"
#include "proc.h"
#include "vm.h"
#include "shm.h"
#include "host_memory.h"
#include "mac_memory_priority.h"

namespace idroid {
char g_exe_path[1024] = "/test";
namespace vm { uint64_t g_heap_start, g_heap_end; }
namespace trap {
const char* grant = nullptr;
bool entitlement(const char* path, const char* key, char* out, size_t size) {
  assert(!strcmp(path, "/test") && !strcmp(key, "com.apple.private.memorystatus"));
  if (!grant) return false;
  assert(size > strlen(grant));
  strcpy(out, grant);
  return true;
}
}
namespace proc {
namespace d = idroid::darwin;
constexpr int kMaxProcs = 5;
struct Proc {
  bool used, exited, sandboxed;
  int32_t pid, ppid, suspend_count;
  Cred cred;
  MemoryPriority memory;
  ServiceActivity activity;
};
struct Table {
  shm::Lock lock;
  Proc procs[kMaxProcs];
};
Table* g;
int current;
Proc& self() { return g->procs[current]; }
Cred& cred() { return self().cred; }
Proc* by_pid(int32_t pid) {
  for (auto& p : g->procs) if (p.used && p.pid == pid) return &p;
  return nullptr;
}
constexpr uint64_t sec = 1000000000;
uint64_t now = sec;
uint64_t service_clock_ns() { return now; }
#include "mac_memory_control.inc"
}
}

using namespace idroid;
using namespace idroid::proc;

static void spawn_policy() {
  MemoryPriority managed{};
  managed.manage(true, {}, now);
  assert(!managed.set({90,0,123}, true, {}, now));
  managed.spawn({0,0x8001,200}, {}, now);
  assert(managed.current() == 90 && managed.user_data == 123 && !managed.assigned);
  assert(!managed.set({0,0,456}, true, {}, now));
  managed.spawn({0,0x8021,200}, {}, now);
  assert(!managed.current() && managed.user_data == 456 && managed.relaunch == 2);
  MemoryPriority unassigned{};
  unassigned.transition({}, now);
  assert(unassigned.set({70,0,1}, true, {}, now) == darwin::EPERM_);
  unassigned.spawn({0,0x8001,200}, {}, now);
  assert(unassigned.current() == 200);
  uint8_t attr[128]{};
  uint32_t type = 0x0700;
  uint16_t flags = 0x8010;
  int32_t priority = 30;
  memcpy(attr + 36, &type, 4);
  memcpy(attr + 64, &flags, 2);
  memcpy(attr + 68, &priority, 4);
  for (size_t n = 0; n < 72; ++n) {
    const auto p = SpawnPriority::read(attr,n);
    assert(!p.flags && !p.priority && p.type == (n >= 40 ? type : 0));
  }
  MemoryPriority m{};
  auto policy = SpawnPriority::read(attr, 72);
  assert(policy.flags == flags && policy.priority == priority);
  assert(m.current() == 180 && m.permits_idle_trim(now));
  m.spawn(policy, {}, now);
  assert(m.current() == 150 && m.relaunch == 1 && !m.permits_idle_trim(now));
  m.spawn({0,0x8001,80}, {}, now);
  assert(m.current() == 150);
  m.spawn({0,0x8000,80}, {}, now);
  assert(m.current() == 80);
  for (int band : {-2, 0, 1, 20}) {
    m.spawn({0,0x8000,band}, {}, now);
    assert(m.current() == 30);
  }
  m.spawn({0,0x8000,-1}, {}, now);
  assert(m.current() == 180);
  ServiceActivity idle{};
  idle.flags = ServiceActivity::Track | ServiceActivity::IdleExit;
  m.transition(idle, now);
  assert(m.permits_idle_trim(now + 60*sec));
  for (auto relaunch : {0x20, 0x30}) {
    m.spawn({0,uint16_t(relaunch),0}, idle, now);
    assert(m.current() == 0 && !m.permits_idle_trim(now + 600*sec));
  }
}

int main() {
  spawn_policy();
  shm::init();
  g = shm::make<Table>();
  for (int i = 0; i < 4; ++i) {
    auto& p = g->procs[i];
    p.used = true;
    p.pid = i+1;
    p.ppid = i ? 1 : 0;
  }
  g->procs[3].exited = true;
  auto& child = g->procs[1];
  auto& m = child.memory;
  auto* mem = static_cast<uint8_t*>(mmap(reinterpret_cast<void*>(vm::kGuestLo), 8192,
      PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0));
  assert(vm::range_in_guest(uintptr_t(mem),8192) && !mprotect(mem+4096,4096,PROT_NONE));
  auto* prop = reinterpret_cast<PriorityProperties*>(mem);
  auto* limits = reinterpret_cast<MemoryLimits*>(mem+32);
  auto* group = reinterpret_cast<PriorityGroupEntry*>(mem+64);
  auto* out = reinterpret_cast<PriorityEntryV2*>(mem+512);
  auto control = [](int cmd, int pid = 2, unsigned flags = 0, void* data = nullptr, size_t n = 0) {
    return memory_priority(cmd, pid, flags, data, n);
  };
  auto set = [&](int band, unsigned flags = 0) {
    *prop = {band, 0, 1234};
    return control(2,2,flags,prop,sizeof *prop).err;
  };
  assert(!control(17).v0 && set(90,1) == d::EPERM_);
  assert(control(16,1,1).err == d::EPERM_ && control(16,4,1).err == d::ESRCH_);
  assert(control(16,0,1).err == d::EINVAL_);
  assert(!control(16,2,1).err && control(17).v0 == 1);
  assert(!dirty_control(2,1,ServiceActivity::Track|ServiceActivity::IdleExit).err);
  assert(!m.current() && m.idle_since == now);
  const auto first = now;
  now += 40*sec;
  assert(!dirty_control(2,1,ServiceActivity::Track|ServiceActivity::IdleExit|
                                ServiceActivity::Defer|ServiceActivity::Launch).err);
  assert(child.activity.idle_since == first && !child.activity.quiet(first+180*sec));
  assert(!dirty_control(2,4,ServiceActivity::Launch).err);
  assert(!child.activity.quiet(first+120*sec-1) && child.activity.quiet(first+120*sec));
  assert(!dirty_control(2,4,ServiceActivity::Defer).err);
  assert(!child.activity.quiet(first+60*sec-1) && child.activity.quiet(first+60*sec));
  assert(!child.activity.idle_after_work());
  // A parent's dirty mark blocks hints but stays out of DIRTY_GET.
  assert(!dirty_control(2,2,1).err && !child.activity.idle_since);
  assert(!child.activity.quiet(now+180*sec) && dirty_control(2,3,0).v0 == 3);
  assert(!dirty_control(2,2,0).err && child.activity.idle_since == now);
  assert(child.activity.quiet(now+60*sec) && !child.activity.idle_after_work());
  current = 1;
  assert(!dirty_control(2,2,1).err);
  current = 0;
  assert(!dirty_control(2,2,1).err && !dirty_control(2,2,0).err && !child.activity.idle_since);
  current = 1;
  assert(!dirty_control(2,2,0).err && child.activity.idle_since == now);
  current = 0;
  assert(!set(100,1) && m.assertion == 100 && !m.permits_idle_trim(200*sec));
  assert(!set(80) && m.base() == 80 && m.current() == 100);
  assert(set(90,2) == d::EINVAL_ && set(211) == d::EINVAL_ && set(-3) == d::EINVAL_);
  now += 100*sec;
  assert(!set(0,1) && !m.assertion && !m.current() && m.idle_since == now);
  assert(!m.permits_idle_trim(now+60*sec-1) && m.permits_idle_trim(now+60*sec));
  assert(!control(14).err && m.current() == 0);
  assert(!dirty_control(2,2,1).err && m.current() == 80);
  assert(!dirty_control(2,2,0).err && m.current() == 40);
  assert(!control(15).err && m.current() == 40);
  assert(!control(14,2,1).err && !control(15,2,1).err && !m.current());
  assert(!set(90,1) && !control(16,2,0).err && !m.assertion && !m.managed);

  // Guest identity and explicit entitlement gate cross-process calls.
  current = 2;
  cred().euid = 501;
  assert(control(16,2,1).err == d::EPERM_ && control(1,0).err == d::EPERM_);
  assert(!control(17,3).err && !control(35,3).err);
  trap::grant = "false";
  assert(control(16,2,1).err == d::EPERM_);
  trap::grant = "true";
  assert(!control(16,2,1).err && control(17).v0 == 1);
  current = 0;
  trap::grant = nullptr;
  assert(control(2,2,0,mem+4090,16).err == d::EFAULT_);
  assert(control(7,2,0,mem+4096,16).err == d::EFAULT_);
  assert(control(8,2,0,mem+4096,16).err == d::EFAULT_);
  assert(control(7,2,0,limits,15).err == d::EINVAL_);
  assert(!control(8,2,0,limits,16).err && limits->active == -1 && limits->inactive == -1);
  *limits = {352,1,120,0};
  assert(!control(7,2,0,limits,16).err);
  *limits = {};
  assert(!control(8,2,0,limits,16).err && limits->active == 352 && limits->active_attr == 1 &&
         limits->inactive == 120 && !limits->inactive_attr);

  auto batch = [&](size_t count) { return control(100,0,0x18,group,sizeof(*group)*count).err; };
  for (int i = 0; i < 5; ++i) {
    group[i].version = 1;
    group[i].pid = i+1;
    group[i].priority = 80+i;
    group[i].user_data = 4567+i;
  }
  group[4].priority = 211;
  assert(batch(5) == d::EINVAL_ && !m.current());
  group[4].priority = 0;
  group[0].version = 2;
  assert(batch(5) == d::EINVAL_ && !m.current());
  group[0].version = 1;
  assert(batch(0) == d::EINVAL_ && batch(1200) == d::EINVAL_);
  assert(control(100,0,8,mem+4096-56,112).err == d::EFAULT_ && !m.current());
  assert(!batch(5) && m.current() == 81 && g->procs[2].memory.current() == 82);
  assert(self().memory.current() == 180 && g->procs[3].memory.current() == 180);
  assert(control(1,0).v0 == 3*24 && control(35,0).v0 == 3*128);
  memset(out,0xa5,512);
  assert(control(1,0,0,out,50).v0 == 48 && mem[512+48] == 0xa5);
  assert(control(35,2,0,out,128).v0 == 128);
  assert(out->base.priority == 81 && out->base.user_data == 4568 && out->base.limit == 352);
  assert(out->base.state == 8 && !out->reserved[95]);
  assert(control(1,2,0,out,25).err == d::EINVAL_);
  assert(control(1,2,0,mem+4096,24).err == d::EFAULT_);
  assert(control(1,4,0,out,24).v0 == 24 && out->base.pid == 4);
  assert(control(1,5,0,out,24).err == d::ESRCH_);
  const pid_t worker = ::fork();
  assert(worker >= 0);
  if (!worker) {
    current = 1;
    assert(!dirty_control(2,2,1).err && !dirty_control(2,2,0).err);
    _exit(0);
  }
  int status;
  assert(waitpid(worker,&status,0) == worker && status == 0);
  assert(!m.current() && child.activity.idle_after_work() && child.activity.idle_since == now);
  assert(!munmap(mem,8192));
  puts("PASS spawn priority, claims, aging, limits, permissions, atomic groups, list revisions and fork");
}
