// SPDX-License-Identifier: GPL-3.0-or-later
// Included by proc.cpp. Guest group IDs are never Linux wait selectors.
// Darwin LP64 timevals have 32-bit microseconds; ru_maxrss is in bytes.
// Host accounting includes runtime work on behalf of the guest process.
struct GuestUsage {
  struct Time { int64_t seconds; int32_t microseconds; int32_t pad; } user, system;
  int64_t maxrss, ixrss, idrss, isrss, minflt, majflt, nswap, inblock, oublock;
  int64_t msgsnd, msgrcv, nsignals, nvcsw, nivcsw;
};
static_assert(sizeof(GuestUsage) == 144);
static bool copy_usage(uint64_t dest, const struct rusage& host) {
  const GuestUsage value{
    {host.ru_utime.tv_sec, static_cast<int32_t>(host.ru_utime.tv_usec), 0},
    {host.ru_stime.tv_sec, static_cast<int32_t>(host.ru_stime.tv_usec), 0},
    host.ru_maxrss * 1024LL, host.ru_ixrss, host.ru_idrss, host.ru_isrss,
    host.ru_minflt, host.ru_majflt, host.ru_nswap, host.ru_inblock, host.ru_oublock,
    host.ru_msgsnd, host.ru_msgrcv, host.ru_nsignals, host.ru_nvcsw, host.ru_nivcsw};
  return vm::range_in_guest(dest, sizeof value) &&
         copy_local(reinterpret_cast<void*>(dest), &value, sizeof value) == sizeof value;
}

namespace {
struct ChildInfo {
  int32_t signo, error, code, pid;
  uint32_t uid;
  int32_t status;
  uint64_t addr, value;
  int64_t band;
  uint64_t pad[7];
};
static_assert(sizeof(ChildInfo) == 104 && offsetof(ChildInfo, status) == 20);

struct ChildRequest {
  int32_t pid;
  int64_t group;  // -1 any, 0 current, positive explicit (including 1)
  int events;
  bool peek, nohang;
  uint64_t info, status, usage;

