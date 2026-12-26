// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <math.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

// Pack both controls into one lock-free snapshot per WriteMix. Zero volume
// and mute are independent. The host media volume remains authoritative.
enum { kGainOne = 65536, kGainMute = 1 << 17 };
#define MINE_MIN_DB (-96.0f)
static inline float gain_from_db(float db) {
  return db <= MINE_MIN_DB ? 0.f : db >= 0.f ? 1.f : powf(10.f, db / 20.f);
}
static inline float gain_to_db(float scalar) {
  return scalar <= 0.f ? MINE_MIN_DB : scalar >= 1.f ? 0.f : fmaxf(MINE_MIN_DB, 20.f * log10f(scalar));
}
static inline float gain_scalar(uint32_t state) {
  return (state & ~kGainMute) / (float)kGainOne;
}
static inline uint32_t gain_level(float scalar) {
  return scalar <= 0.f ? 0 : scalar >= 1.f ? (uint32_t)kGainOne : (uint32_t)(scalar * (float)kGainOne + 0.5f);
}
static inline void gain_apply(uint32_t state, int16_t* pcm, size_t samples) {
  if (state == kGainOne) return;
  if (!state || (state & kGainMute)) {
    memset(pcm, 0, samples * sizeof(*pcm));
    return;
  }
  for (size_t i = 0; i < samples; ++i)
    pcm[i] = (int16_t)((int32_t)pcm[i] * (int32_t)state / kGainOne);
}
