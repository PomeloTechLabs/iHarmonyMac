// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <cstdint>
#include "mac_clock.h"

namespace idroid::commpage {
// Maps and fills both commpages. Call after vm::reserve_all().
void install();
// Capture the macOS commpage time origin before the first guest process starts.
uint64_t initialize_macos_boot_clock();
// mach_timebase_info: ticks * numer / denom = nanoseconds.
extern uint64_t g_timebase_numer, g_timebase_denom;
uint64_t absolute_time();
uint64_t frequency();
inline uint64_t to_ns(uint64_t ticks) {
  return mac_clock::scale(ticks, g_timebase_numer, g_timebase_denom);
}
inline uint64_t to_ticks(uint64_t ns) {
  return mac_clock::scale(ns, g_timebase_denom, g_timebase_numer);
}
}  // namespace idroid::commpage
