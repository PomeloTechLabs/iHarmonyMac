// SPDX-License-Identifier: GPL-3.0-or-later

#include "trap.h"

#include <atomic>
#include <signal.h>
#include <unistd.h>
#include <time.h>

#include <cstdio>
#include <cstring>

#include "gen/trap_names.inc"
#include "log.h"
#include "signals.h"
#include "proc.h"
#include "vm.h"

namespace idroid::trap {
namespace {

// The guest's return addresses: lr, then the frame-pointer chain (frames are in guest
// memory, which is this process's memory).
void log_frames(int tid, const ucontext_t* uc) {
  char buf[1024];
  int n = snprintf(buf, sizeof buf, "[%d]   from %#llx lr %#llx", tid, (unsigned long long)uc->uc_mcontext.pc,
                   (unsigned long long)uc->uc_mcontext.regs[30]);
  uint64_t fp = uc->uc_mcontext.regs[29];
  for (int i = 0; i < 24 && !(fp & 7) && vm::range_in_guest(fp, 16); ++i) {
    uint64_t f[2];
    memcpy(f, reinterpret_cast<void*>(fp), 16);
    if (f[1] == 0) break;
    n += snprintf(buf + n, sizeof buf - n, " %#llx", (unsigned long long)(f[1] & 0xffffffffffull));
    if (n >= static_cast<int>(sizeof buf) - 24 || f[0] <= fp) break;
    fp = f[0];
  }
  logf("%s", buf);
}

}  // namespace

const char* bsd_name(int n) {
  if (n >= 0 && n < static_cast<int>(sizeof gen::kBsd / sizeof gen::kBsd[0]) && gen::kBsd[n].name)
    return gen::kBsd[n].name;
  return "?";
}
const char* mach_name(int n) {
  if (n >= 0 && n < static_cast<int>(sizeof gen::kMach / sizeof gen::kMach[0]) && gen::kMach[n].name)
    return gen::kMach[n].name;
  return "?";
}

#if defined(__OHOS__) && !defined(NDEBUG)
namespace {
struct BootTimes {
  std::atomic<uint64_t> count{0}, time{0}, errors{0};
};
BootTimes boot_times[600];
uint64_t monotonic_ns() {
  timespec t{};
  clock_gettime(CLOCK_MONOTONIC, &t);
  return uint64_t(t.tv_sec) * 1000000000ULL + t.tv_nsec;
}
}
#endif
void report_boot_cost() {
#if defined(__OHOS__) && !defined(NDEBUG)
  for (int n = 0; n < 600; ++n) {
    auto& entry = boot_times[n];
    const auto ns = entry.time.load();
    if (ns < 10000000ULL && entry.count.load() < 1000) continue;
    logf("macOS boot cost %s %d count %llu ms %llu errors %llu", bsd_name(n), n,
         (unsigned long long)entry.count.load(), (unsigned long long)(ns / 1000000),
         (unsigned long long)entry.errors.load());
  }
#endif
}

void dispatch(ucontext_t* uc) {
  // Probes go in once the program is past its start (dyld maps over the cache's pages).
  probe_tick();
  Ctx c{uc, current_thread()};
  uint64_t* x = c.x();
  uint64_t num = x[16];
  // Debug-only sparse samples. Collect trap numbers and return PCs only.
  if (macos_sample_program && log_on(Log::kFrames)) {
    static thread_local uint64_t calls;
    if ((++calls % 131071) == 0 && calls < 131071 * 129) {
      logf("macOS trap sample %s tid %d call %d count %llu pc %#llx lr %#llx",
           macos_sample_program, int(gettid()), int(num), (unsigned long long)calls,
           (unsigned long long)uc->uc_mcontext.pc, (unsigned long long)x[30]);
    }
  }
  if (num == 0x80000000ull) {  // platform call
    switch (static_cast<uint32_t>(x[3])) {
      case 2:  // set cthread: the guest's TPIDRRO_EL0, which its code reads from x18
        if (c.th) c.th->tsd = x[0];
        x[18] = x[0];
        break;
      case 3:
        x[0] = c.th ? c.th->tsd : x[18];
        break;
      default:
        ILOG(kMissing, "platform call %llu", (unsigned long long)x[3]);
        break;
    }
    return;
  }
  if (static_cast<int64_t>(num) < 0) {
    int n = static_cast<int>(-static_cast<int64_t>(num));
    uint64_t a[9];
    for (int i = 0; i < 9; ++i) a[i] = x[i];
    ILOG(kEnter, "[%d] > mach %s(%#llx, %#llx, %#llx, %#llx, %#llx, %#llx)", c.th ? c.th->host_tid : 0, mach_name(n),
         (unsigned long long)x[0], (unsigned long long)x[1], (unsigned long long)x[2],
         (unsigned long long)x[3], (unsigned long long)x[4], (unsigned long long)x[5]);
    if (log_on(Log::kTrap) && log_on(Log::kCaller)) log_frames(c.th ? c.th->host_tid : 0, uc);
    uint64_t kr = mach(c, n, a);
    ILOG(kTrap, "[%d] mach %s(%#llx, %#llx, %#llx, %#llx) = %#llx", c.th ? c.th->host_tid : 0,
         mach_name(n), (unsigned long long)a[0], (unsigned long long)a[1],
         (unsigned long long)a[2], (unsigned long long)a[3], (unsigned long long)kr);
    x[0] = kr;
    return;
  }
  int n = static_cast<int>(num);
  uint64_t a[9];
  if (n == 0) {
    n = static_cast<int>(x[0]);
    for (int i = 0; i < 8; ++i) a[i] = x[i + 1];
    a[8] = 0;
  } else {
    for (int i = 0; i < 9; ++i) a[i] = x[i];
  }
  ILOG(kEnter, "[%d] > %s(%#llx, %#llx, %#llx, %#llx)", c.th ? c.th->host_tid : 0, bsd_name(n),
       (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2], (unsigned long long)a[3]);
  if (log_on(Log::kTrap) && log_on(Log::kCaller)) log_frames(c.th ? c.th->host_tid : 0, uc);
#if defined(__OHOS__) && !defined(NDEBUG)
  const bool measure = macos_sample_program && !strcmp(macos_sample_program, "rootless-init") &&
                       n >= 0 && n < 600 && log_on(Log::kFrames);
  const uint64_t t0 = measure ? monotonic_ns() : 0;
#endif
  Sys r = bsd(c, n, a);
#if defined(__OHOS__) && !defined(NDEBUG)
  if (measure) {
    auto& entry = boot_times[n];
    entry.time.fetch_add(monotonic_ns() - t0, std::memory_order_relaxed);
    entry.count.fetch_add(1, std::memory_order_relaxed);
    if (r.err) entry.errors.fetch_add(1, std::memory_order_relaxed);
  }
#endif
  ILOG(kTrap, "[%d] %s(%#llx, %#llx, %#llx, %#llx) = %s%#llx", c.th ? c.th->host_tid : 0,
       bsd_name(n), (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
       (unsigned long long)a[3], r.err ? "errno " : "",
       (unsigned long long)(r.err ? static_cast<uint64_t>(r.err) : r.v0));
  constexpr uint64_t kCarry = 1ull << 29;
  if (r.err) {
    x[0] = static_cast<uint64_t>(r.err);
    uc->uc_mcontext.pstate |= kCarry;
  } else {
    x[0] = r.v0;
    x[1] = r.v1;
    uc->uc_mcontext.pstate &= ~kCarry;
  }
}

void guest_crashed(int sig) {
  logf("ikernel: guest process ends on signal %d", sig);
  proc::on_exit(proc::linux_signal_to_darwin(sig));
  signal(sig, SIG_DFL);
  raise(sig);  // the parent's wait sees the signal
  _exit(128 + sig);
}

}  // namespace idroid::trap
