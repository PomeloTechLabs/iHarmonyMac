// SPDX-License-Identifier: GPL-3.0-or-later

#include "path.h"

#include <cstdlib>
#include <fcntl.h>

#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <sys/stat.h>
#if defined(__OHOS__)
#include <fcntl.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#endif
#include <unistd.h>

#include "darwin.h"
#include "host_memory.h"
#include "log.h"

namespace idroid::path {
namespace {

char g_root[kMax];
char g_shm[kMax + 32];
size_t g_root_len;
char g_cwd[kMax] = "/";
bool g_macos_paths;
char g_console[kMax];
std::map<std::string, std::string, std::less<>> g_firmlinks;

// Darwin's sys/paths.h lookup prefix. The directory-backed mounts are
// local and non-removable.
constexpr unsigned kNoFollowAny = 0x01;
constexpr unsigned kNoDotDot = 0x02;
constexpr unsigned kNoDevfs = 0x08;
constexpr unsigned kUnique = 0x20;
constexpr unsigned kNoNamedStreams = 0x40;
constexpr unsigned kResolveValidMask = 0x7f;
constexpr int kNotCapable = 107;  // Darwin ENOTCAPABLE.

int lookup_prefix(std::string_view& path, unsigned& flags) {
  constexpr std::string_view nofollow = "/.nofollow";
  constexpr std::string_view resolve = "/.resolve/";
  if (path.starts_with("/.nofollow/")) {
    flags = kNoFollowAny;
    path.remove_prefix(nofollow.size());
  } else if (path.starts_with(resolve) && path.size() >= resolve.size() + 2) {
    const auto payload = path.substr(resolve.size());
    const size_t slash = payload.find('/');
    if (slash == payload.npos || slash == 0 || (slash > 1 && payload.front() == '0'))
      return darwin::EINVAL_;
    const auto end = payload.data() + slash;
    const auto [parsed, error] = std::from_chars(payload.data(), end, flags);
    if (error != std::errc() || parsed != end || (flags & ~kResolveValidMask))
      return darwin::EINVAL_;
    path.remove_prefix(resolve.size() + slash);
  }
  return 0;
}

constexpr std::string_view kGpuBundle = "/Library/GPUBundles/reims-graphics.bundle";
std::string g_gpu_bundle;
constexpr char kDecoderProfile[] =
    "/System/Library/Frameworks/VideoToolbox.framework/Versions/A/XPCServices/"
    "VTDecoderXPCService.xpc/Contents/Resources/VTDecoderSandboxProfile.sb";
std::string g_decoder_profile;
// Indexed once before launchd forks. Resolve only the final component so
// every caller (exec, open, stat and file descriptor lookup) sees one inode.
std::map<std::string, std::string, std::less<>> g_images, g_image_names;

bool within(std::string_view path, std::string_view prefix) {
  return path.starts_with(prefix) && (path.size() == prefix.size() || path[prefix.size()] == '/');
}

auto matching_firmlink(std::string_view guest) {
  for (auto prefix = guest; prefix.starts_with('/'); prefix = prefix.substr(0, prefix.rfind('/'))) {
    auto link = g_firmlinks.find(prefix);
    if (link != g_firmlinks.end()) return link;
  }
  return g_firmlinks.end();
}

bool absolute_components(std::string_view path) {
  while (path.starts_with('/')) {
    path.remove_prefix(1);
    const size_t slash = path.find('/');
    const auto component = path.substr(0, slash);
    if (component.empty() || component == "." || component == ".." ||
        component.find('\0') != component.npos)
      return false;
    if (slash == path.npos) return true;
    path.remove_prefix(slash);
  }
  return false;
}

// Appends component c (length n) to the guest path buffer p (length *len).
bool append(char* p, size_t* len, const char* c, size_t n) {
  if (*len + 1 + n + 1 > kMax) return false;
  if (*len == 0 || p[*len - 1] != '/') p[(*len)++] = '/';
  memcpy(p + *len, c, n);
  *len += n;
  p[*len] = 0;
  return true;
}

void pop(char* p, size_t* len) {
  while (*len > 1 && p[*len - 1] != '/') --*len;
  if (*len > 1) --*len;
  p[*len] = 0;
}

bool to_host(const char* guest, char* host) {
  if (!g_decoder_profile.empty() && strcmp(guest, kDecoderProfile) == 0) {
    const int n = snprintf(host, kMax, "%s", g_decoder_profile.c_str());
    return n >= 0 && n < static_cast<int>(kMax);
  }
  std::string_view visible(guest);
  if (within(visible, kMacDataMount)) visible.remove_prefix(sizeof(kMacDataMount) - 1);
  if (!g_gpu_bundle.empty() && within(visible, kGpuBundle)) {
    const auto relative = visible.substr(kGpuBundle.size());
    if (g_gpu_bundle.size() + relative.size() >= kMax) return false;
    memcpy(host, g_gpu_bundle.data(), g_gpu_bundle.size());
    memcpy(host + g_gpu_bundle.size(), relative.data(), relative.size());
    host[g_gpu_bundle.size() + relative.size()] = 0;
    return true;
  }
  if (!g_firmlinks.empty()) {
    const auto link = matching_firmlink(guest);
    if (link != g_firmlinks.end()) {
      const int n = snprintf(host, kMax, "%s%s/%s%s", g_root, kMacDataMount,
                             link->second.c_str(), guest + link->first.size());
      return n >= 0 && n < static_cast<int>(kMax);
    }
  }
  const size_t n = strlen(guest);
  if (g_root_len + n + 1 > kMax) return false;
  memcpy(host, g_root, g_root_len);
  memcpy(host + g_root_len, guest, n + 1);
  return true;
}

#if defined(__OHOS__)
void apply_link_stat(struct stat* info, ssize_t length) {
  if (length <= 0) return;
  info->st_mode = S_IFLNK | 0777;
  info->st_size = length;
}
#endif

}  // namespace

bool virtual_link(const char* host) {
#if defined(__OHOS__)
  return lgetxattr(host, kLinkAttribute, nullptr, 0) > 0;
#else
  return false;
#endif
}

int lstat(const char* host, struct stat* info) {
  const int result = ::lstat(host, info);
#if defined(__OHOS__)
  if (result == 0 && S_ISREG(info->st_mode))
    apply_link_stat(info, lgetxattr(host, kLinkAttribute, nullptr, 0));
#endif
  return result;
}

void link_stat(int fd, struct stat* info) {
#if defined(__OHOS__)
  if (S_ISREG(info->st_mode)) apply_link_stat(info, fgetxattr(fd, kLinkAttribute, nullptr, 0));
#endif
}

ssize_t readlink(const char* host, char* target, size_t size) {
#if defined(__OHOS__)
  if (size == 0) {
    errno = EINVAL;
    return -1;
  }
  char value[kMax];
  const ssize_t length = lgetxattr(host, kLinkAttribute, value, sizeof value);
  if (length > 0) {
    const size_t copied = static_cast<size_t>(length) < size ? static_cast<size_t>(length) : size;
    if (copy_local(target, value, copied) == static_cast<ssize_t>(copied))
      return static_cast<ssize_t>(copied);
    errno = EFAULT;
    return -1;
  }
#endif
  return ::readlink(host, target, size);
}

int symlink(const char* target, const char* host) {
  const int native = ::symlink(target, host);
#if defined(__OHOS__)
  if (native == 0 || (errno != EACCES && errno != EPERM)) return native;
  const size_t length = strlen(target);
  if (length == 0 || length >= kMax) {
    errno = length == 0 ? ENOENT : ENAMETOOLONG;
    return -1;
  }
  const char* slash = strrchr(host, '/');
  if (!slash) return native;
  char temporary[kMax];
  const int written = snprintf(temporary, sizeof temporary, "%.*s/.iharmony-link-XXXXXX",
                               static_cast<int>(slash - host), host);
  if (written < 0 || static_cast<size_t>(written) >= sizeof temporary) {
    errno = ENAMETOOLONG;
    return -1;
  }
  const int fd = mkostemp(temporary, O_CLOEXEC);
  if (fd < 0) return -1;
  int result = fsetxattr(fd, kLinkAttribute, target, length, 0);
  if (result == 0)
    result = syscall(SYS_renameat2, AT_FDCWD, temporary, AT_FDCWD, host, 1 /* RENAME_NOREPLACE */);
  const int error = errno;
  close(fd);
  if (result != 0) {
    unlink(temporary);
    errno = error;
  }
  return result;
#else
  return native;
#endif
}

void set_root(const char* r_in) {
  // Absolute: host paths read back from /proc/self/fd are matched against it.
  char abs[kMax];
  const char* r = realpath(r_in, abs) ? abs : r_in;
  g_root_len = strlen(r);
  while (g_root_len > 1 && r[g_root_len - 1] == '/') --g_root_len;
  memcpy(g_root, r, g_root_len);
  g_root[g_root_len] = 0;
  if (!g_shm[0]) snprintf(g_shm, sizeof g_shm, "%s/../.ikernel-shm", g_root);
}

const char* root() { return g_root; }
size_t root_len() { return g_root_len; }

void configure_macos_firmlinks() {
  g_macos_paths = true;
  g_firmlinks.clear();
  std::ifstream input(std::string(g_root) + "/usr/share/firmlinks");
  std::string line;
  while (std::getline(input, line)) {
    const size_t separator = line.find('\t');
    if (separator == line.npos) continue;
    const std::string source = line.substr(0, separator);
    const std::string target = line.substr(separator + 1);
    if (!absolute_components(source) || !absolute_components("/" + target) ||
        within(source, "/dev") || within(source, "/System/Volumes") ||
        within("/System/Volumes", source))
      continue;
    // Activate each entry only after its Data directory has been prepared.
    const auto host = std::string(g_root) + kMacDataMount + "/" + target;
    struct stat info{};
    if (::lstat(host.c_str(), &info) == 0 && S_ISDIR(info.st_mode))
      g_firmlinks.emplace(source, target);
  }
  ILOG(kLoad, "macOS Data firmlinks: %zu", g_firmlinks.size());
}

void configure_macos_resources(const char* directory, bool native_gpu) {
  if (!directory || directory[0] != '/') return;
  // The module installer owns these directories and files. Reject a writable
  // source or a resource tree that can redirect the guest outside the bundle.
  const auto immutable = [](const std::string& name, bool is_dir) {
    struct stat info{};
    return ::lstat(name.c_str(), &info) == 0 &&
           (is_dir ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode)) &&
           access(name.c_str(), R_OK) == 0 && access(name.c_str(), W_OK) != 0 &&
           (errno == EACCES || errno == EROFS);
  };
  char resource_dir[kMax];
  if (realpath(directory, resource_dir)) {
    const auto profile = std::string(resource_dir) + "/VTDecoderSandboxProfile.sb";
    if (immutable(profile, false)) {
      g_decoder_profile = profile;
      ILOG(kLoad, "macOS VideoToolbox: mounted read-only decoder profile");
    }
  }
  const std::string bundle = std::string(directory) +
      (native_gpu ? "/arm64e/reims-graphics.bundle" : "/reims-graphics.bundle");
  char resolved[kMax];
  if (!realpath(bundle.c_str(), resolved)) {
    ILOG(kMissing, "macOS GPU bundle: resfile path unavailable: %s", strerror(errno));
    return;
  }
  const std::string installed(resolved);
  for (const char* suffix : {"", "/Contents", "/Contents/MacOS", "/Contents/Resources"}) {
    if (!immutable(installed + suffix, true)) {
      ILOG(kMissing, "macOS GPU bundle: resfile directory unavailable or writable (%s)", suffix);
      return;
    }
  }
  for (const char* suffix : {"/Contents/Info.plist", "/Contents/MacOS/reims-graphics",
                             "/Contents/Resources/wire-version-3"}) {
    if (!immutable(installed + suffix, false)) {
      ILOG(kMissing, "macOS GPU bundle: resfile is unavailable or writable (%s)", suffix);
      return;
    }
  }
  g_gpu_bundle = installed;
  ILOG(kLoad, "macOS GPU bundle: using read-only signed HAP resources (%s)",
       native_gpu ? "native PAC" : "prepared");
}

