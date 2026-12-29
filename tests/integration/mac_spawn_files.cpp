// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_file_fixture.h"
#include "mac_spawn_files.h"
#include "mac_spawn_session.h"

namespace idroid {
namespace ipc {
// The real fileport queue and action plan run together in mac_port_events.
int fileport_for_spawn(uint32_t,uint64_t&) { return darwin::EINVAL_; }
int install_spawn_fileport(uint64_t,int,bool) { std::abort(); }
}
// This test uses ordinary files only. Socket/NECP inheritance is tested
// separately by mac_socket_handlers. Never target the private descriptors.
namespace setup_disk { bool reserved(int fd) { return fd == 912; } }
namespace loader { bool cache_descriptor(int fd) { return fd == 913; } }
namespace trap {
int net_duplicate_fd(int from, int to, int cmd, int flags) {
  assert(cmd == -1 && !flags && !reserved_endpoint(from) && !reserved_endpoint(to));
  return dup2(from, to);
}
int net_close_fd(int fd) { assert(!reserved_endpoint(fd)); return close(fd); }
}
}
using namespace idroid;
using namespace idroid::spawn_files;
namespace fs = std::filesystem;
namespace {
struct Block {
  int32_t allocated, count;
  Action item[16];
};
struct Memory {
  Block* block;
  uintptr_t end;
  void reset() { memset(block, 0, sizeof(Block)); block->allocated=16; }
  Action& add(int type, int fd, int arg=0, const char* name=nullptr) {
    assert(block->count<16);
    auto& a=block->item[block->count++];
    a.type=type;
    a.fd=fd;
    memcpy(a.data,&arg,4);
    if (type==Open) {
      uint16_t mode=0600;
      memcpy(a.data+4,&mode,2);
    }
    if (name) strcpy(a.data+(type==Open ? 6 : 0),name);
    return a;
  }
  int capture(Plan& plan) { return plan.snapshot(uintptr_t(block),8+block->count*sizeof(Action)); }
};
void invalid(Memory& m) {
  char program[1024], base[path::kMax];
  strcpy(reinterpret_cast<char*>(m.end-5),"tool");
  assert(!read_program(m.end-5,program) && !strcmp(program,"tool"));
  memset(reinterpret_cast<void*>(m.end-1024),'x',1024);
  assert(read_program(m.end-1024,program)==darwin::ENAMETOOLONG_);
  assert(read_program(m.end-5,program)==darwin::EFAULT_);
  Plan plan;
  m.reset();
  assert(!plan.snapshot(0,0) && plan.empty());
  assert(plan.snapshot(0,7)==darwin::EINVAL_);
  assert(plan.snapshot(m.end,8)==darwin::EFAULT_);
  for (int n : {-1,257,1}) {
    m.block->count=n;
    assert(plan.snapshot(uintptr_t(m.block),8)==darwin::EINVAL_);
  }
  int header[]={1,1};
  memcpy(reinterpret_cast<void*>(m.end-8),header,8);
  assert(plan.snapshot(m.end-8,1048)==darwin::EFAULT_);
  for (int type : {Open,Chdir}) {
    m.reset();
    auto& a=m.add(type,41);
    assert(m.capture(plan)==darwin::ENOENT_);
    memset(a.data,'x',sizeof a.data);
    assert(m.capture(plan)==darwin::ENAMETOOLONG_);
  }
  m.reset(); m.add(99,40);
  assert(m.capture(plan)==darwin::ENOTSUP_);
  m.reset(); m.add(FileportDup2,41,42);
  assert(m.capture(plan)==darwin::EINVAL_);
  for (int fd : {-1,kLogFd,912,913}) {
    m.reset(); m.add(Inherit,fd);
    assert(m.capture(plan)==darwin::EBADF_);
    m.reset(); m.add(Dup2,0,fd);
    assert(m.capture(plan)==darwin::EBADF_);
  }
  m.reset(); m.add(Close,41); m.add(Dup2,41,42);
  assert(!m.capture(plan) && plan.validate(base)==darwin::EBADF_);
  m.reset(); m.add(Chdir,0,0,"/absent");
  assert(!m.capture(plan) && plan.validate(base)==darwin::ENOENT_);
  m.reset(); m.add(Chdir,0,0,"/usr/share/protected");
  assert(!m.capture(plan) && plan.validate(base)==darwin::ENOTDIR_);
  m.reset(); m.add(Open,41,0,"/usr/share/protected"); m.add(Fchdir,41);
  assert(!m.capture(plan) && plan.validate(base)==darwin::ENOTDIR_);
}
void run(Memory& m, const fs::path& root, int dir, int expected) {
  Plan plan;
  char base[path::kMax], executable[path::kMax];
  assert(!m.capture(plan) && !plan.validate(base));
  if (!expected) {
    assert(!path::resolve("tool",true,executable,nullptr,base));
    assert(fs::path(executable)==root/"System/Volumes/Data/Users/mine/run/tool");
  }
  // Guest storage may immediately change after the pre-fork snapshot.
  m.reset(); m.add(Chdir,0,0,"/wrong");
  spawn_session::Completion done;
  assert(done.prepare());
  pid_t pid=path::fork_with_cwd(::fork);
  assert(pid>=0);
  if (!pid) {
    bool keep[1024]{};
    int error=plan.apply(keep,501,20);
    plan.clear();
    assert(done.publish(error));
    if (error) _exit(127);
    assert(!path::resolve("tool",true,executable));
    assert(fs::path(executable)==root/"System/Volumes/Data/Users/mine/run/tool");
    assert(!keep[40] && keep[41] && keep[42] && !keep[43] && keep[dir]);
    assert(fcntl(40,F_GETFD)<0 && errno==EBADF);
    assert(fcntl(43,F_GETFD)<0 && errno==EBADF);
    assert(!(fcntl(dir,F_GETFD)&FD_CLOEXEC));
    char out[5]{};
    assert(read(41,out,2)==2 && read(42,out+2,2)==2 && !strcmp(out,"body"));
    _exit(0);
  }
  assert(done.await(pid)==expected);
  int status{};
  assert(waitpid(pid,&status,0)==pid && WIFEXITED(status) &&
         WEXITSTATUS(status)==(expected ? 127 : 0));
  assert(fcntl(dir,F_GETFD)&FD_CLOEXEC);
  assert(!path::resolve("anchor",true,executable) && fs::path(executable)==root/"usr/anchor");
  for (int fd : {40,41,42,43}) assert(fcntl(fd,F_GETFD)<0 && errno==EBADF);
}
}
int main() {
  char tmp[]="/tmp/hsm-spawn-files-XXXXXX";
  assert(mkdtemp(tmp));
  const fs::path root(tmp), test=root/"System/Volumes/Data/Users/mine";
  fs::create_directories(test/"run");
  fs::create_directories(root/"usr/share");
  std::ofstream(root/"usr/share/firmlinks")<<"/Users\tUsers\n";
  std::ofstream(root/"usr/share/protected")<<"keep";
  std::ofstream(test/"run/tool")<<"body";
  fs::create_symlink("/Users/mine",root/"alias");
  path::set_root(tmp);
  path::configure_macos_firmlinks();
  trap::configure_macos_volumes();
  assert(!path::chdir("/usr"));
  int dir=open(test.c_str(),O_DIRECTORY|O_RDONLY|O_CLOEXEC);
  assert(dir>=0 && dir<40);
  size_t bytes=65536, page=static_cast<size_t>(sysconf(_SC_PAGESIZE));
  auto ptr=mmap(nullptr,bytes+page,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(ptr!=MAP_FAILED);
  vm::g_heap_start=uintptr_t(ptr);
  vm::g_heap_end=uintptr_t(ptr)+bytes+page;
  Memory mem{static_cast<Block*>(ptr),uintptr_t(ptr)+bytes};
  assert(!mprotect(reinterpret_cast<void*>(mem.end),page,PROT_NONE));
  invalid(mem);
  for (int round=0;round<8;++round) {
    for (int how=0;how<3;++how) {
      mem.reset();
      mem.add(Inherit,dir);
      if (!how) mem.add(Chdir,0,0,"/alias");
      if (how==1) {
        mem.add(Dup2,dir,40);
        mem.add(Fchdir,40);
        mem.add(Close,40);
      }
      if (how==2) {
        mem.add(Chdir,0,0,"/Users");
        mem.add(Open,40,darwin::O_DIRECTORY_,"mine");
        mem.add(Dup2,40,43);
        mem.add(Close,40);
        mem.add(Chdir,0,0,"/usr");
        mem.add(Fchdir,43);
        mem.add(Close,43);
      }
      mem.add(Chdir,0,0,"run");
      mem.add(Open,41,0,"tool");
      mem.add(Dup2,41,42);
      mem.add(Close,912);
      run(mem,root,dir,0);
    }
    mem.reset(); mem.add(Open,41,0,"/missing");
    run(mem,root,dir,darwin::ENOENT_);
    mem.reset(); mem.add(Open,41,darwin::O_WRONLY_|darwin::O_TRUNC_,"/usr/share/protected");
    run(mem,root,dir,darwin::EROFS_);
    assert(fs::file_size(root/"usr/share/protected")==4);
  }
  close(dir);
  assert(!munmap(ptr,bytes+page));
  fs::remove_all(root);
  puts("PASS 40 spawn forks, stable snapshots, directory actions, firmlinks, dup chains, inherit, reserved fds, readonly and failure reporting");
}
