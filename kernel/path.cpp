// SPDX-License-Identifier: GPL-3.0-or-later

#include "path.h"
#include "mac_text.h"
#include "mac_stat.h"
#include "mac_volume_flags.h"
#include "mac_share.h"

#include <cstdlib>
#include <fcntl.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <new>
#include <sys/mman.h>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <vector>
#include <sys/stat.h>
#if defined(__OHOS__) || defined(MINE_TEST_VIRTUAL_LINKS)
#define MINE_HAS_VIRTUAL_LINKS 1
#include <sys/syscall.h>
#include <sys/xattr.h>
#endif
#include <unistd.h>

#include "darwin.h"
#include "host_memory.h"
#include "lock.h"
#include "log.h"

namespace idroid::path {
namespace {

char g_root[kMax];
char g_shm[kMax + 32];
size_t g_root_len;
char g_cwd[kMax] = "/";
Lock cwd_lock;
// Allocate a pathname only for threads that actually request an override.
thread_local std::string thread_cwd;
bool g_macos_paths;
// Only a prefix of real directories is reusable. The epoch is inherited
// across fork. Never remember misses, symlink targets or the final inode.
struct DirectoryPrefix {
  uint64_t epoch;
  size_t length;
  char name[512];
};
// Ruby require and application bundle scans alternate between directories.
// Reuse the longest verified parent. Never reuse the last component.
constexpr unsigned kParents = 8;
thread_local DirectoryPrefix parents[kParents];
thread_local unsigned newest;
std::atomic<uint64_t>* directory_epoch;
char g_console[kMax];
std::map<std::string, std::string, std::less<>> g_firmlinks;
// Indexed at volume setup. A deep bundle path can otherwise require
// two map probes per component, for both translation and mount_of().
std::vector<size_t> g_firmlink_lengths;
macshare::Table shares;
std::set<std::string, std::less<>> g_firmlink_names;
// Only active, validated, read-only mounts. Keep the logical mount path
// during traversal (including '..'), mapping to Preboot only for host I/O.
std::map<std::string, std::string, std::less<>> g_cryptex_mounts;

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
constexpr std::string_view kTlvRoot = "/Library/MineTLV";
std::string g_tlv_root;
bool g_cxx_runtime = false;
bool g_objc_runtime = false;
bool g_source_runtime = false;
bool g_monitor_runtime = false;
bool g_video_runtime = false;
bool g_audio_runtime = false;
bool g_notification_runtime = false;
constexpr char kDecoderProfile[] =
    "/System/Library/Frameworks/VideoToolbox.framework/Versions/A/XPCServices/"
    "VTDecoderXPCService.xpc/Contents/Resources/VTDecoderSandboxProfile.sb";
std::string g_decoder_profile;
// Indexed once before launchd forks. Resolve only the final component so
// every caller (exec, open, stat and file descriptor lookup) sees one inode.
// Thousands of individually allocated strings and tree nodes would be
// inherited by every service. Pack both names into stable blocks and sort
// the views once. No lookup allocates or changes the backing storage.
using ImagePaths = std::vector<std::pair<std::string_view, std::string_view>>;
ImagePaths g_images, g_image_names;
std::vector<std::string_view> g_image_parents;
std::vector<std::unique_ptr<char[]>> g_image_blocks;
const char* image_lookup(const ImagePaths& paths, std::string_view key) {
  const auto it = std::lower_bound(paths.begin(), paths.end(), key,
      [](const auto& item, auto name) { return item.first < name; });
  return it != paths.end() && it->first == key ? it->second.data() : nullptr;
}
void finish_index(ImagePaths& paths) {
  std::sort(paths.begin(), paths.end());
  for (size_t i = 1; i < paths.size(); ++i)
    if (paths[i-1].first == paths[i].first) fatal("duplicate native image");
}
std::set<std::string, std::less<>> g_mount_parents;
std::string_view parent_key(std::string_view path) {
  const auto slash = path.rfind('/');
  return path.substr(0, slash == 0 ? 1 : slash);
}

bool within(std::string_view path, std::string_view prefix) {
  return path.starts_with(prefix) && (path.size() == prefix.size() || path[prefix.size()] == '/');
}

auto matching_firmlink(std::string_view guest) {
  for (const auto length : g_firmlink_lengths) {
    if (length > guest.size() || (length < guest.size() && guest[length] != '/')) continue;
    auto link = g_firmlinks.find(guest.substr(0, length));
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
  const std::string_view original(guest);
  if (!shares.root.empty() && within(original,macshare::mount))
    return shares.map(original,host,kMax);
#ifdef MINE_TECH_PREVIEW
  if (g_macos_paths &&
      (original == "/usr/lib/libLaunchServicesSupport.dylib" ||
       original == "/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib")) {
    const int n = snprintf(host, kMax, "%s/System/Volumes/Preboot/Cryptexes/OS%s", g_root, guest);
    return n >= 0 && n < static_cast<int>(kMax);
  }
#endif
  auto visible = original;
  if (visible.starts_with("/System/Cryptexes/")) {
    for (const auto& [mount, backing] : g_cryptex_mounts) {
      if (!within(visible, mount)) continue;
      const int n = snprintf(host, kMax, "%s%s%s", g_root, backing.c_str(), guest + mount.size());
      return n >= 0 && n < static_cast<int>(kMax);
    }
  }
  if (within(visible, kMacDataMount)) visible.remove_prefix(sizeof(kMacDataMount) - 1);
  if (!g_tlv_root.empty() && within(visible, kTlvRoot)) {
    const auto suffix = visible.substr(kTlvRoot.size());
    if (suffix.size() + g_tlv_root.size() >= kMax) return false;
    memcpy(host, g_tlv_root.data(), g_tlv_root.size());
    memcpy(host + g_tlv_root.size(), suffix.data(), suffix.size());
    host[g_tlv_root.size() + suffix.size()] = 0;
    return true;
  }
  if (!g_gpu_bundle.empty() && within(visible, kGpuBundle)) {
    const auto relative = visible.substr(kGpuBundle.size());
    if (g_gpu_bundle.size() + relative.size() >= kMax) return false;
    memcpy(host, g_gpu_bundle.data(), g_gpu_bundle.size());
    memcpy(host + g_gpu_bundle.size(), relative.data(), relative.size());
    host[g_gpu_bundle.size() + relative.size()] = 0;
    return true;
  }
  if (!g_firmlinks.empty()) {
    const auto link = matching_firmlink(original);
    if (link != g_firmlinks.end()) {
      const auto suffix = original.substr(link->first.size());
      const size_t base = g_root_len + sizeof(kMacDataMount);
      const size_t tail = base + link->second.size();
      if (tail + suffix.size() >= kMax) return false;
      memcpy(host, g_root, g_root_len);
      memcpy(host + g_root_len, kMacDataMount, sizeof(kMacDataMount) - 1);
      host[base - 1] = '/';
      memcpy(host + base, link->second.data(), link->second.size());
      memcpy(host + tail, suffix.data(), suffix.size() + 1);
      return true;
    }
  }
  const size_t n = original.size();
  if (g_root_len + n + 1 > kMax) return false;
  memcpy(host, g_root, g_root_len);
  memcpy(host + g_root_len, guest, n + 1);
  return true;
}

#if defined(MINE_HAS_VIRTUAL_LINKS)
// The disposable preview template ships with a virtual /etc/localtime
// link. Leave the Data volume intact and respect a changed guest setting.
constexpr std::string_view kTemplateTime = "/var/db/timezone/zoneinfo/US/Pacific";
std::string preview_zone;
struct stat zone_link{};
bool template_link(const struct stat& st) {
  return !preview_zone.empty() && st.st_ino == zone_link.st_ino && st.st_dev == zone_link.st_dev &&
         st.st_ctim.tv_sec == zone_link.st_ctim.tv_sec && st.st_ctim.tv_nsec == zone_link.st_ctim.tv_nsec;
}

ssize_t link_value(char* value, ssize_t length, const struct stat& st) {
  if (length == ssize_t(kTemplateTime.size()) && template_link(st) &&
      !memcmp(value, kTemplateTime.data(), kTemplateTime.size())) {
    memcpy(value, preview_zone.data(), preview_zone.size());
    return static_cast<ssize_t>(preview_zone.size());
  }
  return length;
}

void apply_link_stat(struct stat* info, ssize_t length) {
  if (length <= 0) return;
  info->st_mode = S_IFLNK | 0777;
  info->st_size = template_link(*info) ? preview_zone.size() : length;
}

void apply_path_link(const char* host, struct stat* info) {
  apply_link_stat(info, macstat::link_length(*info, [&] {
    return lgetxattr(host, kLinkAttribute, nullptr, 0);
  }));
}

ssize_t descriptor_target(int fd, const struct stat& st, char* value, size_t size) {
  ssize_t len = fgetxattr(fd, kLinkAttribute, value, size);
  if (len >= 0 || errno != EBADF) return len;
  // fgetxattr rejects O_PATH. Pin the marker inode while resolving
  // its procfs handle. Never use the former filename or read its data.
  const int pin = fcntl(fd, F_DUPFD_CLOEXEC, 0);
  if (pin < 0) return -1;
  char proc[48];
  snprintf(proc, sizeof proc, "/proc/self/fd/%d", pin);
  struct stat pinned{};
  if (!fstat(pin, &pinned) && pinned.st_dev == st.st_dev && pinned.st_ino == st.st_ino)
    len = getxattr(proc, kLinkAttribute, value, size);
  const int error = errno;
  close(pin);
  errno = error;
  return len;
}
#endif

}  // namespace

bool virtual_link(const char* host) {
#if defined(MINE_HAS_VIRTUAL_LINKS)
  return lgetxattr(host, kLinkAttribute, nullptr, 0) > 0;
#else
  return false;
#endif
}

int lstat(const char* host, struct stat* info) {
  const int result = ::lstat(host, info);
#if defined(MINE_HAS_VIRTUAL_LINKS)
  if (result == 0 && S_ISREG(info->st_mode))
    apply_path_link(host, info);
#endif
  return result;
}

// Lookup the leaf relative to the open directory, keeping overlay selection
// in the caller. Virtual symlinks have regular-file dirents on OHOS.
bool directory_entry(int fd, const char* name, const char* host, uint64_t inode, struct stat* info) {
  if (fstatat(fd, name, info, AT_SYMLINK_NOFOLLOW) || info->st_ino != inode) return false;
#if defined(MINE_HAS_VIRTUAL_LINKS)
  if (S_ISREG(info->st_mode)) apply_path_link(host, info);
#endif
  return true;
}

void link_stat(int fd, struct stat* info) {
#if defined(MINE_HAS_VIRTUAL_LINKS)
  if (S_ISREG(info->st_mode)) apply_link_stat(info, descriptor_target(fd, *info, nullptr, 0));
#endif
}

ssize_t readlink_fd(int fd, char (&target)[kMax]) {
  struct stat st{};
  if (fstat(fd, &st)) return -1;
  if (S_ISLNK(st.st_mode)) return ::readlinkat(fd, "", target, sizeof target);
#if defined(MINE_HAS_VIRTUAL_LINKS)
  if (S_ISREG(st.st_mode)) {
    const auto len = descriptor_target(fd, st, target, sizeof target);
    if (len > 0) return link_value(target, len, st);
    if (len < 0 && errno != ENODATA && errno != ENOTSUP) return -1;
  }
#endif
  errno = EINVAL;
  return -1;
}

ssize_t readlink(const char* host, char* target, size_t size) {
#if defined(MINE_HAS_VIRTUAL_LINKS)
  if (size == 0) {
    errno = EINVAL;
    return -1;
  }
  char value[kMax];
  ssize_t length = lgetxattr(host, kLinkAttribute, value, sizeof value);
  if (!preview_zone.empty() && length == ssize_t(kTemplateTime.size())) {
    struct stat st{};
    if (!::lstat(host, &st)) length = link_value(value, length, st);
  }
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
  invalidate_directories();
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

void names_changed(const char* source, const char* destination, bool directories) {
  // Check both physical paths, after firmlink translation. Do not infer
  // volume identity from the user-supplied pathname. Ambiguous paths,
  // other mounts, changes to Data itself and root resets flush everything.
  const auto data_child = [](const char* host) {
    if (!host || !g_root_len || !has_macos_firmlinks()) return false;
    std::string_view p(host);
    if (!p.starts_with(std::string_view(g_root, g_root_len))) return false;
    p.remove_prefix(g_root_len);
    constexpr std::string_view mount = kMacDataMount;
    return p.size() > mount.size() && within(p, mount) && absolute_components(p);
  };
  const bool data = data_child(source) && (!destination || data_child(destination));
  macstat::invalidate(data ? macstat::Change::DataNames : macstat::Change::All);
  if (directories && directory_epoch) directory_epoch->fetch_add(1, std::memory_order_release);
}

void invalidate_directories() {
  names_changed(nullptr, nullptr, true);
}

void configure_macos_firmlinks() {
  macstat::initialize();
  mactext::initialize();
  if (!directory_epoch) {
    void* p = mmap(nullptr, sizeof(std::atomic<uint64_t>), PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (p != MAP_FAILED) directory_epoch = new(p) std::atomic<uint64_t>(1);
  }
  invalidate_directories();
  g_macos_paths = true;
  g_firmlinks.clear();
  std::set<size_t> lengths;
  g_cryptex_mounts.clear();
  g_firmlink_names.clear();
  g_mount_parents.clear();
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
    if (::lstat(host.c_str(), &info) == 0 && S_ISDIR(info.st_mode)) {
      g_firmlinks.emplace(source, target);
      lengths.insert(source.size());
      g_firmlink_names.insert(source.substr(source.rfind('/') + 1));
      g_mount_parents.emplace(parent_key(source));
    }
  }
  // Preserve longest component match, including for nested Data mounts.
  g_firmlink_lengths.assign(lengths.rbegin(), lengths.rend());
  mac_volume::metadata.configure();
  shares.configure(g_root, g_firmlinks.contains("/Volumes") ?
                   std::string(g_root) + kMacDataMount + "/" + g_firmlinks.at("/Volumes") :
                   std::string(g_root) + "/Volumes");
  if (!shares.root.empty()) {
    g_mount_parents.emplace("/Volumes");
    g_firmlink_names.insert("Host");
    for (const auto& [name,directory] : shares.folders) {
      g_mount_parents.emplace(macshare::mount);
      g_firmlink_names.insert(name.substr(macshare::mount.size()+1));
    }
    ILOG(kLoad, "macOS Host share mounted folders=%zu",shares.folders.size());
  }
  ILOG(kLoad, "macOS Data firmlinks: %zu", g_firmlinks.size());
}

bool configure_preview_timezone(const char* zone) {
#if defined(MINE_HAS_VIRTUAL_LINKS)
  preview_zone.clear();
  if (!zone || !*zone || strlen(zone) > 96 || !has_macos_firmlinks()) return false;
  for (const char* c = zone; *c; ++c)
    if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') ||
          *c == '/' || *c == '_' || *c == '-' || *c == '+')) return false;
  const std::string target = std::string("/var/db/timezone/zoneinfo/") + zone;
  char host[kMax], canonical[kMax], value[kMax];
  if (!absolute_components(target) || resolve(target.c_str(), true, host, canonical) ||
      !within(canonical, "/usr/share/zoneinfo.default")) return false;
  int fd = open(host, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat st{};
  const bool valid = !fstat(fd, &st) && S_ISREG(st.st_mode) &&
                     read(fd, value, 4) == 4 && !memcmp(value, "TZif", 4);
  close(fd);
  if (!valid || resolve("/private/etc/localtime", false, host) ||
      ::lstat(host, &zone_link) || !S_ISREG(zone_link.st_mode) ||
      lgetxattr(host, kLinkAttribute, value, sizeof value) != ssize_t(kTemplateTime.size()) ||
      memcmp(value, kTemplateTime.data(), kTemplateTime.size())) return false;
  preview_zone = target;
  return true;
#else
  return false;
#endif
}

bool has_tlv_runtime() { return !g_tlv_root.empty(); }
bool has_cxx_runtime() { return g_cxx_runtime; }
bool has_objc_runtime() { return g_objc_runtime; }
bool has_source_runtime() { return g_source_runtime; }
bool has_monitor_runtime() { return g_monitor_runtime; }
bool has_video_runtime() { return g_video_runtime; }
bool has_audio_runtime() { return g_audio_runtime; }
bool has_notification_runtime() { return g_notification_runtime; }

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
    const auto tlv = std::string(resource_dir) + "/mine-tlv";
    if (native_gpu && immutable(tlv, true) && immutable(tlv + "/minetlv.dylib", false) &&
        immutable(tlv + "/minetlv_register.dylib", false) &&
        immutable(tlv + "/minetlv_call.dylib", false)) {
      g_tlv_root = tlv;
      g_objc_runtime = immutable(tlv + "/swapabi.dylib", false) &&
                       immutable(tlv + "/swapcall.dylib", false) &&
                       immutable(tlv + "/swapregister.dylib", false);
      if (g_objc_runtime) ILOG(kLoad, "macOS ARM64 Class methods mounted read-only HAP resources");
      g_notification_runtime = g_objc_runtime && immutable(tlv + "/noteabi.dylib", false) &&
                               immutable(tlv + "/notecall.dylib", false) &&
                               immutable(tlv + "/noteregister.dylib", false);
      if (g_notification_runtime) ILOG(kLoad, "macOS ARM64 Center mounted read-only HAP resources");
      g_source_runtime = immutable(tlv + "/cfabi.dylib", false) &&
                         immutable(tlv + "/sourcecall.dylib", false) &&
                         immutable(tlv + "/sourceregister.dylib", false);
      if (g_source_runtime) ILOG(kLoad, "macOS ARM64 CF sources mounted read-only HAP resources");
      g_video_runtime = immutable(tlv + "/vtabi.dylib", false) &&
                        immutable(tlv + "/vtregister.dylib", false) &&
                        immutable(tlv + "/vtnative.dylib", false);
      g_audio_runtime = immutable(tlv + "/auabi.dylib", false) &&
                        immutable(tlv + "/caabi.dylib", false) &&
                        immutable(tlv + "/auregister.dylib", false);
      g_monitor_runtime = g_notification_runtime && immutable(tlv + "/pathabi.dylib", false) &&
                          immutable(tlv + "/pathcall.dylib", false) &&
                          immutable(tlv + "/pathregister.dylib", false);
      if (g_monitor_runtime) ILOG(kLoad, "macOS ARM64 Connection monitor mounted read-only HAP resources");
      g_cxx_runtime = immutable(tlv + "/cxx.so", false) &&
                      immutable(tlv + "/libmine_static_key.dylib", false);
      if (g_cxx_runtime) ILOG(kLoad, "macOS ARM64 C++ mounted read-only HAP resources");
      ILOG(kLoad, "macOS ARM64 TLV mounted read-only HAP resources");
    }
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

// prepare_boot.py installs this OS Cryptex library a second time at the
// traditional /usr/lib path. Only alias identical imported regular files.
// The native manifest remains the sole source for the original ARM64e slice.
static bool identical_imports(const std::string& left, const std::string& right) {
  struct stat a{}, b{};
  if (path::lstat(left.c_str(), &a) || path::lstat(right.c_str(), &b) ||
      !S_ISREG(a.st_mode) || !S_ISREG(b.st_mode) || a.st_size <= 0 ||
      a.st_size != b.st_size) return false;
  std::ifstream first(left, std::ios::binary), second(right, std::ios::binary);
  char x[4096], y[4096];
  for (off_t remaining = a.st_size; remaining > 0;) {
    const size_t n = remaining > static_cast<off_t>(sizeof x) ? sizeof x : size_t(remaining);
    if (!first.read(x, n) || !second.read(y, n) || memcmp(x, y, n)) return false;
    remaining -= n;
  }
  return true;
}

void configure_macos_images(const char* cache) {
  if (!cache || cache[0] != '/') fatal("missing native cache directory");
  char resolved[kMax];
  if (!realpath(cache, resolved)) fatal("cannot resolve native cache");
  const std::string dir = std::string(resolved) + "/images";
  std::ifstream input(dir + "/images.txt");
  size_t count;
  if (!(input >> count) || count > 65536 || input.get() != '\n') fatal("invalid image count");
  if (!g_images.empty()) fatal("native images already configured");
  g_images.reserve(count + 1);
  g_image_names.reserve(count);
  g_image_parents.reserve(count + 1);
  constexpr size_t block = 64 * 1024;
  static_assert(kMax <= block);
  size_t used = block;
  auto store = [&](const std::string& name) -> std::string_view {
    // Only called after the length and path checks below. Each view owns
    // its trailing NUL so reverse lookup can return a persistent C string.
    if (name.size() + 1 > block - used) {
      g_image_blocks.emplace_back(new char[block]);
      used = 0;
    }
    char* out = g_image_blocks.back().get() + used;
    memcpy(out, name.c_str(), name.size() + 1);
    used += name.size() + 1;
    return {out, name.size()};
  };
  auto add = [&](const std::string& guest, const std::string& host, uint64_t size) {
    struct stat info{};
    if (guest.size() >= kMax || host.size() >= kMax || !absolute_components(guest) ||
        on_macos_data(guest.c_str()) || within(guest, "/dev") || !size ||
        ::lstat(host.c_str(), &info) != 0 || !S_ISREG(info.st_mode) ||
        uint64_t(info.st_size) != size)
      fatal("invalid native image %s", guest.c_str());
    const auto key = store(guest);
    const auto value = store(host);
    g_images.emplace_back(key, value);
    g_image_names.emplace_back(value, key);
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
  finish_index(g_images);
  finish_index(g_image_names);
  if (input.peek() != EOF || !image_lookup(g_images, "/sbin/launchd") ||
      !image_lookup(g_images, "/usr/libexec/xpcproxy") || !image_lookup(g_images, "/usr/lib/dyld"))
    fatal("incomplete native executable set");
  static constexpr char session_lib[] = "/usr/lib/libLaunchServicesSupport.dylib";
  const std::string original = std::string("/System/Volumes/Preboot/Cryptexes/OS") + session_lib;
  const char* entry = image_lookup(g_images, original);
  if (entry && !image_lookup(g_images, session_lib) &&
      identical_imports(std::string(g_root) + session_lib, std::string(g_root) + original)) {
    const ImagePaths::value_type alias{session_lib, entry};
    g_images.insert(std::lower_bound(g_images.begin(), g_images.end(), alias), alias);
    ILOG(kLoad, "native PAC session library: %s", session_lib);
  }
  for (const auto& item : g_images) g_image_parents.emplace_back(parent_key(item.first));
  std::sort(g_image_parents.begin(), g_image_parents.end());
  g_image_parents.erase(std::unique(g_image_parents.begin(), g_image_parents.end()), g_image_parents.end());
  ILOG(kLoad, "native PAC images: %zu", g_images.size());
}

bool directory_has_images(const char* directory) {
  const std::string_view key(directory);
  // The manifest indexes Preboot, not the visible alias. Resolve each
  // visible child normally, including the Cryptex mount point itself.
  if (within(key, "/System/Cryptexes")) return true;
  return std::binary_search(g_image_parents.begin(), g_image_parents.end(), key);
}

bool directory_has_mounts(const char* directory) {
  return g_mount_parents.find(std::string_view(directory)) != g_mount_parents.end();
}

const char* image_host_path(const char* guest) {
  if (g_images.empty()) return nullptr;
  // The immutable native-image manifest uses Preboot names. A validated
  // Cryptex mount keeps its public path throughout resolve(), so use its
  // backing name only for this lookup, without changing guest identity.
  std::string_view key(guest);
  char canonical[kMax];
  if (key.starts_with("/System/Cryptexes/")) {
    for (const auto& [mount, backing] : g_cryptex_mounts) {
      if (!within(key, mount)) continue;
      auto relative = key.substr(mount.size());
      if (backing.size() + relative.size() > sizeof canonical) return nullptr;
      memcpy(canonical, backing.data(), backing.size());
      memcpy(canonical + backing.size(), relative.data(), relative.size());
      key = std::string_view(canonical, backing.size() + relative.size());
      break;
    }
  }
  return image_lookup(g_images, key);
}

const char* image_guest_path(const char* host) {
  return image_lookup(g_image_names, host);
}

bool protected_resource(const char* host) {
  if (shares.anchor(host)) return true;
  return ((!g_tlv_root.empty() && within(host, g_tlv_root)) ||
          (!g_gpu_bundle.empty() && within(host, g_gpu_bundle)) ||
          (!g_decoder_profile.empty() && g_decoder_profile == host)) &&
         access(host, W_OK) != 0 && (errno == EACCES || errno == EROFS);
}

bool resource_guest_path(const char* host, char* out) {
  if (shares.reverse(host,out,kMax)) return true;
  if (const char* image = image_guest_path(host)) {
    strcpy(out, image);
    return true;
  }
  if (!g_decoder_profile.empty() && g_decoder_profile == host) {
    static_assert(sizeof(kDecoderProfile) <= kMax);
    memcpy(out, kDecoderProfile, sizeof(kDecoderProfile));
    return true;
  }
  if (!g_tlv_root.empty() && within(host, g_tlv_root)) {
    const int n = snprintf(out, kMax, "%.*s%s", static_cast<int>(kTlvRoot.size()),
                           kTlvRoot.data(), host + g_tlv_root.size());
    return n >= 0 && n < static_cast<int>(kMax);
  }
  if (g_gpu_bundle.empty() || !within(host, g_gpu_bundle)) return false;
  const int n = snprintf(out, kMax, "%.*s%s", static_cast<int>(kGpuBundle.size()),
                         kGpuBundle.data(), host + g_gpu_bundle.size());
  return n >= 0 && n < static_cast<int>(kMax);
}

// Reverse only a configured same-name Data mount. A volume prefix on
// its own is not proof that the path also exists in the merged view.
const char* logical_guest_path(const char* guest) {
  if (g_firmlinks.empty() || !within(guest, kMacDataMount)) return guest;
  const auto* relative = guest + sizeof(kMacDataMount) - 1;
  const auto link = matching_firmlink(relative);
  if (link == g_firmlinks.end() ||
      std::string_view(link->first).substr(1) != link->second) return guest;
  return relative;
}

bool physical_guest_path(const char* guest, char* out) {
  const auto link = matching_firmlink(guest);
  if (link == g_firmlinks.end()) {
    if (strlen(guest) >= kMax) return false;
    strcpy(out, guest);
    return true;
  }
  int n = snprintf(out, kMax, "%s/%s%s", kMacDataMount, link->second.c_str(),
                   guest + link->first.size());
  return n >= 0 && n < static_cast<int>(kMax);
}

void mount_cryptex(const char* mount, const char* backing) {
  g_cryptex_mounts.emplace(mount, backing);
  g_mount_parents.emplace(parent_key(mount));
  g_firmlink_names.insert(strrchr(mount, '/') + 1);
  invalidate_directories();
}

bool firmlink_name(const char* name) {
  return g_firmlink_names.find(name) != g_firmlink_names.end();
}

bool firmlink_entry(const char* guest, char* host, struct stat* info) {
  // The read-only stub and Data target have different inode numbers.
  // Resolve just exact mount entries. Never cache metadata across changes.
  if (!(has_host_share() && (std::string_view(guest) == macshare::mount || shares.folders.contains(guest))) &&
      g_firmlinks.find(guest) == g_firmlinks.end() &&
      g_cryptex_mounts.find(guest) == g_cryptex_mounts.end()) return false;
  return !resolve(guest, false, host) && !path::lstat(host, info) && S_ISDIR(info->st_mode);
}

bool has_macos_firmlinks() { return !g_firmlinks.empty(); }
bool has_host_share() { return !shares.root.empty(); }

bool on_macos_data(const char* guest) {
  if (has_host_share() && within(guest,macshare::mount)) return false;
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
void clear_thread_cwd() { thread_cwd.clear(); }

static void adopt_cwd() {
  if (thread_cwd.empty()) return;
  strcpy(g_cwd, thread_cwd.c_str());
  clear_thread_cwd();
}

pid_t fork_with_cwd(pid_t (*run)()) {
  // The lock is process-private. Serialize the copy with process-wide chdir
  // so neither the child nor a subsequent relative lookup sees a torn path.
  pid_t pid;
  int saved;
  {
    Hold hold(cwd_lock);
    pid = run();
    saved = errno;
    if (!pid) adopt_cwd();
  }
  errno = saved;
  return pid;
}

void adopt_exec_cwd() {
  // Only the calling thread remains. Apply its directory before file actions.
  new (&cwd_lock) Lock();
  adopt_cwd();
}

static int set_directory(const char* resolved, bool thread_only) {
  if (thread_only) thread_cwd = resolved;
  else {
    Hold hold(cwd_lock);
    strcpy(g_cwd, resolved);
  }
  return 0;
}

// fd_guest_path derives the physical directory from /proc/self/fd, so its
// parent components have already been resolved. Reuse it only if mapping
// the name back into this macOS volume still names that exact directory.
// Virtual mounts, deleted entries and renamed paths retain the full walk.
bool directory_mapping(int fd, const char* guest, char* mapped, uint64_t* inode) {
  if (g_macos_paths && absolute_components(guest) &&
      !within(guest, "/dev") && !within(guest, "/.resolve") && !within(guest, "/.nofollow")) {
    struct stat opened{}, named{};
    if (to_host(guest, mapped) && !strncmp(mapped, g_root, g_root_len) &&
        !strcmp(mapped + g_root_len, guest) &&
        !fstat(fd, &opened) && S_ISDIR(opened.st_mode) &&
        !::lstat(mapped, &named) && S_ISDIR(named.st_mode) &&
        named.st_dev == opened.st_dev && named.st_ino == opened.st_ino) {
      if (inode) *inode = opened.st_ino;
      return true;
    }
  }
  return false;
}

int directory_name(int fd, const char* guest, char* resolved) {
  char mapped[kMax];
  if (directory_mapping(fd, guest, mapped)) {
    strcpy(resolved, guest);
    return 0;
  }
  struct stat opened{}, named{};
  if (fstat(fd, &opened)) return darwin::err(errno);
  if (!S_ISDIR(opened.st_mode)) return darwin::ENOTDIR_;
  if (!guest || guest[0] != '/') return darwin::EBADF_;
  if (int e = resolve(guest, true, mapped, resolved)) return e;
  if (stat(mapped, &named)) return darwin::err(errno);
  if (named.st_dev != opened.st_dev || named.st_ino != opened.st_ino) return darwin::ENOENT_;
  return 0;
}

int chdir_fd(int fd, const char* guest, bool thread_only) {
  char resolved[kMax];
  if (int e = directory_name(fd, guest, resolved)) return e;
  return set_directory(resolved, thread_only);
}

int chdir(const char* guest, bool thread_only) {
  char host[kMax], resolved[kMax];
  if (int e = resolve(guest, true, host, resolved)) return e;
  struct stat st;
  if (stat(host, &st) != 0) return darwin::err(errno);
  if (!S_ISDIR(st.st_mode)) return darwin::ENOTDIR_;
  return set_directory(resolved, thread_only);
}

int resolve(const char* guest, bool follow_last, char* host_out, char* guest_out,
            const char* base, struct stat* final_stat) {
  if (final_stat) final_stat->st_mode = 0;
  // pending: the rest of the path still to walk; out: the resolved guest prefix.
  char pending[kMax], out[kMax], link[kMax], tmp[kMax];
  // A stat request can carry a null path (Finder opening Quick Look).
  // Match the *at entry points before constructing a string view.
  if (!guest) return darwin::EFAULT_;
  const size_t length = strnlen(guest, kMax);
  if (length == kMax) return darwin::ENAMETOOLONG_;
  if (!length) return darwin::ENOENT_;
  std::string_view path(guest, length);
  unsigned flags = 0;
  if (g_macos_paths) {
    if (int error = lookup_prefix(path, flags)) return error;
  }
  memcpy(pending, path.data(), path.size() + 1);
  size_t olen;
  if (path.front() == '/') {
    out[0] = '/'; out[1] = 0; olen = 1;
  } else if (base || !thread_cwd.empty()) {
    const char* b = base ? base : thread_cwd.c_str();
    olen = strlen(b);
    if (olen >= kMax) return darwin::ENAMETOOLONG_;
    memcpy(out, b, olen + 1);
  } else {
    Hold hold(cwd_lock);
    olen = strlen(g_cwd);
    memcpy(out, g_cwd, olen + 1);
  }
  int links = 0;
  size_t pos = 0;
  bool cacheable = directory_epoch && !flags && path.front() == '/' && !within(path, "/dev") &&
                   !within(path,macshare::mount);
  const uint64_t epoch = cacheable ? directory_epoch->load(std::memory_order_acquire) : 0;
  size_t known = 0;
  if (cacheable) {
    // A verified directory chain also proves its ancestors. Bundle scans
    // walk back up the same hierarchy. Only reuse whole components up
    // to the parent, never the queried leaf (even with trailing slashes).
    const size_t last = path.find_last_not_of('/');
    const size_t parent = last == path.npos ? 0 : path.rfind('/', last);
    for (unsigned i = 0; known < parent && i < kParents; ++i) {
      const auto& p = parents[(newest + kParents - i) % kParents];
      if (p.epoch != epoch || p.length <= known) continue;
      const size_t n = p.length < parent ? p.length : parent;
      if (path[n] == '/' && (n == p.length || p.name[n] == '/') &&
          !memcmp(path.data(), p.name, n)) known = n;
    }
    if (known) {
      olen = pos = known;
      memcpy(out, path.data(), known);
      out[known] = 0;
    }
  }
  const size_t reused = known;
  while (true) {
    while (pending[pos] == '/') ++pos;
    if (!pending[pos]) break;
    size_t end = pos;
    while (pending[end] && pending[end] != '/') ++end;
    size_t n = end - pos;
    bool last = true;
    for (size_t k = end; pending[k]; ++k)
      if (pending[k] != '/') { last = false; break; }
    if (cacheable && (pos != olen + (olen != 1) || (n == 1 && pending[pos] == '.') ||
                      (n == 2 && pending[pos] == '.' && pending[pos+1] == '.')))
      cacheable = false;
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
    if (path::lstat(tmp, &st) != 0) { cacheable = false; continue; }
    if (!last && cacheable) {
      if (S_ISDIR(st.st_mode) && olen < sizeof parents[0].name) known = olen;
      else cacheable = false;
    }
    if (last && final_stat && !S_ISLNK(st.st_mode)) *final_stat = st;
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
  if (known > reused) {
    newest = (newest + 1) % kParents;
    auto& entry = parents[newest];
    memcpy(entry.name, path.data(), known);
    entry.name[known] = 0;
    entry.length = known;
    entry.epoch = epoch;
  }
  if (guest_out) memcpy(guest_out, out, olen + 1);
  // Device nodes are the host's (null, zero, random, urandom, tty, ...).
  if (final_stat && within(out, "/dev")) final_stat->st_mode = 0;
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
    if (final_stat) final_stat->st_mode = 0;
    strcpy(host_out, image);
    return 0;
  }
  if (!to_host(out, host_out)) return darwin::ENAMETOOLONG_;
  ILOG(kPath, "path %s -> %s", guest, host_out);
  return 0;
}

}  // namespace idroid::path
