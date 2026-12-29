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
#include "mac_sendfile.h"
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
  namespace d=darwin;
  static_assert(gen::B_sendfile==337 && gen::kBsd[337].nargs==6);
  auto* block=static_cast<char*>(mmap(nullptr,12288,PROT_READ|PROT_WRITE,MAP_ANONYMOUS|MAP_PRIVATE,-1,0));
  assert(block!=MAP_FAILED);
  vm::g_heap_start=uintptr_t(block);
  vm::g_heap_end=uintptr_t(block+12288);
  auto* bad=block+8192;
  assert(!mprotect(bad,4096,PROT_NONE));
  auto& length=*reinterpret_cast<off_t*>(block);
  auto& h=*reinterpret_cast<mac_sendfile::Headers*>(block+4096);
  auto* v=reinterpret_cast<iovec*>(block+4200);
  auto* text=block+4500;
  memcpy(text,"12xyz",5);
  v[0]={text,1}; v[1]={text+1,1}; v[2]={text+2,3};
  h={uintptr_t(v),2,0,uintptr_t(v+2),1,0};
  char tmp[]="/tmp/ihmac-send-XXXXXX";
  const int file=mkstemp(tmp);
  assert(file>=0);
  const int write_only=open(tmp,O_WRONLY);
  assert(write_only>=0 && !unlink(tmp));
  constexpr off_t offset=(off_t(5)<<30)+13;
  assert(pwrite(file,"abcdef",6,offset)==6 && lseek(file,37,SEEK_SET)==37);
  int pair[2];
  assert(!socketpair(AF_UNIX,SOCK_STREAM,0,pair));
  uint64_t a[]{uint64_t(file),uint64_t(pair[0]),offset,uintptr_t(&length),uintptr_t(&h),0};
  auto call=[&](off_t size,int err,off_t expected) {
    length=size;
    const auto r=mac_sendfile::transfer(nullptr,a);
    assert(r.err==err && !r.v0 && length==expected && !kevent::transfers);
    assert(lseek(file,0,SEEK_CUR)==37);
  };
  auto read_all=[&](const char* expected) {
    char data[64]{};
    const auto size=strlen(expected);
    assert(recv(pair[1],data,size,MSG_WAITALL)==ssize_t(size) && !memcmp(data,expected,size));
    assert(recv(pair[1],data,1,MSG_DONTWAIT)==-1 && errno==EAGAIN);
  };
  call(5,0,8); read_all("12abcxyz");
  call(0,0,11); read_all("12abcdefxyz");
  call(1,0,5); read_all("12xyz");
  a[2]=offset+9;
  call(0,0,5); read_all("12xyz");
  a[2]=offset;
  h.heads=1025;
  call(0,d::EINVAL_,0);
  h.heads=2;
  v[1]={bad,1};
  call(0,d::EFAULT_,1); read_all("1");
  v[1]={text+1,1};
  v[2]={bad,1};
  call(0,d::EFAULT_,8); read_all("12abcdef");
  a[4]=uintptr_t(bad);
  call(0,d::EFAULT_,0);
  a[4]=0;
  a[5]=1;
  call(0,d::EINVAL_,0);
  a[5]=0;
  a[2]=UINT64_MAX;
  call(0,d::EINVAL_,0);
  a[2]=offset;
  a[3]=uintptr_t(bad);
  assert(mac_sendfile::transfer(nullptr,a).err==d::EFAULT_);
  a[3]=0;
  assert(mac_sendfile::transfer(nullptr,a).err==d::EINVAL_);
  a[3]=uintptr_t(&length);
  length=0;
  memobj::cow=uintptr_t(&length);
  assert(!mprotect(block,4096,PROT_READ));
  assert(!mac_sendfile::transfer(nullptr,a).err && !memobj::cow && length==6);
  read_all("abcdef");
  a[0]=pair[1];
  call(4,d::ENOTSUP_,0);
  a[0]=write_only;
  call(4,d::EBADF_,0);
  assert(!close(write_only));
  a[0]=file;
  struct stat st{};
  assert(!fstat(file,&st));
  setup_disk::image=st.st_ino;
  call(4,d::ENOTSUP_,0);
  setup_disk::image=0;
  for (int fd:{-1,913,915,2048}) { a[1]=fd; call(4,d::EBADF_,0); }
  a[1]=file;
  call(4,d::ENOTSOCK_,0);
  const auto datagram=socket(AF_INET,SOCK_DGRAM,0);
  assert(datagram>=0);
  a[1]=datagram;
  call(4,d::EINVAL_,0);
  assert(!close(datagram));
  a[1]=pair[0];
  int small=4096;
  assert(!setsockopt(pair[0],SOL_SOCKET,SO_SNDBUF,&small,sizeof small));
  a[2]=0;
  assert(!fcntl(pair[0],F_SETFL,O_NONBLOCK));
  length=1<<20;
  assert(mac_sendfile::transfer(nullptr,a).err==d::EAGAIN_ && length>0 && length<(1<<20));
  auto drain=[&] {
    char buf[4096];
    ssize_t total=0,got;
    while ((got=recv(pair[1],buf,sizeof buf,MSG_DONTWAIT))>0) total+=got;
    assert(total==length);
  };
  drain();
  assert(!fcntl(pair[0],F_SETFL,0));
  timeval timeout{0,30000};
  assert(!setsockopt(pair[0],SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof timeout));
  length=1<<20;
  assert(mac_sendfile::transfer(nullptr,a).err==d::EAGAIN_ && length>0 && length<(1<<20));
  drain();
  timeout={};
  assert(!setsockopt(pair[0],SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof timeout));
  // A real blocking send must not hold the descriptor lock while waiting.
  // Even dup2 of another alias of exactly the same file ends this call.
  for (int which=0;which<4;++which) {
    int other[2];
    assert(!socketpair(AF_UNIX,SOCK_STREAM,0,other));
    const auto alias=dup(file);
    const auto output=dup(pair[0]);
    assert(alias>=0 && output>=0);
    a[1]=output;
    ThreadHost th{};
    length=1<<20;
    int error=-1;
    std::thread writer([&] { error=mac_sendfile::transfer(&th,a).err; });
    pollfd ready{pair[1],POLLIN,0};
    assert(poll(&ready,1,2000)==1 && (ready.revents&POLLIN));
    if (which==0) assert(kevent::duplicate_fd(other[0],output,-1)==output);
    if (which==1) assert(kevent::duplicate_fd(alias,file,-1)==file);
    if (which==2) assert(!kevent::close_fd(output));
    if (which==3) {
      __atomic_store_n(&th.exec_retired,1u,__ATOMIC_SEQ_CST);
      kevent::reset_after_exec();
    }
    writer.join();
    assert((error==d::EBADF_ || (which==3 && error==d::EINTR_)) && !kevent::transfers);
    if (which==3) {
      assert(length==(1<<20)); // No output to a replacement image.
      char buf[4096];
      while (recv(pair[1],buf,sizeof buf,MSG_DONTWAIT)>0) {}
    } else {
      assert(length>0 && length<(1<<20));
      drain();
    }
    char data;
    assert(recv(other[1],&data,1,MSG_DONTWAIT)==-1 && errno==EAGAIN);
    if (which!=2) assert(!close(output));
    assert(!close(other[0]) && !close(other[1]) && !close(alias));
  }
  a[1]=pair[0];
  {
    kevent::TransferWatch held(file,pair[0]);
    const int child=fork();
    assert(child>=0);
    if (!child) {
      kevent::reset_after_fork();
      _exit(kevent::transfers ? 1 : 0);
    }
    int status;
    assert(waitpid(child,&status,0)==child && !status && held.live());
    kevent::reset_after_exec();
    assert(!held.live() && held.send("!",1)==-EBADF && !kevent::transfers);
  }
  assert(!close(pair[1]));
  call(10,d::EPIPE_,0);
  assert(!close(pair[0]) && !close(file) && !munmap(block,12288));
  puts("PASS Darwin sendfile 337, 5 GiB, headers, trailers, partial writes, timeout, CoW, dup2, close, fork and exec");
}
