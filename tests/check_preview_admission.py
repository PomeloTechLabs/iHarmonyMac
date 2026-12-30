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
        "pageout": section(proc, "void pageout_idle_service(", "// Caller holds no IPC lock. Fetch the batch"),
        "limits": "\n".join(re.findall(
            r"^constexpr int k(?:MaxProcs|DesktopBudget|DesktopApps|DesktopWeb|DesktopServices|"
            r"DesktopContent|DesktopSupport|ExtraServices|ExtraWeb) = [^;]+;", proc, re.M)),
        "capacity": section(proc, "static bool service_capacity(", "// Use only the dedicated command positions"),
        "request": section(proc, "static bool service_request(", "// The address field"),
        "web_queue": section(proc, "  int32_t proxy{};\n  uint64_t queued{}, release_after{};",
                             "  // Only retain the original overlap request."),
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
        "watch_state": section(ipc, "  uint64_t report_at=0, reclaim_due=0;", "#endif"),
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
#include "mac_memory_priority.h"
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
namespace web_queue_test {
struct Guard {
  static constexpr auto second=pressure::SessionTrim::second;
  uint64_t admitted_at{},admitted_owner{};
  bool waiting(uint64_t,uint64_t) const {return false;}
  bool recovering(uint64_t,uint64_t,unsigned,unsigned,uint64_t) const {return false;}
  static bool local_overlap(unsigned,unsigned,unsigned,uint64_t) {return false;}
  static uint64_t page_watermark(unsigned) {return 3968ull<<10;}
  @web_queue@
};
void verify() {
  struct Proc {
    int pid{};
    bool used=true,exited=false,gui_client=false,content_worker=false;
    uint64_t coalition[2]{},content_owner{},content_birth{};
  } tasks[3]{};
  constexpr auto s=Guard::second;
  Usage::configure_for_ram(24449264);
  Usage usage{3103ull<<10,164,164,292ull<<10,4*s};
  tasks[0].gui_client=true;
  tasks[0].coalition[0]=71;
  tasks[1].content_worker=true;
  tasks[1].content_owner=71;
  tasks[1].content_birth=s;
  const auto after=pressure::SessionTrim::second_page_after(tasks,71,4*s,usage,640);
  assert(after==7*s);
  Guard guard{};
  guard.park(4*s,42,false,after);
  tasks[2]=tasks[1]; tasks[2].pid=42; tasks[2].content_birth=0;
  // Pro S navigation: another request 133 ms after parking the second
  // proxy. The existing pair timer alone does not detect this case.
  constexpr auto next=4*s+133000000;
  assert(!pressure::SessionTrim::second_page_after(tasks,71,next,usage,640));
  assert(guard.queued_pair_for(&tasks[2],71,next));
  assert(!guard.queued_pair_for(&tasks[2],72,next));
  assert(!guard.queued_pair_for(&tasks[1],71,next));
  assert(!guard.queued_pair_for<Proc>(nullptr,71,next));
  assert(!guard.queued_pair_for(&tasks[2],71,4*s-1));
  assert(!guard.queued_pair_for(&tasks[2],71,14*s));
  tasks[2].content_birth=next;
  assert(!guard.queued_pair_for(&tasks[2],71,next));
  tasks[2].content_birth=0;
  tasks[2].exited=true; assert(!guard.queued_pair_for(&tasks[2],71,next));
  tasks[2].exited=false;
  auto ready=[&](uint64_t now,unsigned measured=165,bool room=true) {
    return guard.can_release(tasks,now,71,165,measured,usage.kib,room);
  };
  assert(!ready(7*s-1) && ready(7*s) && !ready(14*s));
  assert(!ready(7*s,164) && !ready(7*s,165,false));
  tasks[1].exited=true; assert(ready(5*s));
  tasks[0].exited=true; assert(!ready(7*s));
  guard.forget_proxy(41); assert(guard.proxy==42);
  guard.forget_proxy(42); assert(!guard.proxy && !guard.release_after);
  assert(!guard.queued_pair_for(&tasks[2],71,next));
  guard.park(4*s,42,false);
  assert(!guard.queued_pair_for(&tasks[2],71,next));
}
}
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
using proc::ServiceActivity;
struct Proc {
  bool used=true,exited=false,task_gone=false,gui_client=false,content_worker=false;
  bool tty_inode=false,suspend_count=false,desktop_shell=false;
  int pid=13,ppid=1,host_pid=getpid(),task=7;
  uint64_t start_ticks=23;
  std::atomic<unsigned> execs{};
  ServiceActivity activity{};
  proc::MemoryPriority memory{};
  const char* path="/System/Library/CoreServices/iconservicesagent";
} task;
Proc& self() { return task; }
constexpr unsigned g_self=0;
struct Desktop {
  int lock{};
  struct { DesktopBudget::Key key; uint64_t stamp; task_memory::Sample memory; } report[1]{};
  std::atomic<uint64_t> action_ns{};
} desktop, *g=&desktop;
bool wake, replace, claim;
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
  if (claim) {
    task.memory.manage(true,task.activity,tick);
    assert(!task.memory.set({90,0,0},true,task.activity,tick));
  }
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
  ipc::q.client=ipc::q.unresolved=true;
  step();
  ipc::q.pending=true;step();ipc::q.pending=false;
  step();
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
  for (unsigned i=0;i<16;++i) step();
  replace=true;step();replace=false;
  assert(calls==1 && gate.resident==3);
  for (unsigned i=0;i<17;++i) step();
  assert(calls==2 && gate.attempts==2);
  // A priority assertion arriving during the unlocked queue inspection
  // must veto the final pageout submission. Restart aging on release.
  ++task.execs;
  for (unsigned i=0;i<16;++i) step();
  claim=true;step();claim=false;
  assert(task.memory.assertion==90 && calls==2 && gate.attempts==2);
  assert(!task.memory.set({0,0,0},true,task.activity,tick));
  for (unsigned i=0;i<15;++i) step();
  assert(calls==2);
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
  std::atomic<uint8_t> pte_pressure{0};
  std::atomic<uint32_t> pte_trim_gen{0};
  std::atomic<uint32_t> host_pressure{pressure::normal};
  std::atomic<uint64_t> volatile_advised{};
  std::atomic<unsigned> reclaim_errors{},reclaim_slots{};
  std::atomic<uint64_t> reclaim_bytes{},reclaim_unknown{},reclaim_resident{};
  std::atomic<unsigned> events{}, waiters{};
} t, *g=&t;
bool trimming_caches() { return g->trim_active.load(); }
namespace reclaim {
unsigned drains;
int result;
bool enabled=true;
bool adaptive() { return enabled; }
uint64_t image=1;
uint64_t generation() { return image; }
struct Batch { unsigned slots; uint64_t bytes,unmeasured,before,after; };
int drain(Batch& b,bool pressure_only,uint64_t expected) {
  assert(pressure_only && expected);
  if (expected!=generation()) return 0;
  ++drains;
  if (!result) b={3,65536,16384,32768,4096};
  return result;
}
}
struct Pending { bool latest(unsigned) const { return warned; } bool warned=false; } pending;
namespace inherited_text {
struct { std::atomic<uint64_t> deadline{}; void expire(uint64_t) {} } slot;
uint64_t now() { return tick; }
}
unsigned reports, polls, sleeps;
@watch_state@
uint64_t cpu_ns=1;
int read_cpu_clock(clockid_t id,timespec* ts) {
  assert(id==CLOCK_PROCESS_CPUTIME_ID);
  ts->tv_sec=cpu_ns/1000000000;
  ts->tv_nsec=cpu_ns%1000000000;
  return 0;
}
namespace loader {
uint32_t chunks, trims;
uint32_t lazy_mapped_chunks() { return chunks; }
uint32_t trim_idle_ptes() { ++trims; return chunks; }
}
namespace vm { unsigned purge_volatile() { return 1; } }
namespace proc {
int self_pid() { return caller.pid; }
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
#define clock_gettime read_cpu_clock
@watch@
#undef clock_gettime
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
  assert(reclaim_due==reclaim::generation() && !reclaim::drains);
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
  assert(!reclaim_due && !reclaim::drains);
  t.trim_active=true;
  tick+=period;
  step(true);
  assert(!reclaim::drains && reclaim_due==reclaim::generation());
  // An event won the idle check. Do not wait a whole reporting period
  // once the watcher is free, or submit more than once in that period.
  const auto deadline=report_at;
  ++tick;
  step(false);
  assert(!reclaim::drains && reclaim_due==reclaim::generation());
  t.events=0;
  ++tick;
  step(true);
  assert(reclaim::drains==1 && t.reclaim_bytes==65536 && t.reclaim_slots==3 &&
         t.reclaim_unknown==16384 && t.reclaim_resident==28672);
  ++tick;
  step(true);
  assert(!reclaim_due && reclaim::drains==1 && report_at==deadline &&
         reports==9 && polls==reports && !t.waiters);
  t.trim_active=false;
  t.host_pressure=pressure::warning;
  reclaim::result=14;
  tick=report_at;
  step(true);
  assert(reclaim::drains==2 && !t.reclaim_errors);
  t.host_pressure=pressure::critical;
  reclaim::result=2;
  tick+=period;
  step(true);
  assert(reclaim::drains==3 && t.reclaim_errors==1 && t.reclaim_slots==3);
  reclaim::enabled=false;
  tick+=period;
  step(true);
  assert(reclaim::drains==3);
  puts("PASS staggered pressure drain, event priority, lock contention and measured resident delta");
  reclaim::enabled=true;
  reclaim::result=0;
  // Several missed periods still buy only one drain at the first
  // natural idle point. The reporting and network clocks do not move.
  const auto start_reports=reports;
  for (unsigned i=0;i<4;++i) {
    tick=report_at;
    step(false);
    assert(reclaim_due==reclaim::generation() && reclaim::drains==3);
  }
  const auto next=report_at;
  ++tick;
  step(true);
  ++tick;
  step(true);
  assert(!reclaim_due && reclaim::drains==4 && reports==start_reports+4 &&
         polls==reports && report_at==next && !t.waiters);
  // Both a return to normal and a disconnected host channel invalidate
  // pending work. A warning alone cannot revive it before the next tick.
  for (uint32_t level : {uint32_t(pressure::normal),0u}) {
    tick=report_at;
    step(false);
    assert(reclaim_due==reclaim::generation());
    t.host_pressure=level;
    ++tick;
    step(true);
    assert(!reclaim_due && reclaim::drains==4);
    t.host_pressure=pressure::warning;
    ++tick;
    step(true);
    assert(!reclaim_due && reclaim::drains==4);
  }
  t.host_pressure=0;
  tick=report_at;
  step(true);
  assert(!reclaim_due && reclaim::drains==4);
  // A busy watcher can span exec. The old image's opportunity must
  // never be spent on the replacement's newly registered ring.
  t.host_pressure=pressure::normal;
  t.trim_active=true;
  tick=report_at;
  step(false);
  assert(reclaim_due==reclaim::generation());
  ++reclaim::image;
  ++tick;
  step(true);
  assert(!reclaim_due && reclaim::drains==4);
  tick=report_at;
  step(true);
  assert(!reclaim_due && reclaim::drains==5 && t.reclaim_slots==9 &&
         t.reclaim_errors==1 && polls==reports && !t.waiters);
  puts("PASS deferred pressure drain, one idle catch-up, host disconnect and exec isolation");
  t.trim_active=false;
  assert(!loader::trims);
  for (unsigned ram : {12u,24u}) {
    Usage::configure_for_ram(uint64_t(ram)<<20);
    const unsigned before=loader::trims;
    const unsigned minimum=ram==12 ? 4 : 6;
    const uint64_t cooldown=(ram==12 ? 15 : 25)*queue_test::second;
    auto sample=[&](uint64_t cpu_delta=0) {
      tick=report_at;
      cpu_ns+=cpu_delta;
      step(true,true,false);
    };
    loader::chunks=minimum;
    caller.pid=1;
    pte_trim_eligible=-1;
    pte_last_cpu_ns=pte_next_trim_ns=pte_quiet_ticks=0;
    sample();
    assert(!pte_trim_eligible && !pte_last_cpu_ns);
    caller.pid=77;
    pte_trim_eligible=-1;
    --loader::chunks;
    sample();
    assert(pte_trim_eligible==1 && !pte_last_cpu_ns);
    ++loader::chunks;
    sample();  // establish a process CPU baseline
    sample(15000000);
    assert(!pte_quiet_ticks && loader::trims==before);
    sample(14999999);
    if (ram==24) {
      assert(loader::trims==before && pte_quiet_ticks==1);
      sample();
    }
    assert(loader::trims==before+1 && pte_next_trim_ns==tick+cooldown);
    while (report_at<pte_next_trim_ns) sample();
    assert(loader::trims==before+1);
    ++t.events;
    sample();
    assert(loader::trims==before+1);  // an IPC wake takes priority
    t.events=0;
    sample();
    assert(loader::trims==before+2);
  }
  // Verify HKIP PageTables pressure escalation (levels 1 & 2):
  // shorter 1.5-2.0s poll period, launchd (pid 1) trimmed at level >= 1,
  // and core processes trimmed at level >= 2 with faster cooldown.
  Usage::configure_for_ram(12ull<<20);
  {
    const unsigned base_trims=loader::trims;
    t.pte_pressure=1;
    caller.pid=1;
    pte_trim_eligible=-1;
    pte_last_cpu_ns=pte_last_sample_ns=pte_next_trim_ns=pte_quiet_ticks=0;
    pte_trim_seen=0;
    pte_trim_init=false;
    loader::chunks=32;
    auto sample=[&](uint64_t cpu_delta=0) {
      tick=report_at;
      cpu_ns+=cpu_delta;
      step(true,true,false);
    };
    sample();  // baseline for pid 1 under pte_pressure=1
    assert(pte_trim_eligible==0 && pte_last_cpu_ns>0);
    assert(report_at-tick==1500000000ull+(getpid()%500)*1000000ull);
    sample(19000000);
    assert(loader::trims==base_trims+1 && pte_next_trim_ns==tick+12*queue_test::second);
    t.pte_pressure=2;
    caller.pid=77;
    pte_trim_eligible=1;
    pte_last_cpu_ns=pte_last_sample_ns=pte_next_trim_ns=pte_quiet_ticks=0;
    loader::chunks=4;
    sample();
    sample(35000000);  // under 40 ms urgent threshold
    assert(loader::trims==base_trims+2 && pte_next_trim_ns==tick+3500000000ull);
    // Verify broadcast urgent PTE trim fires immediately for idle processes
    tick=pte_next_trim_ns+300000000ull;
    t.pte_pressure=3;
    t.pte_trim_gen.fetch_add(1);
    step(true,true,false);
    assert(loader::trims==base_trims+3 && pte_next_trim_ns==tick+2*queue_test::second);
    t.pte_pressure=0;
  }
  Usage::reset_runtime_limits();
  puts("PASS idle PTE trim eligibility, CPU activity, IPC wake and 12/24 GiB cooldowns");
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
      assert(service_capacity("MemTotal: 16777216 kB\nMemFree: 1048576 kB\nMemAvailable: 4194304 kB\n",&grow,&spare) && grow && spare==640);
      assert(service_capacity("MemTotal: 16201264 kB\nMemFree: 489248 kB\nMemAvailable: 2336768 kB\n",&grow,&spare) && !grow && spare==245);
      assert(service_capacity("MemTotal: 16777216 kB\nMemAvailable: 1835008 kB\n",&grow,&spare) && !grow && !spare);
      assert(!service_capacity("MemTotal: 16777216 kB\nMemAvailable: 1835007 kB\n",&grow,&spare) && !spare);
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
  web_queue_test::verify();
  puts("First-run capacity, spawn and fork guards, idle paging, busy watcher, queued GUI and 64 overflow slots passed");
}
'''


if __name__ == "__main__":
    main()
