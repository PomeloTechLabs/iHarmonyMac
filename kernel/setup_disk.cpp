// SPDX-License-Identifier: GPL-3.0-or-later
#include "setup_disk.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "log.h"
#include "path.h"
#include "proc.h"
#include "shm.h"

namespace idroid::setup_disk {
namespace {
struct Media {
  shm::Lock lock;
  std::atomic<uint32_t> block;
  std::atomic<bool> published;
  char instance[16];
  bool retired;
  dev_t dev;
  ino_t inode;
};
Media* media;
int backing = -1;

bool valid_backing() {
  struct stat st{};
  return backing >= 0 && !fstat(backing, &st) && is_image(st);
}
}

void init() {
#if defined(__OHOS__) && !defined(NDEBUG)
  // The descriptor must exist before the first Darwin fork. Neither the
  // media nor its registry entries are published until a valid attachment.
  if (access((std::string(path::root()) + "/../macos-setup-ramdisk").c_str(), F_OK)) return;
  int fd = syscall(SYS_memfd_create, "mine-setup-disk", 1 /* CLOEXEC */);
  struct stat st{};
  int failure = fd < 0 ? 1 : ftruncate(fd, capacity) ? 2 : fstat(fd, &st) ? 3 : 0;
  if (!failure) {
    char link[64];
    snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
    const int check = open(link, O_RDWR | O_CLOEXEC);
    if (check < 0) failure = 4;
    else close(check);
  }
  if (failure) {
    ILOG(kLoad, "macOS setup disk memfd stage %d error %d", failure, errno);
    if (fd >= 0) close(fd);
    // Some HarmonyOS profiles do not permit stat or reopen on memfds.
    // Use an unlinked, sparse, app-private file. Never reuse an old path.
    const auto tmp = std::string(path::root()) + "/../macos-session/volatile-setup.img";
    fd = open(tmp.c_str(), O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC | O_RDWR, 0600);
    if (fd < 0) { ILOG(kLoad, "macOS setup disk scratch error %d", errno); return; }
    if (unlink(tmp.c_str()) || ftruncate(fd, capacity) || fstat(fd, &st)) {
      ILOG(kLoad, "macOS setup disk scratch size error %d", errno);
      close(fd);
      return;
    }
  }
  backing = fcntl(fd, F_DUPFD_CLOEXEC, 512);
  if (backing < 0) {
    ILOG(kLoad, "macOS setup disk descriptor error %d", errno);
    close(fd);
    return;
  }
  close(fd);
  media = shm::make<Media>();
  media->dev = st.st_dev;
  media->inode = st.st_ino;
  ILOG(kLoad, "macOS setup disk reserved %s", failure ? "private sparse" : "memory");
#endif
}

bool enabled() { return media != nullptr; }
bool active() { return media && media->block.load() != 0; }
bool online() { return media && media->published.load(); }
bool reserved(int fd) { return fd >= 0 && fd == backing; }
bool is_image(const struct stat& st) {
  return media && st.st_dev == media->dev && st.st_ino == media->inode;
}
uint32_t block_size() { return media ? media->block.load() : 0; }
std::string instance() {
  return active() ? std::string(media->instance, sizeof media->instance) : std::string{};
}

int open_image(int flags) {
  if (!media) { errno = ENXIO; return -1; }
  if (proc::cred().euid != 0) { errno = EACCES; return -1; }
  shm::Hold guard(media->lock);
  if (!online() || !valid_backing()) { errno = ENXIO; return -1; }
  // Reopen to give each caller its own seek position and access mode.
  char link[64];
  snprintf(link, sizeof link, "/proc/self/fd/%d", backing);
  return open(link, (flags & O_ACCMODE) | O_CLOEXEC);
}

int attach(const std::string& request, uint32_t& created, bool wait_for_driver) {
  created = 0;
  if (!media || request.size() != 2112) return EINVAL;
  uint32_t version, block;
  uint64_t count;
  memcpy(&version, request.data(), 4);
  memcpy(&count, request.data() + 8, 8);
  memcpy(&block, request.data() + 16, 4);
  ILOG(kLoad, "macOS setup disk attach ABI %u blocks %llu size %u",
       version, (unsigned long long)count, block);
  if (version != 11 || (block != 512 && block != 4096) || count != capacity / block)
    return ENOTSUP;
  if (proc::cred().euid != 0) return EPERM;
  shm::Hold guard(media->lock);
  if (!valid_backing()) return ENXIO;
  // The controller can reconnect after launching diskimagesiod. Never
  // resolve another attachment to the contents of a live drive.
  if (media->retired) return EBUSY;
  const char* uuid = request.data() + 40;
  if (active()) {
    const bool same = memcmp(media->instance, uuid, sizeof media->instance) == 0;
    ILOG(kLoad, "macOS setup disk duplicate same-instance %d", same);
    const char zero[16] = {};
    return same && memcmp(uuid, zero, sizeof zero) && block_size() == block ? 0 : EBUSY;
  }
  memcpy(media->instance, uuid, sizeof media->instance);
  media->block.store(block);
  media->published.store(!wait_for_driver);
  created = 1;
  return 0;
}

// Only the isolated 26B131 RAM driver uses this handshake. The root
// controller owns the geometry and backing. The worker never supplies a
// path or a file descriptor. Check the shared backing again at publication.
int start_driver(const std::string& request) {
  if (!media || request.size() != 1088) return EINVAL;
  if (proc::cred().euid != 271) return EPERM;
  shm::Hold guard(media->lock);
  struct stat st{};
  if (media->retired || !active() || backing < 0 || fstat(backing, &st) ||
      !is_image(st) || !S_ISREG(st.st_mode) || st.st_size != static_cast<off_t>(capacity))
    return ENXIO;
  if (online()) return EBUSY;
  media->published.store(true);
  return 0;
}

int eject() {
  if (!media || proc::cred().euid != 0) return EPERM;
  shm::Hold guard(media->lock);
  if (!active() || !valid_backing()) return ENXIO;
  // Don't recycle this inode while old file descriptions may still exist.
  if (fallocate(backing, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, capacity)) return errno;
  media->retired = true;
  media->published.store(false);
  media->block.store(0);
  ILOG(kLoad, "macOS setup disk ejected");
  return 0;
}
}  // namespace idroid::setup_disk