void configure_macos_images(const char* cache) {
  if (!cache || cache[0] != '/') fatal("missing native cache directory");
  char resolved[kMax];
  if (!realpath(cache, resolved)) fatal("cannot resolve native cache");
  const std::string dir = std::string(resolved) + "/images";
  std::ifstream input(dir + "/images.txt");
  size_t count;
  if (!(input >> count) || count > 65536 || input.get() != '\n') fatal("invalid image count");
  auto add = [](const std::string& guest, const std::string& host, uint64_t size) {
    struct stat info{};
    if (guest.size() >= kMax || host.size() >= kMax || !absolute_components(guest) ||
        on_macos_data(guest.c_str()) || within(guest, "/dev") || !size ||
        ::lstat(host.c_str(), &info) != 0 || !S_ISREG(info.st_mode) ||
        uint64_t(info.st_size) != size || !g_images.emplace(guest, host).second ||
        !g_image_names.emplace(host, guest).second)
      fatal("invalid native image %s", guest.c_str());
    // HDC extraction creates ordinary 0660 files. Match the imported mode,
    // including executable bits, without modifying the System volume.
    struct stat base{};
    if (::lstat((std::string(g_root) + guest).c_str(), &base) || !S_ISREG(base.st_mode) ||
        (((base.st_mode ^ info.st_mode) & 0777) && chmod(host.c_str(), base.st_mode & 0777)))
      fatal("cannot restore native image mode %s: %s", guest.c_str(), strerror(errno));
  };
  std::string guest;
  for (size_t i = 0; i < count; ++i) {
    uint64_t size;
    if (!(input >> size) || input.get() != '\t' || !std::getline(input, guest))
      fatal("truncated native image list");
    // select_radio_profile parks this entire HAL directory before boot.
    // An overlay must never recreate an absent device's driver.
    constexpr auto hal = "/System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver";
    if (within(guest, hal) && access((std::string(g_root) + hal).c_str(), F_OK) != 0 &&
        errno == ENOENT) continue;
    add(guest, dir + "/image" + std::to_string(i), size);
  }
  if (input.peek() != EOF || !g_images.count("/sbin/launchd") ||
      !g_images.count("/usr/libexec/xpcproxy") || !g_images.count("/usr/lib/dyld"))
    fatal("incomplete native executable set");
  ILOG(kLoad, "native PAC images: %zu", g_images.size());
}

