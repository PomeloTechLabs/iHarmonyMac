// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <cstring>

#include "mac_proc_identity.h"

using namespace idroid;
template<class T> T get(const uint8_t* p) {
  T v;
  memcpy(&v, p, sizeof v);
  return v;
}

static void identifiers() {
  const uint8_t uuid[16] = {0xaa, 7, 2, 6, 0, 1, 7, 15, 9, 3, 10, 4, 1, 1, 2, 0xef};
  const int32_t parents[] = {-1, 0, 1, 52, INT32_MAX};
  for (int32_t ppid : parents) {
    uint8_t standalone[56]{}, combined[192]{};
    memset(combined, 0xd3, 136);
    mac_process::identity(standalone, uuid, 77, ppid, 4, true);
    mac_process::identity(combined, uuid, 77, ppid, 4, true);
    for (int i = 0; i < 136; ++i) assert(combined[i] == 0xd3);
    assert(!memcmp(combined + 136, standalone, 56));
    assert(!memcmp(standalone, uuid, 16));
    assert(get<uint64_t>(standalone + 16) == 77);
    assert(get<uint64_t>(standalone + 24) == (ppid > 0 ? uint64_t(ppid) : 0));
    assert(get<uint32_t>(standalone + 32) == 4);
    for (int i = 36; i < 56; ++i) assert(!standalone[i]);
    mac_process::identity(standalone, uuid, 77, ppid, 9, false);
    mac_process::identity(combined, uuid, 77, ppid, 9, false);
    assert(get<uint64_t>(standalone + 24) == 1 && get<uint32_t>(standalone + 32) == 9);
    assert(!get<uint64_t>(combined + 136 + 24) && !get<uint32_t>(combined + 136 + 32));
  }
}

int main() {
  identifiers();
  struct Process {
    struct { uint32_t euid = 501; } cred;
    bool exited{};
    char path[32] = "/Guest/Two Words\0ignored";
  } process;
  uint32_t uid = 501;
  bool locked = false;
  uint64_t length = 0;
  uint8_t result[80];
  constexpr uint64_t buf = 0x100, len = 0x200;
  auto snapshot = [&](auto& record, int32_t pid) {
    assert(pid > 0 && !locked);
    locked = true;
    const auto n = record.capture(pid == 42 ? &process : nullptr, uid);
    locked = false;
    return n;
  };
  auto copy = [&](void* local, uint64_t addr, size_t size, bool output) {
    assert(!locked);
    if (addr == len && size == sizeof length) {
      if (output) memcpy(&length, local, size);
      else memcpy(local, &length, size);
      return true;
    }
    if (addr != buf || size > sizeof result || !output) return false;
    memcpy(result, local, size);
    return true;
  };
  auto query = [&](int32_t pid, uint64_t b, uint64_t l) {
    mac_process::ProcArgs<sizeof process.path> record{};
    memset(result, 0xab, sizeof result);
    return record.query(pid, b, l, snapshot, copy);
  };
  constexpr char path[] = "/Guest/Two Words";
  constexpr size_t full = 4 + 2 * sizeof path + 1;
  assert(!query(42, 0, 0));
  assert(query(42, buf, 0) == darwin::EFAULT_);
  assert(query(42, buf, 9) == darwin::EFAULT_);
  assert(query(42, 0, 9) == darwin::EFAULT_);
  assert(!query(42, 0, len) && length == full && result[0] == 0xab);
  assert(query(42, 9, len) == darwin::EFAULT_);
  assert(!query(42, buf, len) && length == full && result[length] == 0xab);
  assert(get<int32_t>(result) == 1 && result[full - 1] == 0);
  assert(!memcmp(result + 4, path, sizeof path));
  assert(!memcmp(result + 4 + sizeof path, path, sizeof path));
  uint8_t expected[full];
  memcpy(expected, result, full);
  for (length = 0; length <= 4; ++length)
    assert(query(42, buf, len) == darwin::EINVAL_ && result[0] == 0xab);
  for (size_t n = 5; n <= full; ++n) {
    length = n;
    assert(!query(42, buf, len) && length == n && result[n] == 0xab);
    assert(!memcmp(result, expected, n));
  }
  length = 1048581;
  assert(query(42, buf, len) == darwin::EINVAL_);
  length = 1048580;
  assert(!query(42, buf, len) && length == full);
  assert(query(-1, buf, len) == darwin::EINVAL_);
  assert(query(0, buf, len) == darwin::EINVAL_);
  assert(query(88, 0, len) == darwin::EINVAL_);
  uid = 502;
  assert(query(42, 0, len) == darwin::EINVAL_);
  assert(query(42, buf, len) == darwin::EINVAL_ && result[0] == 0xab);
  uid = 0;
  assert(!query(42, buf, len) && !memcmp(result, expected, full));
  process.exited = true;
  assert(query(42, buf, len) == darwin::EINVAL_);
  process.exited = false;
  process.path[0] = 0;
  assert(query(42, 0, len) == darwin::EINVAL_);
  memset(process.path, 'a', sizeof process.path);
  assert(query(42, 0, len) == darwin::EINVAL_);
  process.path[sizeof process.path - 1] = 0;
  length = sizeof result;
  assert(!query(42, buf, len) && length == 4 + 2 * sizeof process.path + 1);
  assert(!result[length - 1] && result[length] == 0xab);
}
