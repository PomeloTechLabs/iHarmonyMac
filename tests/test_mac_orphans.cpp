// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_orphans.h"

#include <cassert>
#include <cerrno>
#include <unistd.h>

namespace {
struct Proc {
  int pid, ppid, host_pid;
  bool used = true, exited = false;
  mine::orphans::State orphan{};
};

void failed_spawn(bool guest_reaped) {
  using namespace mine::orphans;
  const auto pid = fork();
  assert(pid >= 0);
  if (!pid) _exit(127);
  siginfo_t info{};
  assert(!waitid(P_PID, pid, &info, WEXITED | WNOWAIT) && info.si_pid == pid);
  Proc p{51,50,pid,true,true};
  assert(!monitor(p, 50) && !collect(p,50,51,pid,0));
  p.orphan.failed_spawn=true;
  assert(monitor(p,50) && !monitor(p,1));
  assert(!collect(p,1,51,pid,0) && !collect(p,50,52,pid,0) && !collect(p,50,51,pid+1,0));
  if (guest_reaped) assert(waitpid(pid,nullptr,0)==pid);
  assert(collect(p,50,51,pid,0)==!guest_reaped);
  assert(!collect(p,50,51,pid,0));
}

// An intermediate process spawns a worker and exits without waiting.
// Hold the worker alive until its new parent has checked its identity.
void exercise(bool guest_waits) {
  using namespace mine::orphans;
  int ready[2], go[2];
  assert(!pipe(ready) && !pipe(go));
  const pid_t owner = fork();
  assert(owner >= 0);
  if (!owner) {
    close(ready[0]);
    close(go[1]);
    const pid_t worker = fork();
    if (!worker) {
      close(ready[1]);
      char byte{};
      _exit(read(go[0], &byte, 1) == 1 ? 23 : 24);
    }
    _exit(worker > 0 && write(ready[1], &worker, sizeof worker) == sizeof worker ? 0 : 1);
  }
  close(ready[1]);
  close(go[0]);
  int status = 0;
  pid_t worker = 0;
  assert(read(ready[0], &worker, sizeof worker) == sizeof worker && worker > 1);
  close(ready[0]);
  assert(waitpid(owner, &status, 0) == owner && WIFEXITED(status) && !WEXITSTATUS(status));
  Proc procs[] = {{1, 0, getpid()}, {50, 1, owner}, {51, 50, worker},
                  {52, 51, 99}, {53, 50, 100, false}, {54, 50, 101, true, true}};
  auto& w = procs[2];
  assert(!adopt(procs, 1) && !adopt(procs, 0));
  assert(adopt(procs, 50) == 2 && !adopt(procs, 50));
  assert(parent(w) == 1 && w.ppid == 50 && monitor(w, 1) && !monitor(w, 50));
  assert(!monitor(procs[3], 1) && !monitor(procs[4], 1) && monitor(procs[5], 1));
  assert(!collect(w, 1, 51, worker, 5));
  siginfo_t si{};
  assert(!waitid(P_PID, worker, &si, WEXITED | WNOWAIT | WNOHANG) && !si.si_pid);
  assert(write(go[1], "x", 1) == 1);
  close(go[1]);
  assert(!waitid(P_PID, worker, &si, WEXITED | WNOWAIT));
  assert(si.si_pid == worker && si.si_code == CLD_EXITED && si.si_status == 23);
  w.exited = true;
  assert(!collect(w, 1, 51, worker, 100));
  assert(!collect(w, 1, 51, worker, 2000000099ULL));
  assert(!collect(w, 2, 51, worker, 2000000100ULL));
  assert(!collect(w, 1, 52, worker, 2000000100ULL));
  assert(!collect(w, 1, 51, worker + 1, 2000000100ULL));
  if (guest_waits) {
    assert(waitpid(worker, &status, 0) == worker && WEXITSTATUS(status) == 23);
  }
  assert(collect(w, 1, 51, worker, 2000000100ULL) == !guest_waits);
  assert(waitpid(worker, &status, WNOHANG) == -1 && errno == ECHILD);
}
}

int main() {
  assert(!mine::orphans::enable());
  exercise(true);
  exercise(false);
  failed_spawn(true);
  failed_spawn(false);
}
