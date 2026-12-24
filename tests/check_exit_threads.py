#!/usr/bin/env python3
"""Exercise iKernel exit ownership and trap boundaries with simulated Mach wakeups."""
from pathlib import Path
import subprocess


def section(source, start, end):
    if source.count(start) != 1:
        raise ValueError(f"expected one {start}")
    pos = source.index(start)
    return source[pos:source.index(end, pos)]


def main():
    root = Path(__file__).resolve().parents[1]
    kernel = root / "kernel"
    build = root / "build/host-tests"
    build.mkdir(parents=True, exist_ok=True)
    proc = (kernel / "proc.cpp").read_text(encoding="utf-8")
    trap = (kernel / "trap.cpp").read_text(encoding="utf-8")
    reset = "exit_owner.store(0, std::memory_order_relaxed);"
    if (proc.count(reset) != 2 or proc.count("stay_if_ending();\n    threads::kill_others();") != 1
            or proc.count("stay_if_ending();\n  threads::kill_others();") != 1):
        raise ValueError("verify child resets and in-place exec checks")
    for child in ("  if (!setexec) {\n    ", "  const auto after_fork = launch_us();\n  "):
        if child + reset not in proc:
            raise ValueError("missing child reset")
    code = TEST.replace("@owner@", section(proc, "static std::atomic<int> exit_owner", "  bool bootstrap_failed"))
    code = code.replace("@guard@", section(trap, "void dispatch(ucontext_t* uc)", "void guest_crashed("))
    code = code.replace("@reset@", reset)
    exe = build / "test_exit_threads"
    subprocess.run(["clang++", "-std=c++20", "-pthread", "-Wall", "-Werror", "-x", "c++",
                    "-", "-o", exe], input=code.encode(), check=True)
    subprocess.run([exe], check=True, timeout=15)


TEST = r'''
#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
#include <sys/wait.h>
#include <unistd.h>

std::atomic<int> parked{}, entered{}, returned{}, owners{};
std::atomic<bool> destroy{};
namespace proc {
bool g = true;
// Count actual calls to the blocking primitive without replacing the guard.
int pause() {
  ++parked;
  return ::pause();
}
@owner@
  ++owners;
}
void child_reset() { @reset@ }
}
struct Call { int result{}; };
namespace trap {
using ucontext_t = Call;
void dispatch_call(Call* c) {
  ++entered;
  while (!destroy.load()) std::this_thread::yield();
  c->result = 37; // KERN_TERMINATED when the task destroys its ports
}
@guard@
}
void wait_in_guest() {
  Call c;
  trap::dispatch(&c);
  ++returned;
}
void check_exit(int pid, int expected) {
  int status{};
  assert(pid > 0 && waitpid(pid, &status, 0) == pid);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == expected);
}
int main() {
  // With a live process even KERN_TERMINATED must reach the caller.
  destroy = true;
  Call c;
  trap::dispatch(&c);
  assert(c.result == 37);
  destroy = false;
  entered = 0;
  // Negative control: a waiter going directly through the old dispatch body
  // observes the simulated port destruction even after the owner starts exit.
  int control = fork();
  if (control == 0) {
    alarm(3);
    c.result = 0;
    std::thread waiter([&] { trap::dispatch_call(&c); });
    while (!entered) std::this_thread::yield();
    proc::on_exit(7);
    destroy = true;
    waiter.join();
    _exit(c.result);
  }
  check_exit(control, 37);
  for (int round = 0; round < 30; ++round) {
    int pid = fork();
    if (pid == 0) {
      alarm(3);
      for (int i = 0; i < 8; ++i) std::thread(wait_in_guest).detach();
      while (entered != 8) std::this_thread::yield();
      proc::on_exit(7);
      proc::stay_if_ending();
      destroy = true;
      std::thread(wait_in_guest).detach(); // already exiting at entry
      std::thread([] { proc::on_exit(9); }).detach();
      while (parked < 10 && !returned && owners == 1) std::this_thread::yield();
      assert(entered == 8 && returned == 0 && owners == 1);
      _exit(7);
    }
    check_exit(pid, 7);
  }
  proc::on_exit(1);
  int pid = fork();
  if (pid == 0) {
    alarm(2);
    proc::child_reset();
    destroy = true;
    Call child;
    trap::dispatch(&child);
    _exit(child.result);
  }
  check_exit(pid, 37);
  puts("PASS: 240 blocked returns, 30 late calls, 30 competing exits, live error and fork reset");
}
'''


if __name__ == "__main__":
    main()
