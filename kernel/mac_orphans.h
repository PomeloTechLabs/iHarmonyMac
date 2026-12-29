// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <sys/prctl.h>
#include <sys/wait.h>

namespace mine::orphans {

// Only the host process running guest init opts in, before any guest
// children exist. Never assume the kernel accepted this relationship.
inline int enable() {
  return prctl(PR_SET_CHILD_SUBREAPER, 1UL, 0UL, 0UL, 0UL);
}

// All accesses below are under the guest process table lock. Keep the
// original parent immutable for launch provenance and permission checks.
struct State {
  bool adopted;
  bool failed_spawn;  // No PID was returned to the guest for this child.
  bool spawn_pending; // Child may bind its host PID before the parent commits.
  uint64_t exit_seen;
};

template<class Process>
int parent(const Process& p) {
  return p.orphan.adopted ? 1 : p.ppid;
}

template<class Processes>
unsigned adopt(Processes& processes, int departing) {
  if (departing <= 1) return 0;
  unsigned changed = 0;
  for (auto& p : processes) {
    // Include an exited child whose original parent never waited for it.
    if (!p.used || p.pid <= 1 || p.pid == departing || parent(p) != departing) continue;
    p.orphan.adopted = true;
    p.orphan.spawn_pending = false;  // No spawning parent left to commit.
    p.orphan.exit_seen = 0;
    ++changed;
  }
  return changed;
}

template<class Process>
bool monitor(const Process& p, int caller) {
  return p.used && p.host_pid > 0 && parent(p) == caller &&
         (!p.exited || p.orphan.adopted || p.orphan.failed_spawn);
}

// Called only after waitid(WEXITED | WNOWAIT) confirms this host child is
// dead. Give the guest monitor time to deliver NOTE_EXIT and launchd to
// call wait4. For unmanaged jobs it often never does. Time alone never
// releases a slot. The caller must successfully reap the exact child.
template<class Process>
bool collect(Process& p, int caller, int guest, int host, uint64_t now) {
  if (guest <= 1 || host <= 1 || !p.used || !p.exited || parent(p) != caller ||
      p.host_pid != host || p.pid != guest) return false;
  // Only a successful spawn may have a guest waiter. A failed launch
  // needs no adoption or grace period, but still requires an exact reap.
  if (p.orphan.failed_spawn) return waitpid(host, nullptr, WNOHANG) == host;
  if (caller != 1 || !p.orphan.adopted || !now) return false;
  auto& seen = p.orphan.exit_seen;
  if (!seen || now < seen) seen = now;
  if (now - seen < 2000000000ULL) return false;
  int status = 0;
  return waitpid(host, &status, WNOHANG) == host &&
         (WIFEXITED(status) || WIFSIGNALED(status));
}

}  // namespace mine::orphans
