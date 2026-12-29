// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "darwin.h"
#include "path.h"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace idroid::mac_openbyid {

// Read-only subset of Darwin openbyid_np. In particular, never pass a
// caller's create, truncate, append or lock flags to a host open.
inline int flag_error(int flags) {
  namespace d = darwin;
  if ((flags & d::O_ACCMODE_) == d::O_ACCMODE_) return EINVAL;
  if (flags & (d::O_ACCMODE_ | d::O_CREAT_ | d::O_TRUNC_ | d::O_APPEND_)) return EROFS;
  // O_SYMLINK is also used to reopen regular files and directories.
  // The pin and post-projection checks below still exclude links.
  constexpr int supported = d::O_EVTONLY_ | d::O_NOFOLLOW_ | d::O_SYMLINK_ | d::O_DIRECTORY_ |
                            d::O_NONBLOCK_ | d::O_CLOEXEC_;
  return flags & ~supported ? ENOTSUP : 0;
}

inline bool permitted(const struct stat& st, uid_t uid, gid_t gid, unsigned bit) {
  if (!uid) return true;
  const unsigned shift = uid == st.st_uid ? 6 : gid == st.st_gid ? 3 : 0;
  return (st.st_mode & (bit << shift)) != 0;
}

// Return a read-only descriptor or a negative host errno. Walk below the
// configured root using directory fds. O_PATH pins the last inode without
// opening a substituted FIFO/device. Reopen only that pin, never its name.
template<class Metadata, class Identity>
int open_checked(const char* root, const char* host, int flags, int32_t dev, uint64_t object,
                 uid_t uid, gid_t gid, Metadata metadata, Identity identity) {
  if (const int error = flag_error(flags)) return -error;
  const size_t base = strlen(root);
  if (base <= 1 || root[0] != '/' || strncmp(root, host, base) ||
      (host[base] && host[base] != '/') || object < 2) return -ENOENT;
  const char* next = host + base;
  if (*next) ++next;
  const int dir_flags = O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW;
  int held = open(root, dir_flags);
  if (held < 0) return -errno;
  const auto fail = [&](int error) { close(held); return -error; };
  while (*next) {
    struct stat parent{};
    if (fstat(held, &parent)) return fail(errno);
    metadata(held, parent);
    if (!S_ISDIR(parent.st_mode) || !permitted(parent, uid, gid, 1)) return fail(EACCES);
    const char* end = strchr(next, '/');
    const size_t n = end ? size_t(end - next) : strlen(next);
    char part[256];
    if (!n || n >= sizeof part || (n == 1 && next[0] == '.') ||
        (n == 2 && !memcmp(next, "..", 2))) return fail(ENOENT);
    memcpy(part, next, n);
    part[n] = 0;
    int child = openat(held, part, end ? dir_flags : O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (child < 0) return fail(errno);
    close(held);
    held = child;
    if (!end) break;
    next = end + 1;
  }

  struct stat pinned{};
  if (fstat(held, &pinned)) return fail(errno);
  if (!S_ISDIR(pinned.st_mode) && !S_ISREG(pinned.st_mode)) return fail(ENOENT);
  if (object == 2 && !S_ISDIR(pinned.st_mode)) return fail(ENOENT);
  if (object != 2 && pinned.st_ino != object) return fail(ENOENT);
  int how = O_RDONLY | O_CLOEXEC;
  if (flags & darwin::O_DIRECTORY_) how |= O_DIRECTORY;
  if (flags & darwin::O_NONBLOCK_) how |= O_NONBLOCK;
  char proc[64];
  snprintf(proc, sizeof proc, "/proc/self/fd/%d", held);
  const int fd = open(proc, how);
  if (fd < 0) return fail(errno);
  close(held);
  held = fd;
  struct stat st{};
  if (fstat(fd, &st)) return fail(errno);
  if (!st.st_nlink || st.st_dev != pinned.st_dev || st.st_ino != pinned.st_ino) return fail(ENOENT);
  metadata(fd, st);
  if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) return fail(ENOENT);
  if (!permitted(st, uid, gid, 4)) return fail(EACCES);
  // A rename can move a pinned descriptor across guest volume boundaries.
  // Require its current physical name and projected ID to agree as well.
  snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
  char actual[path::kMax];
  const ssize_t len = readlink(proc, actual, sizeof actual);
  if (len <= 0 || size_t(len) >= sizeof actual) return fail(ENOENT);
  actual[len] = 0;
  if (strcmp(host, actual)) return fail(ENOENT);
  uint64_t ino = object == 2 ? 0 : st.st_ino;
  if (identity(actual, S_ISDIR(st.st_mode) ? &ino : nullptr) != dev || ino != object)
    return fail(ENOENT);
  if (!(flags & darwin::O_CLOEXEC_) && fcntl(fd, F_SETFD, 0) < 0) return fail(errno);
  return fd;
}
}  // namespace idroid::mac_openbyid
