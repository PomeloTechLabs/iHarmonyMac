// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#ifdef __OHOS__
#include <CryptoArchitectureKit/crypto_architecture_kit.h>
#endif
#include <cerrno>
#include <cstdint>
#include <dirent.h>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace idroid::mac_audio {
namespace install {
struct Dir {
  int fd;
  static constexpr int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
  explicit Dir(const std::string& name) : fd(open(name.c_str(), flags)) {}
  Dir(const Dir& parent, const char* name, bool create = false)
      : fd(parent.fd < 0 || (create && mkdirat(parent.fd, name, 0755))
               ? -1 : openat(parent.fd, name, flags)) {}
  Dir(const Dir&) = delete;
  ~Dir() { if (fd >= 0) close(fd); }
};

inline bool file(const Dir& dir, const char* name, const std::string& source, bool create, mode_t mode) {
  std::ifstream stream(source, std::ios::binary | std::ios::ate);
  const auto size = stream.tellg();
  if (size <= 0 || size > 1048576 || dir.fd < 0) return false;
  std::string bytes(static_cast<size_t>(size), 0);
  if (!stream.seekg(0).read(bytes.data(), size)) return false;
  const int fd = openat(dir.fd, name, O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK |
      (create ? O_CREAT | O_EXCL | O_WRONLY : O_RDONLY), mode);
  if (fd < 0) return false;
  struct stat st{};
  bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1;
  if (ok && create) {
    ok = write(fd, bytes.data(), bytes.size()) == size && !fchmod(fd, mode) && !fsync(fd);
  } else if (ok) {
    std::string prior(bytes.size(), 0);
    ok = st.st_size == size && read(fd, prior.data(), prior.size()) == size && prior == bytes;
  }
  return !close(fd) && ok;
}
// The old HSM driver can be reproduced byte-for-byte from the pinned
// iDroid source and clock patch. Never infer ownership from a bundle ID.
inline bool legacy(std::string& bytes) {
#ifdef __OHOS__
  static constexpr uint8_t expected[] = {
    0xc9,0x2a,0xbb,0x5a,0x09,0x74,0xd1,0x0b,0x35,0xa3,0x74,0xbb,0x33,0x76,0x4d,0xaf,
    0xc9,0xbe,0x01,0x28,0x60,0x9c,0x91,0x1d,0x50,0xc4,0x12,0x72,0x30,0xa5,0xa9,0x24
  };
  OH_CryptoDigest* hash = nullptr;
  if (OH_CryptoDigest_Create("SHA256", &hash) != CRYPTO_SUCCESS) return false;
  Crypto_DataBlob input{reinterpret_cast<uint8_t*>(bytes.data()), bytes.size()}, digest{};
  const bool matches = OH_CryptoDigest_Update(hash, &input) == CRYPTO_SUCCESS &&
      OH_CryptoDigest_Final(hash, &digest) == CRYPTO_SUCCESS && digest.len == sizeof expected &&
      !memcmp(digest.data, expected, sizeof expected);
  OH_Crypto_FreeDataBlob(&digest);
  OH_DigestCrypto_Destroy(hash);
  return matches;
#else
  (void)bytes;
  return false;
#endif
}

inline bool same(const Dir& parent, const char* name, const Dir& opened) {
  struct stat pinned{}, entry{};
  return !fstat(opened.fd, &pinned) && !fstatat(parent.fd, name, &entry, AT_SYMLINK_NOFOLLOW) &&
         pinned.st_dev == entry.st_dev && pinned.st_ino == entry.st_ino;
}

inline bool only(const Dir& dir, std::string_view first, std::string_view second = {}) {
  int fd = openat(dir.fd, ".", Dir::flags);
  if (fd < 0) return false;
  DIR* list = fdopendir(fd);
  if (!list) { close(fd); return false; }
  bool ok = true;
  errno = 0;
  while (auto* item = readdir(list)) {
    std::string_view name(item->d_name);
    if (name != "." && name != ".." && name != first && name != second) { ok = false; break; }
  }
  ok = ok && !errno;
  closedir(list);
  return ok;
}

template<class Verify>
inline bool previous(const Dir& bundle, const std::string& resources, Verify& verify) {
  Dir contents(bundle, "Contents"), bin(contents, "MacOS");
  if (!only(bundle, "Contents") || !only(contents, "MacOS", "Info.plist") || !only(bin, "MineAudio") ||
      !file(contents, "Info.plist", resources + "/mine-speaker.plist", false, 0644)) return false;
  const int fd = openat(bin.fd, "MineAudio", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) return false;
  struct stat st{}, entry{};
  constexpr size_t original_size = 52400;
  std::string bytes(original_size, 0);
  const bool old = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
      (st.st_mode & 07777) == 0755 && st.st_size == original_size &&
      read(fd, bytes.data(), original_size) == ssize_t(original_size) && verify(bytes) &&
      !fstatat(bin.fd, "MineAudio", &entry, AT_SYMLINK_NOFOLLOW) &&
      entry.st_dev == st.st_dev && entry.st_ino == st.st_ino &&
      entry.st_ctim.tv_sec == st.st_ctim.tv_sec && entry.st_ctim.tv_nsec == st.st_ctim.tv_nsec &&
      same(bundle, "Contents", contents) && same(contents, "MacOS", bin);
  return !close(fd) && old;
}

inline bool packaged(const Dir& bundle, const std::string& resources, bool create) {
  Dir contents(bundle, "Contents", create), bin(contents, "MacOS", create);
  return file(contents, "Info.plist", resources + "/mine-speaker.plist", create, 0644) &&
         file(bin, "MineAudio", resources + "/mine-speaker", create, 0755);
}

template<class Verify>
inline bool publish(const Dir& hal, const std::string& resources, Verify verify) {
  constexpr char name[] = "MineAudio.driver";
  Dir current(hal, name);
  const bool create = current.fd < 0;
  if (create && errno != ENOENT) return false;
  if (!create && packaged(current, resources, false)) return same(hal, name, current);
  if (!create && !previous(current, resources, verify)) return false;

  // Keep the old bundle in a hidden, non-driver sibling. No unlink by
  // path, no in-place writes and no overwriting a pre-existing backup.
  const char* temp = create ? ".mine-speaker.next" : ".mine-speaker.pre-controls";
  Dir staged(hal, temp, true);
  if (staged.fd < 0 || !packaged(staged, resources, true) || !packaged(staged, resources, false) ||
      !same(hal, temp, staged)) return false;
  if (create) return !syscall(SYS_renameat2, hal.fd, temp, hal.fd, name, 1 /* NOREPLACE */) &&
                     same(hal, name, staged);
  // Both directories stay pinned across the exchange. Re-check the actual
  // displaced tree and restore it if the path raced the preflight check.
  if (!previous(current, resources, verify) || !same(hal, name, current) || !same(hal, temp, staged) ||
      syscall(SYS_renameat2, hal.fd, temp, hal.fd, name, 2 /* EXCHANGE */)) return false;
  Dir displaced(hal, temp);
  if (same(hal, temp, current) && previous(current, resources, verify) &&
      packaged(staged, resources, false) && same(hal, name, staged) && same(hal, temp, current)) return true;
  if (same(hal, name, staged) && same(hal, temp, displaced))
    syscall(SYS_renameat2, hal.fd, temp, hal.fd, name, 2 /* EXCHANGE */);
  return false;
}

// A volume may not support directory exchange, or the backup name may
// already exist. Keep the original clock path only for a verified driver.
template<class Verify>
inline bool original_active(const Dir& hal, const std::string& resources, Verify verify) {
  Dir active(hal, "MineAudio.driver");
  return active.fd >= 0 && previous(active, resources, verify) && same(hal, "MineAudio.driver", active);
}
}  // namespace install

inline bool prepare(const std::string& data, const std::string& resources, bool* controls = nullptr) {
  using namespace install;
  if (resources.empty() || access((resources + "/mine-speaker").c_str(), R_OK)) return false;
  Dir root(data), lib(root, "Library"), audio(lib, "Audio"), plugins(audio, "Plug-Ins"), hal(plugins, "HAL");
  if (hal.fd < 0) return false;
  const bool installed = publish(hal, resources, legacy);
  if (controls) *controls = installed;
  return installed || original_active(hal, resources, legacy);
}
}  // namespace idroid::mac_audio
