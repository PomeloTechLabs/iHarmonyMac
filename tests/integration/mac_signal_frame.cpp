// SPDX-License-Identifier: GPL-3.0-or-later
// Darwin faultstate cases from tiann/iDroid 3e57869f using a synthetic ARM
// register frame, real guest-bounded copies, alternate stack, fork and exec.
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <thread>
#include <sys/mman.h>
#include <sys/wait.h>
#include "guest_context.h"
#include "mac_signal.h"
#include "mac_async_signal.h"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace idroid::vm { uint64_t g_heap_start, g_heap_end; }
using namespace idroid;
namespace sig = idroid::mac_signal;
namespace d = idroid::darwin;

struct Host {
  uint64_t fault, regs[31], sp, pc, pstate;
  alignas(16) long double __reserved[256];
};
static_assert(sizeof(Host::__reserved)==4096);
static void exercise_async(uint8_t* area,uintptr_t base,uintptr_t bad,size_t extent) {
  auto& act=*reinterpret_cast<sig::Action*>(area);
  auto& bits=*reinterpret_cast<uint32_t*>(area+64);
  auto& got=*reinterpret_cast<uint32_t*>(area+72);
  auto& next=*reinterpret_cast<sig::Timer*>(area+256);
  auto& old=*reinterpret_cast<sig::Timer*>(area+320);
  const auto set=base+64, result=base+72, in=base+256, out=base+320;
  ThreadHost th{},other{};
  auto until=[](auto predicate) {
    auto end=sig::ticks(0)+2000000;
    while (!predicate()) {
      assert(sig::ticks(0)<end);
      std::this_thread::yield();
    }
  };
  auto waiting=[&](auto& t) {
    until([&] { return __atomic_load_n(&t.mach_wait_word,__ATOMIC_SEQ_CST)==&sig::changes; });
  };
  assert(sig::post(0)==d::EINVAL_ && sig::post(32)==d::EINVAL_ && sig::post(9)==d::EINVAL_);
  assert(sig::post(17)==d::EINVAL_ && sig::post(18)==d::ENOTSUP_);
  assert(sig::sigwait(th,0,result,false)==d::EINVAL_);
  assert(sig::sigwait(th,bad,result,false)==d::EFAULT_);
  bits=sig::bit(9)|sig::bit(17);
  assert(sig::sigwait(th,set,result,false)==d::EINVAL_);
  bits=sig::bit(30)|sig::bit(31);
  th.signals.mask=sig::bit(31);
  assert(!sig::post(30,&other) && !sig::pending(th));
  assert(!sig::post(31) && !sig::post(31) && !sig::post(30,&th));
  assert(!sig::pending_set(th,result) && got==sig::bit(31));
  assert(sig::pending_set(th,bad)==d::EFAULT_);
  assert(!sig::sigwait(th,set,result,false) && got==30);
  assert(!sig::sigwait(th,set,result,false) && got==31);
  assert(!sig::pending(th) && sig::pending(other)==sig::bit(30));
  assert(sig::sigwait(other,set,bad,false)==d::EFAULT_ && !sig::pending(other));
  assert(!sig::post(30) && !sig::sigwait(other,set,0,false));
  assert(!sig::post(30));
  act={1,0,0,0};
  assert(!sig::action(30,base,0) && !sig::pending(th));
  assert(!sig::post(30) && !sig::pending(th));
  act={base+1024,base+2048,sig::bit(3),64};
  assert(!sig::action(30,base,0) && !sig::action(31,base,0));
  for (unsigned pass=0;pass<4;++pass) {
    ThreadHost waiter{};
    int err=-1;
    std::thread w([&] { err=sig::sigwait(waiter,set,result,pass==0); });
    waiting(waiter);
    if (pass==0) mac_cancel::mark(waiter);
    if (pass==1) { mac_cancel::mark(waiter); assert(!sig::post(31,&waiter)); }
    if (pass==2) { __atomic_store_n(&waiter.exec_retired,1u,__ATOMIC_SEQ_CST); shm::wake_all(&sig::changes); }
    if (pass==3) assert(!sig::post(31));
    w.join();
    assert(!waiter.mach_wait_word && !(mac_cancel::load(waiter)&mac_cancel::condition));
    if (pass==1 || pass==3) assert(!err && got==31);
    else assert(err==d::EINTR_);
    if (pass==2) assert(sig::post(30,&waiter)==d::ESRCH_);
  }
  // One shared post belongs to only one of two waiters.
  for (int i=0;i<32;++i) {
    ThreadHost one{},two{};
    std::atomic<unsigned> won{};
    auto run=[&](ThreadHost& t) {
      int e=sig::sigwait(t,set,0,true);
      if (!e) ++won;
      else assert(e==d::EINTR_);
    };
    std::thread a(run,std::ref(one)),b(run,std::ref(two));
    waiting(one);
    waiting(two);
    assert(!sig::post(30));
    until([&] { return won.load()!=0; });
    mac_cancel::mark(one);
    mac_cancel::mark(two);
    a.join();
    b.join();
    assert(won.load()==1);
  }

  Host m{};
  m.sp=base+extent-16;
  m.pc=base+4096;
  m.regs[0]=d::EINTR_;
  m.pstate=1ull<<29;
  for (unsigned i=0;i<64;++i) th.fast_q[i]=100+i;
  const auto before=m;
  assert(!sig::post(31));
  assert(!sig::dispatch(th,m,th.fast_q) && !th.signals.depth);
  assert(sig::suspend(th,sig::bit(30),true)==d::EINTR_);
  assert(!sig::dispatch(th,m,th.fast_q) && th.signals.depth==1);
  assert(th.signals.mask==(bits|sig::bit(3)));
  const auto& frame=*reinterpret_cast<sig::Frame*>(m.sp);
  assert(frame.context.mask==sig::bit(31) && frame.info.number==31 && !frame.info.code);
  assert(!memcmp(frame.machine.vectors,th.fast_q,sizeof th.fast_q));
  memset(th.fast_q,0,sizeof th.fast_q);
  assert(!sig::resume(th.signals,m,m.regs[4],th.fast_q));
  assert(!memcmp(&before,&m,sizeof m) && th.fast_q[63]==163 && th.signals.mask==sig::bit(31));
  assert(!sig::post(30,&th) && !sig::dispatch(th,m,nullptr) && m.pc==act.trampoline);
  assert(!sig::resume(th.signals,m,m.regs[4]) && !memcmp(&before,&m,sizeof m));
  assert(!sig::post(15) && sig::dispatch(th,m,nullptr)==15);

  assert(sig::interval_timer(th,3,in,out)==d::EINVAL_);
  assert(sig::interval_timer(th,0,bad,out)==d::EFAULT_);
  next={{1,0,-1},{10,0,-1}};
  assert(!sig::interval_timer(th,0,in,out) && !old.value.sec && !old.value.usec);
  next={};
  assert(sig::interval_timer(th,0,in,bad)==d::EFAULT_);
  next.value.usec=1000000;
  assert(sig::interval_timer(th,0,in,out)==d::EINVAL_ && old.value.sec>=8 && old.interval.sec==1);
  next.value={100000001,0,0};
  assert(sig::interval_timer(th,0,in,out)==d::EINVAL_);
  next.value={0,2000,-1};
  bits=sig::bit(14);
  std::thread t([&] { assert(!sig::sigwait(other,set,result,false)); });
  waiting(other);
  assert(!sig::interval_timer(th,0,in,out));
  t.join();
  assert(got==14 && !sig::armed.load());
  for (unsigned which=0;which<3;++which) {
    next={{0,1000,1},{0,1000,1}};
    assert(!sig::interval_timer(th,which,in,out));
    const auto start=sig::clocks[which].deadline;
    until([&] {
      for (int i=0;i<1000;++i) std::atomic_signal_fence(std::memory_order_seq_cst);
      sig::poll_timers();
      return sig::pending(th)!=0;
    });
    const auto finish=sig::clocks[which].deadline;
    assert(finish>start && (finish-start)%1000==0);
    next={};
    assert(!sig::interval_timer(th,which,in,out) && old.interval.usec==1000);
    assert(sig::take(th,sig::allowed)==sig::timer_signal[which] && !sig::pending(th));
  }
  next={{0,0,0},{50,0,0}};
  assert(!sig::interval_timer(th,0,in,0));
  assert(!sig::post(31,&th) && !sig::post(30));
  pid_t child;
  {
    Hold guard(sig::gate);
    child=fork();
    if (!child) sig::after_fork(&th);
  }
  assert(child>=0);
  if (!child) {
    assert(!sig::armed.load() && !sig::pending(th) && th.signals.mask==sig::bit(31));
    _exit(0);
  }
  int status;
  assert(waitpid(child,&status,0)==child && !status);
  assert(sig::armed.load()==1 && sig::pending(th)==(sig::bit(31)|sig::bit(30)));
  sig::exec(th.signals);
  assert(sig::armed.load()==1 && sig::take(th,sig::allowed)==30 && sig::take(th,sig::allowed)==31);
  next={};
  assert(!sig::interval_timer(th,0,in,out) && !sig::armed.load());
  puts("PASS guest signal waits, 32 competing pairs, cancellation, masked suspend, fast vectors, three timers, fork and exec");
}
int main() {
  constexpr size_t extent=192*1024;
  auto* area=static_cast<uint8_t*>(mmap(nullptr,extent,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
  assert(area!=MAP_FAILED);
  auto base=reinterpret_cast<uintptr_t>(area);
  vm::g_heap_start=base;
  vm::g_heap_end=base+extent;
  const auto bad=base+16384;
  assert(!mprotect(area+16384,16384,PROT_NONE));
  auto& act=*reinterpret_cast<sig::Action*>(area);
  auto& old=*reinterpret_cast<sig::Disposition*>(area+32);
  auto& bits=*reinterpret_cast<uint32_t*>(area+64);
  auto& stack=*reinterpret_cast<sig::Stack*>(area+128);
  const auto former=base+256;
  GuestSignals thread{};
  act={base+1024,base+2048,sig::bit(12)|sig::bit(9)|sig::bit(17),65};
  assert(sig::action(32,0,0)==d::EINVAL_ && sig::action(9,base,0)==d::EINVAL_);
  assert(sig::action(17,base,0)==d::EINVAL_ && sig::action(10,bad,0)==d::EFAULT_);
  for (auto n:{10,11}) {
    assert(!sig::action(n,base,base+32) && !old.handler);
    auto initial=act;
    act.handler=1;
    assert(sig::action(n,base,bad)==d::EFAULT_);
    assert(!sig::action(n,0,base+32) && old.handler==initial.handler &&
           old.mask==sig::bit(12) && old.flags==65);
    act=initial;
  }
  bits=sig::bit(9)|sig::bit(17)|sig::bit(11);
  assert(!sig::mask(thread,1,base+64,0) && thread.mask==sig::bit(11));
  assert(sig::mask(thread,7,base+64,0)==d::EINVAL_);
  assert(sig::mask(thread,2,bad,0)==d::EFAULT_);
  assert(!sig::mask(thread,0,0,bad));
  assert(sig::altstack(thread,bad,0)==d::EFAULT_);
  stack={base+32768,16384,0,0};
  assert(sig::altstack(thread,base+128,0)==d::ENOMEM_);
  stack={UINT64_MAX-1024,65536,0,0};
  assert(sig::altstack(thread,base+128,0)==d::EFAULT_);
  stack={base+32768,65536,0,0};
  assert(!sig::altstack(thread,base+128,former));
  assert(reinterpret_cast<sig::Stack*>(former)->flags==4);
  Host m{};
  m.sp=base+extent-16;
  m.pc=base+4096;
  m.pstate=0xa0000100;
  for (unsigned i=0;i<31;i++) m.regs[i]=i+50;
  assert(!sig::deliver(thread,m,11,1,bad));
  assert(!sig::mask(thread,2,base+64,0) && !thread.mask);
  assert(!sig::deliver(thread,m,10,0,bad));
  assert(!sig::deliver(thread,m,30,1,bad));
  auto* raw=reinterpret_cast<uint8_t*>(m.__reserved);
  const uint32_t fp[]{0x46508001,528,0x11,0x22};
  memcpy(raw,fp,sizeof fp);
  for (unsigned i=0;i<512;i++) raw[16+i]=uint8_t(i+1);
  const uint32_t unknown[]{0x12345678,16};
  memcpy(raw+528,unknown,sizeof unknown);
  for (unsigned offset:{24,40,56}) {
    const uint32_t syndrome=(0x24u<<26) | (offset==56 ? 0u : 64u);
    const uint32_t esr[]{0x45535201,16,syndrome,0};
    memcpy(raw+544,esr,sizeof esr);
    Host before=m;
    const auto address=bad+offset;
    assert(sig::deliver(thread,m,10,2,address));
    assert(m.pc==act.trampoline && m.regs[0]==act.handler && m.regs[1]==30 && m.regs[2]==10);
    assert(m.sp==stack.base+stack.size-sizeof(sig::Frame) && m.regs[3]==m.sp);
    assert(m.regs[30]==before.pc && m.pstate==0x100 && thread.on_stack && thread.depth==1);
    assert(thread.mask==(sig::bit(10)|sig::bit(12)));
    assert(sig::altstack(thread,base+128,0)==d::EPERM_);
    assert(!sig::deliver(thread,m,10,2,address));
    auto& frame=*reinterpret_cast<sig::Frame*>(m.sp);
    assert(frame.info.number==10 && frame.info.address==address && frame.info.code==2);
    assert(frame.machine.far==address && frame.machine.esr==syndrome);
    assert(frame.machine.fpsr==0x11 && frame.machine.fpcr==0x22);
    assert(!memcmp(raw+16,frame.machine.vectors,512));
    assert(frame.context.machine==m.sp+176 && m.regs[4]==m.sp+112);
    assert(frame.machine.cpu.x[17]==67);
    const auto context=m.regs[4];
    assert(sig::deliver(thread,m,11,1,address+1));
    assert(thread.depth==2 && m.sp==context-112-128-sizeof(sig::Frame));
    assert(sig::resume(thread,m,context)==d::EINVAL_);
    assert(!sig::resume(thread,m,m.regs[4]) && thread.depth==1 && thread.on_stack);
    const auto original=frame.context.machine;
    frame.context.machine=bad;
    assert(sig::resume(thread,m,context)==d::EFAULT_ && thread.depth==1);
    frame.context.machine=original;
    frame.machine.cpu.pc=1;
    assert(sig::resume(thread,m,context)==d::EINVAL_ && thread.depth==1 && m.pc==act.trampoline);
    frame.machine.cpu.pc=before.pc;
    frame.machine.cpu.cpsr|=0xffff;
    memset(raw+8,0,520);
    assert(!sig::resume(thread,m,context) && !thread.depth && !thread.on_stack && !thread.mask);
    assert(!memcmp(&m,&before,sizeof m));
    assert(sig::resume(thread,m,context)==d::EINVAL_);
  }
  for (uint32_t length:{0u,8u,17u,4097u,0xfffffff0u}) {
    memcpy(raw+4,&length,4);
    assert(!sig::records(m).fp && !sig::records(m).syndrome);
  }
  memcpy(raw,fp,sizeof fp);
  // SA_RESETHAND and SA_NODEFER, conventional stack with red zone.
  act.flags=4|16;
  assert(!sig::action(4,base,0));
  const auto top=m.sp;
  memset(reinterpret_cast<void*>(top-128),0xa5,128);
  assert(sig::deliver(thread,m,4,1,m.pc) && m.regs[1]==1 && !thread.on_stack);
  assert(m.sp+sizeof(sig::Frame)==top-128 && !(thread.mask&sig::bit(4)));
  auto& frame=*reinterpret_cast<sig::Frame*>(m.sp);
  assert(!frame.machine.far && !frame.machine.esr && !sig::deliver(thread,m,4,1,m.pc));
  for (unsigned i=0;i<128;i++) assert(reinterpret_cast<uint8_t*>(top-128)[i]==0xa5);
  uint64_t fast[64]{};
  assert(!sig::resume(thread,m,m.regs[4],fast) && !memcmp(fast,raw+16,512));
  const auto sp=m.sp;
  m.sp=bad+4096;
  assert(!sig::action(4,base,0) && !sig::deliver(thread,m,4,1,m.pc) && !thread.depth);
  m.sp=sp;
  bits=sig::bit(3);
  assert(!sig::mask(thread,3,base+64,0));
  pid_t child;
  { Hold guard(sig::gate); child=fork(); }
  assert(child>=0);
  if (!child) {
    assert(!sig::action(10,0,base+32) && old.handler==act.handler && thread.size);
    act.handler=1;
    assert(!sig::action(11,base,0));
    sig::exec(thread);
    assert(!thread.size && !thread.depth && thread.mask==sig::bit(3));
    assert(!sig::action(10,0,base+32) && !old.handler);
    assert(!sig::action(11,0,base+32) && old.handler==1 && !old.mask);
    _exit(0);
  }
  int status;
  assert(waitpid(child,&status,0)==child && !status);
  assert(!sig::action(11,0,base+32) && old.handler==act.handler && thread.size);
  exercise_async(area,base,bad,extent);
  assert(!munmap(area,extent));
  puts("PASS Darwin signal frames, FAR 24/40/56, ESR read/write, 32 vectors, masks, altstack, nested return, fork and exec");
}
