// SPDX-License-Identifier: GPL-3.0-or-later
#include <atomic>
#include <cassert>
#include <initializer_list>
#include "mac_task_memory.h"
#include "mac_host_memory.h"
#include "mac_pressure.h"
#include "mac_settings.h"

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
  static_assert(pressure::host_ram_tier(14*gib).floor_kib==1792*mib);
  static_assert(pressure::host_ram_tier(20*gib-1).floor_kib==1792*mib);
  static_assert(pressure::host_ram_tier(20*gib).floor_kib==3584*mib);
  static_assert(pressure::host_ram_tier(28*gib-1).floor_kib==3584*mib);
  static_assert(pressure::host_ram_tier(28*gib).floor_kib==4096*mib);
  static_assert(idroid::host_memory_stats::compact_16g_tier(14ull<<30));
  static_assert(idroid::host_memory_stats::compact_16g_tier(16201264ull<<10));
  static_assert(!idroid::host_memory_stats::compact_16g_tier(12ull<<30));
  static_assert(!idroid::host_memory_stats::compact_16g_tier(20ull<<30));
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

static void compact_window_pressure() {
  using namespace pressure;
  constexpr uint64_t mib=1024, gib=1024*mib, limit=3008*mib;
  static_assert(SessionTrim::window_limit(host_ram_tier(10*gib-1))==3776*mib);
  static_assert(SessionTrim::window_limit(host_ram_tier(10*gib))==limit);
  static_assert(SessionTrim::window_limit(host_ram_tier(14*gib-1))==limit);
  static_assert(SessionTrim::window_limit(host_ram_tier(14*gib))==3200*mib);
  static_assert(SessionTrim::window_limit(host_ram_tier(20*gib-1))==3200*mib);
  static_assert(SessionTrim::window_limit(host_ram_tier(24*gib))==3456*mib);
  static_assert(SessionTrim::window_limit(host_ram_tier(28*gib))==3776*mib);
  HostSample host{12*gib,4*gib,0,false};
  DesktopUsage::configure_for_ram(host.total);
  DesktopUsage u{limit+1,170,170,0,second};
  SessionTrim state{};
  auto poll=[&] {
    state.update(u,host,u.newest_ns);
    u.newest_ns+=second/2;
  };
  // The compact window limit is independent of the 5120 MiB launch
  // estimate. At 4 GiB available this footprint alone cannot start trim.
  assert(DesktopUsage::active_ceiling_kib()==5120*mib && u.fits_launch(640,320));
  poll(); poll();
  assert(!state.active && !state.tight_until);
  --host.available;
  u.kib=limit;
  poll(); poll();
  assert(!state.active && !SessionTrim::reserve_window(u,true));
  ++u.kib;
  state.update(u,host,u.newest_ns);
  state.update(u,host,u.newest_ns+1);
  assert(!state.active && !state.tight_until);
  u.newest_ns+=second/2;
  state.update(u,host,u.newest_ns);  // second fresh reading
  assert(state.active && state.held(state.tight_until,u.newest_ns) && !state.hold_until);
  assert(SessionTrim::reserve_window(u,true) && !SessionTrim::reserve_window(u,false));
  assert(!SessionTrim::queue_window(u,u.newest_ns,u.newest_ns,640));
  assert(SessionTrim::pool_candidate(u,u.newest_ns));
  // A reservation may briefly park a window, but only from the last
  // 192 MiB of measured headroom. It cannot qualify a pool on its own.
  u.kib=limit-192*mib;
  u.pending_kib=192*mib;
  assert(!SessionTrim::reserve_window(u,true));
  ++u.pending_kib;
  assert(SessionTrim::queue_window(u,u.newest_ns,u.newest_ns,640));
  assert(!SessionTrim::pool_candidate(u,u.newest_ns));
  --u.kib;
  ++u.pending_kib;
  assert(!SessionTrim::reserve_window(u,true));
  DesktopUsage::reset_runtime_limits();
}

