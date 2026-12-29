// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise the real ring, checked local copies and VM exclusion rules.
// Substitute only address allocation/release and backing metadata: a fixed
// ARM64 guest window would overlap the x86-64 ASan shadow.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <sys/wait.h>
#include <thread>
#include "vm.h"
#include "memobj.h"
#include "mac_reuse.h"

namespace idroid::vm {
static bool readonly, fail_release;
static uint64_t base;
static int releases;
int ring_map(uint64_t* dst, uint64_t size, uint64_t mask, uint32_t flags, int prot) {
  assert(!mask && flags == 1 && prot == (PROT_READ | PROT_WRITE));
  assert(size <= 2*kPage);
  *dst = base;
  return mprotect(reinterpret_cast<void*>(base),size,readonly ? PROT_READ : prot) ? 3 : 0;
}
int ring_release(uint64_t addr, uint64_t size) {
  if (fail_release) return 2;
  assert(addr >= base && addr+size <= base+12*kPage);
  assert(!mprotect(reinterpret_cast<void*>(addr),size,PROT_NONE));
  ++releases;
  return 0;
}
}
namespace idroid::memobj {
bool file_mapping,alias,replace;
bool has_local_overlap(uint64_t,uint64_t) { return alias; }
int protection_info(uint64_t addr,uint64_t size,int* prot,bool* backed) {
  if (replace) {
    void* p=reinterpret_cast<void*>(addr);
    assert(reuse::map(p,size,PROT_READ|PROT_WRITE,MAP_FIXED|MAP_PRIVATE|MAP_ANONYMOUS,-1,0,true)==p);
    memset(p,0x73,size);
  }
  *prot=PROT_READ|PROT_WRITE;
  *backed=file_mapping;
  return 0;
}
}
#define map_anon ring_map
#define deallocate ring_release
#include "mac_reclaim.h"
#undef deallocate
#undef map_anon

