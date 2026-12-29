// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "commpage.h"
#include "ipc.h"

namespace idroid::trap {
// libsystem_kernel decodes the high byte as a Mach error, not BSD errno.
inline Sys eventlink_result(uint64_t kr, uint64_t count) {
  return Sys::ok((kr << 56) | (count & 0x00ffffffffffffffull));
}
inline Sys eventlink_wait_until(ThreadHost* th, const uint64_t* args, bool signal) {
  const unsigned i = signal ? 3 : 2;
  uint64_t count = args[1];
  const uint64_t deadline = args[i];
  const auto clock = uint32_t(args[i + 1]), option = uint32_t(args[i + 2]);
  if (clock != 1 || option > 1) return eventlink_result(4, count);
  int64_t timeout = -1;
  if (option) timeout = 0;
  else if (deadline) {
    const uint64_t now = commpage::absolute_time();
    const auto ns = deadline > now ? commpage::to_ns(deadline - now) : 0;
    timeout = ns > INT64_MAX ? INT64_MAX : int64_t(ns);
  }
  const auto kr = ipc::eventlink_wait(uint32_t(args[0]), count, signal, timeout, th);
  return eventlink_result(kr, count);
}
}  // namespace idroid::trap
