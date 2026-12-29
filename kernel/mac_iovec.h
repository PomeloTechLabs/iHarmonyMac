// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cerrno>
#include <cstdint>
#include <memory>
#include <new>
#include <sys/uio.h>
#include "darwin.h"
#include "host_memory.h"
#include "memobj.h"
#include "vm.h"

namespace idroid::trap {
// Darwin and the host share the 64-bit iovec layout. Snapshot only the
// descriptors. Data stays in guest pages, including during a CoW retry.
class GuestVectors {
  static_assert(sizeof(iovec) == 16 && sizeof(ssize_t) == 8);
  iovec small[8];
  std::unique_ptr<iovec[]> large;
  int count = 0;
  uint64_t bytes = 0;

public:
  iovec* data() { return large ? large.get() : small; }
  uint64_t length() const { return bytes; }

  int capture(uint64_t addr, int n) {
    if (n <= 0 || n > 1024) return darwin::EINVAL_;
    const size_t size = size_t(n) * sizeof(iovec);
    if (!vm::range_in_guest(addr, size)) return darwin::EFAULT_;
    if (size > sizeof small) {
      large.reset(new (std::nothrow) iovec[n]);
      if (!large) return darwin::ENOMEM_;
    }
    iovec* v = data();
    if (copy_local(v, reinterpret_cast<const void*>(addr), size) != ssize_t(size))
      return darwin::EFAULT_;
    uint64_t sum = 0;
    for (int i = 0; i < n; ++i) {
      const auto len = v[i].iov_len;
      if (len > INT64_MAX - sum) return darwin::EINVAL_;
      if (len && !vm::range_in_guest(uintptr_t(v[i].iov_base), len)) return darwin::EFAULT_;
      sum += len;
    }
    bytes = sum;
    count = n;
    return 0;
  }

  bool prepare_write() {
    const int saved = errno;
    bool hit = false;
    const iovec* v = data();
    for (int i = 0; i < count; ++i)
      if (v[i].iov_len) hit |= memobj::prepare_write(uintptr_t(v[i].iov_base), v[i].iov_len);
    errno = saved;
    return hit;
  }
};
}  // namespace idroid::trap
