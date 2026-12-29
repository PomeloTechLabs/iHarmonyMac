#!/usr/bin/env python3
"""Run the real stack discard path from a fork inside a Linux signal handler."""
from pathlib import Path
import subprocess
import tempfile


def section(source, start, stop):
    first = source.index(start)
    return source[first:source.index(stop, first)]


def main():
    kernel = Path(__file__).resolve().parents[1] / "kernel"
    proc = (kernel / "proc.cpp").read_text(encoding="utf-8")
    signals = (kernel / "signals.cpp").read_text(encoding="utf-8")
    header = (kernel / "signals.h").read_text(encoding="utf-8")
    call = "if (loader::macos_profile()) discard_inherited_thread_stacks();"
    spawn = section(proc, "// Child (or exec in place).", "  } else {\n    stay_if_ending();")
    child = section(proc, "  const auto after_fork = launch_us();\n  exit_owner.store", "// execve(path")
    if proc.count(call) != 2 or "if (!setexec)" not in spawn or signals.count("discard_inherited_thread_stacks()") != 1:
        raise ValueError("discard must be exclusive to real fork children")
    for source in (spawn, child):
        if source.index(call) > source.index("threads::reset_after_fork();"):
            raise ValueError("discard must precede live table reset")
    if proc.count("threads::reset_after_fork();") != 2:
        raise ValueError("in-place exec must not reinitialize the live workqueue lock")
    for source in (spawn, child):
        if "kevent::reset_after_fork();" not in source or "trap::reset_sync_after_image(true);" not in source:
            raise ValueError("a fork child must discard inherited transfers without waiting")
    for source in proc.split("threads::kill_others();")[1:]:
        if not source.index("trap::reset_sync_after_image(false);") < source.index("kevent::reset_after_exec();") < 512:
            raise ValueError("in-place exec must retire transfers and drain completions")

    code = TEST.replace("@host@", section(header, "struct GuestSignals {", "static_assert("))
    code = code.replace("@live@", section(signals, "constexpr int kMaxLive", "ThreadHost* live_find"))
    code = code.replace("@retired@", section(signals, "struct RetiredHold", "bool thread_gone"))
    code = code.replace("@keys@", section(signals, "uint32_t live_thread_keys(", "int thread_suspend_port("))
    code = code.replace("@exec@", section(signals, "void retire_previous_image_threads()", "void discard_inherited_thread_stacks()"))
    code = code.replace("@discard@", section(signals, "void discard_inherited_thread_stacks()", "ThreadHost* thread_prepare("))
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / "test_fork_stacks"
        subprocess.run(["clang++", "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-pthread",
                        "-I", kernel, kernel / "host_memory.cpp", "-x", "c++", "-", "-o", exe],
                       input=code.encode(), check=True)
        subprocess.run([exe], check=True, timeout=20)


