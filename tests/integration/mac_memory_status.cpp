// SPDX-License-Identifier: GPL-3.0-or-later
// Run the Darwin sysctl dispatcher against the same shared sample as the
// pressure worker. Unrelated guest services must not run in this fixture.
#include <cassert>
#include <sys/wait.h>
#include "guest_context.h"
#include "mac_qos.h"
#include "ipc.cpp"
#include "bsd_sysctl.cpp"
#include "route_iflist.cpp"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace idroid {
char g_exe_path[1024]{};
namespace vm { uint64_t g_heap_start{}, g_heap_end{}; }
namespace loader {
bool mac = true;
bool macos_profile() { return mac; }
}
namespace commpage { uint64_t frequency() { std::abort(); } }
namespace system_jobs { bool dns_active() { std::abort(); } }
namespace proc {
Cred& cred() { std::abort(); }
unsigned desktop_gui_pids(int32_t*, unsigned, int32_t) { std::abort(); }
trap::Sys kern_procargs2(int32_t, uint64_t, uint64_t) { std::abort(); }
trap::Sys kern_proc(unsigned, int, int, uint64_t, uint64_t) { std::abort(); }
}
namespace trap {
bool has_terminal() { std::abort(); }
size_t active_fsids(int32_t (*)[2], size_t) { std::abort(); }
Sys resolve4(const uint64_t*) { std::abort(); }
Sys resolve_desktop(const uint64_t*) { std::abort(); }
Sys net_publish_resolver(const uint64_t*) { std::abort(); }
}
}