const char* image_host_path(const char* guest) {
  if (g_images.empty()) return nullptr;
  auto it = g_images.find(guest);
  return it == g_images.end() ? nullptr : it->second.c_str();
}

const char* image_guest_path(const char* host) {
  if (g_image_names.empty()) return nullptr;
  auto it = g_image_names.find(host);
  return it == g_image_names.end() ? nullptr : it->second.c_str();
}

bool protected_resource(const char* host) {
  return ((!g_gpu_bundle.empty() && within(host, g_gpu_bundle)) ||
          (!g_decoder_profile.empty() && g_decoder_profile == host)) &&
         access(host, W_OK) != 0 && (errno == EACCES || errno == EROFS);
}

bool resource_guest_path(const char* host, char* out) {
  if (const char* image = image_guest_path(host)) {
    strcpy(out, image);
    return true;
  }
  if (!g_decoder_profile.empty() && g_decoder_profile == host) {
    static_assert(sizeof(kDecoderProfile) <= kMax);
    memcpy(out, kDecoderProfile, sizeof(kDecoderProfile));
    return true;
  }
  if (g_gpu_bundle.empty() || !within(host, g_gpu_bundle)) return false;
  const int n = snprintf(out, kMax, "%.*s%s", static_cast<int>(kGpuBundle.size()),
                         kGpuBundle.data(), host + g_gpu_bundle.size());
  return n >= 0 && n < static_cast<int>(kMax);
}

