// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <charconv>
#include <cstring>
#include <ctime>
#include <unistd.h>

// Included after mine/kinfo_abi.h. No host PID, pointers, arguments or
// environment are exported, even when the caller asks for every process.
namespace idroid::mac_process {
static_assert(sizeof(kinfo_proc) == 648);
static_assert(offsetof(kinfo_proc, kp_eproc) + offsetof(eproc, saved_uid) == 396);
static_assert(offsetof(extern_proc, p_comm) == 243);
static_assert(offsetof(eproc, e_tdev) == 276 && offsetof(eproc, e_flag) == 316);

enum Selector { All, Pid, Group, Session, Terminal, Uid, Ruid };
inline bool valid(unsigned n, int selector) {
  return (n == 3 && selector == All) || (n == 4 && selector >= All && selector <= Ruid);
}

template<class P> int group(const P& p) { return p.pgid ? p.pgid : 1; }
template<class P> int session(const P& p) { return p.sid ? p.sid : 1; }
template<class P> int device(const P& p) { return p.tty_inode ? p.tty_dev : -1; }
template<class P> int state(const P& p) {
  return p.exited ? 5 : p.suspend_count > 0 ? 4 : 2; // SZOMB, SSTOP, SRUN
}

// KERN_PROC_SESSION takes a PID. Resolve it to its session under the
// same table lock as the scan, before calling matches().
template<class P> bool matches(const P& p, int selector, int id) {
  if (!p.used || p.pid <= 0) return false;
  switch (selector) {
    case All: return true;
    case Pid: return p.pid == id;
    case Group: return group(p) == id;
    case Session: return session(p) == id;
    case Terminal: return p.tty_inode && device(p) == id;
    case Uid: return p.cred.euid == uint32_t(id);
    case Ruid: return p.cred.ruid == uint32_t(id);
    default: return false;
  }
}

// /proc/<pid>/stat uses host boot ticks, not elapsed guest boot time.
struct Clock {
  uint64_t epoch_us, hz;
  static Clock sample() {
    timespec real{}, up{};
    const long ticks = sysconf(_SC_CLK_TCK);
    if (ticks <= 0 || clock_gettime(CLOCK_BOOTTIME, &up) ||
        clock_gettime(CLOCK_REALTIME, &real) || real.tv_sec <= up.tv_sec) return {};
    return {uint64_t(real.tv_sec - up.tv_sec) * 1000000 +
            uint64_t(real.tv_nsec / 1000) - uint64_t(up.tv_nsec / 1000), uint64_t(ticks)};
  }
  uint64_t start_us(uint64_t ticks) const {
    if (!ticks || !hz || !epoch_us) return 0;
    return epoch_us + ticks / hz * 1000000 + ticks % hz * 1000000 / hz;
  }
};

struct Row {
  int32_t pid, ppid, pgid, status, tty, foreground, flags;
  uint32_t ruid, euid, svuid, rgid, egid, svgid;
  uint64_t ticks;
  char name[17];

  template<class P> void capture(const P& p, int parent) {
    pid = p.pid;
    ppid = parent;
    pgid = group(p);
    status = state(p);
    tty = device(p);
    foreground = p.tty_inode ? p.tty_fg : -1;
    flags = (p.tty_inode ? 1 : 0) | (pid == session(p) ? 2 : 0);
    ruid = p.cred.ruid;
    euid = p.cred.euid;
    svuid = p.cred.svuid;
    rgid = p.cred.rgid;
    egid = p.cred.egid;
    svgid = p.cred.svgid;
    ticks = p.start_ticks;
    const char* slash = strrchr(p.path, '/');
    const char* base = slash ? slash + 1 : p.path;
    const size_t n = strnlen(base, sizeof name - 1);
    memcpy(name, base, n);
    name[n] = 0;
  }

  void pack(kinfo_proc& info, const Clock& clock) const {
    memset(&info, 0, sizeof info);
    auto& p = info.kp_proc;
    auto& e = info.kp_eproc;
    const uint64_t us = clock.start_us(ticks);
    p.p_starttime = {int64_t(us / 1000000), int32_t(us % 1000000), 0};
    p.p_pid = pid;
    p.p_stat = int8_t(status);
    p.p_flag = 4 | (tty != -1 ? 2 : 0);
    memcpy(p.p_comm, name, strlen(name));
    e.e_ppid = ppid;
    e.e_pgid = pgid;
    e.e_tdev = tty;
    e.e_tpgid = foreground;
    e.e_flag = flags;
    e.real_uid = ruid;
    e.effective_uid = euid;
    e.saved_uid = svuid;
    e.real_gid = rgid;
    e.saved_gid = svgid;
    e.group_count = 1;
    e.groups[0] = egid;
  }
};

// A read-only statistics ticket is bound to a single executable. The
// permission check is repeated on every use, including after transfer.
template<class P> uint64_t ticket(const P& caller, const P& p, uint32_t uid) {
  if (!p.used || p.exited || p.pid <= 0) return 0;
  if (p.pid != caller.pid && (p.deny_attach || caller.sandboxed ||
      (uid && (p.cred.ruid != uid || p.cred.euid != uid || p.cred.svuid != uid)))) return 0;
  return uint64_t(uint32_t(p.pid)) | (uint64_t(1u + p.execs.load()) << 32);
}

// ARM64 TASK_BASIC_INFO_64_2 is packed to 4-byte alignment. In particular
// its first size is at offset 4, unlike MACH_TASK_BASIC_INFO.
inline unsigned basic(const int32_t* mach, int32_t* dst, unsigned cap) {
  if (cap < 10) return 0;
  dst[0] = mach[11];
  memcpy(dst + 1, mach, 16);
  memcpy(dst + 5, mach + 6, 20);
  return 10;
}

// Host ticks account for the runtime threads servicing this guest too.
// The comm field may contain spaces or parentheses.
inline unsigned times(const char* stat, uint64_t hz, int32_t* dst, unsigned cap) {
  const char* p = strrchr(stat, ')');
  if (cap < 4 || !hz || hz > 1000000 || !p || p[1] != ' ') return 0;
  p += 2;
  for (unsigned field = 3; field <= 15; ++field) {
    const auto* end = strchr(p, ' ');
    if (!end || end == p) return 0;
    if (field >= 14) {
      uint64_t ticks;
      auto result = std::from_chars(p, end, ticks);
      if (result.ec != std::errc{} || result.ptr != end || ticks / hz > INT32_MAX) return 0;
      *dst++ = int32_t(ticks / hz);
      *dst++ = int32_t((ticks % hz) * 1000000 / hz);
    }
    p = end + 1;
  }
  return 4;
}
} // namespace idroid::mac_process
