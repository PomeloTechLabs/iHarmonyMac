// SPDX-License-Identifier: GPL-3.0-or-later
// Darwin POSIX AIO. ABI and caller-thread completion model adapted from
// tiann/iDroid 4f4802b1 kernel/bsd_aio.{h,cpp}. Each host process owns
// its completions. No worker or resident buffer per guest request.
#pragma once
#include <atomic>
#include <cerrno>
#include <ctime>
#include <fcntl.h>
#include <new>
#include <optional>
#include <sys/stat.h>
#include <unistd.h>
#include "darwin.h"
#include "gen/trap_names.inc"
#include "host_memory.h"
#include "kevent.h"
#include "lock.h"
#include "mac_cancel.h"
#include "mac_async_signal.h"
#include "mac_pipe.h"
#include "memobj.h"
#include "proc.h"
#include "setup_disk.h"
#include "vm.h"

namespace idroid::mac_aio {
namespace d=darwin;
using trap::Sys;
using namespace gen;

constexpr unsigned capacity=256, list_max=16;
struct Event {
  int32_t notify,signal;
  uint64_t value,function,attributes;
};
struct Control {
  int32_t fd,pad;
  int64_t offset;
  uint64_t buffer,bytes;
  int32_t priority,pad1;
  Event event;
  int32_t opcode,pad2;
};
static_assert(sizeof(Event)==32 && sizeof(Control)==80 && offsetof(Control,event)==40 &&
              offsetof(Control,opcode)==72);

enum class Kind { read,write,sync,dsync };
struct Entry {
  uint64_t address,order,device,inode;
  int64_t result;
  int fd,error; // -1 until completion, then Darwin errno or zero
};

inline Lock lock;
inline Entry slots[capacity];
inline unsigned end;
inline uint64_t next_order;
inline std::atomic<uint32_t> sequence;

inline bool retired(const ThreadHost* th) {
  return th && __atomic_load_n(&th->exec_retired,__ATOMIC_SEQ_CST);
}
inline bool copy_in(void* to,uint64_t from,size_t size) {
  return vm::range_in_guest(from,size) &&
         copy_local(to,reinterpret_cast<const void*>(from),size)==ssize_t(size);
}
inline int notification(const Event& event) {
  if (!event.notify) return 0;
  if (event.notify!=1 || event.signal<1 || event.signal>31 || event.signal==9 || event.signal==17)
    return d::EINVAL_;
  // Stop/continue stays on the PTY and job-control path.
  if (event.signal>=18 && event.signal<=22 && event.signal!=20) return d::ENOTSUP_;
  return 0;
}

inline Entry* lookup(uint64_t address) {
  if (address) for (unsigned i=0;i<end;++i) if (slots[i].address==address) return slots+i;
  return nullptr;
}

// Only a real fork can discard a lock. An in-process exec marks the other
// threads retired first. Drain admitted file operations before reusing
// their guest mappings. When empty, leave the inherited table pages cold.
inline void reset(bool forked) {
  if (forked) {
    new (&lock) Lock();
    if (end) end=0;
    return;
  }
  for (;;) {
    uint32_t seq;
    {
      Hold hold(lock);
      bool busy=false;
      for (unsigned i=0;i<end;++i) busy|=slots[i].address && slots[i].error<0;
      if (!busy) {
        if (end) end=0;
        break;
      }
      seq=sequence.load();
    }
    shm::wait(&sequence,seq,-1);
  }
  shm::wake_all(&sequence);
}

struct Request {
  Control cb{};
  Kind kind{};
  uint64_t address=0,device=0,inode=0;
  bool append=false,image=false;
  std::optional<kevent::TransferWatch> watch;

