// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <sys/mman.h>
#include <sys/wait.h>
#include "guest_context.h"
#include "gen/trap_names.inc"
#include "kevent.cpp"
#include "mac_aio.h"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace idroid {
namespace threads { void workloop_request(uint64_t,int32_t) { std::abort(); } }
namespace ipc { void clear_ready_hook(uint32_t,uint64_t) { std::abort(); } }
namespace loader { bool macos_profile() { return true; } }
namespace vm { uint64_t g_heap_start, g_heap_end; }
namespace setup_disk {
ino_t image;
bool is_image(const struct stat& s) { return image && s.st_ino==image; }
}
namespace memobj {
uintptr_t cow;
bool prepare_write(uint64_t address,uint64_t size) {
  if (!cow || address!=cow || size!=8) return false;
  assert(!mprotect(reinterpret_cast<void*>(cow),4096,PROT_READ|PROT_WRITE));
  cow=0;
  return true;
}
}
namespace trap {
bool reserved_endpoint(int fd) { return fd==913; }
bool terminal_input(int fd) { return fd==914; }
bool net_monitor_fd(int fd) { return fd==915; }
int net_close_fd(int fd) { return close(fd); }
int net_duplicate_fd(int from,int to,int command,int flags) {
  assert(command<0 && !flags);
  return dup2(from,to);
}
}
}

