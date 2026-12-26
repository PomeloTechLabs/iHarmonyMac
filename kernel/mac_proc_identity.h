// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "darwin.h"

namespace idroid::mac_process {
// PROC_PIDUNIQIDENTIFIERINFO also appears at the end of
// PROC_PIDT_BSDINFOWITHUNIQID. Preserve the existing iOS defaults.
template<size_t N>
void identity(uint8_t (&record)[N], const uint8_t (&uuid)[16], int32_t pid,
              int32_t ppid, uint32_t version, bool desktop) {
  static_assert(N == 56 || N == 136 + 56);
  auto* b = record + N - 56;
  const uint64_t id = uint64_t(pid);
  const uint64_t parent = desktop ? (ppid > 0 ? uint64_t(ppid) : 0) : uint64_t(N == 56);
  if (!desktop && N != 56) version = 0;
  memcpy(b, uuid, 16);
  memcpy(b + 16, &id, 8);
  memcpy(b + 24, &parent, 8);
  memcpy(b + 32, &version, 4);
}

// KERN_PROCARGS2, adapted from iDroid 3ec4ae0. Only retrieve the guest
// executable. Never expose host argv, environment or application arguments.
template<size_t MaxPath> struct ProcArgs {
  char bytes[sizeof(int32_t) + 2 * MaxPath + 1]{};

  // Called with the table locked. Copy no bytes after the path terminator.
  template<class P> size_t capture(const P* p, uint32_t uid) {
    if (!p || p->exited || (uid && uid != p->cred.euid)) return 0;
    const size_t n = strnlen(p->path, sizeof p->path);
    if (!n || n == sizeof p->path || n >= MaxPath) return 0;
    memcpy(bytes + sizeof(int32_t), p->path, n + 1);
    return n + 1;
  }

  // Guest copies and formatting run outside the lock. A size probe
  // requires no capacity input. A short read returns a byte prefix.
  template<class Snapshot, class Copy>
  int query(int32_t pid, uint64_t buffer, uint64_t length, Snapshot snapshot, Copy copy) {
    if (!length) return buffer ? darwin::EFAULT_ : 0;
    uint64_t capacity = 0;
    if (buffer) {
      if (!copy(&capacity, length, sizeof capacity, false)) return darwin::EFAULT_;
      if (capacity <= sizeof(int32_t) || capacity - sizeof(int32_t) > 1048576)
        return darwin::EINVAL_;
    }
    const size_t len = pid > 0 ? snapshot(*this, pid) : 0;
    if (!len || len > MaxPath) return darwin::EINVAL_;
    const int32_t argc = 1;
    uint64_t size = sizeof argc + 2 * len + 1;
    if (buffer) {
      memcpy(bytes, &argc, sizeof argc);
      auto* path = bytes + sizeof argc;
      memcpy(path + len, path, len);
      path[2 * len] = 0;
      if (capacity < size) size = capacity;
      if (!copy(bytes, buffer, size, true)) return darwin::EFAULT_;
    }
    return copy(&size, length, sizeof size, true) ? 0 : darwin::EFAULT_;
  }
};
} // namespace idroid::mac_process
