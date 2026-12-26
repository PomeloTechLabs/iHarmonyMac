// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <cstring>
#include <string>

#include "mac_task_metrics.h"

using namespace idroid::proc;

template<class T> T at(const uint8_t* b, unsigned offset) {
  T t;
  memcpy(&t, b + offset, sizeof t);
  return t;
}

int main() {
  auto record = [](const char* u, const char* s, const char* threads) {
    return std::string("321 (a) name (z)) S 1 2 3 4 5 6 7 8 9 10 ") +
        u + " " + s + " 3 4 5 -6 " + threads + " 0 42 500 6 ";
  };
  TaskMetrics m{1ull << 39, 9953280, 2113536};
  const auto good = record("125", "23", "9");
  assert(m.counters(good.c_str(), 100, 24000000));
  assert(m.user == 30000000 && m.system == 5520000 && m.threads == 9);
  int32_t times[4]{};
  assert(!m.times(24000000, times, 3) && !m.times(0, times, 4));
  assert(m.times(24000000, times, 4) == 4);
  assert(times[0] == 1 && times[1] == 250000 && !times[2] && times[3] == 230000);
  using Budget = idroid::task_memory::ServiceBudget<2>;
  struct P {
    int pid = 75, host_pid = 90;
    uint64_t start_ticks = 15;
    std::atomic<unsigned> execs{2};
    bool used = true, exited = false;
  } p;
  TaskReports<Budget> reports;
  TaskReports<Budget>::Snapshot snap{Budget::key(p), 10, {}, m};
  assert(!reports.active(10));
  assert(!reports.read(snap, p, 9));
  assert(reports.read(snap, p, 11)->metrics.threads == 9);
  assert(reports.active(11) && !reports.active(11 + Budget::lifetime));
  assert(!reports.read(snap, p, 10 + Budget::lifetime/2));
  ++p.execs;
  assert(!reports.read(snap, p, 13));
  --p.execs;
  ++p.start_ticks;
  assert(!reports.read(snap, p, 13));
  --p.start_ticks;
  ++p.host_pid;
  assert(!reports.read(snap, p, 13));
  --p.host_pid;
  ++p.pid;
  assert(!reports.read(snap, p, 13));
  --p.pid;
  p.exited = true;
  assert(!reports.read(snap, p, 13));
  for (auto bad : {"0", "-2", "+1", "4294967296", "2147483648", "2x", "", "1.5"})
    assert(!m.counters(record("1", "0", bad).c_str(), 100, 24000000));
  for (auto bad : {"-1", "12x", "", "18446744073709551615", "18446744073709551616"}) {
    assert(!m.counters(record(bad, "0", "3").c_str(), 100, 24000000));
    assert(!m.counters(record("0", bad, "3").c_str(), 100, 24000000));
  }
  assert(!m.counters("12 (foo) S 1 2 3 4 ", 100, 24000000));
  assert(!m.counters(good.c_str(), -1, 24000000));
  assert(!m.counters(good.c_str(), 0, 24000000));
  assert(!m.counters(good.c_str(), 100, 0));
  assert(m.user == 30000000 && m.system == 5520000 && m.threads == 9);
  uint8_t buf[136 + 96 + 2]{};
  uint8_t* task = buf + 137;
  task[-1] = task[96] = 0xee;
  m.taskinfo(task);
  assert(task[-1] == 0xee && task[96] == 0xee);
  assert(at<uint64_t>(task, 0) == m.size && at<uint64_t>(task, 8) == m.rss);
  assert(at<uint64_t>(task, 16) == m.user && at<uint64_t>(task, 24) == m.system);
  for (unsigned i = 32; i < 84; ++i) assert(!task[i]);
  assert(at<int32_t>(task, 84) == 9 && !at<uint64_t>(task, 88));

  static_assert(rusage_sizes[0] == 96 && rusage_sizes[3] == 232 && rusage_sizes[6] == 464);
  uint8_t info[96]{};
  memset(info, 0x2a, 16);
  m.rusage(info);
  for (unsigned i = 0; i < 16; ++i) assert(info[i] == 0x2a);
  assert(at<uint64_t>(info, 16) == m.user && at<uint64_t>(info, 24) == m.system);
  for (unsigned i = 32; i < 64; ++i) assert(!info[i]);
  assert(at<uint64_t>(info, 64) == m.rss && at<uint64_t>(info, 72) == m.footprint);
  for (unsigned i = 80; i < 96; ++i) assert(!info[i]);
  assert(m.counters(record("1000000000000", "0", "1").c_str(), 250, 1000000000));
  assert(m.user == 4000000000000000000ull && !m.system && m.threads == 1);
}
