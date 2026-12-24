// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <string>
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
}  // namespace install

// Only an explicitly packaged preview driver is eligible. Never replace an
// existing bundle. Build in a hidden sibling and publish both files at once.
inline bool prepare(const std::string& data, const std::string& resources) {
  using namespace install;
  if (resources.empty() || access((resources + "/mine-speaker").c_str(), R_OK)) return false;
  Dir root(data), lib(root, "Library"), audio(lib, "Audio"), plugins(audio, "Plug-Ins"), hal(plugins, "HAL");
  if (hal.fd < 0) return false;
  constexpr char name[] = "MineAudio.driver", temp[] = ".mine-speaker.next";
  Dir current(hal, name);
  const bool create = current.fd < 0;
  if (create && errno != ENOENT) return false;
  Dir bundle(hal, create ? temp : name, create);
  if (bundle.fd < 0) return false;
  Dir contents(bundle, "Contents", create), bin(contents, "MacOS", create);
  const bool complete = file(contents, "Info.plist", resources + "/mine-speaker.plist", create, 0644)
                     && file(bin, "MineAudio", resources + "/mine-speaker", create, 0755);
  if (!create) return complete;
  if (complete && !syscall(SYS_renameat2, hal.fd, temp, hal.fd, name, 1 /*RENAME_NOREPLACE*/)) return true;
  if (bin.fd >= 0) unlinkat(bin.fd, "MineAudio", 0);
  if (contents.fd >= 0) {
    unlinkat(contents.fd, "Info.plist", 0);
    unlinkat(contents.fd, "MacOS", AT_REMOVEDIR);
  }
  unlinkat(bundle.fd, "Contents", AT_REMOVEDIR);
  unlinkat(hal.fd, temp, AT_REMOVEDIR);
  return false;
}
}  // namespace idroid::mac_audio
