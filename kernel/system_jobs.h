// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "mac_settings.h"
#include <sys/stat.h>
#include <stddef.h>
#include <cerrno>
#include <unistd.h>

namespace idroid::system_jobs {

// Only used on bounded, regular startup files. A partial transfer is
// progress, never a complete job. EOF or a stalled write fails closed.
template<class Step>
bool transfer_exact(size_t bytes, Step step) {
  size_t offset = 0;
  while (offset < bytes) {
    const ssize_t n = step(offset, bytes - offset);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0 || size_t(n) > bytes - offset) return false;
    offset += size_t(n);
  }
  return true;
}

inline bool read_all(int fd, char* data, size_t size) {
  return transfer_exact(size, [&](size_t offset, size_t left) {
    return pread(fd, data + offset, left, static_cast<off_t>(offset));
  });
}

inline bool write_all(int fd, const void* data, size_t size,
                      ssize_t (*send)(int, const void*, size_t) = ::write) {
  return transfer_exact(size, [&](size_t offset, size_t left) {
    return send(fd, static_cast<const char*>(data) + offset, left);
  });
}

#if defined(__OHOS__)
bool previous_helper(const char* name, char* data, size_t size);
#endif
void initialize(const char* scratch);
#if defined(MINE_UPDATE_LOOKUP_TRIAL)
void claim_update_trial(const char* app_dir);
#endif
bool demand_ready();
bool dns_active();
int open_file(const char* host_path, int flags, int mode);
const char* guest_path(int fd);
bool is_backing_fd(int fd);
bool snapshot_stat(const char* host_path, struct stat& info);
void project_stat(const char* host_path, struct stat& info);

}  // namespace idroid::system_jobs
