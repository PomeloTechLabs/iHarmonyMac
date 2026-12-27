// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace idroid::macpipe {
// Guest exec replaces the image in-process. The host does not perform
// close-on-exec for us. Only inspect descriptors observed through guest
// calls. Runtime-private files, pipes and sockets can carry CLOEXEC too.
// Keep the full inode and compare file type and device before closing a
// recycled number. Skip an unrepresentable device instead of truncating it.
inline constexpr unsigned limit = 1024;
inline std::atomic<uint64_t> inodes[limit]{}, devices[limit]{};
struct Identity {
  uint64_t inode{}, device_type{};
  bool socket() const { return (device_type >> 48) == S_IFSOCK; }
};
inline Identity identity(int fd) {
  struct stat st{};
  if (fstat(fd,&st) || !st.st_ino || (uint64_t(st.st_dev)>>48) ||
      !(S_ISSOCK(st.st_mode) || S_ISFIFO(st.st_mode) || S_ISREG(st.st_mode))) return {};
  return {uint64_t(st.st_ino), uint64_t(st.st_dev) | (uint64_t(st.st_mode & S_IFMT) << 48)};
}
inline void forget(int fd) {
  if (unsigned(fd)<limit && inodes[fd].load(std::memory_order_relaxed))
    inodes[fd].store(0,std::memory_order_release);
}

inline int remember(int fd) {
  if (unsigned(fd)<limit) {
    const int saved=errno;
    const auto key=identity(fd);
    if (key.inode) devices[fd].store(key.device_type,std::memory_order_relaxed);
    inodes[fd].store(key.inode,std::memory_order_release);
    errno=saved;
  }
  return fd;
}
inline int set_flags(int fd, int flags) {
  int result = fcntl(fd, F_SETFD, flags);
  if (result == 0) {
    if (flags & FD_CLOEXEC) remember(fd);
    else forget(fd);
  }
  return result;
}
// Unlike dup2(fd,fd), a spawn DUP2 action for the same descriptor
// explicitly passes it into the new image. INHERIT has the same effect.
inline int inherit(int fd) {
  const int flags=fcntl(fd,F_GETFD);
  return flags<0 ? -1 : set_flags(fd,flags&~FD_CLOEXEC);
}
inline int spawn_dup(int from,int to) {
  if (from!=to) return dup2(from,to);
  return inherit(to)<0 ? -1 : to;
}
inline int on_exec(bool (*reserved)(int)=nullptr,int* sockets=nullptr) {
  const int saved=errno;
  int closed = 0;
  if (sockets) *sockets=0;
  for (unsigned fd = 0; fd < limit; ++fd) {
    // Only touch the second table for descriptors actually marked by the guest.
    const auto inode=inodes[fd].load(std::memory_order_acquire);
    if (!inode) continue;
    inodes[fd].store(0,std::memory_order_relaxed);
    if (reserved && reserved(fd)) continue;
    const auto key=identity(fd);
    if (key.inode!=inode || key.device_type!=devices[fd].load(std::memory_order_relaxed)) continue;
    const int flags=fcntl(fd,F_GETFD);
    if (flags>=0 && (flags&FD_CLOEXEC) && !close(fd)) {
      ++closed;
      if (sockets && key.socket()) ++*sockets;
    }
  }
  errno=saved;
  return closed;
}
}  // namespace idroid::macpipe
