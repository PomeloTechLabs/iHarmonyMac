// SPDX-License-Identifier: GPL-3.0-or-later
#include <atomic>
#include <array>
#include <barrier>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include "guest_context.h"
#ifndef MINE_ACCOUNT_WAITS
#define MINE_ACCOUNT_WAITS 1
#endif
#define MINE_DESKTOP_PROBE 1
#include "ipc.cpp"
#include "kevent.cpp"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

// Exercise actual Mach IPC, arena, queue locks, kevent collection and copyout.
// No guest CPUs, device services or out-of-line VM mappings in this fixture.
namespace idroid {
char g_exe_path[1024]{};
int create_host_thread(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*) { std::abort(); }
namespace loader { bool macos_profile() { return true; } }
namespace proc {
int32_t self_pid() { return ipc::g->tasks[ipc::g_task].pid; }
Cred& cred() { static Cred c{}; return c; }
AuditInfo audit_info() { return {}; }
uint32_t self_pidversion() { return 1; }
void sample_directory_service(int32_t) { std::abort(); }
}
namespace trap { bool net_monitor_fd(int) { std::abort(); } }
namespace threads {
void workloop_request(uint64_t, int32_t) { std::abort(); }
void kevent_request(bool) { std::abort(); }
}
namespace iosurface { void port_gone(uint32_t) { std::abort(); } }
namespace memobj { void port_gone(uint64_t) { std::abort(); } }
namespace gpu { void event_port_gone(uint64_t) { std::abort(); } }
namespace vm {
uint64_t g_heap_start{}, g_heap_end{};
int deallocate(uint64_t, uint64_t) { std::abort(); }
int map_anon(uint64_t*, uint64_t, uint64_t, uint32_t, int) { std::abort(); }
}
namespace mig {
void parse(Request&) { std::abort(); }
uint64_t serve(trap::Ctx&, Kobj, const Request&, uint8_t*, uint32_t, uint32_t*, uint64_t&) { std::abort(); }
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

void desktop_queries(int target, uint32_t service, uint32_t send) {
  using namespace ipc;
  using namespace desktop_probe;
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
      if (with_port) {
        msg[6] = 1; msg[7] = port(); msg[9] = 20u << 16;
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
    }
  }
  g_exe_path[0] = 0;
  std::puts("PASS launchd queries with both reply forms, with and without a service port");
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
    CHECK(token && ipc::send_interest(token,0,21,2969)==ipc::MACH_SEND_INVALID_DEST);
  }
  const auto token=ipc::battery_interest(wake,service,19,refs);
  CHECK(token && !ipc::send_interest(token,reply,21,2969));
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
int main() {
  idroid::shm::init();
  idroid::ipc::init(25);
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
  std::puts("PASS all trailer selectors, stack alignments, short/exact/retry and stacked canaries, 23 payload sizes");
  competing_receivers();
  racing_activation();
  std::printf("PASS %u competing-receiver rounds and %u concurrent arrival/collect rounds\n",kRounds,kRounds);
}
