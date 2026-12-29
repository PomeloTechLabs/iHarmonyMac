// SPDX-License-Identifier: GPL-3.0-or-later
// Guest-only pending signals and interval timers. Darwin ABI and wait order
// follow tiann/iDroid 4f4802b1 kernel/{signals,bsd}.cpp. Do not change
// Harmony's signal masks, dispositions or process timers.
#pragma once
#include <sys/resource.h>
#include <time.h>
#include "mac_cancel.h"
#include "mac_signal.h"

namespace idroid::mac_signal {
inline std::atomic<uint32_t> changes;
inline bool retired(const ThreadHost& th) {
  return __atomic_load_n(&th.exec_retired,__ATOMIC_SEQ_CST);
}
inline uint32_t pending(const ThreadHost& th) {
  return process_pending.load(std::memory_order_acquire) |
         __atomic_load_n(&th.pending_signals,__ATOMIC_ACQUIRE);
}
inline bool valid(unsigned number) {
  return number && number<=31 && (bit(number)&allowed);
}

// Process or thread directed. The caller pins a foreign target in the
// live registry until the post is complete. Coalesce ordinary signals.
inline int post_locked(unsigned number,ThreadHost* target,ThreadHost* sender) {
  if (!valid(number)) return d::EINVAL_;
  if ((sender && retired(*sender)) || (target && retired(*target))) return d::ESRCH_;
  const auto& disposition=actions[number];
  if (ignored(number,disposition)) return 0;
  // Job control remains the responsibility of the process / PTY path.
  if (!disposition.handler && (number==18 || number==21 || number==22)) return d::ENOTSUP_;
  if (target) __atomic_fetch_or(&target->pending_signals,bit(number),__ATOMIC_RELEASE);
  else process_pending.fetch_or(bit(number),std::memory_order_release);
  shm::wake_all(&changes);
  return 0;
}
inline int post(unsigned number, ThreadHost* target=nullptr, ThreadHost* sender=nullptr) {
  Hold h(gate);
  return post_locked(number,target,sender);
}

struct Time { int64_t sec; int32_t usec,pad; };
struct Timer { Time interval,value; };
static_assert(sizeof(Timer)==32);
struct Clock {
  int64_t deadline,interval;
};
inline Clock clocks[3]{};
inline std::atomic<uint32_t> armed;
constexpr unsigned timer_signal[]{14,26,27}; // ALRM, VTALRM, PROF
constexpr int64_t million=1000000;
inline int64_t micros(Time t) {
  if (t.sec<0 || t.sec>100000000 || t.usec<0 || t.usec>=million) return -1;
  return t.sec*million+t.usec;
}
inline Time split(int64_t usec) {
  return {usec/million,int32_t(usec%million),0};
}
inline int64_t ticks(unsigned which) {
  if (!which) {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return ts.tv_sec*million+ts.tv_nsec/1000;
  }
  rusage usage{};
  getrusage(RUSAGE_SELF,&usage);
  const auto& user=usage.ru_utime;
  const auto& system=usage.ru_stime;
  return user.tv_sec*million+user.tv_usec+(which==2 ? system.tv_sec*million+system.tv_usec : 0);
}

// Only called under gate. Advance from the previous expiration, never
// from observation time. Even many missed ticks yield one pending signal.
inline bool expire(unsigned which,int64_t now) {
  auto& c=clocks[which];
  if (!c.deadline || c.deadline>now) return false;
  if (c.interval) c.deadline=now+c.interval-(now-c.deadline)%c.interval;
  else {
    c.deadline=0;
    armed.fetch_and(~(1u<<which));
  }
  const auto n=timer_signal[which];
  if (ignored(n,actions[n])) return false;
  return !(process_pending.fetch_or(bit(n),std::memory_order_release)&bit(n));
}

// Return the wall-clock timeout for a sleeping guest. CPU timers only
// advance while a thread is using CPU. They are sampled at trap returns,
// plus a bounded check during a wait if sibling threads are in guest code.
inline int64_t poll_timers() {
  if (!armed.load(std::memory_order_acquire)) return -1;
  int64_t delay=-1;
  bool wake=false;
  {
    Hold h(gate);
    for (unsigned i=0;i<3;++i) {
      auto& c=clocks[i];
      if (!c.deadline) continue;
      const auto now=ticks(i);
      wake|=expire(i,now);
      if (c.deadline) {
        const int64_t ns=i ? 20000000 : (c.deadline-now)*1000;
        if (delay<0 || ns<delay) delay=ns;
      }
    }
  }
  if (wake) shm::wake_all(&changes);
  return delay;
}

inline int interval_timer(ThreadHost& th,unsigned which,uint64_t input,uint64_t output) {
  if (which>=3) return d::EINVAL_;
  Timer next{};
  if (input && !read(input,next)) return d::EFAULT_;
  if (output) {
    poll_timers();
    Timer previous{};
    {
      Hold h(gate);
      const auto& c=clocks[which];
      const auto left=c.deadline-ticks(which);
      previous={split(c.interval),split(left>0 ? left : 0)};
    }
    if (!write(output,previous)) return d::EFAULT_;
  }
  if (!input) return 0;
  const auto value=micros(next.value), interval=micros(next.interval);
  if (value<0 || interval<0) return d::EINVAL_;
  {
    Hold h(gate);
    if (retired(th)) return d::EINTR_;
    const auto now=ticks(which);
    expire(which,now);
    clocks[which]={value ? now+value : 0, interval};
    if (value) armed.fetch_or(1u<<which,std::memory_order_release);
    else armed.fetch_and(~(1u<<which));
  }
  shm::wake_all(&changes);
  return 0;
}

inline void after_fork(ThreadHost* th) {
  // The host fork ran under gate. Only the calling guest thread remains.
  if (process_pending.load()) process_pending.store(0);
  if (th) {
    th->pending_signals=0;
    th->suspended_signal=th->suspended_mask=0;
  }
  for (auto& c:clocks) if (c.deadline || c.interval) c={};
  if (armed.load()) armed.store(0);
}

inline int pending_set(ThreadHost& th,uint64_t dest) {
  poll_timers();
  return write(dest,pending(th)&th.signals.mask&allowed) ? 0 : d::EFAULT_;
}

// Select one signal, preferring a directed instance of the same number.
// No copy to guest memory is made while holding the action table lock.
inline unsigned take(ThreadHost& th,uint32_t wanted) {
  if (!(pending(th)&wanted)) return 0;
  Hold h(gate);
  while (auto bits=pending(th)&wanted) {
    const auto n=unsigned(__builtin_ctz(bits))+1;
    if (!(__atomic_fetch_and(&th.pending_signals,~bit(n),__ATOMIC_ACQ_REL)&bit(n)))
      process_pending.fetch_and(~bit(n));
    if (!ignored(n,actions[n])) return n;
  }
  return 0;
}

inline int wait(ThreadHost& th,uint32_t wanted,uint64_t output,bool suspend,bool cancelable) {
  mac_cancel::Point point(cancelable ? &th : nullptr,mac_cancel::condition);
  for (;;) {
    const auto seq=changes.load();
    const auto timeout=poll_timers();
    if (retired(th) || (cancelable && mac_cancel::abort_condition(&th))) return d::EINTR_;
    if (const auto n=take(th,wanted)) {
      if (suspend) {
        // Keep the original mask until the frame is made. sigreturn
        // restores it even when sigsuspend temporarily unblocked n.
        th.suspended_mask=allowed & ~wanted;
        th.suspended_signal=n;
        return d::EINTR_;
      }
      return !output || write(output,n) ? 0 : d::EFAULT_;
    }
    __atomic_store_n(&th.mach_wait_word,&changes,__ATOMIC_SEQ_CST);
    if (!retired(th) && !(cancelable && mac_cancel::abort_condition(&th)))
      shm::wait(&changes,seq,timeout);
    __atomic_store_n(&th.mach_wait_word,nullptr,__ATOMIC_SEQ_CST);
    // Host-only interruptions (sampling and thread suspension) just retry.
  }
}
inline int sigwait(ThreadHost& th,uint64_t set,uint64_t dest,bool cancelable) {
  if (!set) return d::EINVAL_;
  uint32_t bits;
  if (!read(set,bits)) return d::EFAULT_;
  if (!(bits&allowed)) return d::EINVAL_;
  return wait(th,bits&allowed,dest,false,cancelable);
}
inline int suspend(ThreadHost& th,uint32_t mask,bool cancelable) {
  return wait(th,allowed&~mask,0,true,cancelable);
}

// Only invoked at a guest syscall return, never a host signal handler
// for an asynchronous host signal. The caller owns default termination.
template<class T>
unsigned dispatch(ThreadHost& th,T& m,const uint64_t* fast) {
  poll_timers();
  auto& state=th.signals;
  if (retired(th) || state.depth>=sizeof state.frames/sizeof *state.frames) return 0;
  const bool suspended=th.suspended_signal!=0;
  const auto mask=suspended ? th.suspended_mask : state.mask;
  const auto n=suspended ? th.suspended_signal : take(th,allowed&~mask);
  if (!n) return 0;
  th.suspended_signal=0;
  if (install(state,m,n,0,0,mask,fast)) return 0;
  Hold guard(gate);
  return ignored(n,actions[n]) ? 0 : n;
}
} // namespace idroid::mac_signal
