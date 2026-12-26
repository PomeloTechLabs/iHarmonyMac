// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_panel_recovery.h"
#include <cassert>
#include <cstdio>

int main() {
  using namespace std::chrono_literals;
  using idroid::mac_gpu::PanelRecovery;
  // The compile finishes just before a poll, followed by the exact reply
  // just after it. The readback path must still win on a missing reply.
  auto check = [](int busy_until, int answer, int expected, int count) {
    using Clock = PanelRecovery::Clock;
    const Clock::time_point start{};
    auto now = start + 160ms;
    int waits = 0;
    idroid::mac_gpu::wait_for_compile_reply(
        start + 450ms, [&] { return now; },
        [&] { return now < start + std::chrono::milliseconds(busy_until); },
        [&](auto until) {
          assert(now < until && until <= start + 450ms);
          ++waits;
          const auto reply = start + std::chrono::milliseconds(answer);
          now = reply < until ? reply : until;
          return now == reply;
        });
    assert(now == start + std::chrono::milliseconds(expected) && waits == count);
  };
  check(196, 203, 203, 2);
  check(196, 225, 220, 2);
  check(160, 165, 165, 1);
  check(400, 185, 185, 1);
  check(438, 480, 450, 8);
  check(900, 900, 450, 8);
  PanelRecovery policy;
  PanelRecovery::Clock::time_point now;
  assert(policy.ready(now, false) && policy.completed());
  assert(!policy.missed(now) && policy.ready(now, false));
  assert(!policy.missed(now) && policy.ready(now, false));
  assert(!policy.completed() && policy.completed());
  assert(!policy.missed(now) && !policy.missed(now));
  const unsigned delays[] = {1000, 2000, 4000, 8000, 16000, 30000, 30000};
  for (unsigned ms : delays) {
    assert(policy.missed(now) == ms);
    now += std::chrono::milliseconds(ms);
    assert(!policy.ready(now - 1ms, true));
    assert(!policy.ready(now, false));
    assert(!policy.ready(now + 1h, false));
    assert(policy.ready(now, true));
  }
  assert(!policy.completed() && policy.ready(now, false));
  assert(policy.completed());
  assert(!policy.missed(now) && !policy.missed(now) && policy.missed(now) == 1000);
  for (int run = 0; run < 2; ++run) {
    now += 1s;
    assert(policy.missed(now) == 2000);
    now += 2s;
    assert(policy.missed(now) == 4000);
    assert(!policy.probe_after_download(now+1s, true));
    policy.downloaded(now+999ms);
    assert(!policy.probe_after_download(now+1s, true));
    policy.downloaded(now+1s);
    assert(!policy.probe_after_download(now+1501ms, true));
    policy.downloaded(now+2s);
    assert(!policy.probe_after_download(now+2s, false));
    assert(policy.probe_after_download(now+2s, true));
    assert(policy.missed(now+2s) == 8000);
    policy.downloaded(now+4s);
    assert(!policy.probe_after_download(now+4s, true));
    assert(!policy.ready(now+4s, true) && policy.ready(now+10s, true));
    assert(!policy.completed() && policy.completed());
    now += 11s;
    assert(!policy.missed(now) && !policy.missed(now) && policy.missed(now) == 1000);
  }
  puts("Panel: isolated misses, late replies, bounded retry, conservative first swap and reset passed");
}
