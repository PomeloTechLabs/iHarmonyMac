// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <fcntl.h>

namespace idroid::mac_audio {
// The write end is inherited across the simulated exec, like the log fd.
// Only give the plug-in its own closable copy. There is no TCP listener.
inline int output = -1;
inline int open_output(bool cloexec) {
  return fcntl(output, cloexec ? F_DUPFD_CLOEXEC : F_DUPFD, 3);
}
inline constexpr uint32_t format[] = {0x55414449, 48000, 2, 16};
inline bool header(const void* p, size_t bytes) {
  return bytes == sizeof(format) && !memcmp(p, format, sizeof(format));
}

// Count the input before renderer startup, retry and queue admission.
// One packed stereo frame is silent only if both samples are zero.
struct InputStats {
  uint64_t frames{}, nonzero{};
  bool observe(const uint32_t* data, size_t count) {
    frames += count;
    const auto before = nonzero;
    nonzero += std::count_if(data, data + count, [](uint32_t frame) { return frame != 0; });
    return before != nonzero;
  }
};

// S16LE stereo, one producer (socket reader) and one real-time consumer.
// Reject a whole late cycle rather than letting the sound drift indefinitely.
struct Queue {
  static constexpr size_t frame = 4;
  // Keep the existing socket packet bound. Two 4096-frame WebKit cycles
  // plus the two 20 ms periods we may leave queued while priming.
  static constexpr size_t packet_frames = 8192;
  static constexpr unsigned max_callback = 960, max_prime = 2;
  static constexpr size_t capacity = (packet_frames + max_prime * max_callback) * frame;
  unsigned char data[capacity];
  size_t high_water_frames = 0;  // producer only
  uint64_t recovered_frames = 0, rejected_nonzero = 0;
  std::atomic<uint64_t> head{0}, tail{0}, silence{0};
  // End of the last real input on the sink clock, including priming and
  // any earlier gaps. Publish before tail so an empty queue is conclusive.
  std::atomic<uint64_t> last_input_end{0};
  uint64_t sink_bytes = 0, gap_bytes = 0, trailing_bytes = 0;
  bool played_through(int64_t position) const {
    if (position < 0 || tail.load(std::memory_order_acquire) != head.load(std::memory_order_relaxed))
      return false;
    const auto end = last_input_end.load(std::memory_order_relaxed);
    return end && static_cast<uint64_t>(position) >= end;
  }
  // Written before starting the renderer. WebKit can send 4096 frames at
  // 85 ms intervals while the sink asks for 960 frames every 20 ms.
  size_t producer_frames = 0;
  // Consumer only. Release even a one-packet UI sound on the third
  // request. Never wait inside render().
  unsigned prime_waits = 0;
  bool primed = false;
  // Read these only after releasing the renderer. The input counter can
  // include rejected packets and audio still waiting in the queue.
  uint64_t rendered_nonzero = 0, callbacks = 0, first_short = 0, last_short = 0;
  static constexpr unsigned callback_frames(size_t period) {
    return period >= max_callback ? max_callback : period >= 480 ? 480 : 240;
  }
  size_t render(void* dst, size_t size) {
    ++callbacks;
    if (!primed) {
      const auto buffered = head.load(std::memory_order_acquire) - tail.load(std::memory_order_relaxed);
      const size_t two_requests = 2 * std::min(size, capacity / 2);
      // One large packet satisfies two requests but can run dry before
      // the next packet arrives. Keep the same two-callback time bound.
      const size_t target = producer_frames > two_requests / frame
          ? 2 * std::min(producer_frames, capacity / (2 * frame)) * frame
          : two_requests;
      if (buffered < target && prime_waits < max_prime) {
        ++prime_waits;
        sink_bytes += size;
        memset(dst, 0, size);
        return 0;
      }
      primed = true;
    }
    const auto n = pull(dst, size);
    if (n < size) {
      if (!first_short) first_short = callbacks;
      last_short = callbacks;
    }
    // The renderer owns dst and need not align it to a uint32_t.
    uint64_t audible = 0;
    for (size_t i = 0; i < n; i += frame) {
      uint32_t pair;
      memcpy(&pair, static_cast<const unsigned char*>(dst) + i, frame);
      audible += pair != 0;
    }
    rendered_nonzero += audible;
    return n;
  }
  static_assert(std::atomic<uint64_t>::is_always_lock_free);

  bool push(const void* src, size_t size) {
    const auto pos = head.load(std::memory_order_relaxed);
    const auto queued = pos - tail.load(std::memory_order_acquire);
    if (!size || size % frame || size > capacity || queued > capacity - size) return false;
    high_water_frames = std::max(high_water_frames, size_t(queued + size) / frame);
    const auto first = std::min(size, capacity - pos % capacity);
    memcpy(data + pos % capacity, src, first);
    memcpy(data, static_cast<const unsigned char*>(src) + first, size - first);
    head.store(pos + size, std::memory_order_release);
    return true;
  }
  // Socket reader only. Keep the current packet in its receive buffer
  // through a brief scheduling slip. Bound retries by the duration of
  // that packet and at most two 20 ms periods. Never split or reorder it.
  template<class Wait>
  bool submit(const void* src, size_t size, Wait wait) {
    if (!size || size % frame || size > packet_frames * frame) return false;
    if (push(src,size)) return true;
    const unsigned budget = std::min<size_t>(size/frame, 2*max_callback) * 1000 / format[1];
    for (unsigned ms=1; ms<=budget; ++ms) {
      if (!wait(ms)) break;
      if (push(src,size)) {
        recovered_frames += size/frame;
        return true;
      }
    }
    return false;
  }
  size_t pull(void* dst, size_t size) {
    const auto pos = tail.load(std::memory_order_relaxed);
    const auto n = std::min<size_t>(size - size % frame, head.load(std::memory_order_acquire) - pos);
    const auto first = std::min(n, capacity - pos % capacity);
    memcpy(dst, data + pos % capacity, first);
    memcpy(static_cast<unsigned char*>(dst) + first, data, n - first);
    if (n) {
      // Padding only becomes an interior gap if input actually resumes.
      gap_bytes += trailing_bytes;
      trailing_bytes = 0;
      last_input_end.store((sink_bytes + n + frame - 1) / frame, std::memory_order_relaxed);
    }
    sink_bytes += size;
    trailing_bytes += size - n;
    tail.store(pos + n, std::memory_order_release);
    if (size > n) {
      memset(static_cast<unsigned char*>(dst) + n, 0, size - n);
      silence.fetch_add(size - n, std::memory_order_relaxed);
    }
    return n;
  }
  // Called only after renderer release.
  void reset() {
    head = tail = silence = 0;
    last_input_end = 0;
    sink_bytes = gap_bytes = trailing_bytes = 0;
    primed = false;
    producer_frames = 0;
    high_water_frames = 0;
    recovered_frames = rejected_nonzero = 0;
    prime_waits = 0;
    rendered_nonzero = callbacks = first_short = last_short = 0;
  }
};
}  // namespace idroid::mac_audio
