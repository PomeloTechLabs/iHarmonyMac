// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_persona.h"
#include <cassert>

int main() {
  using namespace idroid;
  // A desktop may have both a seeded proxy and one added by launchd.
  uint8_t table[3][348]{};
  persona::Query entry{2, 1000, 5, {}, "mobile"};
  std::memcpy(table[0], &entry, sizeof entry);
  entry = {2, 1001, 6, {}, "systemproxy"};
  std::memcpy(table[1], &entry, sizeof entry);
  entry = {2, 199, 6, {}, "desktop"};
  std::memcpy(table[2], &entry, sizeof entry);
  uint32_t ids[3]{};
  uint64_t found = 9;
  auto run = [&](persona::Query q) { return q.find(table, 3, ids, found); };
  assert(!run({1, UINT32_MAX, 6, {}, ""}) && found == 2 && ids[0] == 1001 && ids[1] == 199);
  assert(!run({2, UINT32_MAX, 0, {}, "mobile"}) && found == 1 && ids[0] == 1000);
  assert(!run({2, 199, 0, {}, ""}) && found == 1 && ids[0] == 199);
  assert(!run({1, 199, 6, {}, "desktop"}) && found == 1 && ids[0] == 199);
  assert(run({1, 199, 6, {}, "desk"}) == darwin::ESRCH_ && !found);
  assert(run({2, 1000, 6, {}, "mobile"}) == darwin::ESRCH_ && !found);
  assert(run({2, 0, 0, {}, ""}) == darwin::ESRCH_ && !found);
  assert(run({1, UINT32_MAX, 0, {}, ""}) == darwin::EINVAL_ && !found);
  assert(run({3, 1001, 0, {}, ""}) == darwin::EINVAL_ && !found);
  assert(run({2, 199, -1, {}, ""}) == darwin::EINVAL_ && !found);
  assert(run({2, 199, 9, {}, ""}) == darwin::EINVAL_ && !found);
}
