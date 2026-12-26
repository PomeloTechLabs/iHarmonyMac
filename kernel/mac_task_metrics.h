// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <charconv>
#include <cstdint>
#include <cstring>

#include "mac_clock.h"
#include "mac_task_memory.h"

namespace idroid::proc {
// Darwin LP64 sys/resource.h. V3 ends at ri_serviced_system_time.
inline constexpr uint32_t rusage_sizes[] = {96, 144, 160, 232, 296, 304, 464};

struct TaskMetrics {
  uint64_t size{}, rss{}, footprint{}, user{}, system{};
  int32_t threads{};

  // Linux stat includes the runtime threads working for this guest. Totals
  // use guest absolute time units, not the host's ticks or time_value_t.
  bool counters(const char* stat, long hz, uint64_t guest_hz) {
    const char* p = strrchr(stat, ')');
    if (!p || p[1] != ' ' || hz <= 0 || hz > 1000000 || !guest_hz) return false;
    p += 2;
    uint64_t ticks[2]{}, count = 0;
    for (unsigned field = 3; field <= 20; ++field) {
      const char* end = strchr(p, ' ');
      if (!end || p == end) return false;
      if (field == 14 || field == 15 || field == 20) {
        auto& value = field == 20 ? count : ticks[field - 14];
        auto r = std::from_chars(p, end, value);
        if (r.ec != std::errc{} || r.ptr != end) return false;
      }
      p = end + 1;
    }
    if (!count || count > INT32_MAX) return false;
    const auto u = mac_clock::scale(ticks[0], guest_hz, hz);
    const auto s = mac_clock::scale(ticks[1], guest_hz, hz);
    if (u == UINT64_MAX || s == UINT64_MAX) return false;
    user = u;
    system = s;
    threads = int32_t(count);
    return true;
  }

  unsigned times(uint64_t hz, int32_t* out, unsigned cap) const {
    if (!threads || !hz || cap < 4 || user / hz > INT32_MAX || system / hz > INT32_MAX) return 0;
    for (auto value : {user, system}) {
      *out++ = int32_t(value / hz);
      *out++ = int32_t(mac_clock::scale(value % hz, 1000000, hz));
    }
    return 4;
  }

  // TASK_POWER_INFO uses the same absolute CPU durations as proc_taskinfo.
  // Timer and interrupt wakeups have no host equivalent here.
  unsigned power(int32_t* out, unsigned cap) const {
    if (cap < 12) return 0;
    const uint64_t values[6] = {user, system};
    memcpy(out, values, sizeof values);
    return 12;
  }

  // proc_taskinfo, also the tail of proc_taskallinfo. No measurements of
  // surviving threads' CPU time or of runnable threads are available.
  void taskinfo(uint8_t* b) const {
    memcpy(b, &size, 8);
    memcpy(b + 8, &rss, 8);
    memcpy(b + 16, &user, 8);
    memcpy(b + 24, &system, 8);
    memcpy(b + 84, &threads, 4);
  }
  void rusage(uint8_t* b) const {
    memcpy(b + 16, &user, 8);
    memcpy(b + 24, &system, 8);
    memcpy(b + 64, &rss, 8);
    memcpy(b + 72, &footprint, 8);
  }
};

// Shared only inside this guest. The existing staggered memory publisher
// can include a single local stat read for an active metrics consumer.
// The process table lock protects the publication and the demand stamp.
template<class Budget>
struct TaskReports {
  struct Snapshot {
    typename Budget::Key key{};
    uint64_t stamp{};
    task_memory::Sample memory{};
    TaskMetrics metrics{};
  };
  uint64_t requested{};
  bool active(uint64_t now) const {
    return requested && now >= requested && now - requested < Budget::lifetime;
  }
  template<class P>
  const Snapshot* read(const Snapshot& item, const P& p, uint64_t now) {
    if (!p.used || p.exited || p.host_pid <= 0 || !p.start_ticks || !now) return nullptr;
    requested = now;
    if (!item.stamp || now < item.stamp || now - item.stamp >= Budget::lifetime / 2 ||
        !(item.key == Budget::key(p))) return nullptr;
    return &item;
  }
};

// PROC_PIDWORKQUEUEINFO. A busy worker may be blocked in guest code.
// Do not present all active workers as running or all idle ones as blocked.
struct WorkqueueInfo {
  uint32_t total{}, running{}, blocked{}, flags{};
};
static_assert(sizeof(WorkqueueInfo) == 16);
bool read_workqueue_info(uint64_t ticket, WorkqueueInfo& out);
bool read_task_metrics(uint64_t ticket, TaskMetrics& out);
} // namespace idroid::proc
