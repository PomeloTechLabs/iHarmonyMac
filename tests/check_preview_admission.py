#!/usr/bin/env python3
"""Exercise the desktop spawn and fork branches in a Linux host build."""
from pathlib import Path
import re
import subprocess


def section(source, first, stop):
    if source.count(first) != 1:
        raise ValueError(f"expected one occurrence of {first!r}")
    start = source.index(first)
    return source[start:source.index(stop, start)]


def main():
    root = Path(__file__).resolve().parents[1]
    kernel = root / "kernel"
    build = root / "build/host-tests"
    build.mkdir(parents=True, exist_ok=True)
    proc = (kernel / "proc.cpp").read_text(encoding="utf-8")
    ipc = (kernel / "ipc.cpp").read_text(encoding="utf-8")
    entry = (root / "harmony/entry/src/main/cpp/ohos_entry.cpp").read_text(encoding="utf-8")
    parts = {
        "idle_flag": section(entry, "constexpr char kIdlePageoutFlag[]", "\n"),
        "idle_reset": section(entry, '  unsetenv("MINE_TEST_IDLE_PAGEOUT");', "\n"),
        "idle_policy": section(entry, "static void configure_idle_pageout(", "#endif"),
        "activity": section(proc, "struct ServiceActivity {", "  static bool system_helper("),
        "pageout": section(proc, "void pageout_idle_service(", "// Caller holds no IPC lock. Fetch the batch"),
        "limits": "\n".join(re.findall(
            r"^constexpr int k(?:MaxProcs|DesktopBudget|DesktopApps|DesktopWeb|DesktopServices|"
            r"DesktopContent|DesktopSupport|ExtraServices|ExtraWeb) = [^;]+;", proc, re.M)),
        "capacity": section(proc, "static bool service_capacity(", "// Use only the dedicated command positions"),
        "request": section(proc, "static bool service_request(", "// The address field"),
        "spawn_sample": section(proc, "    const bool user_child=pressure::DesktopUsage::sample_child("
                                      "self().pid,self().cred.euid);\n    const uint64_t capacity_time", "#endif"),
        "room": section(proc, "    const bool room = capacity && sample_time", "#endif"),
        "spawn": section(proc, "    if (pslot<0 && pressure::DesktopUsage::extra_slots() && room &&",
                         "    // A slot is only a scheduling decision."),
        "fork_sample": section(proc, "  const bool user_child=pressure::DesktopUsage::sample_child("
                                     "self().pid,self().cred.euid);\n  const auto capacity_time", "#endif"),
        "fork": section(proc, "    if (pslot<0 && pressure::DesktopUsage::extra_slots() && capacity &&", "#endif"),
        "window": section(proc, "  if (self().gui_client && self().launch_reserve.waiting_window() &&",
                          "#endif"),
        "watch": section(ipc, "    int64_t timeout=observe ? 5000000000LL : -1;",
                         "  }\n  return nullptr;"),
    }
    code = TEST
    for name, source in parts.items():
        code = code.replace(f"@{name}@", source)
    exe = build / "test_preview_admission"
    subprocess.run(["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", kernel,
                    "-x", "c++", "-", "-o", exe], input=code.encode(), check=True)
    subprocess.run([exe], check=True, timeout=10)