bool has_macos_firmlinks() { return !g_firmlinks.empty(); }

bool on_macos_data(const char* guest) {
  return !g_firmlinks.empty() &&
         (within(guest, kMacDataMount) || matching_firmlink(guest) != g_firmlinks.end());
}

void set_shm_parent(const char* dir) {
  char abs[kMax];
  snprintf(g_shm, sizeof g_shm, "%s/.ikernel-shm", realpath(dir, abs) ? abs : dir);
}

const char* shm_dir() { return g_shm; }

// Use a private inode for devfs metadata. Userspace updates the owner at
// login/logout using the same Darwin uid/gid xattrs as the rest of the volume.
void init_console() {
  if (!g_macos_paths) return;
  if (snprintf(g_console, sizeof g_console, "%s/console", g_shm) >= static_cast<int>(sizeof g_console))
    fatal("macOS console path too long");
  if (mkdir(g_shm, 0700) != 0 && errno != EEXIST) fatal("macOS console directory: %s", strerror(errno));
  int fd = open(g_console, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) fatal("macOS console metadata: %s", strerror(errno));
  close(fd);
}

bool console_node(const char* host) {
  return host && g_console[0] && !strcmp(host, g_console);
}
const char* cwd() { return g_cwd; }

// fd_guest_path derives the physical directory from /proc/self/fd, so its
// parent components have already been resolved. Reuse it only if mapping
// the name back into this macOS volume still names that exact directory.
// Virtual mounts, deleted entries and renamed paths retain the full walk.
bool directory_mapping(int fd, const char* guest, char* mapped) {
  if (g_macos_paths && absolute_components(guest) &&
      !within(guest, "/dev") && !within(guest, "/.resolve") && !within(guest, "/.nofollow")) {
    struct stat opened{}, named{};
    if (to_host(guest, mapped) && !strncmp(mapped, g_root, g_root_len) &&
        !strcmp(mapped + g_root_len, guest) &&
        !fstat(fd, &opened) && S_ISDIR(opened.st_mode) &&
        !::lstat(mapped, &named) && S_ISDIR(named.st_mode) &&
        named.st_dev == opened.st_dev && named.st_ino == opened.st_ino) {
      return true;
    }
  }
  return false;
}