int main() {
  using namespace idroid;
  using namespace gen;
  namespace a=mac_aio;
  namespace d=darwin;
  static_assert(B_aio_fsync==313 && B_lio_listio==320 && B_aio_suspend_nocancel==421);
  constexpr size_t size=32768;
  auto* base=static_cast<char*>(mmap(nullptr,size,PROT_READ|PROT_WRITE,MAP_ANONYMOUS|MAP_PRIVATE,-1,0));
  assert(base!=MAP_FAILED);
  vm::g_heap_start=uintptr_t(base);
  vm::g_heap_end=uintptr_t(base+size);
  auto* cb=reinterpret_cast<a::Control*>(base);
  auto* names=reinterpret_cast<uint64_t*>(base+21504);
  auto& time=*reinterpret_cast<d::timespec_*>(base+24000);
  auto* text=base+24576;
  auto* bad=text+4096;
  assert(!mprotect(bad,4096,PROT_NONE));
  char tmp[]="/tmp/ihmac-aio-XXXXXX";
  const int file=mkstemp(tmp);
  const int rd=open(tmp,O_RDONLY),wr=open(tmp,O_WRONLY|O_APPEND);
  assert(file>=0 && rd>=0 && wr>=0 && !unlink(tmp));
  constexpr off_t offset=(off_t(5)<<30)+13;
  auto run=[](int op,uint64_t x,uint64_t y=0,uint64_t z=0,uint64_t w=0,ThreadHost* th=nullptr) {
    const uint64_t args[]{x,y,z,w};
    return a::call(th,op,args);
  };
  auto good=[](trap::Sys r,uint64_t v=0) { assert(!r.err && r.v0==v); };
  auto name=[&](unsigned i) { return uintptr_t(cb+i); };
  auto take=[&](unsigned i,uint64_t n,int error=0) {
    good(run(B_aio_error,name(i)),error);
    good(run(B_aio_return,name(i)),n);
    assert(run(B_aio_return,name(i)).err==d::EINVAL_);
  };
  auto wait_for=[](auto ready) {
    auto until=a::now()+2000000000;
    while (!ready()) {
      assert(a::now()<until);
      std::this_thread::yield();
    }
  };
  cb[0].fd=file;
  cb[0].offset=offset;
  cb[0].buffer=uintptr_t(text);
  cb[0].bytes=8;
  cb[0].priority=-1;
  memcpy(text,"abcdefgh",8);
  assert(lseek(file,37,SEEK_SET)==37);
  good(run(B_aio_write,name(0)));
  assert(run(B_aio_write,name(0)).err==d::EAGAIN_);
  good(run(B_aio_cancel,file,name(0)),1);
  assert(run(B_aio_cancel,rd,name(0)).err==d::EBADF_);
  assert(run(B_aio_cancel,file,uintptr_t(bad)).err==d::EFAULT_);
  take(0,8);
  assert(lseek(file,0,SEEK_CUR)==37);
  cb[0].fd=wr;
  cb[0].offset=0;
  good(run(B_aio_write,name(0)));
  take(0,8);
  assert(lseek(wr,0,SEEK_CUR)==offset+16);
  assert(run(B_aio_read,name(0)).err==d::EBADF_);
  cb[0].fd=rd;
  cb[0].offset=offset+8;
  assert(run(B_aio_write,name(0)).err==d::EBADF_);
  assert(run(B_aio_fsync,0,name(0)).err==d::EBADF_);
  memset(text,0,8);
  memobj::cow=uintptr_t(text);
  assert(!mprotect(text,4096,PROT_READ));
  good(run(B_aio_read,name(0)));
  take(0,8);
  assert(!memcmp(text,"abcdefgh",8) && !memobj::cow && !lseek(rd,0,SEEK_CUR));
  cb[0].fd=file;
  for (int sync:{0,0x80,0x400000}) {
    good(run(B_aio_fsync,sync,name(0)));
    take(0,0);
  }
  assert(run(B_aio_fsync,17,name(0)).err==d::EINVAL_);
  assert(run(B_aio_read,uintptr_t(bad)).err==d::EFAULT_);
  assert(run(B_aio_read,1).err==d::EFAULT_);
  for (int fd:{-1,913,1024}) {
    cb[0].fd=fd;
    assert(run(B_aio_write,name(0)).err==d::EBADF_);
    assert(run(B_aio_cancel,fd).err==d::EBADF_);
  }
  int pair[2],p[2];
  assert(!socketpair(AF_UNIX,SOCK_STREAM,0,pair) && !pipe(p));
  for (int fd:{pair[0],p[0]}) {
    cb[0].fd=fd;
    assert(run(B_aio_read,name(0)).err==d::ESPIPE_);
  }
  cb[0].fd=file;
  cb[0].offset=-1;
  assert(run(B_aio_read,name(0)).err==d::EINVAL_);
  cb[0].offset=offset;
  cb[0].bytes=uint64_t(INT32_MAX)+1;
  assert(run(B_aio_write,name(0)).err==d::EINVAL_);
  cb[0].bytes=8;
  cb[0].event={1,9,0,0,0};
  assert(run(B_aio_read,name(0)).err==d::EINVAL_);
  cb[0].event.signal=30;
  good(run(B_aio_read,name(0)));
  ThreadHost recipient{};
  assert(mac_signal::take(recipient,mac_signal::allowed)==30);
  take(0,8);
  cb[0].event.signal=18;
  assert(run(B_aio_read,name(0)).err==d::ENOTSUP_);
  cb[0].event={};
  struct stat st{};
  assert(!fstat(file,&st));
  setup_disk::image=st.st_ino;
  good(run(B_aio_write,name(0)));
  take(0,UINT64_MAX,d::ENOSPC_);
  setup_disk::image=0;
  for (auto addr:{uintptr_t(bad),uintptr_t(1),UINTPTR_MAX-3}) {
    cb[0].buffer=addr;
    good(run(B_aio_read,name(0)));
    take(0,UINT64_MAX,d::EFAULT_);
    good(run(B_aio_write,name(0)));
    take(0,UINT64_MAX,d::EFAULT_);
  }
  cb[0].buffer=uintptr_t(text);
  for (unsigned i=0;i<=a::capacity;++i) {
    cb[i]=cb[0];
    assert(run(B_aio_read,name(i)).err==(i==a::capacity ? d::EAGAIN_ : 0));
  }
  take(0,8);
  assert(run(B_aio_read,name(254)).err==d::EAGAIN_);
  names[0]=name(0);
  names[1]=name(256);
  cb[0].opcode=cb[256].opcode=1;
  assert(run(B_lio_listio,2,uintptr_t(names),2).err==d::EAGAIN_);
  good(run(B_aio_read,name(0)));
  for (unsigned i=a::capacity;i;--i) take(i-1,8);
  assert(!a::end && !kevent::transfers);

  // Late failures must leave no writes or completion records.
  cb[0].opcode=2;
  cb[0].offset=0;
  names[1]=name(1);
  cb[1].opcode=1;
  cb[1].fd=-1;
  assert(run(B_lio_listio,2,uintptr_t(names),2).err==d::EBADF_);
  names[1]=name(0);
  assert(run(B_lio_listio,2,uintptr_t(names),2).err==d::EAGAIN_);
  char c=1;
  assert(pread(file,&c,1,0)==1 && !c && !a::end);
  cb[1]=cb[0];
  cb[1].opcode=1;
  cb[1].buffer=uintptr_t(text+16);
  names[1]=name(1);
  names[2]=0;
  names[3]=name(2); // LIO_NOP
  cb[0].event={1,30,0,0,0};
  cb[1].event={1,31,0,0,0};
  good(run(B_lio_listio,1,uintptr_t(names),4,uintptr_t(&cb[1].event)));
  assert(mac_signal::take(recipient,mac_signal::allowed)==31 && !mac_signal::pending(recipient));
  take(0,8);
  take(1,8);
  assert(run(B_lio_listio,2,uintptr_t(names),17).err==d::EINVAL_);
  good(run(B_lio_listio,2,uintptr_t(names),4));
  assert(!mac_signal::pending(recipient));
  good(run(B_aio_suspend,uintptr_t(names),4));
  assert(!memcmp(text,text+16,8));
  take(0,8);
  take(1,8);
  cb[1].buffer=uintptr_t(bad);
  for (int mode:{1,2}) {
    assert(run(B_lio_listio,mode,uintptr_t(names),4).err==(mode==1 ? 0 : d::EIO_));
    take(0,8);
    take(1,UINT64_MAX,d::EFAULT_);
  }
  cb[0].event={};

  // Hold a real slot unfinished so cancellation, timeout, barriers and
  // retirement are deterministic even on a fast in-memory filesystem.
  for (int pass=0;pass<3;++pass) {
    a::Request first;
    first.cb=cb[0];
    first.kind=a::Kind::write;
    first.address=name(0);
    a::Entry* active;
    assert(!first.validate(true) && !a::reserve(nullptr,&first,1,&active));
    good(run(B_aio_error,name(0)),d::EINPROGRESS_);
    assert(run(B_aio_return,name(0)).err==d::EINPROGRESS_);
    good(run(B_aio_cancel,file),4);
    good(run(B_aio_cancel,file,name(0)),4);
    time={0,1000000000};
    assert(run(B_aio_suspend,uintptr_t(names),1,uintptr_t(&time)).err==d::EINVAL_);
    time={0,1000000};
    assert(run(B_aio_suspend,uintptr_t(names),1,uintptr_t(&time)).err==d::EAGAIN_);
    assert(run(B_aio_suspend,uintptr_t(names+1),1).err==d::EINVAL_);
    assert(run(B_aio_suspend,uintptr_t(names),257).err==d::EINVAL_);
    assert(run(B_aio_suspend,uintptr_t(bad),1).err==d::EFAULT_);
    const int alias=dup(file);
    assert(alias>=0);
    cb[1].fd=alias;
    std::thread barrier([&]{ good(run(B_aio_fsync,0,name(1))); });
    wait_for([&] { return run(B_aio_error,name(1)).v0==d::EINPROGRESS_; });
    ThreadHost th{};
    int err=-1;
    std::thread waiter([&] {
      err=run(pass==0 ? B_aio_suspend : B_aio_suspend_nocancel,
              uintptr_t(names),1,0,0,&th).err;
    });
    wait_for([&] { return __atomic_load_n(&th.mach_wait_word,__ATOMIC_SEQ_CST)==&a::sequence; });
    mac_cancel::mark(th);
    if (pass==0) {
      waiter.join();
      assert(err==d::EINTR_);
    } else if (pass==2) {
      __atomic_store_n(&th.exec_retired,1u,__ATOMIC_SEQ_CST);
      shm::wake_all(&a::sequence);
      waiter.join();
      assert(err==d::EINTR_);
    }
    good(run(B_aio_error,name(1)),d::EINPROGRESS_);
    if (pass==2) {
      std::thread retire([]{ a::reset(false); });
      a::finish(*active,8,0);
      retire.join();
      assert(run(B_aio_error,name(1)).err==d::EINVAL_);
    } else {
      a::finish(*active,8,0);
      if (pass==1) {
        waiter.join();
        assert(!err);
      }
    }
    barrier.join();
    assert(!th.mach_wait_word && !close(alias));
    if (pass!=2) {
      take(1,0);
      take(0,8);
    }
  }

  // No fd alias can slip in between validation and a write. An unrelated
  // file can still close while dup2 or close waits for a pinned operation.
  for (bool replace:{true,false}) {
    const auto alias=dup(file);
    const auto other=dup(file);
    assert(alias>=0 && other>=0);
    a::Request r;
    r.cb=cb[0];
    r.cb.fd=alias;
    r.kind=a::Kind::write;
    r.address=name(0);
    a::Entry* active;
    assert(!r.validate(true) && !a::reserve(nullptr,&r,1,&active));
    assert(r.watch->pin_file());
    std::thread change([&] {
      if (replace) assert(kevent::duplicate_fd(wr,alias,-1)==alias);
      else assert(!kevent::close_fd(alias));
    });
    wait_for([] { Hold h(kevent::g_lock); return kevent::transfer_waiters!=0; });
    assert(!kevent::close_fd(other));
    assert(r.watch->live());
    r.watch->unpin_file();
    change.join();
    assert(!r.watch->live());
    assert(a::execute(nullptr,r,*active)==d::EBADF_);
    take(0,UINT64_MAX,d::EBADF_);
    if (replace) assert(!close(alias));
  }

  good(run(B_aio_read,name(0)));
  a::lock.lock();
  const int child=fork();
  assert(child>=0);
  if (!child) {
    kevent::reset_after_fork();
    a::reset(true);
    assert(run(B_aio_error,name(0)).err==d::EINVAL_);
    good(run(B_aio_read,name(0)));
    take(0,8);
    _exit(0);
  }
  int status;
  assert(waitpid(child,&status,0)==child && !status);
  a::lock.unlock();
  take(0,8);
  good(run(B_aio_read,name(0)));
  a::reset(false);
  kevent::reset_after_exec();
  assert(!a::end && !kevent::transfers);
  assert(run(B_aio_return,name(0)).err==d::EINVAL_);
  for (int fd:{rd,wr,file,p[0],p[1],pair[0],pair[1]}) assert(!close(fd));
  assert(!munmap(base,size));
  puts("PASS Darwin AIO 313-320 and 421, 256 slots, lists, CoW, sync ordering, cancellation, close, dup2, fork and exec");
}
