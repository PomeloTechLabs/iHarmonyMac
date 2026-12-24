// SPDX-License-Identifier: GPL-3.0-or-later
#include <atomic>
#include <cassert>
#include <initializer_list>
#include "mac_task_memory.h"
#include "mac_pressure.h"

using namespace idroid;
using Policy=pressure::DesktopPressure<1>;
using Probe=pressure::ResidentProbe;
constexpr uint64_t second=1000000000ull;
struct Process {
  bool used=true, exited=false, task_gone=false;
  int32_t pid=11,host_pid=22,task=0;
  std::atomic<uint32_t> execs{0};
  uint64_t start_ticks=33;
  bool gui_client=false, content_worker=false;
  task_memory::LaunchReserve launch_reserve{};
  int32_t ppid=1;
  task_memory::ServiceBudget<2>::Parent cow_parent{};
  std::atomic<uint64_t> cow_text_kib{0};
};
static void tier_boundaries() {
  using Usage=pressure::DesktopUsage;
  constexpr uint64_t mib=1024, gib=1024*mib;
  static_assert(pressure::host_ram_tier(10*gib-1).floor_kib==0);
  static_assert(pressure::host_ram_tier(10*gib).floor_kib==2048*mib);
  static_assert(pressure::host_ram_tier(14*gib-1).floor_kib==2048*mib);
  static_assert(pressure::host_ram_tier(14*gib).floor_kib==2560*mib);
  static_assert(pressure::host_ram_tier(20*gib-1).floor_kib==2560*mib);
  static_assert(pressure::host_ram_tier(20*gib).floor_kib==3584*mib);
  static_assert(pressure::host_ram_tier(28*gib-1).floor_kib==3584*mib);
  static_assert(pressure::host_ram_tier(28*gib).floor_kib==4096*mib);
  for (uint64_t total:{8*gib,12*gib,16*gib,24*gib,28*gib-1,28*gib,32*gib,16*gib}) {
    Usage::configure_for_ram(total);
    const bool high=total>=28*gib;
    const unsigned extra=high ? 64 : 0;
    const auto ceiling=(high ? 8704 : 5120)*mib;
    assert(Usage::active_ceiling_kib()==ceiling && Usage::extra_slots()==extra);
    Usage u{ceiling-1024*mib,184+extra,184+extra};
    assert(u.large(false) && !u.crowded());
    --u.kib;
    assert(!u.large(false) && u.large(true));
    u.kib-=128*mib;
    assert(!u.large(true));
    u.kib=ceiling-256*mib;
    assert(u.crowded() && !u.defer_window(true,640));
    u.pending_kib=64*mib;
    assert(u.fits_launch(256,192) && !u.defer_window(true,640));
    ++u.pending_kib;
    assert(!u.fits_launch(640,192) && u.defer_window(true,640));
    assert(!u.defer_window(false,640));
    Policy policy{};
    policy.tick(189+extra); assert(!policy.busy);
    policy.tick(190+extra); assert(policy.busy);
    policy.tick(181+extra); assert(policy.busy);
    policy.tick(180+extra); assert(!policy.busy);
  }
  Usage::reset_runtime_limits();
}
static void overflow_admission() {
  using Usage=pressure::DesktopUsage;
  using Reserve=task_memory::LaunchReserve;
  constexpr uint64_t mib=1024;
  struct Slot { bool used{}; } slots[280]{};
  Usage::reset_runtime_limits();
  assert(!Usage::configure_first_sample(0) && Usage::sample_child(77,501));
  assert(!Usage::sample_child(1,501) && !Usage::sample_child(77,0));
  assert(Usage::configure_first_sample(16ull<<20));
  assert(!Usage::configure_first_sample(32ull<<20) && !Usage::sample_child(77,501));
  Usage u{4000*mib,214,214,0};
  auto take=[&](unsigned spare=640,uint64_t at=second,unsigned cost=320) {
    return u.overflow_slot(slots,214,second,at,spare,cost);
  };
  assert(take()<0);
  Usage::configure_for_ram(24ull<<20);
  assert(take()<0);
  Usage::configure_for_ram(32ull<<20);
  assert(Usage::sample_child(77,501) && !Usage::sample_child(1,501));
  const auto ceiling=Usage::active_ceiling_kib();
  // A caller at the host reserve floor has no surplus, even one KiB
  // below the guest ceiling. Do not ignore in-flight worker growth.
  u.kib=ceiling-1;
  u.pending_kib=320*mib;
  assert(take(0)<0 && take()<0);
  u.kib=ceiling-640*mib;
  assert(take()==214 && take(639)<0);
  ++u.kib; assert(take()<0); --u.kib;
  ++u.pending_kib; assert(take()<0); --u.pending_kib;
  --u.measured; assert(take()<0); ++u.measured;
  assert(take(640,second-1)<0 && take(640,second+500000000)<0);
  assert(take(640,second+499999999)==214 && take(640,second,0)<0);
  u.kib=4000*mib;
  u.pending_kib=0;
  assert(take(0)<0 && take(319)<0 && take(320)==214);
  for (int i=214;i<278;++i) {
    assert(take()==i);
    slots[i].used=true;
  }
  assert(take()<0 && !slots[213].used && !slots[278].used);
  const auto gui=Reserve::begin(second,true,false,false,false,true);
  const auto spawn=gui.overflow_worker(second,1,true,false,false);
  const auto fork=gui.overflow_worker(second,1,true,false,true);
  assert(spawn.mib==320 && !spawn.current(second,1));
  assert(fork.mib==320 && fork.current(second,1) && !fork.current(second,2));
  assert(fork.overflow_worker(second,1,false,false,true).mib==256);
  assert(Reserve{}.overflow_worker(second,2,false,false,true).mib==320);
  assert(Reserve{}.overflow_worker(second,2,false,true,false).mib==128);
  Usage::reset_runtime_limits();
}
static void parent_accounting() {
  task_memory::ServiceBudget<2> ledger{};
  Process procs[2];
  auto& parent=procs[0];
  auto& child=procs[1];
  ++child.pid;
  ++child.host_pid;
  child.ppid=parent.pid;
  child.cow_parent={ledger.key(parent),0};
  child.cow_text_kib=181204;
  task_memory::Sample sample{};
  sample.anon=sample.rss=200ull<<20;
  sample.swap=8ull<<20;
  sample.tables=4096;
  const auto full=sample.footprint()>>10;
  for (unsigned i=0;i<2;++i)
    assert(ledger.record(i,procs[i],ledger.key(procs[i]),second,sample));
  auto total=[&] { return ledger.total(procs,second); };
  assert(total().kib==2*full-181204);
  parent.task_gone=true;
  assert(total().kib==2*full);
  parent.task_gone=false;
  parent.exited=true;
  assert(total().kib==full);
  parent.exited=false;
  child.ppid=1;
  assert(total().kib==2*full);
  child.ppid=parent.pid;
  child.launch_reserve=task_memory::LaunchReserve::begin(second,false,false,false,true,true);
  const auto held=ledger.total(procs,second,&child);
  assert(held.departing_kib==full-181204 && held.kib+held.pending_kib==full+(320ull<<10));
  child.launch_reserve={};
  // Both missing and fresh replacement-parent samples must invalidate
  // the original sharing proof, even with the same guest PID.
  const auto original=ledger.data[0];
  ++parent.execs;
  assert(total().measured==1 && total().kib==full+ledger.unknown);
  assert(ledger.record(0,parent,ledger.key(parent),second,sample));
  assert(total().kib==2*full);
  --parent.execs;
  ++parent.start_ticks;
  assert(ledger.record(0,parent,ledger.key(parent),second,sample));
  assert(total().kib==2*full);
  --parent.start_ticks;
  ++parent.host_pid;
  assert(ledger.record(0,parent,ledger.key(parent),second,sample));
  assert(total().kib==2*full);
  --parent.host_pid;
  ledger.data[0]=original;
  child.cow_parent.slot=2;
  assert(total().kib==2*full);
  child.cow_parent.slot=0;
  auto smaller=sample;
  smaller.anon=smaller.rss=64ull<<20;
  assert(ledger.record(0,parent,ledger.key(parent),second+1,smaller));
  assert(ledger.total(procs,second+1).kib==full+8192+4);
  ledger.data[0]=original;
  child.cow_text_kib=UINT64_MAX;
  assert(total().kib==2*full-181204); // do not revise an older observation
  assert(ledger.record(1,child,ledger.key(child),second+1,sample));
  const auto capped=ledger.total(procs,second+1);
  assert(capped.kib==full+8192+4 && capped.swap_kib==16384);
  assert(ledger.total(procs,second+ledger.lifetime).kib==ledger.unknown+full);
  child.cow_text_kib=181204;
  for (unsigned i=0;i<2;++i)
    assert(ledger.record(i,procs[i],ledger.key(procs[i]),second+2,sample,false,0,true,181204));
  const auto shared=ledger.total(procs,second+2);
  assert(shared.kib==2*full-181204 && shared.shared_anon_kib==0);
  ++child.execs;
  const auto after=ledger.total(procs,second+3);
  assert(after.measured==1 && after.kib==full+ledger.unknown);
}
static void sibling_accounting() {
  using Ledger=task_memory::ServiceBudget<4>;
  struct Member : Process { Ledger::Parent cow_parent{}; } procs[4];
  Ledger ledger{};
  task_memory::Sample sample{};
  sample.anon=sample.rss=200ull<<20;
  sample.tables=4096;
  const auto full=sample.footprint()>>10;
  // Parent between two siblings in slot order, plus an unrelated GUI.
  for (unsigned i=0;i<4;++i) {
    procs[i].pid+=i;
    procs[i].host_pid+=i;
    procs[i].gui_client=true;
  }
  for (unsigned i : {0u,2u}) {
    procs[i].ppid=procs[1].pid;
    procs[i].cow_parent={ledger.key(procs[1]),1};
    procs[i].cow_text_kib=181204;
  }
  for (unsigned i=0;i<4;++i) {
    auto key=ledger.key(procs[i]);
    assert(ledger.record(i,procs[i],key,second,sample));
    assert(ledger.record(i,procs[i],key,second+1,sample,false,0,true,65536));
  }
  const auto shared=ledger.total(procs,second+1);
  assert(shared.kib==4*full-2*181204 && shared.gui_kib==shared.kib-65536);
  assert(shared.resident_checks==4 && shared.resident_sharing==1 && shared.shared_anon_kib==65536);
  ++procs[1].execs;
  const auto changed=ledger.total(procs,second+2);
  assert(changed.kib==3*full+ledger.unknown && changed.shared_anon_kib==3*65536);
  assert(changed.resident_sharing==3 && changed.gui_kib==3*(full-65536));
}
static void worker_growth() {
  using Reserve=task_memory::LaunchReserve;
  task_memory::ServiceBudget<2> budget{};
  Process p[2];
  p[1].pid++; p[1].host_pid++;
  const auto gui=Reserve::begin(second,true,false,false,false,true);
  // A direct posix_spawn and its own helper. The parent has already
  // entered its target image. No elastic capacity sample was requested.
  assert(!gui.worker(0,1,true,false,false).mib);
  const auto now=20*second;
  p[0].launch_reserve=gui.worker(now,1,true,false,false);
  p[1].launch_reserve=p[0].launch_reserve.worker(now+1,0,false,false,false);
  auto u=budget.total(p,now+2);
  assert(u.live==2 && !u.measured && u.kib==2*budget.unknown);
  assert(u.kib+u.pending_kib==(576ull<<10));
  task_memory::Sample sample{};
  sample.rss=sample.anon=250ull<<20;
  sample.tables=4096;
  assert(budget.record(1,p[1],budget.key(p[1]),now+3,sample));
  u=budget.total(p,now+3);
  assert(u.measured==1 && u.kib+u.pending_kib==(576ull<<10));
  ++p[1].execs;
  assert(budget.total(p,now+4).pending_kib==(300ull<<10));
  assert(!budget.total(p,now+Reserve::lifetime).pending_kib);
  p[0].exited=true;
  assert(!budget.total(p,now+5).pending_kib);
}
static void ledger() {
  task_memory::ServiceBudget<1> budget{};
  Process p;
  task_memory::Sample s{};
  s.rss=400ull<<20;
  s.anon=300ull<<20;
  s.tables=4096;
  s.swap=84ull<<20;
  constexpr uint64_t now=20*second;
  Probe probe{0,11,91};
  assert(!budget.resident_sample(0,p,now,probe));
  assert(budget.record(0,p,budget.key(p),now,s));
  assert(budget.resident_sample(0,p,now+6*second-1,probe));
  assert(probe.anon==300*1024 && probe.stamp==now && probe.exec==0);
  assert(!budget.resident_sample(0,p,now+6*second,probe));
  assert(!budget.resident_sample(0,p,now-1,probe));
  assert(!budget.resident_sample(1,p,now,probe));
  const auto reject=[&]() {
    Probe missing{0,11,91};
    assert(!budget.resident_sample(0,p,now,missing));
    assert(!missing.anon && !missing.stamp);
  };
  p.used=false; reject(); p.used=true;
  p.exited=true; reject(); p.exited=false;
  p.task_gone=true; reject(); p.task_gone=false;
  p.pid++; reject(); p.pid--;
  p.task++; reject(); p.task--;
  p.start_ticks++; reject(); p.start_ticks--;
  p.host_pid++; reject(); p.host_pid--;
  p.execs++; reject();
  s.anon=0;
  assert(budget.record(0,p,budget.key(p),now+1,s));
  assert(budget.resident_sample(0,p,now+1,probe));
  assert(probe.stamp==now+1 && !probe.anon && probe.exec==1);
  budget.data[0].anon=1ull<<42;
  reject();
  assert(!budget.resident_sample(0,p,now+1,probe));
}
static void tick(Policy& local) {
  local.tick(190,{4800ull*1024,190,190});
}
static Policy settled() {
  Policy policy{};
  for (unsigned i=0;i<=Policy::grace;++i) {
    tick(policy);
    assert(!policy.take(0,91));
  }
  assert(policy.eligible(0,91));
  return policy;
}
static void confirmations() {
  Policy local=settled();
  Probe p{0,11,91,300*1024,20*second,0};
  uint8_t note=0;
  const auto read=[&]() {
    tick(local);
    if (!local.distinct(p)) return false;
    assert(!local.take(0,91,p.anon));
    return local.sample(0,91,p.anon,&note);
  };
  assert(!read() && local.clients[0].previous);
  for (int i=0;i<7;++i) assert(!read() && !local.clients[0].sent);
  p.stamp=0;
  assert(!read() && !local.clients[0].previous);
  p.stamp=24*second;
  assert(!read() && local.clients[0].previous);
  p.stamp+=12*second;
  assert(!read() && local.clients[0].previous);
  p.stamp+=second; ++p.exec;
  assert(!read() && local.clients[0].previous);
  --p.stamp;
  assert(!local.distinct(p));
  p.stamp+=4*second;
  assert(read() && note==pressure::warning);
  assert(!local.eligible(0,91));
  for (unsigned i=1;i<Policy::duration;++i) {
    tick(local);
    assert(!local.take(0,91));
  }
  assert(local.follow_up(0,91));
  auto replaced=local;
  p.stamp+=10*second;
  tick(local);
  assert(local.distinct(p) && local.take(0,91,p.anon)==pressure::normal);
  assert(local.clients[0].ineffective);
  tick(replaced);
  ++p.exec;
  assert(replaced.distinct(p) && replaced.take(0,91,p.anon)==pressure::normal);
  assert(!replaced.clients[0].ineffective && !replaced.clients[0].watermark);
  --p.exec;
  for (unsigned i=Policy::duration;i<Policy::cooldown;++i) {
    assert(!local.eligible(0,91));
    tick(local);
    assert(!local.take(0,91));
  }
  assert(local.eligible(0,91));
  p.stamp+=50*second; p.anon=520*1024;
  assert(!read());
  p.stamp+=4*second;
  assert(read() && note==pressure::critical);
  assert(!local.take(0,92));
  assert(!local.distinct(p) && !local.clients[0].sent);
  p.identity=92;
  assert(local.distinct(p));
  local.host_event();
  assert(!local.distinct(p) && !local.clients[0].resident_stamp);
}
static void launch_guard() {
  pressure::DesktopUsage u{5801300,188,188,0}; // 20:16:38, before first WebContent
  assert(u.defer_window(false,433) && u.defer_window(true,433));
  u={5717484,191,191,0}; // 19:59:23, before guest SIGKILL
  assert(u.defer_window(true,640));
  u={5525964,182,182,0}; // 20:44, QR visible with four built-ins
  assert(u.defer_window(true,469) && !u.defer_window(false,469));
  u={4061764,180,180,0}; // Safari with two tabs on an idle desktop
  assert(!u.defer_window(true,640));
  u={4182700,184,184,646932}; // fourth-window headroom even with a helper burst
  assert(!u.defer_window(true,640));
  u={4608ull<<10,184,184,320ull<<10};
  assert(!u.defer_window(true,640));
  ++u.pending_kib;
  assert(u.defer_window(true,640) && !u.defer_window(false,640));
  u.pending_kib=576ull<<10;
  assert(u.defer_window(false,640));
  u.live=u.measured=183;
  assert(!u.defer_window(false,640) && u.defer_window(true,640));
  u.live=u.measured=175;
  assert(!u.defer_window(true,640));
  u={4116ull<<10,176,177,900ull<<10};
  assert(u.defer_window(true,640));
  --u.kib;
  assert(!u.defer_window(true,640)); // don't count the unknown charge as measured
  u={4608ull<<10,139,176,UINT64_MAX};
  assert(!u.defer_window(true,0));
  u={4872560,184,184,0};
  assert(!u.defer_window(false,0));
  u.kib=4864ull<<10;
  assert(!u.defer_window(false,128) && u.defer_window(true,128));
  u.pending_kib=64ull<<10;
  assert(!u.defer_window(false,640) && !u.defer_window(true,640));
  ++u.pending_kib;
  assert(!u.defer_window(false,640) && u.defer_window(true,640));
  u.pending_kib=UINT64_MAX;
  assert(u.defer_window(false,640));
  u.measured=0;
  assert(!u.defer_window(true,0));
  u={5801300,173,173,0};
  assert(!u.defer_window(false,0));
}
int main() {
  tier_boundaries();
  overflow_admission();
  parent_accounting();
  sibling_accounting();
  worker_growth();
  launch_guard();
  ledger();
  confirmations();
}
