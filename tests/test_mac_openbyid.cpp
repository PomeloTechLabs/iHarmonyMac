// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_openbyid.h"
#include <cassert>
#include <cstdlib>
#include <string>

namespace d = idroid::darwin;
namespace byid = idroid::mac_openbyid;

int main() {
  char temp[] = "/tmp/ihmac-byid-XXXXXX";
  assert(mkdtemp(temp));
  const std::string root(temp), dir = root + "/dir", doc = dir + "/doc", old = dir + "/old";
  const std::string alias = root + "/alias", fifo = dir + "/fifo", link = dir + "/link";
  assert(!mkdir(dir.c_str(), 0700));
  auto make = [](const std::string& name) {
    int fd = open(name.c_str(), O_CREAT | O_WRONLY | O_EXCL, 0600);
    struct stat st{};
    assert(fd >= 0 && write(fd, "keep", 4) == 4 && !fstat(fd, &st) && !close(fd));
    return uint64_t(st.st_ino);
  };
  const auto ino = make(doc);
  struct stat folder{};
  assert(!stat(dir.c_str(), &folder));
  static constexpr int device = 0x1000006;
  bool deny_parent = false, deny_leaf = false, virtual_link = false, rename_midway = false;
  auto attrs = [&](int, struct stat& st) {
    st.st_uid = 501;
    st.st_gid = 20;
    if (deny_parent && S_ISDIR(st.st_mode)) st.st_mode &= ~S_IXUSR;
    if (deny_leaf && S_ISREG(st.st_mode)) st.st_mode &= ~S_IRUSR;
    if (virtual_link && S_ISREG(st.st_mode)) st.st_mode = S_IFLNK;
    if (rename_midway && S_ISREG(st.st_mode)) {
      assert(!rename(doc.c_str(), old.c_str()));
      rename_midway = false;
    }
  };
  auto volume = [&](const char* actual, uint64_t* id) {
    if (id && root == actual) *id = 2;
    return device;
  };
  auto get = [&](const std::string& name, uint64_t id, int flags = 0, int dev = device) {
    return byid::open_checked(temp, name.c_str(), flags, dev, id, 501, 20, attrs, volume);
  };
  // iDroid tests/guest/bigdir.c exercises revisiond's root request with this exact combination.
  int fd = get(root, 2, d::O_EVTONLY_ | d::O_NOFOLLOW_ | d::O_NONBLOCK_);
  struct stat st{};
  assert(fd >= 0 && !fstat(fd, &st) && S_ISDIR(st.st_mode) && (fcntl(fd, F_GETFL) & O_NONBLOCK));
  assert(!close(fd));
  assert(get(dir, 2) < 0 && get(doc, 2) < 0 && get(dir, 1) < 0);
  fd = get(dir, folder.st_ino, d::O_DIRECTORY_);
  assert(fd >= 0 && !close(fd));
  fd = get(doc, ino, d::O_CLOEXEC_);
  assert(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
  char data[4];
  assert(read(fd, data, sizeof data) == 4 && !memcmp(data, "keep", 4));
  assert(write(fd, "x", 1) < 0 && errno == EBADF);
  assert(!fstat(fd, &st) && st.st_ino == ino && !close(fd));
  assert(get(doc, ino, d::O_DIRECTORY_) == -ENOTDIR);
  assert(get(doc, ino, 0, device + 1) == -ENOENT);
  assert(get(doc, ino + 1) == -ENOENT);
  for (int flags : {int(d::O_CREAT_), int(d::O_TRUNC_), int(d::O_WRONLY_), int(d::O_APPEND_),
                    d::O_TRUNC_ | d::O_RDWR_, d::O_CREAT_ | d::O_EXCL_})
    assert(get(doc, ino, flags) == -EROFS);
  assert(get(old, ino, d::O_CREAT_) == -EROFS && access(old.c_str(), F_OK) != 0);
  fd = get(doc, ino, d::O_SYMLINK_ | d::O_CLOEXEC_);
  assert(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
  assert(read(fd, data, 4) == 4 && !memcmp(data, "keep", 4) && !close(fd));
  assert(get(doc, ino, d::O_SYMLINK_ | d::O_TRUNC_) == -EROFS);
  assert(get(doc, ino, d::O_EXLOCK_) == -ENOTSUP);
  assert(get(doc, ino, d::O_ACCMODE_) == -EINVAL);
  assert(!symlink(dir.c_str(), alias.c_str()) && !symlink(doc.c_str(), link.c_str()));
  assert(get(alias + "/doc", ino) < 0 && get(link, ino) < 0);
  assert(!lstat(link.c_str(), &st) && get(link, st.st_ino, d::O_SYMLINK_) == -ENOENT);
  assert(get(root + "/../dir/doc", ino) < 0 && get(root + "-other/doc", ino) < 0);
  assert(!mkfifo(fifo.c_str(), 0600) && !lstat(fifo.c_str(), &st));
  assert(get(fifo, st.st_ino) == -ENOENT);
  assert(get(fifo, st.st_ino, d::O_SYMLINK_) == -ENOENT);
  deny_parent = true;
  assert(get(doc, ino) == -EACCES);
  deny_parent = false;
  deny_leaf = true;
  assert(get(doc, ino) == -EACCES);
  assert(get(doc, ino, d::O_SYMLINK_) == -EACCES);
  deny_leaf = false;
  virtual_link = true;
  assert(get(doc, ino) == -ENOENT);
  assert(get(doc, ino, d::O_SYMLINK_) == -ENOENT);
  virtual_link = false;
  rename_midway = true;
  assert(get(doc, ino) == -ENOENT && !rename_midway);
  const auto replacement = make(doc);
  assert(replacement != ino && get(doc, ino) == -ENOENT);
  assert(!stat(doc.c_str(), &st) && st.st_size == 4);
  assert(!stat(old.c_str(), &st) && st.st_size == 4);
  assert(!unlink(alias.c_str()) && !unlink(link.c_str()) && !unlink(fifo.c_str()));
  assert(!unlink(doc.c_str()) && !unlink(old.c_str()) && !rmdir(dir.c_str()) && !rmdir(temp));
}