TEST = r'''
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include "mac_idle_pageout.h"
#include "mac_pane_dependency.h"
using namespace idroid;
using Usage=pressure::DesktopUsage;
using Reserve=task_memory::LaunchReserve;
@limits@
static_assert(kDesktopBudget+kExtraServices+kExtraWeb==214);
unsigned available=4194304;
// The real capacity parser and cache see a deterministic host, independent of WSL RAM.
#define open(...) 42
#define close(...) ((void)0)
#define read(fd,buf,n) snprintf(buf,n,"MemTotal: 33554432 kB\nMemFree: 100000 kB\nMemAvailable: %u kB\n",available)
#define ILOG(...) ((void)0)
@capacity@
@request@
#undef read
#undef close
#undef open
struct Caller {
  int pid=77;
  struct { unsigned euid=501; } cred;
  bool gui_client=false;
  std::atomic<unsigned> execs{};
  Reserve launch_reserve{};
} caller;
Caller& self() { return caller; }
struct Slot { bool used{}; };
Usage snapshot{4000ull<<10,214,214,0};
Usage usage_now() { return snapshot; }
struct Table {
  Slot procs[kMaxProcs];
  struct { Usage total(Slot*,uint64_t) { return snapshot; } } service_memory;
} table{}, *g=&table;
namespace ipc { bool normal=true; bool host_memory_normal() { return normal; } }
uint64_t tick=1ull<<30, delay=0;
uint64_t service_clock_ns() { return tick; }
int claim(bool forked,bool queue_proxy=false,bool socket_child=false) {
  const bool terminal=false;
  int pslot=-1;
  if (forked) {
    @fork_sample@
    assert(!room); // no terminal-specific reserve
    tick+=delay;
    @fork@
    if (pslot>=0) assert(overflow_hold.mib==320 && overflow_hold.max_exec==1);
  } else {
    const int limit=kDesktopApps, pane_owner=0;
    const char *pane=nullptr, *gpath="/Applications/Example.app/Contents/MacOS/Helper";
    const bool app_request=false, elastic_request=service_request(limit,self().pid,gpath);
    const auto pane_job=pane_dependency::Unknown;
    struct { int pid=0; } sender;
    Reserve overflow_hold{};
    @spawn_sample@
    tick+=delay;
    const auto sample_time=capacity_time ? service_clock_ns() : 0;
    @room@
    @spawn@
    if (pslot>=0) assert(overflow_hold.mib==320 && !overflow_hold.max_exec);
  }
  return pslot;
}
// Run the actual parked xpcproxy loop. There is no timer or parent /proc
// scanner publishing the child until it enters the guest.
namespace queue_test {
constexpr uint64_t second=1000000000ull, start=40*second, mib=1<<20;
struct Proc {
  bool used=true, exited=false, gui_client=true, content_worker=false;
  int pid=17, host_pid=23;
  uint64_t start_ticks=1;
  std::atomic<unsigned> execs{}, suspend_seq{};
  Reserve launch_reserve{};
};
struct Desktop {
  int lock{};
  Proc procs[2];
  task_memory::ServiceBudget<2> service_memory;
};
Desktop* g;
Proc& self() { return g->procs[1]; }
bool locked, report, refresh;
unsigned cost;
void sample(unsigned i,unsigned mb) {
  assert(!locked);
  auto& p=g->procs[i];
  auto& ledger=g->service_memory;
  task_memory::Sample s{0,mb*mib,0,(mb-1)*mib,0,0,mib};
  assert(ledger.record(i,p,ledger.key(p),tick,s));
}
void publish_service_memory() { if (report) sample(1,cost); }
namespace shm {
struct Hold {
  explicit Hold(int) { assert(!locked); locked=true; }
  ~Hold() { locked=false; }
};
void wait(std::atomic<unsigned>*,unsigned,uint64_t ns) {
  assert(ns && ns<=second/2 && !locked);
  tick+=ns;
  if (refresh) sample(0,3340);
}
}
namespace ipc {
bool host_memory_normal() { return true; }
bool pace_new_window(uint64_t) { return false; }
}
void on_exit(int status) { assert(!locked && status==(75<<8)); throw status; }
void run() {
  const char* path_buf="/usr/libexec/xpcproxy";
  @window@
}
void check(bool child,bool other,unsigned mb,bool succeeds) {
  Desktop desktop{};
  g=&desktop;
  tick=start;
  report=child; refresh=other; cost=mb;
  self().pid++; self().host_pid++;
  self().launch_reserve=Reserve::queued_window(start);
  // Slot 0 represents all existing jobs. Hold 128 MiB for 12 s in the
  // refresh cases. Without refresh, leave room from the start so the
  // proxy alone would incorrectly make a stale desktop look current.
  if (refresh) g->procs[0].launch_reserve=Reserve::agent(start,3340+128,false);
  sample(0,3340);
  try {
    run();
    assert(succeeds && tick==start+12*second);
    assert(!self().launch_reserve.waiting_window() && self().launch_reserve.mib==128);
  } catch (int) {
    assert(!succeeds && tick==start+14*second);
  }
}
void verify() {
  available=8500*1024;
  Usage::configure_for_ram(24ull<<20);
  check(true,true,16,true);
  check(false,true,16,false);
  check(true,false,16,false);
  check(true,true,117,false); // 3457 MiB with the waiting proxy
  Usage::reset_runtime_limits();
}
}
namespace setting_test {
@idle_flag@
bool selected;
int access(const char* path, int mode) {
  assert(!strcmp(path, "/preview/macos-idle-pageout") && mode==F_OK);
  return selected ? 0 : -1;
}
void printf(const char*, int requested, int active) {
  assert(requested==selected && active==int(getenv("MINE_TEST_IDLE_PAGEOUT")!=nullptr));
}
@idle_policy@
void check(bool imported, bool requested, bool active) {
  selected=requested;
  setenv("MINE_TEST_IDLE_PAGEOUT","1",1); // stale inherited value
@idle_reset@
  if (imported) configure_idle_pageout("/preview");
  const auto* flag=getenv("MINE_TEST_IDLE_PAGEOUT");
  assert(active ? flag && !strcmp(flag,"1") : !flag);
}
void verify() {
  const char* required[]={"MINE_TEST_LOCAL_SERVICES","MINE_TEST_SERVICE_MEMORY",
                          "MINE_TEST_TRACKED_REUSE","MINE_TEST_RESERVE_MEMORY"};
  for (auto key:required) setenv(key,"1",1);
  unsetenv("MINE_TEST_CACHE_PRETRIM");
  check(false,true,false);
  check(true,false,false);
  check(true,true,true);
  for (auto key:required) {
    unsetenv(key);
    check(true,true,false);
    setenv(key,"0",1);
    check(true,true,false);
    setenv(key,"1",1);
  }
  setenv("MINE_TEST_CACHE_PRETRIM","0",1);
  check(true,true,false);
  setenv("MINE_TEST_CACHE_PRETRIM","1",1);
  check(true,true,true);
  check(true,false,false);
}
}
// Replay the real process-side checks with a resident private mapping.
// Keep simulated time and IPC state independent of Linux swap policy.
namespace paging_test {
using DesktopBudget=task_memory::ServiceBudget<1>;
using idle_pageout::second;
using idle_pageout::chunk;
@activity@
};
struct Proc {
  bool used=true,exited=false,task_gone=false,gui_client=false,content_worker=false;
  bool tty_inode=false,suspend_count=false,desktop_shell=false;
  int pid=13,ppid=1,host_pid=getpid(),task=7;
  uint64_t start_ticks=23;
  std::atomic<unsigned> execs{};
  ServiceActivity activity{};
  const char* path="/System/Library/CoreServices/iconservicesagent";
} task;
Proc& self() { return task; }
constexpr unsigned g_self=0;
struct Desktop {
  int lock{};
  struct { DesktopBudget::Key key; uint64_t stamp; task_memory::Sample memory; } report[1]{};
  std::atomic<uint64_t> action_ns{};
} desktop, *g=&desktop;
bool wake, replace;
std::atomic<uint32_t> events{};
namespace shm { using queue_test::shm::Hold; }
namespace ipc {
bool normal=true;
struct Queue { bool valid=true,pending=false,client=false,unresolved=false; } q;
bool host_memory_normal() { return normal; }
Queue service_queues(int t,int pid,unsigned max_names) {
  assert(!queue_test::locked && t==7 && pid==13 && max_names==1024);
  if (wake) ++events;
  if (replace) ++task.execs;
  return q;
}
}
namespace vm {
uint64_t base;
bool try_pointer_heap(uint64_t& lo,uint64_t& end) {
  assert(!queue_test::locked);
  lo=base;end=base+4*chunk;
  return true;
}
}
int read_cpu_clock(clockid_t clock,timespec* ts) {
  assert(!queue_test::locked && clock==CLOCK_PROCESS_CPUTIME_ID);
  *ts={1,0};
  return 0;
}
unsigned calls;
int madvise(void* p,size_t n,int op) {
  assert(!queue_test::locked && op==MADV_PAGEOUT && n==chunk &&
         reinterpret_cast<uintptr_t>(p)>=vm::base && reinterpret_cast<uintptr_t>(p)+n<=vm::base+4*chunk);
  ++calls;
  return 0;
}
#define clock_gettime read_cpu_clock
@pageout@
#undef clock_gettime
void verify() {
  auto* raw=mmap(nullptr,4*chunk,PROT_NONE,MAP_ANONYMOUS|MAP_PRIVATE,-1,0);
  assert(raw!=MAP_FAILED);
  vm::base=reinterpret_cast<uintptr_t>(raw);
  reuse::enabled=true;
  assert(reuse::map(raw,4*chunk,PROT_READ|PROT_WRITE,MAP_ANONYMOUS|MAP_PRIVATE|MAP_FIXED,-1,0,true)==raw);
  memset(raw,19,4*chunk);
  idle_pageout::Gate gate;
  auto step=[&] {
    auto& r=g->report[0];
    r.key=DesktopBudget::key(task);
    r.stamp=tick;
    r.memory.anon=8ull<<20;
    gate.update({3072u<<10,170,170,0,tick},{24u<<20,6100u<<10,340u<<10,true},tick);
    pageout_idle_service(gate,events,events.load());
    tick+=4*second;
  };
  tick=100*second;
  task.gui_client=true;step();task.gui_client=false;
  assert(!gate.samples);
  auto& activity=task.activity;
  activity.flags=ServiceActivity::Track|ServiceActivity::IdleExit;
  activity.was_busy=true;
  activity.changed(tick);
  for (unsigned i=0;i<15;++i) step();
  assert(!calls && !gate.idle);
  ipc::normal=false;step();ipc::normal=true;
  assert(gate.idle==1 && !gate.allowed);
  g->action_ns=tick-second;step();
  ipc::q.pending=true;step();ipc::q.pending=false;
  ipc::q.client=true;step();ipc::q.client=false;
  ipc::q.unresolved=true;step();ipc::q.unresolved=false;
  assert(gate.allowed==3 && !gate.drained);
  wake=true;step();wake=false;
  assert(gate.resident==1 && !calls && !gate.attempts);
  step();
  assert(calls==1 && gate.accepted_kib==64);
  activity.busy=true;step();activity.busy=false;
  for (unsigned i=0;i<17;++i) step();
  assert(calls==1);
  ++task.execs;
  activity={};
  for (unsigned i=0;i<15;++i) step();
  replace=true;step();replace=false;
  assert(calls==1 && gate.resident==3);
  for (unsigned i=0;i<16;++i) step();
  assert(calls==2 && gate.attempts==2);
  assert(!reuse::unmap(raw,4*chunk));
  reuse::reset();
  reuse::enabled=false;
}
}
// Replay the tail of the real watcher with a continuously busy ring.
// The notification dispatch may never reach a blocking wait.
namespace watch_test {
struct State {
  unsigned idle_gate{};
  std::atomic<bool> trim_active{};
  std::atomic<uint64_t> volatile_advised{};
  std::atomic<unsigned> events{}, waiters{};
} t, *g=&t;
struct Pending { bool latest(unsigned) const { return warned; } bool warned=false; } pending;
namespace inherited_text {
struct { std::atomic<uint64_t> deadline{}; void expire(uint64_t) {} } slot;
uint64_t now() { return tick; }
}
unsigned reports, polls, sleeps;
uint64_t report_at;
namespace vm { unsigned purge_volatile() { return 1; } }
namespace proc {
void publish_service_memory() { ++reports; }
void pageout_idle_service(unsigned& gate,const std::atomic<uint32_t>& events,uint32_t seq) {
  assert(events.load()==seq);
  ++gate;
}
}
namespace trap { void net_poll_link() { ++polls; } }
namespace drag_meter { uint64_t nanos(int) { return tick; } }
namespace shm {
void wait(std::atomic<unsigned>*,unsigned,int64_t timeout) {
  assert(timeout>0 && uint64_t(timeout)==report_at-tick);
  ++sleeps;
}
}
void step(bool sleep_now,bool report=true,bool paging=true) {
  const bool observe=false;
  const unsigned seq=0;
  if (sleep_now) ++t.waiters;
#define __OHOS__ 1
#define MINE_TECH_PREVIEW 1
#define NDEBUG 1
@watch@
#undef NDEBUG
#undef MINE_TECH_PREVIEW
#undef __OHOS__
}
void verify() {
  tick=queue_test::start;
  step(false,false);
  assert(!reports && !polls);
  t.trim_active=true;
  const uint64_t period=3500000000ull+(getpid()%1000)*1000000ull;
  for (unsigned i=0;i<5;++i) {
    pending.warned=i==1;
    step(false);
    assert(reports==i+1 && polls==reports && report_at==tick+period);
    tick+=period-1;
    step(false);
    assert(reports==i+1 && !sleeps);
    ++tick;
  }
  assert(t.volatile_advised==4);
  t.trim_active=false;
  step(true);
  assert(reports==6 && polls==6 && sleeps==1 && !t.waiters && t.volatile_advised==4);
  assert(t.idle_gate==1);
  tick+=period;
  step(true,true,false);
  ++t.events;
  tick+=period;
  step(true);
  assert(t.idle_gate==1 && reports==8 && sleeps==3);
}
}
int main() {
      assert(service_capacity("MemTotal: 24449524 kB\nMemFree: 353752 kB\nMemAvailable: 8525824 kB\n"));
    {
      bool grow=true;
      assert(service_capacity("MemTotal: 24449524 kB\nMemFree: 353752 kB\nMemAvailable: 9525824 kB\n",&grow) && !grow);
      assert(service_capacity("MemTotal: 24449524 kB\nMemFree: 1310720 kB\nMemAvailable: 7340032 kB\n",&grow) && grow);
      assert(service_capacity("MemTotal: 24449524 kB\nMemFree: 1310720 kB\nMemAvailable: 7340031 kB\n",&grow) && !grow);
      assert(service_capacity("MemTotal: 24449524 kB\nMemAvailable: 7340032 kB\n",&grow) && !grow);
      assert(service_capacity("MemTotal: 24449524 kB\nMemFree: 7340033 kB\nMemAvailable: 7340032 kB\n",&grow) && !grow);
      grow=true;
      assert(!recent_capacity(0,&grow) && !grow);
      unsigned spare=1;
      assert(!recent_capacity(0,&grow,&spare) && !grow && !spare);
      assert(service_capacity("MemTotal: 24449524 kB\nMemAvailable: 4980736 kB\n",&grow,&spare));
      assert(!grow && spare==640);
      assert(service_capacity("MemTotal: 24449524 kB\nMemAvailable: 4980735 kB\n",&grow,&spare));
      assert(!grow && spare==639);
      assert(service_capacity("MemTotal: 24449524 kB\nMemAvailable: 4915200 kB\n",&grow,&spare));
      assert(spare==608);
      assert(service_capacity("MemTotal: 24449524 kB\nMemAvailable: 3670016 kB\n",&grow,&spare) && !grow && !spare);
      assert(!service_capacity("MemTotal: 24449524 kB\nMemAvailable: 3670015 kB\n",&grow,&spare) && !spare);
      spare=1;
      assert(!service_capacity("MemTotal: 8388608 kB\nMemAvailable: 5000000 kB\n",&grow,&spare) && !spare);
      assert(service_capacity("MemTotal: 12000000 kB\nMemFree: 1048576 kB\nMemAvailable: 4194304 kB\n",&grow,&spare) && grow && spare==640);
      assert(service_capacity("MemTotal: 12000000 kB\nMemAvailable: 2097152 kB\n",&grow,&spare) && !grow && !spare);
      assert(!service_capacity("MemTotal: 12000000 kB\nMemAvailable: 2097151 kB\n",&grow,&spare) && !spare);
      assert(service_capacity("MemTotal: 16777216 kB\nMemFree: 1048576 kB\nMemAvailable: 5242880 kB\n",&grow,&spare) && grow && spare==640);
      assert(service_capacity("MemTotal: 16777216 kB\nMemAvailable: 2621440 kB\n",&grow,&spare) && !grow && !spare);
      assert(!service_capacity("MemTotal: 16777216 kB\nMemAvailable: 2621439 kB\n",&grow,&spare) && !spare);
      assert(service_capacity("MemTotal: 33554432 kB\nMemFree: 1572864 kB\nMemAvailable: 7864320 kB\n",&grow,&spare) && grow && spare==640);
      assert(service_capacity("MemTotal: 33554432 kB\nMemAvailable: 4194304 kB\n",&grow,&spare) && !grow && !spare);
      assert(!service_capacity("MemTotal: 33554432 kB\nMemAvailable: 4194303 kB\n",&grow,&spare) && !spare);
      spare=1;
      assert(!service_capacity("MemTotal: 24449524 kB\n",&grow,&spare) && !spare);
    }
    assert(!service_capacity("MemTotal: 24449524 kB\n"));
    assert(!service_capacity("MemTotal: 24449524 kB\nMemAvailable: 3670015 kB\n"));
    assert(service_capacity("MemTotal: 16777216 kB\nMemAvailable: 7340032 kB\n"));
    assert(!service_capacity("MemTotal: 8388608 kB\nMemAvailable: 7340032 kB\n"));
    assert(!service_capacity("MemTotal: 24449524 kB\nMemAvailable: 24449525 kB\n"));
    assert(!service_capacity("MemTotal: -1 kB\nMemAvailable: 3670016 kB\n"));
    assert(!service_capacity("MemTotal: 24449524 kB\nMemAvailable: 3670016 bytes\n"));
    assert(!service_capacity("MemTotal: 24449524 kB\nMemAvailable: 3670016 kB"));
    assert(!service_capacity("MemTotal: 18446744073709551616 kB\nMemAvailable: 3670016 kB\n"));
    assert(service_capacity("MemTotal: 20971520 kB\nMemAvailable: 3670016 kB\n"));
  for (int i=0;i<214;++i) table.procs[i].used=true;
  assert(claim(false)<0 && claim(true)<0 && Usage::extra_slots()==64);
  available+=2*640*1024;
  tick+=1ull<<30;
  assert(claim(false)==214 && claim(true)==214);
  tick+=499999999;
  delay=1;
  assert(claim(false)<0); // cached sample expires while waiting for lock
  delay=0;
  tick=3ull<<30;
  assert(claim(true)==214);
  tick+=499999999;
  delay=1;
  assert(claim(true)<0);
  delay=0;
  caller.cred.euid=0;
  assert(claim(false)<0 && claim(true)<0);
  caller.cred.euid=501;
  caller.pid=1;
  assert(claim(false)<0 && claim(true)<0);
  caller.pid=77;
  assert(claim(false,true)<0 && claim(false,false,true)<0);
  ipc::normal=false;
  assert(claim(false)<0 && claim(true)<0);
  ipc::normal=true;
  --snapshot.measured;
  assert(claim(false)<0 && claim(true)<0);
  ++snapshot.measured;
  snapshot.pending_kib=320ull<<10;
  snapshot.kib=Usage::active_ceiling_kib()-(640ull<<10)+1;
  assert(claim(false)<0 && claim(true)<0);
  --snapshot.kib;
  for (int i=214;i<278;++i) {
    assert(claim(false)==i && claim(true)==i);
    table.procs[i].used=true;
  }
  assert(claim(false)<0 && claim(true)<0);
  queue_test::verify();
  watch_test::verify();
  setting_test::verify();
  paging_test::verify();
  puts("First-run capacity, spawn and fork guards, idle paging, busy watcher, queued GUI and 64 overflow slots passed");
}
'''


if __name__ == "__main__":
    main()
