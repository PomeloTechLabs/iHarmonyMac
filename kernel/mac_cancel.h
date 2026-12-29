// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cerrno>
#include <ctime>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "signals.h"
#include "shm.h"

namespace idroid::mac_cancel {
// Zeroed at thread creation, fork and exec. Only the target toggles
// disabled or acknowledges cancellation. A sender pins the thread
// registry while marking and waking. No process-wide signal is needed.
constexpr uint32_t pending = 1, disabled = 2, consumed = 4;
constexpr uint32_t condition = 8, sleeping = 16, exiting = 32;

inline uint32_t load(const ThreadHost& th) {
  return __atomic_load_n(&th.cancel_flags, __ATOMIC_SEQ_CST);
}

inline bool requested(uint32_t flags) {
  return (flags & (pending | disabled | consumed)) == pending;
}

inline bool abort_condition(const ThreadHost* th) {
  if (!th) return false;
  const uint32_t f = load(*th);
  return (f & condition) && requested(f);
}

inline void wake_sleep(ThreadHost& th) {
  syscall(SYS_futex, &th.cancel_flags, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}

inline void mark(ThreadHost& th) {
  uint32_t before = load(th);
  do {
    if (before & (pending | consumed | exiting)) return;
  } while (!__atomic_compare_exchange_n(&th.cancel_flags, &before, before | pending, false,
                                        __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST));
  if (before & disabled) return;
  if (before & sleeping) wake_sleep(th);
  if (before & condition) {
    // Paired with the check after publication in wait_on_port(). An
    // already completed wait can only cause a harmless sequence retry.
    if (auto* word = __atomic_load_n(&th.mach_wait_word, __ATOMIC_SEQ_CST))
      shm::wake_all(word);
  }
}

inline void retire(ThreadHost& th) {
  if (__atomic_fetch_or(&th.cancel_flags, exiting, __ATOMIC_SEQ_CST) & sleeping)
    wake_sleep(th);
}

inline bool action(ThreadHost* th, int code) {
  if (!th) return false;
  if (code == 1) {
    __atomic_fetch_and(&th->cancel_flags, ~disabled, __ATOMIC_SEQ_CST);
    return true;
  }
  if (code == 2) {
    __atomic_fetch_or(&th->cancel_flags, disabled, __ATOMIC_SEQ_CST);
    return true;
  }
  uint32_t f = load(*th);
  while (requested(f)) {
    if (__atomic_compare_exchange_n(&th->cancel_flags, &f, (f & ~pending) | consumed, false,
                                    __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return true;
  }
  return false;
}

struct Point {
  ThreadHost* th;
  const uint32_t bit;
  Point(ThreadHost* target, uint32_t flag) : th(target), bit(flag) {
    if (th && (__atomic_fetch_or(&th->cancel_flags, bit, __ATOMIC_SEQ_CST) & bit))
      th = nullptr;  // a containing scope owns the same bit
  }
  ~Point() {
    if (th) __atomic_fetch_and(&th->cancel_flags, ~bit, __ATOMIC_SEQ_CST);
  }
  Point(const Point&) = delete;
  Point& operator=(const Point&) = delete;
};

// Sleeping on the flags themselves closes the gap between testing
// cancellation and blocking. An absolute monotonic deadline survives
// retries caused by marking a disabled thread or a delayed wake.
inline bool interrupted_sleep(ThreadHost& th, int64_t ns) {
  Point point(&th, sleeping);
  timespec end{};
  clock_gettime(CLOCK_MONOTONIC, &end);
  end.tv_sec += ns / 1000000000;
  end.tv_nsec += ns % 1000000000;
  if (end.tv_nsec >= 1000000000) { ++end.tv_sec; end.tv_nsec -= 1000000000; }
  for (;;) {
    const uint32_t f = load(th);
    if (requested(f) || (f & exiting)) return true;
    const long rc = syscall(SYS_futex, &th.cancel_flags, FUTEX_WAIT_BITSET_PRIVATE, f,
                            &end, nullptr, FUTEX_BITSET_MATCH_ANY);
    if (rc < 0 && errno != EAGAIN) return errno != ETIMEDOUT;
  }
}
}  // namespace idroid::mac_cancel