TEST = r'''
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <thread>
#include <ucontext.h>
#include <unistd.h>
#include "host_memory.h"
#include "vm.h"
using namespace idroid;
uint64_t vm::g_heap_start{}, vm::g_heap_end{};
@host@
thread_local ThreadHost* g_tls_th;
std::atomic<int> g_retired_lock{};
std::atomic<uint32_t> image_epoch{1};
void logf(const char*, ...) { assert(false); }
@retired@
@live@
@keys@
namespace ipc {
void retire_mach_wait(ThreadHost& th) {
  assert(g_retired_lock.load() && &th != g_tls_th);
  th.exec_retired = 1;
}
}
@exec@
@discard@

constexpr size_t size = ThreadHost::kStackSize;
constexpr size_t offset = ThreadHost::kAltStackOffset;
ThreadHost *self, *sibling, *retired, *invalid, *guest, *race;
size_t page;

void residency(ThreadHost* block, bool present) {
  unsigned char pages[size / 4096];
  assert(mincore(block, size, pages) == 0);  // Still mapped after discard.
  for (size_t i = 0; i < size / page; ++i) assert(bool(pages[i] & 1) == present);
}

void handler(int) {
  const pid_t pid = fork();
  if (!pid) {
    stack_t active{};
    assert(!sigaltstack(nullptr, &active) && (active.ss_flags & SS_ONSTACK));
    if (active.ss_size != size - offset) {
      // The frame and TLS still match, but this is not our registered extent.
      discard_inherited_thread_stacks();
      residency(sibling, true);
      _exit(0);
    }
    // Both a TLS mismatch and an invalid owner must fail without dropping anything.
    g_tls_th = sibling;
    discard_inherited_thread_stacks();
    g_tls_th = self;
    self->host_tpidr ^= 1;
    discard_inherited_thread_stacks();
    self->host_tpidr ^= 1;
    residency(sibling, true);
    const uint64_t old = race->magic;
    bool published = false;
    for (auto& slot : g_live) if (slot.load() == race) published = true;
    errno = E2BIG;
    discard_inherited_thread_stacks();
    assert(errno == E2BIG && g_tls_th == self && self->magic == ThreadHost::kMagic);
    residency(sibling, false);
    residency(self, true);
    residency(retired, true);
    residency(invalid, true);
    residency(guest, true);
    assert(race->magic == (published && old == ThreadHost::kMagic ? 0 : old));
    assert(!sibling->magic);
    threads_retired_reset();
    for (auto& slot : g_live) assert(!slot.load() || slot.load() == self);
    uint64_t keys[2]{};
    assert(live_thread_keys(keys, 2) == 1 && keys[0] == self->thread_key);
    _exit(0);
  }
  int status;
  assert(pid > 0 && waitpid(pid, &status, 0) == pid);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  assert(sibling->magic == ThreadHost::kMagic);
  residency(sibling, true);
}

int main() {
  page = sysconf(_SC_PAGESIZE);
  assert(page >= 4096 && !(size % page));
  constexpr int flags = MAP_PRIVATE | MAP_ANONYMOUS;
  void* raw = mmap(nullptr, 8 * size, PROT_READ | PROT_WRITE, flags, -1, 0);
  assert(raw != MAP_FAILED);
  const auto base = (uintptr_t(raw) + size - 1) & ~(size - 1);
  auto block = [=](int i) {
    auto* p = reinterpret_cast<ThreadHost*>(base + i * size);
    memset(p, 0x5a, size);
    p->magic = ThreadHost::kMagic;
    return p;
  };
  self = g_tls_th = block(0);
  self->host_tpidr = uintptr_t(__builtin_thread_pointer());
  sibling = block(1);
  retired = block(2);
  invalid = block(3);
  invalid->magic = 0;
  guest = block(4);
  vm::g_heap_start = uintptr_t(guest);
  vm::g_heap_end = vm::g_heap_start + size;
  auto* stale = block(5);
  assert(mprotect(stale, size, PROT_NONE) == 0);
  race = block(6);
  live_add(self);
  live_add(sibling);
  live_add(retired);
  self->exec_epoch = sibling->exec_epoch = retired->exec_epoch = 1;
  self->exec_retired = sibling->exec_retired = retired->exec_retired = 0;
  self->thread_key = 0x100000005ull;
  sibling->thread_key = 0x200000005ull;
  retired->thread_key = 0;  // not published yet
  uint64_t keys[2]{};
  assert(!live_thread_keys(keys, 0));
  assert(live_thread_keys(keys, 1) == 1 && keys[0] == self->thread_key);
  assert(live_thread_keys(keys, 2) == 2 && keys[1] == sibling->thread_key);
  retire_previous_image_threads();
  assert(!self->exec_retired && sibling->exec_retired && retired->exec_retired);
  assert(live_thread_keys(keys, 2) == 1 && keys[0] == self->thread_key);
  sibling->exec_epoch = self->exec_epoch;
  assert(live_thread_keys(keys, 2) == 2);
  live_remove(retired);
  live_add(invalid);
  live_add(guest);
  live_add(stale);
  live_add(reinterpret_cast<ThreadHost*>(uintptr_t(retired) + 8));
  g_retired_lock.store(1);  // A child cannot wait for the parent's cache lock.

  stack_t ss{};
  ss.ss_sp = reinterpret_cast<void*>(base + offset);
  ss.ss_size = size - offset;
  assert(sigaltstack(&ss, nullptr) == 0);
  struct sigaction action{};
  action.sa_handler = handler;
  action.sa_flags = SA_ONSTACK;
  assert(sigaction(SIGUSR1, &action, nullptr) == 0);
  ss.ss_size -= page;
  assert(sigaltstack(&ss, nullptr) == 0 && raise(SIGUSR1) == 0);
  ss.ss_size += page;
  assert(sigaltstack(&ss, nullptr) == 0);
  std::atomic<bool> done{};
  std::thread churn([&] {
    while (!done.load()) {
      race->magic = ThreadHost::kMagic;
      live_add(race);
      std::this_thread::yield();
      live_remove(race);
      // A non-stack mapping occupying a former stack's address.
      assert(mmap(race, size, PROT_READ | PROT_WRITE, flags | MAP_FIXED, -1, 0) == race);
      race->magic = 0xbeef;
      std::this_thread::yield();
    }
  });
  for (int i = 0; i < 32; ++i) assert(raise(SIGUSR1) == 0);
  done.store(true);
  churn.join();
  // The same reset used by in-place exec must preserve a sibling still in a trap.
  threads_retired_reset();
  residency(sibling, true);
  puts("PASS: 32 forks on sigaltstack, 256 KiB discarded per child, parent, TLS, exec, reuse and mismatched sigaltstack preserved");
}
'''


if __name__ == "__main__":
    main()