static void pool_headroom() {
  using namespace pressure;
  struct Member {
    bool used=true, exited=false, gui_client=false, content_worker=false;
    bool task_gone=false;
    struct { uint32_t value{}; uint32_t load() const { return value; } } execs;
    uint64_t start_ticks=1;
    int pid=4, task=2, host_pid=200;
    uint64_t coalition[2]{}, content_owner=0, content_birth=0;
  } procs[4]{};
  procs[0].gui_client=true;
  procs[0].coalition[1]=91;
  for (int i : {1,2}) {
    procs[i].pid+=i;
    procs[i].host_pid+=i;
    procs[i].task+=i;
    procs[i].content_worker=true;
    procs[i].content_owner=91;
    procs[i].content_birth=(i+1)*second;
  }
  // Pro S R22, immediately before the second site. The guest sampler
  // measured all 183 tasks. No application name or URL enters the policy.
  constexpr uint64_t mib=1024, now=5*second;
  HostSample host{23876*mib,6098*mib,394*mib,true};
  DesktopUsage u{3513*mib,183,183,0,now};
  task_memory::ServiceBudget<4> ledger{};
  auto owner=[&](bool adaptive=true) {
    return pool_owner(procs,u.kib,u.measured,u.live,now,adaptive,
                      SessionTrim::pool_candidate(u,now),ledger);
  };
  // 16 GiB (SPN-W52 Fold) also uses early pool trimming at 3200 MiB, while
  // 28/32 GiB hosts keep the unreduced 3776 MiB window limit.
  for (auto ram : {28u,32u}) {
    DesktopUsage::configure_for_ram(uint64_t(ram)<<20);
    assert(!owner().pid);
  }
  DesktopUsage::configure_for_ram(16201264ull);
  assert(owner().early && owner().pid==4 && owner().pages==2);
  DesktopUsage::configure_for_ram(host.total);
  auto o=owner();
  assert(!owner(false).pid && o.early && o.pid==4 && o.pages==2);
  SessionTrim trim{};
  trim.update(u,host,now);
  assert(!trim.allow_pool(o,now));
  ++u.newest_ns;
  trim.update(u,host,now+1);
  assert(trim.allow_pool(o,now+1) && !trim.allow_pool(o,now+1+2*second));
  assert(!owner().pid);  // future
  u.newest_ns=now-2*second;
  assert(!owner().pid);
  u.newest_ns=now;
  --u.measured;
  assert(!owner().pid);
  for (int i : {0,1,2}) {
    auto& e=ledger.data[i];
    e.key=ledger.key(procs[i]);
    e.time=now;
    e.anon=1024;
    assert(bool(owner().pid)==(i==2));
  }
  for (auto missing : {1u,4u}) {
    // R74 cache trim logs. 3520/3543 MiB exclude all unseen tasks.
    const auto charged=(missing==1 ? 3520 : 3543)+20*missing;
    u={charged*mib,181,181+missing,0,now};
    const HostSample sample{23876*mib,(missing==1 ? 6445 : 6189)*mib,
                            (missing==1 ? 335 : 278)*mib,true};
    SessionTrim replay{};
    --u.newest_ns;
    replay.update(u,sample,now-1);
    ++u.newest_ns;
    replay.update(u,sample,now);
    assert(owner().early && owner().pages==2 && replay.allow_pool(owner(),now));
    assert(!owner(false).pid && !replay.allow_pool(owner(),now+2*second));
  }
  u={3600*mib,180,185,0,now};
  assert(!owner().pid);
  u={3476*mib-1,181,182,1024*mib,now};
  assert(!owner().pid);
  ++u.kib;
  assert(owner().early);
  ++procs[0].execs.value;
  assert(!owner().pid);
  --procs[0].execs.value;
  procs[1].task_gone=true;
  assert(!owner().pid);
  procs[1].task_gone=false;
  ledger.data[2].time=procs[2].content_birth-1;
  assert(!owner().pid);
  ledger.data[2].time=now+1;
  assert(!owner().pid);
  ledger.data[2].time=now;
  assert(!ledger.pool_member(2,procs[2],now+6*second,procs[2].content_birth));
  procs[3]=procs[0];
  procs[3].pid=8;
  assert(!owner().pid);
  procs[3]={};
  assert(owner().early);
  u={3513*mib,183,183,0,now};
  u.kib=3456*mib-1;
  u.pending_kib=256*mib;
  assert(!owner().pid);
  ++u.kib;
  assert(owner().early);
  procs[2].content_birth++;
  assert(!owner().pid);  // unsettled
  procs[2].content_birth--;
  procs[2].content_owner=77;
  assert(!owner().pid);
  procs[2].content_owner=91;
  procs[3]=procs[0];
  procs[3].pid=8;
  assert(!owner().pid);  // shared coalition
  procs[3].exited=true;
  assert(owner().early);
  u.kib=3800*mib;
  assert(owner().pid && !owner().early && SessionTrim{}.allow_pool(owner(),now));

  Policy p{};
  for (unsigned i=0;i<=Policy::grace;++i) {
    p.tick(183,u,true);
    assert(!p.take(0,44));
  }
  assert(!p.pool_warning(0,45,o) && p.pool_warning(0,44,o));
  for (unsigned i=1;i<=Policy::duration;++i) {
    p.tick(183,u,true);
    assert(p.take(0,44)==(i==Policy::duration ? normal : 0));
    assert(!p.pool_warning(0,44,o));
  }
  DesktopUsage::reset_runtime_limits();
}

