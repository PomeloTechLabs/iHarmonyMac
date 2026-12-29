// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <new>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "darwin.h"
#include "shm.h"

namespace idroid::spawn_session {

// Only guest IDs appear in the process table. A sibling job may keep a
// group alive after its leader has exited. Do not require a live leader.
template<class Table, class Process>
int group_error(const Table& processes, const Process& caller, int32_t pgid,
                const Process* target = nullptr) {
  if (pgid < 0) return darwin::EINVAL_;
  const auto sid = caller.sid ? caller.sid : 1;
  if (target) {
    if (target->exited) return darwin::ESRCH_;
    if ((target->sid ? target->sid : 1) != sid || target->pid == sid) return darwin::EPERM_;
    if (target->pid == pgid) return 0;
  }
  if (!pgid) return 0;  // New group, leader is the child or the replacing image.
  for (const auto& p : processes)
    if (p.used && !p.exited && !p.orphan.failed_spawn && (p.pgid ? p.pgid : 1) == pgid &&
        (p.sid ? p.sid : 1) == sid) return 0;
  return darwin::EPERM_;
}

template<class Table, class Process>
int check(const Table& processes, const Process& caller, bool replace, bool group, int32_t pgid) {
  if (group && pgid < 0) return darwin::EINVAL_;
  if (group && !pgid) return darwin::EPERM_;  // SETPGROUP first would make us a group leader
  if (replace && caller.pid != 1 && caller.pgid == caller.pid) return darwin::EPERM_;
  return group ? group_error(processes, caller, pgid, replace ? &caller : nullptr) : 0;
}

template<class Process>
int establish(Process& p) {
  if (p.pid != 1 && p.pgid == p.pid) return darwin::EPERM_;
  if (::setsid() < 0 && p.pid != 1) return darwin::err(errno);
  p.pgid = p.sid = p.pid;
  p.tty_inode = 0;
  p.tty_dev = p.tty_fg = 0;
  return 0;
}

// One transient shared word for a fork with file actions or SETSID. An action
// can replace any fd and a concurrent wait4 can recycle a process slot.
// Neither can change which child owns this completion.
class Completion {
  using Word = std::atomic<uint32_t>;
  static_assert(Word::is_always_lock_free);
  static constexpr uint32_t cancelled = UINT32_MAX;
  Word* word = nullptr;
  void release() {
    if (word) munmap(word, sizeof(Word));
    word = nullptr;
  }
 public:
  Completion() = default;
  Completion(const Completion&) = delete;
  Completion& operator=(const Completion&) = delete;
  ~Completion() { release(); }
  bool prepare() {
    void* p = mmap(nullptr, sizeof(Word), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return false;
    word = new (p) Word(0);
    return true;
  }
  // No destructors on guest exec. The child explicitly drops its mapping.
  bool publish(int error) {
    uint32_t pending = 0;
    const bool accepted = word->compare_exchange_strong(pending, 1u + error, std::memory_order_release);
    if (accepted) shm::futex_wake_all(word);
    release();
    return accepted;
  }
  int await(pid_t child, std::chrono::milliseconds budget = std::chrono::seconds(30)) {
    using namespace std::chrono;
    const auto deadline = steady_clock::now() + budget;
    for (;;) {
      if (auto state = word->load(std::memory_order_acquire)) return int(state - 1);
      siginfo_t info{};
      const int rc = waitid(P_PID, child, &info, WEXITED | WNOHANG | WNOWAIT);
      const bool dead = (!rc && info.si_pid == child) || (rc < 0 && errno == ECHILD);
      const auto left = duration_cast<nanoseconds>(deadline - steady_clock::now());
      if (dead || left.count() <= 0) {
        uint32_t pending = 0;
        if (!word->compare_exchange_strong(pending, cancelled, std::memory_order_acq_rel))
          return int(pending - 1);
        // A delayed child must not enter the image after a failed spawn.
        // Never send a signal to a numeric PID after checking its lifetime.
        return dead ? darwin::ECHILD_ : darwin::ETIMEDOUT_;
      }
      shm::wait(word, 0, left.count() < 50000000 ? left.count() : 50000000);
    }
  }
};
}  // namespace idroid::spawn_session
