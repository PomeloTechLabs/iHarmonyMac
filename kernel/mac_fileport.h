// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace idroid::mac_fileport {

// The endpoints are private to this session, created before the first fork.
// Each direction holds one message for the lifetime of a Mach send right.
// Peek duplicates the same open description even after the sender exits.
template<unsigned N>
struct Pool {
  static_assert(N && N<=256 && N%2==0);
  int endpoints[N];
  uint64_t tokens[N], serial;
  unsigned capacity;

  void init() {
    while (capacity<N) {
      int pair[2];
      if (socketpair(AF_UNIX,SOCK_SEQPACKET | SOCK_CLOEXEC,0,pair)) break;
      int a=fcntl(pair[0],F_DUPFD_CLOEXEC,1024), b=fcntl(pair[1],F_DUPFD_CLOEXEC,1024);
      close(pair[0]);
      close(pair[1]);
      if (a<0 || b<0) {
        if (a>=0) close(a);
        if (b>=0) close(b);
        break;
      }
      endpoints[capacity++]=a;
      endpoints[capacity++]=b;
    }
  }

  // Called with the pool lock held. Never wait for another process.
  uint64_t put(int fd) {
    if (fd<0 || fd>=1024) { errno=EBADF; return 0; }
    unsigned i=0;
    while (i<capacity && tokens[i]) ++i;
    if (i==capacity) { errno=ENFILE; return 0; }
    uint64_t token=(++serial<<8)|i;
    iovec vec{&token,sizeof token};
    alignas(cmsghdr) unsigned char bytes[CMSG_SPACE(sizeof fd)]{};
    msghdr msg{};
    msg.msg_iov=&vec;
    msg.msg_iovlen=1;
    msg.msg_control=bytes;
    msg.msg_controllen=sizeof bytes;
    auto* c=CMSG_FIRSTHDR(&msg);
    c->cmsg_len=CMSG_LEN(sizeof fd);
    c->cmsg_level=SOL_SOCKET;
    c->cmsg_type=SCM_RIGHTS;
    memcpy(CMSG_DATA(c),&fd,sizeof fd);
    if (sendmsg(endpoints[i^1],&msg,MSG_NOSIGNAL|MSG_DONTWAIT)!=sizeof token) return 0;
    return tokens[i]=token;
  }

  bool valid(uint64_t token) const {
    const unsigned i=token&255;
    return token && i<capacity && tokens[i]==token;
  }

  int get(uint64_t token) const {
    const unsigned i=token&255;
    if (!valid(token)) { errno=EINVAL; return -1; }
    uint64_t seen=0;
    iovec vec{&seen,sizeof seen};
    alignas(cmsghdr) unsigned char bytes[CMSG_SPACE(sizeof(int))]{};
    msghdr msg{};
    msg.msg_iov=&vec;
    msg.msg_iovlen=1;
    msg.msg_control=bytes;
    msg.msg_controllen=sizeof bytes;
    ssize_t n=recvmsg(endpoints[i],&msg,MSG_PEEK|MSG_DONTWAIT);
    if (n<0) return -1;
    int result=-1;
    for (auto* c=CMSG_FIRSTHDR(&msg);c;c=CMSG_NXTHDR(&msg,c)) {
      if (c->cmsg_level!=SOL_SOCKET || c->cmsg_type!=SCM_RIGHTS) continue;
      for (size_t off=CMSG_LEN(0);off+sizeof(int)<=c->cmsg_len;off+=sizeof(int)) {
        int fd;
        memcpy(&fd,reinterpret_cast<unsigned char*>(c)+off,sizeof fd);
        if (result<0 && fd<1024 && n==sizeof seen && seen==token &&
            !(msg.msg_flags&(MSG_TRUNC|MSG_CTRUNC))) result=fd;
        else close(fd);
      }
    }
    if (result<0) errno=EMFILE;
    return result;
  }

  // iDroid e4d1fbb7. A temporary copy of a regular file must never be
  // closed by SETEXEC: that drops *all* this process's locks on its inode.
  // Fill lower holes with queue descriptors only. No extra file reference
  // is installed in the spawning parent or left behind on failure.
  int receive_at(uint64_t token,int target) const {
    if (!valid(token)) { errno=EINVAL; return -1; }
    if (unsigned(target)>=1024) { errno=EBADF; return -1; }
    uint16_t holes[1024];
    unsigned count=0;
    int fd=-1;
    for (int low=0;low<=target;) {
      const int copy=fcntl(endpoints[token&255],F_DUPFD_CLOEXEC,low);
      if (copy<0) break;
      if (copy>=target) {
        close(copy);
        if (copy==target) fd=get(token);
        else errno=EBUSY;
        break;
      }
      holes[count++]=uint16_t(copy);
      low=copy+1;
    }
    const int saved=errno;
    while (count) close(holes[--count]);
    errno=saved;
    return fd;
  }

  void drop(uint64_t token) {
    const unsigned i=token&255;
    if (!token || i>=capacity || tokens[i]!=token) return;
    uint64_t seen;
    ssize_t n;
    // No control buffer. The kernel releases the queued file reference.
    do { n=recv(endpoints[i],&seen,sizeof seen,MSG_DONTWAIT); } while (n<0 && errno==EINTR);
    if (n==sizeof seen && seen==token) tokens[i]=0;
  }
};
} // namespace idroid::mac_fileport
