// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "darwin.h"
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace idroid::persona {
// FIND and FIND_BY_TYPE use the common v1 prefix, even for a v2 record.
// Match the supplied fields together, as in iDroid #4767. A lookup neither
// allocates a new identity nor changes the caller's credentials.
struct Query {
  uint32_t version, id;
  int32_t type;
  uint8_t unused[76];
  char name[256];

  template<size_t N>
  int find(const uint8_t (&info)[N][348], size_t count,
           uint32_t (&ids)[N], uint64_t& found) const {
    found = 0;
    if (count > N || (version != 1 && version != 2) || type < 0 || type > 8 ||
        (!name[0] && id == UINT32_MAX && !type)) return darwin::EINVAL_;
    for (size_t i = 0; i < count; ++i) {
      uint32_t candidate;
      int32_t kind;
      std::memcpy(&candidate, info[i] + offsetof(Query, id), sizeof candidate);
      std::memcpy(&kind, info[i] + offsetof(Query, type), sizeof kind);
      if (id != UINT32_MAX && id != candidate) continue;
      if (type && type != kind) continue;
      const auto* label = reinterpret_cast<const char*>(info[i] + offsetof(Query, name));
      if (name[0] && std::strncmp(name, label, sizeof name)) continue;
      ids[found++] = candidate;
    }
    return found ? 0 : darwin::ESRCH_;
  }
};
static_assert(sizeof(Query) == 344 && offsetof(Query, name) == 88);
}  // namespace idroid::persona
