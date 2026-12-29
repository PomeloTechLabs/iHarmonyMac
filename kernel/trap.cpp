// SPDX-License-Identifier: GPL-3.0-or-later

#include "trap.h"
#include "darwin.h"
#include "ipc.h"
#include "mac_drag.h"

#include <atomic>
#include <signal.h>
#include <unistd.h>
#include <time.h>

#include <cstdio>
#include <cstring>

#include "gen/trap_names.inc"
#include "log.h"
#include "signals.h"
#include "mac_signal.h"
#include "proc.h"
#include "loader.h"
#include "vm.h"
#include "commpage.h"
#include <sys/wait.h>
#if defined(__OHOS__) && !defined(NDEBUG)
#include <sys/syscall.h>
#include "mac_fault_trace.h"
#endif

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

// Only the main thread updates these per-process counters. A wait in
// the guest event loop can be completely normal. Distinguish it from
// time outside the compatibility layer, and never emit guest data.
// One writer (guest main thread) and one bounded host observer. Publish
// only the trap class and a local Mach port name, never a guest pointer,
// message body, argv or credentials. A changed stamp cancels the sample.
struct Startup {
  std::atomic<unsigned> generation{}, active{};
  std::atomic<int> owner{};
  std::atomic<uint64_t> stamp{}, info{}, requests{}, work{};
  std::atomic<uint64_t> attr_calls{}, attr_ns{}, attr_errors{}, attr_nofollow{};
  std::atomic<uint64_t> attr_missing{};
  // A 1-in-61 sample of the main thread's requests, using the kernel's
  // existing snapshot of the bitmap. Count classes only. Never read from
  // a guest buffer twice or retain a filename, pointer or file identity.
  enum Group { Samples, Owner, Mode, Flags, Finder, Parent, Volume, Folder,
               Type, Name, Path, Identity, Dates, TypeOnly, Directories, Links, Bundle,
               RootDir, UsersDir, AppsDir, SystemDir, PrivateDir, LibraryDir, OtherDir,
               Shallow, Basic, Groups };
  std::atomic<unsigned> groups[Groups]{};
  std::atomic<uint32_t> common_bits{}, other_bits{};
  void mask(const uint32_t* words) {
    const uint32_t common=words[0];
    if (common & 0x18000) ++groups[Owner];
    if (common & 0x20000) ++groups[Mode];
    if (common & 0x40000) ++groups[Flags];
    if (common & 0x4000) ++groups[Finder];
    if (common & 0x4000080) ++groups[Parent];
    if (words[1]) ++groups[Volume];
    if (words[2] & 2) ++groups[Folder];
    if (common & 8) ++groups[Type];
    if (common & 1) ++groups[Name];
    if (common & 0x8000000) ++groups[Path];
    if (common & 0x2000066) ++groups[Identity];
    if (common & 0x10003e00) ++groups[Dates];
    if ((common & 0x7fffffffu)==8 && !(words[1]|words[2]|words[3]|words[4])) ++groups[TypeOnly];
    if (words[5]==2) ++groups[Directories];
    if (words[5]==5) ++groups[Links];
    if (words[6]) ++groups[Bundle];
    if (words[5]==2) {
      if (words[7]<=OtherDir-RootDir) ++groups[RootDir+words[7]];
      if (words[8]<=2) ++groups[Shallow];
      common_bits.fetch_or(common,std::memory_order_relaxed);
      other_bits.fetch_or(words[1]|words[2]|words[3]|words[4],std::memory_order_relaxed);
      if (!(common & ~0x8200007fu) && !(words[1]|words[2]|words[3]|words[4])) ++groups[Basic];
    }
    ++groups[Samples];
  }
  void attribute(uint64_t start, uint64_t options, int error) {
    const auto end = monotonic_ns();
    if (end >= start) attr_ns.fetch_add(end-start, std::memory_order_relaxed);
    if (error) ++attr_errors;
    if (error == darwin::ENOENT_) ++attr_missing;
    if (options & 1) ++attr_nofollow;
    ++attr_calls;
  }
  uint64_t enter(int tid, int n, bool mach, const uint64_t* a) {
    if (!active.load(std::memory_order_relaxed)) return 0;
    const int pid = owner.load();
    if (!pid || pid != getpid()) return 0;
    if (!mach && n == gen::B_workq_kernreturn) ++work;
    if (tid != pid) return 0;
    const bool msg = mach && n == gen::M_mach_msg2_trap;
    const unsigned mode = msg ? (a[1] & 3) : 0;
    const bool sem = mach && (n == gen::M_semaphore_wait_trap || n == gen::M_semaphore_wait_signal_trap ||
                              n == gen::M_semaphore_timedwait_trap || n == gen::M_semaphore_timedwait_signal_trap);
    const uint32_t port = sem ? uint32_t(a[0]) : (mode & 2) ? uint32_t(a[5] >> 32) :
                          (mode & 1) ? uint32_t(a[3]) : 0;
    stamp = 0;
    info = (uint64_t(uint16_t(n)) << 40) | (uint64_t(mach) << 36) | (uint64_t(mode) << 32) | port;
    ++requests;
    const auto start = monotonic_ns() & ~1ull;
    stamp = start;
    return start;
  }
  void leave(uint64_t start) {
    if (start && stamp.load() == start) stamp = monotonic_ns() | 1ull;
  }
  void sample(unsigned id) const {
    const auto first = stamp.load(), meta = info.load(), calls = requests.load(), now = monotonic_ns();
    if (!first || now < first || first != stamp.load() || active.load() != id) return;
    const int n = int(meta >> 40);
    ILOG(kLoad, "macOS UI wait startup pid=%d state=%s call=%s ms=%llu mode=%u port=%u calls=%llu workq=%llu",
         proc::self_pid(), first & 1 ? "returned" : "pending", (meta >> 36) & 1 ? mach_name(n) : bsd_name(n),
         (unsigned long long)((now-first)/1000000), unsigned((meta >> 32) & 3), uint32_t(meta),
         (unsigned long long)calls, (unsigned long long)work.load());
    if (attr_calls.load())
      ILOG(kLoad, "macOS UI wait attributes pid=%d calls=%llu errors=%llu nofollow=%llu us=%llu missing=%llu",
           proc::self_pid(), (unsigned long long)attr_calls.load(), (unsigned long long)attr_errors.load(),
           (unsigned long long)attr_nofollow.load(), (unsigned long long)(attr_ns.load()/1000),
           (unsigned long long)attr_missing.load());
    if (groups[Samples].load()>=64)
      ILOG(kLoad, "macOS UI wait groups pid=%d samples=%u owner=%u mode=%u flags=%u finder=%u parent=%u volume=%u directoryCount=%u "
           "type=%u name=%u path=%u identity=%u dates=%u typeOnly=%u directories=%u links=%u bundle=%u",
           proc::self_pid(),groups[Samples].load(),groups[Owner].load(),groups[Mode].load(),groups[Flags].load(),
           groups[Finder].load(),groups[Parent].load(),groups[Volume].load(),groups[Folder].load(),
           groups[Type].load(),groups[Name].load(),groups[Path].load(),groups[Identity].load(),
           groups[Dates].load(),groups[TypeOnly].load(),groups[Directories].load(),groups[Links].load(),
           groups[Bundle].load());
    if (groups[Directories].load()>=64)
      ILOG(kLoad,"macOS UI wait folders pid=%d root=%u users=%u apps=%u system=%u private=%u library=%u "
           "other=%u shallow=%u basic=%u common=%#x extra=%#x",
           proc::self_pid(),groups[RootDir].load(),groups[UsersDir].load(),groups[AppsDir].load(),
           groups[SystemDir].load(),groups[PrivateDir].load(),groups[LibraryDir].load(),groups[OtherDir].load(),
           groups[Shallow].load(),groups[Basic].load(),common_bits.load(),other_bits.load());
    // The opt-in startup observer samples only its own ARM64 exec thread
    // during a long gap outside a trap. Keep the original 15-tick bound.
    if ((first & 1) && now-first >= 1500000000ull && loader::arm64_application() &&
        active.load()==id && stamp.load()==first && owner.load()==getpid()) {
      syscall(SYS_tgkill,getpid(),getpid(),kDumpSignal);
    }
    if (!(first & 1) && now-first >= 500000000ull && ((meta >> 32) & 2)) {
      const auto q = ipc::inspect_wait(uint32_t(meta));
      if (stamp.load() != first || active.load() != id) return;
      ILOG(kLoad, "macOS UI wait queue pid=%d port=%u valid=%d set=%d members=%u pending=%u waiters=%u sends=%u delivered=%u external=%u peers=%d,%d,%d,%d partial=%d",
           proc::self_pid(), uint32_t(meta), q.valid, q.set, q.members, q.queued, q.waiters, q.sends,
           q.delivered, q.clients, q.peers[0], q.peers[1], q.peers[2], q.peers[3], q.truncated);
      if (q.valid && !q.set)
        ILOG(kLoad, "macOS UI wait last pid=%d port=%u kind=%u localOnce=%u recorded=%d sender=%d msg=%u seq=%u right=%u notice=%d",
             proc::self_pid(), uint32_t(meta), q.kind, q.local_once, q.delivery, q.sender,
             q.last_id, q.last_seq, q.last_right, q.notice);
      if (q.request)
        ILOG(kLoad, "macOS UI wait route pid=%d target=%d msg=%u seq=%u right=%u once=%u pending=%u alive=%d same=%d kernel=%d delta=%u",
             proc::self_pid(), q.target, q.message, q.seq_at_send, q.disposition, q.once, q.queued_reply,
             q.alive, q.same_receiver, q.kernel, q.delivered-q.seq_at_send);
      if (q.remote_once)
        ILOG(kLoad, "macOS UI wait replies pid=%d names=%u holder=%d",
             proc::self_pid(),q.remote_once,q.holder);
      if (q.request && !q.kernel)
        ILOG(kLoad, "macOS UI wait destination pid=%d valid=%d current=%d backlog=%u carrierValid=%d carrier=%d msg=%u transfers=%u service=%s",
             proc::self_pid(),q.destination_valid,q.current,q.backlog,q.carrier_valid,q.carrier,
             q.carrier_message,q.transfers,q.service ? q.service : "-");
    }
  }
};
Startup startup;
// Opt-in WebKit timings include workers. A long wait can also be a
// parked thread. Correlate intervals with the page, not just durations.
// Do not take the IPC lock, inspect buffers or log pointer arguments.
struct WebWait {
  static constexpr unsigned limit = 512;
  std::atomic<unsigned> reports{};
  static bool interesting(const char* name) {
    return name && (!strcmp(name,"WebGPU") || !strcmp(name,"WebContent"));
  }
  uint64_t begin() const {
    if (!interesting(macos_wait_program) ||
        reports.load(std::memory_order_relaxed) >= limit) return 0;
    return monotonic_ns();
  }
  bool claim(uint64_t start, uint64_t now) {
    if (!start || now < start || now-start < 300000000ull ||
        now-start > 30000000000ull) return false;
    return reports.fetch_add(1, std::memory_order_relaxed) < limit;
  }
  void finish(uint64_t start, int tid, int n, bool mach, const uint64_t* a, uint32_t error) {
    if (!start) return;
    const auto now = monotonic_ns();
    if (!claim(start,now)) return;
    const bool msg = mach && n == gen::M_mach_msg2_trap;
    const unsigned mode = msg ? (a[1] & 3) : 0;
    const bool sem = mach && (n == gen::M_semaphore_timedwait_trap ||
                              n == gen::M_semaphore_timedwait_signal_trap);
    const unsigned arg = n == gen::M_semaphore_timedwait_signal_trap ? 2 : 1;
    const uint64_t timeout = sem ? uint64_t(uint32_t(a[arg])) * 1000 + uint32_t(a[arg+1])/1000000 :
        msg && (mode & 2) && (a[1] & 0x100) ? uint32_t(a[7]) : 0;
    ILOG(kLoad,"macOS Web wait %s pid=%d tid=%d main=%d call=%s us=%llu err=%u mode=%u msg=%u timeout_ms=%llu",
         macos_wait_program,proc::self_pid(),tid,tid == getpid(),
         mach ? mach_name(n) : bsd_name(n),(unsigned long long)((now-start)/1000),error,
         mode,(mode & 1) ? unsigned(a[4] >> 32) : 0u,(unsigned long long)timeout);
  }
};
WebWait web_wait;
struct UIWait {
  uint64_t last_return = 0;
  unsigned count = 0;
  uint64_t begin(const Ctx& c) {
    if (!macos_wait_program || !c.th || c.th->host_tid != getpid() || count >= 256) return 0;
    const auto now = monotonic_ns();
    if (last_return && now >= last_return && now - last_return >= 250000000ull) {
      ++count;
      ILOG(kLoad, "macOS UI wait %s gap ms=%llu", macos_wait_program,
           (unsigned long long)((now - last_return) / 1000000));
    }
    return now;
  }
  void finish(uint64_t start, int n, bool is_mach, const uint64_t* args, uint32_t error) {
    if (!start) return;
    const auto now = monotonic_ns();
    last_return = now;
    if (now < start || now - start < 150000000ull) return;
    const bool msg = is_mach && n == gen::M_mach_msg2_trap;
    ++count;
    ILOG(kLoad, "macOS UI wait %s %s ms=%llu err=%u mode=%u timeout=%u",
         macos_wait_program, is_mach ? mach_name(n) : bsd_name(n),
         (unsigned long long)((now - start) / 1000000), error,
         msg ? unsigned(args[1] & 3) : 0u,
         msg && (args[1] & 0x100) ? unsigned(args[7]) : 0u);
  }
};
UIWait ui_wait;
thread_local fault_trace::Calls fault_calls;
void trace_completion(bool mach,int n,unsigned error) {
  const auto id=startup.active.load(std::memory_order_relaxed);
  if (!id || !loader::arm64_application()) return;
  fault_calls.push(id,mach,n,error);
  // Sparse samples, restricted to the same opt-in startup observation.
  static thread_local unsigned calls;
  if (++calls<=4194304 && calls>=131072 && !(calls&(calls-1)) && startup_generation()) {
    logf("macOS ABI busy pid=%d tid=%d calls=%u last=%s status=%x",
         proc::self_pid(),int(gettid()),calls,mach ? mach_name(n) : bsd_name(n),error);
    if (mach) report_recent_calls();
  }
}
}
void report_recent_calls() {
  const auto id=startup_generation();
  if (!id || !loader::arm64_application()) return;
  unsigned rank=0;
  fault_trace::deliveries.recent(id,[&](unsigned kind,unsigned sends,unsigned receives,
                                         unsigned invalid,unsigned ool,unsigned other) {
    logf("macOS ABI delivery pid=%d newest=%u kind=%u send=%u receive=%u invalid=%u ool=%u other=%u",
         proc::self_pid(),rank++,kind,sends,receives,invalid,ool,other);
  });
  char text[352]{};
  size_t used=0;
  unsigned part=0;
  auto flush=[&] {
    if (used) logf("macOS ABI recent pid=%d main=%d part=%u newest%s",
                   proc::self_pid(),int(gettid()==getpid()),part++,text);
    used=0;
  };
  fault_calls.recent(id,[&](bool mach,int n,unsigned error) {
    char item[64];
    const int length=snprintf(item,sizeof item," %s%s/%x",mach ? "m." : "",
                              mach ? mach_name(n) : bsd_name(n),error);
    if (length>0 && size_t(length)<sizeof item) {
      if (used+size_t(length)>=sizeof text) flush();
      memcpy(text+used,item,length);
      used+=length;
      text[used]=0;
    }
  });
  flush();
}
unsigned startup_generation() {
  const auto id = startup.active.load(std::memory_order_relaxed);
  return id && startup.owner.load() == getpid() ? id : 0;
}
void observe_startup(bool enable) {
  startup.active = 0;
  if (!enable) return;
  const auto id = ++startup.generation;
  startup.stamp = startup.requests = startup.work = 0;
  startup.attr_calls = startup.attr_ns = startup.attr_errors = startup.attr_nofollow = 0;
  startup.attr_missing = 0;
  for (auto& value:startup.groups) value=0;
  startup.common_bits=startup.other_bits=0;
  startup.owner = getpid();
  startup.active = id;
  pthread_t observer;
  if (!create_host_thread(&observer, nullptr, [](void* arg) -> void* {
    unsigned generation = unsigned(reinterpret_cast<uintptr_t>(arg));
    for (unsigned i=0; i<15; ++i) {
      timespec rest{i<5 ? 1 : i<10 ? 3 : 8, 0};
      while (nanosleep(&rest,&rest) && errno == EINTR) {}
      if (startup.active.load() != generation) return nullptr;
      startup.sample(generation);
    }
    startup.active.compare_exchange_strong(generation,0);
    return nullptr;
  }, reinterpret_cast<void*>(uintptr_t(id)))) pthread_detach(observer);
  else startup.active = 0;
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

// A terminal shell uses sigsuspend to wait for command substitution and
// foreground jobs. Observe the child without reaping it. Darwin's own
// sigtramp invokes the shell handler, which must be able to wait4 the child.
namespace {
struct ChildAction {
  uint64_t handler, trampoline;
  uint32_t mask, flags;
};
ChildAction child_action;
thread_local struct ChildReturn {
  uint64_t regs[31], sp, pc, pstate, frame;
} child_return;

bool terminal_signal(Ctx& c, int number, const uint64_t* args) {
  using namespace gen;
  auto& saved = child_return;
  auto& mc = c.uc->uc_mcontext;
  auto* regs = c.x();
  if (number == B_sigreturn && saved.frame && args[0] == saved.frame) {
    ILOG(kLoad, "macOS PTY child return pid %d", proc::self_pid());
    memcpy(regs, saved.regs, sizeof saved.regs);
    mc.pc = saved.pc;
    mc.sp = saved.sp;
    mc.pstate = saved.pstate;
    saved.frame = 0;
    return true;
  }
  if (number == B_sigaction && args[0] == 20) {
    ChildAction before = child_action;
    if (args[1] && vm::range_in_guest(args[1], sizeof child_action))
      memcpy(&child_action, reinterpret_cast<void*>(args[1]), sizeof child_action);
    if (args[2] && vm::range_in_guest(args[2], 16)) {
      uint64_t result[2] = {before.handler, uint64_t(before.mask) | (uint64_t(before.flags) << 32)};
      memcpy(reinterpret_cast<void*>(args[2]), result, sizeof result);
    }
    regs[0] = 0;
    mc.pstate &= ~(1ULL << 29);
    return true;
  }
  // A shell may still have asynchronous startup jobs when it reads
  // the next command. Only look for completed children, never wait
  // for (or reap) a job on the input path.
  const bool input = number == B_read || number == B_read_nocancel;
  if (!input && number != B_sigsuspend && number != B_sigsuspend_nocancel) return false;
  uint64_t trampoline = child_action.trampoline & 0xffffffffffffULL;
  uint64_t handler = child_action.handler & 0xffffffffffffULL;
  if (!input) ILOG(kLoad, "macOS PTY suspend pid %d handler %d trampoline %d", proc::self_pid(),
       int(vm::in_guest(handler)), int(vm::in_guest(trampoline)));
  if (saved.frame || !vm::in_guest(trampoline) || !vm::in_guest(handler) ||
      !vm::range_in_guest(mc.sp - 2048, 2048)) return false;
  siginfo_t si{};
  int status;
  if (input && !terminal_input(static_cast<int>(args[0]))) return false;
  const int options = WEXITED | WNOWAIT | (input ? WNOHANG : WSTOPPED);
  do { status = waitid(P_ALL, 0, &si, options); } while (status < 0 && errno == EINTR);
  if (input && (status < 0 || !si.si_pid)) return false;
  if (status < 0) {
    regs[0] = darwin::EINTR_;
    mc.pstate |= 1ULL << 29;
    return true;
  }
  const auto child = proc::child_pid(si.si_pid);
  if (input && !child) return false;
  saved.sp = mc.sp;
  saved.pc = mc.pc;
  saved.pstate = mc.pstate;
  memcpy(saved.regs, regs, sizeof saved.regs);
  // An interrupted sigsuspend returns EINTR. A completed read retains
  // the byte count and carry flag from the original system call.
  if (!input) {
    saved.pstate |= 1ULL << 29;
    saved.regs[0] = darwin::EINTR_;
  }
  mc.sp -= 2048; // aligned Darwin siginfo, ucontext, mcontext and red zone
  saved.frame = mc.sp + 128;
  memset(reinterpret_cast<void*>(mc.sp), 0, 1920);
  const int code = si.si_code == CLD_STOPPED ? 5 : si.si_code == CLD_KILLED ? 2 :
                   si.si_code == CLD_DUMPED ? 3 : 1;
  int value = code == 1 ? si.si_status : proc::linux_signal_to_darwin(si.si_status);
  int info[] = {20, 0, code, child, int(proc::cred().ruid), value};
  memcpy(reinterpret_cast<void*>(mc.sp), info, sizeof info);
  *reinterpret_cast<uint64_t*>(saved.frame + 48) = saved.frame + 64;
  regs[0] = child_action.handler;
  regs[1] = 30; // UC_FLAVOR
  regs[2] = 20; // Darwin SIGCHLD
  regs[3] = mc.sp;
  regs[4] = saved.frame;
  regs[5] = 0;
  mc.pc = trampoline;
  return true;
}
} // namespace

void reset_terminal_signals() {
  child_action = {};
  child_return.frame = 0;
}

static void dispatch_call(ucontext_t* uc) {
  // XNU MACH_ARM_TRAP_ABSTIME and CONTTIME. mov w16, #-3/-4
  // zero-extends the immediate. Guest sleep is not modelled.
  const uint64_t call = uc->uc_mcontext.regs[16];
  if (call == 0xfffffffdULL || call == 0xfffffffcULL ||
      call == uint64_t(-3) || call == uint64_t(-4)) {
    uc->uc_mcontext.regs[0] = commpage::absolute_time();
    return;
  }
  // Probes go in once the program is past its start (dyld maps over the cache's pages).
  probe_tick();
  if (loader::arm64_application()) loader::bind_main_tlv();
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
#if defined(__OHOS__) && !defined(NDEBUG)
    const bool waiting = proc::launch_main_tid && c.th && c.th->host_tid == proc::launch_main_tid &&
                         n == gen::M_mach_msg2_trap && (a[1] & 2) && (!(a[1] & 0x100) || a[7]);
    if (waiting) proc::main_wait(monotonic_ns());
    const auto pending = startup.enter(c.th ? c.th->host_tid : 0, n, true, a);
    const uint64_t ui_start = ui_wait.begin(c);
    const auto web_start = macos_wait_program ? web_wait.begin() : 0;
    const auto main_call = drag_meter::meter.enter(c.th ? c.th->host_tid : 0);
#endif
    uint64_t kr = mach(c, n, a);
#if defined(__OHOS__) && !defined(NDEBUG)
    if (kr == 37 && (n == gen::M_semaphore_wait_trap || n == gen::M_semaphore_timedwait_trap))
      ILOG(kLoad, "macOS semaphore terminated pid=%d trap=%d", proc::self_pid(), n);
    if (kr && (n==gen::M__kernelrpc_mach_vm_allocate_trap || n==gen::M__kernelrpc_mach_vm_map_trap) &&
        loader::arm64_application() && getenv("MINE_TEST_UI_WAITS")) {
      static std::atomic<unsigned> failures{0};
      if (failures.fetch_add(1,std::memory_order_relaxed)<16)
        ILOG(kLoad,"macOS app VM pid=%d op=%d kr=%d size=%llu flags=%#x",proc::self_pid(),n,int(kr),
             (unsigned long long)a[2],unsigned(a[n==gen::M__kernelrpc_mach_vm_allocate_trap?3:4]));
    }
    if (main_call.start) {
      auto k = drag_meter::Mach;
      if (n == gen::M_mach_msg2_trap || n == gen::M_mach_msg_trap || n == gen::M_mach_msg_overwrite_trap) {
        const auto op = a[1] & 3;
        if (op) k = op == 1 ? drag_meter::Send : op == 2 ? drag_meter::Receive : drag_meter::Rpc;
      } else if (n == gen::M_iokit_user_client_trap) k = drag_meter::IO;
      else if (n == gen::M__kernelrpc_mach_vm_protect_trap)
        k = (a[4] & 16) ? drag_meter::Copy : a[3] ? drag_meter::Maximum : drag_meter::Protect;
      else if (n == gen::M_mach_wait_until_trap || n == gen::M_semaphore_wait_trap ||
               n == gen::M_semaphore_wait_signal_trap || n == gen::M_semaphore_timedwait_trap ||
               n == gen::M_semaphore_timedwait_signal_trap) k = drag_meter::Wait;
      drag_meter::meter.finish(main_call, k, -n, k == drag_meter::Maximum ? unsigned(a[4]) : 0);
    }
    if (waiting) proc::main_wait(0);
    startup.leave(pending);
    // Some Mach traps return handles or times. Only known status
    // results are status codes here, never copy arbitrary return values.
    const bool status=n==gen::M_mach_msg2_trap || n==gen::M_mach_msg_trap ||
        n==gen::M_mach_msg_overwrite_trap || n==gen::M_semaphore_wait_trap ||
        n==gen::M_semaphore_wait_signal_trap || n==gen::M_semaphore_timedwait_trap ||
        n==gen::M_semaphore_timedwait_signal_trap ||
        n==gen::M__kernelrpc_mach_port_insert_member_trap ||
        n==gen::M__kernelrpc_mach_port_extract_member_trap ||
        n==gen::M__kernelrpc_mach_port_move_member_trap;
    trace_completion(true,n,status ? uint32_t(kr) : 0);
    ui_wait.finish(ui_start, n, true, a, n == gen::M_mach_msg2_trap ? uint32_t(kr) : 0);
    if (web_start) web_wait.finish(web_start,c.th ? c.th->host_tid : 0,n,true,a,
        n == gen::M_mach_msg2_trap || n == gen::M_semaphore_timedwait_trap ||
        n == gen::M_semaphore_timedwait_signal_trap ? uint32_t(kr) : 0);
#endif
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
  const auto pending = startup.enter(c.th ? c.th->host_tid : 0, n, false, a);
  uint32_t attr_sample[9];
  if (pending && (n == gen::B_getattrlist || n == gen::B_getattrlistat) &&
      startup.attr_calls.load(std::memory_order_relaxed)%61==0) {
    memset(attr_sample,0,sizeof attr_sample);
    c.sampled_attributes=attr_sample;
  }
  const uint64_t ui_start = ui_wait.begin(c);
  const auto web_start = macos_wait_program && n != gen::B_workq_kernreturn ? web_wait.begin() : 0;
  const uint64_t t0 = measure ? monotonic_ns() : 0;
  const auto main_call = drag_meter::meter.enter(c.th ? c.th->host_tid : 0);
#endif
  if ((n == gen::B_sigsuspend || n == gen::B_sigsuspend_nocancel ||
       n == gen::B_sigreturn || (n == gen::B_sigaction && a[0] == 20)) &&
      has_terminal() && terminal_signal(c, n, a)) return;
  if (n==gen::B_sigreturn && loader::macos_profile() && c.th) {
    auto& thread=c.th->signals;
    if (!a[0] && (a[1]==0x40000000u || a[1]==0x80000000u)) {
      thread.on_stack=a[1]==0x40000000u;
      x[0]=0;
      uc->uc_mcontext.pstate&=~(1ull<<29);
      return;
    }
    const int error=mac_signal::resume(thread,uc->uc_mcontext,a[0],
                                      uc==&c.th->fast_uc ? c.th->fast_q : nullptr);
    if (error) {
      x[0]=error;
      uc->uc_mcontext.pstate|=1ull<<29;
    }
    return; // preserve the resumed x0 and carry flag
  }
  Sys r = bsd(c, n, a);
#if defined(__OHOS__) && !defined(NDEBUG)
  if (main_call.start) drag_meter::meter.finish(main_call, drag_meter::Bsd, n);
  if (pending && (n == gen::B_getattrlist || n == gen::B_getattrlistat))
    startup.attribute(pending, a[n == gen::B_getattrlist ? 4 : 5], r.err);
  if (c.sampled_attributes && !r.err) startup.mask(attr_sample);
  startup.leave(pending);
  trace_completion(false,n,unsigned(r.err));
  ui_wait.finish(ui_start, n, false, a, r.err);
  if (web_start) web_wait.finish(web_start,c.th ? c.th->host_tid : 0,n,false,a,r.err);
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
    if (r.v0 && (n == gen::B_read || n == gen::B_read_nocancel) && has_terminal())
      terminal_signal(c, n, a);
  }
}

// Includes fast SVC, SIGSYS and guest SVC breakpoints. The inner call
// releases all kernel locks before the exit check, including early returns.
void dispatch(ucontext_t* uc) {
  proc::stay_if_ending();
  dispatch_call(uc);
  proc::stay_if_ending();
}

void guest_crashed(int sig) {
  logf("ikernel: guest process ends on signal %d", sig);
  proc::on_exit(proc::linux_signal_to_darwin(sig));
  signal(sig, SIG_DFL);
  raise(sig);  // the parent's wait sees the signal
  _exit(128 + sig);
}

}  // namespace idroid::trap
