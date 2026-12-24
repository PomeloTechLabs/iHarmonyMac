// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <time.h>

namespace idroid::mac_clock {
constexpr uint64_t audio_hz = 24000000;

// A long uptime or a far-future deadline can overflow a 64-bit product.
// Never wrap such a deadline into the past. The denominators are clock
// frequencies or validated timebase ratios, never zero.
constexpr uint64_t scale(uint64_t value, uint64_t mul, uint64_t div) {
  if (mul == div) return value;
  const auto result = static_cast<unsigned __int128>(value) * mul / div;
  return result > UINT64_MAX ? UINT64_MAX : static_cast<uint64_t>(result);
}

// CPU time is a duration. Never add the boot offset used for the counter.
// The guest SVC runs on its own host thread, including compatibility work.
inline bool thread_cpu_ns(uint64_t& ns) {
  timespec ts{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID,&ts)) return false;
  ns=uint64_t(ts.tv_sec)*1000000000ull+uint64_t(ts.tv_nsec);
  return true;
}

// Inherited unchanged by all processes of a boot. Keep the offset in raw
// counter units, then convert the elapsed time (including the 1 s origin).
struct Counter {
  uint64_t offset = 0;
  uint64_t hardware = 0;
  uint64_t guest = 0;
  constexpr bool converted() const { return hardware != guest; }
  constexpr uint64_t read(uint64_t raw) const {
    const auto elapsed = raw + offset;
    if (hardware == 1000000000 && guest == audio_hz) return scale(elapsed, 3, 125);
    return scale(elapsed, guest, hardware);
  }
};
}  // namespace idroid::mac_clock
