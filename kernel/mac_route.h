// SPDX-License-Identifier: GPL-3.0-or-later
// A private loopback for Darwin PF_ROUTE acknowledgements. Adapted from
// tiann/iDroid 9eb0a1de kernel/bsd_if.cpp and kernel/bsd_net.cpp. No host
// route changes, packet sockets, forwarding or extra persistent peer fd.
#pragma once
#include <atomic>
#include <cstring>
#include <memory>
#include <new>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/uio.h>
#include "darwin.h"
#include "host_memory.h"
#include "lock.h"
#include "mac_pipe.h"
#include "proc.h"
#include "trap.h"
#include "vm.h"

namespace idroid::mac_route {
namespace d = darwin;
using trap::Sys;
inline std::atomic<uint64_t> ids[macpipe::limit]{};
// The same process-local gate as fork, dup2 and close. Only hold it
// across the final identity check and nonblocking enqueue, never copyin.
inline Lock monitor_gate;

inline uint64_t tracked(int fd) {
  return unsigned(fd) < macpipe::limit ? ids[fd].load(std::memory_order_acquire) : 0;
}

// Most programs never open a routing socket. A regular write only needs
// the slot test. Never classify a reused number or an arbitrary self-bound
// local datagram as a route descriptor.
inline uint64_t identity(int fd) {
  const auto id=tracked(fd);
  if (!id) return 0;
  const auto key=macpipe::identity(fd);
  return key.inode==id && key.socket() ? id : 0;
}
inline void install(int fd, uint64_t id) {
  if (unsigned(fd)<macpipe::limit && (id || ids[fd].load(std::memory_order_relaxed)))
    ids[fd].store(id,std::memory_order_release);
}

inline Sys create(int type) {
  if (type!=SOCK_RAW) return Sys::fail(d::err(EPROTOTYPE));
  const int fd=socket(AF_UNIX,SOCK_DGRAM,0);
  if (fd<0) return Sys::fail(d::err(errno));
  auto fail=[&](int error) { close(fd); return Sys::fail(d::err(error)); };
  if (unsigned(fd)>=macpipe::limit) return fail(EMFILE);
  sockaddr_un address{};
  address.sun_family=AF_UNIX;
  auto* local=reinterpret_cast<sockaddr*>(&address);
  socklen_t length=sizeof address;
  constexpr auto prefix=offsetof(sockaddr_un,sun_path);
  if (bind(fd,local,prefix) || getsockname(fd,local,&length)) return fail(errno);
  if (length<=prefix+1 || length>sizeof address || address.sun_path[0]) return fail(EAFNOSUPPORT);
  if (connect(fd,local,length)) return fail(errno);
  const auto key=macpipe::identity(fd);
  if (!key.inode || !key.socket()) return fail(EIO);
  install(fd,key.inode);
  return Sys::ok(fd);
}

// The guest supplies the sequence number. Snapshot all segments before
// changing the reply header. A full queue must never block configd.
inline Sys acknowledge(int fd, uint64_t id, const iovec* vectors, int count, size_t size) {
  if (size<92 || size>UINT16_MAX) return Sys::fail(d::EINVAL_);
  std::unique_ptr<uint8_t[]> bytes(new(std::nothrow) uint8_t[size]);
  if (!bytes) return Sys::fail(d::ENOMEM_);
  uint8_t* packet=bytes.get();
  size_t at=0;
  for (int i=0;i<count;i++) {
    const auto& v=vectors[i];
    if (!v.iov_len) continue;
    if (v.iov_len>size-at || !vm::range_in_guest(uintptr_t(v.iov_base),v.iov_len) ||
        copy_local(packet+at,v.iov_base,v.iov_len)!=ssize_t(v.iov_len)) return Sys::fail(d::EFAULT_);
    at+=v.iov_len;
  }
  if (at!=size) return Sys::fail(d::EINVAL_);
  uint16_t length;
  memcpy(&length,packet,2);
  if (length!=size || packet[2]!=5) return Sys::fail(d::EINVAL_);
  packet[8]|=0x40; // RTF_DONE
  const int32_t pid=proc::self_pid();
  memcpy(packet+16,&pid,4);
  memset(packet+24,0,4);
  Hold guard(monitor_gate);
  if (!id || identity(fd)!=id) return Sys::fail(d::EBADF_);
  const ssize_t sent=send(fd,packet,size,MSG_NOSIGNAL|MSG_DONTWAIT);
  return sent<0 ? Sys::fail(d::err(errno)) : Sys::ok(sent);
}

inline Sys acknowledge(int fd, uint64_t id, uint64_t address, size_t size) {
  iovec one{reinterpret_cast<void*>(address),size};
  return acknowledge(fd,id,&one,1,size);
}
} // namespace idroid::mac_route
