// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "mac_host_devices.h"
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <strings.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mine::hardware {
// Set once in the macOS child, before it forks. Leave the guest board and
// CPU capabilities alone: dyld uses those to select compatible binaries.
struct Profile {
  std::string vendor = "HarmonyOS";
  std::string product = "iHarmonyMac";
  std::string model = "VirtualMac2,1";
  std::string chip = "ARM64";
  std::string gpu;
  std::string hostname = "iHarmonyMac";
  uint8_t bytes[16]{};
  char uuid[37]{};
  char serial[15]{};
};
inline Profile profile;

inline std::string label(const char* value, std::string fallback = {}) {
  if (!value || !*value || strnlen(value, 128) >= 128) return fallback;
  for (auto p = reinterpret_cast<const unsigned char*>(value); *p; ++p)
    if (*p < 32 || *p == 127) return fallback;
  std::string name(value);
  name.erase(0, name.find_first_not_of(' '));
  if (name.empty()) return fallback;
  name.erase(name.find_last_not_of(' ') + 1);
  if (!strcasecmp(name.c_str(), "unknown") || !strcasecmp(name.c_str(), "unknow") ||
      !strcasecmp(name.c_str(), "default")) return fallback;
  return name;
}

inline void describe(Profile& p, const char* vendor, const char* product, const char* model,
                     const char* chip, const char* gpu) {
  p.vendor = label(vendor, p.vendor);
  p.model = label(model, p.model);
  p.product = label(product, p.model);
  p.chip = label(chip, p.chip);
  if (p.chip.size() > 5 && p.chip.compare(0, 5, "Kirin") == 0 && p.chip[5] != ' ')
    p.chip.insert(5, " ");
  p.gpu = label(gpu);
  std::string name;
  for (unsigned char c : p.product) {
    if (name.size() == 63) break;
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
      name += c;
    else if (!name.empty() && name.back() != '-') name += '-';
  }
  if (!name.empty() && name.back() == '-') name.pop_back();
  if (!name.empty()) p.hostname = name;
}

// The Finder preview starts with an empty SystemConfiguration dictionary.
// Existing user settings, including custom host names, always take precedence.
inline bool seed_name(int folder, const Profile& p) {
  constexpr char name[] = "preferences.plist";
  constexpr char temp[] = ".mine-name.plist";
  constexpr char initial[] = "<dict>\n\t<key>__VERSION__</key>\n\t<integer>20191120</integer>\n</dict>\n</plist>\n";
  int fd = openat(folder, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat st{};
  char bytes[512];
  bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
            st.st_size > 0 && st.st_size < static_cast<off_t>(sizeof bytes) &&
            read(fd, bytes, sizeof bytes) == st.st_size;
  close(fd);
  if (!ok) return false;
  std::string xml(bytes, st.st_size);
  const auto at = xml.find("<dict>");
  if (at == std::string::npos || xml.substr(at) != initial) return false;
  std::string title;
  for (char c : p.product) {
    if (c == '&') title += "&amp;";
    else if (c == '<') title += "&lt;";
    else if (c == '>') title += "&gt;";
    else title += c;
  }
  xml.insert(at + 6, "\n\t<key>System</key><dict>"
      "<key>System</key><dict><key>ComputerName</key><string>" + title +
      "</string><key>ComputerNameEncoding</key><integer>0</integer></dict>"
      "<key>Network</key><dict><key>HostNames</key><dict><key>LocalHostName</key><string>" +
      p.hostname + "</string></dict></dict></dict>");
  fd = openat(folder, temp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
  if (fd < 0) return false;
  ok = write(fd, xml.data(), xml.size()) == static_cast<ssize_t>(xml.size()) &&
       !fchmod(fd, st.st_mode & 0777) && !fsync(fd);
  if (close(fd)) ok = false;
  struct stat latest{};
  if (ok && !fstatat(folder, name, &latest, AT_SYMLINK_NOFOLLOW) && latest.st_ino == st.st_ino &&
      latest.st_size == st.st_size && !renameat(folder, temp, folder, name)) return true;
  unlinkat(folder, temp, 0);
  return false;
}

// The session lock serializes boots. The platform identity belongs to the
// container installation, independent of the Data volume and the boot UUID.
inline bool identity(Profile& p, const std::string& dir) {
  const auto path = dir + "/macos-platform-id";
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  uint8_t bytes[16];
  if (fd >= 0) {
    struct stat st{};
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
              st.st_size == sizeof bytes && read(fd, bytes, sizeof bytes) == sizeof bytes;
    close(fd);
    if (!ok || (bytes[6] >> 4) != 4 || (bytes[8] & 0xc0) != 0x80) return false;
  } else {
    if (errno != ENOENT) return false;
    for (size_t done = 0; done < sizeof bytes;) {
      ssize_t n = getrandom(bytes + done, sizeof bytes - done, 0);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return false;
      done += static_cast<size_t>(n);
    }
    bytes[6] = (bytes[6] & 15) | 0x40;
    bytes[8] = (bytes[8] & 63) | 0x80;
    fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    bool ok = write(fd, bytes, sizeof bytes) == sizeof bytes && fsync(fd) == 0;
    if (close(fd)) ok = false;
    if (!ok) { unlink(path.c_str()); return false; }
  }
  memcpy(p.bytes, bytes, sizeof bytes);
  const char* hex = "0123456789ABCDEF";
  char* dst = p.uuid;
  p.serial[0] = 'I';
  p.serial[1] = 'H';
  for (size_t i = 0; i < sizeof bytes; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) *dst++ = '-';
    *dst++ = hex[bytes[i] >> 4];
    *dst++ = hex[bytes[i] & 15];
    if (i < 6) {
      p.serial[i*2+2] = dst[-2];
      p.serial[i*2+3] = dst[-1];
    }
  }
  return true;
}
}  // namespace mine::hardware
