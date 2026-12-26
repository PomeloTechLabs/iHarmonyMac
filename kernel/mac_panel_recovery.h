// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>

namespace idroid::mac_gpu {

// Called only after a compile was observed during the normal present wait.
// The compiler can drop its busy count before the queue posts the answer.
// Allow one final wait for that answer, within the original hard deadline.
template<class Time, class Now, class Compiling, class Wait>
void wait_for_compile_reply(Time deadline, Now now, Compiling compiling, Wait wait) {
  using namespace std::chrono_literals;
  for (;;) {
    const auto start = now();
    if (start >= deadline) return;
    const bool active = compiling();
    const auto step = start + (active ? 40ms : 20ms);
    if (wait(step < deadline ? step : deadline) || !active) return;
  }
}

// Only the serial swap stream changes the retry policy. Readback threads
// can report a completed GPU transfer, never present a saved frame.
class PanelRecovery {
 public:
  using Clock = std::chrono::steady_clock;
  bool ready(Clock::time_point now, bool drained) const {
    return failures_ < 3 || (drained && now >= retry_at_);
  }

  // A completed surface download is evidence the control queue is moving.
  // It does not acknowledge a present. Allow at most one earlier probe per
  // outage, only on a new swap after all pending replies have retired.
  void downloaded(Clock::time_point now) {
    download_ms_.store(milliseconds(now), std::memory_order_relaxed);
  }

  bool probe_after_download(Clock::time_point now, bool drained) {
    if (!drained || probed_ || delay_ms_ < 4000 || now >= retry_at_) return false;
    const auto stamp = download_ms_.load(std::memory_order_relaxed);
    const auto last_miss = milliseconds(retry_at_) - delay_ms_;
    const auto age = milliseconds(now) - stamp;
    if (!stamp || stamp < last_miss + 1000 || age < 0 || age > 500) return false;
    probed_ = true;
    return true;
  }

  // Keep trying through isolated misses. Each unsuccessful probe then
  // costs one present, with exponential backoff up to thirty seconds.
  unsigned missed(Clock::time_point now) {
    if (failures_ < 3) ++failures_;
    if (failures_ < 3) return 0;
    delay_ms_ = delay_ms_ >= 15000 ? 30000 : delay_ms_ ? delay_ms_ * 2 : 1000;
    retry_at_ = now + std::chrono::milliseconds(delay_ms_);
    return delay_ms_;
  }

  // Only called after the exact control reply and a new swapchain image.
  // Retain the conservative surface lifetime for the first good frame.
  bool completed() {
    const bool copied = failures_ == 0;
    failures_ = delay_ms_ = 0;
    probed_ = false;
    return copied;
  }

 private:
  static int64_t milliseconds(Clock::time_point t) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(t.time_since_epoch()).count();
  }
  std::atomic<int64_t> download_ms_{0};
  bool probed_ = false;
  unsigned failures_ = 0, delay_ms_ = 0;
  Clock::time_point retry_at_{};
};

}  // namespace idroid::mac_gpu
