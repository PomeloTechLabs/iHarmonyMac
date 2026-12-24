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
// close-on-exec for us. Only inspect endpoints observed through guest
// descriptor calls. Runtime-private pipes and sockets can carry CLOEXEC
// too, so scanning and closing all host fds is not an option.
inline std::atomic<uint64_t> endpoints[1024]{};
inline uint64_t identity(int fd) {
  struct stat st{};
  constexpr uint64_t socket=uint64_t{1}<<63;
  if (fstat(fd,&st) || !st.st_ino || uint64_t(st.st_ino)>=socket) return 0;
  if (S_ISSOCK(st.st_mode)) return socket | st.st_ino;
  return S_ISFIFO(st.st_mode) ? st.st_ino : 0;
}

inline int remember(int fd) {
  if (fd>=0 && fd<1024) {
    const int saved=errno;
    endpoints[fd].store(identity(fd),std::memory_order_relaxed);
    errno=saved;
  }
  return fd;
}
inline int set_flags(int fd, int flags) {
  int result = fcntl(fd, F_SETFD, flags);
  if (result == 0 && (flags & FD_CLOEXEC)) remember(fd);
  return result;
}
// Unlike dup2(fd,fd), a spawn DUP2 action for the same descriptor
// explicitly passes it into the new image. INHERIT has the same effect.
inline int inherit(int fd) {
  const int flags=fcntl(fd,F_GETFD);
  return flags<0 ? -1 : fcntl(fd,F_SETFD,flags&~FD_CLOEXEC);
}
inline int spawn_dup(int from,int to) {
  if (from!=to) return dup2(from,to);
  return inherit(to)<0 ? -1 : to;
}
inline int on_exec(bool (*reserved)(int)=nullptr,int* sockets=nullptr) {
  const int saved=errno;
  int closed = 0;
  if (sockets) *sockets=0;
  for (int fd = 0; fd < 1024; ++fd) {
    // Avoid dirtying two inherited pages on every exec with no endpoints.
    auto key=endpoints[fd].load(std::memory_order_relaxed);
    if (!key) continue;
    endpoints[fd].store(0,std::memory_order_relaxed);
    if (key!=identity(fd) || (reserved && reserved(fd))) continue;
    const int flags=fcntl(fd,F_GETFD);
    if (flags>=0 && (flags&FD_CLOEXEC) && !close(fd)) {
      ++closed;
      if (sockets && (key>>63)) ++*sockets;
    }
  }
  errno=saved;
  return closed;
}
}  // namespace idroid::macpipe
