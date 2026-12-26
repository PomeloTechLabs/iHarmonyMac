// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

#include "log.h"

namespace idroid {
uint32_t g_log_mask = 0;
char g_log_only[256]{};
void logf(const char*, ...) {}
void vlogf(const char*, va_list) {}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  _exit(99);
}
}  // namespace idroid

#include "shm.cpp"

namespace {

struct SharedState {
  idroid::shm::Lock lock;
  std::atomic<uint32_t> ready{0};
  std::atomic<uint32_t> completed{0};
  std::atomic<uint32_t> invariant{0};
};

// 1. SIGKILL while holding a shm::Lock, leaving the child an UNREAPED ZOMBIE:
//    parent must recover via pidfd_open+poll(POLLIN) / waitid within ~100-300 ms
//    even before waitpid() reaps the zombie.
void test_sigkill_zombie_recovery() {
  auto* st = idroid::shm::make<SharedState>();
  pid_t child = fork();
  assert(child >= 0);
  if (child == 0) {
    idroid::shm::reset_after_fork();
    st->lock.lock();
    st->ready.store(1, std::memory_order_release);
    for (;;) pause();
  }
  while (st->ready.load(std::memory_order_acquire) == 0) usleep(1000);
  assert(kill(child, SIGKILL) == 0);
  // Deliberately do NOT waitpid(child) yet — keep child as an unreaped zombie!
  // Also wait briefly so the kernel finishes turning child into a zombie.
  siginfo_t si{};
  assert(waitid(P_PID, static_cast<id_t>(child), &si, WEXITED | WNOWAIT) == 0);
  assert(si.si_pid == child);

  // Must recover without hanging even while child is still a zombie.
  st->lock.lock();
  assert(st->lock.owner_pid_.load(std::memory_order_acquire) == static_cast<uint32_t>(getpid()));
  st->lock.unlock();

  int status = 0;
  assert(waitpid(child, &status, 0) == child);
  assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
}

// 2. Shared dead-host registry: note_host_dead() allows a sibling process to
//    recover immediately (simulating OHOS where /proc and pidfd may be hidden),
//    and note_host_alive() / monotonic death_seq never confuses a live owner.
void test_shared_dead_host_registry() {
  auto* st = idroid::shm::make<SharedState>();
  st->lock.lock();
  const uint32_t seq = st->lock.owner_death_seq_.load(std::memory_order_acquire);
  assert(seq != 0);
  // Marking an unrelated PID dead must not mark us dead.
  idroid::shm::note_host_dead(999999);
  assert(!idroid::shm::is_host_marked_dead(static_cast<uint32_t>(getpid()), seq));
  // Marking a synthetic dead PID after lock_seq triggers is_host_marked_dead,
  // whereas an earlier mark (before lock_seq) does not.
  assert(idroid::shm::is_host_marked_dead(999999, seq));
  const uint32_t after = idroid::shm::current_death_seq();
  assert(!idroid::shm::is_host_marked_dead(999999, after));
  idroid::shm::note_host_alive(999999);
  assert(!idroid::shm::is_host_marked_dead(999999, seq));
  st->lock.unlock();
}

// 3. SIGTERM deferral: a child holding a shm::Lock when SIGTERM arrives must
//    finish its critical section, preserve shared invariants, unlock cleanly
//    (without dead-owner recovery), and then terminate with WTERMSIG == SIGTERM.
void test_sigterm_deferred_until_unlock() {
  auto* st = idroid::shm::make<SharedState>();
  pid_t child = fork();
  assert(child >= 0);
  if (child == 0) {
    idroid::shm::reset_after_fork();
    idroid::shm::install_term_guard();
    st->lock.lock();
    st->invariant.store(1, std::memory_order_relaxed);  // half-updated
    st->ready.store(1, std::memory_order_release);
    // Hold the lock for 40 ms so parent's SIGTERM definitely arrives inside the lock.
    usleep(40000);
    st->invariant.store(2, std::memory_order_release);  // invariant restored
    st->completed.store(1, std::memory_order_release);
    st->lock.unlock();
    // Should terminate right inside unlock(); fail loudly if we survive.
    usleep(50000);
    _exit(42);
  }
  while (st->ready.load(std::memory_order_acquire) == 0) usleep(1000);
  assert(kill(child, SIGTERM) == 0);

  int status = 0;
  assert(waitpid(child, &status, 0) == child);
  assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
  assert(st->completed.load(std::memory_order_acquire) == 1);
  assert(st->invariant.load(std::memory_order_acquire) == 2);
  // Lock must already be cleanly released (s_ == 0).
  assert((st->lock.s_.load(std::memory_order_acquire) & idroid::shm::kTid) == 0);
}

// 4. Live owner safety: a live holder holding the lock past one 100 ms timeout
//    must NEVER have its lock stolen.
void test_live_owner_never_stolen() {
  auto* st = idroid::shm::make<SharedState>();
  pid_t child = fork();
  assert(child >= 0);
  if (child == 0) {
    idroid::shm::reset_after_fork();
    st->lock.lock();
    st->ready.store(1, std::memory_order_release);
    usleep(250000);  // > 2 x 100 ms owner check timeouts
    st->completed.store(1, std::memory_order_release);
    st->lock.unlock();
    _exit(0);
  }
  while (st->ready.load(std::memory_order_acquire) == 0) usleep(1000);
  st->lock.lock();
  assert(st->completed.load(std::memory_order_acquire) == 1);
  st->lock.unlock();
  int status = 0;
  assert(waitpid(child, &status, 0) == child);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

}  // namespace

int main() {
  alarm(15);
  idroid::shm::init();
  test_shared_dead_host_registry();
  test_sigkill_zombie_recovery();
  test_sigterm_deferred_until_unlock();
  test_live_owner_never_stolen();
  return 0;
}
