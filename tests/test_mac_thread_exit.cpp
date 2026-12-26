// SPDX-License-Identifier: GPL-3.0-or-later
#include "kernel/mac_thread_exit.h"

#include <atomic>
#ifdef NDEBUG
#undef NDEBUG  // Each assertion runs part of the test, including pthread calls.
#endif
#include <cassert>
#include <cstdint>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>

namespace {
using idroid::mac_thread_exit::ReturnPoint;
constexpr unsigned count = 4;
struct Worker {
  alignas(16) unsigned char guest[248 * 1024];
  alignas(16) unsigned char host[64 * 1024];
  std::atomic<ReturnPoint*> target{};
  bool host_enabled{};
  unsigned cleaned{};
};
static_assert(std::atomic<ReturnPoint*>::is_always_lock_free);
Worker workers[count];
pthread_barrier_t ready;
pthread_key_t cleanup;

// Locate the return point by the actual signal frame. No logging, locks or
// C++ objects with destructors may be active across the nonlocal return.
void terminate_guest(int) {
  unsigned char marker;
  const auto sp = reinterpret_cast<uintptr_t>(&marker);
  for (auto& w : workers) {
    if (sp - reinterpret_cast<uintptr_t>(w.guest) >= sizeof w.guest) continue;
    auto* point = w.target.load(std::memory_order_acquire);
    if (!point) _exit(101);
    // Model thread_retire blocking a diagnostic signal before leaving.
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR2);
    if (sigprocmask(SIG_BLOCK, &mask, nullptr)) _exit(102);
    point->resume();
  }
  _exit(103);  // the handler did not run on the registered guest stack
}

// A real pthread destructor runs after the start routine returns. Simulate
// the host runtime taking ownership of the previously registered stack.
void teardown(void* arg) {
  auto& w = *static_cast<Worker*>(arg);
  stack_t disabled{}, old{};
  disabled.ss_flags = SS_DISABLE;
  assert(sigaltstack(&disabled, &old) == 0);
  if (w.host_enabled) {
    assert(old.ss_flags == 0 && old.ss_sp == w.host && old.ss_size == sizeof w.host);
  } else {
    assert(old.ss_flags & SS_DISABLE);
  }
  assert(w.target.load() == nullptr);
  ++w.cleaned;
}

void* run(void* arg) {
  auto& w = *static_cast<Worker*>(arg);
  assert(pthread_setspecific(cleanup, &w) == 0);
  stack_t host{}, guest{};
  host.ss_sp = w.host;
  host.ss_size = sizeof w.host;
  if (!w.host_enabled) host.ss_flags = SS_DISABLE;
  assert(sigaltstack(&host, nullptr) == 0);
  guest.ss_sp = w.guest;
  guest.ss_size = sizeof w.guest;
  ReturnPoint point{};
  assert(sigaltstack(&guest, &point.previous) == 0);
  if (sigsetjmp(point.target, 0)) {
    w.target.store(nullptr);
    assert(point.restore());
    sigset_t mask;
    assert(pthread_sigmask(SIG_SETMASK, nullptr, &mask) == 0);
    assert(sigismember(&mask, SIGUSR2) == 1);
    return arg;
  }
  w.target.store(&point, std::memory_order_release);
  const int result = pthread_barrier_wait(&ready);
  assert(result == 0 || result == PTHREAD_BARRIER_SERIAL_THREAD);
  raise(SIGUSR1);
  _exit(104);  // resume must not return to the guest
}
}  // namespace

int main() {
  alarm(20);
  struct sigaction act{};
  act.sa_handler = terminate_guest;
  act.sa_flags = SA_ONSTACK | SA_NODEFER;
  sigemptyset(&act.sa_mask);
  assert(sigaction(SIGUSR1, &act, nullptr) == 0);
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGUSR1);
  sigaddset(&signals, SIGUSR2);
  assert(pthread_sigmask(SIG_UNBLOCK, &signals, nullptr) == 0);
  assert(pthread_key_create(&cleanup, teardown) == 0);
  assert(pthread_barrier_init(&ready, nullptr, count) == 0);
  // Reuse the same guest stacks after their previous owners have exited.
  for (unsigned round = 0; round < 32; ++round) {
    pthread_t threads[count];
    for (unsigned i = 0; i < count; ++i) {
      workers[i].host_enabled = (round + i) % 2 == 0;
      assert(pthread_create(&threads[i], nullptr, run, &workers[i]) == 0);
    }
    for (unsigned i = 0; i < count; ++i) {
      void* result = nullptr;
      assert(pthread_join(threads[i], &result) == 0);
      assert(result == &workers[i] && workers[i].cleaned == round + 1);
    }
  }
  assert(pthread_barrier_destroy(&ready) == 0);
  assert(pthread_key_delete(cleanup) == 0);
  alarm(0);
}
