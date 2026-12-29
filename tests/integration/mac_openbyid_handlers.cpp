// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_file_fixture.h"
#include <sys/xattr.h>

namespace idroid {
namespace setup_disk { bool reserved(int fd) { return fd == 912; } }
namespace loader { bool cache_descriptor(int fd) { return fd == 913; } }
namespace memobj { bool prepare_write(uint64_t,uint64_t) { return false; } }
namespace trap {
Sys test_node(int,const uint64_t*);
Sys test_fd_attributes(const uint64_t*);
Sys test_creation_mask(int,const uint64_t*);
}
}

static void extended_files(uint64_t base,const std::filesystem::path& data) {
  using namespace idroid;
  using namespace idroid::trap;
  using namespace idroid::gen;
  namespace d=darwin;
  namespace fs=std::filesystem;
  static_assert(B_open_extended==277 && B_umask_extended==278 && B_fchmod_extended==283 &&
                B_mkfifo_extended==291 && B_mkdir_extended==292 && B_mkfifoat==553);
  auto& cr=proc::cred();
  const auto old=cr;
  cr.euid=501;
  cr.egid=20;
  uint64_t mask[]{0077,0};
  const auto prior=test_creation_mask(B_umask_extended,mask);
  assert(!prior.err);
  mask[0]=0022;
  mask[1]=base;
  assert(test_creation_mask(B_umask_extended,mask).err==d::ENOTSUP_);
  mask[1]=0;
  assert(test_creation_mask(B_umask,mask).v0==0077);
  auto* path=gp<char>(base+128);
  const auto dir=data/"Users/mine-test/copy";
  strcpy(path,"/Users/mine-test/copy");
  auto* sec=gp<uint32_t>(base+512);
  memset(sec,0,68);
  uint64_t mk[]{uintptr_t(path),12,34,0555,uintptr_t(sec)};
  assert(test_node(B_mkdir_extended,mk).err==d::EINVAL_);
  sec[0]=0x012cc16d;
  sec[9]=129;
  assert(test_node(B_mkdir_extended,mk).err==d::EINVAL_);
  sec[9]=1;
  assert(test_node(B_mkdir_extended,mk).err==d::ENOTSUP_);
  memcpy(gp<void>(base+4096-44),sec,44);
  mk[4]=base+4096-44;
  assert(test_node(B_mkdir_extended,mk).err==d::EFAULT_);
  mk[4]=base+4096;
  assert(test_node(B_mkdir_extended,mk).err==d::EFAULT_ && !fs::exists(dir));
  mk[4]=uintptr_t(sec);
  sec[9]=UINT32_MAX;
  assert(!test_node(B_mkdir_extended,mk).err && fs::is_directory(dir));
  assert(test_node(B_mkdir_extended,mk).err==d::EEXIST_);
  struct stat info{};
  assert(!stat(dir.c_str(),&info));
  d::apply_guest_mode(info,dir.c_str(),-1);
  assert((info.st_mode&07777)==0555 && info.st_uid==501 && info.st_gid==20);
  const int dirfd=open(dir.c_str(),O_RDONLY|O_DIRECTORY);
  assert(dirfd>=0);
  uint64_t change[]{uint64_t(dirfd),UINT32_MAX,UINT32_MAX,0755,0};
  assert(!test_fd_attributes(change).err);
  strcpy(path,"/Users/mine-test/copy/target");
  uint64_t op[]{uintptr_t(path),d::O_CREAT_|d::O_EXCL_|d::O_CLOEXEC_|d::O_RDWR_,5,9,0400,uintptr_t(sec)};
  sec[9]=1;
  assert(open_extended(op).err==d::ENOTSUP_ && !fs::exists(dir/"target"));
  sec[9]=0;
  const auto created=open_extended(op);
  assert(!created.err);
  const int fd=int(created.v0);
  assert(fcntl(fd,F_GETFD)==FD_CLOEXEC && !fstat(fd,&info));
  d::apply_guest_mode(info,nullptr,fd);
  assert((info.st_mode&07777)==0400 && info.st_uid==501 && info.st_gid==20);
  change[0]=fd;
  change[1]=502;
  change[3]=0644;
  assert(test_fd_attributes(change).err==d::EPERM_);
  assert(!fstat(fd,&info));
  d::apply_guest_mode(info,nullptr,fd);
  assert((info.st_mode&07777)==0400 && info.st_uid==501);
  change[1]=UINT32_MAX;
  change[2]=99;
  assert(test_fd_attributes(change).err==d::EPERM_);
  cr.euid=0;
  assert(!test_fd_attributes(change).err);
  assert(!fstat(fd,&info));
  d::apply_guest_mode(info,nullptr,fd);
  assert(info.st_gid==99 && info.st_uid==501 && (info.st_mode&07777)==0644);
  cr.euid=501;
  change[2]=20;
  assert(!test_fd_attributes(change).err);
  change[0]=913;
  assert(test_fd_attributes(change).err==d::EBADF_);
  strcpy(path,"/usr/immutable");
  assert(test_node(B_mkdir_extended,mk).err==d::EROFS_);
  assert(test_node(B_mkfifo_extended,mk).err==d::EROFS_);
  assert(open_extended(op).err==d::EROFS_);
  const int root=open((fs::path(idroid::path::root())/"usr").c_str(),O_DIRECTORY|O_RDONLY);
  assert(root>=0);
  change[0]=root;
  assert(test_fd_attributes(change).err==d::EROFS_);
  assert(!close(root));
  strcpy(path,"/dev/test-fifo");
  assert(test_node(B_mkfifo_extended,mk).err==d::EROFS_);
  strcpy(path,"/Users/mine-test/copy/target");
  op[1]=d::O_CREAT_|d::O_RDONLY_;
  op[4]=0000;
  const auto existing=open_extended(op);
  assert(!existing.err && !close(int(existing.v0)) && !fstat(fd,&info));
  d::apply_guest_mode(info,nullptr,fd);
  assert((info.st_mode&07777)==0644);
  strcpy(path,"/Users/mine-test/copy/pipe");
  mk[3]=0600;
  assert(!test_node(B_mkfifo_extended,mk).err && fs::is_fifo(dir/"pipe"));
  strcpy(path,"second-pipe");
  uint64_t at[]{uint64_t(fd),uintptr_t(path),0600};
  assert(test_node(B_mkfifoat,at).err==d::ENOTDIR_);
  at[0]=913;
  assert(test_node(B_mkfifoat,at).err==d::EBADF_);
  at[0]=dirfd;
  assert(!test_node(B_mkfifoat,at).err && fs::is_fifo(dir/"second-pipe"));
  strcpy(path,"nested");
  at[2]=0755;
  assert(!test_node(B_mkdirat,at).err && fs::is_directory(dir/"nested"));
  op[0]=mk[0]=base+4096;
  assert(open_extended(op).err==d::EFAULT_ && test_node(B_mkdir_extended,mk).err==d::EFAULT_);
  assert(!close(dirfd) && macpipe::on_exec()==1 && fcntl(fd,F_GETFD)<0 && errno==EBADF);
  cr=old;
  umask(mode_t(prior.v0));
  fs::remove_all(dir);
  puts("PASS extended files 277 278 283 291 292 553, Data firmlink, owner, masks, protected volumes, ACL refusal and FIFO");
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
  assert(base != UINT64_MAX);
  if (!vm::range_in_guest(base, 8192)) {
    vm::g_heap_start = base;
    vm::g_heap_end = base + 8192;
  }
  assert(vm::range_in_guest(base, 8192));
  assert(!mprotect(gp<void>(base+4096), 4096, PROT_NONE));
  extended_files(base,data);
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
  {
    a[2] = darwin::O_SYMLINK_ | darwin::O_CLOEXEC_;
    const auto file = open_by_id(a);
    assert(!file.err && read(file.v0, content, 7) == 7 && !memcmp(content, "read me", 7));
    assert(!fstat(file.v0, &st) && st.st_ino == ino);
    const auto file_id = ino;
    assert(!stat(doc.parent_path().c_str(), &st));
    ino = st.st_ino;
    assert(volume_dev(doc.parent_path().c_str(), ino, nullptr) == ids[0]);
    const auto folder = open_by_id(a);
    strcpy(gp<char>(base+24), "/Users/mine-test");
    const auto direct = do_open(darwin::AT_FDCWD_, base+24, a[2], 0);
    for (auto descriptor : {folder, direct}) {
      assert(!descriptor.err && fcntl(descriptor.v0, F_GETFD) == FD_CLOEXEC);
      assert(!fstat(descriptor.v0, &st) && st.st_ino == ino && S_ISDIR(st.st_mode));
      char entries[1024];
      const auto bytes = syscall(SYS_getdents64, descriptor.v0, entries, sizeof entries);
      assert(bytes > 0 && memmem(entries, bytes, "test.txt", sizeof "test.txt"));
    }
    assert(macpipe::on_exec() == 3 && !macpipe::on_exec());
    for (auto fd : {file.v0, folder.v0, direct.v0}) assert(fcntl(fd, F_GETFD) < 0 && errno == EBADF);
    ino = file_id;
    assert(!symlink("test.txt", (doc.parent_path()/"shortcut").c_str()));
    strcpy(gp<char>(base+24), "/Users/mine-test/shortcut");
    const auto link = do_open(darwin::AT_FDCWD_, base+24, darwin::O_SYMLINK_, 0);
    assert(!link.err && !fstat(link.v0, &st) && S_ISLNK(st.st_mode));
    assert(read(link.v0, content, 7) < 0 && errno == EBADF);
    const auto out = base + 128;
    auto check = [&](int fd) {
      struct stat metadata{};
      assert(!fstat(fd, &metadata));
      path::link_stat(fd, &metadata);
      assert(S_ISLNK(metadata.st_mode) && metadata.st_size == 8);
      memset(gp<char>(out), '!', 20);
      const auto part = descriptor_readlink(fd, out, 4);
      assert(!part.err && part.v0 == 4 && !memcmp(gp<char>(out), "test!", 5));
      const auto all = descriptor_readlink(fd, out, SIZE_MAX);
      assert(!all.err && all.v0 == 8 && !memcmp(gp<char>(out), "test.txt!", 9));
      assert(descriptor_readlink(fd, out, 0).err == darwin::EINVAL_);
      assert(descriptor_readlink(fd, base+4096, 1).err == darwin::EFAULT_);
      assert(descriptor_readlink(fd, UINT64_MAX-1, 3).err == darwin::EFAULT_);
    };
    const auto shortcut = doc.parent_path()/"shortcut";
    check(link.v0);
    fs::remove(shortcut);
    std::ofstream(shortcut) << "marker content";
    check(link.v0);
    assert(!close(link.v0));
    assert(descriptor_readlink(opened.v0,out,5).err==darwin::EINVAL_);
    for (int fd : {-1,912,913}) assert(descriptor_readlink(fd,out,5).err==darwin::EBADF_);
#if defined(MINE_TEST_VIRTUAL_LINKS)
    assert(!setxattr(shortcut.c_str(), path::kLinkAttribute, "test.txt", 8, 0));
    const auto marker = do_open(darwin::AT_FDCWD_,base+24,darwin::O_SYMLINK_,0);
    assert(!marker.err && (fcntl(marker.v0, F_GETFL) & O_PATH));
    check(marker.v0);
    fs::remove(shortcut);
    assert(!symlink("different",shortcut.c_str()));
    check(marker.v0);
    assert(read(marker.v0,content,7)<0 && errno==EBADF && !close(marker.v0));
    puts("PASS BSD 551 native and Harmony link descriptors, replacement, unlink, truncation, reserved fd and bad outputs");
#endif
    puts("PASS O_SYMLINK open and openbyid, file reads, two directory listings, symlink isolation and 3 exec closes");
  }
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
  vm::g_heap_start = vm::g_heap_end = 0;
  fs::remove_all(root);
  puts("openbyid_np: System/Data roots, private cache, stale ID, bad fsid, bad pointers and write refusal passed");
}
