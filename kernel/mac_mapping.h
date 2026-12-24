// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace idroid::mac_mapping {

// On Linux the VMA holds the open file description (and its flock) even
// after close, across fork, and until the last partial mapping disappears.
// Every open used to map a memory entry participates, including CoW views.
inline bool pin(int fd) {
  int result;
  do { result=flock(fd,LOCK_SH|LOCK_NB); } while (result && errno==EINTR);
  return result==0;
}

// An exclusive pin is proof of no outstanding mappings. A missing file
// or any other error is not proof. Keep this fd until unlink is complete.
inline int claim(const char* path) {
  int fd=open(path,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
  if (fd<0) return -1;
  if (!flock(fd,LOCK_EX|LOCK_NB)) return fd;
  const int error=errno;
  close(fd);
  errno=error;
  return -1;
}
} // namespace idroid::mac_mapping
