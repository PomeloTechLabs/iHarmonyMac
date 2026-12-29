// SPDX-License-Identifier: GPL-3.0-or-later
#include <atomic>
#include <array>
#include <barrier>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <sys/wait.h>
#include "guest_context.h"
#ifndef MINE_ACCOUNT_WAITS
#define MINE_ACCOUNT_WAITS 1
#endif
#define MINE_DESKTOP_PROBE 1
#define MINE_MAC_FILEPORTS 1
#include "ipc.cpp"
#include "mac_route.h"
#include "mac_spawn_files.h"
#include "mac_spawn_session.h"
#include "mac_eventlink.h"
#include "kevent.cpp"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

// Exercise actual Mach IPC, arena, queue locks, kevent collection and copyout.
// Guest CPUs and device services aren't required. A host allocation stands
// in for the receiver's VM, including deterministic allocation failure.
namespace idroid {
char g_exe_path[1024]{};
std::array<uint64_t,1024> live_keys{};
uint32_t live_thread_keys(uint64_t* keys, uint32_t capacity) {
  uint32_t count = 0;
  for (auto key : live_keys) if (key && count < capacity) keys[count++] = key;
  return count;
}
int create_host_thread(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*) { std::abort(); }
namespace loader { bool macos_profile() { return true; } }
namespace commpage {
uint64_t g_timebase_numer = 125, g_timebase_denom = 3;
uint64_t absolute_time() { return 24000000; }
}
namespace proc {
int32_t self_pid() { return ipc::g->tasks[ipc::g_task].pid; }
uint32_t own_persona=1000;
uint32_t self_persona() { return own_persona; }
Cred& cred() { static Cred c{}; return c; }
AuditInfo audit_info() { return {}; }
uint32_t self_pidversion() { return 1; }
void sample_directory_service(int32_t) { std::abort(); }
}
namespace trap {
bool reserved_endpoint(int fd) { return fd==kLogFd || fd==912; }
Sys spawn_open(const char*,int,int,uint32_t,uint32_t) { std::abort(); }
int spawn_directory(int,char*) { std::abort(); }
int net_close_fd(int fd) {
  macpipe::forget(fd);
  mac_route::install(fd,0);
  return close(fd);
}
int net_duplicate_fd(int from,int to,int command,int flags) {
  if (command!=-1 || flags || reserved_endpoint(to)) std::abort();
  const auto route=mac_route::identity(from);
  const auto fd=dup2(from,to);
  if (fd>=0) { macpipe::forget(fd); mac_route::install(fd,route); }
  return fd;
}
bool net_monitor_fd(int) { std::abort(); }
bool entitlement(const char*, const char*, char*, size_t) { std::abort(); }
}
namespace threads {
unsigned loop_requests;
void workloop_request(uint64_t id, int32_t qos) {
  if (id != UINT64_MAX || qos != 4 || loop_requests) std::abort();
  ++loop_requests;
}
void kevent_request(bool) { std::abort(); }
}
namespace iosurface {
void port_gone(uint32_t) { std::abort(); }
void ClientExit::take(int, bool) {}
ClientExit::~ClientExit() = default;
}
namespace memobj {
void port_gone(uint64_t handle) { if (handle != 99) std::abort(); }
Ledger named_ledger(uint64_t handle) { if (handle != 99) std::abort(); return Ledger::Tagged; }
}
namespace gpu { void event_port_gone(uint64_t) { std::abort(); } }
namespace vm {
uint64_t g_heap_start{}, g_heap_end{};
int deallocate(uint64_t, uint64_t) { std::abort(); }
unsigned maps, fail_map;
std::barrier<>* mapping_pause;
int map_anon(uint64_t* addr, uint64_t size, uint64_t mask, uint32_t flags, int prot) {
  if (*addr || !size || mask || flags != 1 || prot != 3) std::abort();
  if (mapping_pause) {
    mapping_pause->arrive_and_wait();
    mapping_pause->arrive_and_wait();
  }
  if (++maps == fail_map) return 3;
  *addr = reinterpret_cast<uint64_t>(std::malloc(size));
  return *addr ? 0 : 3;
}
}
namespace mig {
bool parse(Request& q) {
  if (q.id != 5900 && q.id != 5901) std::abort();
  return q.id == 5900;
}
void (*during_rpc)() = nullptr;
uint32_t created = 0;
uint64_t serve(trap::Ctx&, Kobj, const Request& q, uint8_t* out, uint32_t, uint32_t* size,
               uint64_t&, ReadBuffer&) {
  if (during_rpc) during_rpc();
  const auto name = ipc::kobject_port(Kobj::kVoucher, 0);
  created = ipc::entry(name)->port;
  uint32_t wire[]{0x80000000,40,0,q.local,0,6000,1,name,0,17u<<16};
  memcpy(out,wire,sizeof wire);
  *size=sizeof wire;
  return 0;
}
}
}