static void guest_status() {
  using namespace pressure;
  using namespace host_memory_stats;
  constexpr auto word = GuestPressure::encode({23876,5853}, true, second);
  constexpr auto last = GuestPressure::decode(word, 3*second-1);
  static_assert(last.available == 24 && last.trim && last.level(normal) == warning);
  static_assert(last.reported(normal) == 20 && last.reported(critical) == 11);
  static_assert(GuestPressure{9,true}.reported(warning)==9);
  static_assert(GuestPressure{26,false}.reported(normal)==26);
  static_assert(GuestPressure::decode(word,3*second).reported(normal)==80);
  static_assert(GuestPressure::decode(word, 3*second).available == -1);
  static_assert(!GuestPressure::decode(word, 3*second).trim);
  static_assert(GuestPressure::decode(word, second-1000000).available == -1);
  static_assert(!GuestPressure::encode({0,0}, true, second));
  static_assert(!GuestPressure::encode({1,2}, true, second));
  static_assert(!GuestPressure::encode({1,1}, true, 0));
  static_assert(GuestPressure::decode(0, second).level(0) == normal);
  static_assert(GuestPressure::decode(0, second).level(critical) == critical);
  static_assert(GuestPressure{11,false}.level(warning) == critical);
  static_assert(GuestPressure{25,false}.level(critical) == critical);
  static_assert(GuestPressure::decode(GuestPressure::encode({UINT64_MAX,UINT64_MAX},
                false,second), second).available == 100);
  constexpr uint64_t gib = 1ull << 30;
  struct sysinfo si{};
  si.mem_unit = 4096;
  const auto ram = desktop_capacity(24*gib,true);
  SwapUsage swap;
  assert(swap_usage(si,ram,swap) && !swap.available && !swap.total && !swap.used);
  si.totalswap = 12*gib/4096;
  si.freeswap = 6*gib/4096;
  assert(swap_usage(si,ram,swap) && swap.total == 2*gib && swap.used == gib &&
         swap.available == gib && !swap.encrypted && swap.page_size == 16384);
  assert(swap_usage(si,{},swap) && swap.total == 12*gib && swap.available == 6*gib);
  si.freeswap = si.totalswap+1;
  assert(!swap_usage(si,ram,swap));
  si.totalswap = UINT64_MAX;
  assert(!swap_usage(si,ram,swap));
  si.mem_unit = 0;
  assert(!swap_usage(si,ram,swap));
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
static void idle_service_trim() {
  Policy hints{};
  hints.early=true;
  const auto sample=[&](bool quiet,bool trim=true) {
    hints.tick(179,{},trim);
    hints.take(0,42);
    uint8_t note=0;
    if (!hints.sample(0,42,14880,&note,quiet)) return false;
    assert(note==pressure::warning);
    return true;
  };
  for (unsigned i=0;i<Policy::settled;++i) assert(!sample(true));
  assert(!sample(true,false) && !sample(false));
  assert(!sample(true) && !sample(false));  // activity breaks the pair
  assert(!sample(true) && sample(true));
  for (unsigned i=0;i<2*Policy::cooldown;++i) assert(!sample(true));
}
static void idle_service_recheck() {
  constexpr unsigned n=170;
  struct Listener { bool used=true, memory_listener=true; int32_t pid; uint64_t identity; } tasks[n]{};
  pressure::DesktopPressure<n> hints{};
  hints.early=true;
  for (unsigned i=0;i<n;++i) {
    tasks[i].pid=int(i)+10;
    tasks[i].identity=i+1;
  }
  for (unsigned t=0;t<=Policy::settled;++t) {
    hints.tick(n,{},true);
    for (unsigned i=0;i<n;++i) assert(!hints.take(i,i+1));
  }
  // Eight reads per 500 ms poll. With 170 listeners a full turn takes
  // over ten seconds, longer than a brief pretrim episode on Pro S.
  Probe probes[8]{};
  unsigned cursor=0;
  auto batch=[&](unsigned first) {
    cursor=first;
    assert(hints.select_probes(tasks,n,cursor,probes)==8);
    for (unsigned i=0;i<8;++i) for (unsigned j=0;j<i;++j)
      assert(probes[i].slot!=probes[j].slot);
  };
  batch(0);
  hints.tick(n,{},true);
  for (unsigned i=0;i<8;++i) {
    auto p=probes[i];
    p.stamp=100*second;
    assert(hints.distinct(p) && !hints.sample(i,p.identity,14880,nullptr,true));
  }
  for (unsigned t=1;t<9;++t) {
    batch(cursor);
    assert(probes[0].slot==8*t);
    hints.tick(n,{},true);
  }
  const unsigned next=cursor;
  batch(next);
  assert(probes[0].slot==0 && probes[1].slot==next);
  auto before=hints;
  hints.trimming=false;
  batch(next);
  assert(probes[0].slot==next);
  hints=before;
  // New launches, large clients and follow-ups keep all four priority
  // positions when needed, even if the quiet candidate has a lower slot.
  hints.clients[151].first=hints.ticks-Policy::grace;
  hints.clients[152].previous=300*1024;
  hints.clients[153].sent=hints.ticks-Policy::duration+1;
  hints.clients[154].previous=320*1024;
  batch(next);
  assert(probes[0].slot==151 && probes[1].slot==152 && probes[2].slot==153 &&
         probes[3].slot==154 && probes[4].slot==next && cursor==next+4);
  hints=before;
  batch(0); // the favored slot also occurs in the normal cursor range
  assert(cursor==8);
  tasks[0].memory_listener=false;
  tasks[1].identity=900;
  batch(next);
  assert(probes[0].slot==2 && probes[1].slot==next);
  auto p=probes[0];
  p.anon=14880;
  p.stamp=100*second;
  hints.tick(n,{},true);
  assert(!hints.distinct(p));
  p.stamp+=4*second;
  auto busy=hints;
  assert(busy.distinct(p) && !busy.sample(2,3,p.anon,nullptr,false));
  uint8_t note=0;
  assert(hints.distinct(p) && hints.sample(2,3,p.anon,&note,true) && note==pressure::warning);
  batch(next);
  assert(probes[0].slot==next);
}
static void settings_discovery() {
  using namespace pressure;
  using namespace system_jobs;
  constexpr uint64_t mib=1024;
  DesktopUsage u{3606*mib,171,171,379*mib,second};
  assert(SessionTrim::pace_discovery(u,second,true));
  assert(!SessionTrim::pace_discovery(u,second,false));
  assert(!SessionTrim::pace_discovery(u,3*second,true));
  u.pending_kib=74*mib;
  assert(!SessionTrim::pace_discovery(u,second,true));
  ++u.pending_kib;
  assert(SessionTrim::pace_discovery(u,second,true));
  u.measured=150;
  assert(!SessionTrim::pace_discovery(u,second,true));
  DesktopUsage helpers{3072*mib,160,160,192*mib,second};
  assert(SessionTrim::pace_discovery(helpers,second,true));
  assert(!SessionTrim::pace_discovery(helpers,second,false));
  assert(!SessionTrim::pace_discovery(helpers,3*second,true));
  assert(!SessionTrim::reserve_window(helpers,true));
  helpers.measured=159;
  assert(!SessionTrim::pace_discovery(helpers,second,true));
  helpers.measured=160;
  ++helpers.live;  // unknown-task charge cannot cross the threshold
  assert(!SessionTrim::pace_discovery(helpers,second,true));
  --helpers.live;
  --helpers.pending_kib;
  assert(!SessionTrim::pace_discovery(helpers,second,true));
  u.measured=171;
  SettingsPanes catalog{};
  assert(catalog.add(R"(<plist version="1.0"><dict>
    <key>CFBundleIdentifier</key><string>com.apple.TestPane</string>
    <key>CFBundlePackageType</key><string>XPC!</string>
    <key>EXAppExtensionAttributes</key><dict>
      <key>EXExtensionPointIdentifier</key><string>com.apple.Settings.extension.ui</string>
      <key>SettingsExtensionAttributes</key><dict><key>providesAvailabilityCheck</key><true/></dict>
    </dict></dict></plist>)"));
  const char* label=catalog.find("com.apple.TestPane");
  assert(label && catalog.discovery[0]);
  struct Client : Process {
    struct { unsigned euid=501; } cred;
    uint64_t coalition[2]{42,51};
    const char* path="/System/Applications/System Settings.app/Contents/MacOS/System Settings";
  } tasks[2];
  tasks[0].gui_client=true;
  tasks[1].pid=12;
  tasks[1].execs=1;
  static_assert(account_job("com.apple.akd")==1 && account_job("com.apple.appleaccountd")==2);
  static_assert(account_job("com.apple.ak.auth.authKitUIMacService")==3);
  static_assert(account_job("com.apple.appleidsetupd")==4 && account_job("com.apple.cdpd")==5);
  static_assert(account_job("com.apple.amsaccountsd")==6 && account_job("com.apple.adid")==7);
  static_assert(account_job("com.apple.ctkd")==8 && account_job("com.apple.followupd")==9);
  static_assert(account_job("com.apple.biometrickitd")==10 && last_account_job==10);
  static_assert(!account_job("com.apple.biometrickitd.pearl"));
  static_assert(account_probe("com.apple.akd")==1 && account_probe("com.apple.biometrickitd")==10);
  static_assert(account_probe("com.apple.SetStoreUpdateService")==11);
  static_assert(account_probe("com.apple.CoreAuthentication.agent")==12);
  static_assert(account_probe("com.apple.CoreAuthentication.daemon")==13);
  static_assert(!account_probe("com.apple.CoreAuthentication.agent.libxpc"));
  static_assert(!account_probe("com.apple.SetStoreUpdateService.other") && !account_probe(""));
  static_assert(!account_job("com.apple.xpc.amsaccountsd") && !account_job("com.apple.adid.other"));
  static_assert(!account_job("com.apple.akd.helper") && !account_job("com.apple.accountsd"));
  assert(settings_front(&tasks[0],second,2*second));
  assert(!settings_front(&tasks[0],second,2*second+1));
  assert(!settings_front(&tasks[0],second+1,second));
  assert(!settings_front(&tasks[1],second,second));
  uint64_t ids[2]{42,51};
  assert(settings_owner(tasks,ids)==1 && !settings_owner(tasks,nullptr));
  assert(settings_group(tasks[0],tasks,ids));
  tasks[1].coalition[0]=ids[0]=66;
  assert(!settings_owner(tasks,ids));
  assert(!settings_group(tasks[0],tasks,ids));
  const auto eligible=[&](unsigned kind, unsigned available=224) {
    return account_room(kind,&tasks[0],tasks,[&](unsigned cost){return cost<=available;});
  };
  assert(!eligible(0) && !eligible(10) && eligible(1,96) && !eligible(1,95));
  assert(!eligible(6)); // general Settings window alone
  tasks[1].path=account_app.data();
  assert(settings_owner(tasks,ids)==2);
  for (unsigned i=0;i<std::size(probe_jobs);++i) {
    const auto n=account_probe(probe_jobs[i]);
    assert(n==last_account_job+i+1 && !eligible(n,640) && !account_job(probe_jobs[i]));
  }
  assert(settings_group(tasks[0],tasks,ids));
  for (unsigned kind=6;kind<=9;++kind) assert(eligible(kind) && !eligible(kind,223));
  assert(!eligible(account_job("com.apple.biometrickitd"),640)); // observe only, even with a live pane
  assert(!account_room(6,static_cast<const Client*>(nullptr),tasks,[](unsigned){return true;}));
  ++tasks[1].coalition[1];
  assert(!settings_owner(tasks,ids));
  assert(!eligible(6));
  --tasks[1].coalition[1];
  tasks[1].coalition[0]=2;
  assert(!eligible(7));
  tasks[1].coalition[0]=66;
  tasks[1].gui_client=true;
  assert(!eligible(8));
  tasks[1].gui_client=false;
  const auto start=tasks[1].start_ticks;
  tasks[1].start_ticks=0;
  assert(!eligible(9));
  tasks[1].start_ticks=start;
  ++ids[1];
  assert(!settings_group(tasks[0],tasks,ids));
  --ids[1];
  tasks[1].exited=true;
  assert(!settings_group(tasks[0],tasks,ids) && !eligible(6));
  tasks[1].exited=false;
  tasks[1].cred.euid=0;
  assert(!settings_owner(tasks,ids));
  assert(!settings_group(tasks[0],tasks,ids) && !eligible(7));
  tasks[1].cred.euid=501;
  struct Entry { int pid,slot; uint64_t time; };
  struct { Entry recent[1]; } demand{{{11,0,second}}};
  struct { Entry pane; int pane_owner; } clients{{12,1,second},11};
  SettingsDiscovery policy{};
  const auto defer=[&](bool reserve) {
    return policy.defer(catalog,label,tasks,demand,clients,11,second,u,reserve);
  };
  constexpr auto account="com.apple.systempreferences.AppleIDSettings";
  std::strcpy(catalog.labels[0].data(),account);
  assert(!defer(true) && !policy.delayed && !policy.requested[0]);
  std::strcat(catalog.labels[0].data(),".other");
  assert(defer(true)); // exact match only
  std::strcpy(catalog.labels[0].data(),"com.apple.TestPane");
  policy={};
  assert(defer(true) && !defer(true)); // never delay the same pane twice
  policy={};
  assert(!defer(false));
  policy={};
  clients.pane_owner=0;
  assert(!defer(true)); // no selected pane yet
  policy={};
  clients.pane_owner=11;
  catalog.discovery[0]=false;
  assert(!defer(true)); // normal pane
}
static void session_trim() {
  using namespace pressure;
  constexpr uint64_t mib=1024;
  const auto x90=HostSample::parse("MemTotal: 32679856 kB\nMemFree: 429156 kB\nMemAvailable: 12506112 kB\n");
  const auto pros=HostSample::parse("MemTotal: 24449264 kB\nMemFree: 475936 kB\nMemAvailable: 6159360 kB\n");
  const auto missing=HostSample::parse("MemTotal: 24449264 kB\nMemAvailable: 6159360 kB\n");
  assert(!missing.valid_free && pros.valid_free && x90.free==429156);
  DesktopUsage::configure_for_ram(x90.total);
  SessionTrim state{};
  DesktopUsage u{4838936,197,197,0,second};
  const auto poll=[&](HostSample host) {
    state.update(u,host,u.newest_ns);
    u.newest_ns+=second/2;
  };
  assert(!u.large(false) && !u.defer_window(true,640));
  poll(x90);
  state.update(u,x90,u.newest_ns-1); // sample from the future
  assert(!state.active);
  poll(x90);
  for (int i=0;i<5;++i) {
    auto cached=u;
    cached.newest_ns-=second/2;
    state.update(cached,x90,u.newest_ns);
    assert(!state.active);
  }
  poll(x90);
  assert(state.active && !state.hold_until && !u.defer_window(true,640));
  Policy local{};
  local.early=true;
  local.tick(197,u,state.active);
  assert(local.high && !local.large && !local.busy);
  assert(!local.take(0,33));
  for (unsigned i=0;i<20;++i) local.tick(197,u,state.active);
  assert(!local.sample(0,33,64*1024));
  local.tick(197,u,state.active);
  uint8_t note=0;
  assert(local.sample(0,33,64*1024,&note) && note==warning);
  local.host_event();
  assert(!local.trimming && !local.high && !local.take(0,33));
  for (int i=0;i<8;++i) poll(x90);
  assert(!state.hold_until); // flat, high working set
  u.kib+=128*mib;
  poll(x90);
  assert(state.held(state.hold_until,u.newest_ns));
  assert(!state.held(state.hold_until,u.newest_ns+2*second));
  u.kib=4000*mib;
  poll(x90);
  assert(!state.hold_until && state.active);
  u.kib=3900*mib;
  for (int i=0;i<3;++i) { poll(x90); assert(state.active); }
  poll(x90); assert(!state.active);
  DesktopUsage::configure_for_ram(pros.total);
  {
    constexpr uint64_t gib=1ull<<30;
    using namespace host_memory_stats;
    static_assert(desktop_capacity(10*gib-1,true).visible()==10*gib-1);
    static_assert(desktop_capacity(10*gib,true).visible()==3*gib);
    static_assert(desktop_capacity(12*gib,true).visible()==3*gib);
    static_assert(desktop_capacity(14*gib-1,true).visible()==3*gib);
    static_assert(desktop_capacity(14*gib,true).visible()==3*gib);
    static_assert(desktop_capacity(16*gib,true).visible()==3*gib);
    static_assert(desktop_capacity(20*gib-1,true).visible()==3*gib);
    static_assert(desktop_capacity(20*gib,true).visible()==4*gib);
    static_assert(desktop_capacity(24*gib,false).visible()==24*gib);
    static_assert(desktop_capacity(28*gib,true).visible()==28*gib);
    static_assert(desktop_capacity(0,true).visible()==0);
    static_assert(!long_cache_runs(0,false,false));
    static_assert(!long_cache_runs(10*gib-1,false,false));
    static_assert(long_cache_runs(12*gib,false,false));
    static_assert(long_cache_runs(20*gib,false,false));
    static_assert(long_cache_runs(28*gib-1,false,false));
    static_assert(!long_cache_runs(28*gib,false,false));
    static_assert(long_cache_runs(8*gib,true,false));
    static_assert(!long_cache_runs(24*gib,false,true));
    static_assert(long_cache_runs(24*gib,true,true));
    const auto ram=desktop_capacity(pros.total*1024,true);
    assert(ram.visible()==4*gib && ram.project(ram.physical)==ram.visible());
    const Counts c{120,240,600,60,180,360};
    const auto scaled=c.project(desktop_capacity(24*gib,true));
    assert(scaled.free==20 && scaled.active==40 && scaled.inactive==100 &&
           scaled.unevictable==10 && scaled.file==30 && scaled.anon==60);
    assert(pages(ram.visible())==262144 && DesktopUsage::active_ceiling_kib()==5120*mib);

    struct Client {
      bool used=true,exited=false,gui_client=false,content_worker=false;
      uint64_t content_owner{},content_birth{},coalition[2]{};
    } jobs[3];
    jobs[0].gui_client=true;
    jobs[0].coalition[1]=71;
    DesktopUsage burst{3103*mib,164,164,292*mib,4*second};
    auto after=[&](unsigned spare=640) {
      return SessionTrim::second_page_after(jobs,71,4*second,burst,spare);
    };
    assert(!after()); // first page, networking and GPU cannot delay it
    jobs[1].content_worker=true;
    jobs[1].content_birth=second;
    jobs[1].content_owner=72;
    assert(!after());
    jobs[1].content_owner=71;
    assert(after()==7*second && !after(483));
    jobs[0].exited=true; assert(!after()); jobs[0].exited=false;
    jobs[2]=jobs[0]; assert(!after());
    jobs[2]=jobs[1]; assert(!after());
    jobs[2].used=false;
    burst.newest_ns=second; assert(!after()); burst.newest_ns=4*second;
    --burst.measured; assert(!after()); ++burst.measured;
    burst.pending_kib=0; assert(!after()); burst.pending_kib=292*mib;
    DesktopUsage::configure_for_ram(x90.total); assert(!after());
    DesktopUsage::configure_for_ram(pros.total);
    burst.newest_ns=7*second;
    assert(!SessionTrim::second_page_after(jobs,71,7*second,burst,640));
  }
  state={};
  u={3702280,169,169,0,second};
  poll(missing); assert(!state.active);
  poll(missing); assert(state.active && state.tight_until); // valid available memory, independent of MemFree
  poll(pros); poll(pros); assert(state.active && !state.hold_until);
  state.update(u,pros,u.newest_ns+6*second);
  assert(!state.active && !state.hold_until);
  u={3072*mib,160,160,192*mib,second};
  poll(x90); poll(x90); assert(!state.active);
  poll(pros); assert(!state.active);
  poll(pros); assert(state.active && !state.hold_until && !state.tight_until);
  u.pending_kib=0;
  for (int i=0;i<4;++i) poll(pros);
  assert(!state.active);
  state={};
  // Small process sets and outstanding launch holds may request
  // reclaim, never reject an app based on reservations alone.
  u={3584*mib,5,5,192*mib,second};
  for (int i=0;i<10;++i) poll(x90);
  assert(state.active && !state.hold_until);
  u.measured=3; u.kib=7000*mib;
  poll(pros); assert(!state.active && !state.hold_until);
  u={4100*mib,4,5,0,second};
  poll(x90); poll(x90);
  assert(!state.active && u.measured_kib()==4080*mib);
  u={3456*mib,5,5,0,4*second};
  poll(x90); u.kib+=192*mib;
  poll(x90); poll(x90); assert(state.active && !state.hold_until);
  struct Page {
    bool used=true,exited=false,content_worker=false;
    uint64_t content_owner=71,content_birth=second;
  } pages[1];
  assert(!state.overlap(pages,71,second,u)); // GPU, network, other helpers
  pages[0].content_worker=true;
  assert(!state.overlap(pages,72,second,u));
  assert(!state.overlap(pages,71,second-1,u));
  assert(state.overlap(pages,71,second,u));
  assert(state.overlap(pages,71,4*second-1,u));
  assert(!state.overlap(pages,71,4*second,u));
  // A ten-second retry on Pro S overlapped a 4044 MiB desktop despite
  // 5945 MiB available system-wide. A fresh tight sample is mandatory.
  state={};
  u={4044*mib,183,183,102*mib,10*second};
  poll(pros);
  assert(!state.tight_until);
  poll(pros);
  assert(state.held(state.tight_until,11*second) && !state.hold_until);
  assert(!state.held(state.tight_until,13*second));
  assert(state.overlap(pages,71,11*second,u,true));
  assert(!state.overlap(pages,71,11*second,u,false));
  assert(!state.overlap(pages,72,11*second,u,true));
  assert(!state.overlap(pages,2,11*second,u,true));
  struct Focus { int front_pid=7; uint64_t front_since=second,front_seen=20*second,admitted_at{}; } focus;
  task_memory::ServiceBudget<2>::WebWorkers web{1,1,140*mib,140*mib,second,1};
  auto navigate=[&](uint64_t action=10*second,unsigned spare=640) {
    return state.navigation(focus,web,u,action,20*second,spare);
  };
  assert(!navigate()); // still reserved for an in-flight launch
  u.pending_kib=0;
  assert(navigate() && !navigate(7*second) && !navigate(21*second) && !navigate(10*second,319));
  focus.admitted_at=10*second;
  assert(!navigate());
  focus.admitted_at=0;
  web.oldest=9*second;
  assert(!navigate()); // original restore input
  web.oldest=second;
  ++web.live;
  assert(!navigate());
  --web.live;
  --u.measured;
  assert(!navigate());
  ++u.measured;
  focus.front_seen=18*second;
  assert(!navigate());
  focus.front_seen=20*second;
  u.kib=4096*mib+1;
  assert(!navigate());
  u.kib=3968*mib-1;
  assert(!state.overlap(pages,71,11*second,u,true));
  poll(pros);
  assert(state.tight_until);
  ++u.kib;
  poll(pros);
  assert(state.tight_until);
  poll(x90);
  assert(!state.tight_until);
  pages[0].exited=true;
  assert(!state.overlap(pages,71,2*second,u,true));
  // On Pro S, opening a fourth app after closing a browser exhausted
  // the group despite a flat 3931 MiB estimate and 6214 MiB available.
  u={3931*mib,181,181,0,20*second};
  poll(pros); poll(pros);
  assert(state.held(state.tight_until,u.newest_ns));
  assert(state.reserve_window(u,true) && !state.reserve_window(u,false));
  // Pro S: a burst of workers left a 604 MiB unspent reservation. Keep
  // just one waiting proxy and recheck both budgets on a newer poll.
  using Reserve=task_memory::LaunchReserve;
  Process jobs[2]{};
  const uint64_t since=30*second;
  DesktopUsage burst{3508636,169,169,618092,since};
  assert(state.queue_window(burst,since,since,640));
  assert(!state.queue_window(burst,since,since,319));
  assert(!state.queue_window(burst,since,since-second/2,640));
  assert(!Reserve::window_busy(jobs));
  jobs[0].launch_reserve=Reserve::queued_window(since);
  assert(Reserve::window_busy(jobs) && !jobs[0].launch_reserve.pending(since,0,0));
  jobs[0].exited=true;
  assert(!Reserve::window_busy(jobs));
  jobs[0].exited=false;
  auto now=since+second;
  const auto resume=[&] { return state.resume_window(burst,since,now,now,640,false); };
  burst.newest_ns=now;
  assert(!resume());
  ++burst.live;
  burst.pending_kib=0;
  assert(!resume());
  ++burst.measured;
  burst.kib+=20*mib;
  assert(resume());
  assert(!state.resume_window(burst,since,now,now,640,true));
  assert(!state.resume_window(burst,since,now,now,319,false));
  burst.newest_ns=since;
  assert(!resume());
  now=since+12*second;
  burst.newest_ns=now;
  assert(resume());
  for (auto value:{3488,3882,3931}) {
    auto high=burst;
    high.kib=value*mib;
    high.pending_kib=1024;
    assert(!state.queue_window(high,now,now,640));
    high.pending_kib=0;
    assert(!state.resume_window(high,since,now,now,640,false));
  }
  now=since+state.window_timeout;
  burst.newest_ns=now;
  assert(!resume());
  u.kib=3882*mib;
  assert(state.reserve_window(u,true));
  auto reclaimed=pros;
  reclaimed.free=900*mib;
  poll(reclaimed);
  assert(state.held(state.tight_until,u.newest_ns));
  reclaimed.available=8000*mib;
  poll(reclaimed);
  assert(!state.tight_until);
  state={};
  u={3508636,169,169,0,second}; // Pro S, four applications
  poll(pros); poll(pros);
  assert(!state.tight_until && !state.reserve_window(u,true));
  u.pending_kib=96*mib;
  poll(pros); poll(pros);
  assert(state.tight_until && state.queue_window(u,u.newest_ns,u.newest_ns,640));
  state={};
  u={3571872,171,171,0,second}; // five applications, below the former task threshold
  poll(pros); assert(!state.tight_until);
  poll(pros);
  assert(state.active && state.held(state.tight_until,u.newest_ns));
  assert(state.reserve_window(u,true) && !state.reserve_window(u,false));
  assert(!state.resume_window(u,second,u.newest_ns,u.newest_ns,640,false));
  u.pending_kib=1;
  assert(!state.queue_window(u,u.newest_ns,u.newest_ns,640));
  u.pending_kib=0;
  u.kib=3456*mib;
  assert(!state.reserve_window(u,true));
  ++u.kib;
  assert(state.reserve_window(u,true));
  --u.measured; // the 20 MiB placeholder alone must not trip the guard
  assert(!state.reserve_window(u,true));
  ++u.measured;
  u.kib=3264*mib-1;
  u.pending_kib=320*mib;
  assert(!state.reserve_window(u,true));
  ++u.kib;
  assert(state.reserve_window(u,true));
  u={3481*mib,174,174,0,second};
  assert(state.reserve_window(u,true));
  DesktopUsage::configure_for_ram(x90.total);
  assert(!state.reserve_window(u,true));
  const DesktopUsage original{3789788,170,170,618092,since};
  assert(state.queue_window(original,since,since,640));
  u.measured=u.live=173;
  u.kib=3776*mib;
  assert(!state.reserve_window(u,true));
  u.pending_kib=1;
  assert(state.reserve_window(u,true));
  u.kib=3583*mib;
  u.pending_kib=320*mib;
  assert(!state.reserve_window(u,true));
  u.kib=4100*mib;
  u.live=181; u.measured=140;
  assert(!state.reserve_window(u,true));
  DesktopUsage::reset_runtime_limits();
}
static void settings_expired_proxy() {
  using Ledger=task_memory::ServiceBudget<2>;
  Ledger ledger{};
  struct Client:Process {
    const char* path="/usr/libexec/xpcproxy";
    std::atomic<unsigned> proxy_step{4};
  } tasks[2];
  auto& proxy=tasks[1];
  proxy.pid=245;
  proxy.host_pid=24176;
  const auto now=second+Ledger::lifetime;
  ledger.data[0]={Ledger::key(tasks[0]),now,3328000,false};
  ledger.data[1]={Ledger::key(proxy),second,14968,false};
  auto u=ledger.total(tasks,now);
  const auto fits=[&](unsigned spare=640) {
    return system_jobs::settings_budget(tasks,ledger,u,now,spare,224);
  };
  assert(u.kib==3328000+Ledger::unknown && u.measured==1 && u.live==2);
  assert(fits(352) && !fits(351));
  u.pending_kib=1;
  assert(!fits(352));
  u.pending_kib=0;
  u.newest_ns=now-2*second;
  assert(!fits());
  u.newest_ns=now;
  ++proxy.start_ticks;
  assert(!fits());
  --proxy.start_ticks;
  proxy.execs=1;
  assert(!fits());
  proxy.execs=0;
  proxy.path="/usr/libexec/xpcproxy-other";
  assert(!fits());
  proxy.path="/usr/libexec/xpcproxy";
  proxy.proxy_step=3;
  assert(!fits());
  proxy.proxy_step=4;
  proxy.content_worker=true;
  assert(!fits());
  proxy.content_worker=false;
  proxy.gui_client=true;
  assert(!fits());
  proxy.gui_client=false;
  ledger.data[1].kib=(32ull<<10)+1;
  assert(!fits());
  --ledger.data[1].kib;
  assert(fits());
  u.gap=Ledger::Gap::empty;
  assert(!fits());
  u.gap=Ledger::Gap::expired;
  ++u.live;
  assert(!fits());
  ledger.data[1].time=now;
  u=ledger.total(tasks,now);
  assert(fits(224) && !fits(223));
}
static void pool_escalation() {
  using namespace pressure;
  Policy p{};
  p.early=true;
  const uint64_t id=77;
  for (unsigned t=0;t<Policy::grace+1;++t) {
    p.tick(175,{},true);
    assert(p.take(0,id)==0);
  }
  PoolOwner o{10,0,2,3500*1024,1000,1000,true};
  uint8_t note=0;
  // First pool warning is always warning.
  assert(p.pool_warning(0,id,o,&note) && note==warning);
  // Restore to normal after duration ticks.
  for (unsigned t=0;t<Policy::duration;++t) {
    p.tick(175,{},true);
    const uint8_t n=p.take(0,id);
    assert(n==(t==Policy::duration-1 ? normal : 0));
  }
  // A fresh 3rd settled page escalates once to critical.
  o.pages=3;
  o.settled_birth=o.newest_birth=2000;
  note=0;
  assert(p.pool_warning(0,id,o,&note) && note==critical);
  for (unsigned t=0;t<Policy::duration;++t) {
    p.tick(175,{},true);
    const uint8_t n=p.take(0,id);
    assert(n==(t==Policy::duration-1 ? normal : 0));
  }
  // A subsequent fresh page stays at warning (escalates at most once per episode).
  o.settled_birth=o.newest_birth=3000;
  note=0;
  assert(p.pool_warning(0,id,o,&note) && note==warning);
  for (unsigned t=0;t<Policy::duration;++t) {
    p.tick(175,{},true);
    (void)p.take(0,id);
  }
  // Returning to low occupancy clears the escalation latch.
  p.tick(150,{},false);
  assert(p.take(0,id)==0);
  p.tick(175,{},true);
  o.pages=2;
  o.settled_birth=o.newest_birth=4000;
  assert(p.pool_warning(0,id,o,&note) && note==warning);
}
static void pte_pressure_levels() {
  using namespace pressure;
  const char* sample_text =
      "MemTotal:       11880768 kB\n"
      "MemFree:          654321 kB\n"
      "MemAvailable:    4123456 kB\n"
      "Buffers:           12345 kB\n"
      "PageTables:       270000 kB\n";
  const HostSample s = HostSample::parse(sample_text);
  assert(s.total == 11880768 && s.available == 4123456 && s.valid_free && s.free == 654321);
  assert(s.valid_ptes && s.page_tables == 270000);
  // 11880768 * 27 / 1000 = 320780 KiB cap (~313 MiB).
  // 70% = 224546, 80% = 256624, 92% = 295118.
  assert(pte_pressure_level(0, 1000) == 0);
  assert(pte_pressure_level(s.total, 0) == 0);
  assert(pte_pressure_level(s.total, 224545) == 0);
  assert(pte_pressure_level(s.total, 224547) == 1);
  assert(pte_pressure_level(s.total, 256623) == 1);
  assert(pte_pressure_level(s.total, 256625) == 2);
  assert(pte_pressure_level(s.total, 295117) == 2);
  assert(pte_pressure_level(s.total, 295119) == 3);
  // MRO-W00 / GEM-W40 replay: 12 GB tablets with high pre-launch HarmonyOS
  // PageTables must never deadlock cold boot or low-live sessions, nor pace
  // forks before guest PTE growth reaches 64 MiB.
  constexpr uint64_t mro_total = 12124728;
  constexpr uint64_t mro_base = 260ull << 10;
  constexpr uint64_t mro_cur = 305ull << 10;  // >= 92% of 2.7% (~294 MiB), delta +45 MiB
  assert(pte_pressure_level(mro_total, mro_cur) == 3);
  assert(!pte_crowded_admission(mro_total, mro_cur, mro_base, 34, true));
  assert(!pte_crowded_admission(mro_total, mro_cur, mro_base, 50, false));
  assert(!pte_crowded_admission(mro_total, mro_cur, mro_base, 100, false));
  assert(!pte_fork_pace_needed(mro_total, mro_cur, mro_base));
  // GEM-W40 replay: 12 GB tablet with 65 processes at level 3 during/after boot.
  constexpr uint64_t gem_total = 12055324;
  constexpr uint64_t gem_base = 245ull << 10;
  constexpr uint64_t gem_cur = 300ull << 10;  // delta +55 MiB
  assert(pte_pressure_level(gem_total, gem_cur) == 3);
  assert(!pte_crowded_admission(gem_total, gem_cur, gem_base, 65, true));
  assert(!pte_crowded_admission(gem_total, gem_cur, gem_base, 65, false));
  assert(!pte_fork_pace_needed(gem_total, gem_cur, gem_base));
  // MatePad Mini replay: low baseline (175 MiB), desktop grows to 309 MiB (+134 MiB).
  // Never block during first_login or live < 96; engage once desktop is up.
  constexpr uint64_t mini_base = 179180;
  constexpr uint64_t mini_cur = 316416;
  assert(pte_pressure_level(s.total, mini_cur) == 3);
  assert(!pte_crowded_admission(s.total, mini_cur, mini_base, 93, true));
  assert(!pte_crowded_admission(s.total, mini_cur, mini_base, 95, false));
  assert(pte_crowded_admission(s.total, mini_cur, mini_base, 101, false));
  assert(pte_fork_pace_needed(s.total, mini_cur, mini_base));
  // Missing baseline fallback still avoids low-live deadlocks.
  assert(!pte_crowded_admission(s.total, mini_cur, 0, 96, false));
  assert(pte_crowded_admission(s.total, mini_cur, 0, 112, false));
  // Non-12 GB tiers (e.g. 16 GB Fold) never engage 12 GB pte_crowded.
  assert(!pte_crowded_admission(16201264, 420ull << 10, 200ull << 10, 120, false));
  // Host memory pressure recovery threshold matches each tier floor (fallback 1536 MiB).
  static_assert(host_pressure_recovery_kib(8ull << 20) == (1536ull << 10));
  static_assert(host_pressure_recovery_kib(12ull << 20) == (2048ull << 10));
  static_assert(host_pressure_recovery_kib(16201264) == (1792ull << 10));
  static_assert(host_pressure_recovery_kib(24ull << 20) == (3584ull << 10));
  static_assert(host_pressure_recovery_kib(32ull << 20) == (4096ull << 10));
  assert(!host_pressure_healthy({0, 0}));
  assert(!host_pressure_healthy({16201264, 16201265}));
  assert(!host_pressure_healthy({16201264, (1792ull << 10) - 1}));
  assert(host_pressure_healthy({16201264, 1792ull << 10}));
  assert(!host_pressure_healthy({12ull << 20, (2048ull << 10) - 1}));
  assert(host_pressure_healthy({12ull << 20, 2048ull << 10}));
}
int main() {
  tier_boundaries();
  compact_window_pressure();
  pool_headroom();
  pool_escalation();
  pte_pressure_levels();
  guest_status();
  settings_expired_proxy();
  idle_service_trim();
  idle_service_recheck();
  settings_discovery();
  session_trim();
  overflow_admission();
  parent_accounting();
  sibling_accounting();
  worker_growth();
  launch_guard();
  ledger();
  confirmations();
}
