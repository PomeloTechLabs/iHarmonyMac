// SPDX-License-Identifier: GPL-3.0-or-later

#include "system_jobs.h"

#include <fcntl.h>
#include <unistd.h>

#if defined(__OHOS__)
#include <CryptoArchitectureKit/crypto_architecture_kit.h>
#include <sys/stat.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "log.h"
#include "path.h"
#endif

namespace idroid::system_jobs {

#if defined(__OHOS__)
namespace {

struct Job {
  const char* path;
  std::string_view sha256;
  int fd = -1;
  dev_t device = 0;
  ino_t inode = 0;
};

// Original, unmodified launchd manifests extracted from Apple restore 26B131.
Job jobs[] = {
    {"/System/Library/LaunchDaemons/com.apple.WindowServer.plist",
     "4cc2d674019a2cd7a259dce01fe1aae877ca7aadd7578fce75cf9caf766c4517"},
    {"/System/Library/LaunchDaemons/com.apple.notifyd.plist",
     "627b24feb59a493a50f488bc62ec9e878c333757d4ddb7786a977650ed9b1a05"},
    {"/System/Library/LaunchDaemons/com.apple.loginwindow.plist",
     "961147dabf501201582b19c3e1da63f111595c3f9c67a05dd88fdb50f3037c00"},
};
bool have_jobs = false;

bool verify(uint8_t* data, size_t size, std::string_view expected) {
  OH_CryptoDigest* digest = nullptr;
  if (OH_CryptoDigest_Create("SHA256", &digest) != CRYPTO_SUCCESS) return false;
  Crypto_DataBlob input{data, size}, output{};
  const bool okay = OH_CryptoDigest_Update(digest, &input) == CRYPTO_SUCCESS &&
                    OH_CryptoDigest_Final(digest, &output) == CRYPTO_SUCCESS &&
                    output.len == 32;
  char hex[65] = {};
  if (okay) {
    for (size_t i = 0; i < output.len; ++i) snprintf(hex + 2 * i, 3, "%02x", output.data[i]);
  }
  OH_Crypto_FreeDataBlob(&output);
  OH_DigestCrypto_Destroy(digest);
  return okay && hex == expected;
}

void load(Job& job, const char* scratch) {
  char host[path::kMax];
  if (path::resolve(job.path, true, host) != 0) return;
  int source = open(host, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (source < 0) return;
  struct stat info{};
  uint8_t data[8192];
  bool valid = fstat(source, &info) == 0 && S_ISREG(info.st_mode) &&
               info.st_size > 0 && info.st_size <= static_cast<off_t>(sizeof(data)) &&
               pread(source, data, info.st_size, 0) == info.st_size &&
               verify(data, info.st_size, job.sha256);
  close(source);
  if (!valid) {
    ILOG(kMissing, "macOS system job digest mismatch: %s", job.path);
    return;
  }

  // The guest has no path for the backing inode. Only an O_RDONLY descriptor
  // survives import, so neither writes nor shared writable mappings are possible.
  char backing[path::kMax + 64];
  int length = snprintf(backing, sizeof(backing), "%s/.system-job-XXXXXX", scratch);
  if (length < 0 || static_cast<size_t>(length) >= sizeof(backing)) return;
  int writer = mkostemp(backing, O_CLOEXEC);
  if (writer < 0) {
    ILOG(kMissing, "macOS system job backing file failed: %s", strerror(errno));
    return;
  }
  int fd = write(writer, data, info.st_size) == info.st_size
               ? open(backing, O_RDONLY | O_CLOEXEC | O_NOFOLLOW) : -1;
  const int removed = unlink(backing);
  close(writer);
  if (fd >= 0 && removed == 0 && fstat(fd, &info) == 0 && info.st_nlink == 0) {
    job.fd = fd;
    job.device = info.st_dev;
    job.inode = info.st_ino;
    have_jobs = true;
    ILOG(kLoad, "macOS verified read-only job %s", job.path);
    return;
  }
  ILOG(kMissing, "macOS system job backing unavailable: %s", job.path);
  if (fd >= 0) close(fd);
}

}  // namespace
#endif

void initialize(const char* scratch) {
#if defined(__OHOS__)
  if (!scratch) return;
  for (auto& job : jobs) load(job, scratch);
#endif
}

int open_file(const char* host_path, int flags, int mode) {
#if defined(__OHOS__)
  if (!have_jobs) return open(host_path, flags, mode);
  const std::string_view root(path::root(), path::root_len());
  const std::string_view host(host_path);
  if (host.starts_with(root)) {
    const auto guest = host.substr(root.size());
    for (const auto& job : jobs) {
      if (job.fd < 0 || guest != job.path) continue;
      if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC))) {
        errno = EROFS;
        return -1;
      }
      // Reopen the backing inode for each guest open so offsets are independent.
      char fd_path[64];
      snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d", job.fd);
      return open(fd_path, flags & ~O_NOFOLLOW);
    }
  }
#endif
  return open(host_path, flags, mode);
}

const char* guest_path(int fd) {
#if defined(__OHOS__)
  if (!have_jobs || fd < 0) return nullptr;
  struct stat info{};
  if (fstat(fd, &info) != 0 || info.st_nlink != 0) return nullptr;
  for (const auto& job : jobs) {
    if (job.fd >= 0 && job.device == info.st_dev && job.inode == info.st_ino) return job.path;
  }
#endif
  return nullptr;
}

bool is_backing_fd(int fd) {
#if defined(__OHOS__)
  if (!have_jobs || fd < 0) return false;
  for (const auto& job : jobs) {
    if (job.fd == fd) return true;
  }
#endif
  return false;
}

}  // namespace idroid::system_jobs
