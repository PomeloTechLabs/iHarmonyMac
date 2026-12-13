// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <cstdint>

namespace idroid::commpage {
// Maps and fills both commpages. Call after vm::reserve_all().
void install();
// Capture the macOS commpage time origin before the first guest process starts.
uint64_t initialize_macos_boot_clock();
// mach_timebase_info: ticks * numer / denom = nanoseconds.
extern uint64_t g_timebase_numer, g_timebase_denom;
}  // namespace idroid::commpage
