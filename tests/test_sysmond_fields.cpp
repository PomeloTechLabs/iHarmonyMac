// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <cstring>
#include <atomic>

#include "sdk/include/mine/kinfo_abi.h"
#include "mac_process_list.h"
#include "mac_task_metrics.h"

int main() {
  using namespace idroid;
  proc::TaskMetrics m{};
  assert(m.counters("321 (helper 1) S 1 2 3 4 5 6 7 8 9 10 127 34 0 0 0 0 7 0 ", 100, 24000000));
  int32_t out[14];
  memset(out, 0x2a, sizeof out);
  assert(m.power(out + 1, 11) == 0 && out[1] == 0x2a2a2a2a);
  assert(m.power(out + 1, 12) == 12 && m.power(out + 1, 128) == 12);
  assert(out[0] == 0x2a2a2a2a && out[13] == 0x2a2a2a2a);
  uint64_t durations[2];
  memcpy(durations, out + 1, sizeof durations);
  assert(durations[0] == 30480000 && durations[1] == 8160000);
  for (int i = 5; i < 13; ++i) assert(!out[i]);
  proc::WorkqueueInfo wq{3};
  uint32_t fields[4];
  static_assert(sizeof fields == sizeof wq);
  memcpy(fields, &wq, sizeof fields);
  assert(fields[0] == 3 && !fields[1] && !fields[2] && !fields[3]);
  // A statistics port may be passed between processes. Validate its
  // executable and current caller before sending any additional fields.
  struct P {
    struct { uint32_t ruid = 501, euid = 501, svuid = 501; } cred;
    std::atomic<uint32_t> execs{};
    int32_t pid{};
    bool used = true, exited{}, deny_attach{}, sandboxed{};
  } caller, target;
  caller.pid = 1;
  target.pid = 2;
  auto ticket = [&] { return mac_process::ticket(caller, target, caller.cred.euid); };
  const auto original = ticket();
  assert(original && uint32_t(original) == 2);
  target.execs++;
  assert(ticket() && ticket() != original);
  caller.sandboxed = true;
  assert(!ticket());
  caller.sandboxed = false;
  target.cred.svuid = 0;
  assert(!ticket());
  caller.cred.euid = 0;
  assert(ticket());
  target.deny_attach = true;
  assert(!ticket());
  target.deny_attach = false;
  target.exited = true;
  assert(!ticket());
}