namespace {
using namespace idroid;
#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "%s:%d: %s\n",__FILE__,__LINE__,#expr); std::abort(); } } while (false)
constexpr uint32_t kRecv = 2, kIdentity = 8, kTimeout = 0x100;
constexpr uint32_t kSize = 32, kCanary = 0x45a708c3;
using Buffer = std::array<uint32_t, 96>;
uint64_t address(Buffer& v) { return reinterpret_cast<uint64_t>(v.data()); }
uint32_t port(unsigned right = 1) {
  uint32_t p = ipc::port_allocate(right);
  CHECK(p != 0);
  return p;
}
void send_message(uint32_t p, uint32_t id) {
  const uint32_t msg[] = {0,kSize,0,0,0,id,id^kCanary,~id};
  CHECK(!ipc::kernel_send(p, 20 /* MAKE_SEND */, reinterpret_cast<const uint8_t*>(msg), sizeof msg));
}
void verify(const Buffer& buf, uint32_t member, uint32_t id, uint32_t trailer = 8) {
  CHECK(buf[1] == kSize && buf[3] == member && buf[5] == id);
  CHECK(buf[6] == (id ^ kCanary) && buf[7] == ~id);
  CHECK(buf[8] == 0 && buf[9] == trailer);
}
struct Read {
  ipc::PortEvent event{789,123,456,true};
  Buffer buf;
  uint64_t result;
  Read(uint32_t name, uint32_t cap = sizeof(Buffer), uint32_t options = kRecv) {
    buf.fill(kCanary);
    result = ipc::receive_into(name, options, cap ? address(buf) : 0, cap, event);
  }
  void empty() const {
    CHECK(result == ipc::MACH_RCV_TIMED_OUT);
    CHECK(!event.address && !event.size && !event.member && !event.more);
    for (auto n : buf) CHECK(n == kCanary);
  }
  void success(uint32_t member, uint32_t id, bool more, uint32_t trailer = 8) const {
    CHECK(!result && event.size == kSize && event.more == more);
    verify(buf,member,id,trailer);
    CHECK(buf[(kSize+trailer)/4] == kCanary);
  }
};
uint64_t ordinary(uint32_t name, uint32_t cap, uint32_t extra = 0) {
  trap::Ctx ctx{};
  Buffer buf{};
  ipc::MsgArgs a{};
  a.rcv_name = name;
  a.rcv_size = cap;
  a.buf = address(buf);
  a.options = kRecv | kTimeout | extra;
  return ipc::mach_msg(ctx,a);
}
void direct_and_invalid() {
  const auto p = port();
  Read(p).empty();
  for (auto n : {0u, UINT32_MAX, ipc::kTaskName, port(4), 0x7ffe03u}) {
    Read(n).empty();
    CHECK(ordinary(n,sizeof(Buffer)) == ipc::MACH_RCV_INVALID_NAME);
  }
  send_message(p,42);
  send_message(p,43);
  Read(p,kSize+8).success(p,42,true);
  Read(p).success(p,43,false);
  Read(p).empty();
  CHECK(ordinary(p,sizeof(Buffer)) == ipc::MACH_RCV_TIMED_OUT);
  send_message(p,44);
  CHECK(ordinary(p,16) == ipc::MACH_RCV_TOO_LARGE);
  Read(p).empty(); // Plain mach_msg without LARGE still consumes an oversize message.
  send_message(p,45);
  CHECK(ordinary(p,16,4) == ipc::MACH_RCV_TOO_LARGE);
  Read(p).success(p,45,false);
  send_message(p,46);
  CHECK(!ipc::port_destruct(p,0,0));
  Read(p).empty();
  CHECK(ordinary(p,sizeof(Buffer)) == ipc::MACH_RCV_INVALID_NAME);
}
void sizes_and_sets() {
  auto a=port(), b=port(), s=port(3), t=port(3);
  CHECK(!ipc::port_insert_member(a,s));
  CHECK(!ipc::port_insert_member(b,s));
  CHECK(!ipc::port_insert_member(b,t));
  Read(s).empty();
  send_message(b,50);
  for (uint32_t cap : {0u, 7u, 8u, 15u, 16u, 39u, 99u}) {
    Read r(s, cap, kRecv|kIdentity|(5u<<24));
    CHECK(r.result == ipc::MACH_RCV_TOO_LARGE);
    CHECK(r.event.member == b && r.event.size == kSize+68 && r.event.more);
    for (size_t i=0;i<r.buf.size();++i) {
      const auto expected = i==1 && cap>=8 ? kSize+68 : i==3 && cap>=16 ? b : kCanary;
      CHECK(r.buf[i] == expected);
    }
    uint32_t size=0, member=0;
    CHECK(ipc::peek(t,&size,&member) && member==b && size==kSize);
  }
  Read no_id(s,16);
  CHECK(no_id.result == ipc::MACH_RCV_TOO_LARGE && no_id.event.size == kSize+8);
  CHECK(no_id.event.member == b && no_id.event.more && no_id.buf[3]==kCanary);
  Read(b,kSize+68,kRecv|(5u<<24)).success(b,50,false,68);
  Read(t).empty();
  send_message(a,51);
  send_message(b,52);
  Read(s).success(a,51,true); // The other ready member keeps the set active.
  Read(t).success(b,52,false);
  Read(s).empty();
  send_message(a,53);
  CHECK(!ipc::port_move_member(a,t));
  Read(s).empty();
  Read(t).success(a,53,false);
  send_message(a,54);
  CHECK(!ipc::port_extract_member(a,t));
  Read(t).empty();
  Read(a).success(a,54,false);
}

// Two receivers race on exactly one message, in all combinations of direct
// and set reception. Keep both threads alive so this tests IPC contention,
// independently of thread-creation speed.
constexpr unsigned kRounds = 2000;
void competing_receivers() {
  const auto p=port(), s=port(3), t=port(3);
  CHECK(!ipc::port_insert_member(p,s));
  CHECK(!ipc::port_insert_member(p,t));
  std::barrier phase(2);
  bool taken=false;
  std::thread peer([&] {
    for (unsigned i=0;i<kRounds;++i) {
      phase.arrive_and_wait();
      Read r((i%3)==0 ? p : s);
      taken = !r.result;
      if (taken) r.success(p,i,false); else r.empty();
      phase.arrive_and_wait();
    }
  });
  for (unsigned i=0;i<kRounds;++i) {
    send_message(p,i);
    phase.arrive_and_wait();
    Read r((i%3)==2 ? t : p);
    phase.arrive_and_wait();
    CHECK(taken != !r.result);
    if (taken) r.empty(); else r.success(p,i,false);
    CHECK(!ipc::peek(p,nullptr));
  }
  peer.join();
}

// A process-local, non-workqueue knote; drive the same generation-checked
// callback used by the watcher. All production locks and collect/produce
// transitions remain in place. No detached daemon or guest thread is needed.
struct Registration {
  Buffer storage{};
  uint64_t cookie;
  explicit Registration(uint32_t p) {
    using namespace kevent;
    KevHold hold;
    g_kq_end = g_knote_end = 1;
    auto& q=g_kqs[0];
    q.used=true;
    q.fd=-1;
    q.knote_head=1;
    auto& k=g_knotes[0];
    k={};
    k.used=k.enabled=true;
    k.kev.ident=p;
    k.kev.filter=EVFILT_MACHPORT;
    k.kev.fflags=kRecv;
    k.kev.ext[0]=address(storage);
    k.kev.ext[1]=sizeof storage;
    cookie=arm_port(0);
  }
  void configure(uint32_t options, uint32_t cap) {
    kevent::KevHold hold;
    auto& k=kevent::g_knotes[0];
    k.kev.fflags=options;
    k.kev.ext[0]=cap ? address(storage) : 0;
    k.kev.ext[1]=cap;
  }
  void notify() const { kevent::port_ready(cookie); }
  bool active() const {
    kevent::KevHold hold;
    return kevent::g_knotes[0].active;
  }
  kevent::Kev collect(bool expected, uint64_t* top=nullptr, uint64_t bottom=0) {
    kevent::KevHold hold;
    kevent::Kev out{};
    const int n=kevent::collect(0,&out,1,top,bottom ? bottom : address(storage),top!=nullptr);
    CHECK(n==int(expected));
    return out;
  }
  void success(uint32_t p,uint32_t id) {
    auto e=collect(true);
    CHECK(!e.fflags && e.ext[0]==address(storage) && e.ext[1]==kSize && e.data==0);
    verify(storage,p,id);
  }
};
void dispatch() {
  auto p=port(), s=port(3);
  CHECK(!ipc::port_insert_member(p,s));
  Registration reg(s);
  reg.notify();
  reg.collect(false);
  CHECK(!reg.active());
  send_message(p,71);
  kevent::port_ready(reg.cookie + (1ull<<32)); // stale generation cannot arm a replacement.
  reg.collect(false);
  reg.notify();
  reg.configure(0,0);
  auto peeked=reg.collect(true);
  CHECK(peeked.data==p && peeked.fflags==0 && reg.active());
  reg.configure(kRecv,16);
  auto short_result=reg.collect(true);
  CHECK(short_result.fflags==ipc::MACH_RCV_TOO_LARGE);
  CHECK(short_result.data==p && !short_result.ext[0] && short_result.ext[1]==kSize+8);
  CHECK(reg.active());
  send_message(p,72);
  reg.configure(kRecv,sizeof(Buffer));
  reg.success(p,71);
  CHECK(reg.active());
  reg.success(p,72);
  CHECK(!reg.active());
  send_message(p,73);
  reg.notify();
  Read(p).success(p,73,false); // direct receiver won before the knote consumed.
  reg.collect(false);
  CHECK(!reg.active());
  reg.configure(kRecv|(5u<<24),0);
  send_message(p,74);
  reg.notify();
  uint64_t top=address(reg.storage)+sizeof(Buffer);
  const auto expected=(top-(kSize+68))&~7ull;
  auto placed=reg.collect(true,&top);
  CHECK(top==expected && placed.ext[0]==top && !placed.fflags && placed.ext[1]==kSize);
  Buffer copied{};
  std::memcpy(copied.data(),reinterpret_cast<const void*>(top),kSize+68);
  verify(copied,p,74,68);
  CHECK(!reg.active());
}
void racing_activation() {
  const auto p=port();
  Registration reg(p);
  std::barrier phase(2);
  std::thread sender([&] {
    for (unsigned i=0;i<kRounds;++i) {
      phase.arrive_and_wait();
      send_message(p,2*i+1);
      reg.notify();
      phase.arrive_and_wait();
    }
  });
  for (unsigned i=0;i<kRounds;++i) {
    send_message(p,2*i);
    reg.notify();
    phase.arrive_and_wait();
    reg.success(p,2*i);
    phase.arrive_and_wait();
    CHECK(reg.active());
    reg.success(p,2*i+1);
    CHECK(!reg.active());
  }
  sender.join();
}

// The message is written directly at an 8-byte-aligned address below top.
// Guards cover both ends, the unused leading region and all alignment gaps.
void stack_boundaries() {
  constexpr uint8_t guard=0xa7;
  alignas(16) std::array<uint8_t,384> bytes;
  const uint64_t base=reinterpret_cast<uint64_t>(bytes.data());
  const uint32_t p=port(), s=port(3);
  CHECK(!ipc::port_insert_member(p,s));
  Registration reg(s);
  uint32_t id=1000;
  constexpr uint32_t trailers[]={8,12,20,52,60,68,68,68};
  for (unsigned kind=0;kind<8;++kind) {
    const uint32_t trailer=trailers[kind], need=kSize+trailer;
    reg.configure(kRecv|kIdentity|(kind<<24),0);
    for (unsigned offset=0;offset<8;++offset) {
      const uint64_t bottom=base+32+offset;
      const uint64_t first=(bottom+7)&~uint64_t(7);
      const uint64_t exact=first+need;
      send_message(p,++id);
      reg.notify();
      // Zero space, top below bottom, tiny capacities and a buffer that
      // fits the wire bytes but misses the required alignment by one byte.
      for (uint64_t original : {bottom-1,bottom,first,first+7,first+8,first+15,first+16,exact-1}) {
        bytes.fill(guard);
        auto expected=bytes;
        uint64_t top=original;
        const auto event=reg.collect(true,&top,bottom);
        CHECK(event.fflags==ipc::MACH_RCV_TOO_LARGE && event.data==p);
        CHECK(!event.ext[0] && event.ext[1]==need && top==original && reg.active());
        if (original>=first+8) std::memcpy(expected.data()+(bottom-base)+4,&need,4);
        if (original>=first+16) std::memcpy(expected.data()+(bottom-base)+12,&p,4);
        CHECK(bytes==expected && ipc::peek(s,nullptr));
      }
      // First success retries the very same queued message with an exact fit.
      // Remaining trials exercise every top residue and a spare aligned region.
      for (unsigned spare=0;spare<16;++spare) {
        bytes.fill(guard);
        if (spare) {
          send_message(p,++id);
          reg.notify();
        }
        const uint64_t original=exact+spare;
        const uint64_t wanted=first+8*(spare/8);
        uint64_t top=original;
        const auto event=reg.collect(true,&top,bottom);
        CHECK(!event.fflags && event.data==0 && event.ext[1]==kSize);
        CHECK(top==wanted && event.ext[0]==top && !(top&7));
        CHECK(top>=bottom && top+need<=original && !reg.active());
        Buffer copied{};
        std::memcpy(copied.data(),bytes.data()+(top-base),need);
        verify(copied,p,id,trailer);
        for (size_t i=0;i<bytes.size();++i)
          if (base+i<top || base+i>=top+need) CHECK(bytes[i]==guard);
        CHECK(!ipc::peek(s,nullptr));
      }
    }
  }
  // Successive messages share one descending stack. A failed third attempt
  // must preserve both delivered messages and leave the top unchanged.
  const uint64_t bottom=base+25, initial=base+120;
  uint64_t top=initial;
  bytes.fill(guard);
  send_message(p,82);
  send_message(p,83);
  send_message(p,84);
  reg.notify();
  reg.configure(kRecv,0);
  auto a=reg.collect(true,&top,bottom);
  CHECK(!a.fflags && a.ext[0]==base+80 && top==a.ext[0] && reg.active());
  auto before=bytes;
  reg.configure(kRecv|(1u<<24),0);
  auto b=reg.collect(true,&top,bottom);
  CHECK(!b.fflags && b.ext[0]==base+32 && top==b.ext[0] && reg.active());
  CHECK(!std::memcmp(before.data()+76,bytes.data()+76,bytes.size()-76));
  for (unsigned i=0;i<32;++i) CHECK(bytes[i]==guard);
  Buffer msg{};
  std::memcpy(msg.data(),bytes.data()+80,40);
  verify(msg,p,82);
  std::memcpy(msg.data(),bytes.data()+32,44);
  verify(msg,p,83,12);
  before=bytes;
  auto c=reg.collect(true,&top,bottom);
  CHECK(c.fflags==ipc::MACH_RCV_TOO_LARGE && c.ext[1]==44 && c.data==p);
  CHECK(bytes==before && top==base+32 && reg.active());
  Read(p).success(p,84,false);
  reg.collect(false,&top,bottom);
  CHECK(top==base+32 && bytes==before && !reg.active());
}

// Send the same right through the combined allocation and the normal
// two-allocation path. A short receive must leave the transfer pending.
void descriptor_bodies() {
  const auto dst=port(), carried=port();
  for (unsigned len : {0u, 28u, 64u, 112u, 240u, 512u, 516u}) {
    std::array<uint32_t,160> in{}, out{};
    const uint32_t size=40+len;
    in[0]=0x80000000u;
    in[1]=size;
    in[5]=len;
    in[6]=1;
    in[7]=carried;
    in[9]=20u<<16;  // MAKE_SEND
    for (unsigned i=10;i<size/4;++i) in[i]=i^kCanary;
    CHECK(!ipc::kernel_send(dst,20,reinterpret_cast<const uint8_t*>(in.data()),size));
    {
      ipc::IpcHold hold;
      auto* m=ipc::g->ports[ipc::entry(dst)->port].head;
      CHECK(m && m->ndesc==1 && m->body_len==len);
      if (len==64 || len==512) CHECK(m->packed);
      if (len==516) CHECK(!m->packed);
    }
    ipc::PortEvent ev{};
    const auto addr=reinterpret_cast<uint64_t>(out.data());
    CHECK(ipc::receive_into(dst,kRecv,addr,size,ev)==ipc::MACH_RCV_TOO_LARGE);
    CHECK(ev.size==size+8 && ev.more && ev.member==dst);
    CHECK(!ipc::receive_into(dst,kRecv,addr,sizeof(out),ev));
    CHECK(ev.size==size && !ev.more && out[5]==len && out[6]==1 && out[7]==carried);
    CHECK(out[9]==(17u<<16) && !std::memcmp(&in[10],&out[10],len));
    uint32_t n=0;
    CHECK(!ipc::port_get_refs(ipc::g_task,carried,0,&n) && n==1);
    CHECK(!ipc::port_deallocate(carried));
    CHECK(!ipc::port_get_refs(ipc::g_task,carried,0,&n) && n==0);
  }
}

uint32_t registered_service(int launchd) {
  using namespace ipc;
  const int owner=g_task;
  const auto page=sysconf(_SC_PAGESIZE);
  auto* mem=static_cast<char*>(mmap(nullptr,page*2,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
  CHECK(mem!=MAP_FAILED && !mprotect(mem+page,page,PROT_NONE));
  vm::g_heap_start=reinterpret_cast<uint64_t>(mem);
  vm::g_heap_end=vm::g_heap_start+2*page;
  auto* options=reinterpret_cast<uint64_t*>(mem);
  auto* name=mem+64;
  auto construct=[&](unsigned flags, const char* info, unsigned job) {
    options[0]=flags;
    options[1]=reinterpret_cast<uint64_t>(info);
    int kr=-1;
    const auto n=port_construct(vm::g_heap_start,42,&kr);
    CHECK(n && !kr && g->ports[entry(n)->port].context==42);
    CHECK(g->ports[entry(n)->port].account_job==job);
    return n;
  };
  std::strcpy(name,"com.apple.ak.auth.xpc");
  std::strcpy(g_exe_path,"/sbin/launchd");
  construct(0x400,name,0); // not PID 1
  g_task=launchd;
  g_exe_path[0]=0;
  construct(0x400,name,0); // PID 1, wrong image
  std::strcpy(g_exe_path,"/sbin/launchd");
  construct(0x4400,name,0); // different port type
  construct(0x400,nullptr,0);
  construct(0x400,mem+page,0); // unreadable metadata must not affect port creation
  std::memset(name,'X',255);
  construct(0x400,name,0);
  CHECK(!g->service_registered);
  std::strcpy(name,"com.apple.ak.auth.xpc.invalid");
  construct(0x400,name,0);
  CHECK(g->service_registered);
  std::strcpy(name,"com.apple.ak.auth.xpc");
  construct(0x2400,name,1); // strict service port
  std::strcpy(name,"com.apple.familycircled.settings");
  const auto service=construct(0x400,name,39);
  CHECK(!munmap(mem,page*2));
  vm::g_heap_start=vm::g_heap_end=0;
  g_exe_path[0]=0;
  g_task=owner;
  return service;
}

void fileport_copyout() {
  using namespace ipc;
  const size_t page = sysconf(_SC_PAGESIZE);
  auto* mem = static_cast<char*>(mmap(nullptr, 2*page, PROT_READ|PROT_WRITE,
                                      MAP_PRIVATE|MAP_ANONYMOUS, -1, 0));
  CHECK(mem != MAP_FAILED && !mprotect(mem+page, page, PROT_NONE));
  const auto base = reinterpret_cast<uint64_t>(mem);
  vm::g_heap_start = base;
  vm::g_heap_end = base + 2*page;
  char file[] = "/tmp/hsm-port-XXXXXX";
  const int fd = mkstemp(file);
  CHECK(fd >= 0 && !unlink(file) && lseek(fd, 17, SEEK_SET) == 17);
  CHECK(fileports->capacity == 128);
  CHECK(fileport_create(fd, 0) == EFAULT);
  CHECK(fileport_create(-1, base) == EBADF);
  for (int i = 0; i < 256; ++i) {
    // Both an entirely inaccessible destination and a short copy.
    CHECK(fileport_create(fd, base + page - (i % 2 ? 2 : 0)) == EFAULT);
  }
  CHECK(!fileports->peak && fileports->failures == 258);
  auto* names = reinterpret_cast<uint32_t*>(mem);
  for (unsigned i = 0; i < fileports->capacity; ++i)
    CHECK(!fileport_create(fd, base + sizeof(*names)*i));
  CHECK(fileports->peak == 128 && fileport_create(fd, base) == ENFILE);
  CHECK(fileports->by_error[ENFILE] == 1 && fileports->by_error[EFAULT] == 257);
  CHECK(fileports->by_error[EBADF] == 1 && fileports->by_error[0] == 128);
  int copy = fileport_take(names[127]);
  CHECK(copy >= 0 && lseek(copy, 0, SEEK_CUR) == 17 && !close(copy));
  for (unsigned i = 0; i < 128; ++i) {
    CHECK(!port_deallocate(names[i]));
    CHECK(fileport_take(names[i]) < 0);
  }
  CHECK(!fileport_create(fd, base) && !port_deallocate(names[0]));
  for (auto token : fileports->tokens) CHECK(!token);
  // A received route handle must still process a Darwin routing message
  // locally, even after the last descriptor in the sender was closed.
  for (int i = 0; i < 8; ++i) {
    auto socket = mac_route::create(SOCK_RAW);
    CHECK(!socket.err);
    const int route = int(socket.v0);
    const auto identity = mac_route::identity(route);
    CHECK(identity && !fileport_create(route, base));
    const int child = task_create_for_spawn(705 + i, g_task);
    CHECK(child >= 0);
    uint32_t remote;
    {
      IpcHold h;
      const auto id = entry(names[0])->port;
      ++g->ports[id].srights;
      remote = insert_in(child, id, R_SEND);
    }
    CHECK(!port_deallocate(names[0]) && !close(route));
    mac_route::install(route, 0);
    const auto pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
      shm::reset_after_fork();
      become_task(child);
      const int received = fileport_take(remote);
      CHECK(received >= 0);
      if (!i) fprintf(stderr, "PF_ROUTE fileport retained %d\n", mac_route::identity(received) == identity);
      CHECK(mac_route::identity(received) == identity);
      const int alias = fileport_take(remote);
      CHECK(alias >= 0 && alias != received && mac_route::identity(alias) == identity);
      CHECK(!port_deallocate(remote));
      memset(mem, 0, 92);
      mem[0] = 92; mem[2] = 5; mem[20] = i;
      CHECK(mac_route::acknowledge(received, identity, base, 92).v0 == 92);
      CHECK(recv(alias, mem, 92, MSG_DONTWAIT) == 92 && mem[8] == 64 && mem[20] == i);
      int32_t sender;
      memcpy(&sender, mem + 16, 4);
      CHECK(sender == 705 + i);
      _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    task_destroy(child, 705 + i);
    for (auto route_id : fileports->route_ids) CHECK(!route_id);
    CHECK(!fileport_create(fd, base));
    copy = fileport_take(names[0]);
    CHECK(copy >= 0 && !mac_route::identity(copy) && !close(copy));
    CHECK(!port_deallocate(names[0]));
    for (auto token : fileports->tokens) CHECK(!token);
  }
  std::puts("PASS PF_ROUTE 8 Mach handoffs, repeat receives, sender close and ordinary slot reuse");
  CHECK(!close(fd) && !munmap(mem, 2*page));
  vm::g_heap_start = vm::g_heap_end = 0;
  std::puts("PASS 256 failed fileport copyouts, 128 live rights, full pool, release and reuse");
}

void spawn_fileport_actions() {
  using namespace ipc;
  using namespace spawn_files;
  for (int fd : {55,56}) CHECK(fcntl(fd,F_GETFD)<0 && errno==EBADF);
  struct Program { int32_t capacity,count; Action items[6]; } wire{};
  uint32_t name=0;
  auto add=[&](int type,uint32_t src,int target) {
    CHECK(wire.count<6);
    auto& item=wire.items[wire.count++];
    item.type=type;
    memcpy(&item.fd,&src,4);
    memcpy(item.data,&target,4);
    memset(item.data+8,0xff,8); // guest-supplied token cannot be trusted
  };
  Plan plan;
  char pathbuf[path::kMax]{};
  auto capture=[&] {
    vm::g_heap_start=uintptr_t(&wire);
    vm::g_heap_end=vm::g_heap_start+sizeof wire;
    return plan.snapshot(vm::g_heap_start,8+sizeof(Action)*wire.count);
  };
  auto make=[&](int fd) {
    vm::g_heap_start=uintptr_t(&name);
    vm::g_heap_end=vm::g_heap_start+sizeof name;
    CHECK(!fileport_create(fd,vm::g_heap_start));
  };
  for (int bad:{-1,1024}) {
    wire.count=0; add(FileportDup2,kHostName,bad);
    CHECK(capture()==darwin::EBADF_);
  }
  wire.count=0; add(FileportDup2,kHostName,1);
  CHECK(capture()==darwin::EINVAL_);
  for (bool replace:{false,true}) {
    int pair[2];
    CHECK(!socketpair(AF_UNIX,SOCK_STREAM,0,pair));
    make(pair[0]);
    CHECK(!close(pair[0]));
    uint64_t token=0;
    CHECK(!fileport_for_spawn(name,token) && token);
    bool keep[1024]{};
    wire.count=0; add(FileportDup2,name,912);
    CHECK(!capture() && plan.check_exec_targets()==darwin::EBADF_ &&
          plan.apply(keep,501,20)==darwin::EBADF_);
    wire.count=0; add(FileportDup2,name,55); add(Dup2,55,56); add(Fchdir,56,0);
    CHECK(!capture() && plan.validate(pathbuf)==darwin::ENOTSUP_);
    wire.count=0; add(FileportDup2,name,55); add(Close,55,0); add(Inherit,55,0);
    CHECK(!capture() && plan.validate(pathbuf)==darwin::EBADF_);
    wire.count=0;
    add(FileportDup2,name,0); add(FileportDup2,name,1);
    add(Dup2,0,55); add(Inherit,55,0); add(Close,55,0);
    CHECK(!capture() && !plan.validate(pathbuf) && !plan.check_exec_targets());
    CHECK(wire.items[0].fileport()==UINT64_MAX);
    memset(&wire,0,sizeof wire);
    const int child=task_create_for_spawn(755+replace,g_task);
    CHECK(child>=0);
    spawn_session::Completion done;
    CHECK(done.prepare());
    const auto pid=fork();
    CHECK(pid>=0);
    if (!pid) {
      shm::reset_after_fork();
      if (!replace) become_task(child);
      close(pair[1]);
      CHECK(!plan.apply(keep,501,20,replace));
      CHECK(keep[0] && keep[1] && !keep[55] && fcntl(55,F_GETFD)<0);
      CHECK(!fcntl(0,F_GETFD) && !fcntl(1,F_GETFD) && done.publish(0));
      char c;
      CHECK(read(0,&c,1)==1 && write(1,&c,1)==1);
      _exit(0);
    }
    CHECK(!done.await(pid) && !port_deallocate(name));
    CHECK(write(pair[1],"x",1)==1);
    char c;
    CHECK(read(pair[1],&c,1)==1 && c=='x' && !close(pair[1]));
    int status;
    CHECK(waitpid(pid,&status,0)==pid && !status);
    task_destroy(child,755+replace);
    auto route=mac_route::create(SOCK_RAW);
    CHECK(!route.err);
    const int fd=int(route.v0);
    const auto identity=mac_route::identity(fd);
    make(fd);
    CHECK(install_spawn_fileport(token,56,replace)==darwin::EINVAL_);
    CHECK(!fileport_for_spawn(name,token) && !trap::net_close_fd(fd));
    CHECK(!install_spawn_fileport(token,56,replace));
    CHECK(identity && mac_route::identity(56)==identity && !trap::net_close_fd(56));
    CHECK(!port_deallocate(name));
  }
  // Closing a temporary duplicate of the locked inode would drop the
  // calling process's record lock. Observe it from another real process.
  char file[]="/tmp/hsm-spawn-fp-XXXXXX";
  const int fd=mkstemp(file);
  CHECK(fd>=0 && fd<55 && !unlink(file));
  struct flock fl{};
  fl.l_type=F_WRLCK;
  fl.l_whence=SEEK_SET;
  CHECK(!fcntl(fd,F_SETLK,&fl));
  make(fd);
  const int hole=fcntl(fd,F_DUPFD_CLOEXEC,3);
  CHECK(hole>=0 && hole<55);
  // Close the duplicate before reestablishing the lock for the test.
  CHECK(!close(hole) && !fcntl(fd,F_SETLK,&fl));
  CHECK(dup2(2,55)==55 && !fcntl(55,F_SETFD,FD_CLOEXEC));
  wire.count=0; add(FileportDup2,name,55);
  CHECK(!capture() && !plan.validate(pathbuf));
  bool keep[1024]{};
  CHECK(!plan.apply(keep,501,20,true) && keep[55] && !fcntl(55,F_GETFD));
  CHECK(fcntl(hole,F_GETFD)<0 && errno==EBADF && !port_deallocate(name));
  CHECK(lseek(55,27,SEEK_SET)==27 && lseek(fd,0,SEEK_CUR)==27);
  const auto pid=fork();
  CHECK(pid>=0);
  if (!pid) _exit(fcntl(fd,F_GETLK,&fl) || fl.l_type!=F_WRLCK || fl.l_pid!=getppid());
  int status;
  CHECK(waitpid(pid,&status,0)==pid && !status && !close(55) && !close(fd));
  for (auto token:fileports->tokens) CHECK(!token);
  vm::g_heap_start=vm::g_heap_end=0;
  puts("PASS spawn FILEPORT_DUP2, stdin/stdout echo, action order, protected slots, stale token, PF_ROUTE and SETEXEC lock");
}

void desktop_queries(int target, uint32_t service, uint32_t send) {
  using namespace ipc;
  using namespace desktop_probe;
  {
    struct Process { bool used, exited; int host_pid; };
    Process procs[] = {{true,false,9}, {true,true,11}, {true,false,0}, {}, {}};
    auto view = desktop_probe::slots(procs, 4);
    CHECK(view.inside == 1 && view.outside == 1 && view.exited == 1 && view.pending == 1);
    CHECK(view.space() == Space::Inside);
    AdmissionSample observation;
    observation.record(procs, 4, Request::Pane, -1, -1, false, true, false, 2);
    CHECK(observation.result == Admission::Denied && observation.count == 1);
    observation.record(procs, 4, Request::Pane, -1, -1, false, true, false, 2);
    CHECK(observation.count == 2);
    observation.record(procs, 4, Request::Pane, -1, 3, false, false, false, 3);
    CHECK(observation.result == Admission::Alternate && observation.count == 1);
    observation.record(procs, 4, Request::Pane, 3, 3, false, false, false, 3);
    CHECK(observation.result == Admission::Initial);
    observation.record(procs, 4, Request::Pane, 3, 3, true, false, false, 0);
    CHECK(observation.result == Admission::TaskFailed && !procs[3].used);
    procs[3].used = true;
    observation.record(procs, 4, Request::Pane, -1, -1, false, false, true, 1);
    CHECK(observation.view.space() == Space::Outside && observation.count == 1);
    procs[4].used = true;
    CHECK(desktop_probe::slots(procs, 4).space() == Space::Full);
  }
  const auto owner = g_task;
  constexpr char two[] = "com.apple.assistant.settings\0com.apple.assistant.analytics";
  CHECK(!endpoint(reinterpret_cast<const uint8_t*>(two), sizeof two));
  CHECK(!endpoint(reinterpret_cast<const uint8_t*>(two), sizeof two + 1024));
  // The PID and descriptor alone must never associate a stale reply.
  {
    const auto reply = port();
    IpcHold h;
    const auto id = entry(reply)->port;
    const auto& p = g->ports[id];
    const auto destination = entry(send)->port;
    DesktopLookups probe{};
    std::strcpy(g_exe_path, system_jobs::settings_app.data());
    uint8_t body[] = "com.apple.assistant.settings";
    Msg request{}, answer{};
    request.reply_port = id;
    request.reply_incarnation = p.incarnation;
    request.reply_right = R_SEND_ONCE;
    request.body = body;
    request.body_len = sizeof body;
    answer.sender_pid = 1;
    for (int i = 0; i < 6; ++i) {
      probe.request(destination, request);
      auto& ticket = probe.pending[id % std::size(probe.pending)];
      CHECK(ticket.port == id && ticket.service == 1);
      if (i == 0) ++ticket.owner;
      if (i == 1) ++ticket.incarnation;
      if (i == 2) ++ticket.epoch;
      if (i == 3) ++ticket.sequence;
      if (i == 4) probe.request(destination, request);
      if (i == 5) answer.sender_pid = 2;
      probe.delivery(id, p, answer);
      CHECK(!ticket.port && !probe.counts[Settings][1][DesktopLookups::WithoutPort]);
    }
  }
  for (bool descriptor : {false, true}) {
    for (bool with_port : {false, true}) {
      const auto reply = port();
      Buffer msg{};
      const auto which = descriptor ? 6u : 1u;
      const auto client = descriptor ? Safari : Settings;
      const auto client_path = descriptor ? "/System/Applications/Safari.app/Contents/MacOS/Safari"
                                          : system_jobs::settings_app.data();
      std::strcpy(g_exe_path, client_path);
      msg[6] = 1; msg[7] = reply; msg[9] = 21u << 16;
      auto body = reinterpret_cast<char*>(msg.data()) + (descriptor ? 40 : 24);
      std::strcpy(body, services[which].data());
      MsgArgs request{};
      request.buf = address(msg);
      request.options = 1;
      request.bits = 19u | (descriptor ? 0x80000000u : 21u << 8);
      request.send_size = 88;
      request.remote = send;
      request.local = descriptor ? 0 : reply;
      trap::Ctx ctx{};
      auto& counts = desktop_lookups.counts[client][which];
      const auto attempts = counts[DesktopLookups::Request];
      CHECK(!mach_msg(ctx, request));
      CHECK(counts[DesktopLookups::Request] == attempts + 1);
      g_task = target;
      std::strcpy(g_exe_path, "/sbin/launchd");
      const Read received(service);
      CHECK(!received.result);
      msg = {};
      const auto provider = with_port ? port() : 0;
      if (with_port) {
        msg[6] = 1; msg[7] = provider; msg[9] = 20u << 16;
      }
      MsgArgs answer{};
      answer.buf = address(msg);
      answer.options = 1;
      answer.bits = 18u | (with_port ? 0x80000000u : 0);
      answer.send_size = with_port ? 40 : 24;
      answer.remote = received.buf[descriptor ? 7 : 2];
      CHECK(!mach_msg(ctx, answer));
      g_task = owner;
      std::strcpy(g_exe_path, client_path);
      const Read response(reply);
      CHECK(!response.result);
      if (with_port) CHECK(entry(response.buf[7])->send_urefs);
      CHECK(counts[with_port ? DesktopLookups::WithPort : DesktopLookups::WithoutPort] == 1);
      if (!with_port) continue;
      auto& calls = desktop_lookups.calls[client][which];
      for (bool abandon : {false, true}) {
        msg = {};
        msg[6] = 1; msg[7] = reply; msg[9] = 21u << 16;
        request.remote = response.buf[7];
        request.send_size = descriptor ? 40 : 24;
        CHECK(!mach_msg(ctx, request));
        CHECK(calls[DesktopLookups::Sent] == (abandon ? 2u : 1u));
        g_task = target;
        std::strcpy(g_exe_path, "/sbin/launchd");
        const Read incoming(provider);
        CHECK(!incoming.result);
        const auto once = incoming.buf[descriptor ? 7 : 2];
        if (abandon) {
          CHECK(!port_deallocate(once));
        } else {
          answer.bits = 18u;
          answer.send_size = 24;
          answer.remote = once;
          answer.id = 71;  // the same ID as a notice, but an ordinary send
          CHECK(!mach_msg(ctx, answer));
        }
        g_task = owner;
        std::strcpy(g_exe_path, client_path);
        const Read returned(reply);
        CHECK(!returned.result && returned.buf[5] == 71);
        CHECK(calls[DesktopLookups::Reply] == 1);
        CHECK(calls[DesktopLookups::Abandoned] == unsigned(abandon));
        CHECK(!calls[DesktopLookups::Unclassified]);
      }
      // A service port from a previous incarnation cannot label new traffic.
      {
        IpcHold h;
        const auto id = entry(response.buf[7])->port;
        auto& bound = desktop_lookups.bindings[id % std::size(desktop_lookups.bindings)];
        CHECK(bound.port == id && bound.service == which);
        ++bound.incarnation;
      }
      CHECK(!mach_msg(ctx, request));
      CHECK(calls[DesktopLookups::Sent] == 2);
      g_task = target;
      const Read ignored(provider);
      CHECK(!ignored.result && !port_deallocate(ignored.buf[descriptor ? 7 : 2]));
      g_task = owner;
      CHECK(!Read(reply).result);
      CHECK(calls[DesktopLookups::Abandoned] == 1);
    }
  }
  g_exe_path[0] = 0;
  std::puts("PASS launchd queries with both reply forms, with and without a service port");
  std::puts("PASS service send-once answers vs abandoned replies, stale service binding");
}

void account_waits() {
  using namespace ipc;
  static_assert(!account_wait::endpoint("com.apple.nsurlsessiond"));
  static_assert(account_wait::endpoint("com.apple.identityservicesd.nsxpc.auth")==
                system_jobs::account_probe("com.apple.identityservicesd"));
  static_assert(account_wait::role(system_jobs::account_app)==12);
  static_assert(account_wait::role("/tmp/AppleIDSettings")==0);
  static_assert(account_wait::role("/usr/libexec/biometrickitd")==10);
  static_assert(account_wait::role("/System/Library/PrivateFrameworks/AuthKit.framework/Support/akd")==1);
  static_assert(account_wait::role("/System/Library/PrivateFrameworks/AuthKit.framework/Versions/B/Support/akd")==0);
  static_assert(account_wait::role("/System/Library/PrivateFrameworks/CascadeSets.framework/Versions/Current/"
      "XPCServices/SetStoreUpdateService.xpc/Contents/MacOS/SetStoreUpdateService")==32);
  static_assert(account_wait::role("/System/Library/PrivateFrameworks/CascadeSets.framework/"
      "XPCServices/SetStoreUpdateService.xpc/Contents/MacOS/SetStoreUpdateService")==32);
  static_assert(!account_wait::observe(10) && !account_wait::observe(14) && !account_wait::observe(20));
  account_wait_image(system_jobs::account_app);
  const int owner=g_task;
  int target, other;
  uint32_t service, send;
  auto inspect=[&](const AccountRoute& route) {
    IpcHold h;
    AccountSamples::Row row{};
    AccountSamples::destination(row,route,owner);
    return row;
  };
  {
    IpcHold h;
    target=new_task(1);
    other=new_task(27);
    g->tasks[target].account_role=30;
    g->tasks[other].account_role=14;
  }
  service=registered_service(target);
  {
    IpcHold h;
    const auto id=entry_in(target,service)->port;
    ++g->ports[id].srights;
    send=insert(id,R_SEND);
  }
  for (bool descriptor:{false,true}) {
    const auto reply=port();
    Buffer msg{};
    msg[6]=1; msg[7]=reply; msg[9]=21u<<16;
    MsgArgs request{};
    request.buf=address(msg);
    request.options=1;
    request.bits=19u | (descriptor ? 0x80000000u : 21u<<8);
    request.send_size=descriptor ? 40 : 24;
    request.remote=send;
    request.local=descriptor ? 0 : reply;
    trap::Ctx ctx{};
    CHECK(!mach_msg(ctx,request));
    const uint32_t id=entry(reply)->port;
    auto& p=g->ports[id];
    CHECK(account_routes[id%64].matches(id,p) && !p.once_head);
    auto pending=inspect(account_routes[id%64]);
    CHECK(pending.dest==AccountSamples::Peer && pending.current==30 && pending.queued==AccountSamples::Found);
    CHECK(pending.job==39 && pending.registered==1);
    auto stale=account_routes[id%64];
    ++stale.incarnation;
    CHECK(!stale.matches(id,p));
    CHECK(inspect(stale).queued==AccountSamples::NotFound);
    ++stale.destination.incarnation;
    CHECK(inspect(stale).dest==AccountSamples::Gone);
    stale=account_routes[id%64];
    ++stale.epoch;
    CHECK(!stale.matches(id,p));
    g_task=target;
    const Read delivered(service);
    CHECK(!delivered.result && p.once_head);
    g_task=owner;
    uint32_t size=0;
    CHECK(receive(reply,kRecv,nullptr,0,1,&size)==MACH_RCV_TIMED_OUT);
    CHECK(!g->account_waits[0].ticket.load());
    std::thread reader([&] {
      CHECK(!receive(reply,kRecv,reinterpret_cast<uint8_t*>(msg.data()),sizeof(msg),5000,&size));
    });
    while (!p.waiters.load()) std::this_thread::yield();
    {
      IpcHold h;
      const auto& wait=g->account_waits[0];
      CHECK(wait.ticket.load() && wait.start);
      AccountSamples early;
      early.collect(wait.start+1999999999);
      CHECK(!early.count);
      auto sample=[&](unsigned state, unsigned holder) {
        const auto now=wait.next;
        AccountSamples s;
        s.collect(now);
        s.collect(now);
        CHECK(s.count==1 && s.rows[0].role==12 && s.rows[0].target==30);
        CHECK(s.rows[0].state==state && s.rows[0].holder==holder);
        CHECK(s.rows[0].dest==AccountSamples::Peer && s.rows[0].current==30 && !s.rows[0].queued);
        CHECK(s.rows[0].ms==(now-wait.start)/1000000);
      };
      sample(AccountSamples::OneRemote,30);
      free_name_in(target,delivered.buf[descriptor ? 7 : 2]);
      sample(AccountSamples::NoName,0);
      auto local=insert(id,R_SEND_ONCE);
      sample(AccountSamples::LocalOnly,0);
      free_name(local);
      auto forwarded=insert_in(other,id,R_SEND_ONCE);
      sample(AccountSamples::OneRemote,14);
      auto another=insert_in(target,id,R_SEND_ONCE);
      sample(AccountSamples::Multiple,0);
      free_name_in(other,forwarded);
      free_name_in(target,another);
      uint32_t names[9];
      for (auto& n:names) n=insert_in(target,id,R_SEND_ONCE);
      sample(AccountSamples::Partial,0);
      for (auto n:names) free_name_in(target,n);
    }
    send_message(reply,82);
    reader.join();
    verify(msg,reply,82);
    CHECK(!g->account_waits[0].ticket.load() && !account_routes[id%64].matches(id,p));
  }
  // XPC may move a receive right to a service before sending the request
  // itself. The endpoint remains alive while the first message is queued.
  const auto moved=port(),reply=port();
  CHECK(!port_insert_right(moved,moved,20));
  Buffer msg{};
  msg[6]=1; msg[7]=moved; msg[9]=16u<<16;
  MsgArgs a{};
  a.buf=address(msg);
  a.options=1;
  a.bits=19u|0x80000000u;
  a.send_size=40;
  a.remote=send;
  trap::Ctx ctx{};
  CHECK(!mach_msg(ctx,a));
  a.bits=19u|(21u<<8);
  a.send_size=24;
  a.remote=moved;
  a.local=reply;
  CHECK(!mach_msg(ctx,a));
  const auto route=account_routes[entry(reply)->port%64];
  g->account_transfers[route.destination.id%256]={}; // simulate collision after request
  const auto waiting=inspect(route);
  CHECK(!route.target && waiting.dest==AccountSamples::Moving && waiting.queued==AccountSamples::Found);
  CHECK(waiting.carrier==30 && waiting.transit==AccountSamples::Found);
  CHECK(waiting.job==39 && waiting.registered==1);
  g_task=target;
  const Read transfer(service);
  CHECK(!transfer.result);
  const auto arrived=inspect(route);
  CHECK(arrived.dest==AccountSamples::Peer && arrived.current==30 && arrived.queued==AccountSamples::Found);
  CHECK(!arrived.transit && !arrived.carrier);
  const Read request(transfer.buf[7]);
  CHECK(!request.result && inspect(route).queued==AccountSamples::Empty);
  g_task=owner;
  account_wait_image({});
  desktop_queries(target, service, send);
}

void battery_events() {
  const auto send_interest=[](uint64_t token,uint32_t dest) {
    ipc::IpcHold hold;
    ipc::KernelReply to;
    if (dest) CHECK(to.claim(dest,21));
    return ipc::send_interest_locked(token,to,2969);
  };
  mac_hardware::Sample sample{50};
  mac_hardware::Word source{mac_hardware::encode(sample,mac_hardware::now())};
  mac_hardware::source=&source;
  const auto service=ipc::kobject_port(mig::Kobj::kIoObject,19);
  const auto wake=port(), reply=port();
  const uint64_t refs[8]={42,0x123456789abcdef0ull,7};
  CHECK(!ipc::battery_interest(wake,service,20,refs));
  CHECK(!ipc::battery_interest(port(4),service,19,refs));
  for (unsigned i=0;i<32;++i) {
    const auto token=ipc::battery_interest(wake,service,19,refs);
    CHECK(token && send_interest(token,0)==ipc::MACH_SEND_INVALID_DEST);
  }
  const auto token=ipc::battery_interest(wake,service,19,refs);
  CHECK(token && !send_interest(token,reply));
  ipc::poll_battery(50);
  Read(wake).empty(); // no callback before the client receives the registration
  const Read registered(reply);
  CHECK(!registered.result && registered.event.size==40 && registered.buf[5]==2969);
  const auto interest=registered.buf[7];
  CHECK(ipc::kobject_of(interest)==mig::Kobj::kIoInterest);
  ipc::poll_battery(ipc::battery_state());
  Read(wake).empty();
  // A health change alone must be observable without a change in charge.
  sample.health=mac_hardware::BatteryHealth::good;
  source.store(mac_hardware::encode(sample,mac_hardware::now()));
  ipc::poll_battery(ipc::battery_state());
  ipc::poll_battery(51); // coalesce a return to unknown before delivery
  const Read changed(wake);
  CHECK(!changed.result && changed.event.size==124 && !changed.event.more);
  CHECK(changed.buf[2]==interest && changed.buf[5]==53 && changed.buf[6]==1 && changed.buf[7]==service);
  CHECK(changed.buf[10]==12 && changed.buf[11]==160 && !std::memcmp(&changed.buf[12],refs,sizeof refs));
  CHECK(changed.buf[28]==0xe0024100u && !changed.buf[29] && !changed.buf[30]);
  CHECK(!ipc::port_deallocate(interest) && !ipc::port_deallocate(service));
  ipc::poll_battery(51);
  Read(wake).empty();
  send_message(wake,70);
  ipc::poll_battery(52);
  send_message(wake,71);
  CHECK(!ipc::port_deallocate(interest));
  Read(wake).success(wake,70,true);
  Read(wake).success(wake,71,false);
  ipc::poll_battery(53);
  Read(wake).empty();
  CHECK(!ipc::port_deallocate(service));
  mac_hardware::source=nullptr;
}

uint32_t* ool_pointer(const uint32_t* words) {
  uint32_t* ptr;
  std::memcpy(&ptr,words,sizeof ptr);
  return ptr;
}
void ool_delivery() {
  const auto dst=port(), carried=port();
  Registration reg(dst);
  reg.configure(kRecv,0);
  const uint32_t names[]={carried,carried,0,UINT32_MAX};
  const uint32_t value=kCanary;
  uint32_t in[]={0x80000000u,60,0,0,0,901,2, 0,0,1u<<24,4, 0,0,(2u<<24)|(20u<<16),4};
  const uint64_t data=reinterpret_cast<uint64_t>(&value), ports=reinterpret_cast<uint64_t>(names);
  std::memcpy(in+7,&data,8);
  std::memcpy(in+11,&ports,8);
  for (unsigned fail : {0u,1u,2u}) {
    vm::maps=0;
    vm::fail_map=fail;
    CHECK(!ipc::kernel_send(dst,20,reinterpret_cast<const uint8_t*>(in),sizeof in));
    CHECK(Read(dst,32).result==ipc::MACH_RCV_TOO_LARGE && !vm::maps);
    reg.notify();
    uint64_t top=address(reg.storage)+sizeof(Buffer);
    const auto expected=(top-68)&~7ull;
    const auto event=reg.collect(true,&top);
    CHECK(event.fflags==(fail ? 0x1000500cu : 0u) && vm::maps==2);
    CHECK(event.ext[0]==top && top==expected && event.ext[1]==60 && !reg.active());
    auto* out=reinterpret_cast<uint32_t*>(top);
    CHECK(out[1]==60 && out[5]==901 && out[6]==2);
    auto* bytes=ool_pointer(out+7);
    auto* received=ool_pointer(out+11);
    if (fail==1) CHECK(!bytes && !out[10]);
    else CHECK(bytes && out[10]==4 && *bytes==value);
    if (fail==2) CHECK(!received && !out[14]);
    else {
      CHECK(received && out[14]==4 && !std::memcmp(received,names,sizeof names));
      CHECK(!ipc::port_deallocate(carried) && !ipc::port_deallocate(carried));
    }
    std::free(bytes);
    std::free(received);
    ipc::IpcHold hold;
    const auto* e=ipc::entry(carried);
    CHECK(!e->send_urefs && !ipc::g->ports[e->port].srights);
  }
  vm::fail_map=0;
}

void destruction_order() {
  using namespace ipc;
  const auto p=port(), q=port();
  uint32_t prev=0;
  CHECK(!port_insert_right(p,p,20));
  CHECK(!port_request_notification(p,69,0,q,21,&prev) && !prev);
  CHECK(!port_request_notification(p,70,0,q,21,&prev) && !prev);
  CHECK(!port_destruct(p,-1,0));
  Read moved(q), empty(q);
  std::printf("Port destruction notification sequence %u/%u, make-send count %u\n",
              moved.buf[5],empty.buf[5],empty.buf[8]);
  std::fflush(stdout);
  CHECK(!moved.result && moved.buf[5]==69 && moved.buf[6]==1 && moved.buf[9]==(16u<<16));
  CHECK(!empty.result && empty.buf[5]==70 && empty.buf[8]==1);
  CHECK(!port_destruct(moved.buf[7],0,0));
  Read(q).empty();
  CHECK(!port_destruct(q,0,0));
}

void lifecycle_notifications() {
  using namespace ipc;
  trap::Ctx ctx{};
  const auto reply=port(), notice=port();
  uint32_t prev=0;
  auto watch=[&](uint32_t name, int msg, uint32_t task=kTaskName) {
    CHECK(!port_request_notification(name,msg,0,notice,21,&prev,task) && !prev);
  };
  auto take=[&](unsigned msg, unsigned value=0) {
    const Read result(notice);
    CHECK(!result.result && result.buf[5]==msg);
    if (msg==69) {
      CHECK(result.buf[1]==40 && result.buf[6]==1 && result.buf[9]==(16u<<16));
      return result.buf[7];
    }
    if (msg==71) CHECK(result.buf[1]==24);
    else CHECK(result.buf[1]==36 && result.buf[8]==value);
    return 0u;
  };
  auto check_refs=[](uint32_t name, unsigned type, uint32_t expect) {
    uint32_t refs=0;
    CHECK(!port_get_refs(g_task,name,type,&refs) && refs==expect);
  };
  auto once=[](uint32_t name) {
    IpcHold h;
    return insert(entry(name)->port,R_SEND_ONCE);
  };
  auto destroy=[&](uint32_t name, uint32_t task=kTaskName, uint32_t size=36, bool no_reply=false) {
    Buffer wire{};
    wire[7]=1;
    wire[8]=name;
    const auto lo=vm::g_heap_start, hi=vm::g_heap_end;
    vm::g_heap_start=address(wire);
    vm::g_heap_end=address(wire)+sizeof wire;
    MsgArgs msg{1,19u|(21u<<8),size,task,no_reply ? 0 : reply,0,3205,address(wire)};
    CHECK(!mach_msg(ctx,msg));
    vm::g_heap_start=lo;
    vm::g_heap_end=hi;
    if (no_reply) return 0;
    if (name==reply && task==kTaskName) {
      CHECK(!entry(reply));
      return 0;
    }
    Read response(reply);
    CHECK(!response.result && response.buf[5]==3305 && response.buf[1]==36 && !response.event.more);
    return int32_t(response.buf[8]);
  };

  CHECK(!destroy(0) && !destroy(kDead) && destroy(kTaskName)==20);
  CHECK(!destroy(kHostName) && !destroy(kClockName) && entry(kHostName) && entry(kClockName));
  const auto service=port(), group=port(3);
  CHECK(!port_insert_member(service,group));
  CHECK(!port_insert_right(service,service,20) && !port_mod_refs(service,0,1));
  watch(service,69); watch(service,70); watch(service,72);
  CHECK(destroy(service,kHostName)==16 && destroy(service,kTaskName,32)==-304);
  CHECK(port_destruct(service,-1,0,kClockName)==16 && port_mod_refs(service,1,-1,kClockName)==16);
  check_refs(service,0,2);
  CHECK(!destroy(service) && destroy(service)==15);
  const auto recovered=take(69);
  take(70,1); take(65,service);
  CHECK(!entry(service) && recovered!=service);
  check_refs(recovered,1,1);
  send_message(recovered,1011);
  Read(group).empty();
  Read(recovered).success(recovered,1011,false);
  CHECK(!destroy(group) && !destroy(recovered));
  Read(notice).empty();

  // Queued messages hold a destination right until read. Only then can
  // the new receiver observe the last sender disappear.
  const auto queued=port();
  CHECK(!port_insert_right(queued,queued,20));
  watch(queued,69); watch(queued,70);
  send_message(queued,1012);
  CHECK(!destroy(queued));
  const auto moved=take(69);
  Read(notice).empty();
  Read(moved).success(moved,1012,false);
  take(70,0);
  CHECK(!destroy(moved));
  const auto pending=port();
  CHECK(!port_request_notification(pending,70,1,notice,21,&prev));
  CHECK(!port_destruct(pending,0,0));
  take(71);

  // Reply rights are not coalesced. A subscriber may watch, replace,
  // cancel or transfer a single one without unlinking the others.
  const auto target=port(), a=once(target), b=once(target), c=once(target);
  watch(a,72); watch(b,72); watch(c,66);
  CHECK(!port_request_notification(b,72,0,0,18,&prev) && prev && prev!=kDead);
  CHECK(!port_deallocate(prev));
  take(71);
  CHECK(!port_request_notification(c,72,0,notice,21,&prev) && prev && prev!=kDead);
  const auto old=prev;
  CHECK(port_request_notification(old,72,0,old,18,&prev)==15 && !prev);
  take(71);
  CHECK(!destroy(c));
  take(65,c);
  CHECK(Read(target).buf[5]==71);
  CHECK(!destroy(target));
  take(72,a);
  check_refs(a,4,2); check_refs(b,4,1);
  CHECK(port_request_notification(a,72,1,notice,21,&prev)==4);
  take(71);
  CHECK(!port_request_notification(a,66,1,notice,21,&prev));
  take(72,a);
  check_refs(a,4,3);
  CHECK(!destroy(a) && !destroy(b));
  for (auto* list:g->tasks[g_task].reply_notices) CHECK(!list);

  // A notification destination may die and have its exact slot reused.
  const auto tracked=port(), stale=port();
  CHECK(!port_insert_right(tracked,tracked,20));
  CHECK(!port_request_notification(tracked,72,0,stale,21,&prev));
  CHECK(!port_request_notification(tracked,69,0,stale,21,&prev));
  const auto id=entry(stale)->port;
  CHECK(!destroy(stale));
  {
    IpcHold h;
    const auto tail=(g->port_free_tail-1)&(kMaxPorts-1);
    CHECK(g->port_hi==id+1 && !g->ports[id].used && g->port_free_q[tail]==id);
    g->port_free_tail=tail;
    g->port_hi=id;
    g->tasks[g_task].name_next=index_of(stale);
  }
  CHECK(port()==stale && entry(stale)->port==id);
  CHECK(!port_destruct(tracked,0,0));
  check_refs(tracked,4,2);
  Read(stale).empty();
  CHECK(!destroy(stale) && !destroy(tracked));
  Read(notice).empty();

  const auto refs=port();
  CHECK(port_mod_refs(refs,0,1)==17 && port_mod_refs(refs,1,-2)==18);
  CHECK(port_request_notification(refs,69,0,notice,16,&prev)==17);
  check_refs(notice,1,1);
  CHECK(!port_insert_right(refs,refs,20));
  CHECK(port_mod_refs(refs,0,INT32_MIN)==18 && port_mod_refs(refs,0,INT32_MAX)==18);
  CHECK(!port_mod_refs(refs,0,65535) && !port_mod_refs(refs,0,-1));
  check_refs(refs,0,65535);
  CHECK(!port_mod_refs(refs,0,-65535));
  check_refs(refs,0,0);
  CHECK(!port_insert_right(refs,refs,20));
  CHECK(!port_destruct(refs,INT32_MIN,0));
  check_refs(refs,4,1);
  CHECK(port_mod_refs(refs,0,-1)==17 && port_mod_refs(refs,4,-2)==18);
  CHECK(!port_mod_refs(refs,4,-1) && !entry(refs));

  // The same name exists in the caller and child. Task death and an
  // explicit remote destroy must never operate on the caller's name.
  const auto self=g_task;
  for (int mode=0;mode!=3;++mode) {
    const int child=task_create_for_spawn(301+mode,self);
    CHECK(child>=0);
    const auto other=task_port_name(child), collision=port();
    g->tasks[child].name_next=index_of(collision);
    g_task=child;
    CHECK(port()==collision && !port_insert_right(collision,collision,20));
    g_task=self;
    CHECK(!port_mod_refs(collision,0,1,other) && !port_deallocate(collision,other));
    check_refs(collision,0,0);
    watch(collision,69,other); watch(collision,70,other); watch(collision,72,other);
    if (mode==0) CHECK(!destroy(collision,other));
    if (mode==1) CHECK(!port_destruct(collision,-1,0,other));
    task_destroy(child,301+mode);
    const auto rescued=take(69);
    take(70,1); take(65,collision);
    check_refs(collision,1,1);
    CHECK(rescued!=collision && !destroy(rescued) && !destroy(collision));
    CHECK(port_mod_refs(notice,1,-1,other)==16);
    CHECK(!destroy(other));
    Read(notice).empty();
  }
  // A full caller table cannot accept the old send-once name. The old
  // request must survive, and only the new right is released unused.
  const auto full=task_create_for_spawn(305,self);
  CHECK(full>=0);
  g_task=full;
  const auto endpoint=port(), first=port(), second=port();
  CHECK(!port_request_notification(endpoint,69,0,first,21,&prev) && !prev);
  {
    IpcHold h;
    while (const auto n=try_alloc_name_in(full)) {
      entry(n)->port=kDead;
      entry(n)->dead_urefs=1;
    }
  }
  CHECK(port_request_notification(endpoint,69,0,second,21,&prev)==3 && !prev);
  CHECK(Read(second).buf[5]==71);
  Read(first).empty();
  CHECK(!port_destruct(endpoint,0,0));
  const Read rescued(first);
  CHECK(!rescued.result && rescued.buf[5]==69 && rescued.buf[7]==endpoint);
  g_task=self;
  task_destroy(full,305);
  const auto silent=port();
  CHECK(!destroy(silent,kTaskName,36,true) && !entry(silent));
  CHECK(!destroy(notice) && !destroy(reply) && !entry(reply));
  std::puts("PASS Mach port destruction, MIG 3205, ordered recovery, pending messages, once rights, stale targets, task exit and reference limits");
}

void kernel_replies() {
  using namespace ipc;
  const auto gone = port();
  CHECK(!port_destruct(gone,0,0));
  unsigned live=0;
  for (int i=0;i<64;++i) {
    const auto name=kobject_port(mig::Kobj::kVoucher,0);
    const auto id=entry(name)->port;
    uint32_t wire[]{0x80000000,40,0,gone,0,6000,1,name,0,17u<<16};
    CHECK(kernel_send(gone,21,reinterpret_cast<const uint8_t*>(wire),sizeof wire)==MACH_SEND_INVALID_DEST);
    if (g->ports[id].used) ++live;
  }
  std::printf("undeliverable replies retained %u/64 voucher ports\n",live);
  CHECK(!live);
  // On cancellation skip byte buffers completely. COPY_SEND stays with
  // the sender, while each moved name in an OOL port list is released.
  const auto original=kobject_port(mig::Kobj::kVoucher,0);
  uint32_t names[]{kobject_port(mig::Kobj::kVoucher,0),kobject_port(mig::Kobj::kVoucher,0)};
  const auto one=entry(names[0])->port,two=entry(names[1])->port;
  uint32_t wire[]{0x80000000,72,0,0,0,6000,3,original,0,19u<<16,
                  0,0,(2u<<24)|(17u<<16),2,0,0,1u<<24,64u<<20};
  const auto ptr=reinterpret_cast<uint64_t>(names);
  memcpy(wire+10,&ptr,8);
  CHECK(kernel_send(0,21,reinterpret_cast<const uint8_t*>(wire),sizeof wire)==MACH_SEND_INVALID_DEST);
  CHECK(!g->ports[one].used && !g->ports[two].used && entry(original)->send_urefs==1);
  CHECK(!port_deallocate(original));

  static uint32_t name;
  trap::Ctx ctx{};
  Buffer request{};
  MsgArgs a{1,19|(21<<8),24,kTaskName,0,0,5900,address(request)};
  CHECK(!mach_msg(ctx,a) && mig::created && !g->ports[mig::created].used);
  a.local=kHostName;
  mig::created=0;
  CHECK(mach_msg(ctx,a)==MACH_SEND_INVALID_REPLY && !mig::created);
  name=port();
  a.local=name;
  a.id=5901;
  CHECK(mach_msg(ctx,a)==MACH_SEND_INVALID_DATA);
  const Read released(name);
  CHECK(!released.result && released.buf[5]==71);
  a.id=5900;
  mig::during_rpc=[] {
    const auto id=entry(name)->port;
    CHECK(!port_destruct(name,0,0));
    {
      IpcHold h;
      const auto tail=(g->port_free_tail-1)&(kMaxPorts-1);
      CHECK(g->port_hi==id+1 && g->port_free_q[tail]==id);
      g->port_free_tail=tail;
      g->port_hi=id;
      g->tasks[g_task].name_next=index_of(name);
    }
    CHECK(port()==name && entry(name)->port==id);
  };
  CHECK(mach_msg(ctx,a)==MACH_SEND_INVALID_REPLY);
  CHECK(!g->ports[mig::created].used);
  Read(name).empty();
  mig::during_rpc=nullptr;
  CHECK(!mach_msg(ctx,a));
  const Read ok(name);
  CHECK(!ok.result && ok.buf[5]==6000 && entry(ok.buf[7])->port==mig::created);
  CHECK(!port_deallocate(ok.buf[7]) && !g->ports[mig::created].used);
  CHECK(!port_destruct(name,0,0));
  Msg m{};
  m.id=2965;
  CHECK(!trace_payload(m));
  m.id=2966;
  CHECK(!trace_payload(m));
  m.sender_pid=5;
  CHECK(trace_payload(m));
  std::puts("PASS kernel reply ownership, cancelled OOL arrays, null reply, stale name and slot, send-once, successful delivery and method privacy");
}

void eventlinks() {
  using namespace ipc;
  using namespace gen;
  static_assert(sizeof(Port) == 208);
  const auto reply = port();
  trap::Ctx ctx{};
  auto submit = [&](uint32_t msg, uint32_t dest, uint32_t local, uint32_t option,
                    uint32_t thread = 0, unsigned size = 0) {
    const bool associate = msg == 716202, destroy = msg == 716201;
    Buffer wire{};
    if (associate) {
      wire[6] = 1;
      wire[7] = thread;
      wire[9] = 19u << 16;
      wire[11] = 1;
      wire[20] = option;
    } else {
      wire[7] = 1;
      wire[8] = option;
    }
    const uint32_t bits = (destroy ? 17u : 19u) | (21u << 8) | (associate ? 0x80000000u : 0u);
    if (!size) size = associate ? 84 : destroy ? 24 : 36;
    MsgArgs a{1, bits, size, dest, local, 0, msg, address(wire)};
    const auto lo = vm::g_heap_start, hi = vm::g_heap_end;
    vm::g_heap_start = address(wire);
    vm::g_heap_end = address(wire) + sizeof wire;
    const auto result = mach_msg(ctx, a);
    vm::g_heap_start = lo;
    vm::g_heap_end = hi;
    return result;
  };
  auto simple = [&](uint32_t msg, uint32_t dest, uint32_t option, int kr,
                    uint32_t thread = 0, unsigned size = 0) {
    CHECK(!submit(msg, dest, reply, option, thread, size));
    const Read r(reply);
    CHECK(!r.result && r.buf[1] == 36 && r.buf[5] == msg + 100 && int32_t(r.buf[8]) == kr);
  };
  auto pair = [&] {
    CHECK(!submit(716200, kTaskName, reply, 1));
    const Read r(reply);
    CHECK(!r.result && r.buf[1] == 52 && r.buf[5] == 716300 && r.buf[6] == 2);
    CHECK(r.buf[9] == (17u << 16) && r.buf[12] == (17u << 16));
    CHECK(event_port(r.buf[7]) && event_peer(*event_port(r.buf[7])) == event_port(r.buf[10]));
    return std::pair{r.buf[7], r.buf[10]};
  };
  auto parked = [](Port& p) {
    const auto until = SendWait::now() + 2000000000;
    while (!p.waiters.load()) {
      CHECK(SendWait::now() < until);
      std::this_thread::yield();
    }
  };
  simple(716200, kTaskName, 2, 46);
  simple(716200, kHostName, 1, 16);
  simple(716200, kTaskName, 1, -304, 0, 32);
  CHECK(submit(716200, kTaskName, kHostName, 1) == MACH_SEND_INVALID_REPLY);
  for (int i = 0; i < 32; ++i) {
    const auto cancelled = port();
    const auto first = g->port_hi;
    CHECK(!submit(716200, kTaskName, cancelled, 1));
    CHECK(g->port_hi == first + 2 && g->ports[first].used && g->ports[first+1].used);
    CHECK(!port_destruct(cancelled, 0, 0));
    CHECK(!g->ports[first].used && !g->ports[first+1].used);
  }
  {
    IpcHold h;
    auto hi = g->port_hi, head = g->port_free_head, tail = g->port_free_tail;
    g->port_hi = kMaxPorts - 1;
    g->port_free_head = tail;
    CHECK(!create_event_pair() && !g->ports[kMaxPorts - 1].used);
    g->port_hi = hi;
    g->port_free_head = head;
    g->port_free_tail = tail;
  }
  auto [a,b] = pair();
  uint64_t count = 0;
  CHECK(eventlink_signal(kTaskName) == 20 && eventlink_signal(0) == 15);
  CHECK(eventlink_wait(a, count, true, 0, nullptr) == 4 && !event_port(b)->kobj_data);
  simple(716202, a, 0, 4);
  simple(716202, a, 1, 4, kTaskName);
  simple(716202, a, 1, -304, 0, 80);
  simple(716202, a, 1, 0);
  simple(716202, a, 1, 13);
  simple(716202, b, 1, 0);
  simple(716204, b, 0, -303, 0, 24);
  CHECK(!eventlink_signal(a) && !eventlink_signal(a));
  CHECK(!eventlink_wait(b, count, false, 0, nullptr) && count == 2);
  uint64_t args[]{a, 0, 123, 0, 1, 1};
  auto r = trap::eventlink_wait_until(nullptr, args, true);
  CHECK(!r.err && r.v0 == (49ull << 56) && event_port(b)->kobj_data == 3);
  args[3] = 0;
  args[4] = 0;
  args[1] = UINT64_MAX;
  r = trap::eventlink_wait_until(nullptr, args, false);
  CHECK(!r.err && r.v0 == 0x04ffffffffffffffull);
  args[1] = 0;
  args[2] = commpage::absolute_time() + 48000;
  args[3] = 1;
  const auto start = SendWait::now();
  r = trap::eventlink_wait_until(nullptr, args, false);
  CHECK(!r.err && r.v0 == (49ull << 56) && SendWait::now() - start >= 1500000);
  CHECK(!eventlink_signal(b));
  args[2] = 1;
  CHECK(trap::eventlink_wait_until(nullptr, args, false).v0 == 1);
  count = 1;
  auto* original = event_port(a);
  uint64_t result = 0;
  std::thread waiting([&] { result = eventlink_wait(a, count, false, -1, nullptr); });
  parked(*original);
  uint64_t other = 1;
  CHECK(eventlink_wait(a, other, true, 0, nullptr) == 4 && event_port(b)->kobj_data == 3);
  simple(716203, a, 0, 0);
  simple(716202, a, 1, 0);
  waiting.join();
  CHECK(result == 37 && !original->waiters.load());
  ThreadHost retiring{};
  std::thread old([&] { result = eventlink_wait(a, count, true, -1, &retiring); });
  parked(*original);
  retire_mach_wait(retiring);
  old.join();
  CHECK(result == 37 && event_port(b)->kobj_data == 4 && !retiring.mach_wait_word);
  CHECK(eventlink_wait(a, count, false, 0, nullptr) == 49 && count == 1);
  simple(716203, a, 0, 0);
  ThreadHost owner{}, stranger{};
  const auto thread = thread_port_create(owner.thread_key);
  simple(716202, a, 0, 0, thread);
  CHECK(eventlink_wait(a, count, false, 0, &stranger) == 4);
  CHECK(eventlink_wait(a, count, false, 0, &owner) == 49);
  thread_port_destroy(owner.thread_key, thread);
  CHECK(eventlink_wait(a, count, false, 0, &owner) == 4);
  simple(716203, a, 0, 0);
  simple(716202, a, 1, 0);
  CHECK(!port_insert_right(b, b, 19));
  std::thread ended([&] { result = eventlink_wait(a, count, false, -1, nullptr); });
  parked(*original);
  simple(716201, b, 0, 0);
  ended.join();
  CHECK(result == 37 && eventlink_signal(a) == 37 && eventlink_signal(b) == 37);
  CHECK(entry(b)->send_urefs == 1);
  CHECK(!port_deallocate(a) && !port_deallocate(b));

  // Keep the IPC lock through two signals, and separately through
  // destruction and reuse of the exact endpoint slot and local name.
  auto [sender, receiver] = pair();
  simple(716202, receiver, 1, 0);
  const auto index = entry(receiver)->port;
  auto& p = g->ports[index];
  count = 0;
  std::thread burst([&] { result = eventlink_wait(receiver, count, false, -1, nullptr); });
  parked(p);
  {
    IpcHold h;
    post_token(p);
    post_token(p);
  }
  burst.join();
  CHECK(result == 0 && count == 1);
  CHECK(!eventlink_wait(receiver, count, false, 0, nullptr) && count == 2);
  count = 9;
  std::thread stale([&] { result = eventlink_wait(receiver, count, false, -1, nullptr); });
  parked(p);
  {
    IpcHold h;
    kill_port(index);
    free_name(receiver);
    const auto tail = (g->port_free_tail - 1) & (kMaxPorts - 1);
    CHECK(g->port_hi == index + 1 && !p.used && g->port_free_q[tail] == index);
    g->port_free_tail = tail;
    g->port_hi = index;
    g->tasks[g_task].name_next = index_of(receiver);
    CHECK(try_alloc_port(Kind::kKobj) == index);
    p.kobj = mig::Kobj::kSemaphore;
    p.kobj_data = 10;
    p.srights = 1;
    owner_link(g_task, index);
    CHECK(insert(index, R_SEND) == receiver);
  }
  stale.join();
  CHECK(result == 37 && count == 2 && !p.waiters.load() && p.kobj_data == 10);
  CHECK(eventlink_signal(sender) == 37 && !port_deallocate(sender));
  CHECK(!semaphore_destroy(receiver));

  for (int round = 0; round < 16; ++round) {
    auto [left, right] = pair();
    simple(716202, left, 1, 0);
    simple(716202, right, 1, 0);
    const int child = task_create_for_spawn(610+round, g_task);
    CHECK(child >= 0);
    uint32_t remote;
    {
      IpcHold h;
      auto id = entry(right)->port;
      ++g->ports[id].srights;
      remote = insert_in(child, id, R_SEND);
    }
    CHECK(!port_deallocate(right));
    const pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
      shm::reset_after_fork();
      become_task(child);
      uint64_t n = 0;
      _exit(eventlink_wait(remote, n, false, 1000000000, nullptr) || n != 1 || eventlink_signal(remote) ? 1 : 0);
    }
    uint64_t n = 0;
    CHECK(!eventlink_wait(left, n, true, 1000000000, nullptr) && n == 1);
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && !status);
    task_destroy(child, 610+round);
    CHECK(eventlink_signal(left) == 37 && !port_deallocate(left));
  }
  CHECK(!port_destruct(reply, 0, 0));
  std::printf("PASS Mach eventlinks, 16 fork handoffs, 32 cancelled replies, explicit threads, exec, disassociation and IPC port bytes %zu\n", sizeof(Port));
}

void mach_statistics() {
  using namespace ipc;
  const int parent=g_task;
  const int child=task_create_for_spawn(451,parent);
  CHECK(child>=0);
  g_task=child;
  const auto reply=port();
  Buffer wire{};
  const auto lo=vm::g_heap_start,hi=vm::g_heap_end;
  vm::g_heap_start=address(wire);
  vm::g_heap_end=address(wire)+sizeof wire;
  const auto uid=proc::cred().euid;
  proc::cred().euid=501;
  trap::Ctx ctx{};
  constexpr uint32_t bits=19u|(21u<<8);
  auto send=[&](uint32_t id,uint32_t remote,uint32_t to,uint32_t bytes,uint32_t flags) {
    MsgArgs a{1,flags,bytes,remote,to,0,id,address(wire)};
    return mach_msg(ctx,a);
  };
  auto call=[&](uint32_t id,uint32_t remote,uint32_t bytes,uint32_t arg,uint32_t size,
                int32_t kr=0,uint32_t extra=0) {
    wire[7]=1;
    wire[8]=arg;
    CHECK(!send(id,remote,reply,bytes,bits|extra));
    const Read r(reply);
    CHECK(!r.result && !r.event.more && r.event.size==size && r.buf[0]==(18u<<8) &&
          r.buf[1]==size && r.buf[3]==reply && r.buf[5]==id+100 && !r.buf[6] &&
          r.buf[7]==1 && int32_t(r.buf[8])==kr && !r.buf[size/4] && r.buf[size/4+1]==8 &&
          r.buf[size/4+2]==kCanary);
    return r.buf;
  };
  auto space=[&](uint32_t task,uint32_t capacity,uint32_t in_use) {
    const auto out=call(3235,task,24,0,60);
    CHECK(!out[9] && out[10]==capacity && !out[11] && out[12]==in_use && !out[13] && !out[14]);
  };
  auto type=[&](uint32_t name,uint32_t expected) {
    const auto wide=call(3230,kTaskName,36,name,48);
    const auto old=call(3225,kTaskName,36,name,44);
    CHECK(wide[9]==expected && !wide[10] && !wide[11] && old[9]==expected && !old[10]);
  };
  space(kTaskName,64,5);
  std::array<uint32_t,520> dead{};
  for (auto& name:dead) name=port(4);
  const auto capacity=index_of(dead.back())+1;
  CHECK(capacity>NameTable::common);
  space(kTaskName,capacity,525);
  type(dead.back(),0);
  for (unsigned i=0;i<dead.size();i+=2) CHECK(!port_deallocate(dead[i]));
  space(kTaskName,capacity,265);
  call(3230,kTaskName,36,dead[0],36,15);
  for (unsigned i=1;i<dead.size();i+=2) CHECK(!port_deallocate(dead[i]));
  space(kTaskName,capacity,5);
  g->tasks[g_task].name_next=index_of(dead.back());
  const auto sem=semaphore_create(0);
  CHECK(sem==dead.back());
  type(sem,27);
  type(reply,0);
  type(port(3),0);
  type(kTaskName,2);
  type(kHostName,3);
  type(kHostPrivName,4);
  type(kClockName,25);
  type(kobject_port(mig::Kobj::kIoMain,0),29);
  type(kobject_port(mig::Kobj::kVoucher,501),39);
  type(kobject_port(mig::Kobj::kTaskIdentityToken,g->tasks[child].identity),50);
  const auto stats=kobject_port(mig::Kobj::kTaskStats,child);
  uint32_t limited=0;
  CHECK(!task_identity_token_get_task_port(g->tasks[child].identity,3,&limited));
  type(limited,37);
  for (auto dest:{stats,limited,kHostName}) {
    call(3235,dest,24,0,36,-303);
    call(3230,dest,36,kTaskName,36,-303);
  }
  call(3235,kTaskName,32,0,36,-304);
  call(3235,kTaskName,24,0,36,-304,0x80000000u);
  call(3230,kTaskName,32,0,36,-304);
  call(3225,kTaskName,40,0,36,-304);
  call(3225,kTaskName,36,kDead,36,15);
  CHECK(send(3235,kTaskName,kHostName,24,bits)==MACH_SEND_INVALID_REPLY);
  CHECK(send(3235,kTaskName,reply,24,17u|(21u<<8))==MACH_SEND_INVALID_DEST);
  CHECK(!send(3235,kTaskName,0,24,bits));
  Read(reply).empty();

  const auto peer=task_create_for_spawn(452,child);
  CHECK(peer>=0);
  const auto control=task_port_name(peer);
  auto ring=[&](uint32_t dest,uint64_t addr,uint64_t bytes) {
    const auto out=call(4828,dest,24,0,52);
    uint64_t actual[2]{};
    memcpy(actual,&out[9],sizeof actual);
    CHECK(actual[0]==addr && actual[1]==bytes);
  };
  constexpr uint64_t ring_addr=0x1212344000ull, ring_size=32768;
  ring(kTaskName,0,0);
  for (auto dest:{stats,limited,kHostName}) call(4828,dest,24,0,36,-303);
  call(4828,kTaskName,28,0,36,-304);
  call(4828,kTaskName,24,0,36,-304,0x80000000u);
  CHECK(send(4828,kTaskName,reply,24,17u|(21u<<8))==MACH_SEND_INVALID_DEST);
  g_task=peer;
  reclaim::state={ring_addr,ring_size,1016,2040};
  publish_reclaim_buffer(451);
  CHECK(!g->tasks[peer].reclaim_addr && !g->tasks[peer].reclaim_size);
  publish_reclaim_buffer(452);
  CHECK(g->tasks[peer].reclaim_addr==ring_addr && g->tasks[peer].reclaim_size==ring_size);
  g_task=child;
  publish_reclaim_buffer(451);
  ring(kTaskName,ring_addr,ring_size);
  reclaim::reset();
  publish_reclaim_buffer(451);
  call(4828,control,24,0,36,16);
  call(3235,control,24,0,36,4);
  proc::cred().euid=0;
  ring(control,ring_addr,ring_size);
  ring(kTaskName,0,0);
  g_task=peer;
  reclaim::reset();
  publish_reclaim_buffer(452);
  g_task=child;
  ring(control,0,0);
  space(control,64,4);
  call(3230,control,36,kTaskName,36,4);
  call(3235,limited,24,0,36,-303);
  proc::cred().euid=501;

  auto& service=g->ports[g->processor_set_port];
  CHECK(!service.srights);
  auto get_set=[&](uint32_t host) {
    CHECK(!send(419,host,reply,24,bits));
    CHECK(Read(reply,48).result==MACH_RCV_TOO_LARGE);
    const Read r(reply);
    CHECK(!r.result && r.event.size==56 && !r.event.more && r.buf[0]==(0x80000000u|(18u<<8)) &&
          r.buf[5]==519 && r.buf[6]==1 && r.buf[9]==((2u<<24)|(17u<<16)) &&
          r.buf[10]==1 && !r.buf[11] && r.buf[12]==1 && r.buf[13]==1);
    auto* array=ool_pointer(r.buf.data()+7);
    CHECK(array && entry(array[0]) && entry(array[0])->port==g->processor_set_port);
    const auto name=array[0];
    std::free(array);
    return name;
  };
  for (int i=0;i<64;++i) {
    const auto cancel=port();
    CHECK(!send(419,kHostName,cancel,24,bits) && service.srights==1);
    CHECK(!port_destruct(cancel,0,0) && !service.srights);
  }
  vm::fail_map=vm::maps+1;
  CHECK(!send(419,kHostName,reply,24,bits) && Read(reply).result==0x1000500cu && !service.srights);
  vm::fail_map=0;
  const auto processor=get_set(kHostName);
  CHECK(get_set(kHostPrivName)==processor && service.srights==2 && !port_deallocate(processor));
  auto counts=[&](uint32_t tasks,uint32_t threads) {
    wire[9]=4;
    const auto out=call(4000,processor,40,4,56);
    CHECK(out[9]==4 && out[10]==tasks && out[11]==threads && !out[12] && !out[13]);
  };
  counts(3,0);
  uint64_t key{},other{};
  const auto thread=thread_port_create(key);
  type(thread,1);
  g_task=peer;
  CHECK(thread_port_create(other));
  g_task=child;
  counts(3,2);
  thread_port_destroy(key,thread);
  counts(3,1);
  const auto memory=kobject_port(mig::Kobj::kMemEntry,99);
  const auto personal=kobject_port(mig::Kobj::kTaskIdentityToken,g->tasks[child].identity);
  uint32_t foreign=0;
  CHECK(!task_create_identity_token(peer,&foreign));
  const auto rights=[&](uint32_t owner) { return memory_ownership_rights(memory,99,owner); };
  CHECK(rights(kTaskName).owner==MemoryOwner::Self && rights(personal).owner==MemoryOwner::Self);
  CHECK(rights(0).owner==MemoryOwner::None && rights(kHostName).owner==MemoryOwner::None);
  CHECK(rights(control).owner==MemoryOwner::Other && rights(foreign).owner==MemoryOwner::Other);
  CHECK(rights(personal).ledger==memobj::Ledger::Tagged);
  CHECK(memory_ownership_rights(memory,98,personal).ledger==memobj::Ledger::None);
  CHECK(memory_ownership_rights(kHostName,99,personal).ledger==memobj::Ledger::None);
  task_destroy(peer,452);
  counts(2,0);
  type(control,0);
  const auto replacement=task_create_for_spawn(453,child);
  CHECK(replacement==peer && send(3235,control,reply,24,bits)==MACH_SEND_INVALID_DEST);
  CHECK(send(4828,control,reply,24,bits)==MACH_SEND_INVALID_DEST);
  CHECK(!g->tasks[replacement].reclaim_addr && !g->tasks[replacement].reclaim_size);
  std::puts("PASS reclaim query 4828, task rights, exec reset and slot reuse");
  CHECK(rights(control).owner==MemoryOwner::Invalid && rights(foreign).owner==MemoryOwner::Invalid);
  CHECK(!port_deallocate(memory) && rights(0).ledger==memobj::Ledger::None);
  CHECK(!port_deallocate(personal) && !port_deallocate(foreign));
  std::puts("PASS memory ownership IPC rights, task token generation and destination release");
  task_destroy(replacement,453);
  call(419,kHostName,28,0,36,4);
  call(419,kTaskName,24,0,36,4);
  call(4000,kHostName,40,4,36,4);
  call(4000,processor,40,1,36,4);
  wire[9]=3;
  call(4000,processor,40,4,36,4);
  call(4000,processor,36,4,36,-304);
  call(4000,processor,40,4,36,-304,0x80000000u);
  call(3205,processor,36,reply,36,-303);
  CHECK(!port_deallocate(processor) && !entry(processor) && !service.srights && service.alive);
  CHECK(get_set(kHostName) && service.srights==1);
  g_task=parent;
  task_destroy(child,451);
  CHECK(!service.srights && service.alive);
  vm::g_heap_start=lo;
  vm::g_heap_end=hi;
  proc::cred().euid=uid;
  puts("PASS Mach statistics, 520 split names, 32/64-bit types, task isolation, live processor set, 64 cancelled replies and failed copyout");
}

void clock_services() {
  using namespace ipc;
  trap::Ctx ctx{};
  const auto reply=port();
  const int owner=g_task;
  const auto calendar_port=g->calendar_clock_port;
  auto& calendar=g->ports[calendar_port];
  const auto system_refs=g->ports[g->clock_port].srights;
  auto request=[&](uint32_t msg, uint32_t remote, uint32_t dest, uint32_t arg, uint32_t bytes) {
    Buffer wire{};
    wire[7]=1; wire[8]=arg;
    const auto lo=vm::g_heap_start, hi=vm::g_heap_end;
    vm::g_heap_start=address(wire);
    vm::g_heap_end=address(wire)+sizeof wire;
    MsgArgs m{1,19u|(21u<<8),bytes,remote,dest,0,msg,address(wire)};
    CHECK(!mach_msg(ctx,m));
    vm::g_heap_start=lo;
    vm::g_heap_end=hi;
  };
  auto get=[&](unsigned which, uint32_t host=kHostName) {
    request(206,host,reply,which,36);
    const Read r(reply);
    CHECK(!r.result && !r.event.more && r.buf[1]==40 && r.buf[5]==306 &&
          r.buf[6]==1 && r.buf[7] && r.buf[7]!=kDead && r.buf[9]==(17u<<16));
    return r.buf[7];
  };
  auto time_value=[](clockid_t id) {
    timespec ts{};
    CHECK(!clock_gettime(id,&ts));
    return uint64_t(ts.tv_sec)*1000000000u+ts.tv_nsec;
  };
  auto verify=[&](uint32_t name, clockid_t id) {
    const auto before=time_value(id);
    request(1000,name,reply,0,24);
    const Read r(reply);
    const auto after=time_value(id);
    CHECK(!r.result && !r.event.more && r.buf[1]==44 && r.buf[5]==1100 &&
          r.buf[7]==1 && !r.buf[8] && r.buf[10]<1000000000u);
    const auto value=uint64_t(r.buf[9])*1000000000u+r.buf[10];
    CHECK(before<=value && value<=after);
  };
  auto error=[&](unsigned msg, unsigned remote, unsigned arg, unsigned size, int kr) {
    request(msg,remote,reply,arg,size);
    const Read r(reply);
    CHECK(!r.result && !r.event.more && r.buf[1]==36 && r.buf[5]==msg+100 &&
          !(r.buf[0]>>31) && int32_t(r.buf[8])==kr);
  };
  CHECK(!calendar.srights && calendar.alive);
  CHECK(get(0)==kClockName && g->ports[g->clock_port].srights==system_refs+1);
  verify(kClockName,CLOCK_MONOTONIC);
  CHECK(!port_deallocate(kClockName) && !port_deallocate(kClockName));
  CHECK(g->ports[g->clock_port].srights==system_refs && entry(kClockName));
  const auto wall=get(1);
  CHECK(wall!=kClockName && get(1,kHostPrivName)==wall && calendar.srights==2);
  CHECK(entry(wall)->send_urefs==2);
  verify(wall,CLOCK_REALTIME);
  error(206,kHostName,UINT32_MAX,36,4);
  error(206,kHostName,2,36,4);
  error(206,kTaskName,1,36,4);
  error(206,kHostName,0,32,-304);
  error(1000,kHostName,0,24,4);
  error(1000,wall,0,36,-304);
  CHECK(!port_deallocate(wall) && !port_deallocate(wall));
  CHECK(!entry(wall) && calendar.alive && !calendar.srights);
  for (int i=0;i<64;++i) {
    const auto dest=port();
    request(206,kHostName,dest,1,36);
    CHECK(calendar.srights==1 && !rev(owner)[calendar_port]);
    CHECK(!port_destruct(dest,0,0) && !calendar.srights);
  }
  const int child=task_create_for_spawn(404,owner);
  CHECK(child>=0);
  g_task=child;
  // Use a child-local reply name, even if the parent's name is absent.
  const auto other=port();
  request(206,kHostName,other,1,36);
  Read response(other);
  CHECK(!response.result && response.buf[5]==306 && response.buf[7]!=kClockName);
  CHECK(entry(response.buf[7])->port==calendar_port && calendar.srights==1);
  g_task=owner;
  CHECK(!rev(owner)[calendar_port]);
  task_destroy(child,404);
  CHECK(calendar.alive && !calendar.srights && g->ports[g->clock_port].srights==system_refs);
  const auto renewed=get(1);
  verify(renewed,CLOCK_REALTIME);
  CHECK(!port_mod_refs(renewed,0,-1) && !entry(renewed) && !calendar.srights);
  CHECK(!port_destruct(reply,0,0));
  std::puts("PASS Mach clocks, system uptime, calendar wall time, invalid services, task teardown and 64 cancelled replies");
}

void queue_limit_baseline() {
  using namespace ipc;
  trap::Ctx ctx{};
  Buffer wire{};
  const auto p=port();
  CHECK(!port_insert_right(p,p,20));
  const int32_t limit=3;
  CHECK(!port_set_attributes(p,1,&limit,1));
  MsgArgs msg{1|0x10,19,24,p,0,0,800,address(wire)};
  unsigned sent=0, timeouts=0;
  for (unsigned i=0;i<1024;++i) {
    const auto kr=mach_msg(ctx,msg);
    if (!kr) ++sent;
    else if (kr==MACH_SEND_TIMED_OUT) ++timeouts;
    else CHECK(false);
  }
  const auto& queue=g->ports[entry(p)->port];
  std::printf("Mach queue limit=3 sent=%u timed_out=%u pending=%u\n",sent,timeouts,queue.count);
  std::fflush(stdout);
  CHECK(!port_destruct(p,-1,0));
  CHECK(sent==3 && timeouts==1021);
}

void exec_waits() {
  using namespace ipc;
  const auto full=port(), empty=port(), sem=semaphore_create(0);
  CHECK(!port_insert_right(full,full,20));
  const int32_t limit=1;
  CHECK(!port_set_attributes(full,1,&limit,1));
  send_message(full,901);
  auto& outgoing=g->ports[entry(full)->port];
  auto& incoming=g->ports[entry(empty)->port];
  auto& signal=g->ports[entry(sem)->port];
  ThreadHost th[3]{};
  std::atomic<unsigned> done{};
  uint64_t result[3]{};
  Buffer body{}, output{};
  MsgArgs send{1,17,24,full,0,0,902,address(body)};
  MsgArgs recv{kRecv,0,0,0,0,0,0,address(output),sizeof(output),empty};
  std::thread sender([&]{
    trap::Ctx ctx{nullptr,&th[0]};
    result[0]=mach_msg(ctx,send);
    ++done;
  });
  std::thread receiver([&]{
    trap::Ctx ctx{nullptr,&th[1]};
    result[1]=mach_msg(ctx,recv);
    ++done;
  });
  std::thread waiter([&]{
    result[2]=semaphore_wait(sem,-1,&th[2]);
    ++done;
  });
  const auto until=SendWait::now()+2000000000;
  while (!outgoing.send_waiters.load() || !incoming.waiters.load() || !signal.waiters.load()) {
    CHECK(SendWait::now()<until);
    std::this_thread::yield();
  }
  for (auto& old:th) retire_mach_wait(old);
  thread_ports_exec();
  const auto end=SendWait::now()+500000000;
  while (done!=3 && SendWait::now()<end) std::this_thread::yield();
  std::printf("exec released %u/3 Mach waiters before any producer activity\n",done.load());
  std::fflush(stdout);
  CHECK(done==3);
  sender.join(); receiver.join(); waiter.join();
  CHECK(result[0]==MACH_SEND_INTERRUPTED && result[1]==MACH_RCV_INTERRUPTED && result[2]==14);
  CHECK(!outgoing.send_waiters.load() && !incoming.waiters.load() && !signal.waiters.load());
  CHECK(entry(full)->send_urefs==1 && Read(full).buf[5]==901);
  send_message(empty,903);
  CHECK(!semaphore_signal(sem,false));
  for (auto& old:th) {
    trap::Ctx ctx{nullptr,&old};
    CHECK(mach_msg(ctx,send)==MACH_SEND_INTERRUPTED && mach_msg(ctx,recv)==MACH_RCV_INTERRUPTED);
    CHECK(semaphore_wait(sem,0,&old)==14);
  }
  CHECK(!semaphore_wait(sem,0) && semaphore_wait(sem,0)==49);
  CHECK(Read(empty).buf[5]==903 && !outgoing.count && entry(full)->send_urefs==1);
  CHECK(!port_destruct(full,-1,0) && !port_destruct(empty,0,0) && !semaphore_destroy(sem));
  std::puts("PASS exec cancellation, no stolen rights, messages or semaphore tokens");
}

void semaphore_lifetime() {
  using namespace ipc;
  const auto s=semaphore_create(0), t=semaphore_create(1), plain=port();
  CHECK(semaphore_wait(plain,0,nullptr,s)==17 && semaphore_wait(s,0)==49);
  CHECK(semaphore_wait(t,0,nullptr,0)==15 && semaphore_wait(t,0)==0);
  CHECK(semaphore_wait(plain,0,nullptr,kTaskName)==20);
  CHECK(!port_insert_right(plain,plain,20) && semaphore_signal(plain,false)==20);
  CHECK(!port_destruct(plain,-1,0));
  CHECK(semaphore_wait(s,0,nullptr,s)==49 && !semaphore_wait(s,0));
  CHECK(!semaphore_wait(s,1000000,nullptr,s) && semaphore_wait(s,0)==49);
  CHECK(semaphore_wait(t,0,nullptr,s)==49 && !semaphore_wait(s,0));
  auto await=[](Port& p, uint32_t n) {
    const auto end=SendWait::now()+2000000000;
    while (p.waiters.load()!=n) {
      CHECK(SendWait::now()<end);
      std::this_thread::yield();
    }
  };
  auto& shared=g->ports[entry(s)->port];
  std::atomic<unsigned> completed{};
  ThreadHost old{};
  std::thread idle([&] {
    CHECK(semaphore_wait(s,-1,&old)==14);
    ++completed;
  });
  std::thread peer([&] {
    CHECK(!semaphore_wait(s,-1,nullptr,t));
    ++completed;
  });
  await(shared,2);
  CHECK(!semaphore_wait(t,0));
  retire_mach_wait(old);
  idle.join();
  await(shared,1);
  CHECK(completed==1 && semaphore_wait(t,0)==49);
  CHECK(!semaphore_signal(s,false));
  peer.join();
  CHECK(completed==2 && semaphore_wait(s,0)==49 && semaphore_wait(t,0)==49);
  CHECK(!semaphore_destroy(s) && !semaphore_destroy(t));
  for (int mode=0;mode<4;++mode) {
    const auto name=semaphore_create(0);
    const auto index=entry(name)->port;
    auto& p=g->ports[index];
    uint64_t result=99;
    std::thread w([&] { result=semaphore_wait(name,-1); });
    await(p,1);
    {
      IpcHold h;
      // Force destruction before the awakened thread can take the lock.
      if (mode==1) post_token(p);
      if (mode==2) { ++p.seqno; wake(index); }
      kill_port(index);
      free_name(name);
      if (mode==3) {
        const auto tail=(g->port_free_tail-1)&(kMaxPorts-1);
        CHECK(g->port_hi==index+1 && !p.used && g->port_free_q[tail]==index);
        g->port_free_tail=tail;
        g->port_hi=index;
        g->tasks[g_task].name_next=index_of(name);
        CHECK(try_alloc_port(Kind::kKobj)==index);
        p.kobj=mig::Kobj::kSemaphore;
        p.kobj_data=p.srights=1;
        owner_link(g_task,index);
        CHECK(insert(index,R_SEND)==name);
      }
    }
    w.join();
    CHECK(result==(mode==1 || mode==2 ? 0 : 37) && !p.waiters.load());
    if (mode==3) CHECK(!semaphore_wait(name,0) && !semaphore_destroy(name));
  }
  const auto interrupted=semaphore_create(0);
  struct sigaction action{}, prior{};
  action.sa_handler=[](int){};
  sigemptyset(&action.sa_mask);
  CHECK(!sigaction(SIGUSR1,&action,&prior));
  std::atomic<bool> returned{};
  std::thread w([&] {
    CHECK(semaphore_wait(interrupted,2000000000)==14);
    returned=true;
  });
  await(g->ports[entry(interrupted)->port],1);
  while (!returned.load()) {
    pthread_kill(w.native_handle(),SIGUSR1);
    usleep(1000);
  }
  w.join();
  CHECK(!sigaction(SIGUSR1,&prior,nullptr) && !semaphore_destroy(interrupted));
  std::puts("PASS semaphore handoff, validation, paired self poll, concurrent retirement, signal before destroy, reuse and EINTR");
}

void pthread_cancellation() {
  using namespace ipc;
  namespace cancel = mac_cancel;
  const auto sem=semaphore_create(0);
  const auto& original=g->ports[entry(sem)->port];
  auto wait=[&](ThreadHost& th) {
    cancel::Point point(&th,cancel::condition);
    return semaphore_wait(sem,2000000000,&th);
  };
  auto ready=[](auto pred) {
    const auto until=SendWait::now()+1000000000;
    while (!pred()) {
      CHECK(SendWait::now()<until);
      std::this_thread::yield();
    }
  };
  ThreadHost disabled{};
  CHECK(!cancel::action(&disabled,0) && cancel::action(&disabled,2));
  cancel::mark(disabled);
  CHECK(!cancel::action(&disabled,0));
  CHECK(!cancel::interrupted_sleep(disabled,1000000));
  CHECK(cancel::action(&disabled,1));
  CHECK(!semaphore_signal(sem,false) && !wait(disabled)); // a ready token wins
  CHECK(wait(disabled)==14 && cancel::interrupted_sleep(disabled,1000000000));
  CHECK(cancel::action(&disabled,0) && !cancel::action(&disabled,0));
  cancel::mark(disabled);
  CHECK(!cancel::action(&disabled,0) && !cancel::interrupted_sleep(disabled,1000000));
  for (unsigned i=0;i<96;++i) {
    ThreadHost th{};
    std::thread target([&]{ CHECK(wait(th)==14); });
    // Race before entry, right before FUTEX_WAIT, and once asleep.
    if (i%3) ready([&]{ return original.waiters.load(); });
    if (i%3==2) usleep(500);
    cancel::mark(th);
    target.join();
    CHECK(!original.waiters.load() && !th.mach_wait_word && cancel::load(th)==cancel::pending);
    CHECK(cancel::action(&th,0));
  }
  ThreadHost cleanup{};
  std::thread noncancel([&]{ CHECK(!semaphore_wait(sem,2000000000,&cleanup)); });
  ready([&]{return original.waiters.load();});
  cancel::mark(cleanup);
  CHECK(!semaphore_signal(sem,false));
  noncancel.join();
  CHECK(!original.waiters.load() && wait(cleanup)==14 && cancel::action(&cleanup,0));
  for (unsigned i=0;i<32;++i) {
    ThreadHost th{};
    std::thread nap([&]{ CHECK(cancel::interrupted_sleep(th,2000000000)); });
    ready([&]{return cancel::load(th)&cancel::sleeping;});
    if (i&1) retire_mach_wait(th);
    else cancel::mark(th);
    nap.join();
    CHECK(!(cancel::load(th)&cancel::sleeping));
    CHECK(cancel::action(&th,0)==!(i&1));
  }
  CHECK(!semaphore_destroy(sem));
  std::puts("PASS pthread cancellation, 96 condition races, 32 timed sleeps, disabled, acknowledged, ready and nocancel paths");
}

void queue_management() {
  using namespace ipc;
  auto send=[](uint32_t name, uint32_t id, uint32_t disp=19,
               uint64_t options=0x10, uint32_t ms=0) {
    trap::Ctx ctx{};
    Buffer data{};
    MsgArgs m{1|options,disp,24,name,0,0,id,address(data),0,0,ms};
    return mach_msg(ctx,m);
  };
  auto status=[](uint32_t name, uint32_t limit, uint32_t queued) {
    uint32_t s[10]{}, n=10;
    const auto out=reinterpret_cast<uint64_t>(s), count=reinterpret_cast<uint64_t>(&n);
    CHECK(!port_get_attributes(name,2,out,count));
    CHECK(n==10 && s[3]==limit && s[4]==queued);
    n=1;
    CHECK(!port_get_attributes(name,1,out,count) && n==1 && s[0]==limit);
  };
  auto set=[](uint32_t p, int32_t limit) {
    CHECK(!port_set_attributes(p,1,&limit,1));
  };
  auto wait_for=[](Port& p, unsigned count) {
    const auto until=SendWait::now()+2000000000;
    while (p.send_waiters.load()!=count) {
      CHECK(SendWait::now()<until);
      std::this_thread::yield();
    }
  };
  const auto reply=port(), notice=port();
  status(reply,5,0);
  auto set_rpc=[&](uint32_t name, uint32_t limit, uint32_t count=1) {
    trap::Ctx ctx{};
    Buffer wire{};
    wire[7]=1; wire[8]=name; wire[9]=1; wire[10]=count; wire[11]=limit;
    const auto lo=vm::g_heap_start, hi=vm::g_heap_end;
    vm::g_heap_start=address(wire);
    vm::g_heap_end=address(wire)+sizeof wire;
    MsgArgs m{1,19u|(21u<<8),48,kTaskName,reply,0,3218,address(wire)};
    CHECK(!mach_msg(ctx,m));
    vm::g_heap_start=lo;
    vm::g_heap_end=hi;
    Read result(reply);
    CHECK(!result.result && result.buf[5]==3318 && result.buf[1]==36);
    return int32_t(result.buf[8]);
  };
  int kr=0;
  uint32_t opts[]={0x12,1025};
  const auto addr=reinterpret_cast<uint64_t>(opts);
  CHECK(!port_construct(1,0,&kr) && kr==1);
  CHECK(!port_construct(addr,0,&kr) && kr==18);
  opts[1]=1;
  const auto p=port_construct(addr,0,&kr);
  CHECK(p && !kr);
  auto& dest=g->ports[entry(p)->port];
  status(p,1,0);
  CHECK(set_rpc(p,1025)==18 && set_rpc(p,2,0)==-304 && set_rpc(p,2,11)==-304);
  CHECK(!send(p,201));
  status(p,1,1);
  uint32_t prev=0;
  auto subscribe=[&](uint32_t name, uint32_t sync) {
    CHECK(!port_request_notification(name,66,sync,notice,21,&prev) && !prev);
  };
  auto notified=[&](uint32_t name) {
    const Read delivery(notice);
    CHECK(!delivery.result && delivery.buf[5]==66 && delivery.buf[8]==name);
    Read(notice).empty();
  };
  subscribe(p,1);
  Read(notice).empty();
  // Full queues don't consume MOVE_SEND, its reply or its descriptors.
  const auto carried=port();
  CHECK(!port_insert_right(carried,carried,20));
  {
    trap::Ctx ctx{};
    Buffer data{};
    data[6]=1; data[7]=carried; data[9]=17u<<16;
    MsgArgs m{0x11,0x80000000u|17u|(17u<<8),40,p,carried,0,202,address(data)};
    CHECK(mach_msg(ctx,m)==MACH_SEND_TIMED_OUT);
    CHECK(entry(p)->send_urefs==1 && entry(carried)->send_urefs==1 && dest.count==1);
    m.send_size=36;
    CHECK(mach_msg(ctx,m)==MACH_SEND_INVALID_DATA);
    m.send_size=20;
    CHECK(mach_msg(ctx,m)==MACH_SEND_MSG_TOO_SMALL);
    m.send_size=UINT32_MAX;
    CHECK(mach_msg(ctx,m)==MACH_SEND_TOO_LARGE);
  }
  CHECK(!port_destruct(carried,-1,0));
  const auto before=SendWait::now();
  CHECK(send(p,203,19,0x10,25)==MACH_SEND_TIMED_OUT);
  CHECK(SendWait::now()-before>=24000000 && !dest.send_waiters.load());
  Read(notice).empty();
  CHECK(Read(p).buf[5]==201);
  notified(p);
  subscribe(p,0);
  CHECK(!send(p,204) && send(p,205,19,0x90)==MACH_SEND_TIMED_OUT);
  CHECK(send(p,206,19,0x90)==MACH_SEND_TIMED_OUT && dest.possible_armed==1);
  CHECK(!set_rpc(p,2));
  notified(p);
  status(p,2,1);
  CHECK(!send(p,207));
  subscribe(p,1);
  CHECK(!port_request_notification(p,66,0,0,18,&prev) && prev);
  CHECK(!port_deallocate(prev) && Read(notice).buf[5]==71 && !dest.possible_armed);
  set(p,0);
  CHECK(!send(p,208,21));
  status(p,0,3);
  for (auto id:{204u,207u,208u}) CHECK(Read(p).buf[5]==id);
  CHECK(send(p,209)==MACH_SEND_TIMED_OUT);
  Read(notice).empty();
  set(p,1);
  CHECK(!send(p,210));
  // Multiple blocked senders race for just one available slot.
  std::array<std::thread,8> threads;
  for (unsigned i=0;i<threads.size();++i)
    threads[i]=std::thread([&,i] { CHECK(!send(p,300+i,19,0)); });
  wait_for(dest,threads.size());
  CHECK(Read(p).buf[5]==210);
  unsigned mask=0;
  for (unsigned i=0;i<threads.size();++i) {
    const auto until=SendWait::now()+2000000000;
    while (!peek(p,nullptr,nullptr)) CHECK(SendWait::now()<until);
    status(p,1,1);
    const Read r(p);
    CHECK(!r.result && r.buf[5]>=300 && r.buf[5]<308);
    mask|=1u<<(r.buf[5]-300);
  }
  for (auto& thread:threads) thread.join();
  CHECK(mask==255 && !dest.send_waiters.load());
  status(p,1,0);
  for (int i=0;i<16;++i) {
    CHECK(!send(p,400));
    const int child=task_create_for_spawn(500+i,g_task);
    CHECK(child>=0);
    uint32_t child_name=0;
    {
      IpcHold h;
      ++dest.srights;
      child_name=insert_in(child,entry(p)->port,R_SEND);
    }
    const auto pid=fork();
    CHECK(pid>=0);
    if (!pid) {
      shm::reset_after_fork();
      become_task(child);
      _exit(send(child_name,401,19,0x10,4000) ? 1 : 0);
    }
    wait_for(dest,1);
    CHECK(Read(p).buf[5]==400);
    int result=0;
    CHECK(waitpid(pid,&result,0)==pid && WIFEXITED(result) && !WEXITSTATUS(result));
    task_destroy(child,500+i);
    CHECK(Read(p).buf[5]==401 && dest.srights==1 && !dest.send_waiters.load());
  }
  CHECK(!send(p,500));
  uint64_t result=0;
  // A signal caught in FUTEX_WAIT must not turn into an invalid right.
  struct sigaction action{}, old{};
  action.sa_handler=[](int) {};
  sigemptyset(&action.sa_mask);
  CHECK(!sigaction(SIGUSR1,&action,&old));
  std::atomic<bool> finished=false;
  std::thread interrupted([&] {
    result=send(p,504,19,0x10,3000);
    finished=true;
  });
  wait_for(dest,1);
  for (int i=0; i<100 && !finished; ++i) {
    pthread_kill(interrupted.native_handle(),SIGUSR1);
    usleep(1000);
  }
  interrupted.join();
  CHECK(!sigaction(SIGUSR1,&old,nullptr));
  CHECK(result==MACH_SEND_INTERRUPTED && !dest.send_waiters.load());
  std::thread dropped([&] { result=send(p,501,19,0x10,3000); });
  wait_for(dest,1);
  CHECK(!port_deallocate(p));
  dropped.join();
  CHECK(result==MACH_SEND_INVALID_DEST);
  CHECK(!port_insert_right(p,p,20));
  std::thread raised([&] { result=send(p,502,19,0x10,3000); });
  wait_for(dest,1);
  CHECK(!set_rpc(p,2));
  raised.join();
  CHECK(!result);
  status(p,2,2);
  std::thread died([&] { result=send(p,503,19,0x10,3000); });
  wait_for(dest,1);
  CHECK(!port_destruct(p,-1,0));
  died.join();
  CHECK(result==MACH_SEND_INVALID_DEST && !dest.send_waiters.load());
  // Recycle the destination slot and the name before releasing the lock.
  const auto expired=port();
  CHECK(!port_insert_right(expired,expired,20));
  set(expired,0);
  const auto index=entry(expired)->port;
  std::thread blocked([&] { result=send(expired,505,19,0x10,3000); });
  wait_for(g->ports[index],1);
  {
    IpcHold h;
    CHECK(!destroy_port_locked(g_task,expired));
    const auto tail=(g->port_free_tail-1)&(kMaxPorts-1);
    CHECK(g->port_hi==index+1 && !g->ports[index].used && g->port_free_q[tail]==index);
    g->port_free_tail=tail;
    g->port_hi=index;
    g->tasks[g_task].name_next=index_of(expired);
    CHECK(new_port_locked(Kind::kNormal,kr)==expired && !kr && entry(expired)->port==index);
    ++entry(expired)->send_urefs;
    ++g->ports[index].srights;
  }
  blocked.join();
  CHECK(result==MACH_SEND_INVALID_DEST && !g->ports[index].send_waiters.load());
  Read(expired).empty();
  CHECK(!port_destruct(expired,-1,0));
  CHECK(!port_destruct(reply,0,0) && !port_destruct(notice,0,0));
  std::puts("PASS Mach bounded queues, MIG 3218, timeout, delayed and cancelled notifications, eight racing senders, 16 forks and teardown");
}

void voucher_baseline() {
  using namespace ipc;
  trap::Ctx ctx{};
  const auto endpoint=port();
  const auto voucher=kobject_port(mig::Kobj::kVoucher,1000);
  Buffer wire{};
  MsgArgs m{1,20u|(19u<<16),24,endpoint,0,voucher,125,address(wire)};
  CHECK(!mach_msg(ctx,m));
  const Read received(endpoint,sizeof(Buffer),kRecv|0x800);
  CHECK(!received.result);
  std::printf("Mach voucher requested=%#x received=%#x disposition=%u\n",voucher,received.buf[4],
              (received.buf[0]>>16)&31);
  std::fflush(stdout);
  CHECK(received.buf[4]==voucher && ((received.buf[0]>>16)&31)==17);
  CHECK(!port_deallocate(voucher) && !port_deallocate(voucher) && !port_destruct(endpoint,0,0));
}

void voucher_lifetime() {
  using namespace ipc;
  trap::Ctx ctx{};
  ThreadHost host{};
  ctx.th=&host;
  const auto dest=port(), reply=port();
  const auto v=kobject_port(mig::Kobj::kVoucher,1000), id=entry(v)->port;
  auto count=[&](int n) { CHECK(g->ports[id].alive && g->ports[id].srights==n); };
  Buffer data{};
  const auto base=address(data), lo=vm::g_heap_start, hi=vm::g_heap_end;
  vm::g_heap_start=base;
  vm::g_heap_end=base+sizeof data;
  auto send=[&](uint32_t target,uint32_t voucher,uint32_t disp) {
    MsgArgs m{0x11,20u|(disp<<16),24,target,0,voucher,126,base};
    return mach_msg(ctx,m);
  };
  auto read=[](uint32_t target, bool take=true) {
    Read result(target,sizeof(Buffer),kRecv|(take ? 0x800u : 0));
    CHECK(!result.result && result.buf[5]==126);
    CHECK(((result.buf[0]>>16)&31)==(result.buf[4]?17u:0u));
    return result.buf[4];
  };
  CHECK(send(dest,kDead,19)==MACH_SEND_INVALID_VOUCHER);
  CHECK(send(dest,kHostName,19)==MACH_SEND_INVALID_VOUCHER);
  CHECK(send(dest,v,20)==MACH_SEND_INVALID_VOUCHER);
  CHECK(send(dest,v,18)==MACH_SEND_INVALID_VOUCHER);
  CHECK(!send(dest,v,0) && !read(dest));
  CHECK(!send(dest,0,19) && !read(dest));
  count(1);
  CHECK(!send(dest,v,19));
  count(2);
  CHECK(Read(dest,24).result==MACH_RCV_TOO_LARGE);
  count(2);
  CHECK(!read(dest,false));
  count(1);
  const int32_t zero=0, one=1;
  CHECK(!port_set_attributes(dest,1,&zero,1));
  CHECK(send(dest,v,17)==MACH_SEND_TIMED_OUT && entry(v));
  CHECK(!port_set_attributes(dest,1,&one,1));
  CHECK(!send(dest,v,17) && !entry(v));
  count(1);
  const auto renewed=read(dest);
  CHECK(renewed && entry(renewed)->port==id);
  for (unsigned i=0;i<64;++i) {
    const auto cancelled=port();
    CHECK(!send(cancelled,renewed,19));
    count(2);
    CHECK(!port_destruct(cancelled,0,0));
    count(1);
  }
  // An unrelated receiving task never assumes the sender's persona.
  const int owner=g_task, child=task_create_for_spawn(606,owner);
  CHECK(child>=0);
  g_task=child;
  const auto other=port();
  g_task=owner;
  uint32_t peer=0;
  {
    IpcHold h;
    const auto p=entry_in(child,other)->port;
    ++g->ports[p].srights;
    peer=insert(p,R_SEND);
  }
  for (auto own:{1000u,1001u,proc::kNoPersona}) {
    MsgArgs m{1,19u|(19u<<16),24,peer,0,renewed,126,base};
    CHECK(!mach_msg(ctx,m));
    count(2);
    g_task=child;
    proc::own_persona=own;
    const auto received=read(other);
    if (own==proc::kNoPersona) CHECK(!received);
    else {
      uint64_t persona=0;
      CHECK(received && kobject_of(received,&persona,true)==mig::Kobj::kVoucher && persona==own);
      CHECK((entry(received)->port==id)==(own==1000));
      CHECK(!port_deallocate(received));
    }
    g_task=owner;
    proc::own_persona=1000;
    count(1);
  }
  task_destroy(child,606);
  CHECK(!port_deallocate(peer));
  // A MOVE to a kernel destination is balanced even if the reply is dropped.
  const auto moved=kobject_port(mig::Kobj::kVoucher,1000);
  const auto gone=entry(moved)->port;
  MsgArgs kernel{1,19u|(17u<<16),24,kClockName,0,moved,1000,base};
  CHECK(!mach_msg(ctx,kernel) && !entry(moved) && !g->ports[gone].used);

  uint64_t key=0, second_key=0;
  const auto thread=thread_port_create(key), second=thread_port_create(second_key);
  host.thread_key=key;
  auto rpc=[&](uint32_t op,uint32_t target,uint32_t value,uint32_t disp,uint32_t response) {
    data.fill(0);
    const bool query=op==3625;
    if (query) data[7]=1;
    else {
      data[6]=op==3626?1:2;
      data[7]=value;
      data[9]=disp<<16;
      if (op==3627) data[12]=19u<<16;
    }
    MsgArgs m{1,19u|(21u<<8)|(query ? 0 : 0x80000000u),query?36u:op==3626?40u:52u,
              target,response,0,op,base};
    CHECK(!mach_msg(ctx,m));
  };
  auto set=[&](uint32_t target,uint32_t value,uint32_t disp=19) {
    rpc(3626,target,value,disp,reply);
    Read r(reply);
    CHECK(!r.result && r.buf[1]==36 && r.buf[5]==3726);
    return r.buf[8];
  };
  auto get=[&] {
    rpc(3625,thread,0,0,reply);
    Read r(reply);
    CHECK(!r.result && r.buf[1]==40 && r.buf[5]==3725 && r.buf[6]==1 && r.buf[9]==17u<<16);
    return r.buf[7];
  };
  CHECK(!get() && set(second,renewed)==4 && set(thread,renewed,18)==17);
  const auto foreign=kobject_port(mig::Kobj::kVoucher,1001);
  CHECK(set(thread,foreign)==4 && !port_deallocate(foreign));
  count(1);
  CHECK(!set(thread,renewed));
  count(2);
  CHECK(get()==renewed && !port_deallocate(renewed));
  count(2);
  const auto cancelled=port();
  rpc(3625,thread,0,0,cancelled);
  count(3);
  CHECK(!port_destruct(cancelled,0,0));
  count(2);
  rpc(3627,thread,renewed,19,reply);
  CHECK(Read(reply).buf[8]==46);
  count(2);
  clear_worker_voucher(key^(1ull<<32));
  count(2);
  clear_worker_voucher(key);
  clear_worker_voucher(key);
  CHECK(!get());
  count(1);
  CHECK(!set(thread,renewed,17) && !entry(renewed));
  count(1);
  const auto retained=get();
  CHECK(retained && !port_deallocate(retained));
  count(1);
  thread_port_destroy(key,thread);
  CHECK(!g->ports[id].used);
  thread_port_destroy(second_key,second);
  CHECK(!port_destruct(dest,0,0) && !port_destruct(reply,0,0));
  vm::g_heap_start=lo;
  vm::g_heap_end=hi;
  std::puts("PASS voucher delivery, timeout, cancellation, receiver isolation, thread MIG 3625-3627, reuse and retirement");
}

void exception_ports() {
  using namespace ipc;
  trap::Ctx ctx{};
  const auto reply=port(), first=port(), second=port();
  CHECK(!port_insert_right(first,first,20) && !port_insert_right(second,second,20));
  uint64_t key=0;
  const auto thread=thread_port_create(key);
  CHECK(thread && key);
  std::array<uint32_t,192> wire{};
  const auto base=reinterpret_cast<uint64_t>(wire.data());
  const auto saved_lo=vm::g_heap_start, saved_hi=vm::g_heap_end;
  vm::g_heap_start=base;
  vm::g_heap_end=base+sizeof wire;
  auto send=[&](uint32_t op, uint32_t remote, uint32_t mask, uint32_t name,
                uint32_t behavior, uint32_t dest, uint32_t disp=19) {
    wire.fill(0);
    const bool update=op!=415 && op!=3414 && op!=3614;
    if (update) {
      wire[6]=1; wire[7]=name; wire[9]=disp<<16; wire[11]=1;
      wire[12]=mask; wire[13]=behavior; wire[14]=6;
    } else { wire[7]=1; wire[8]=mask; }
    MsgArgs a{1,19u | (21u<<8) | (update ? 0x80000000u : 0),update?60u:36u,
              remote,dest,0,op,base};
    return mach_msg(ctx,a);
  };
  auto take=[&](uint32_t op, int kr, int count=-1) {
    wire.fill(kCanary);
    PortEvent event{};
    CHECK(!receive_into(reply,kRecv,base,sizeof wire,event) && !event.more);
    CHECK(wire[5]==op+100 && wire[3]==reply);
    if (count<0) {
      CHECK(wire[1]==36 && int32_t(wire[8])==kr);
    } else {
      CHECK((wire[0]>>31) && wire[1]==424u+12*count && wire[6]==32);
      CHECK(!wire[103] && wire[104]==1 && wire[105]==unsigned(count));
      for (int n=count;n<32;++n) CHECK(wire[7+n*3]==0);
    }
  };
  auto refs=[](uint32_t name, int sends, unsigned refs=1) {
    IpcHold h;
    const auto* e=entry(name);
    CHECK(e && e->send_urefs==refs && g->ports[e->port].srights==sends);
  };
  constexpr uint32_t behavior=0x80000003;
  CHECK(!send(3614,thread,6,0,0,reply)); take(3614,0,0);
  CHECK(!send(3613,thread,6,first,behavior,reply)); take(3613,0);
  refs(first,3);
  CHECK(!send(3614,thread,6,0,0,reply)); take(3614,0,1);
  CHECK(wire[7]==first && wire[9]==(17u<<16) && wire[106]==6 &&
        wire[107]==behavior && wire[108]==6);
  refs(first,4,2);
  CHECK(!port_deallocate(first));
  CHECK(!send(3615,thread,4,second,1,reply)); take(3615,0,1);
  CHECK(wire[7]==first && wire[106]==4 && wire[107]==behavior);
  CHECK(!port_deallocate(first));
  refs(first,2); refs(second,2);
  CHECK(!send(3614,thread,6,0,0,reply)); take(3614,0,2);
  CHECK(wire[7]==first && wire[10]==second && wire[106]==2 && wire[107]==4 &&
        wire[108]==behavior && wire[109]==1);
  CHECK(!port_deallocate(first) && !port_deallocate(second));
  CHECK(!send(3613,thread,1,second,1,reply)); take(3613,4);
  CHECK(!send(3613,thread,2,second,4,reply)); take(3613,4);
  CHECK(!send(3613,thread,2,second,1,reply,17)); take(3613,-304);
  CHECK(!send(3613,thread,2,reply,1,reply)); take(3613,17);
  CHECK(!send(3413,thread,2,first,1,reply)); take(3413,16);
  CHECK(!send(3613,kTaskName,2,first,1,reply)); take(3613,4);
  CHECK(send(3613,thread,2,second,1,kHostName)==MACH_SEND_INVALID_REPLY);
  const auto abandoned=port();
  CHECK(!send(3614,thread,6,0,0,abandoned));
  refs(first,3); refs(second,3);
  CHECK(!port_destruct(abandoned,0,0));
  refs(first,2); refs(second,2);
  // Receive real requests through Mach IPC on another thread. The caller
  // blocks on a private reply right, never while holding the IPC lock.
  auto request=[&](uint32_t op,uint32_t name,uint32_t handler,uint32_t mode,uint32_t flavor=6) {
    wire.fill(0);
    wire[6]=1; wire[7]=handler; wire[9]=19u<<16; wire[11]=1;
    wire[12]=2; wire[13]=mode; wire[14]=flavor;
    MsgArgs a{1,19u|(21u<<8)|0x80000000u,60,name,reply,0,op,base};
    CHECK(!mach_msg(ctx,a)); take(op,0);
  };
  struct SimCpu { uint64_t regs[31]{}, sp{}, pc{}, pstate{}; };
  SimCpu cpu{};
  cpu.pc=vm::kGuestLo+0x1000;
  cpu.sp=vm::kGuestLo+0x8000;
  cpu.pstate=0x10000100;
  auto state=mac_exception::capture(cpu);
  const auto fault=mac_exception::describe(SIGSEGV,SEGV_MAPERR,0x123456789,0,0);
  CHECK(fault.type==1 && fault.code[0]==1 && fault.code[1]==0x123456789);
  CHECK(!mac_exception::describe(SIGSEGV,0,0,0,0).type);
  CHECK(!mac_exception::describe(SIGSYS,1,0,0,0).type);
  CHECK(mac_exception::describe(SIGBUS,BUS_ADRALN,0,0,0).code[0]==0x101);
  CHECK(mac_exception::describe(SIGTRAP,1,0,55,0).code[1]==55);
  CHECK(mac_exception::describe(SIGILL,1,0,0,10).code[1]==10);
  CHECK(mac_exception::describe(SIGFPE,FPE_FLTDIV,0,0,0).code[0]==2);
  enum Answer { Accept, Reject, BadPc, Truncated, Unused, WrongId };
  auto answer=[&](uint32_t dest,uint32_t id,Answer action) {
    trap::Ctx c{};
    std::array<uint32_t,192> msg{};
    const auto buf=reinterpret_cast<uint64_t>(msg.data());
    MsgArgs r{kRecv|kTimeout,0,0,0,0,0,0,buf,sizeof msg,dest,1800};
    CHECK(!mach_msg(c,r));
    CHECK(msg[5]==id && msg[3]==dest && msg[2] && (msg[0]&31)==18);
    const auto once=msg[2];
    const bool token=id==2408 || id==2410;
    const bool ports=id==2401 || id==2403 || id==2405 || id==2407;
    const bool has_state=id!=2401 && id!=2405 && id!=2408;
    unsigned i=6;
    if (ports || token) {
      CHECK((msg[0]>>31) && msg[i++]==(token?1u:2u));
      if (token) {
        uint64_t identity=0;
        CHECK(kobject_of(msg[i],&identity,true)==mig::Kobj::kTaskIdentityToken);
        CHECK(identity==g->tasks[current_task()].identity && !port_deallocate(msg[i]));
        i+=3;
      } else {
        CHECK(msg[i]==thread && msg[i+3]==kTaskName);
        CHECK(!port_deallocate(msg[i]) && !port_deallocate(msg[i+3]));
        i+=6;
      }
    } else CHECK(!(msg[0]>>31));
    CHECK(!msg[i] && msg[i+1]==1);
    i+=2;
    if (token) { CHECK(msg[i]==77 && !msg[i+1]); i+=2; }
    CHECK(msg[i]==1 && msg[i+1]==2);
    i+=2;
    if (id>=2405) {
      CHECK(msg[i]==1 && !msg[i+1] && msg[i+2]==0x23456789 && msg[i+3]==1);
      i+=4;
    } else {
      CHECK(msg[i]==1 && msg[i+1]==0x23456789);
      i+=2;
    }
    mac_exception::State frame{};
    uint32_t flavor=0;
    if (has_state) {
      flavor=msg[i++];
      if (flavor==1) { CHECK(msg[i]==70 && msg[i+1]==6); i+=2; }
      CHECK(msg[i++]==68);
      memcpy(&frame,&msg[i],sizeof frame);
      i+=68;
      CHECK(frame.sp==cpu.sp && frame.pc==cpu.pc && frame.flags==1);
    }
    CHECK(i*4==msg[1]);
    if (action==Unused) { CHECK(!port_deallocate(once)); return; }
    msg.fill(0);
    msg[7]=1;
    msg[8]=action==Reject?5:0;
    i=9;
    if (has_state && action!=Reject) {
      frame.pc=action==BadPc ? 0x100 : cpu.pc+4;
      frame.x[0]=77;
      frame.cpsr=UINT32_MAX;
      msg[i++]=flavor;
      if (flavor==1) { msg[i++]=70; msg[i++]=6; }
      msg[i++]=68;
      memcpy(&msg[i],&frame,sizeof frame);
      i+=68;
      if (action==Truncated) --i;
    }
    MsgArgs reply_args{1,18,i*4,once,0,0,id+(action==WrongId?101u:100u),buf};
    CHECK(!mach_msg(c,reply_args));
  };
  const uint32_t owner_count=g->tasks[current_task()].owned;
  auto run=[&](auto callback,bool expected) {
    std::thread handler(callback);
    CHECK(exception_raise(key,77,fault,state)==expected);
    handler.join();
    CHECK(g->tasks[current_task()].owned==owner_count);
  };
  CHECK(exception_has_handler(key,1) && !exception_has_handler(key,3));
  CHECK(!exception_has_handler(key^(1ull<<32),1));
  request(3413,kTaskName,second,0x80000002u,1);
  run([&]{ answer(first,2407,BadPc); answer(second,2406,Accept); },true);
  mac_exception::resume(cpu,state);
  CHECK(cpu.pc==vm::kGuestLo+0x1004 && cpu.regs[0]==77 && cpu.pstate==0xf0000100);
  request(3413,kTaskName,0,0);
  for (auto action:{Truncated,WrongId,Unused,Reject}) {
    run([&]{ answer(first,2407,action); },false);
    CHECK(state.pc==cpu.pc);
  }
  for (uint32_t mode:{1u,2u,3u,0x80000001u,0x80000004u,0x80000005u}) {
    request(3613,thread,first,mode);
    const auto id=mode<4 ? 2400+mode : mode==0x80000001u ? 2405 : mode==0x80000004u ? 2408 : 2410;
    run([&]{ answer(first,id,Accept); },true);
    mac_exception::resume(cpu,state);
  }
  const auto orig_uid=proc::cred().euid;
  proc::cred().euid=0;
  request(414,kHostPrivName,second,1);
  proc::cred().euid=orig_uid;
  run([&]{ answer(first,2410,Reject); answer(second,2401,Accept); },true);
  proc::cred().euid=0;
  request(414,kHostPrivName,0,0);
  proc::cred().euid=orig_uid;
  // Expiry withdraws only this request. Existing FIFO traffic stays put.
  send_message(first,53);
  CHECK(!deliver_exception(key,77,fault,state,1000000));
  Read(first).success(first,53,false);
  CHECK(g->tasks[current_task()].owned==owner_count);
  request(3613,thread,0,0);
  CHECK(!exception_has_handler(key,1) && !exception_raise(key,77,fault,state));
  refs(first,1); refs(second,2);
  puts("PASS Mach exception delivery, eight message IDs, protected token, thread/task/host fallback, state validation, timeout and cancelled reply");
  thread_port_destroy(key,thread);
  refs(first,1); refs(second,1);
  const auto replacement=thread_port_create(key);
  CHECK(!send(3614,replacement,6,0,0,reply)); take(3614,0,0);
  CHECK(!send(3613,replacement,6,first,behavior,reply)); take(3613,0);
  thread_ports_exec();
  refs(first,1);
  CHECK(!send(3413,kTaskName,6,first,behavior,reply)); take(3413,0);
  refs(first,3);
  const int child=task_create_for_spawn(202,current_task());
  CHECK(child>=0);
  refs(first,5);
  const auto child_task=task_port_name(child);
  CHECK(!send(3414,child_task,6,0,0,reply)); take(3414,0,1);
  CHECK(wire[7]==first && wire[106]==6 && !port_deallocate(first));
  CHECK(!send(3415,kTaskName,6,0,0,reply)); take(3415,0,1);
  CHECK(wire[7]==first && !port_deallocate(first));
  refs(first,3);
  task_destroy(child,202);
  CHECK(!port_deallocate(child_task));
  refs(first,1);
  auto& uid=proc::cred().euid;
  const auto saved=uid;
  uid=501;
  CHECK(!send(414,kHostPrivName,2,first,behavior,reply)); take(414,4);
  uid=0;
  CHECK(!send(414,kHostPrivName,2,first,behavior,reply)); take(414,0);
  CHECK(!send(415,kHostName,2,0,0,reply)); take(415,0,1);
  CHECK(wire[7]==first && wire[106]==2 && !port_deallocate(first));
  CHECK(!send(416,kHostPrivName,2,0,0,reply)); take(416,0,1);
  CHECK(wire[7]==first && !port_deallocate(first));
  uid=saved;
  refs(first,1); refs(second,1);
  CHECK(!send(3413,kTaskName,2,second,behavior,reply)); take(3413,0);
  CHECK(!port_destruct(second,-1,0));
  CHECK(!send(3414,kTaskName,2,0,0,reply)); take(3414,0,1);
  CHECK(!wire[7] && wire[106]==2 && !wire[107] && !wire[108]);
  CHECK(!send(3413,kTaskName,2,0,0,reply)); take(3413,0);
  CHECK(!port_destruct(first,-1,0) && !port_destruct(reply,0,0));
  vm::g_heap_start=saved_lo;
  vm::g_heap_end=saved_hi;
  puts("PASS Mach exception port get/set/swap, task inheritance, thread exit, exec, host privilege and cancelled replies");
}

void task_threads() {
  using namespace ipc;
  const auto reply = port();
  Buffer wire{};
  trap::Ctx ctx{};
  MsgArgs a{1,19 | (21 << 8),24,kTaskName,reply,0,3402,address(wire)};
  auto send = [&] { return mach_msg(ctx,a); };
  auto take = [&](uint32_t count) {
    const Read r(reply);
    CHECK(!r.result && r.event.size==56 && !r.event.more);
    const auto* out=r.buf.data();
    CHECK(out[0]==(0x80000000u | (18<<8)) && out[1]==56 && out[3]==reply && out[5]==3502);
    CHECK(out[6]==1 && out[9]==((2u<<24)|(17u<<16)) && out[10]==count);
    CHECK(!out[11] && out[12]==1 && out[13]==count && out[15]==8 && out[16]==kCanary);
    return ool_pointer(out+7);
  };
  auto refs = [](uint32_t name, uint32_t expected) {
    IpcHold hold;
    const auto* e=entry(name);
    CHECK(e && e->send_urefs==expected && g->ports[e->port].srights==int(expected));
  };
  auto reject = [&] {
    CHECK(!send());
    Read r(reply);
    CHECK(!r.result && r.event.size==36 && r.buf[5]==3502 && r.buf[8]==4);
  };
  CHECK(!send() && !take(0));
  const auto first=thread_port_create(live_keys[0]);
  const auto second=thread_port_create(live_keys[1]);
  const auto sem=semaphore_create(1);
  CHECK(first && second && sem && first!=second);
  {
    IpcHold hold;
    const auto id=entry(sem)->port;
    live_keys[2]=(uint64_t(port_version(id))<<32)|id; // other kind
    live_keys[3]=live_keys[1]^(1ull<<32); // stale incarnation
  }
  const int current=current_task();
  const int other=task_create_for_spawn(101,current);
  CHECK(other>=0);
  become_task(other);
  const auto foreign=thread_port_create(live_keys[4]);
  CHECK(foreign && !thread_port_copyout(live_keys[0]));
  become_task(current);
  a.remote=task_port_name(other);
  CHECK(a.remote && a.remote!=kTaskName);
  reject();
  a.remote=kTaskName;
  a.send_size=28;
  reject();
  a.send_size=24;
  a.bits|=0x80000000u;
  reject();
  a.bits&=0x7fffffffu;
  a.local=0;
  CHECK(!send());
  a.local=UINT32_MAX;
  CHECK(send()==MACH_SEND_INVALID_REPLY);
  a.local=first;
  CHECK(send()==MACH_SEND_INVALID_REPLY);
  const auto cancelled=port();
  a.local=cancelled;
  CHECK(!send() && !port_destruct(cancelled,0,0));
  a.local=reply;
  CHECK(!send() && ordinary(reply,48)==MACH_RCV_TOO_LARGE);
  refs(first,1);
  refs(second,1);
  vm::fail_map=vm::maps+1;
  CHECK(!send() && Read(reply).result==0x1000500cu);
  refs(first,1);
  refs(second,1);
  vm::fail_map=0;
  for (unsigned i=0;i<256;++i) {
    CHECK(!send());
    CHECK(Read(reply,63).result==MACH_RCV_TOO_LARGE);
    auto* names=take(2);
    CHECK(names && names[0]==first && names[1]==second);
    refs(first,2);
    refs(second,2);
    CHECK(!port_deallocate(names[0]) && !port_deallocate(names[1]));
    std::free(names);
  }
  refs(first,1);
  refs(second,1);
  // Dropping all local sends does not retire a thread. Force the same
  // name to be reused by another thread before looking up the original.
  CHECK(!port_deallocate(first));
  {
    IpcHold hold;
    g->tasks[g_task].name_next=index_of(first);
  }
  uint64_t replacement_key=0;
  const auto replacement=thread_port_create(replacement_key);
  CHECK(replacement==first && replacement_key!=live_keys[0]);
  const auto again=thread_port_copyout(live_keys[0]);
  CHECK(again && again!=replacement);
  CHECK(!send());
  thread_port_destroy(live_keys[0],first);
  CHECK(!thread_port_copyout(live_keys[0]));
  auto* names=take(2);
  CHECK(names && names[0]==kDead && names[1]==second);
  std::free(names);
  CHECK(!port_deallocate(second) && !port_deallocate(again));
  refs(replacement,1);
  refs(second,1);
  CHECK(!send());
  thread_ports_exec();
  names=take(1);
  CHECK(names && names[0]==kDead);
  std::free(names);
  CHECK(!thread_port_copyout(replacement_key) && !thread_port_copyout(live_keys[1]));
  CHECK(!port_deallocate(second) && !port_deallocate(replacement));
  CHECK(!semaphore_destroy(sem));
  CHECK(!send() && !take(0));
  become_task(other);
  refs(foreign,1);
  thread_port_destroy(live_keys[4],foreign);
  become_task(current);
  task_destroy(other,101);
  live_keys.fill(0);
  // Race retirement with the unlocked VM phase of a receive. Reuse
  // exactly the freed IPC slot, once for success and once for failure.
  for (bool fail : {false,true}) {
    const auto dying=thread_port_create(live_keys[0]);
    const auto id=uint32_t(live_keys[0]);
    CHECK(dying && !send());
    std::barrier sync(2);
    vm::mapping_pause=&sync;
    vm::fail_map=fail ? vm::maps+1 : 0;
    uint64_t new_key=0;
    uint32_t next=0;
    std::thread peer([&] {
      sync.arrive_and_wait();
      thread_port_destroy(live_keys[0],dying);
      {
        IpcHold hold;
        const auto tail=(g->port_free_tail-1)&(kMaxPorts-1);
        CHECK(g->port_hi==id+1 && !g->ports[id].used && g->port_free_q[tail]==id);
        g->port_free_tail=tail;
        g->port_hi=id;
        g->tasks[g_task].name_next=index_of(dying);
      }
      next=thread_port_create(new_key);
      CHECK(next==dying && uint32_t(new_key)==id && new_key!=live_keys[0]);
      sync.arrive_and_wait();
    });
    if (fail) CHECK(Read(reply).result==0x1000500cu);
    else {
      auto* result=take(1);
      CHECK(result && result[0]==kDead);
      std::free(result);
    }
    peer.join();
    vm::mapping_pause=nullptr;
    vm::fail_map=0;
    thread_port_destroy(live_keys[0],dying);
    refs(next,1);
    CHECK(!send() && !take(0));
    thread_port_destroy(new_key,next);
  }
  live_keys.fill(0);
  CHECK(!port_destruct(reply,0,0));
}

void payload_boundaries() {
  const uint32_t p=port();
  for (unsigned len : {0u,4u,8u,16u,20u,24u,28u,48u,52u,64u,112u,128u,152u,156u,
                       240u,244u,256u,408u,412u,496u,512u,516u,1024u}) {
    std::array<uint8_t,1152> input{}, output;
    const uint32_t size=24+len;
    std::memcpy(input.data()+4,&size,4);
    std::memcpy(input.data()+20,&len,4);
    for (uint32_t j=0;j<len;++j) input[24+j]=uint8_t((j*37+len)^0xa5);
    CHECK(!ipc::kernel_send(p,20,input.data(),size));
    output.fill(0xce);
    const auto base=reinterpret_cast<uint64_t>(output.data());
    const uint64_t first=(base+23)&~uint64_t(7);
    ipc::PortEvent event{};
    const uint64_t end=first+size+8;
    CHECK(ipc::receive_into(p,kRecv,base+16,output.size()-16,event,end-1)==ipc::MACH_RCV_TOO_LARGE);
    CHECK(event.size==size+8 && event.member==p && event.more);
    output.fill(0xce);
    CHECK(!ipc::receive_into(p,kRecv,base+16,output.size()-16,event,end));
    CHECK(event.size==size && !event.more && event.address==first);
    CHECK(!std::memcmp(output.data()+(first-base)+20,input.data()+20,len+4));
    for (size_t i=0;i<output.size();++i)
      if (base+i<first || base+i>=end) CHECK(output[i]==0xce);
  }
}
}
static void workloop_exit() {
  using namespace idroid;
  using namespace idroid::kevent;
  constexpr uint64_t id = UINT64_MAX;
  constexpr uint64_t key = (uint64_t(5) << 32) | 91;
  int slot = find_workloop(id, true);
  CHECK(slot >= 0);
  auto& q = g_kqs[slot];
  auto& note = g_knotes[0];
  q.wl_qos = 4;
  q.knote_head = 1;
  note = {};
  note.used = note.enabled = note.active = true;
  note.kq = slot;
  auto claim = [&] {
    q.servicing = true;
    q.servicer = 91;
    q.servicer_key = key;
  };
  claim();
  workloop_retire(id, key - (uint64_t(1) << 32)); // same port, earlier incarnation
  workloop_retire(id - 1, key);
  CHECK(q.servicing && q.servicer == 91 && !threads::loop_requests);
  q.owner = 47;
  workloop_retire(id, key);
  CHECK(!q.servicing && !q.servicer && !q.servicer_key && q.owner == 47 && !q.requested);
  q.owner = 0;
  claim();
  note.enabled = false;
  workloop_retire(id, key);
  CHECK(!q.servicing && !q.requested && !threads::loop_requests);
  note.enabled = true;
  claim();
  workloop_retire(id, key);
  workloop_retire(id, key);
  CHECK(!q.servicing && !q.servicer && !q.servicer_key && q.requested && threads::loop_requests == 1);
  q.requested = false;
  q.knote_head = 0;
  note = {};
  CHECK(reclaim_workloops() == 1 && find_workloop(id, false) < 0);
  puts("PASS workloop retirement, stale keys, owner, disabled event, single redelivery and reclaim");
}

