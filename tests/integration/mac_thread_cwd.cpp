// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <filesystem>
#include <fstream>
#include <thread>
#include <sys/wait.h>
#include "guest_context.h"
#include "bsd_fs.cpp"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace idroid::vm { uint64_t g_heap_start, g_heap_end; }

int main() {
  using namespace idroid;
  using namespace idroid::trap;
  using namespace idroid::gen;
  namespace fs = std::filesystem;
  char tmp[] = "/tmp/hsm-cwd-XXXXXX";
  assert(mkdtemp(tmp));
  const fs::path root(tmp);
  fs::create_directories(root/"usr/share");
  fs::create_directories(root/"System/Volumes/Data/Users/test/inner");
  fs::create_directories(root/"other");
  std::ofstream(root/"usr/share/firmlinks") << "/Users\tUsers\n";
  std::ofstream(root/"other/doc") << "hello";
  fs::create_symlink("/Users/test", root/"alias");
  path::set_root(tmp);
  path::configure_macos_firmlinks();
  auto mem = reinterpret_cast<uint64_t>(mmap(reinterpret_cast<void*>(vm::kGuestLo),
      8192, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0));
  assert(vm::range_in_guest(mem, 8192) && !mprotect(gp<void>(mem+4096), 4096, PROT_NONE));
  auto change = [&](int n, const char* name) {
    strcpy(gp<char>(mem), name);
    return change_directory(n, mem).err;
  };
  auto expect = [&](const char* relative, const fs::path& want, const char* base = nullptr) {
    char actual[path::kMax];
    assert(!path::resolve(relative, true, actual, nullptr, base));
    assert(fs::path(actual) == root/want);
  };
  const int dir = open((root/"other").c_str(), O_DIRECTORY|O_RDONLY);
  const int file = openat(dir, "doc", O_RDONLY);
  assert(dir >= 0 && file >= 0);
  assert(!change(B_chdir, "/usr"));
  assert(!change(B___pthread_chdir, "/alias"));
  expect("inner", "System/Volumes/Data/Users/test/inner");
  expect("doc", "other/doc", "/other");
  expect("/usr/share", "usr/share");
  std::thread sibling([&] {
    expect("share", "usr/share");
    assert(!change_directory(B___pthread_fchdir, dir).err);
    expect("doc", "other/doc");
    assert(!change_directory(B_fchdir, dir).err);
    assert(!change(B___pthread_chdir, "/usr"));
    path::clear_thread_cwd();  // dispatch worker returned
    expect("doc", "other/doc");
  });
  sibling.join();
  assert(!change(B___pthread_chdir, "inner"));
  assert(change_directory(B___pthread_fchdir, file).err == darwin::ENOTDIR_);
  assert(change_directory(B___pthread_fchdir, -2).err == darwin::EBADF_);
  assert(change_directory(B_fchdir, -1).err == darwin::EBADF_);
  assert(change(B___pthread_chdir, "absent") == darwin::ENOENT_);
  assert(change_directory(B___pthread_chdir, 0).err == darwin::EFAULT_);
  memset(gp<void>(mem), 'x', 4096);
  assert(change_directory(B___pthread_chdir, mem).err == darwin::ENAMETOOLONG_);
  assert(change_directory(B___pthread_chdir, mem+4094).err == darwin::EFAULT_);
  expect("x", "System/Volumes/Data/Users/test/inner/x");
  assert(path::fork_with_cwd([]() -> pid_t { errno = EAGAIN; return -1; }) == -1 && errno == EAGAIN);
  pid_t child = path::fork_with_cwd(::fork);
  assert(child >= 0);
  if (!child) {
    path::clear_thread_cwd();
    expect("x", "System/Volumes/Data/Users/test/inner/x");
    assert(!path::chdir("/usr"));
    expect("share", "usr/share");
    _exit(0);
  }
  int status = 0;
  assert(waitpid(child, &status, 0) == child && status == 0);
  expect("x", "System/Volumes/Data/Users/test/inner/x");
  assert(!change_directory(B___pthread_fchdir, 0xffffffffu).err);
  expect("doc", "other/doc");
  strcpy(gp<char>(mem+4091), "/usr");
  assert(!change_directory(B___pthread_chdir, mem+4091).err);
  path::adopt_exec_cwd();
  std::thread after([&] { expect("share", "usr/share"); });
  after.join();
  assert(!change_directory(B_fchdir, dir).err);
  expect("doc", "other/doc");
  close(dir);
  close(file);
  munmap(gp<void>(mem), 8192);
  fs::remove_all(root);
  puts("PASS Darwin thread cwd: dirfd, firmlink, sibling, reset, bad pointers, fork and exec");
}