// Replay iDroid's tests/host/bsdifmibtest.cpp through both real sysctl
// entry points. The interface list is the host's, including sparse indices.
static void interface_queries() {
  using namespace idroid;
  trap::Ctx ctx{};
  constexpr size_t extent=1<<20;
  auto* buf=static_cast<uint8_t*>(mmap(nullptr,extent,PROT_READ|PROT_WRITE,
                                       MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
  assert(buf!=MAP_FAILED && !mprotect(buf+extent-16384,16384,PROT_NONE));
  const auto base=uintptr_t(buf), bad=base+extent-16384;
  vm::g_heap_start=base;
  vm::g_heap_end=base+extent;
  auto* oid=reinterpret_cast<int*>(buf);
  auto& size=*reinterpret_cast<size_t*>(buf+64);
  auto* records=buf+4096;
  uint64_t a[]{base,5,base+128,base+64,0,0};
  auto call=[&] { return trap::sysctl(ctx,a).err; };
  auto word=[](const uint8_t* p) { uint32_t v; memcpy(&v,p,4); return v; };
  const int counter[]{4,18,0,1,1};
  memcpy(oid,counter,sizeof counter);
  size=1;
  assert(call()==darwin::ENOMEM_ && size==4);
  assert(!call());
  const auto highest=word(buf+128);
  assert(highest>=1);
  a[3]=0;
  assert(call()==darwin::EFAULT_);
  a[2]=0;
  assert(!call());
  a[3]=base+64;
  assert(!call() && size==4);
  char* key=reinterpret_cast<char*>(buf+256);
  strcpy(key,"net.link.generic.system.ifcount");
  uint64_t byname[]{uintptr_t(key),strlen(key),base+132,base+64,0,0};
  assert(!trap::sysctlbyname(ctx,byname).err && word(buf+132)==highest);
  oid[0]=0; oid[1]=3;
  uint64_t translate[]{base,2,base+320,base+64,uintptr_t(key),strlen(key)};
  size=sizeof counter;
  assert(!trap::sysctl(ctx,translate).err && size==sizeof counter &&
         !memcmp(buf+320,counter,sizeof counter));
  const int all[]{4,18,0,3,0,1};
  memcpy(oid,all,sizeof all);
  a[1]=6;
  assert(!call() && size && !(size%180) && size<extent/2);
  const size_t total=size;
  a[2]=uintptr_t(records);
  --size;
  assert(call()==darwin::ENOMEM_ && size==total);
  assert(!call() && size==total);
  bool loop=false;
  uint32_t last=0;
  oid[3]=2;
  a[2]=base+512;
  for (size_t i=0;i<total;i+=180) {
    auto* record=records+i;
    assert(memchr(record,0,16));
    const char* name=reinterpret_cast<const char*>(record);
    const bool local=!strcmp(name,"lo0");
    const unsigned index=if_nametoindex(local?"lo":name);
    assert(index && index<=highest);
    last=std::max(last,index);
    oid[4]=int(index);
    size=180;
    assert(!call() && size==180 && !memcmp(record,buf+512,180));
    if (local) {
      loop=true;
      assert((word(record+20)&8) && record[52]==24 && !record[55] && word(record+60)==16384);
    }
  }
  assert(loop && last==highest);
  oid[4]=0;
  assert(call()==darwin::ENOENT_);
  oid[4]=1;
  oid[5]=2;
  assert(call()==darwin::ENOENT_);
  oid[5]=1;
  a[4]=base;
  assert(call()==darwin::EPERM_);
  a[4]=0;
  a[2]=bad;
  assert(call()==darwin::EFAULT_);
  a[3]=bad;
  assert(call()==darwin::EFAULT_);
  a[0]=bad;
  assert(call()==darwin::EFAULT_);
  a[0]=base;
  a[2]=0;
  a[3]=base+64;
  oid[1]=17; oid[3]=0; oid[4]=3; oid[5]=0;
  size_t standard=0;
  for (bool extended:{false,true}) {
    oid[4]=extended ? 6 : 3;
    a[2]=0;
    assert(!call() && size>=112 && size<extent/2);
    a[2]=bad;
    assert(call()==darwin::EFAULT_);
    a[2]=uintptr_t(records);
    assert(!call());
    size_t links=0;
    const unsigned header=extended ? 160 : 112;
    for (size_t off=0;off<size;) {
      const auto* row=records+off;
      uint16_t len;
      memcpy(&len,row,2);
      assert(len>=20 && len<=size-off && row[2]==5);
      if (row[3]!=(extended ? 18 : 14)) assert(row[3]==12);
      else {
        assert(len>=header+8 && row[header+1]==18);
        const auto index=word(row+12)&65535;
        assert(index && index<=highest && (word(row+header+2)&65535)==index);
        const auto data=row+(extended ? 32 : 16);
        assert(data[0]==row[header+4] && data[3]==row[header+6]);
        if (index==1) assert(word(data+8)==16384);
        ++links;
      }
      off+=len;
    }
    assert(links==total/180);
    if (!extended) standard=size;
    else assert(size==standard+links*48);
  }
  vm::g_heap_start=vm::g_heap_end=0;
  assert(!munmap(buf,extent));
  puts("PASS Darwin IFMIB count, names, single and all 180-byte records, NET_RT_IFLIST and IFLIST2, short and faulting buffers");
}

// Same boot data through real sysctlbyname, numeric MIB, secondary
// synthetic MIB, the commpage table writer and the bsdthread control.
static void cpu_queries() {
  using namespace idroid;
  using namespace cpu_topo;
  const auto original=g_info;
  const bool ready=g_initialized;
  auto policy=[](const char* list,long max,long transient) {
    RawPolicy p{};
    parse_cpu_list(list,&p.mask,&p.count);
    p.cpuinfo_khz=max;
    p.scaling_khz=transient;
    return p;
  };
  RawPolicy raw[]{policy("0-3 4,5 5",1500,1400),policy("6-9",2200,1500),
                  policy("10 11 12 13",2900,1600),policy("19-22",100,0)};
  Policy candidates[4]{};
  assert(resolve_policy_freqs(14,raw,4,candidates,4)==3 && candidates[0].count==6);
  auto two=classify(14,candidates,3);
  assert(two.heterogeneous && two.e_cpus==6 && two.p_cpus==8);
  assert(!classify(14,candidates,2).heterogeneous); // partial data
  CPU_SET(4,&candidates[1].mask);
  assert(!classify(14,candidates,3).heterogeneous); // overlap
  raw[1].cpuinfo_khz=0;
  assert(resolve_policy_freqs(14,raw,4,candidates,4)==3);
  assert(candidates[0].max_khz==1400 && candidates[2].max_khz==1600);
  candidates[2].max_khz=1500;
  assert(!classify(14,candidates,3).heterogeneous);
  trap::Ctx ctx{};
  auto numeric=[&](int* oid,unsigned n,int expected) {
    int value=0;
    size_t bytes=sizeof value;
    const uint64_t args[]{uintptr_t(oid),n,uintptr_t(&value),uintptr_t(&bytes),0,0};
    assert(!trap::sysctl(ctx,args).err && bytes==4 && value==expected);
  };
  auto named=[&](const char* key,int expected) {
    int value=0;
    size_t bytes=sizeof value;
    const uint64_t args[]{uintptr_t(key),strlen(key),uintptr_t(&value),uintptr_t(&bytes),0,0};
    const auto err=trap::sysctlbyname(ctx,args).err;
    if (expected<0) { assert(err==darwin::ENOENT_); return -1; }
    assert(!err && bytes==4 && value==expected);
    int op[]{0,3},oid=-1;
    const uint64_t tr[]{uintptr_t(op),2,uintptr_t(&oid),uintptr_t(&bytes),uintptr_t(key),strlen(key)};
    assert(!trap::sysctl(ctx,tr).err && bytes==4);
    numeric(&oid,1,expected);
    return oid;
  };
  auto request=[](uint64_t qos,uint64_t flags) {
    const uint64_t args[]{0x800,qos,flags,0};
    auto result=mac_qos::control(nullptr,args,[](ThreadHost*,uint32_t){return false;});
    assert(!result.err);
    return result.v0;
  };
  g_initialized=true;
  g_info=two;
  const int low=named("hw.perflevel1.logicalcpu",6);
  int all[]{6,3};
  numeric(all,2,14);
  const int high=named("hw.perflevel0.physicalcpu",8);
  named("hw.nperflevels",2);
  named("hw.perflevel1.physicalcpu_max",6);
  assert(request(1,0)==6 && request(2,1)==6 && request(6,0)==14 && request(0,2)==8);
  uint8_t page[1024];
  memset(page,0x77,sizeof page);
  publish(g_info,page);
  for (int i=0;i<256;++i) assert(page[0x200+i]==(i>=6 && i<14));
  assert(page[0x2f]==2 && page[0x1ff]==0x77 && page[0x300]==0x77);
  loader::mac=false;
  named("hw.nperflevels",1);
  named("hw.perflevel1.logicalcpu",-1);
  assert(!trap::by_oid(&low,1));
  loader::mac=true;
  g_info=classify(14,nullptr,0);
  assert(!trap::by_oid(&low,1));
  named("hw.perflevel1.logicalcpu",-1);
  assert(named("hw.perflevel0.physicalcpu",14)==high);
  assert(request(2,1)==14 && request(0,2)==14);
  publish(g_info,page);
  assert(page[0x2f]==1);
  for (int i=0;i<256;++i) assert(!page[0x200+i]);
  g_initialized=ready;
  g_info=original;
  puts("PASS CPU topology, 14 cores, 2 levels, 1 level, OIDs, QoS and commpage");
}

int main() {
  cpu_queries();
  using namespace idroid;
  using namespace pressure;
  shm::init();
  ipc::g = shm::make<ipc::Ipc>();
  ipc::g_task = 0;
  auto& state = *ipc::g;
  state.host_pressure = normal;
  trap::Ctx ctx{};
  interface_queries();
  auto query = [&](const char* name, void* value, size_t& size, bool write = false) {
    uint64_t a[]{uintptr_t(name), strlen(name), uintptr_t(value), uintptr_t(&size),
                 write ? uintptr_t(value) : 0, write ? size : 0};
    return trap::sysctlbyname(ctx, a).err;
  };
  auto number = [&](const char* name) {
    int32_t value = -1;
    size_t len = sizeof value;
    assert(!query(name, &value, len) && len == sizeof value);
    return value;
  };
  auto publish = [&](unsigned available, bool trim = false) {
    state.guest_pressure = GuestPressure::encode({100, available}, trim,
                                                drag_meter::nanos(CLOCK_MONOTONIC));
  };
  auto check = [&](int available, int expected) {
    assert(number("kern.memorystatus_level") == available);
    assert(number("kern.memorystatus_vm_pressure_level") == expected);
    assert(number("vm.memory_pressure") == (expected != normal));
  };
  publish(25);
  check(25, normal);
  publish(24);
  check(24, warning);
  publish(12);
  check(12, warning);
  publish(11);
  check(11, critical);
  publish(0);
  check(0, critical);
  publish(60, true);
  check(20, warning);
  state.host_pressure = critical;
  check(11, critical);
  publish(4,true);
  check(4, critical);
  state.host_pressure = warning;
  publish(26);
  check(20, warning);
  state.host_pressure = normal;
  publish(60);
  state.tasks[0].local_pressure = warning;
  check(20, warning);
  ipc::g_task = 1;
  check(60, normal);
  ipc::g_task = 0;
  state.tasks[0].local_pressure = critical;
  check(11, critical);
  state.tasks[0].local_pressure = normal;
  check(60, normal);
  const pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    check(60, normal);
    publish(19);
    _exit(0);
  }
  int status = 0;
  assert(waitpid(child, &status, 0) == child && status == 0);
  check(19, warning);
  assert(!state.trim_active && !state.hold_until && !state.tight_until);

  // Same visible RAM and one RSS, regardless of swap and the large
  // virtual mappings that never became resident.
  using namespace host_memory_stats;
  constexpr uint64_t mib=1ull<<20;
  constexpr auto pro=desktop_capacity(23876*mib,true);
  static_assert(remaining_bytes(pro,512*mib)==1536*mib);
  static_assert(remaining_bytes(pro,512*mib,107*mib)==107*mib);
  static_assert(remaining_bytes(pro,512*mib,0)==0);
  static_assert(remaining_bytes(pro,2048*mib)==0 && remaining_bytes(pro,UINT64_MAX)==0);
  static_assert(remaining_bytes({},0)==0 && remaining_bytes({1024*mib,0},0)==1024*mib);
  static_assert(remaining_bytes({2048*mib,0},0)==1536*mib);
  static_assert(remaining_bytes({16ull<<30,0},mib)==8191*mib);
  task_memory::Sample task{1ull<<40,512*mib,768*mib,123*mib,389*mib,80*mib,mib};
  const uint64_t left=remaining_bytes(pro,task.rss);
  for (int flavor:{22,23}) for (unsigned cap=0;cap<=128;++cap) {
    constexpr int32_t sentinel=0x12345678;
    int32_t guard[130];
    for (auto& word:guard) word=sentinel;
    // Deliberately align to natural_t, not to uint64_t.
    auto* out=guard+1;
    auto get=[&](unsigned word) {
      uint64_t v;
      memcpy(&v,out+word,sizeof v);
      return v;
    };
    const auto n=task_memory::pack_local_vm(task,flavor,out,cap,vm::kGuestLo,vm::kGuestHi,left);
    unsigned expected=0;
    for (auto rev:{36u,38u,42u,84u,86u,87u,89u,93u}) if (cap>=rev) expected=rev;
    assert(n==expected && guard[0]==sentinel);
    for (unsigned i=n;i<129;++i) assert(out[i]==sentinel);
    if (n>=36) assert(get(0)==task.size && get(4)==task.rss && get(12)==task.anon);
    if (n>=38) assert(get(36)==204*mib);
    if (n>=42) assert(get(38)==vm::kGuestLo && get(40)==vm::kGuestHi);
    if (n>=84) for (unsigned i=42;i<84;++i) assert(!out[i]);
    if (n>=86) assert(get(84)==1536*mib);
    if (n>=87) for (unsigned i=86;i<n;++i) assert(!out[i]);
    if (cap>=38) assert(task_memory::pack(task,flavor,out,cap)==38);
  }
  publish(60);
  assert(ipc::memory_available_bytes(task.rss)==remaining_bytes(capacity(),task.rss));
  assert(ipc::self_memory_available_bytes()<=remaining_bytes(capacity(),0));
  assert(ipc::memory_available_bytes(UINT64_MAX)==0);
  assert(!state.trim_active && !state.hold_until && !state.tight_until);
  puts("PASS available bytes, local VM revisions 0-7, 258 guarded replies, remote isolation and unchanged admission");

  host_memory_stats::SwapUsage swap{};
  size_t size = 0;
  assert(!query("vm.swapusage", nullptr, size) && size == 32);
  --size;
  assert(query("vm.swapusage", &swap, size) == darwin::ENOMEM_);
  ++size;
  assert(!query("vm.swapusage", &swap, size));
  assert(swap.available + swap.used == swap.total && swap.page_size == 16384);
  assert(query("vm.swapusage", &swap, size, true) == darwin::EPERM_);
  int oid[] = {0, 4, 2, 5};
  char fmt[32]{};
  size = sizeof fmt;
  uint64_t a[]{uintptr_t(oid), 4, uintptr_t(fmt), uintptr_t(&size), 0, 0};
  assert(!trap::sysctl(ctx, a).err && !strcmp(fmt + 4, "S,xsw_usage"));
  size = sizeof swap;
  a[0] = uintptr_t(oid + 2);
  a[1] = 2;
  a[2] = uintptr_t(&swap);
  assert(!trap::sysctl(ctx, a).err && size == sizeof swap);
  loader::mac = false;
  assert(number("vm.memory_pressure") == 0 && number("kern.memorystatus_level") == 80);
  assert(trap::sysctl(ctx, a).err == darwin::ENOENT_);
  assert(query("vm.swapusage", &swap, size) == darwin::ENOENT_);
  puts("PASS Darwin pressure queries, host and task notices, shared sampling, swap ABI and profile isolation");
}
