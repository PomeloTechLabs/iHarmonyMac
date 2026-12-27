// SPDX-License-Identifier: GPL-3.0-or-later
#include "kernel/mac_idle_pageout.h"
#include <cassert>
#include <cstdio>
#include <unistd.h>
#include <vector>

using namespace idroid;
using namespace idle_pageout;

static void gates() {
  for (auto path:{"/System/Library/CoreServices/iconservicesagent","/System/Library/CoreServices/iconservicesd",
                  "/System/Library/Frameworks/ApplicationServices.framework/Versions/A/Frameworks/ATS.framework/Versions/A/Support/fontworker",
                  "/System/Library/PrivateFrameworks/CascadeSets.framework/Versions/A/XPCServices/SetStoreUpdateService.xpc/Contents/MacOS/SetStoreUpdateService",
                  "/usr/libexec/colorsyncd","/usr/libexec/mobileassetd"})
    assert(service(path));
  for (auto path:{"/usr/libexec/networkserviceproxy","/usr/sbin/distnoted","/usr/libexec/../fontworker",
                  "/usr/libexec/iconservicesagent","/usr/libexec/Other/colorsyncd",
                  "/System/Library/Frameworks/Example.framework/XPCServices/SetStoreUpdateService.xpc/Contents/MacOS/SetStoreUpdateService",
                  "/Users/test/fontworker","/usr/libexec/QuickLook.app/Contents/MacOS/fontworker",
                  "/System/Library/XPCServices/Example.xpc/Contents/MacOS/SetStoreUpdateService"})
    assert(!service(path));
  const auto now=100*second;
  pressure::HostSample host{24u<<20,6100u<<10,340u<<10,true};
  pressure::DesktopUsage usage{3072u<<10,170,170,0,now};
  Gate gate;
  gate.update(usage,host,now);
  assert(gate.claim(now) && !gate.claim(now) && !gate.claim(now+second/20-1));
  assert(gate.claim(now+second/20) && !gate.open(now+second) && !gate.open(now-1));
  for (unsigned i=0;i<9;++i) {
    auto u=usage;
    auto h=host;
    switch (i) {
      case 0: u.kib--;break;
      case 1: u.newest_ns-=6*second;break;
      case 2: u.pending_kib=1;break;
      case 3: u.live++;break;
      case 4: h.valid_free=false;break;
      case 5: h.free=1024*1024;break;
      case 6: h.available=8000*1024;break;
      case 7: h.available=3000*1024;break;
      case 8: u.live=u.measured=0;break;
    }
    gate.update(usage,host,now);
    gate.update(u,h,now);
    assert(!gate.open(now));
  }
}

static void idle() {
  Gate gate;
  Watch w;
  assert(!w.drained(second,true));
  assert(!w.drained(5*second,false));
  assert(!w.drained(9*second,true));
  assert(!w.drained(15*second,true));
  assert(w.drained(19*second,true));
  for (unsigned i=0;i<=60;i+=4)
    assert(w.observe((100+i)*second,second+i*1000000,0,true)==(i==60));
  auto test=w;
  assert(!test.observe(161*second,2*second,0,true));
  test=w;
  assert(!test.observe(161*second,second,0,false));
  test=w;
  assert(!test.observe(172*second,second,0,true));
  test=w;
  test.result(gate,chunk,0,true,500000);
  assert(test.observe(164*second,second+80000000,chunk,true));
  assert(!test.observe(168*second,second+82000000,0,true) && test.done);
  test=w;
  test.result(gate,chunk,0,true,500000);
  assert(!test.observe(164*second,second+80000000,chunk,false) && test.done);
  test=w;
  for (unsigned i=1;i<=4;i++) {
    test.result(gate,chunk,0,true,500000);
    assert(test.observe((160+i*4)*second,second+90000000,0,true)==(i<4));
  }
  assert(test.done);
  test=w;
  test.result(gate,chunk,0,true,2000000);
  assert(test.done && gate.slow==1);
  test=w;
  const auto before=gate.accepted_kib.load();
  test.result(gate,chunk,0,false,0);
  assert(test.done && gate.failed==1 && gate.accepted_kib==before);
  for (size_t i=0;i<maximum/chunk;i++) {
    assert(!w.done);
    w.result(gate,chunk,i*chunk,true,90000);
  }
  assert(w.done && w.sent==maximum);
}

