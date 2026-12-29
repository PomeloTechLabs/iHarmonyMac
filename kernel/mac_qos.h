// SPDX-License-Identifier: GPL-3.0-or-later
// Darwin policy and workqueue state. Keep Mach thread identity and HSM's
// existing cooperative scheduler independent of host priority privileges.
#pragma once
#include <cerrno>
#include <sys/resource.h>
#include <unistd.h>
#include "qos_nice.h"
#include "cpu_topo.h"
#include "signals.h"
#include "darwin.h"
#include "trap.h"

namespace idroid::mac_qos {
namespace q=qos_nice;
// Upper byte stores a signed per-class offset, separate from importance.
constexpr uint32_t rel_mask=0xff000000u;
inline int32_t relative(uint32_t state) { return int8_t(state>>24); }
inline uint32_t with_relative(uint32_t s,int rel) {
  return (s&~rel_mask)|(uint32_t(uint8_t(rel))<<24);
}
inline uint32_t read(const ThreadHost& th) {
  return __atomic_load_n(&th.qos_policy,__ATOMIC_ACQUIRE);
}
inline void reset(ThreadHost& th,uint32_t state) {
  __atomic_store_n(&th.qos_policy,state,__ATOMIC_RELEASE);
}
template<class F>
inline void change(ThreadHost& th,F transform) {
  uint32_t old=read(th);
  while (!__atomic_compare_exchange_n(&th.qos_policy,&old,transform(old),false,
                                       __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {}
}

inline void apply(ThreadHost& th,q::PolicyAction action,int rel) {
  change(th,[&](uint32_t s) {
    const auto next=q::apply_policy_state(s,action);
    if (action.op==q::PolicyOp::kSetQos) return with_relative(next,rel);
    return next&q::kStateQosMask ? next : next&~rel_mask;
  });
}

inline unsigned priority(uint32_t state) {
  int p=q::kBasePriDefault+q::unpack_importance(state);
  if (state&q::kStateBackgroundBit) return q::kMaxPriThrottle;
  switch (state&q::kStateQosMask) {
    case q::kQosMaintenance: case q::kQosBackground: p=q::kMaxPriThrottle; break;
    case q::kQosUtility: p=q::kBasePriUtility; break;
    case q::kQosDefault: p=q::kBasePriDefault; break;
    case q::kQosUserInitiated: p=q::kBasePriUserInitiated; break;
    case q::kQosUserInteractive: p=q::kBasePriUserInteractive; break;
  }
  p+=relative(state);
  return p<0 ? 0u : unsigned(p>q::kMaxPriUser ? q::kMaxPriUser : p);
}

// Like iDroid, never lower a worker's priority if the sandbox would
// prevent restoring its original nice value. Only the thread itself
// touches the host scheduler. Never schedule a recycled host tid.
struct Budget {
  int base=0, floor=20;
  bool reversible() const { return floor<=base; }
};
inline Budget budget;
inline void init() {
#ifdef RLIMIT_NICE
  struct rlimit lim{};
  if (getrlimit(RLIMIT_NICE,&lim)) return;
  errno=0;
  const int base=getpriority(PRIO_PROCESS,0);
  if (errno || base<-20 || base>19) return;
  budget={base,lim.rlim_cur>=40 ? -20 : 20-int(lim.rlim_cur)};
#endif
}

template<class Set>
inline void sync_with(ThreadHost& th,Budget limit,Set set) {
  if (!limit.reversible()) return;
  const auto state=read(th);
  if (state==th.qos_applied) return;
  const auto target=q::target_nice(limit.base,limit.floor,q::effective_nice_delta(state));
  if (!set(target) && target!=limit.base) set(limit.base);
  th.qos_applied=state;
}
inline void sync_host(ThreadHost& th) {
  if (!budget.reversible() || th.qos_applied==read(th)) return;
  const int saved=errno;
  sync_with(th,budget,[](int value) { return !setpriority(PRIO_PROCESS,0,value); });
  errno=saved;
}

inline uint32_t initial(uint32_t flags) {
  const auto state=q::decode_bsdthread_create_state(flags);
  if (!(state&q::kStateQosMask)) return state;
  const auto decoded=q::decode_pthread_priority(flags&q::kPthreadStartQosMask);
  return with_relative(state,decoded.relpri_valid ? decoded.relpri : 0);
}

// Use the exact boot snapshot also visible through sysctl and commpage.
inline trap::Sys parallelism(uint64_t qos,uint64_t flags,uint64_t reserved,const cpu_topo::Info& cpus) {
  if (reserved) return trap::Sys::fail(darwin::EINVAL_);
  const int count=cpu_topo::qos_max_parallelism(cpus,qos,flags);
  if (count==-2) return trap::Sys::fail(darwin::ENOTSUP_);
  return count<=0 ? trap::Sys::fail(darwin::EINVAL_) : trap::Sys::ok(count);
}

template<class Voucher>
inline trap::Sys control(ThreadHost* th,const uint64_t* a,Voucher voucher) {
  if (a[0]==q::kCtlQosMaxParallelism)
    return parallelism(a[1],a[2],a[3],cpu_topo::info());
  if (a[0]!=q::kCtlSetSelf) return trap::Sys::ok();
  if (!th) return trap::Sys::fail(darwin::EINVAL_);
  const auto act=q::decode_bsdthread_set_self(a[1],a[3]);
  if (!act.err && (act.update_qos || act.clear_rt)) {
    const int rel=q::decode_pthread_priority(a[1]).relpri;
    change(*th,[&](uint32_t s) {
      const auto next=q::apply_set_self_state(s,act);
      if (!(next&q::kStateQosMask)) return next&~rel_mask;
      return act.update_qos ? with_relative(next,rel) : next;
    });
  }
  const bool failed=(a[3]&q::kSetSelfVoucherFlag) && !voucher(th,uint32_t(a[2]));
  if (failed) return trap::Sys::fail(act.err ? 94 /* Darwin EBADMSG */ : darwin::ENOENT_);
  return act.err ? trap::Sys::fail(act.err) : trap::Sys::ok();
}
}  // namespace idroid::mac_qos
