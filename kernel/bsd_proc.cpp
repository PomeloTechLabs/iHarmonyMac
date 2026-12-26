// SPDX-License-Identifier: GPL-3.0-or-later

// proc_info: the queries about this process that libSystem, libdispatch and Foundation
// make about themselves.
#include <unistd.h>

#include <cstring>
#include <ctime>

#include "darwin.h"
#include "host_memory.h"
#include "loader.h"
#include "mac_abi.h"
#include "mac_task_metrics.h"
#include "mac_proc_identity.h"
#include "path.h"
#include "log.h"
#include "trap.h"
#include "proc.h"

namespace idroid {
extern char g_exe_path[1024];
}

namespace idroid::trap {
namespace {

namespace d = idroid::darwin;

const char* exe_name(const char* path) {
  const char* s = strrchr(path, '/');
  return s ? s + 1 : path;
}

time_t g_start = time(nullptr);

Sys copy_out(uint64_t buf, uint64_t cap, const void* src, size_t len) {
  if (cap < len) return Sys::fail(d::ENOMEM_);
  memcpy(reinterpret_cast<void*>(buf), src, len);
  return Sys::ok(len);
}

}  // namespace

// proc_info_extended_id(callnum, pid, flavor, flags, ext_id, arg, buffer, buffersize): the
// same queries, answered only if the pid still names the process the caller means
// (PIF_COMPARE_IDVERSION 1: ext_id is its idversion; PIF_COMPARE_UNIQUEID 2: its unique
// id). Guest pids are unique within one boot. Exec advances the macOS idversion.
Sys proc_info(Ctx&, const uint64_t* a);
Sys proc_info_extended_id(Ctx& c, const uint64_t* a) {
  uint32_t flags = static_cast<uint32_t>(a[3]);
  if ((flags & 3) == 3) return Sys::fail(d::EINVAL_);
  if (static_cast<int>(a[0]) == 2) {
    int32_t pid = static_cast<int32_t>(a[1]) ? static_cast<int32_t>(a[1]) : proc::self_pid();
    if (((flags & 1) && a[4] != proc::pidversion_of(pid)) ||
        ((flags & 2) && a[4] != static_cast<uint64_t>(pid))) return Sys::fail(d::ESRCH_);
  }
  const uint64_t b[6] = {a[0], a[1], a[2], a[5], a[6], a[7]};
  return proc_info(c, b);
}

// proc_info(callnum, pid, flavor, arg, buffer, buffersize)
Sys proc_info(Ctx&, const uint64_t* a) {
  int call = static_cast<int>(a[0]);
  int pid = static_cast<int>(a[1]);
  int flavor = static_cast<int>(a[2]);
  uint64_t buf = a[4], cap = a[5];
  int self = proc::self_pid();
  int32_t target_ppid = 0;
  char target_path[sizeof(g_exe_path)] = {};
  uint8_t target_uuid[16] = {};
  // Bind both UUID and statistics to the same executable. As with PIDINFO,
  // unavailable or unauthorized counters stay zero.
  const bool taskinfo_query = call == 2 && (flavor == 2 || flavor == 4 || flavor == 12);
  const uint64_t ticket = (taskinfo_query || call == 9) && loader::macos_profile()
      ? proc::stats_ticket(taskinfo_query && !pid ? self : pid) : 0;
  if (call == 2) {
    // Any process in the table: answers are about it (`self` below means the target).
    int32_t t = pid ? pid : self;
    if (!proc::path_of(t, target_path, sizeof target_path, target_uuid)) return Sys::fail(d::ESRCH_);
    target_ppid = proc::ppid_of(t);
    self = t;
    pid = t;
  }
  switch (call) {
    case 1: {  // LISTPIDS
      if (loader::macos_profile()) return proc::list_guest_pids(pid, flavor, buf, static_cast<uint32_t>(cap));
      if (!buf) return Sys::ok(4 * 64);
      int32_t p = self;
      return copy_out(buf, cap, &p, 4);
    }
    case 2: {  // PIDINFO
      if (pid != self && pid != 0) return Sys::fail(d::ESRCH_);
      proc::Cred cr{};
      proc::cred_of_pid(pid, &cr);  // the target's ids
      // Darwin proc_taskallinfo is proc_bsdinfo followed by proc_taskinfo.
      // Keep the target PID and credentials consistent across all three queries.
      const bool desktop = loader::macos_profile();
      proc::BsdState state{uint32_t(self), 2, 0x10, 0, 0, uint64_t(g_start), 0};
      if (desktop && (flavor == 2 || flavor == 3 || flavor == 13 || flavor == 18) &&
          !proc::bsd_state(self, state)) return Sys::fail(d::ESRCH_);
      auto bsdinfo = [&](uint8_t* b) {
        uint32_t v[12] = {state.flags, state.status, 0, static_cast<uint32_t>(self),
                          static_cast<uint32_t>(target_ppid), cr.euid, cr.egid, cr.ruid, cr.rgid,
                          cr.svuid, cr.svgid};
        memcpy(b, v, sizeof v);
        strncpy(reinterpret_cast<char*>(b + 48), exe_name(target_path), 16);
        strncpy(reinterpret_cast<char*>(b + 64), exe_name(target_path), 32);
        memcpy(b + 100, &state.pgid, 4);
        memcpy(b + 108, &state.tty, 4);
        memcpy(b + 112, &state.foreground, 4);
        memcpy(b + 120, &state.seconds, 8);
        memcpy(b + 128, &state.microseconds, 8);
      };
      auto taskinfo = [&](uint8_t* b) {
        if (desktop) {
          proc::TaskMetrics m{};
          if (proc::read_task_metrics(ticket, m)) m.taskinfo(b);
          return;
        }
        uint64_t vsz = 1ull << 32, rsz = 64ull << 20;
        memcpy(b, &vsz, 8);
        memcpy(b + 8, &rsz, 8);
      };
      switch (flavor) {
        case 2: {  // PROC_PIDTASKALLINFO (iDroid bc3d328)
          uint8_t b[136 + 96] = {};
          bsdinfo(b);
          taskinfo(b + 136);
          return copy_out(buf, cap, b, sizeof b);
        }
        case 3: {  // PROC_PIDTBSDINFO
          uint8_t b[136] = {};
          bsdinfo(b);
          return copy_out(buf, cap, b, sizeof b);
        }
        case 13: {  // PROC_PIDT_SHORTBSDINFO
          uint8_t b[64] = {};
          uint32_t v[4] = {static_cast<uint32_t>(self), static_cast<uint32_t>(target_ppid),
                           state.pgid, state.status};
          memcpy(b, v, 16);
          strncpy(reinterpret_cast<char*>(b + 16), exe_name(target_path), 16);
          uint32_t tail[7] = {state.flags, cr.euid, cr.egid, cr.ruid, cr.rgid, cr.svuid, cr.svgid};
          memcpy(b + 32, tail, sizeof tail);
          return copy_out(buf, cap, b, sizeof b);
        }
        case 11: {  // PROC_PIDPATHINFO: copies the NUL-terminated path and returns 0
          // Present the same bundle name as dyld and F_GETPATH. Keep the
          // stored image path for code identity and the audit token.
          const char* name=desktop && target_ppid==1 && cr.ruid==501 && cr.euid==501 ?
              idroid::mac_abi::launch_executable(target_path,path::logical_guest_path(target_path)) : target_path;
          size_t len = strlen(name) + 1;
          if (cap < len) return Sys::fail(d::ENOMEM_);
          memcpy(reinterpret_cast<void*>(buf), name, len);
          return Sys::ok(0);
        }
        case 18: {  // PROC_PIDT_BSDINFOWITHUNIQID: proc_bsdinfo + proc_uniqidentifierinfo
          uint8_t b[192] = {};
          bsdinfo(b);
          mac_process::identity(b, target_uuid, self, target_ppid,
                                desktop ? proc::pidversion_of(self) : 0, desktop);
          return copy_out(buf, cap, b, sizeof b);
        }
        case 17: {  // PROC_PIDUNIQIDENTIFIERINFO: uuid, uniqueid, puniqueid, idversion
          uint8_t b[56] = {};
          mac_process::identity(b, target_uuid, self, target_ppid, proc::pidversion_of(self), desktop);
          return copy_out(buf, cap, b, sizeof b);
        }
        case 4: {  // PROC_PIDTASKINFO
          uint8_t b[96] = {};
          taskinfo(b);
          return copy_out(buf, cap, b, sizeof b);
        }
        case 12: {  // PROC_PIDWORKQUEUEINFO
          if (!desktop) return Sys::fail(d::ENOTSUP_);
          proc::WorkqueueInfo info{};
          if (!proc::read_workqueue_info(ticket, info)) return Sys::fail(d::EPERM_);
          return copy_out(buf, cap, &info, sizeof info);
        }
        case 30: {  // PROC_PIDPLATFORMINFO: the platform the binary was built for
          uint32_t platform = loader::macos_profile() ? 1 : 2;  // PLATFORM_MACOS or PLATFORM_IOS
          return copy_out(buf, cap, &platform, 4);
        }
        case 20: {  // PROC_PIDCOALITIONINFO: resource and jetsam coalition ids, then reserved
          uint64_t b[5] = {1, 2, 0, 0, 0};
          if (loader::macos_profile() && !proc::coalitions_of_pid(pid, b))
            return Sys::fail(d::ESRCH_);
          return copy_out(buf, cap, b, sizeof b);
        }
        default:
          if (flavor == 24 || flavor == 25) return Sys::fail(d::ESRCH_);  // no exit reason yet
          ILOG(kMissing, "proc_info pidinfo flavor %d", flavor);
          return Sys::fail(d::ENOTSUP_);
      }
    }
    case 9: {  // PIDRUSAGE (proc_pid_rusage): rusage_info_v0..v6
      using proc::rusage_sizes;
      if (flavor < 0 || flavor > 6) return Sys::fail(d::EINVAL_);
      uint8_t uuid[16] = {};
      if (!proc::path_of(pid, nullptr, 0, uuid)) return Sys::fail(d::ESRCH_);
      uint8_t info[rusage_sizes[6]] = {};
      proc::TaskMetrics m{};
      if (proc::read_task_metrics(ticket, m)) m.rusage(info);
      memcpy(info, uuid, sizeof uuid);
      if (!buf || copy_local(reinterpret_cast<void*>(buf), info, rusage_sizes[flavor]) != rusage_sizes[flavor])
        return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 7: {  // TERMINATE
      if (!loader::macos_profile()) return Sys::fail(d::ENOTSUP_);
      if (pid <= 0) return Sys::fail(d::EINVAL_);
      return proc::signal_by_token(pid, proc::pidversion_of(pid), 15, true);
    }
    case 17:  // SIGNAL_AUDITTOKEN
    case 18:  // TERMINATE_AUDITTOKEN
    case 19:  // DELEGATE_SIGNAL
    case 20: {  // DELEGATE_TERMINATE
      if (!loader::macos_profile()) return Sys::fail(d::ENOTSUP_);
      const bool delegate = call >= 19;
      const bool terminate = call == 18 || call == 20;
      if (delegate) {
        char value[8];
        // The initial bootstrap process is the broker for launchctl. Do not
        // accept this privileged role from an entitlement on a user-supplied job.
        if (self != 1 || proc::self_pidversion() != 1 || proc::cred().euid ||
            strcmp(g_exe_path, "/sbin/launchd") ||
            !entitlement(g_exe_path, "com.apple.private.delegate-signals", value, sizeof value) ||
            strcmp(value, "true")) return Sys::fail(d::EPERM_);
      }
      uint32_t tokens[16];
      const size_t size = delegate ? sizeof tokens : sizeof tokens / 2;
      if (!buf || cap != size) return Sys::fail(d::EINVAL_);
      if (copy_local(tokens, reinterpret_cast<const void*>(buf), size) != static_cast<ssize_t>(size))
        return Sys::fail(d::EFAULT_);
      const auto* target = tokens + (delegate ? 8 : 0);
      // Keep graceful termination independent of activity bookkeeping.
      const auto result = proc::signal_by_token(static_cast<int32_t>(target[5]), target[7],
                                                terminate ? 15 : flavor, terminate,
                                                delegate ? tokens : nullptr);
      ILOG(kLoad, "macOS proc_info %d sender %d target %u version %u result %d", call,
           self, target[5], target[7], result.err);
      return result;
    }
    case 8:   // DIRTYCONTROL
      if (loader::macos_profile()) return proc::dirty_control(pid, flavor, static_cast<uint32_t>(a[3]));
      return Sys::ok();
    case 5:   // SETCONTROL
    case 0xf: // SET_DYLD_IMAGES
    case 0xe: // UDATA_INFO
      return Sys::ok();
    default:
      ILOG(kMissing, "proc_info call %d flavor %d", call, flavor);
      return Sys::fail(d::ENOTSUP_);
  }
}

}  // namespace idroid::trap
