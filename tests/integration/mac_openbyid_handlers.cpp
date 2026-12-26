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
  close(opened.v0);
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
