// SPDX-License-Identifier: GPL-3.0-or-later
// Darwin sendfile (BSD 337), following tiann/iDroid 4f4802b1 kernel/bsd.cpp.
// Bound staging per caller and leave the file description's offset alone.
#pragma once
#include <algorithm>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include "kevent.h"
#include "mac_iovec.h"
#include "mac_pipe.h"
#include "proc.h"
#include "setup_disk.h"
#include "signals.h"

namespace idroid::mac_sendfile {
namespace d = darwin;
using trap::Sys;

struct Headers {
  uint64_t head;
  int32_t heads, pad;
  uint64_t tail;
  int32_t tails, spare;
};
static_assert(sizeof(Headers)==32 && sizeof(off_t)==8);

template<class T> inline bool input(T& item, uint64_t address) {
  return vm::range_in_guest(address,sizeof item) &&
         copy_local(&item,reinterpret_cast<const void*>(address),sizeof item)==sizeof item;
}

struct Transfer {
  ThreadHost* thread;
  kevent::TransferWatch watch;
  off_t sent=0;
  int64_t timeout_ms=0;
  bool blocking=false;
  static constexpr size_t chunk=64*1024;
  std::unique_ptr<uint8_t[]> buffer;

  bool retired() const {
    return thread && __atomic_load_n(&thread->exec_retired,__ATOMIC_SEQ_CST);
  }
  static int64_t now() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC,&ts);
    return int64_t(ts.tv_sec)*1000+ts.tv_nsec/1000000;
  }
  int push(size_t size) {
    if (size>uint64_t(INT64_MAX-sent)) return d::EOVERFLOW_;
    size_t pos=0;
    int64_t deadline=0;
    while (pos<size) {
      if (retired()) return d::EINTR_;
      const auto n=watch.send(buffer.get()+pos,size-pos);
      if (n>0) {
        sent+=n;
        pos+=n;
        deadline=0;
        continue;
      }
      if (!n) return d::EPIPE_;
      if (n!=-EAGAIN || !blocking) return d::err(int(-n));
      // No descriptor lock across a wait. Bound the sleep so that exec,
      // close and replacement also interrupt a full socket without a wake.
      int ms=100;
      if (timeout_ms) {
        const auto tick=now();
        if (!deadline) deadline=tick+timeout_ms;
        if (tick>=deadline) return d::EAGAIN_;
        ms=int(std::min<int64_t>(ms,deadline-tick));
      }
      pollfd room{watch.socket,POLLOUT,0};
      if (poll(&room,1,ms)<0) return d::err(errno);
    }
    return 0;
  }
  int vectors(uint64_t pointer,int count) {
    if (!pointer) return 0;
    trap::GuestVectors list;
    if (const int e=list.capture(pointer,count)) return e;
    for (int i=0;i<count;++i) {
      auto v=list.data()[i];
      while (v.iov_len) {
        if (retired()) return d::EINTR_;
        const auto want=std::min(chunk,v.iov_len);
        auto n=copy_local(buffer.get(),v.iov_base,want);
        if (n<=0) return d::EFAULT_;
        if (int e=push(size_t(n))) return e;
        if (size_t(n)!=want) return d::EFAULT_;
        v.iov_base=static_cast<uint8_t*>(v.iov_base)+want;
        v.iov_len-=want;
      }
    }
    return 0;
  }
  int run(const uint64_t* a) {
    const int fd=watch.file, out=watch.socket;
    if (unsigned(fd)>=macpipe::limit || unsigned(out)>=macpipe::limit ||
        trap::reserved_endpoint(fd) || trap::reserved_endpoint(out) || trap::net_monitor_fd(out))
      return d::EBADF_;
    struct stat st{};
    if (fstat(fd,&st)) return d::err(errno);
    if (!S_ISREG(st.st_mode) || setup_disk::is_image(st)) return d::ENOTSUP_;
    const int mode=fcntl(fd,F_GETFL);
    if (mode<0 || (mode&O_ACCMODE)==O_WRONLY || (mode&O_PATH)) return d::EBADF_;
    int type=0;
    socklen_t len=sizeof type;
    if (getsockopt(out,SOL_SOCKET,SO_TYPE,&type,&len)) return d::err(errno);
    if (type!=SOCK_STREAM || trap::terminal_input(out)) return d::EINVAL_;
    sockaddr_storage peer{};
    len=sizeof peer;
    if (getpeername(out,reinterpret_cast<sockaddr*>(&peer),&len)) return d::err(errno);
    off_t offset=off_t(a[2]),limit=0;
    if (offset<0 || !a[3] || int(a[5])) return d::EINVAL_;
    Headers h{};
    if (!input(limit,a[3]) || (a[4] && !input(h,a[4]))) return d::EFAULT_;
    const int flags=fcntl(out,F_GETFL);
    if (flags<0) return d::err(errno);
    blocking=!(flags&O_NONBLOCK);
    timeval tv{};
    len=sizeof tv;
    if (blocking && !getsockopt(out,SOL_SOCKET,SO_SNDTIMEO,&tv,&len))
      timeout_ms=std::min<int64_t>(tv.tv_sec,INT32_MAX)*1000+(tv.tv_usec+999)/1000;
    buffer.reset(new(std::nothrow) uint8_t[chunk]);
    if (!buffer) return d::ENOMEM_;
    // Darwin counts headers against the requested limit, trailers only
    // against the returned byte count. Zero requests the rest of the file.
    if (int e=vectors(h.head,h.heads)) return e;
    off_t left=offset<st.st_size ? st.st_size-offset : 0;
    if (limit) left=limit>sent ? std::min(left,limit-sent) : 0;
    while (left>0) {
      if (retired()) return d::EINTR_;
      if (!watch.live()) return d::EBADF_;
      const auto n=pread(fd,buffer.get(),std::min<off_t>(chunk,left),offset);
      if (n<0) return d::err(errno);
      if (!n) break;
      if (int e=push(size_t(n))) return e;
      left-=n;
      offset+=n;
    }
    if (!watch.live()) return d::EBADF_;
    const auto before=sent;
    const int e=vectors(h.tail,h.tails);
    return (e==d::EAGAIN_ || e==d::EINTR_) && sent>before && !retired() ? 0 : e;
  }
};

[[gnu::noinline]] inline Sys transfer(ThreadHost* thread,const uint64_t* a) {
  Transfer op{thread,{int(a[0]),int(a[1])},0,0,false,{}};
  const int e=op.run(a);
  // On error return the prefix actually sent, including partial headers.
  // Never write back into a new image from a retiring thread.
  if (!op.retired() && vm::range_in_guest(a[3],sizeof op.sent)) {
    auto* addr=reinterpret_cast<void*>(a[3]);
    if (copy_local(addr,&op.sent,sizeof op.sent)!=sizeof op.sent &&
        memobj::prepare_write(a[3],sizeof op.sent))
      copy_local(addr,&op.sent,sizeof op.sent);
  }
  return e ? Sys::fail(e) : Sys::ok();
}
} // namespace idroid::mac_sendfile