static void sparse() {
  reuse::reset();
  reuse::enabled=true;
  constexpr size_t len=Candidate::scan*2;
  void* raw=mmap(nullptr,len,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(raw!=MAP_FAILED);
  assert(reuse::map(raw,len,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0,true)==raw);
  madvise(raw,len,MADV_NOHUGEPAGE);
  auto* base=static_cast<unsigned char*>(raw);
  const auto lo=reinterpret_cast<uintptr_t>(raw);
  const size_t page=sysconf(_SC_PAGESIZE);
  const auto first=Candidate::scan+5*chunk;
  base[first]=9;
  memset(base+first+2*page,7,chunk+page);
  Candidate c;
  Watch w;
  assert(c.find(w,lo,lo+len) && c.bytes==Candidate::scan && !c.resident(w,page));
  assert(c.find(w,lo,lo+len) && c.resident(w,page));
  assert(c.address==lo+first && c.bytes==page && w.cursor==lo+first+page);
  assert(c.find(w,lo,lo+len) && c.resident(w,page));
  assert(c.address==lo+first+2*page && c.bytes==chunk);
  w.sent=maximum-page;
  assert(c.find(w,lo,lo+len) && c.resident(w,page) && c.bytes==page);
  assert(!reuse::unmap(raw,len));
  reuse::reset();
  reuse::enabled=false;
}

static void mappings() {
  reuse::reset();
  reuse::enabled=true;
  constexpr size_t len=chunk*5;
  void* raw=mmap(nullptr,len,PROT_NONE,MAP_ANONYMOUS|MAP_PRIVATE,-1,0);
  assert(raw!=MAP_FAILED);
  auto* base=static_cast<unsigned char*>(raw);
  const uint64_t lo=reinterpret_cast<uintptr_t>(raw);
  constexpr int rw=PROT_READ|PROT_WRITE;
  assert(reuse::map(raw,len,rw,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0,true)==raw);
  assert(!reuse::protect(base+chunk,chunk,PROT_READ));
  assert(reuse::map(base+2*chunk,chunk,rw,MAP_ANONYMOUS|MAP_SHARED|MAP_FIXED,-1,0,true)==base+2*chunk);
  std::vector<unsigned char> expected(chunk);
  for (size_t i=0;i<chunk;++i) base[3*chunk+i]=expected[i]=static_cast<unsigned char>(i*37+113);
  const auto page=sysconf(_SC_PAGESIZE);
  Watch w;
  Candidate c;
  assert(c.find(w,lo+chunk,lo+4*chunk) && c.address==lo+3*chunk && c.bytes==chunk);
  assert(!c.resident(w,0) && c.resident(w,page));
  auto unexpected=[](void*,size_t) { assert(false);return true; };
  // Same address, different mapping generation. Do not submit a stale hint.
  assert(!reuse::protect(base+3*chunk,chunk,PROT_READ));
  assert(!reuse::protect(base+3*chunk,chunk,rw));
  assert(!c.submit(unexpected));
  w={};
  assert(c.find(w,lo+chunk,lo+4*chunk));
  {
    reuse::Guard held;
    assert(!c.submit(unexpected));
  }
  // mincore must not populate a second, untouched range.
  Candidate hole;
  assert(hole.find(w,lo+4*chunk,lo+len) && !hole.resident(w,page));
  assert(!hole.find(w,lo,lo+len) && w.done);
#ifdef MADV_PAGEOUT
  bool attempted=false;
  bool ok=c.submit([&](void* at,size_t bytes){
    attempted=true;
    return madvise(at,bytes,MADV_PAGEOUT)==0;
  });
  assert(attempted);
  printf("private heap PAGEOUT accepted=%d (residency change not required)\n",int(ok));
#endif
  assert(!memcmp(base+3*chunk,expected.data(),chunk));
  assert(!reuse::unmap(raw,len));
  assert(!c.submit(unexpected));
  reuse::reset();
  reuse::enabled=false;
}

int main() {
  gates();
  idle();
  sparse();
  mappings();
}