  int validate(bool notify) {
    if (kind==Kind::read || kind==Kind::write) {
      if (cb.offset<0 || cb.bytes>INT32_MAX || !cb.buffer) return d::EINVAL_;
    }
    if (notify) {
      if (int e=notification(cb.event)) return e;
    }
    const int fd=cb.fd;
    if (unsigned(fd)>=macpipe::limit) return d::EBADF_;
    watch.emplace(fd,-1);
    if (trap::reserved_endpoint(fd)) return d::EBADF_;
    const int flags=fcntl(fd,F_GETFL);
    if (flags<0 || (flags&O_PATH) ||
        (flags&O_ACCMODE)==(kind==Kind::read ? O_WRONLY : O_RDONLY)) return d::EBADF_;
    struct stat st{};
    if (fstat(fd,&st)) return d::err(errno);
    if (S_ISFIFO(st.st_mode) || S_ISSOCK(st.st_mode)) return d::ESPIPE_;
    if (!S_ISREG(st.st_mode)) return d::ENOTSUP_;
    device=st.st_dev;
    inode=st.st_ino;
    append=flags&O_APPEND;
    image=setup_disk::is_image(st);
    return 0;
  }
};

// A hole before an outstanding request is not permission to resubmit it.
// Validate and reserve a whole list under the same short critical section.
inline int reserve(ThreadHost* th,Request* requests,unsigned count,Entry** reserved) {
  Hold hold(lock);
  if (retired(th)) return d::EINTR_;
  unsigned space=capacity-end;
  for (unsigned i=0;i<end;++i) space+=!slots[i].address;
  if (count>space) return d::EAGAIN_;
  for (unsigned i=0;i<count;++i) {
    if (lookup(requests[i].address)) return d::EAGAIN_;
    for (unsigned j=0;j<i;++j)
      if (requests[i].address==requests[j].address) return d::EAGAIN_;
  }
  unsigned slot=0;
  for (unsigned i=0;i<count;++i) {
    while (slot<end && slots[slot].address) ++slot;
    if (slot==end) ++end;
    const auto& r=requests[i];
    slots[slot]={r.address,++next_order,r.device,r.inode,-1,r.cb.fd,-1};
    reserved[i]=&slots[slot++];
  }
  return 0;
}

inline void finish(Entry& entry,ssize_t result,int error) {
  {
    Hold hold(lock);
    entry.result=result;
    entry.error=error;
  }
  shm::wake_all(&sequence);
}

inline void prior_operations(const Entry& current) {
  for (;;) {
    uint32_t seq;
    {
      Hold hold(lock);
      bool busy=false;
      for (unsigned i=0;i<end;++i) {
        const auto& e=slots[i];
        if (e.address && e.error<0 && e.order<current.order &&
            (e.fd==current.fd || (current.inode && e.inode==current.inode && e.device==current.device))) {
          busy=true;
          break;
        }
      }
      if (!busy) return;
      seq=sequence.load();
    }
    shm::wait(&sequence,seq,-1);
  }
}

inline int execute(ThreadHost* th,Request& r,Entry& entry) {
  const auto& cb=r.cb;
  const bool sync=r.kind==Kind::sync || r.kind==Kind::dsync;
  if (sync) prior_operations(entry);
  void* buffer=reinterpret_cast<void*>(cb.buffer);
  int e=0;
  ssize_t result=-1;
  bool retried=false;
  // Never pin a descriptor while waiting for an earlier request, or
  // hold the event lock across disk I/O. Exec drains before retiring
  // event watches and before the guest address space is recycled.
  const bool pinned=r.watch->pin_file();
  if (!pinned) e=d::EBADF_;
  while (pinned) {
    if (retired(th)) { e=d::EINTR_; break; }
    if (!sync && cb.bytes && !vm::range_in_guest(cb.buffer,cb.bytes)) { e=d::EFAULT_; break; }
    if (sync) result=r.kind==Kind::sync ? fsync(cb.fd) : fdatasync(cb.fd);
    else if (r.kind==Kind::read) result=pread(cb.fd,buffer,cb.bytes,cb.offset);
    else {
      if (r.image) {
        struct stat st{};
        if (r.append && fstat(cb.fd,&st)) { e=d::err(errno); break; }
        const auto pos=uint64_t(r.append ? st.st_size : cb.offset);
        if (pos>setup_disk::capacity || cb.bytes>setup_disk::capacity-pos) { e=d::ENOSPC_; break; }
      }
      result=r.append ? write(cb.fd,buffer,cb.bytes) : pwrite(cb.fd,buffer,cb.bytes,cb.offset);
    }
    if (result>=0) break;
    const int saved=errno;
    if (saved==EINTR) continue;
    if (saved==EFAULT && r.kind==Kind::read && !retried && cb.bytes &&
        memobj::prepare_write(cb.buffer,cb.bytes)) {
      retried=true;
      continue;
    }
    e=d::err(saved);
    break;
  }
  if (pinned) r.watch->unpin_file();
  finish(entry,result,e);
  return e;
}

inline Sys submit(ThreadHost* th,int op,const uint64_t* a) {
  Request r;
  const bool sync=op==B_aio_fsync;
  if (sync && int(a[0])!=0 && int(a[0])!=0x80 && int(a[0])!=0x400000) return Sys::fail(d::EINVAL_);
  r.kind=sync ? (int(a[0])==0x400000 ? Kind::dsync : Kind::sync) :
               (op==B_aio_read ? Kind::read : Kind::write);
  r.address=a[sync ? 1 : 0];
  if (!copy_in(&r.cb,r.address,sizeof r.cb)) return Sys::fail(d::EFAULT_);
  if (int e=r.validate(true)) return Sys::fail(e);
  Entry* entry;
  if (int e=reserve(th,&r,1,&entry)) return Sys::fail(e);
  execute(th,r,*entry);
  if (r.cb.event.notify==1) mac_signal::post(r.cb.event.signal,nullptr,th);
  return Sys::ok();
}

inline Sys status(ThreadHost* th,uint64_t address,bool take) {
  Hold hold(lock);
  if (retired(th)) return Sys::fail(d::EINTR_);
  auto* entry=lookup(address);
  if (!entry) return Sys::fail(d::EINVAL_);
  if (!take) return Sys::ok(entry->error<0 ? d::EINPROGRESS_ : entry->error);
  if (entry->error<0) return Sys::fail(d::EINPROGRESS_);
  const auto result=entry->result;
  entry->address=0;
  while (end && !slots[end-1].address) --end;
  return Sys::ok(uint64_t(result));
}

inline Sys cancel(int fd,uint64_t address) {
  if (unsigned(fd)>=macpipe::limit || trap::reserved_endpoint(fd) ||
      fcntl(fd,F_GETFL)<0) return Sys::fail(d::EBADF_);
  if (address) {
    Control cb;
    if (!copy_in(&cb,address,sizeof cb)) return Sys::fail(d::EFAULT_);
    if (cb.fd!=fd) return Sys::fail(d::EBADF_);
  }
  Hold hold(lock);
  for (unsigned i=0;i<end;++i) {
    const auto& e=slots[i];
    if (e.address && e.fd==fd && (!address || address==e.address) && e.error<0)
      return Sys::ok(4); // AIO_NOTCANCELED, already executing
  }
  return Sys::ok(1); // AIO_ALLDONE
}

inline int64_t now() {
  timespec t{};
  clock_gettime(CLOCK_MONOTONIC,&t);
  return int64_t(t.tv_sec)*1000000000+t.tv_nsec;
}

[[gnu::noinline]] inline Sys suspend(ThreadHost* th,const uint64_t* a,bool cancelable) {
  const auto count=uint32_t(a[1]);
  if (!count || count>capacity) return Sys::fail(d::EINVAL_);
  int64_t deadline=0;
  if (a[2]) {
    d::timespec_ ts{};
    if (!copy_in(&ts,a[2],sizeof ts)) return Sys::fail(d::EFAULT_);
    if (ts.sec<0 || ts.nsec<0 || ts.nsec>=1000000000) return Sys::fail(d::EINVAL_);
    const auto start=now();
    deadline=ts.sec>(INT64_MAX-start-ts.nsec)/1000000000 ? INT64_MAX :
             start+ts.sec*1000000000+ts.nsec;
  }
  uint64_t names[capacity];
  if (!copy_in(names,a[0],count*sizeof(uint64_t))) return Sys::fail(d::EFAULT_);
  mac_cancel::Point point(cancelable ? th : nullptr,mac_cancel::condition);
  for (;;) {
    uint32_t seq;
    bool found=false;
    {
      Hold hold(lock);
      if (retired(th)) return Sys::fail(d::EINTR_);
      if (!end) return Sys::fail(d::EINVAL_);
      for (unsigned i=0;i<count;++i) {
        if (const auto* e=lookup(names[i])) {
          if (e->error>=0) return Sys::ok();
          found=true;
        }
      }
      seq=sequence.load();
    }
    if (!found && !deadline) return Sys::fail(d::EINVAL_);
    const auto left=deadline ? deadline-now() : -1;
    if (deadline && left<=0) return Sys::fail(d::EAGAIN_);
    bool interrupted=false;
    if (th) __atomic_store_n(&th->mach_wait_word,&sequence,__ATOMIC_SEQ_CST);
    if (retired(th) || (cancelable && mac_cancel::abort_condition(th))) interrupted=true;
    else shm::wait(&sequence,seq,left,&interrupted);
    if (th) __atomic_store_n(&th->mach_wait_word,nullptr,__ATOMIC_SEQ_CST);
    if (interrupted || (cancelable && mac_cancel::abort_condition(th))) return Sys::fail(d::EINTR_);
  }
}

[[gnu::noinline]] inline Sys list(ThreadHost* th,const uint64_t* a) {
  const int mode=int(a[0]);
  const auto count=uint32_t(a[2]);
  if ((mode!=1 && mode!=2) || !count || count>list_max) return Sys::fail(d::EINVAL_);
  Event event{};
  if (mode==1 && a[3]) {
    if (!copy_in(&event,a[3],sizeof event)) return Sys::fail(d::EFAULT_);
    if (int e=notification(event)) return Sys::fail(e);
  }
  uint64_t names[list_max];
  if (!copy_in(names,a[1],count*sizeof(uint64_t))) return Sys::fail(d::EFAULT_);
  Request requests[list_max];
  Entry* entries[list_max];
  unsigned n=0;
  for (unsigned i=0;i<count;++i) {
    if (!names[i]) continue;
    auto& r=requests[n];
    r.address=names[i];
    if (!copy_in(&r.cb,r.address,sizeof r.cb)) return Sys::fail(d::EFAULT_);
    if (!r.cb.opcode) continue;
    if (r.cb.opcode!=1 && r.cb.opcode!=2) return Sys::fail(d::EINVAL_);
    r.kind=r.cb.opcode==1 ? Kind::read : Kind::write;
    // Only a list-level notification is used for lio_listio.
    if (int e=r.validate(false)) return Sys::fail(e);
    ++n;
  }
  if (int e=reserve(th,requests,n,entries)) return Sys::fail(e);
  bool failed=false;
  for (unsigned i=0;i<n;++i) failed|=execute(th,requests[i],*entries[i])!=0;
  if (n && event.notify==1) mac_signal::post(event.signal,nullptr,th);
  return mode==2 && failed ? Sys::fail(d::EIO_) : Sys::ok();
}

inline Sys call(ThreadHost* th,int op,const uint64_t* a) {
  switch (op) {
    case B_aio_read: case B_aio_write: case B_aio_fsync: return submit(th,op,a);
    case B_aio_cancel: return cancel(int(a[0]),a[1]);
    case B_aio_error: case B_aio_return: return status(th,a[0],op==B_aio_return);
    case B_aio_suspend: case B_aio_suspend_nocancel: return suspend(th,a,op==B_aio_suspend);
    case B_lio_listio: return list(th,a);
    default: return Sys::fail(d::ENOSYS_);
  }
}
} // namespace idroid::mac_aio