int chdir_fd(int fd, const char* guest) {
  char mapped[kMax];
  if (!directory_mapping(fd, guest, mapped)) return chdir(guest);
  strcpy(g_cwd, guest);
  return 0;
}

int chdir(const char* guest) {
  char host[kMax], resolved[kMax];
  if (int e = resolve(guest, true, host, resolved)) return e;
  struct stat st;
  if (stat(host, &st) != 0) return darwin::err(errno);
  if (!S_ISDIR(st.st_mode)) return darwin::ENOTDIR_;
  strcpy(g_cwd, resolved);
  return 0;
}

int resolve(const char* guest, bool follow_last, char* host_out, char* guest_out,
            const char* base) {
  // pending: the rest of the path still to walk; out: the resolved guest prefix.
  char pending[kMax], out[kMax], link[kMax], tmp[kMax];
  std::string_view path(guest);
  if (path.size() >= kMax) return darwin::ENAMETOOLONG_;
  if (path.empty()) return darwin::ENOENT_;
  unsigned flags = 0;
  if (g_macos_paths) {
    if (int error = lookup_prefix(path, flags)) return error;
  }
  memcpy(pending, path.data(), path.size() + 1);
  size_t olen;
  if (path.front() == '/') {
    out[0] = '/'; out[1] = 0; olen = 1;
  } else {
    const char* b = base ? base : g_cwd;
    olen = strlen(b);
    memcpy(out, b, olen + 1);
  }
  int links = 0;
  size_t pos = 0;
  while (true) {
    while (pending[pos] == '/') ++pos;
    if (!pending[pos]) break;
    size_t end = pos;
    while (pending[end] && pending[end] != '/') ++end;
    size_t n = end - pos;
    bool last = true;
    for (size_t k = end; pending[k]; ++k)
      if (pending[k] != '/') { last = false; break; }
    if (n == 1 && pending[pos] == '.') { pos = end; continue; }
    if (n == 2 && pending[pos] == '.' && pending[pos + 1] == '.') {
      if (flags & kNoDotDot) return kNotCapable;
      pop(out, &olen);
      pos = end;
      continue;
    }
    if ((flags & kNoNamedStreams) &&
        std::string_view(pending + pos) == "..namedfork/rsrc")
      return kNotCapable;
    size_t saved = olen;
    if (!append(out, &olen, pending + pos, n)) return darwin::ENAMETOOLONG_;
    pos = end;
    if ((flags & kNoDevfs) && within(out, "/dev")) return kNotCapable;
    const bool follow = !last || follow_last;
    if (!follow && !(flags & kUnique)) break;
    if (!to_host(out, tmp)) return darwin::ENAMETOOLONG_;
    struct stat st;
    if (path::lstat(tmp, &st) != 0) continue;
    if (last && (flags & kUnique) && !S_ISDIR(st.st_mode) && st.st_nlink > 1)
      return kNotCapable;
    if (!follow || !S_ISLNK(st.st_mode)) continue;
    if ((flags & kNoFollowAny) || ++links > 32) return darwin::ELOOP_;
    ssize_t ln = path::readlink(tmp, link, sizeof link - 1);
    if (ln <= 0) continue;
    link[ln] = 0;
    // New pending = link target + rest of the old pending.
    size_t rest = strlen(pending + pos);
    if (static_cast<size_t>(ln) + rest + 1 >= kMax) return darwin::ENAMETOOLONG_;
    memmove(pending + ln, pending + pos, rest + 1);
    memcpy(pending, link, ln);
    pos = 0;
    if (link[0] == '/') { out[0] = '/'; out[1] = 0; olen = 1; }
    else { olen = saved; out[olen] = 0; if (olen == 0) { out[0] = '/'; out[1] = 0; olen = 1; } }
  }
  if (guest_out) memcpy(guest_out, out, olen + 1);
  // Device nodes are the host's (null, zero, random, urandom, tty, ...).
  if (g_macos_paths && !strcmp(out, "/dev/console")) {
    if (!g_console[0]) return darwin::ENXIO_;
    strcpy(host_out, g_console);
    return 0;
  }
  if (strncmp(out, "/dev/", 5) == 0 && olen < kMax) {
    memcpy(host_out, out, olen + 1);
    return 0;
  }
  if (const char* image = image_host_path(out)) {
    strcpy(host_out, image);
    return 0;
  }
  if (!to_host(out, host_out)) return darwin::ENAMETOOLONG_;
  ILOG(kPath, "path %s -> %s", guest, host_out);
  return 0;
}

}  // namespace idroid::path
