// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "mac_reuse.h"

namespace idroid::zero {

enum class Result : int {
  Ok = 0,
  InvalidAddress = 1,     // KERN_INVALID_ADDRESS / EINVAL
  ProtectionFailure = 2,  // KERN_PROTECTION_FAILURE / EACCES
  InvalidArgument = 4,    // KERN_INVALID_ARGUMENT / EINVAL (unsupported backing/sharing)
};

// Strictly checks /proc/self/maps over [vlo, vhi):
// - Complete contiguous coverage with no holes (else InvalidAddress).
// - No guest free-space hole in PROT_NONE reservation (is_free_page -> InvalidAddress).
// - Every VMA must be writable and non-executable (else ProtectionFailure).
// - Every VMA must be private and anonymous (perms[3] == 'p', inode == 0, no file/memfd path;
//   else InvalidArgument).
template <class IsFreePage>
inline Result preflight_maps(uint64_t vlo, uint64_t vhi, IsFreePage is_free_page) {
  if (vlo >= vhi) return Result::Ok;
  int fd = ::open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return Result::InvalidArgument;

  char chunk[16 << 10];
  char line[1024];
  size_t ll = 0;
  uint64_t next = vlo;
  Result status = Result::InvalidAddress;
  bool done = false;

  auto parse_line = [&]() {
    line[ll] = 0;
    ll = 0;
    unsigned long long lo = 0, hi = 0, off = 0, ino = 0;
    unsigned dev_hi = 0, dev_lo = 0;
    char perms[8]{};
    int pos = 0;
    if (sscanf(line, "%llx-%llx %7s %llx %x:%x %llu%n",
               &lo, &hi, perms, &off, &dev_hi, &dev_lo, &ino, &pos) < 7) {
      return;
    }
    if (hi <= next) return;
    if (lo > next) {
      status = Result::InvalidAddress;
      done = true;
      return;
    }
    const int prot = (perms[0] == 'r' ? PROT_READ : 0) |
                     (perms[1] == 'w' ? PROT_WRITE : 0) |
                     (perms[2] == 'x' ? PROT_EXEC : 0);
    if (prot == PROT_NONE && is_free_page(next)) {
      status = Result::InvalidAddress;
      done = true;
      return;
    }
    if (!(prot & PROT_WRITE) || (prot & PROT_EXEC)) {
      status = Result::ProtectionFailure;
      done = true;
      return;
    }
    const char* path = line + pos;
    while (*path == ' ' || *path == '\t') ++path;
    const bool is_private = (perms[3] == 'p');
    const bool is_file_or_memfd = (ino != 0) || (dev_hi != 0) || (dev_lo != 0) || (*path == '/');
    if (!is_private || is_file_or_memfd) {
      status = Result::InvalidArgument;
      done = true;
      return;
    }
    next = std::min<uint64_t>(hi, vhi);
    if (next == vhi) {
      status = Result::Ok;
      done = true;
    }
  };

  ssize_t got = 0;
  while (!done && (got = ::read(fd, chunk, sizeof chunk)) > 0) {
    const char* end = chunk + got;
    for (const char* p = chunk; p < end && !done;) {
      const auto* nl = static_cast<const char*>(memchr(p, '\n', static_cast<size_t>(end - p)));
      const char* stop = nl ? nl : end;
      if (nl && !ll) {
        const auto* dash = static_cast<const char*>(memchr(p, '-', static_cast<size_t>(stop - p)));
        if (dash) {
          uint64_t hi = 0;
          auto res = std::from_chars(dash + 1, stop, hi, 16);
          if (res.ec == std::errc{} && res.ptr < stop && *res.ptr == ' ' && hi <= next) {
            p = nl + 1;
            continue;
          }
        }
      }
      const size_t n = std::min<size_t>(static_cast<size_t>(stop - p), sizeof line - 1 - ll);
      memcpy(line + ll, p, n);
      ll += n;
      if (!nl) break;
      parse_line();
      p = nl + 1;
    }
  }
  if (!done && ll > 0) parse_line();
  ::close(fd);
  return status;
}

// Synchronized zeroing of [addr, addr + len):
// - Never mutates memory or invokes MADV_DONTNEED before verifying the entire range is
//   exclusively private, anonymous, writable, non-executable, contiguous, and free of
//   shared/CoW memory-entry overlaps.
// - Synchronizes against concurrent reuse::map/move/protect/unmap via reuse::busy + serial.
// - Whole host pages use MADV_DONTNEED (with fault-safe zero fallback); partial head/tail
//   bytes are cleared strictly within [addr, addr + len) without disturbing neighbors.
template <class HasLocalOverlap, class IsFreePage, class SafeWrite>
inline Result zero_range(uint64_t addr, uint64_t len,
                         HasLocalOverlap has_local_overlap,
                         IsFreePage is_free_page,
                         SafeWrite safe_write) {
  if (!len) return Result::Ok;
  if (len > UINT64_MAX - addr) return Result::InvalidAddress;

  const long granule_raw = ::sysconf(_SC_PAGESIZE);
  if (granule_raw < 4096 || (granule_raw & (granule_raw - 1))) return Result::InvalidArgument;
  const uint64_t granule = static_cast<uint64_t>(granule_raw);
  const uint64_t mask = granule - 1;

  const uint64_t lo = addr;
  const uint64_t hi = addr + len;
  const uint64_t vlo = lo & ~mask;
  if (hi > UINT64_MAX - mask) return Result::InvalidAddress;
  const uint64_t vhi = (hi + mask) & ~mask;
  const uint64_t plo = (lo + mask) & ~mask;
  const uint64_t phi = hi & ~mask;

  auto clear_bytes = [&](uint64_t start, uint64_t end) -> bool {
    static constexpr uint8_t zeros[4096]{};
    while (start < end) {
      const size_t n = static_cast<size_t>(std::min<uint64_t>(end - start, sizeof zeros));
      if (!safe_write(reinterpret_cast<void*>(start), zeros, n)) return false;
      start += n;
    }
    return true;
  };

  // Fast path: whole host pages already proven private writable anonymous in reuse::ranges.
  if (reuse::enabled && lo == plo && hi == phi && plo < phi) {
    reuse::Guard hold;
    if (!reuse::writers && !has_local_overlap(vlo, vhi - vlo) &&
        reuse::ranges.covers(plo, phi, /*write=*/true)) {
      if (::madvise(reinterpret_cast<void*>(plo), static_cast<size_t>(phi - plo), MADV_DONTNEED) == 0) {
        return Result::Ok;
      }
      return clear_bytes(plo, phi) ? Result::Ok : Result::ProtectionFailure;
    }
  }

  // Verified preflight path (retries if a concurrent mapping mutation changes reuse::serial).
  for (unsigned attempt = 0; attempt < 4; ++attempt) {
    uint64_t serial_before = 0;
    {
      reuse::Guard hold;
      if (reuse::writers) continue;
      serial_before = reuse::serial;
    }
    if (has_local_overlap(vlo, vhi - vlo)) return Result::InvalidArgument;

    const Result pre = preflight_maps(vlo, vhi, is_free_page);
    if (pre != Result::Ok) return pre;

    reuse::Guard hold;
    if (reuse::writers || reuse::serial != serial_before) continue;
    if (has_local_overlap(vlo, vhi - vlo)) return Result::InvalidArgument;

    if (plo < phi) {
      if (::madvise(reinterpret_cast<void*>(plo), static_cast<size_t>(phi - plo), MADV_DONTNEED) != 0) {
        if (!clear_bytes(plo, phi)) return Result::ProtectionFailure;
      }
      if ((lo < plo && !clear_bytes(lo, plo)) || (phi < hi && !clear_bytes(phi, hi))) {
        return Result::ProtectionFailure;
      }
    } else if (!clear_bytes(lo, hi)) {
      return Result::ProtectionFailure;
    }
    return Result::Ok;
  }

  return Result::InvalidAddress;
}

}  // namespace idroid::zero
