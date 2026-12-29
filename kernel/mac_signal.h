// SPDX-License-Identifier: GPL-3.0-or-later
// Darwin arm64 synchronous signals. ABI and delivery order adapted from
// tiann/iDroid 3e57869f kernel/signals.cpp, with separate host signal state.
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "signals.h"
#include "darwin.h"
#include "host_memory.h"
#include "lock.h"
#include "mac_exception.h"

namespace idroid::mac_signal {
namespace d = darwin;
constexpr uint32_t bit(unsigned n) { return 1u << (n - 1); }
constexpr uint32_t allowed = 0x7fffffffu & ~(bit(9) | bit(17));
constexpr bool synchronous(unsigned n) { return n == 4 || n == 5 || n == 8 || n == 10 || n == 11; }
struct Action {
  uint64_t handler, trampoline;
  uint32_t mask, flags;
};
struct Disposition {
  uint64_t handler;
  uint32_t mask, flags;
};
struct Stack { uint64_t base, size; uint32_t flags, reserved; };
struct Context {
  uint32_t on_stack, mask;
  Stack stack;
  uint64_t link, size, machine;
};
struct Info {
  int32_t number, error, code, pid, uid, status;
  uint64_t address;
  uint8_t rest[72];
};
struct Machine {
  uint64_t far;
  uint32_t esr, exception;
  mac_exception::State cpu;
  uint64_t vectors[64];
  uint32_t fpsr, fpcr;
  uint64_t pad;
};
struct alignas(16) Frame {
  Info info;
  uint64_t pad;
  Context context;
  uint64_t reserved;
  Machine machine;
};
static_assert(sizeof(Action)==24 && sizeof(Disposition)==16 && sizeof(Stack)==24);
static_assert(sizeof(Context)==56 && sizeof(Machine)==816 && offsetof(Machine,vectors)==288);
static_assert(offsetof(Frame,context)==112 && offsetof(Frame,machine)==176 && sizeof(Frame)==992);

template<class T> bool read(uint64_t address, T& out) {
  return vm::range_in_guest(address,sizeof out) &&
         copy_local(&out,reinterpret_cast<void*>(address),sizeof out)==ssize_t(sizeof out);
}
template<class T> bool write(uint64_t address, const T& in) {
  return vm::range_in_guest(address,sizeof in) &&
         copy_local(reinterpret_cast<void*>(address),&in,sizeof in)==ssize_t(sizeof in);
}

// The lock is also held across the host fork. No guest copy or Mach IPC
// while holding it. Child and parent then have private action tables.
inline Lock gate;
inline Action actions[32]{};
inline std::atomic<uint32_t> process_pending;
inline bool ignored(unsigned n, const Action& a) {
  return a.handler==1 || (!a.handler && (n==16 || n==19 || n==20 || n==23 || n==28 || n==29));
}
inline void exec(GuestSignals& thread) {
  const auto mask=thread.mask;
  thread={};
  thread.mask=mask;
  Hold guard(gate);
  for (auto& action:actions) {
    const bool ignored=action.handler==1;
    action={};
    if (ignored) action.handler=1;
  }
}

inline int action(unsigned n, uint64_t input, uint64_t output,
                  void (*discard_directed)(uint32_t)=nullptr) {
  if (!n || n>31 || (input && (n==9 || n==17))) return d::EINVAL_;
  Action next{};
  if (input && !read(input,next)) return d::EFAULT_;
  next.mask &= allowed;
  if (output) {
    Action before;
    { Hold guard(gate); before=actions[n]; }
    if (!write(output,Disposition{before.handler,before.mask,before.flags})) return d::EFAULT_;
  }
  if (input) {
    Hold guard(gate);
    actions[n]=next;
    if (ignored(n,next)) {
      process_pending.fetch_and(~bit(n));
      if (discard_directed) discard_directed(bit(n));
    }
  }
  return 0;
}

inline int mask(GuestSignals& thread, int how, uint64_t input, uint64_t output) {
  uint32_t bits{};
  if (input && !read(input,bits)) return d::EFAULT_;
  if (input && (how<1 || how>3)) return d::EINVAL_;
  if (output) (void)write(output,thread.mask); // XNU ignores old-set copyout failure
  if (input) {
    bits &= allowed;
    thread.mask=how==1 ? thread.mask|bits : how==2 ? thread.mask&~bits : bits;
  }
  return 0;
}

inline Stack alt(const GuestSignals& thread) {
  return {thread.stack,thread.size,thread.on_stack ? 1u : thread.size ? 0u : 4u,0};
}
inline int altstack(GuestSignals& thread, uint64_t input, uint64_t output) {
  Stack next{};
  if (input && !read(input,next)) return d::EFAULT_;
  if (output && !write(output,alt(thread))) return d::EFAULT_;
  if (!input) return 0;
  if (thread.on_stack) return d::EPERM_;
  if (next.flags & ~4u) return d::EINVAL_;
  if (next.flags & 4) next={};
  else if (next.size<32768) return d::ENOMEM_;
  else if (!vm::range_in_guest(next.base,next.size)) return d::EFAULT_;
  thread.stack=next.base;
  thread.size=next.size;
  return 0;
}

// On OHOS the array is long double[256]. Record lengths are bytes, so
// stepping by elements would skip the ESR following the FP register file.
// Do not follow out-of-line extension pointers or copy host padding.
struct Records {
  uint8_t* fp;
  uint32_t syndrome;
};
template<class T> Records records(T& m) {
  auto* p=reinterpret_cast<uint8_t*>(m.__reserved);
  auto left=sizeof m.__reserved;
  Records found{};
  while (left>=8) {
    uint32_t head[2];
    memcpy(head,p,sizeof head);
    auto size=head[1];
    if (!head[0] || size<16 || (size&15) || size>left) break;
    if (head[0]==0x46508001 && size==528) found.fp=p+8;
    if (head[0]==0x45535201) memcpy(&found.syndrome,p+8,4);
    p+=size;
    left-=size;
  }
  return found;
}

template<class T>
bool install(GuestSignals& thread, T& m, unsigned n, int code, uint64_t address,
             uint32_t active_mask, const uint64_t* fast=nullptr) {
  if ((active_mask & bit(n)) ||
      thread.depth>=sizeof thread.frames/sizeof *thread.frames ||
      !vm::range_in_guest(m.pc,4) || !vm::in_guest(m.sp)) return false;
  Action a;
  {
    Hold guard(gate);
    a=actions[n];
    if (a.handler<=1 || !vm::range_in_guest(a.trampoline,4) ||
        (a.trampoline&3) || !vm::range_in_guest(a.handler,4) || (a.handler&3)) return false;
    if (a.flags & 4) actions[n]={}; // SA_RESETHAND
  }
  const bool alternate=(a.flags&1) && !thread.on_stack && thread.size;
  const auto top=alternate ? thread.stack+thread.size : m.sp-128;
  const auto sp=(top-sizeof(Frame))&~uint64_t(15);
  if ((alternate || thread.on_stack) && thread.size &&
      (sp<thread.stack || top>thread.stack+thread.size)) return false;
  Frame frame{};
  frame.info.number=int(n);
  frame.info.code=code;
  frame.info.address=address;
  frame.context={thread.on_stack,thread.mask,alt(thread),0,sizeof(Machine),sp+offsetof(Frame,machine)};
  auto& machine=frame.machine;
  auto extra=fast ? Records{} : records(m);
  if (code>0 && (n==10 || n==11)) {
    machine.far=address;
    machine.esr=extra.syndrome;
  }
  machine.cpu=mac_exception::capture(m);
  if (fast) memcpy(machine.vectors,fast,sizeof machine.vectors);
  else if (extra.fp) {
    memcpy(&machine.fpsr,extra.fp,4);
    memcpy(&machine.fpcr,extra.fp+4,4);
    memcpy(machine.vectors,extra.fp+8,sizeof machine.vectors);
  }
  if (!write(sp,frame)) return false;
  const auto context=sp+offsetof(Frame,context);
  thread.frames[thread.depth++]=context;
  thread.mask=active_mask | a.mask | ((a.flags&16) ? 0u : bit(n)); // SA_NODEFER
  if (alternate) thread.on_stack=true;
  m.regs[0]=a.handler;
  m.regs[1]=(a.flags&64) ? 30 : 1; // UC_FLAVOR or UC_TRAD
  m.regs[2]=n;
  m.regs[3]=sp;
  m.regs[4]=context;
  m.regs[5]=0;
  m.regs[30]=m.pc;
  m.pc=a.trampoline;
  m.sp=sp;
  m.pstate&=~0xf0000000ull;
  return true;
}

template<class T>
bool deliver(GuestSignals& thread, T& m, unsigned n, int code, uint64_t address) {
  return synchronous(n) && code>0 && install(thread,m,n,code,address,thread.mask);
}

// Restore a frame issued on this thread. A failed read must not change the
// registers, mask or alternate stack. Host TPIDR and signal masks stay local.
template<class T>
int resume(GuestSignals& thread, T& m, uint64_t address, uint64_t* fast=nullptr) {
  if (!thread.depth || thread.frames[thread.depth-1]!=address) return d::EINVAL_;
  Context context;
  Machine machine;
  if (!read(address,context)) return d::EFAULT_;
  if (context.size!=sizeof machine) return d::EINVAL_;
  if (!read(context.machine,machine)) return d::EFAULT_;
  auto& cpu=machine.cpu;
  if ((cpu.pc&3) || !vm::range_in_guest(cpu.pc,4) || (cpu.sp&15) ||
      !vm::in_guest(cpu.sp) || context.on_stack>1) return d::EINVAL_;
  mac_exception::resume(m,cpu);
  if (fast) memcpy(fast,machine.vectors,sizeof machine.vectors);
  else if (auto* fp=records(m).fp) {
    memcpy(fp,&machine.fpsr,4);
    memcpy(fp+4,&machine.fpcr,4);
    memcpy(fp+8,machine.vectors,sizeof machine.vectors);
  }
  thread.mask=context.mask & allowed;
  thread.on_stack=context.on_stack;
  --thread.depth;
  return 0;
}
} // namespace idroid::mac_signal
