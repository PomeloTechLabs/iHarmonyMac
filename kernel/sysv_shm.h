// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from tiann/iDroid 4f4802b1 kernel/sysv_shm.h
#pragma once
#include <atomic>
#include <cstring>
#include "trap.h"

namespace idroid::sysv_shm {
void init();
// Pass a positive child PID only to a real guest fork. A spawn starts
// with a new image and must never claim the caller's attachments.
bool before_fork(int32_t child);
void after_fork(int32_t child,pid_t host);
void exec();
void release(int32_t pid);
inline std::atomic<int> temporary_fd{-1};
inline bool reserved(int fd) { return fd>=0 && temporary_fd.load(std::memory_order_acquire)==fd; }
inline bool private_name(const char* name) { return !strncmp(name,"sysv-shm-",9); }
trap::Sys get(int32_t key, uint64_t size, int flags);
trap::Sys attach(int id, uint64_t shmaddr, int flags);
trap::Sys detach(uint64_t addr);
trap::Sys control(int id, int command, uint64_t arg);
}  // namespace idroid::sysv_shm
