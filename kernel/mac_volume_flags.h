// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "path.h"
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace idroid::mac_volume {

// The directory importer preserves permissions and link targets but its
// APFS reader drops BSD flags. UF_HIDDEN is a presentation hint only.
// Never infer protection, ownership or access rights from this profile.
inline constexpr uint32_t hidden = 0x8000;

// Root inodes whose BSD flags contain UF_HIDDEN in the supported IPSW.
// The Data template also has its own flags, independent of the firmlinks.
inline constexpr const char* entries[] = {
    "/.vol", "/Volumes", "/bin", "/cores", "/dev", "/etc", "/opt", "/pkg",
    "/private", "/sbin", "/tmp", "/usr", "/var",
    "/System/Volumes/Data/Volumes", "/System/Volumes/Data/cores",
    "/System/Volumes/Data/home", "/System/Volumes/Data/mnt",
    "/System/Volumes/Data/opt", "/System/Volumes/Data/pkg",
    "/System/Volumes/Data/private", "/System/Volumes/Data/sw", "/System/Volumes/Data/usr"
};

struct Metadata {
  struct Record {
    dev_t dev;
    ino_t ino;
    const char* suffix;
  };
  Record records[sizeof(entries)/sizeof(entries[0])]{};
  unsigned count = 0;
  bool system_times = false;
  uint64_t candidates[4]{};

  // Called once before launchd. No writes to existing volumes.
  void configure() {
    *this = {};
    if (!path::root_len() || !path::has_macos_firmlinks()) return;
    const std::string root(path::root());
    int fd = open((root + "/.mine-desktop-v1").c_str(),
                  O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return;
    struct stat st{};
    char build[8];
    const bool supported = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size == 7 &&
        read(fd, build, sizeof build) == 7 && !memcmp(build, "26B131\n", 7);
    close(fd);
    if (!supported) return;
    system_times = true;
    for (const auto* suffix : entries) {
      if (path::lstat((root + suffix).c_str(), &st)) continue;
      const bool link = !strcmp(suffix, "/etc") || !strcmp(suffix, "/tmp") || !strcmp(suffix, "/var");
      if (link ? !S_ISLNK(st.st_mode) : !S_ISDIR(st.st_mode)) continue;
      records[count++] = {st.st_dev, st.st_ino, suffix};
      candidates[(st.st_ino >> 6) & 3] |= 1ULL << (st.st_ino & 63);
    }
  }

  // A link and its target are separate records. A directory with the
  // same name elsewhere, or a replacement inode, gets no default.
  uint32_t flags(const char* name, int fd, const struct stat& st) const {
    if (!(candidates[(st.st_ino >> 6) & 3] & (1ULL << (st.st_ino & 63)))) return 0;
    for (unsigned i = 0; i < count; ++i) {
      const auto& record = records[i];
      if (record.ino != st.st_ino || record.dev != st.st_dev) continue;
      if (!name && fd >= 0) return hidden;
      if (name && !strncmp(name, path::root(), path::root_len()) &&
          !strcmp(name + path::root_len(), record.suffix)) return hidden;
    }
    return 0;
  }
};

inline Metadata metadata;

// iDroid fe8bd7f. The directory importer stamps the static system tree
// with host extraction times. Keep that precision for cache validation,
// but report whole seconds to Darwin on the immutable volume. Use the
// resolved physical name so firmlinks into Data retain their precision.
inline bool whole_seconds(const char* host, const struct stat& st) {
  if (!metadata.system_times || !host || !st.st_nlink ||
      (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode))) return false;
  const auto root=std::string_view(path::root(),path::root_len());
  std::string_view name;
  if (!root.empty() && !strncmp(host, root.data(), root.size()) && host[root.size()]=='/')
    name=host+root.size();
  const auto within=[&](std::string_view dir) {
    return name.starts_with(dir) && (name.size()==dir.size() || name[dir.size()]=='/');
  };
  const auto system_tree=[&] {
    return (within("/System") && !within("/System/Volumes") && !within("/System/Cryptexes")) ||
           (within("/usr") && !within("/usr/local")) || within("/sbin") || within("/bin");
  };
  if (system_tree()) return true;
  // The native image directory may itself be under the import root.
  // Recover its registered path, keeping Preboot images on their own volume.
  if (!S_ISREG(st.st_mode) || within("/System/Volumes")) return false;
  if (const char* image=path::image_guest_path(host)) {
    name=image;
    return system_tree();
  }
  return false;
}

inline void project_times(const char* host, struct stat& st) {
  if (whole_seconds(host,st)) st.st_atim.tv_nsec=st.st_mtim.tv_nsec=st.st_ctim.tv_nsec=0;
}
} // namespace idroid::mac_volume
