// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "mac_audio.h"
#include <hilog/log.h>
#include <ohaudio/native_audiorenderer.h>
#include <ohaudio/native_audiostreambuilder.h>
#include <chrono>
#include <cerrno>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <time.h>
#include <unistd.h>

namespace idroid::mac_audio {
inline OH_AudioData_Callback_Result render(OH_AudioRenderer*, void* user, void* buffer, int32_t size) {
  if (!buffer || size <= 0) return AUDIO_DATA_CALLBACK_RESULT_INVALID;
  static_cast<Queue*>(user)->render(buffer, size);
  return AUDIO_DATA_CALLBACK_RESULT_VALID;
}

inline OH_AudioRenderer* start(Queue& queue, size_t period) {
  OH_AudioStreamBuilder* b = nullptr;
  OH_AudioRenderer* r = nullptr;
  auto code = OH_AudioStreamBuilder_Create(&b, AUDIOSTREAM_TYPE_RENDERER);
  if (!code) code = OH_AudioStreamBuilder_SetSamplingRate(b, format[1]);
  if (!code) code = OH_AudioStreamBuilder_SetChannelCount(b, format[2]);
  if (!code) code = OH_AudioStreamBuilder_SetSampleFormat(b, AUDIOSTREAM_SAMPLE_S16LE);
  if (!code) code = OH_AudioStreamBuilder_SetEncodingType(b, AUDIOSTREAM_ENCODING_TYPE_RAW);
  if (!code) code = OH_AudioStreamBuilder_SetRendererInfo(b, AUDIOSTREAM_USAGE_MOVIE);
  const auto requested = Queue::callback_frames(period);
  queue.producer_frames = period;
  // A device may negotiate a different period. The queue always primes
  // from the actual request size, even when the optional hint is refused.
  if (!code) OH_AudioStreamBuilder_SetFrameSizeInCallback(b, requested);
  if (!code) code = OH_AudioStreamBuilder_SetRendererWriteDataCallback(b, render, &queue);
  if (!code) code = OH_AudioStreamBuilder_GenerateRenderer(b, &r);
  if (b) OH_AudioStreamBuilder_Destroy(b);
  int32_t negotiated = 0;
  if (!code && OH_AudioRenderer_GetFrameSizeInCallback(r, &negotiated) != AUDIOSTREAM_SUCCESS)
    negotiated = 0;
  if (!code) code = OH_AudioRenderer_Start(r);
  OH_LOG_Print(LOG_APP, code ? LOG_WARN : LOG_INFO, 0x1200, "IHarmony",
               "macOS PCM renderer start=%{public}d requested=%{public}u negotiated=%{public}d",
               static_cast<int>(code), requested, negotiated);
  if (!code) return r;
  if (r) OH_AudioRenderer_Release(r);
  return nullptr;
}

// Per boot. Poll only this child's private channel. Do not hold audio focus
// for an idle desktop or tie renderer lifetime to the panel's frame rate.
inline void speaker(int fd) {
  using Clock = std::chrono::steady_clock;
  Clock::time_point last_sound{}, retry{}, report{};
  Queue queue;
  OH_AudioRenderer* r = nullptr;
  uint32_t data[Queue::packet_frames];
  bool ready = false;
  uint64_t dropped = 0, active = 0;
  InputStats input;
  auto stats = [&] {
    int64_t written = -1, position = -1, stamp = -1;
    uint32_t underruns = 0;
    if (OH_AudioRenderer_GetFramesWritten(r, &written) != AUDIOSTREAM_SUCCESS) written = -1;
    const auto underflow = OH_AudioRenderer_GetUnderflowCount(r, &underruns);
    // Sample the sink off the real-time thread. A successful WriteData
    // callback alone does not indicate that playback is progressing.
    const auto status = OH_AudioRenderer_GetTimestamp(r, CLOCK_MONOTONIC, &position, &stamp);
    OH_LOG_Print(LOG_APP, LOG_INFO, 0x1200, "IHarmony",
        "macOS PCM active=%{public}llu consumed=%{public}llu padded=%{public}llu dropped=%{public}llu written=%{public}lld underruns=%{public}lld position=%{public}lld stampNs=%{public}lld status=%{public}d",
        (unsigned long long)active, (unsigned long long)queue.tail.load()/4,
        (unsigned long long)queue.silence.load()/4, (unsigned long long)dropped,
        (long long)written, underflow == AUDIOSTREAM_SUCCESS ? (long long)underruns : -1LL,
        status == AUDIOSTREAM_SUCCESS ? (long long)position : -1LL,
        status == AUDIOSTREAM_SUCCESS ? (long long)stamp : -1LL, static_cast<int>(status));
  };
  auto stop = [&](bool drained = false) {
    if (!r) return;
    stats();
    OH_AudioRenderer_Stop(r);
    OH_AudioRenderer_Release(r);
    OH_LOG_Print(LOG_APP, LOG_INFO, 0x1200, "IHarmony",
        "macOS PCM initial waits=%{public}u nonzeroFrames=%{public}llu renderedNonzero=%{public}llu callbacks=%{public}llu shortFirst=%{public}llu shortLast=%{public}llu peakQueued=%{public}u recoveredFrames=%{public}llu rejectedNonzero=%{public}llu gapFrames=%{public}llu tailFrames=%{public}llu drained=%{public}d",
        queue.prime_waits, (unsigned long long)input.nonzero, (unsigned long long)queue.rendered_nonzero,
        (unsigned long long)queue.callbacks, (unsigned long long)queue.first_short, (unsigned long long)queue.last_short,
        static_cast<unsigned>(queue.high_water_frames), (unsigned long long)queue.recovered_frames,
        (unsigned long long)queue.rejected_nonzero, (unsigned long long)(queue.gap_bytes / Queue::frame),
        (unsigned long long)(queue.trailing_bytes / Queue::frame), static_cast<int>(drained));
    r = nullptr;
    queue.reset();
    active = dropped = 0;
  };
  for (;;) {
    pollfd p{fd, POLLIN, 0};
    int rc = poll(&p, 1, r ? 500 : -1);
    if (rc < 0 && errno == EINTR) continue;
    if (rc < 0 || (rc && !(p.revents & POLLIN))) break;
    const auto now = Clock::now();
    // A producer that vanished need not keep the endpoint alive for two
    // seconds. An empty socket alone says nothing about the hardware queue.
    // Keep the normal idle timeout for a silent producer or an unknown clock.
    if (!rc && r) {
      int64_t position = -1, stamp = -1;
      if (OH_AudioRenderer_GetTimestamp(r, CLOCK_MONOTONIC, &position, &stamp) == AUDIOSTREAM_SUCCESS &&
          stamp > 0 && queue.played_through(position)) stop(true);
    }
    if (r && now - last_sound > std::chrono::seconds(2)) stop();
    if (!rc) continue;
    ssize_t n = recv(fd, data, sizeof data, MSG_TRUNC | MSG_DONTWAIT);
    if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
    if (n <= 0) break;
    if (n == sizeof format && data[0] == format[0]) {
      ready = header(data, n);
      OH_LOG_Print(LOG_APP, LOG_INFO, 0x1200, "IHarmony", "macOS PCM format ready=%{public}d", ready);
      continue;
    }
    if (!ready || n % 4 || n > static_cast<ssize_t>(sizeof data)) continue;
    const auto frames = n / 4;
    const auto before = input.frames;
    const auto previous_nonzero = input.nonzero;
    const bool first = !input.nonzero;
    const bool sound = input.observe(data, frames);
    if (!before || (first && sound) || before / 240000 != input.frames / 240000)
      OH_LOG_Print(LOG_APP, LOG_INFO, 0x1200, "IHarmony",
          "macOS PCM received=%{public}llu cycle=%{public}d nonzero=%{public}d nonzeroFrames=%{public}llu",
          (unsigned long long)input.frames, static_cast<int>(frames), sound,
          (unsigned long long)input.nonzero);
    if (now < retry) continue;
    if (!r && !sound) continue;
    if (sound) last_sound = now;
    if (!queue.submit(data, n, [&](unsigned ms) {
          if (!r) return false;
          const auto target = now + std::chrono::milliseconds(ms);
          if (Clock::now() < target) std::this_thread::sleep_until(target);
          return true;
        })) {
      dropped += frames;
      queue.rejected_nonzero += input.nonzero - previous_nonzero;
    }
    else if (sound) active += frames;
    if (!r) {
      r = start(queue, frames);
      if (!r) {
        queue.reset();
        active = dropped = 0;
        retry = now + std::chrono::seconds(3);
      }
      report = now + std::chrono::seconds(2);
    } else if (now >= report) {
      stats();
      report = now + std::chrono::seconds(5);
    }
  }
  stop();
  close(fd);
}
}  // namespace idroid::mac_audio
