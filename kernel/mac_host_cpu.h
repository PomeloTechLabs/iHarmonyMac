// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <unistd.h>
#include <vector>

// mach/processor_info.h, mach/machine.h. Adapted for the local MIG ABI
// from iDroid 72e9bf4652c5fb40aa3d5b563de5c264b59223ca (Yukishiro).
namespace idroid::host_cpu {
constexpr uint32_t kBasic = 1, kLoad = 2, kLoadWords = 4;

// /proc/stat starts with a machine-wide "cpu " line. Only numbered rows
// belong in the per-processor array. Configured but absent CPUs stay zero.
inline bool load_line(const char* line, uint32_t* rows, unsigned count, long hz) {
  if (hz <= 0 || strncmp(line, "cpu", 3) || line[3] < '0' || line[3] > '9') return false;
  const char* end = line + strlen(line);
  unsigned cpu;
  auto id = std::from_chars(line + 3, end, cpu);
  if (id.ec != std::errc{} || cpu >= count) return false;
  const char* p = id.ptr;
  uint64_t fields[7];
  for (auto& v : fields) {
    if (p == end || (*p != ' ' && *p != '\t')) return false;
    while (p != end && (*p == ' ' || *p == '\t')) ++p;
    auto read = std::from_chars(p, end, v);
    if (read.ec != std::errc{}) return false;
    p = read.ptr;
  }
  if (p != end && *p != ' ' && *p != '\t' && *p != '\n') return false;
  // Linux exposes USER_HZ. Darwin CPU ticks are 100 Hz natural_t values,
  // including the normal low-word wrap on long-running machines.
  auto ticks = [hz](__uint128_t value) { return uint32_t(value * 100 / hz); };
  auto* row = rows + size_t(cpu) * kLoadWords;
  row[0] = ticks(fields[0]);                                       // user
  row[1] = ticks(__uint128_t(fields[2]) + fields[5] + fields[6]);   // system + IRQ + softIRQ
  row[2] = ticks(__uint128_t(fields[3]) + fields[4]);               // idle + I/O wait
  row[3] = ticks(fields[1]);                                       // nice
  return true;
}

// Where procfs is unavailable, cpuidle supplies only idle microseconds.
// Report the unsplit busy part as user time. Do not turn a failed read
// or an inconsistent sample into a fully busy processor.
inline bool idle_row(uint32_t* row, uint64_t elapsed, uint64_t idle) {
  if (idle > elapsed) return false;
  row[0] = uint32_t((elapsed - idle) / 10000);
  row[1] = 0;
  row[2] = uint32_t(idle / 10000);
  row[3] = 0;
  return true;
}

inline bool read_idle(unsigned cpu, uint32_t* row) {
  uint64_t idle = 0;
  for (unsigned i = 0; ; ++i) {
    char path[128];
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%u/cpuidle/state%u/time", cpu, i);
    FILE* f = fopen(path, "re");
    if (!f) {
      if (!i || errno != ENOENT) return false;
      break;
    }
    char line[64];
    const bool ok = fgets(line, sizeof line, f) != nullptr;
    fclose(f);
    if (!ok) return false;
    uint64_t us;
    const char* end = line + strlen(line);
    auto r = std::from_chars(line, end, us);
    if (r.ec != std::errc{} || (r.ptr != end && *r.ptr != '\n') || us > UINT64_MAX-idle) return false;
    idle += us;
  }
  timespec now{};
  if (clock_gettime(CLOCK_MONOTONIC, &now)) return false;
  return idle_row(row, uint64_t(now.tv_sec) * 1000000 + now.tv_nsec / 1000, idle);
}

inline bool sample(uint32_t* rows, unsigned count) {
  bool any = false;
  if (FILE* f = fopen("/proc/stat", "re")) {
    const long hz = sysconf(_SC_CLK_TCK);
    char line[512];
    while (fgets(line, sizeof line, f) && !strncmp(line, "cpu", 3))
      any |= load_line(line, rows, count, hz);
    fclose(f);
  }
  if (!any) {
    for (unsigned cpu = 0; cpu < count; ++cpu)
      any |= read_idle(cpu, rows + size_t(cpu)*kLoadWords);
  }
  return any;
}

// A successful reply describes every configured CPU, as hw.ncpu and
// HOST_BASIC_INFO do. Missing readings stay zero without inventing ticks.
template<class Sample>
bool fill(std::vector<uint32_t>& words, int count, uint32_t flavor, Sample read) {
  if (count <= 0 || (flavor != kBasic && flavor != kLoad)) return false;
  const unsigned stride = flavor == kBasic ? 5 : kLoadWords;
  if (unsigned(count) > UINT32_MAX / sizeof(uint32_t) / stride) return false;
  words.assign(size_t(count) * stride, 0);
  if (flavor == kBasic) {
    for (unsigned cpu = 0; cpu < unsigned(count); ++cpu) {
      // ARM64, ARM64e, running, slot, main processor.
      const uint32_t row[5] = {0x0100000c, 2, 1, cpu, cpu == 0};
      memcpy(words.data() + size_t(cpu)*stride, row, sizeof row);
    }
  } else {
    read(words.data(), unsigned(count));
  }
  return true;
}

inline void total(const std::vector<uint32_t>& words, int32_t* out) {
  uint32_t sums[kLoadWords]{};
  for (size_t i = 0; i < words.size(); ++i) sums[i % kLoadWords] += words[i];
  memcpy(out, sums, sizeof sums);
}
}  // namespace idroid::host_cpu
