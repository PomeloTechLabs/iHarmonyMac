// SPDX-License-Identifier: GPL-3.0-or-later

// Kernel memory shared by every guest process: one memfd mapped by the first ikernel
// process before anything else and inherited by fork at the same address, so pointers
// into it are valid in every process. Holds the IPC tables, messages and the process
// table. Locks and futexes in it are process-shared.
#pragma once
#include <sys/types.h>
#include <cstddef>
#include <cstdint>

#include <atomic>

namespace idroid::shm {

// Maps the arena (call once, in the first process).
void init();
// Installs the async-signal-safe SIGTERM guard so SIGTERM never terminates a
// process mid-critical-section while holding a shared lock.
void install_term_guard();
// Clears process-local lock-holder tracking in a freshly forked child and
// clears any stale dead-PID mark for the child's PID.
void reset_after_fork();
// Records in shared memory that a host process has exited (called by waitid /
// waitpid in its parent before lock-protected teardown).
void note_host_dead(pid_t pid);
void note_host_alive(pid_t pid);

// Allocation from the arena (zeroed). Thread- and process-safe.
void* alloc(size_t size);
// Returns an owned, length-delimited copy of exactly size bytes. No
// trailing terminator or padding is accessible. Release with shm::free.
uint8_t* copy_payload(const void* source, size_t size);
// A bounded pass over unused shared blocks. Returns bytes advised, not PSS.
size_t trim_idle();
void free(void* p);
// Zeroes [p, p+len) of arena memory, giving whole pages back to the system.
void zero(void* p, size_t len);
template <typename T>
T* make(size_t count = 1) { return static_cast<T*>(alloc(sizeof(T) * count)); }

// A futex lock that works across processes (shared, not private, futexes). The word
// holds the owner's thread id: if a process dies holding the lock (SIGKILL from launchd,
// a crash inside the kernel), a locker that has waited a while finds the owner gone and
// takes it. (Not Linux's robust futex list: Android's seccomp filter for app processes
// rejects set_robust_list.)
class Lock {
 public:
  void lock(const std::atomic<uint32_t>* site = nullptr);
  void unlock();

  std::atomic<uint32_t> s_{0};
  std::atomic<uint32_t> owner_pid_{0};
  std::atomic<uint32_t> owner_death_seq_{0};
};

struct Hold {
  explicit Hold(Lock& l) : l_(l) { l_.lock(); }
  ~Hold() { l_.unlock(); }
  Hold(const Hold&) = delete;
  Hold& operator=(const Hold&) = delete;
  Lock& l_;
};

// Shared futex helpers.
void wake_all(std::atomic<uint32_t>* word);
// Wakes waiters on *word without modifying *word (for unlock-before-wake after incrementing under lock).
void futex_wake_one(std::atomic<uint32_t>* word);
void futex_wake_all(std::atomic<uint32_t>* word);
// Waits while *word == expect; timeout_ns < 0: forever. Returns false on timeout.
bool wait(std::atomic<uint32_t>* word, uint32_t expect, int64_t timeout_ns, bool* interrupted = nullptr);

}  // namespace idroid::shm
