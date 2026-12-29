// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "mac_launch_demand.h"
#include <algorithm>
#include <cstdint>
#include <iterator>

namespace idroid::launch_events {

// The plan is generated from matching standalone and cached dictionaries.
// A zero width denotes a half-open XML range, otherwise a binary dictionary.
struct Edit {
  uint32_t offset, end_or_slot;
  uint8_t count, width;
  bool apply(std::string& bytes) const {
    if (width)
      return bytes.starts_with("bplist00") &&
             launch_demand::drop_pair(bytes, offset, end_or_slot, count, width);
    if (count || offset >= end_or_slot || end_or_slot > bytes.size()) return false;
    auto pair = std::string_view(bytes).substr(offset, end_or_slot - offset);
    if (!pair.starts_with("<key>LaunchEvents</key>")) return false;
    std::memset(bytes.data() + offset, ' ', pair.size());
    return true;
  }
};

struct Entry {
  const char* path;
  const char* original;
  const char* projected;
  Edit file, cache;
};

#include "mac_launch_events.inc"
#if defined(MINE_UPDATE_LOOKUP_TRIAL)
#include "mac_update_trial.inc"

// The trial is layered over a complete, verified base. Failure leaves both
// the existing 124 files and their aggregate cache usable in this session.
template<class Stage, class Verify>
bool prepare_update(std::string& cache, Stage stage, Verify verify) {
  if (!verify(cache, cache_digest) || !stage(update)) return false;
  std::string next = cache;
  if (!update.cache.apply(next) || !verify(next, update_digest)) return false;
  cache.swap(next);
  return true;
}
#endif

inline const Entry* find(std::string_view path) {
  if (!path.starts_with("/System/Library/Launch")) return nullptr;
  auto it = std::lower_bound(std::begin(entries), std::end(entries), path,
                             [](const Entry& item, std::string_view key) { return item.path < key; });
  return it != std::end(entries) && path == it->path ? it : nullptr;
}

// The input is the already verified Settings projection. Never leave it
// half edited if a missing job, a bad digest or a storage failure occurs.
template<class Stage, class Verify>
bool prepare(std::string& settings_cache, Stage stage, Verify verify) {
  if (!verify(settings_cache, launch_demand::cache.projected)) return false;
  std::string next = settings_cache;
  for (const auto& job : entries)
    if (!stage(job) || !job.cache.apply(next)) return false;
  if (!verify(next, cache_digest)) return false;
  settings_cache.swap(next);
  return true;
}

template<class Verify>
bool project(const Entry& job, std::string& bytes, Verify verify) {
  return verify(bytes, job.original) && job.file.apply(bytes) && verify(bytes, job.projected);
}
}  // namespace idroid::launch_events
