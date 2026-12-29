// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <cstring>
#include <signal.h>
#include "vm.h"

namespace idroid::mac_exception {
// Darwin ARM_THREAD_STATE64. No host TLS or host signal frame in IPC.
struct State {
  uint64_t x[31], sp, pc;
  uint32_t cpsr, flags;
};
constexpr uint32_t words=68;
static_assert(sizeof(State)==words*4 && offsetof(State,pc)==256);
struct Fault {
  uint32_t type{};
  int64_t code[2]{};
};

inline Fault describe(int sig, int reason, uint64_t addr, uint64_t pc, uint32_t instruction) {
  if (reason<=0) return {}; // software signal, not a synchronous guest fault
  switch (sig) {
    case SIGSEGV: return {1,{reason==SEGV_ACCERR ? 2 : 1,static_cast<int64_t>(addr)}};
    case SIGBUS: return {1,{reason==BUS_ADRALN ? 0x101 : 2,static_cast<int64_t>(addr)}};
    case SIGILL: return {2,{1,instruction}};
    case SIGFPE: {
      int code=reason==FPE_FLTINV ? 1 : reason==FPE_FLTDIV ? 2 : reason==FPE_FLTOVF ? 3 :
               reason==FPE_FLTUND ? 4 : reason==FPE_FLTRES ? 5 : 0;
      return {3,{code,instruction}};
    }
    case SIGTRAP: return {6,{1,static_cast<int64_t>(pc)}};
    default: return {};
  }
}

template<class Context>
State capture(const Context& m) {
  State s{};
  for (unsigned i=0;i<31;++i) s.x[i]=m.regs[i];
  s.sp=m.sp;
  s.pc=m.pc;
  s.cpsr=static_cast<uint32_t>(m.pstate);
  s.flags=1; // NO_PTRAUTH, as in thread_get_state_port
  return s;
}

template<class Context>
void resume(Context& m, const State& s) {
  for (unsigned i=0;i<31;++i) m.regs[i]=s.x[i];
  m.sp=s.sp;
  m.pc=s.pc;
  constexpr uint64_t nzcv=0xf0000000;
  m.pstate=(m.pstate & ~nzcv) | (s.cpsr & nzcv);
}

// Decode into a temporary. A rejected reply must leave the state seen by the
// next handler intact, including when a handler uses ARM_THREAD_STATE.
inline bool decode(const uint8_t* data, uint32_t size, bool with_state, State& out) {
  if (!data || size<12) return false;
  uint32_t header[7]{};
  memcpy(header,data,size<sizeof header ? size : sizeof header);
  if (header[2]) return false;
  if (!with_state) return size==12;
  if (size<20 || header[4]>(size-20)/4) return false;
  const bool unified=header[3]==1;
  if (unified ? (header[4]!=words+2 || header[5]!=6 || header[6]!=words)
              : (header[3]!=6 || header[4]!=words)) return false;
  State next;
  memcpy(&next,data+(unified ? 28 : 20),sizeof next);
  if ((next.pc&3) || !vm::range_in_guest(next.pc,4) ||
      (next.sp&15) || !vm::in_guest(next.sp)) return false;
  out=next;
  return true;
}
} // namespace idroid::mac_exception