static void network_delivery() {
  using namespace idroid::ipc;
  auto& self = g->tasks[g_task];
  const auto other = task_create_for_spawn(446, g_task);
  CHECK(other >= 0);
  auto& quiet = g->tasks[other];
  const auto quiet_seq = quiet.events.load(), initial = self.events.load();
  CHECK(!self.ipc_watch_ready && !self.network_listener.load());
  watch_network();
  network_changed();
  CHECK(self.network_pending && self.events.load() == initial);
  self.ipc_watch_ready = true;
  self.network_pending = false;
  for (unsigned i = 0; i < 64; ++i) network_changed();
  CHECK(self.events.load() == initial + 1 && self.network_pending);
  self.network_pending = false;
  network_changed();
  CHECK(self.network_pending && self.events.load() == initial + 2);
  thread_ports_exec();
  network_changed();
  CHECK(!self.network_listener.load() && !self.network_pending && self.events.load() == initial + 2);
  CHECK(!quiet.network_pending && quiet.events.load() == quiet_seq);
  self.ipc_watch_ready = false;
  task_destroy(other, 446);
  puts("PASS network watcher coalescing, delayed start, quiet task and exec retirement");
}

int main() {
  idroid::shm::init();
  idroid::ipc::init(25);
  network_delivery();
  destruction_order();
  lifecycle_notifications();
  clock_services();
  mach_statistics();
  kernel_replies();
  eventlinks();
  queue_limit_baseline();
  queue_management();
  exec_waits();
  semaphore_lifetime();
  pthread_cancellation();
  voucher_baseline();
  voucher_lifetime();
  exception_ports();
  workloop_exit();
  fileport_copyout();
  spawn_fileport_actions();
  account_waits();
  std::puts("PASS account wait timing, header/descriptor reply rights, forwarding and ambiguous holders");
  battery_events();
  direct_and_invalid();
  sizes_and_sets();
  std::puts("PASS direct, invalid, empty, dead, FIFO, short buffers, ordinary mach_msg, multiple sets and member movement");
  dispatch();
  std::puts("PASS real EVFILT_MACHPORT collect, readiness, retry, active, competing take, generation and stack placement");
  stack_boundaries();
  payload_boundaries();
  descriptor_bodies();
  ool_delivery();
  std::puts("PASS OOL data and port arrays, partial VM failure, stack placement and balanced rights");
  task_threads();
  std::puts("PASS task_threads MIG, lifetime, rights, task isolation, cancellation, name reuse and exec");
  std::puts("PASS all trailer selectors, stack alignments, short/exact/retry and stacked canaries, 23 payload sizes");
  competing_receivers();
  racing_activation();
  std::printf("PASS %u competing-receiver rounds and %u concurrent arrival/collect rounds\n",kRounds,kRounds);
}
