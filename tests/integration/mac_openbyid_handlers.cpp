// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <filesystem>
#include <fstream>
#include "guest_context.h"
#include "bsd.cpp"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace idroid {
// The file tests use real path resolution, open, stat and exec cleanup.
// Unrelated device and PTY handlers should never run in this fixture.
char g_exe_path[1024]{};
int create_host_thread(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*) { std::abort(); }
namespace iokit { bool disk_node(const char*, bool*, uint32_t*) { std::abort(); } }
namespace setup_disk {
bool enabled() { return false; }
int open_image(int) { std::abort(); }
}
namespace proc {
int32_t self_pid() { return 401; }
int signal_terminal_job(int32_t, int32_t, uint64_t, int) { std::abort(); }
}
namespace kevent { int duplicate_fd(int, int, int) { std::abort(); } }
namespace fsevents { int open_device() { std::abort(); } }
namespace audit_device { int open_device(int) { std::abort(); } }
namespace hostlink { int audio_open(bool) { std::abort(); } }
namespace loader { bool macos_profile() { return true; } }
namespace vm { uint64_t g_heap_start, g_heap_end; }
namespace proc { Cred& cred() { static Cred current{}; return current; } }
}

int main() {
  using namespace idroid;
  using namespace idroid::trap;
  namespace fs = std::filesystem;
  char tmp[] = "/tmp/ihmac-ids-XXXXXX";
  assert(mkdtemp(tmp));
  const fs::path root(tmp), data = root/"System/Volumes/Data";
  const auto doc = data/"Users/mine-test/test.txt";
  fs::create_directories(doc.parent_path());
  fs::create_directories(root/"usr/share");
  std::ofstream(root/"usr/share/firmlinks") << "/Users\tUsers\n";
  std::ofstream(doc) << "read me";
  path::set_root(tmp);
  path::configure_macos_firmlinks();
  configure_macos_volumes();
  auto base = reinterpret_cast<uint64_t>(mmap(reinterpret_cast<void*>(vm::kGuestLo),
      8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  assert(vm::range_in_guest(base, 8192));
  assert(!mprotect(gp<void>(base+4096), 4096, PROT_NONE));
  uint64_t a[] = {base, base+8, darwin::O_EVTONLY_ | darwin::O_NOFOLLOW_ | darwin::O_NONBLOCK_};
  auto ids = gp<int32_t>(a[0]);
  auto& ino = *gp<uint64_t>(a[1]);
  ino = 2;
  for (auto dev : {0x1000001,0x1000006}) {
    ids[0] = dev;
    ids[1] = dev == 0x1000001 ? 0x1b : 0x1a;
    Sys result = open_by_id(a);
    assert(!result.err);
    struct stat st{};
    assert(fstat(result.v0,&st)==0 && S_ISDIR(st.st_mode));
    close(result.v0);
  }
  struct stat st{};
  assert(!stat(doc.c_str(),&st));
  ino=st.st_ino;
  assert(open_by_id(a).err==darwin::ENOENT_);
  assert(volume_dev(doc.c_str(),ino,nullptr)==ids[0]);
  ids[1]=0;
  assert(open_by_id(a).err==darwin::ENOENT_);
  ids[1]=0x1a;
  a[2]=darwin::O_TRUNC_;
  assert(open_by_id(a).err==darwin::EROFS_);
  a[2]=0;
  auto opened=open_by_id(a);
  assert(!opened.err);
  char content[7];
  assert(read(opened.v0,content,7)==7 && !memcmp(content,"read me",7));
  a[2]=darwin::O_CLOEXEC_;
  const auto transient=open_by_id(a);
  assert(!transient.err && transient.v0!=opened.v0);
  assert(macpipe::on_exec()==1 && fcntl(transient.v0,F_GETFD)<0 && errno==EBADF);
  assert(fcntl(opened.v0,F_GETFD)==0);
  a[2]=0;
  close(opened.v0);
  strcpy(gp<char>(base+24),"/Users/mine-test/test.txt");
  for (int i=0;i<256;++i) {
    const auto request=do_open(darwin::AT_FDCWD_,base+24,darwin::O_CLOEXEC_,0);
    const auto ordinary=do_open(darwin::AT_FDCWD_,base+24,0,0);
    assert(!request.err && !ordinary.err && request.v0!=ordinary.v0);
    assert(macpipe::on_exec()==1 && fcntl(request.v0,F_GETFD)<0 && errno==EBADF);
    assert(!fcntl(ordinary.v0,F_GETFD) && !close(ordinary.v0));
  }
  puts("256 paired Darwin open and exec cleanup cycles passed");
  fs::rename(doc,data/"Users/mine-test/renamed.txt");
  std::ofstream(doc) << "new document";
  assert(open_by_id(a).err==darwin::ENOENT_);
  a[1]=base+4096;
  assert(open_by_id(a).err==darwin::EFAULT_);
  a[0]=base+4096;
  a[1]=base+8;
  assert(open_by_id(a).err==darwin::EFAULT_);
  munmap(gp<void>(base),8192);
  fs::remove_all(root);
  puts("openbyid_np: System/Data roots, private cache, stale ID, bad fsid, bad pointers and write refusal passed");
}