  bool matches(const Proc& p) const {
    if (!p.used || p.orphan.failed_spawn || mine::orphans::parent(p) != self().pid) return false;
    if (pid && p.pid != pid) return false;
    const auto pgid = group ? group : mac_process::group(self());
    return pgid < 0 || mac_process::group(p) == pgid;
  }
};

template<class T> bool child_copy(uint64_t address, const T& data) {
  return vm::range_in_guest(address, sizeof data) &&
         copy_local(reinterpret_cast<void*>(address), &data, sizeof data) == sizeof data;
}

// Linux waitid also accepts an optional fifth rusage pointer. Read the
// actual accounting together with WNOWAIT so even a bad second output
// buffer leaves the status available to another call.
int child_observe(pid_t host, int events, siginfo_t& info, rusage* usage) {
  int rc;
  do {
    int flags = events | WNOHANG | WNOWAIT;
    rc = usage ? int(syscall(SYS_waitid, P_PID, host, &info, flags, usage))
               : ::waitid(P_PID, host, &info, flags);
  } while (rc < 0 && errno == EINTR);
  return rc < 0 ? errno : 0;
}

int child_status(const Proc& p, const siginfo_t& host, ChildInfo& out) {
  out.signo = 20;  // Darwin SIGCHLD
  out.pid = p.pid;
  out.uid = p.cred.ruid;
  out.code = host.si_code;
  if (out.code == CLD_EXITED) {
    // A guest crash can arrive as a normal host _exit. Use the guest's
    // untruncated status whenever on_exit already published it.
    int st = p.exited ? p.status : ((host.si_status & 255) << 8);
    if (st & 127) {
      out.code = (st & 128) ? CLD_DUMPED : CLD_KILLED;
      out.status = st & 127;
    } else out.status = uint32_t(st) >> 8;
    return st;
  }
  out.status = linux_signal_to_darwin(host.si_status);
  if (out.code == CLD_KILLED || out.code == CLD_DUMPED)
    return (out.status & 127) | (out.code == CLD_DUMPED ? 128 : 0);
  return (out.status << 8) | 127;
}

struct ChildKey { int slot; int32_t pid; pid_t host; };

// Serialize observation, copyout and consumption per parent with the
// orphan collector. Hold no process table lock during a guest copy, a
// scan of host children or a blocking wait. A late host exit without
// on_exit (e.g. SIGKILL) is detected by the bounded rescan.
trap::Sys wait_children(const uint64_t* args, bool report) {
  using trap::Sys;
  ChildRequest request{};
  const int32_t selector = args[0];
  const int flags = args[report ? 3 : 2];
  request.nohang = flags & 1;
  if (report) {
    const int32_t id = args[1];
    if (selector < 0 || selector > 2 || (selector == 1 && id <= 0) ||
        (selector == 2 && id < 0) || (flags & ~0x3d) || !(flags & 0x1d))
      return Sys::fail(d::EINVAL_);
    request.pid = selector == 1 ? id : 0;
    request.group = selector == 2 ? id : -1;
    request.info = args[2];
    if (flags & 4) request.events |= WEXITED;
    if (flags & 8) request.events |= WSTOPPED;
    if (flags & 16) request.events |= WCONTINUED;
    request.peek = flags & 32;
  } else {
    request.pid = selector > 0 ? selector : 0;
    request.group = selector == 0 ? 0 : selector < -1 ? -int64_t(selector) : -1;
    request.status = args[1];
    request.usage = args[3];
    request.events = WEXITED | ((flags & 2) ? WSTOPPED : 0);
  }
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
  if (self_pid() > 1 && !request.nohang) ipc::watch_service_sleep();
#endif
  auto& seq = g->child_changes[g_self];
  ChildKey children[kMaxProcs];
  for (;;) {
    uint32_t seen;
    bool live = false, exiting = false;
    int task = -1, retired = 0;
    {
      CoalitionNotifications notes;
      shm::Hold consume(g->child_wait[g_self]);
      int count = 0;
      {
        shm::Hold table(g->lock);
        if (!request.nohang && !seq.load(std::memory_order_relaxed)) seq.store(1);
        seen = seq.load(std::memory_order_acquire);
        for (int i = 0; i < kMaxProcs; ++i) {
          const auto& p = g->procs[i];
          if (!request.matches(p)) continue;
          if (p.orphan.spawn_pending || p.host_pid <= 1 || !request.events) live = true;
          else {
            children[count++] = {i, p.pid, p.host_pid};
            exiting |= p.exited;
          }
          if (request.pid) break;
        }
      }
      // launchd usually has many live children and no reported change.
      // A non-consuming hint avoids a syscall for every idle child.
      if (count > 1) {
        siginfo_t any{};
        if (!::waitid(P_ALL, 0, &any, request.events | WNOWAIT | WNOHANG)) {
          if (!any.si_pid) { live = true; count = 0; }
          for (int i = 1; i < count; ++i) {
            if (children[i].host != any.si_pid) continue;
            std::swap(children[i], children[0]);
            break;
          }
        }
      }
      for (int i = 0; i < count; ++i) {
        const auto key = children[i];
        siginfo_t host{};
        rusage usage{};
        const int error = child_observe(key.host, request.events, host, request.usage ? &usage : nullptr);
        if (error == ECHILD) {
          // Guest adoption can precede Linux reparenting.
          shm::Hold table(g->lock);
          const auto& p = g->procs[key.slot];
          if (p.pid == key.pid && p.orphan.adopted && request.matches(p)) live = true;
          continue;
        }
        if (error) return Sys::fail(d::err(error));
        if (host.si_pid != key.host) { live = true; continue; }
        auto& p = g->procs[key.slot];
        auto current = [&] {
          return p.pid == key.pid && p.host_pid == key.host && !p.orphan.spawn_pending && request.matches(p);
        };
        ChildInfo output{};
        int status;
        {
          shm::Hold table(g->lock);
          if (!current()) continue;
          status = child_status(p, host, output);
        }
        if ((report && !child_copy(request.info, output)) ||
            (request.status && !child_copy(request.status, status)) ||
            (request.usage && !copy_usage(request.usage, usage))) return Sys::fail(d::EFAULT_);
        if (request.peek) return Sys::ok();
        const int event = host.si_code == CLD_CONTINUED ? WCONTINUED :
                          host.si_code == CLD_STOPPED || host.si_code == CLD_TRAPPED ? WSTOPPED : WEXITED;
        shm::Hold table(g->lock);
        if (!current()) continue;
        // A stop might already have turned into an exit. Consume only
        // the selected class, never waitpid(-1) or a different event.
        siginfo_t taken{};
        int rc;
        do { rc = ::waitid(P_PID, key.host, &taken, event | WNOHANG); }
        while (rc < 0 && errno == EINTR);
        if (rc < 0 && errno == ECHILD) continue;
        if (rc < 0) return Sys::fail(d::err(errno));
        if (taken.si_pid != key.host) { live = true; continue; }
        if (event != WEXITED) return Sys::ok(report ? 0 : key.pid);
        shm::note_host_dead(key.host);
        p.status = status;
        mark_exited(p, notes);
        if (g->identity_pid == p.pid) {
          g->identity_pid = 0;
          shm::wake_all(&g->identity_epoch);
        }
        task = reap_locked(p);
        retired = key.pid;
        break;
      }
    }
    if (retired) {
      if (task >= 0) ipc::task_destroy(task, retired);
      return Sys::ok(report ? 0 : retired);
    }
    if (!live) return Sys::fail(d::ECHILD_);
    if (request.nohang) {
      if (report && !child_copy(request.info, ChildInfo{})) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    shm::wait(&seq, seen, exiting ? 1000000 : 50000000);
  }
}
}  // namespace

trap::Sys wait_id(const uint64_t* a) { return wait_children(a, true); }