int main() {
  using namespace idroid;
  using namespace idroid::reclaim;
  constexpr uint64_t page=vm::kPage;
  constexpr int rw=PROT_READ|PROT_WRITE;
  auto* mem=static_cast<unsigned char*>(mmap(nullptr,13*page,rw,MAP_ANONYMOUS|MAP_PRIVATE,-1,0));
  assert(mem!=MAP_FAILED);
  const uint64_t base=vm::base=vm::round_up(reinterpret_cast<uint64_t>(mem));
  vm::g_heap_start=base;
  vm::g_heap_end=base+12*page;
  auto* h=reinterpret_cast<Header*>(base);
  auto* slots=reinterpret_cast<Entry*>(h+1);
  auto protect=[](uint64_t p, int prot) { assert(!mprotect(reinterpret_cast<void*>(p),page,prot)); };
  uint64_t addr=42, bytes=42;
  assert(available(true) && !available(false) && !drain_enabled());
  assert(flush(1,true,bytes)==16 && bytes==0);
  assert(accounting(true,0,0,1)==56);
  assert(allocate(0,1,addr)==4 && allocate(2,1,addr)==4 && allocate(1,0x7ffff9,addr)==3);
  vm::readonly=true;
  assert(allocate(1024,2040,addr)==1 && !addr && !active() && vm::releases==1);
  vm::readonly=false;
  assert(!allocate(1024,2040,addr) && addr==base && active());
  assert(h->capacity==1024 && h->maximum==2040 && state.size==2*page);
  assert(allocate(1,1,addr)==0x20004006 && !addr);
  assert(flush(2041,true,bytes)==3 && flush(0,false,bytes)==4);
  uint32_t count=7;
  Sample observed{};
  protect(base,PROT_NONE);
  assert(!queued(count) && !sample(observed) && flush(1,false,bytes)==1 && !bytes);
  protect(base,rw);
  h->tail=1;
  protect(base,PROT_READ);
  assert(flush(1,false,bytes)==1 && !bytes);
  protect(base,rw);
  assert(!h->head && !h->busy);
  // Simulate cancellation on both sides of the busy/tail handshake.
  uint64_t end=4;
  unsigned attempts=0;
  assert(!claim(h,0,end,[&](uint64_t& tail) {
    assert(h->busy==(attempts ? 2u : 4u));
    tail=attempts++ ? 5 : 2;
    return true;
  }));
  assert(end==2 && h->busy==2 && attempts==2);
  assert(!claim(h,0,end,[](uint64_t& tail) { tail=0; return true; }));
  assert(!end && !h->busy);
  end=8;
  assert(claim(h,0,end,[&](uint64_t& tail) { tail=end-1; return true; })==14);
  assert(end==4);
  h->busy=1;
  assert(flush(1,false,bytes)==14 && !h->head && h->busy==1);
  h->busy=0;
  h->tail=1025;
  assert(flush(1,false,bytes)==4 && !queued(count));
  h->head=h->busy=1015;
  h->tail=1017;
  slots[1015]={base+2*page,page,2,{}};
  slots[1016]={base+3*page,page,2,{}};
  assert(queued(count) && count==2 && sample(observed) && observed.unmap_bytes==2*page);
  protect(base+page,PROT_READ);
  assert(flush(2,false,bytes)==1 && bytes==page && vm::releases==2);
  assert(state.reclaimed==page && !state.reported);
  assert(h->head==1016 && h->busy==1016 && !slots[1015].addr && slots[1016].size==page);
  protect(base+page,PROT_NONE);
  assert(!sample(observed) && flush(512,true,bytes)==1 && !bytes && state.capacity==1024);
  protect(base+page,rw);
  vm::fail_release=true;
  assert(flush(1,false,bytes)==2 && !bytes && slots[1016].addr==base+3*page);
  vm::fail_release=false;
  assert(!flush(512,true,bytes) && bytes==page && state.capacity==512 && vm::releases==3);
  assert(state.reclaimed==page); // only the failed flush lost its reply payload
  assert(h->head==1017 && h->busy==1017 && !slots[1016].size);
  h->capacity=512; // libsystem_kernel updates the producer length after success.
  auto push=[&](Entry e) { slots[h->tail%h->capacity]=e; ++h->tail; };
  const uint64_t target=base+4*page;
  auto* p=reinterpret_cast<unsigned char*>(target);
  memset(p,0x73,3*page);
  push({target,73,1,{}});
  push({target+1,3*page-2,1,{}});
  assert(!flush(1,false,bytes) && bytes==0 && p[0]==0x73);
  assert(!flush(1,false,bytes) && bytes==page && p[0]==0x73 && !p[page] && p[2*page]==0x73);
  vm::Range ro{target,target+page};
  vm::set_ro_cache_ranges(&ro,1);
  for (uint64_t bad : {target,base,vm::kCommpage,vm::kNestingStart,UINT64_MAX-15}) {
    push({bad,page,2,{}});
    assert(flush(1,false,bytes)==4 && !bytes && h->busy==h->head);
    auto& slot=slots[h->head%h->capacity];
    assert(slot.addr==bad && slot.size==page);
    slot={};
    assert(!flush(1,false,bytes) && !bytes);
  }
  vm::set_ro_cache_ranges(nullptr,0);
  assert(vm::releases==3);
  // More than two 64-entry claims, modulo wrap, concurrent consumers.
  for (int i=0;i<180;++i) push({});
  push({target+2*page+5,16,2,{}});
  uint64_t other=0;
  std::thread t([&]{ assert(!flush(181,false,other)); });
  assert(!flush(181,false,bytes));
  t.join();
  assert(bytes+other==page && h->head==h->tail && h->busy==h->head && vm::releases==4);
  Batch batch{};
  reuse::enabled=true;
  assert(reuse::map(p,page,rw,MAP_FIXED|MAP_PRIVATE|MAP_ANONYMOUS,-1,0,true)==p);
  memset(p,0x73,page);
  push({target,page,1,{}});
  assert(!drain(batch,true) && !batch.slots && p[0]==0x73);
  memobj::file_mapping=true;
  assert(drain(batch)==2 && !batch.bytes && slots[h->head%512].addr==target);
  memobj::file_mapping=false;
  memobj::alias=true;
  assert(drain(batch)==2 && !batch.bytes && p[0]==0x73);
  memobj::alias=false;
  memobj::replace=true;
  assert(drain(batch)==14 && !batch.slots && slots[h->head%512].addr==target &&
         h->head==h->busy && p[0]==0x73);
  memobj::replace=false;
  assert(!drain(batch) && batch.total==2*page && batch.slots==1 && !p[0]);
  const auto bout=base+7*page, tout=base+8*page;
  auto& b=*reinterpret_cast<uint64_t*>(bout);
  auto& ts=*reinterpret_cast<uint64_t*>(tout);
  b=123;
  assert(accounting(false,bout,tout,11)==16 && b==123 && !ts);
  protect(tout,PROT_READ);
  assert(accounting(true,bout,tout,12)==1 && b==123);
  protect(tout,rw);
  assert(accounting(true,vm::kGuestLo-1,tout,13)==1);
  assert(!accounting(true,0,tout,14) && ts==14);
  pid_t child=fork_guest();
  assert(child>=0);
  if (!child) {
    assert(active() && !accounting(true,bout,tout,15) && !b && ts==15);
    reset();
    _exit(active()?1:0);
  }
  int status=0;
  assert(waitpid(child,&status,0)==child && WIFEXITED(status) && WEXITSTATUS(status)==0);
  assert(active() && !accounting(true,bout,tout,16) && b==2*page && ts==16);
  assert(!accounting(true,bout,tout,17) && !b && ts==17);
  reset();
  memset(h,0,2*page);
  assert(!allocate(512,1024,addr,true));
  memset(p,0x43,page);
  for (int i=0;i<4;++i) push({});
  push({target,page,1,{}});
  assert(!drain(batch,true) && batch.slots==4 && batch.cancelled==4 && !batch.bytes && p[0]==0x43);
  assert(!drain(batch,true) && batch.slots==1 && batch.bytes==page && batch.before==page &&
         !batch.after && !batch.unmeasured && !p[0]);
  assert(!accounting(true,bout,tout,18) && b==page && ts==18);
  assert(!accounting(true,bout,tout,19) && !b && ts==19);
  const auto previous=generation();
  assert(previous);
  reset();
  uint32_t retiring=1;
  assert(!generation() && allocate(512,1024,addr,true,&retiring)==14 && !active());
  memset(h,0,2*page);
  assert(!allocate(512,1024,addr,true) && generation() && generation()!=previous);
  memset(p,0x65,page);
  push({target,page,1,{}});
  assert(!drain(batch,true,previous) && !batch.slots && !h->head && p[0]==0x65);
  assert(flush(512,true,bytes,&retiring)==14 && !bytes && !h->head);
  assert(accounting(true,bout,tout,20,&retiring)==14 && ts==19);
  assert(!drain(batch,true,generation()) && batch.slots==1 && !p[0]);
  assert(!accounting(true,bout,tout,21) && b==page && ts==21);
  assert(!accounting(true,bout,tout,22) && !b && ts==22);
  reset();
  puts("PASS reclaim replacement, retired traps, old watcher generation and partial accounting");
  assert(!drain(batch,true) && !batch.slots && !state.pressure_managed);
  puts("PASS reclamation cancellation, pressure-only drain, four-slot bound and resident-page accounting");
  assert(!active() && !munmap(mem,13*page));
  puts("PASS reclaim registration rollback, read-only slots, partial retry, resize, cache exclusions, page rounding, concurrent flush, accounting and fork");
}
