// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <string>
#include <strings.h>

namespace mine::icons {
// The system volume delegates /.VolumeIcon.icns to Data through a guest
// symlink. On a directory import the Data template has no default artwork.
// Use the installed guest's own icon once, before Finder starts. Never
// overwrite a custom icon or recreate one the user subsequently removed.
inline int seed_volume_icon(const std::string& root) {
  constexpr int directory = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
  constexpr int file = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK;
  constexpr char name[] = ".VolumeIcon.icns";
  constexpr char target[] = "System/Volumes/Data/.VolumeIcon.icns";
  constexpr char marker[] = "user.mine.volume-icon-v1";
  struct Fd {
    int fd;
    explicit Fd(int value) : fd(value) {}
    ~Fd() { if (fd >= 0) close(fd); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    bool enter(const char* path) {
      int next = openat(fd, path, directory);
      if (next < 0) return false;
      close(fd);
      fd = next;
      return true;
    }
  };
  Fd base(open(root.c_str(), directory));
  if (base.fd < 0) return -1;
  Fd link(openat(base.fd, name, file));
  struct stat st{};
  char value[sizeof target];
  if (link.fd < 0 || fstat(link.fd, &st) || !S_ISREG(st.st_mode) || st.st_size ||
      fgetxattr(link.fd, "user.hsl.symlink-target.v1", value, sizeof value) != sizeof target - 1 ||
      memcmp(value, target, sizeof target - 1)) return 0;
  Fd data(openat(base.fd, "System", directory));
  if (data.fd < 0 || !data.enter("Volumes") || !data.enter("Data")) return -1;
  if (fgetxattr(data.fd, marker, nullptr, 0) >= 0) return 0;
  if (errno != ENODATA) return -1;
  auto finish = [&](int result) {
    if (fsetxattr(data.fd, marker, "1", 1, XATTR_CREATE) && errno != EEXIST) return -1;
    return result;
  };
  // A case-sensitive host can hold other spellings of the same guest name.
  int scan = openat(data.fd, ".", directory);
  if (scan < 0) return -1;
  DIR* dir = fdopendir(scan);
  if (!dir) { close(scan); return -1; }
  for (;;) {
    errno = 0;
    const auto* item = readdir(dir);
    if (!item) {
      const int error = errno;
      closedir(dir);
      if (error) return -1;
      break;
    }
    if (!strcasecmp(item->d_name, name)) { closedir(dir); return finish(0); }
  }
  for (auto part : {"System", "Library", "Extensions", "IOStorageFamily.kext", "Contents", "Resources"})
    if (!base.enter(part)) return -1;
  Fd src(openat(base.fd, "Internal.icns", file));
  uint8_t head[8];
  if (src.fd < 0 || fstat(src.fd, &st) || !S_ISREG(st.st_mode) ||
      st.st_size < 16 || st.st_size > (8 << 20) ||
      pread(src.fd, head, sizeof head, 0) != sizeof head || memcmp(head, "icns", 4) ||
      ((uint32_t(head[4]) << 24) | (uint32_t(head[5]) << 16) |
       (uint32_t(head[6]) << 8) | head[7]) != uint32_t(st.st_size)) return -1;

  constexpr char pending[] = ".mine-volume-icon-v1.tmp";
  Fd dest(openat(data.fd, pending, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644));
  if (dest.fd < 0) return -1;
  auto copy = [&] {
    char buf[16384];
    for (off_t left = st.st_size; left > 0;) {
      const ssize_t n = read(src.fd, buf, sizeof buf);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0 || n > left) return false;
      for (ssize_t done = 0; done < n;) {
        const ssize_t written = write(dest.fd, buf + done, n - done);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        done += written;
      }
      left -= n;
    }
    return fsync(dest.fd) == 0;
  };
  if (!copy() || syscall(SYS_renameat2, data.fd, pending, data.fd, name, 1 /* NOREPLACE */)) {
    unlinkat(data.fd, pending, 0);
    return -1;
  }
  return finish(1);
}

// The previous GPU path cached empty glyphs as successfully rendered icons.
// Run under the desktop boot lock, before launchd opens any of these indexes.
// Mark the folders tree even on a fresh volume, so the next boot keeps the
// newly populated index. Never modify the shared artwork store.
inline int upgrade_indexes(const std::string& volume) {
  constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
  int folders = open(volume.c_str(), flags);
  for (const char* part : {"private", "var", "folders"}) {
    if (folders < 0) return -1;
    int next = openat(folders, part, flags);
    close(folders);
    folders = next;
  }
  if (folders < 0) return -1;
  constexpr char marker[] = "user.mine.icon-render-v1";
  if (fgetxattr(folders, marker, nullptr, 0) >= 0) {
    close(folders);
    return 0;
  }
  struct stat root{};
  if (errno != ENODATA || fstat(folders, &root)) {
    close(folders);
    return -1;
  }
  bool ok = true;
  int changed = 0;
  auto visit = [&](int parent, size_t length, auto child) {
    int scan = openat(parent, ".", flags);
    DIR* dir = scan < 0 ? nullptr : fdopendir(scan);
    if (!dir) {
      if (scan >= 0) close(scan);
      ok = false;
      return;
    }
    for (;;) {
      errno = 0;
      auto* entry = readdir(dir);
      if (!entry) {
        if (errno) ok = false;
        break;
      }
      const char* name = entry->d_name;
      if (strlen(name) != length || !strcmp(name, "zz") ||
          strspn(name, "0123456789abcdefghijklmnopqrstuvwxyz_") != length) continue;
      int fd = openat(parent, name, flags);
      if (fd >= 0) {
        child(fd);
        close(fd);
      } else if (errno != ENOTDIR && errno != ELOOP && errno != ENOENT) ok = false;
    }
    closedir(dir);
  };
  visit(folders, 2, [&](int bucket) {
    visit(bucket, 30, [&](int user) {
      int cache = openat(user, "C", flags);
      if (cache < 0) {
        if (errno != ENOENT && errno != ENOTDIR && errno != ELOOP) ok = false;
        return;
      }
      int fd = openat(cache, "com.apple.iconservices", flags);
      if (fd < 0 && errno != ENOENT && errno != ENOTDIR && errno != ELOOP) ok = false;
      close(cache);
      if (fd < 0) return;
      struct stat st{};
      constexpr char index[] = "store.index", saved[] = ".mine-pre-render-v1.index";
      if (fstatat(fd, index, &st, AT_SYMLINK_NOFOLLOW)) {
        if (errno != ENOENT) ok = false;
      } else if (S_ISREG(st.st_mode) && st.st_dev == root.st_dev && st.st_nlink == 1) {
        // NOREPLACE makes an interrupted upgrade idempotent even if the
        // service has already populated a new index before the next boot.
        if (!syscall(SYS_renameat2, fd, index, fd, saved, 1 /* NOREPLACE */)) ++changed;
        else if (errno != EEXIST) ok = false;
      }
      close(fd);
    });
  });
  if (ok && fsetxattr(folders, marker, "1", 1, XATTR_CREATE) && errno != EEXIST) ok = false;
  close(folders);
  return ok ? changed : -1;
}

// QA only, under the boot lock with the test Data volume already selected.
// Save one named index, or exchange two known indexes for an A/B test.
// Never truncate the index, touch the shared artwork store or follow links.
inline bool switch_index(const std::string& volume, const std::string& bucket,
                         const std::string& key, ino_t data, ino_t active, ino_t saved) {
  constexpr char alphabet[] = "0123456789abcdefghijklmnopqrstuvwxyz_";
  if (!data || !active || active == saved || bucket.size() != 2 || key.size() != 30 ||
      bucket.find_first_not_of(alphabet) != std::string::npos ||
      key.find_first_not_of(alphabet) != std::string::npos) return false;
  constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
  int fd = open(volume.c_str(), flags);
  if (fd < 0) return false;
  struct stat root{};
  if (fstat(fd, &root) || root.st_ino != data) {
    close(fd);
    return false;
  }
  for (const char* part : {"private", "var", "folders", bucket.c_str(), key.c_str(),
                           "C", "com.apple.iconservices"}) {
    const int next = openat(fd, part, flags);
    close(fd);
    if (next < 0) return false;
    fd = next;
  }
  auto known = [&](const char* name, ino_t ino) {
    struct stat st{};
    return !fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) && S_ISREG(st.st_mode) &&
           st.st_dev == root.st_dev && st.st_ino == ino && st.st_nlink == 1;
  };
  constexpr char index[] = "store.index", backup[] = ".mine-saved.index";
  const bool ok = known(index, active) && (!saved || known(backup, saved)) &&
      !syscall(SYS_renameat2, fd, index, fd, backup, saved ? 2 /* EXCHANGE */ : 1 /* NOREPLACE */);
  close(fd);
  return ok;
}
}  // namespace mine::icons
