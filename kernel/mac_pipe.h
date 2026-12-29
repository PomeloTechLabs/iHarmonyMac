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
// Device occupies bits 0-47, S_IFMT only uses the top four bits.
// Host fcntl has no FD_CLOFORK, so keep that bit next to the identity.
inline constexpr uint64_t fork_bit = uint64_t{1} << 48;
static_assert(!(S_IFMT & 1));
struct Identity {
  uint64_t inode{}, device_type{};
  bool socket() const { return (device_type >> 48) == S_IFSOCK; }
};
inline Identity identity(int fd) {
  struct stat st{};
  if (fstat(fd,&st) || !st.st_ino || (uint64_t(st.st_dev)>>48) ||
      !(S_ISSOCK(st.st_mode) || S_ISFIFO(st.st_mode) || S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)))
    return {};
  return {uint64_t(st.st_ino), uint64_t(st.st_dev) | (uint64_t(st.st_mode & S_IFMT) << 48)};
}
inline void forget(int fd) {
  if (unsigned(fd)<limit && inodes[fd].load(std::memory_order_relaxed))
    inodes[fd].store(0,std::memory_order_release);
}

inline int remember(int fd, bool clofork = false) {
  if (unsigned(fd)<limit) {
    const int saved=errno;
    const auto key=identity(fd);
    if (key.inode) devices[fd].store(key.device_type | (clofork ? fork_bit : 0),std::memory_order_relaxed);
    inodes[fd].store(key.inode,std::memory_order_release);
    errno=saved;
  }
  return fd;
}
inline bool close_on_fork(int fd) {
  if (unsigned(fd) >= limit) return false;
  const auto inode = inodes[fd].load(std::memory_order_acquire);
  if (!inode) return false;
  const auto value = devices[fd].load(std::memory_order_relaxed);
  if (!(value & fork_bit)) return false;
  const int saved = errno;
  const auto key = identity(fd);
  errno = saved;
  return key.inode == inode && key.device_type == (value & ~fork_bit);
}
// FIOCLEX/FIONCLEX and spawn inheritance only change the exec bit.
inline int set_flags(int fd, int flags) {
  const bool clofork = close_on_fork(fd);
  int result = fcntl(fd, F_SETFD, flags & FD_CLOEXEC);
  if (result == 0) {
    if ((flags & FD_CLOEXEC) || clofork) remember(fd, clofork);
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
  if (from!=to) {
    int fd=dup2(from,to);
    if (fd>=0) forget(fd);
    return fd;
  }
  return inherit(to)<0 ? -1 : to;
}
// Only a real fork drops CLOFORK. In-place exec can retain such an fd
// and must carry its mark into a future fork of the new program.
inline int on_fork(bool (*reserved)(int)=nullptr) {
  const int saved=errno;
  int closed=0;
  for (unsigned fd=0; fd<limit; ++fd) {
    if (!inodes[fd].load(std::memory_order_acquire) ||
        !(devices[fd].load(std::memory_order_relaxed) & fork_bit)) continue;
    const bool live=close_on_fork(fd);
    forget(fd);
    if (live && !(reserved && reserved(fd)) && !close(fd)) ++closed;
  }
  errno=saved;
  return closed;
}
inline int on_exec(bool (*reserved)(int)=nullptr,int* sockets=nullptr) {
  const int saved=errno;
  int closed = 0;
  if (sockets) *sockets=0;
  for (unsigned fd = 0; fd < limit; ++fd) {
    // Only touch the second table for descriptors actually marked by the guest.
    const auto inode=inodes[fd].load(std::memory_order_acquire);
    if (!inode) continue;
    const auto value=devices[fd].load(std::memory_order_relaxed);
    if (reserved && reserved(fd)) { forget(fd); continue; }
    const auto key=identity(fd);
    if (key.inode!=inode || key.device_type!=(value & ~fork_bit)) { forget(fd); continue; }
    const int flags=fcntl(fd,F_GETFD);
    if (flags>=0 && !(flags&FD_CLOEXEC) && (value&fork_bit)) continue;
    forget(fd);
    if (flags>=0 && (flags&FD_CLOEXEC) && !close(fd)) {
      ++closed;
      if (sockets && key.socket()) ++*sockets;
    }
  }
  errno=saved;
  return closed;
}
}  // namespace idroid::macpipe
