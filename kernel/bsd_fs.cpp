// SPDX-License-Identifier: GPL-3.0-or-later

// File system calls beyond open/read/write: statfs and the mount table, directories and
// links, ownership and modes, times, extended attributes (host user.* attributes),
// getattrlist, pipes, process groups and credentials.
#include <algorithm>
#include <array>
#include <climits>
#include <map>
#include <new>
#include <string>
#include <string_view>
#include <vector>
#include <span>
#include <poll.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/time.h>
#include <sys/xattr.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>

#include "darwin.h"
#include "mac_apps.h"
#include "vm.h"
#include "log.h"
#include "memobj.h"
#include "path.h"
#include "mac_pipe.h"
#include "ipc.h"
#include "mac_poll.h"
#include "mac_stat.h"
#include "mac_volume_flags.h"
#include "mac_local_services.h"
#include "loader.h"
#include "setup_disk.h"
#include "system_jobs.h"
#include "trap.h"
#include "proc.h"
#include "shm.h"
#include "gen/trap_names.inc"

namespace idroid { extern char g_exe_path[1024]; }
namespace idroid::trap {
namespace {

using namespace idroid::gen;
namespace d = idroid::darwin;

template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }
const char* gstr(uint64_t addr) { return reinterpret_cast<const char*>(addr); }
Sys host(long r) { return r < 0 ? Sys::fail(d::err(errno)) : Sys::ok(static_cast<uint64_t>(r)); }

// ---- mounts ---------------------------------------------------------------------------

struct Mount {
  const char* on;
  const char* type;
  const char* from;
  uint32_t flags;
  int32_t fsid;
  const char* backing = nullptr;
};
// MNT_RDONLY 0x1, NOSUID 0x8, NODEV 0x10, LOCAL 0x1000, ROOTFS 0x4000, DOVOLFS 0x8000,
// DONTBROWSE 0x100000, JOURNALED 0x800000, SNAPSHOT 0x40000000
constexpr Mount kIosMounts[] = {
    {"/", "apfs", "com.apple.os.update-0000000000000000@/dev/disk0s1s1", 0x1 | 0x1000 | 0x4000 | 0x8000 | 0x800000 | 0x40000000, 0x1000001},
    {"/dev", "devfs", "devfs", 0x1000 | 0x100000, 0x2000002},
    {"/private/var", "apfs", "/dev/disk0s1s2", 0x8 | 0x10 | 0x1000 | 0x8000 | 0x800000, 0x1000002},
    {"/private/preboot", "apfs", "/dev/disk0s1s3", 0x8 | 0x10 | 0x1000 | 0x8000 | 0x800000, 0x1000003},
    {"/System/Cryptexes/OS", "apfs", "/dev/disk2s1", 0x1 | 0x8 | 0x10 | 0x1000 | 0x8000 | 0x100000, 0x1000004},
};

constexpr Mount kMacMounts[] = {
    {"/", "bindfs", "system-directory", 0x1 | 0x8 | 0x10 | 0x1000 | 0x4000, 0x1000001},
    kIosMounts[1],  // /dev
    {"/System/Volumes/Preboot", "apfs", "/dev/disk0s1s3",
     0x8 | 0x10 | 0x1000 | 0x8000 | 0x100000 | 0x800000, 0x1000005},
    {path::kMacDataMount, "apfs", "/dev/disk0s1s2", 0x8 | 0x10 | 0x1000, 0x1000006},
    {"/System/Cryptexes/OS", "apfs", "/dev/disk2s1",
     0x1 | 0x8 | 0x10 | 0x1000 | 0x8000 | 0x100000, 0x1000007,
     "/System/Volumes/Preboot/Cryptexes/OS"},
    {"/System/Cryptexes/App", "apfs", "/dev/disk3s1",
     0x1 | 0x8 | 0x10 | 0x1000 | 0x8000 | 0x100000, 0x1000008,
     "/System/Volumes/Preboot/Cryptexes/App"},
    {"/Volumes/Host", "bindfs", "Host", 0x2 | 0x8 | 0x10 | 0x1000, 0x1000009},
};
constexpr const Mount& kMacSystem = kMacMounts[0];
constexpr const Mount& kMacPreboot = kMacMounts[2];
constexpr const Mount& kMacData = kMacMounts[3];
constexpr const Mount& kMacOsCryptex = kMacMounts[4];
constexpr const Mount& kMacAppCryptex = kMacMounts[5];
bool g_mac_system = false;
bool g_mac_preboot = false;
bool g_mac_os_cryptex = false;
bool g_mac_app_cryptex = false;

std::span<const Mount> mount_table() {
  // The macOS root uses its own mount paths. The iOS Preboot and Cryptex
  // entries would advertise volumes that cannot be opened in this root.
  return g_mac_system ? std::span<const Mount>(kMacMounts) : std::span<const Mount>(kIosMounts);
}

// Retain the existing stable volume identifiers of the directory-backed mounts.
static void mount_uuid(const Mount& mount, uint8_t out[16]) {
  memset(out, 0, 16);
  out[0] = static_cast<uint8_t>(mount.fsid);
}

bool mount_active(const Mount& mount) {
  if (&mount == &kMacPreboot) return g_mac_preboot;
  if (&mount == &kMacData) return path::has_macos_firmlinks();
  if (&mount == &kMacOsCryptex) return g_mac_os_cryptex;
  if (&mount == &kMacAppCryptex) return g_mac_app_cryptex;
  if (&mount == &kMacMounts[6]) return path::has_host_share();
  return true;
}

const Mount& mount_of(const char* guest) {
  if (path::on_macos_data(guest)) return kMacData;
  const auto mounts = mount_table();
  const Mount* best = &mounts.front();
  size_t best_len = 1;
  for (const auto& mount : mounts) {
    if (!mount_active(mount)) continue;
    // Guest traversal uses the visible mount; file descriptors and direct
    // Preboot queries can still name the backing directory.
    const auto match = [&](const char* prefix) {
      const size_t len = strlen(prefix);
      if (len > best_len && strncmp(guest, prefix, len) == 0 && (guest[len] == 0 || guest[len] == '/')) {
        best = &mount;
        best_len = len;
      }
    };
    match(mount.on);
    if (mount.backing) match(mount.backing);
  }
  return *best;
}

// The same directory is visible at the logical and backing mount paths.
bool volume_root(const Mount& m, const char* guest) {
  return !strcmp(guest, m.on) || (!guest[0] && !m.on[1]) || (m.backing && !strcmp(guest, m.backing));
}

// FSNode correlates getattrlist's fsid with the mount table. Both
// words have to match, including the synthetic system directory.
int32_t mount_type(const Mount& m) {
  // A zero VFS type is reserved. Use a distinct virtual registration
  // number for the read-only directory mount, separate from Data.
  return strcmp(m.type, "apfs") == 0 ? 0x1a : strcmp(m.type, "devfs") == 0 ? 0x13 : 0x1b;
}

void fill_statfs(const Mount& m, const char* host_path, uint8_t* out) {
  memset(out, 0, 2168);
  struct statfs hs{};
  statfs(host_path, &hs);
  uint32_t bsize = 4096;
  int32_t iosize = 1 << 20;
  uint64_t blocks = hs.f_blocks * hs.f_bsize / bsize, bfree = hs.f_bfree * hs.f_bsize / bsize,
           bavail = hs.f_bavail * hs.f_bsize / bsize, files = hs.f_files, ffree = hs.f_ffree;
  memcpy(out + 0, &bsize, 4);
  memcpy(out + 4, &iosize, 4);
  memcpy(out + 8, &blocks, 8);
  memcpy(out + 16, &bfree, 8);
  memcpy(out + 24, &bavail, 8);
  memcpy(out + 32, &files, 8);
  memcpy(out + 40, &ffree, 8);
  int32_t fsid[2] = {m.fsid, mount_type(m)};
  memcpy(out + 48, fsid, 8);
  uint32_t type = static_cast<uint32_t>(fsid[1]), flags = m.flags;
  memcpy(out + 60, &type, 4);
  memcpy(out + 64, &flags, 4);
  strncpy(reinterpret_cast<char*>(out + 72), m.type, 15);
  strncpy(reinterpret_cast<char*>(out + 88), m.on, 1023);
  strncpy(reinterpret_cast<char*>(out + 1112), m.from, 1023);
}

int fd_physical_guest_path(int fd, char* out) {
  char proc[64], host_path[path::kMax];
  snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(proc, host_path, sizeof host_path - 1);
  if (n <= 0) return d::EBADF_;
  host_path[n] = 0;
  if (path::resource_guest_path(host_path, out)) return 0;
  size_t rl = strlen(path::root());
  if (strncmp(host_path, path::root(), rl) == 0) strcpy(out, host_path[rl] ? host_path + rl : "/");
  else strcpy(out, host_path);
  return 0;
}

int fd_guest_path(int fd, char* out) {
  if (const char* job_path = system_jobs::guest_path(fd)) {
    strcpy(out, job_path);
    return 0;
  }
  return fd_physical_guest_path(fd, out);
}

// The physical mount root already ends in '/'. Bulk entries must use
// the same path as individual lookups before testing inode metadata.
size_t bulk_parent_length(const char* dir) {
  const size_t n = strlen(dir);
  return n && dir[n-1] == '/' ? n - 1 : n;
}

// (dirfd, path) -> host path, guest path.
int at(int64_t dirfd, uint64_t p, bool follow, char* host_out, char* guest_out = nullptr,
       struct stat* resolved = nullptr) {
  const char* g = gstr(p);
  if (!g) return d::EFAULT_;
  if (g[0] == '/' || static_cast<int32_t>(dirfd) == d::AT_FDCWD_)
    return path::resolve(g, follow, host_out, guest_out, nullptr, resolved);
  char base[path::kMax];
  if (int e = fd_guest_path(static_cast<int>(dirfd), base)) return e;
  return path::resolve(g, follow, host_out, guest_out, base, resolved);
}

// File references from CarbonCore and CoreServices. Keep a bounded
// process-local hint table. A pathname is never authoritative: resolve it
// again and check both mount and inode before returning it to fsgetpath.
struct FileHint {
  std::atomic_flag busy = ATOMIC_FLAG_INIT;
  uint16_t bytes;
  uint32_t dev;
  uint64_t ino;
  static constexpr size_t capacity = 1024;
  char head[112];
};
// LaunchServices, Finder and Dock exchange directory IDs across processes.
// Build this small read-only index before launchd forks. Only direct children
// of the shipped application and extension directories are eligible.
using BundleKey = std::pair<uint32_t, uint64_t>;
std::map<BundleKey, std::string> bundle_paths;

void index_system_bundles() {
  bundle_paths.clear();
  for (const char* base : {"/System/Applications", "/System/Applications/Utilities",
                           "/System/Library/CoreServices", "/System/Library/ExtensionKit/Extensions",
                           "/System/Cryptexes/App/System/Applications"}) {
    char host[path::kMax], canonical[path::kMax];
    if (path::resolve(base, false, host, canonical)) continue;
    const Mount& mount = mount_of(canonical);
    if (&mount != &kMacSystem && &mount != &kMacAppCryptex) continue;
    struct stat st{};
    if (path::lstat(host, &st) || !S_ISDIR(st.st_mode)) continue;
    bundle_paths.emplace(BundleKey{mount.fsid, st.st_ino}, base);
    DIR* dir = opendir(host);
    if (!dir) continue;
    while (dirent* e = readdir(dir)) {
      std::string_view name(e->d_name);
      if (!name.ends_with(".app") && !name.ends_with(".appex") &&
          !name.ends_with(".bundle")) continue;
      if (fstatat(dirfd(dir), e->d_name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISDIR(st.st_mode))
        continue;
      bundle_paths.emplace(BundleKey{mount.fsid, st.st_ino}, std::string(base) + "/" + e->d_name);
    }
    closedir(dir);
  }
  ILOG(kLoad, "macOS indexed bundle directories: %zu", bundle_paths.size());
}

// Only these attributes can be produced from a directory snapshot without
// reading ownership, mode, timestamps or extended metadata.
bool bundle_identity_request(const uint32_t (&al)[6]) {
  constexpr uint32_t identity = 0xa0000000u | 0x06000000u | 0x40ffu;  // identity and optional FinderInfo
  // Extended LINKID, REALDEVID and REALFSID use the same inode and mount.
  return !(al[1] & ~identity) && !(al[2] | al[3] | al[4] | (al[5] & ~0xd0u));
}

// Only direct children are enumerated. Reuse the parent mount if no
// child can switch volumes, including Preboot aliases of a Cryptex.
// Exclude firmlink parents and unverified or non-canonical directories.
const Mount* directory_mount(std::string_view dir, const Mount& parent, bool redirects) {
  if (redirects || !dir.starts_with('/') || dir.ends_with('/') ||
      dir.find("//") != dir.npos || dir.find("/./") != dir.npos ||
      dir.find("/../") != dir.npos || dir.ends_with("/.") || dir.ends_with("/.."))
    return nullptr;
  const auto child = [&](std::string_view path) {
    return path.substr(0, path.rfind('/')) == dir;
  };
  for (const auto& m : mount_table())
    if (child(m.on) || (m.backing && child(m.backing))) return nullptr;
  return &parent;
}

// Called with the verified directory_mount after excluding redirected entries.
// Match only the two system application lists, never writable /Applications
// or files inside application bundles. The first FinderInfo lookup stays live.
bool immutable_listing(std::string_view directory, const Mount* mount) {
  return mount == &kMacSystem && (mount->flags & 1u) &&
         (directory.starts_with("/System/Library/") || directory == "/System/Applications" ||
          directory == "/System/Applications/Utilities");
}

// Use the identity captured by getdents for this batch only. The caller
// already matched the open directory to its name and handled native images
// and firmlinks. An OHOS virtual link is a regular-file dirent, so a client
// asking for OBJTYPE still needs the full link-aware lookup for DT_REG.
mode_t snapshot_kind(unsigned type, uint32_t common) {
  if (type == DT_DIR) return S_IFDIR;
  if (type == DT_LNK) return S_IFLNK;
  if (type == DT_REG && !(common & 0x8u)) return S_IFREG;
  return 0;
}

const Mount* dirent_identity(uint32_t dev, uint64_t ino, unsigned type, uint32_t common,
                             const char* guest, struct stat* st, const Mount* batch = nullptr) {
  if (ino <= 2 || !dev) return nullptr;
  const mode_t kind = snapshot_kind(type, common);
  if (!kind) return nullptr;
  const Mount& mount = batch ? *batch : mount_of(guest);
  if (uint32_t(mount.fsid) != dev) return nullptr;
  *st = {};
  st->st_ino = ino;
  st->st_mode = kind;
  return &mount;
}

// fork/exec inside the guest inherits one bounded mapping per boot. Keep
// ordinary documents private. Only retain guest paths in application and
// framework trees, and the directory entries at the top of the Data volume.
struct SharedHints {
  // One cache line for all four keys, then short paths. Keep the
  // remainder in a separate part of the same anonymous mapping so
  // common enumerations never fault in pages for long names.
  static constexpr size_t ways = 4, count = 512, head_size = sizeof(FileHint::head);
  struct alignas(64) Bucket {
    std::atomic_flag busy = ATOMIC_FLAG_INIT;
    uint8_t next = 0;
    uint16_t bytes[ways]{};
    uint32_t dev[ways]{};
    uint64_t ino[ways]{};
    alignas(64) char head[ways][head_size];

    size_t find(uint32_t volume, uint64_t id) const {
      for (size_t i = 0; i < ways; ++i)
        if (ino[i] == id && dev[i] == volume) return i;
      return ways;
    }
  } buckets[count];
  static_assert(sizeof(Bucket) == 512);
  char tails[count][ways][FileHint::capacity - head_size];

  Bucket& bucket(uint32_t dev, uint64_t ino) {
    return buckets[(dev ^ ino ^ (ino >> 32)) % std::size(buckets)];
  }
};
SharedHints* shared_hints = nullptr;

void init_shared_hints() {
  if (shared_hints) return;
  void* p = mmap(nullptr, sizeof(SharedHints), PROT_READ | PROT_WRITE,
                 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (p != MAP_FAILED) shared_hints = new (p) SharedHints;
}

// Canonicalise the backing path to the public mount spelling for fsgetpath.
// FSOPT_NOFIRMLINK is handled separately by the caller.
constexpr std::string_view system_roots[] = {
    "/System/Applications", "/System/Library/CoreServices", "/System/Library/ExtensionKit/Extensions",
    "/System/Library/Frameworks", "/System/Library/PrivateFrameworks"};
bool system_child(std::string_view name, bool include_roots) {
  for (auto root : system_roots) {
    if (!name.starts_with(root)) continue;
    if (name.size() == root.size()) return include_roots || root == "/System/Applications";
    if (name[root.size()] == '/') return true;
  }
  return false;
}
bool public_file(uint32_t dev, std::string_view& name, std::string_view& prefix) {
  prefix = {};
  if (dev == kMacData.fsid) {
    constexpr std::string_view data = path::kMacDataMount;
    if (name.starts_with(data)) name.remove_prefix(data.size());
    if (name == "/Users" || name == "/Library" || name == "/private") return true;
    if (name != "/Applications" && !name.starts_with("/Applications/") &&
        !idroid::mac_apps::user_bundle_hint(name)) return false;
  } else if (dev == kMacSystem.fsid || dev == kMacAppCryptex.fsid || dev == kMacOsCryptex.fsid) {
    if (dev != kMacSystem.fsid) {
      const auto& mount = dev == kMacAppCryptex.fsid ? kMacAppCryptex : kMacOsCryptex;
      prefix = mount.on;
      if (name.starts_with(mount.backing)) name.remove_prefix(strlen(mount.backing));
      else if (name.starts_with(prefix)) name.remove_prefix(prefix.size());
      else return false;
      if (name == "/System") return true;
    }
    if (!system_child(name, false)) return false;
  } else return false;
  return !name.ends_with('/') && !name.ends_with("/..") && !name.ends_with("/.") &&
         name.find("//") == name.npos && name.find("/../") == name.npos &&
         name.find("/./") == name.npos;
}

// Only the system volume has a fixed sharing policy for all siblings
// below /System. Data and Cryptex entries still need per-name mapping.
// Called only for a checked, single-mount directory. Its child is one
// getdents component, excluding "." and "..".
enum class HintScope { PerName, Local, System };
HintScope system_children(uint32_t dev, std::string_view dir) {
  if (dev != kMacSystem.fsid || !dir.starts_with("/System/")) return HintScope::PerName;
  // Match the same parent rules used by public_file. Include the roots
  // where only children (not the directory itself) can be published.
  return system_child(dir, true) ? HintScope::System : HintScope::Local;
}

// Use the length already known to the batch reader. The view may lose
// a mount prefix below, but always ends before the original terminator.
void publish_file(uint32_t dev, uint64_t ino, const char* guest, size_t length,
                  HintScope scope = HintScope::PerName) {
  if (!shared_hints || ino <= 2 || scope == HintScope::Local) return;
  std::string_view name(guest, length), prefix;
  if (scope != HintScope::System && !public_file(dev, name, prefix)) return;
  auto& b = shared_hints->bucket(dev, ino);
  const size_t bytes = prefix.size() + name.size() + 1;
  if (bytes > FileHint::capacity || prefix.size() > SharedHints::head_size ||
      b.busy.test_and_set(std::memory_order_acquire)) return;
  size_t slot = b.find(dev, ino);
  // Finder repeatedly enumerates the same public system directories.
  // Reuse the published short path without dirtying the two shared
  // path cache lines again. Keep alias and long-name writes intact.
  if (scope == HintScope::System && slot < SharedHints::ways &&
      bytes <= SharedHints::head_size && b.bytes[slot] == bytes &&
      !memcmp(b.head[slot], name.data(), bytes)) {
    b.busy.clear(std::memory_order_release);
    return;
  }
  if (slot == SharedHints::ways) {
    slot = b.next;
    b.next = (slot + 1) % SharedHints::ways;
    b.dev[slot] = dev;
    b.ino[slot] = ino;
  }
  b.bytes[slot] = static_cast<uint16_t>(bytes);
  const size_t first = std::min(bytes, SharedHints::head_size);
  if (!prefix.empty()) memcpy(b.head[slot], prefix.data(), prefix.size());
  memcpy(b.head[slot] + prefix.size(), name.data(), first - prefix.size());
  if (bytes > first)
    memcpy(shared_hints->tails[&b - shared_hints->buckets][slot],
           name.data() + (first - prefix.size()), bytes - first);
  b.busy.clear(std::memory_order_release);
}

void publish_file(uint32_t dev, uint64_t ino, const char* guest) {
  publish_file(dev, ino, guest, strlen(guest));
}

bool shared_file(uint32_t dev, uint64_t ino, char* out) {
  if (!shared_hints) return false;
  auto& b = shared_hints->bucket(dev, ino);
  if (b.busy.test_and_set(std::memory_order_acquire)) return false;
  const size_t slot = b.find(dev, ino);
  const size_t bytes = slot < SharedHints::ways ? b.bytes[slot] : 0;
  bool hit = bytes && bytes <= FileHint::capacity;
  if (hit) {
    const size_t first = std::min(bytes, SharedHints::head_size);
    memcpy(out, b.head[slot], first);
    if (bytes > first)
      memcpy(out + first, shared_hints->tails[&b - shared_hints->buckets][slot], bytes - first);
    hit = out[bytes - 1] == 0;
  }
  b.busy.clear(std::memory_order_release);
  return hit;
}

// The hot part of all 128 local slots fits in 16 KiB. Only longer
// paths write the tail pages after fork. A slot lock covers both parts.
alignas(4096) FileHint file_hints[128];
static_assert(sizeof(file_hints) == 16384);
char file_tails[128][FileHint::capacity - sizeof(FileHint::head)];
FileHint& file_hint(uint32_t dev, uint64_t ino) {
  return file_hints[(dev ^ ino ^ (ino >> 32)) % std::size(file_hints)];
}
bool local_file(uint32_t dev, uint64_t ino, char* out) {
  auto& h = file_hint(dev, ino);
  if (h.busy.test_and_set(std::memory_order_acquire)) return false;
  const bool hit = h.bytes && h.dev == dev && h.ino == ino;
  if (hit) {
    const size_t first = std::min<size_t>(h.bytes, sizeof h.head);
    memcpy(out, h.head, first);
    if (h.bytes > first) memcpy(out + first, file_tails[&h-file_hints], h.bytes - first);
  }
  h.busy.clear(std::memory_order_release);
  return hit;
}
void remember_file(uint32_t dev, uint64_t ino, const char* path, size_t n,
                   HintScope scope = HintScope::PerName) {
  if (ino <= 2 || path[0] != '/') return;
  publish_file(dev, ino, path, n, scope);
  FileHint& h = file_hint(dev, ino);
  if (n >= FileHint::capacity || h.busy.test_and_set(std::memory_order_acquire)) return;
  h.dev = dev;
  h.ino = ino;
  h.bytes = static_cast<uint16_t>(n + 1);
  const size_t first = std::min<size_t>(h.bytes, sizeof h.head);
  memcpy(h.head, path, first);
  if (h.bytes > first) memcpy(file_tails[&h-file_hints], path + first, h.bytes - first);
  h.busy.clear(std::memory_order_release);
}

void remember_file(uint32_t dev, uint64_t ino, const char* path) {
  if (path) remember_file(dev, ino, path, strlen(path));
}

// ---- getattrlist ------------------------------------------------------------------------

struct AttrOut {
  uint8_t* buf;
  uint32_t cap;
  uint32_t fixed;  // write position of fixed-size attributes
  uint32_t var;    // write position of variable data (after all fixed ones)
  bool overflow;
  void put(const void* p, uint32_t n) {
    if (fixed + n <= cap) memcpy(buf + fixed, p, n);
    else overflow = true;
    fixed += (n + 3) & ~3u;
  }
  void put32(uint32_t v) { put(&v, 4); }
  void put64(uint64_t v) { put(&v, 8); }
  void ref(const void* p, uint32_t n) {  // attrreference_t {offset from itself, length}
    int32_t off = static_cast<int32_t>(var - fixed);
    uint32_t len = n;
    uint32_t pair[2] = {static_cast<uint32_t>(off), len};
    put(pair, 8);
    if (var + n <= cap) {
      if (n) memcpy(buf + var, p, n);
      const uint32_t padding = (0u - n) & 3u;
      if (padding) memset(buf + var + n, 0, std::min(padding, cap - var - n));
    } else overflow = true;
    var += (n + 3) & ~3u;
  }
};

// Fixed sizes of the attributes in each group, by bit (0: variable, attrreference).
uint32_t cmn_size(int bit) {
  static const uint8_t k[32] = {8 /*NAME ref*/, 4, 8, 4, 4, 8, 8, 8, 4, 16, 16, 16, 16, 16, 32, 4,
                                4, 4, 4, 4, 4, 4, 8 /*EXT_SEC ref*/, 16, 16, 8, 8, 8 /*FULLPATH ref*/, 16, 4, 4, 20};
  return k[bit];
}

// Compute the fixed portion once per directory read. Only the inode,
// name and object type can change for verified same-mount children.
// Keep the generic packer for volume roots, redirected paths, flags,
// and ownership. Per-entry failures still take the existing fallback path.
struct BulkIdentity {
  uint8_t header[160]{};
  uint32_t fixed = 0, name_at = 0, type_at = 0, finder_at = 0;
  uint32_t id_at[4]{}, ids = 0;

  void prepare(uint32_t common, uint32_t ext, uint32_t dev, uint32_t fs_type, uint64_t parent,
               bool pack_invalid = false) {
    if (common & ~0xa60040ffu || ext & ~0xd0u ||
        ((common & 0x04000080u) && !parent)) return;
    AttrOut h{header, sizeof header, 4, 0, false};
    // A successful item has zero error. With a returned bitmap and no
    // FSOPT_PACK_INVAL_ATTRS the slot is omitted before the name, but it
    // still contributes four bytes to the start of the variable region.
    const bool returned = common & 0x80000000u;
    const bool error = common & 0x20000000u;
    const bool packed_error = error && (!returned || pack_invalid);
    if (returned) {
      uint32_t fields[] = {packed_error ? common : common & ~0x20000000u, 0, 0, 0, ext};
      h.put(fields, sizeof fields);
    }
    if (packed_error) h.put32(0);
    auto fsid = [&] { h.put32(dev); h.put32(fs_type); };
    auto inode = [&] { id_at[ids++] = h.fixed; h.put64(0); };
    if (common & 1) { name_at = h.fixed; h.put64(0); }
    if (common & 2) h.put32(dev);
    if (common & 4) fsid();
    if (common & 8) { type_at = h.fixed; h.put32(0); }
    if (common & 0x10) h.put32(29);
    if (common & 0x20) inode();
    if (common & 0x40) inode();
    if (common & 0x80) h.put64(parent);
    if (common & 0x4000) {
      finder_at = h.fixed;
      for (int i = 0; i != 4; ++i) h.put64(0);
    }
    if (common & 0x02000000) inode();
    if (common & 0x04000000) h.put64(parent);
    if (ext & 0x10) inode();
    if (ext & 0x40) h.put32(dev);
    if (ext & 0x80) fsid();
    if (error && !packed_error) h.put32(0);
    if (h.overflow) return;
    fixed = h.fixed;
    if (name_at) {
      // Variable data always starts at the same position, including
      // the gap for an omitted ATTR_CMN_ERROR. Only the length varies.
      const uint32_t offset = fixed - name_at;
      memcpy(header + name_at, &offset, 4);
    }
  }

  // Avoid reading a whole page again when the guest only has space
  // for a few entries. Always fit a dirent with a 255-byte name.
  static size_t read_size(uint64_t left) {
    return left >= 4096 ? 4096 : left < 280 ? 280 : size_t(left);
  }

  // Only predict the next getdents byte count. d_off is an opaque
  // cookie, never a byte offset. A stale match after close/reopen or
  // changes to the attrlist can only change the size of a live read.
  struct ReadHint {
    uint64_t cookie = 0, list = 0;
    int fd = -1;
    uint16_t capacity = 0, bytes = 0;

    size_t take(int file, uint64_t pos, uint64_t attrs, uint64_t cap) {
      const bool match = bytes && pos && cookie == pos && file == fd &&
                         list == attrs && capacity == cap;
      const size_t n = match ? bytes : read_size(cap);
      bytes = 0;
      return n;
    }

    void learn(int file, uint64_t pos, uint64_t attrs, uint64_t cap,
               uint64_t used, uint64_t host) {
      // Small buffers must fill to the last record, and shortening
      // those reads costs an extra refill. Large ones can already
      // consume a whole page. Limit prediction to medium requests.
      if (!pos || cap < 4096 || cap > 8192 || used < cap / 2 || used > cap ||
          !host || host >= used) return;
      // These batches can finish at 75% occupancy. Target ~94% so
      // name length variation rarely requires a rewind.
      const auto target = cap - cap / 16;
      const size_t n = read_size((host * target / used) & ~7ull);
      if (n < read_size(cap))
        *this = {pos, attrs, file, uint16_t(cap), uint16_t(n)};
    }
  };

  // A Linux dirent64 occupies at least 24 bytes and includes a
  // 19-byte prefix before the NUL-terminated name. Bound expansion
  // when refilling an already partly packed guest batch. Do not
  // force short reads on the initial page or tiny caller buffers.
  size_t refill_size(uint64_t capacity, uint64_t used) const {
    const uint64_t left = used < capacity ? capacity-used : 0;
    if (!used || capacity<4096 || !fixed || fixed<=19 || left>=65536)
      return read_size(left);
    const uint64_t extra=(uint64_t(fixed)-19+7)&~7ull;
    // For every 24 host bytes, allow up to one extra aligned prefix.
    // Keep the long-name fallback and the partial-record seek path.
    return read_size((left/(24+extra))*24);
  }

  uint32_t minimum_size() const {
    // Names include their terminating byte. The shortest non-dot entry
    // has one byte of content and one terminator.
    return (fixed + (name_at ? 2u : 0u) + 7u) & ~7u;
  }

  // A getdents page that has been consumed in full already leaves the
  // descriptor at the next record. For large callers, return a mostly
  // full buffer instead of over-reading another page and rewinding it.
  // Keep filling small requests and always make progress on filtered pages.
  bool batch_complete(uint64_t capacity, uint64_t used) const {
    if (!fixed || !used || used > capacity) return false;
    const uint64_t left = capacity - used;
    return left < minimum_size() || (capacity >= 4096 && left <= 2048 && left <= capacity / 4);
  }

  // A verified identity has a known size. Check the final alignment
  // before writing any part of the record, including its length.
  uint32_t emit(uint8_t* dest, uint64_t left, const char* name, uint32_t bytes,
                uint64_t ino, uint32_t type, const uint8_t* finder = nullptr) const {
    const uint64_t used = uint64_t(fixed) + (name_at ? bytes : 0);
    const uint64_t size = (used + 7) & ~7ull;
    if (!fixed || size > left || size > UINT32_MAX) return 0;
    // Write one complete Darwin record. No intermediate 4-byte padding
    // or second length store is needed for the 8-byte bulk format.
    const uint32_t aligned = uint32_t(size);
    memcpy(dest, &aligned, 4);
    memcpy(dest + 4, header + 4, fixed - 4);
    for (unsigned i = 0; i < ids; ++i) memcpy(dest + id_at[i], &ino, 8);
    if (type_at) memcpy(dest + type_at, &type, 4);
    if (finder_at && finder) memcpy(dest + finder_at, finder, 32);
    if (name_at) {
      memcpy(dest + name_at + 4, &bytes, 4);
      if (bytes) memcpy(dest + fixed, name, bytes);
    }
    if (size != used) memset(dest + used, 0, size - used);
    return aligned;
  }
};

// clonefile: dst becomes a copy of src, a file, a symbolic link or a whole directory tree,
// with the guest's modes, extended attributes and (unless the caller is to own the copy)
// owners. APFS shares the blocks; here a reflink is tried and otherwise the data is
// copied. Returns a Darwin errno.
int clone_tree(const char* src, const char* dst, bool own, int depth = 0) {
  struct stat st;
  if (lstat(src, &st) != 0) return d::err(errno);
  struct stat guest = st;
  d::apply_guest_mode(guest, src, -1, false);
  if (S_ISLNK(st.st_mode)) {
    char target[path::kMax];
    ssize_t n = readlink(src, target, sizeof target - 1);
    if (n < 0) return d::err(errno);
    target[n] = 0;
    if (path::symlink(target, dst) != 0) return d::err(errno);
  } else if (S_ISDIR(st.st_mode)) {
    if (depth > 64) return d::ELOOP_;
    if (mkdir(dst, (st.st_mode & 07777) | 0700) != 0) return d::err(errno);
    DIR* dir = opendir(src);
    if (!dir) return d::err(errno);
    int e = 0;
    while (dirent* de = readdir(dir)) {
      if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
      char s2[path::kMax], d2[path::kMax];
      if (snprintf(s2, sizeof s2, "%s/%s", src, de->d_name) >= static_cast<int>(sizeof s2) ||
          snprintf(d2, sizeof d2, "%s/%s", dst, de->d_name) >= static_cast<int>(sizeof d2)) { e = d::ENAMETOOLONG_; break; }
      if ((e = clone_tree(s2, d2, own, depth + 1))) break;
    }
    closedir(dir);
    if (e) return e;
  } else if (S_ISREG(st.st_mode)) {
    int in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) return d::err(errno);
    int out = open(dst, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, (st.st_mode & 07777) | 0600);
    if (out < 0) { int e = d::err(errno); close(in); return e; }
    int e = 0;
    static std::atomic<bool> g_ficlone_unsupported{false};
    bool cloned = false;
    if (!g_ficlone_unsupported.load(std::memory_order_relaxed)) {
      if (ioctl(out, 0x40049409 /*FICLONE*/, in) == 0) cloned = true;
      else if (errno == EOPNOTSUPP || errno == ENOTTY || errno == EINVAL || errno == ENOSYS)
        g_ficlone_unsupported.store(true, std::memory_order_relaxed);
    }
    if (!cloned) {
      off_t left = st.st_size;
      while (left > 0 && !e) {
        ssize_t k = syscall(SYS_copy_file_range, in, nullptr, out, nullptr, static_cast<size_t>(left), 0);
        if (k > 0) { left -= k; continue; }
        if (k == 0) break;
        if (errno == EINTR) continue;
        // (not across these file systems, or not this kernel): by hand
        char buf[1 << 16];
        ssize_t r;
        while ((r = read(in, buf, sizeof buf)) > 0)
          if (write(out, buf, static_cast<size_t>(r)) != r) { e = d::err(errno); break; }
        if (r < 0) e = d::err(errno);
        break;
      }
    }
    close(in);
    close(out);
    if (e) { unlink(dst); return e; }
  } else {
    return d::ENOTSUP_;
  }
  if (!S_ISLNK(st.st_mode)) {
    // The firmware's own attributes (not the ones the mode and owner are kept in).
    char names[4096], value[8192];
    ssize_t n = llistxattr(src, names, sizeof names);
    for (ssize_t i = 0; i < n; i += static_cast<ssize_t>(strlen(names + i)) + 1) {
      if (strncmp(names + i, "user.", 5) != 0 || strncmp(names + i, "user.idroid.", 12) == 0) continue;
      ssize_t v = lgetxattr(src, names + i, value, sizeof value);
      if (v >= 0) lsetxattr(dst, names + i, value, static_cast<size_t>(v), 0);
    }
    uint32_t gperms = guest.st_mode & 07777;
    uint32_t hperms = (st.st_mode & 07777) | (S_ISDIR(st.st_mode) ? 0700 : 0600);
    if (gperms != hperms) d::set_guest_mode(dst, -1, gperms, false);
    if (uint32_t fl = d::get_guest_flags(src, -1, false, st)) d::set_guest_flags(dst, -1, fl, false);
  }
  if (own) d::set_owner(dst, -1, proc::cred().euid, proc::cred().egid, false, true);
  else d::set_owner(dst, -1, guest.st_uid, guest.st_gid, false, true);
  return 0;
}

uint32_t vnode_type(mode_t m) {
  if (S_ISREG(m)) return 1;
  if (S_ISDIR(m)) return 2;
  if (S_ISBLK(m)) return 3;
  if (S_ISCHR(m)) return 4;
  if (S_ISLNK(m)) return 5;
  if (S_ISSOCK(m)) return 6;
  if (S_ISFIFO(m)) return 7;
  return 0;
}

// Same user.* namespace as xattr_name. Do not expose a partial record
// when a host attribute is absent, malformed or changes during the read.
constexpr char kFinderInfo[] = "user.com.apple.FinderInfo";
using FinderInfo = std::array<uint8_t, 32>;

FinderInfo finder_info(const char* hp, int fd, bool follow, const struct stat* entry = nullptr) {
  FinderInfo data{};
  const auto read = [&] {
    return fd >= 0 ? fgetxattr(fd, kFinderInfo, data.data(), data.size()) :
           follow ? getxattr(hp, kFinderInfo, data.data(), data.size()) :
                    lgetxattr(hp, kFinderInfo, data.data(), data.size());
  };
  // Only directory enumeration supplies a verified physical stat. Keep
  // standalone path and descriptor queries as independent observations.
  const ssize_t n = entry ? macstat::query_attribute(*entry, macstat::Attribute::FinderInfo, read) : read();
  if (n != ssize_t(data.size())) data.fill(0);
  return data;
}

Sys do_getattrlist(const char* host_path, const char* guest_path, uint64_t alist, uint64_t buf,
                   uint64_t size, uint64_t options, int fd = -1,
                   const struct stat* entry = nullptr, uint64_t batch_parent = 0,
                   const Mount* batch_mount = nullptr, const struct stat* resolved = nullptr,
                   uint32_t* sample = nullptr) {
  uint32_t al[6];  // bitmapcount|reserved, common, vol, dir, file, fork
  memcpy(al, gp<uint8_t>(alist), 24);
  if (sample) memcpy(sample, al+1, 5*sizeof(uint32_t));
  uint32_t common = al[1], vol = al[2], dir = al[3], file = al[4];
  ILOG(kTrap, "  getattrlist %s common %#x vol %#x dir %#x file %#x fork %#x opts %#llx size %llu", guest_path, common,
       vol, dir, file, al[5], (unsigned long long)options, (unsigned long long)size);
  struct stat st;
  if (entry) st = *entry;
  // The same name walk can supply the last non-link stat. It is not
  // a directory enumeration hint: do not use it for FinderInfo.
  else if (resolved && resolved->st_mode) st = *resolved;
  else {
    int r = fd >= 0 ? fstat(fd, &st) : (options & 1 /*FSOPT_NOFOLLOW*/) ? path::lstat(host_path, &st) : stat(host_path, &st);
    if (r != 0) return Sys::fail(d::err(errno));
  }
  bool need_owner = (common & (0x8000u | 0x10000u)) != 0;
  bool need_mode = (common & 0x20000u) != 0;
  if (fd < 0) system_jobs::project_stat(host_path, st);
  if (sample) {
    sample[5] = vnode_type(st.st_mode);
    sample[6] = strstr(guest_path, ".app/") != nullptr;
    if (sample[5]==2) {
      // Only fixed top-level classes and component counts leave this call.
      const std::string_view p(guest_path);
      auto under=[&](std::string_view root) {
        return p.starts_with(root) && (p.size()==root.size() || p[root.size()]=='/');
      };
      sample[7]=p=="/" ? 0 : under("/Users") ? 1 : under("/Applications") ? 2 :
          under("/System") ? 3 : under("/private") ? 4 : under("/Library") ? 5 : 6;
      sample[8]=std::count(p.begin(),p.end(),'/');
    }
  }
  const bool all_attributes = fd < 0 && need_owner && need_mode && (common & 0x40000u);
  uint32_t flags = 0;
  if (all_attributes) flags = d::apply_stat_attributes(st, host_path, !(options & 1));
  else d::apply_guest_mode(st, host_path, fd, !(options & 1), need_owner, need_mode);
  if (fd >= 0) path::link_stat(fd, &st);
  bool returned = common & 0x80000000u;
  const uint32_t kCmnKnown = 0x7FFFFFFFu, kDirKnown = 0x3F, kFileKnown = 0x37FF & ~0x800u;
  uint32_t vol_known = 0x80000000u | 0x1 | 0x2 | 0x4 | 0x8 | 0x10 | 0x20 | 0x40 | 0x80 | 0x100 |
                       0x200 | 0x400 | 0x800 | 0x1000 | 0x2000 | 0x4000 | 0x8000 | 0x10000 | 0x20000 | 0x40000 |
                       0x80000 | 0x100000 | 0x200000 | 0x400000 | 0x800000 | 0x10000000 | 0x20000000 | 0x40000000;
  if (!returned && ((common & ~kCmnKnown) || (dir & ~kDirKnown) || (file & ~kFileKnown) || (vol & ~vol_known))) {
    ILOG(kMissing, "getattrlist %s: unsupported attrs common %#x vol %#x dir %#x file %#x", guest_path,
         common & ~kCmnKnown, vol & ~vol_known, dir & ~kDirKnown, file & ~kFileKnown);
    return Sys::fail(d::EINVAL_);
  }
  bool is_dir = S_ISDIR(st.st_mode);
  uint32_t rc = common & kCmnKnown, rv = vol & vol_known, rd = is_dir ? dir & kDirKnown : 0,
           rf = is_dir ? 0 : file & kFileKnown;
  // With FSOPT_ATTR_CMN_EXTENDED the fifth bitmap is the extended
  // common group, packed after directory/file attributes. CarbonCore
  // expects LINKID here, immediately before variable-length names.
  const uint32_t ext = (options & 0x20) ? al[5] & (g_mac_system ? 0xf4u : 0xf0u) : 0;
  // Bitmaps have already been masked to the supported groups. Visit only
  // requested bits in Darwin order, for both the sizing and writing passes.
  // Size of the fixed part, to place variable data after it.
  uint32_t fixed = 4 + (returned ? 20 : 0);
  for (uint32_t bits = rc; bits; bits &= bits - 1)
    fixed += (cmn_size(__builtin_ctz(bits)) + 3) & ~3u;
  // (FSTYPE .. MAXOBJCOUNT, MOUNTPOINT, NAME, MOUNTFLAGS, MOUNTEDDEVICE, ENCODINGSUSED,
  // CAPABILITIES, UUID, MOUNTEXTFLAGS, FSTYPENAME, FSSUBTYPE, OWNER, SPACEUSED, 24..27
  // unused, QUOTA_SIZE, RESERVED_SIZE, ATTRIBUTES)
  static const uint8_t kVol[31] = {4, 4, 8, 8, 8, 8, 8, 4, 4, 4, 4, 4, 8, 8, 4, 8, 8, 32, 16, 4, 8, 4, 4, 8,
                                   0, 0, 0, 0, 8, 8, 40};
  for (uint32_t bits = rv & 0x7fffffffu; bits; bits &= bits - 1)  // ATTR_VOL_INFO carries no data.
    fixed += kVol[__builtin_ctz(bits)];
  static const uint8_t kDir[6] = {4, 4, 4, 8, 4, 8};
  for (uint32_t bits = rd; bits; bits &= bits - 1)
    fixed += kDir[__builtin_ctz(bits)];
  static const uint8_t kFile[14] = {4, 8, 8, 4, 4, 4, 4, 4, 8, 8, 8, 0, 8, 8};
  for (uint32_t bits = rf; bits; bits &= bits - 1)
    fixed += kFile[__builtin_ctz(bits)];

  if (ext & 0x4) fixed += 8;
  if (ext & 0x10) fixed += 8;
  if (ext & 0x20) fixed += 8;
  if (ext & 0x40) fixed += 4;
  if (ext & 0x80) fixed += 8;
  AttrOut o{gp<uint8_t>(buf), static_cast<uint32_t>(size), 4, fixed, false};
  // ATTR_CMN_ERROR comes right after the returned set, out of bit order, and only when
  // the caller cannot tell from the returned set what is there (no returned set asked
  // for, or FSOPT_PACK_INVAL_ATTRS): otherwise it is neither packed nor reported, though
  // its four bytes stay counted in the fixed part (XNU's attr_pack_common).
  const bool error_packed = (rc & 0x20000000u) && (!returned || (options & 0x8 /*FSOPT_PACK_INVAL_ATTRS*/));
  if (returned) {
    uint32_t set[5] = {(error_packed ? rc : rc & ~0x20000000u) | 0x80000000u, rv, rd, rf, ext};
    o.put(set, 20);
  }
  if (error_packed) o.put32(0);
  const char* name = strrchr(guest_path, '/');
  name = name && name[1] ? name + 1 : guest_path;
  const Mount& mnt = batch_mount ? *batch_mount : mount_of(guest_path);
  // A volume's root directory is object 2 (its parent 1), as on APFS: callers walk up
  // through parent ids until they meet it.
  const bool vol_root = volume_root(mnt, guest_path);
  if (vol_root) st.st_ino = 2;
  uint64_t parent = vol_root ? 1 : 2;
  if (batch_parent && !vol_root && (rc & (0x4000000u | 0x80u))) {
    parent = batch_parent;
  } else if (g_mac_system && !vol_root && (rc & (0x4000000u | 0x80u))) {
    const char* slash = strrchr(guest_path, '/');
    if (slash && slash != guest_path) {
      char pg[path::kMax], ph[path::kMax];
      size_t len = size_t(slash - guest_path);
      if (len < sizeof pg) {
        memcpy(pg, guest_path, len);
        pg[len] = 0;
        struct stat ps;
        if (strcmp(pg, mnt.on) && (!mnt.backing || strcmp(pg, mnt.backing)) &&
            mount_of(pg).fsid == mnt.fsid &&
            !path::resolve(pg, true, ph, nullptr, nullptr, &ps) &&
            (ps.st_mode || !stat(ph, &ps)) && S_ISDIR(ps.st_mode)) {
          parent = ps.st_ino;
          remember_file(mnt.fsid, parent, pg);
        }
      }
    }
  }
  // Keep the original ctime for subsequent xattr/cache checks.
  const bool seconds = (rc & 0x10001e00u) && mac_volume::whole_seconds(host_path, st);
  auto ts = [&](const struct timespec& t) {
    int64_t v[2] = {t.tv_sec, seconds ? 0 : t.tv_nsec};
    o.put(v, 16);
  };
  for (uint32_t bits = rc; bits; bits &= bits - 1) {
    switch (bits & (0u - bits)) {
      case 0x1: o.ref(name, static_cast<uint32_t>(strlen(name) + 1)); break;
      case 0x2: o.put32(static_cast<uint32_t>(mnt.fsid)); break;  // DEVID: the fsid's first word
      case 0x4: { int32_t f[2] = {mnt.fsid, mount_type(mnt)}; o.put(f, 8); break; }
      case 0x8: o.put32(vnode_type(st.st_mode)); break;
      case 0x10: o.put32(29 /*VT_APFS*/); break;
      case 0x20: case 0x40: o.put64(st.st_ino); break;
      case 0x80: o.put64(parent); break;
      case 0x100: o.put32(0); break;
      case 0x200: ts(st.st_ctim); break;
      case 0x400: ts(st.st_mtim); break;
      case 0x800: ts(st.st_ctim); break;
      case 0x1000: ts(st.st_atim); break;
      case 0x2000: { struct timespec z{}; ts(z); break; }
      case 0x4000: {  // ATTR_CMN_FNDRINFO
        const auto data = finder_info(host_path, fd, !(options & 1), entry);
        o.put(data.data(), data.size());
        break;
      }
      case 0x8000: o.put32(st.st_uid); break;   // owner
      case 0x10000: o.put32(st.st_gid); break;  // group
      case 0x20000: o.put32(st.st_mode & 0177777); break;  // ACCESSMASK: va_mode, type bits included
      case 0x40000: o.put32(all_attributes ? flags : d::get_guest_flags(fd >= 0 ? nullptr : host_path, fd, !(options & 1), st)); break;
      case 0x80000: case 0x100000: o.put32(0); break;
      case 0x200000: o.put32(7); break;  // user access: R|W|X
      case 0x400000: o.ref("", 0); break;
      case 0x800000: case 0x1000000: { uint8_t z[16] = {}; o.put(z, 16); break; }
      case 0x2000000: o.put64(st.st_ino); break;
      case 0x4000000: o.put64(parent); break;
      case 0x8000000: {
        char mounted[path::kMax];
        const char* full = mounted_guest_path(guest_path, mounted);
        o.ref(full, static_cast<uint32_t>(strlen(full) + 1));
        break;
      }
      case 0x10000000: ts(st.st_ctim); break;
      case 0x20000000: break;  // placed first, above
      // DATA_PROTECT_FLAGS: class D (no protection), what F_GETPROTECTIONCLASS answers.
      // Nothing here is encrypted per class; a file whose class reads as unset (0) fails
      // the checks of those that keep their files readable while locked (PosterBoard
      // takes its data store as broken and shows no wallpaper).
      case 0x40000000: o.put32(4); break;
    }
  }
  if (rv) {
    struct statfs hs{};
    if (rv & 0x0080001cu) statfs(host_path, &hs);  // SIZE, SPACEFREE, SPACEAVAIL, SPACEUSED
    uint64_t total = hs.f_blocks * hs.f_bsize, freeb = hs.f_bfree * hs.f_bsize, avail = hs.f_bavail * hs.f_bsize;
    for (uint32_t bits = rv & 0x7fffffffu; bits; bits &= bits - 1) {
      switch (bits & (0u - bits)) {
        case 0x1: o.put32(mount_type(mnt)); break;
        case 0x2: o.put32(0x4244); break;
        case 0x4: o.put64(total); break;
        case 0x8: o.put64(freeb); break;
        case 0x10: o.put64(avail); break;
        case 0x20: case 0x40: o.put64(4096); break;
        case 0x80: o.put32(1 << 20); break;
        case 0x100: case 0x200: case 0x400: case 0x800: o.put32(0); break;
        case 0x1000: o.ref(mnt.on, static_cast<uint32_t>(strlen(mnt.on) + 1)); break;
        case 0x2000:
          if (&mnt == &kMacSystem) o.ref("Macintosh HD", 13);
          else if (&mnt == &kMacMounts[6]) o.ref("Host", 5);
          else o.ref("Data", 5);
          break;
        case 0x4000: o.put32(mnt.flags); break;
        case 0x8000: o.ref(mnt.from, static_cast<uint32_t>(strlen(mnt.from) + 1)); break;
        case 0x10000: o.put64(0); break;
        case 0x20000: {
          // capabilities: format, interfaces (valid masks then values)
          // As APFS on iOS: persistent ids, symlinks, hard links, sparse, zero runs, case
          // sensitive and preserving, fast statfs, 2TB, hidden files, path from id,
          // decmpfs, 64-bit ids; getattrlist, readdirattr, renames, locks, xattrs, clone.
          uint32_t caps[8] = {0x1 | 0x2 | 0x4 | 0x40 | 0x80 | 0x100 | 0x200 | 0x400 | 0x800 | 0x2000 | 0x4000 |
                                  0x10000 | 0x20000,
                              0x2 | 0x8 | 0x80 | 0x100 | 0x200 | 0x400 | 0x800 | 0x4000 | 0x10000 | 0x40000 |
                                  0x80000,
                              0, 0, 0xffffffffu, 0xffffffffu, 0, 0};
          o.put(caps, 32);
          break;
        }
        case 0x40000: { uint8_t u[16]; mount_uuid(mnt, u); o.put(u, 16); break; }
        case 0x80000: o.put32(0); break;                 // MOUNTEXTFLAGS
        case 0x100000: o.ref(mnt.type, uint32_t(strlen(mnt.type) + 1)); break;          // FSTYPENAME
        case 0x200000: o.put32(0); break;                // FSSUBTYPE
        case 0x400000: o.put32(0); break;                // OWNER: root
        case 0x800000: o.put64(total - freeb); break;    // SPACEUSED
        case 0x10000000: case 0x20000000: o.put64(0); break;  // QUOTA_SIZE, RESERVED_SIZE
        case 0x40000000: {
          // ATTRIBUTES: valid then native attribute sets (common, vol, dir, file, fork)
          uint32_t sets[10] = {kCmnKnown, vol_known, kDirKnown, kFileKnown, 0,
                               kCmnKnown, vol_known, kDirKnown, kFileKnown, 0};
          o.put(sets, 40);
          break;
        }
      }
    }
  }
  if (rd) {
    for (uint32_t bits = rd; bits; bits &= bits - 1) {
      switch (bits & (0u - bits)) {
        case 0x1: o.put32(static_cast<uint32_t>(st.st_nlink)); break;
        case 0x2: {
          uint32_t n = 0;
          if (DIR* dd = opendir(host_path)) {
            while (dirent* e = readdir(dd))
              if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) ++n;
            closedir(dd);
          }
          o.put32(n);
          break;
        }
        case 0x4: o.put32(g_mac_system && vol_root ? 1 : 0); break; // DIR_MNTSTATUS_MNTPOINT
        case 0x8: o.put64(static_cast<uint64_t>(st.st_blocks) * 512); break;
        case 0x10: o.put32(4096); break;
        case 0x20: o.put64(static_cast<uint64_t>(st.st_size)); break;
      }
    }
  }
  if (rf) {
    for (uint32_t bits = rf; bits; bits &= bits - 1) {
      switch (bits & (0u - bits)) {
        case 0x1: o.put32(static_cast<uint32_t>(st.st_nlink)); break;
        case 0x2: case 0x200: o.put64(static_cast<uint64_t>(st.st_size)); break;
        case 0x4: case 0x400: o.put64(static_cast<uint64_t>(st.st_blocks) * 512); break;
        case 0x8: case 0x10: o.put32(4096); break;
        case 0x20: o.put32(static_cast<uint32_t>(st.st_rdev)); break;
        case 0x40: o.put32(0); break;
        case 0x80: o.put32(1); break;
        case 0x100: o.ref("", 0); break;
        case 0x1000: case 0x2000: o.put64(0); break;
      }
    }
  }
  // ATTR_CMNEXT_RELPATH is relative to the mount, with a leading slash.
  // NOFIRMLINKPATH instead names the full path on the Data volume.
  if (ext & 0x24) {
    char physical[path::kMax];
    if (!path::physical_guest_path(guest_path, physical)) return Sys::fail(d::ENAMETOOLONG_);
    if (ext & 0x4) {
      const char* root = mnt.backing ? mnt.backing : mnt.on;
      const size_t len = strlen(root);
      const char* relative = physical;
      if (vol_root) relative = "/";
      else if (len > 1 && !strncmp(physical, root, len) && physical[len] == '/') relative += len;
      o.ref(relative, uint32_t(strlen(relative) + 1));
    }
    if (ext & 0x10) o.put64(st.st_ino);
    if (ext & 0x20) o.ref(physical, uint32_t(strlen(physical) + 1));
  } else if (ext & 0x10) o.put64(st.st_ino);
  if (ext & 0x40) o.put32(mnt.fsid);
  if (ext & 0x80) { int32_t f[2] = {mnt.fsid, mount_type(mnt)}; o.put(f, 8); }
  if (g_mac_system && ((rc & (0x2000000u | 0x60u)) || (ext & 0x10)))
    remember_file(mnt.fsid, st.st_ino, guest_path);
  uint32_t total = o.var;
  if (o.overflow && !(options & 0x4 /*FSOPT_REPORT_FULLSIZE*/)) total = static_cast<uint32_t>(size);
  if (size >= 4) memcpy(gp<uint8_t>(buf), &total, 4);
  return Sys::ok();
}

int xattr_name(const char* darwin_name, char* out, size_t cap) {
  int n = snprintf(out, cap, "user.%s", darwin_name);
  if (n <= 0 || static_cast<size_t>(n) >= cap) return d::ENAMETOOLONG_;
#if defined(__OHOS__)
  if (strcmp(out, path::kLinkAttribute) == 0) return d::EPERM_;
#endif
  return 0;
}

}  // namespace

// Returns true if n is one of the calls here, with its result in *out.
bool recent_file_path(uint32_t dev, uint64_t ino, char* out) {
  if (!g_mac_system || ino <= 2) return false;
  const auto valid = [&](bool shared) {
    char host[path::kMax], canonical[path::kMax];
    struct stat st;
    if (path::resolve(out, false, host, canonical) ||
        uint32_t(mount_of(canonical).fsid) != dev) return false;
    if (shared) {
      std::string_view name(canonical), prefix;
      if (!public_file(dev, name, prefix) || std::string_view(out).substr(0, prefix.size()) != prefix ||
          std::string_view(out).substr(prefix.size()) != name) return false;
    }
    return !path::lstat(host, &st) && uint64_t(st.st_ino) == ino;
  };
  const auto indexed = bundle_paths.find({dev, ino});
  if (indexed != bundle_paths.end()) {
    strcpy(out, indexed->second.c_str());
    if (valid(false)) return true;
  }
  if (shared_file(dev, ino, out) && valid(true)) return true;
  return local_file(dev, ino, out) && valid(false);
}

// The mount point of the volume with this fsid (nullptr: none).
void configure_macos_volumes() {
  g_mac_system = true;
  char host[path::kMax];
  struct stat info{};
  g_mac_preboot = path::resolve(kMacPreboot.on, true, host) == 0 &&
                  stat(host, &info) == 0 && S_ISDIR(info.st_mode);
  if (g_mac_preboot) ILOG(kLoad, "macOS Preboot volume: %s", host);
  const auto mounted_cryptex = [&](const Mount& mount) {
    char canonical[path::kMax];
    return path::resolve(mount.on, true, host, canonical) == 0 &&
           strcmp(canonical, mount.backing) == 0 &&
           stat(host, &info) == 0 && S_ISDIR(info.st_mode);
  };
  g_mac_os_cryptex = mounted_cryptex(kMacOsCryptex);
  g_mac_app_cryptex = mounted_cryptex(kMacAppCryptex);
  // A mounted volume's root is a directory on its own device, even for
  // no-follow lookups. Do not treat unvalidated aliases as mount points.
  for (const Mount* m : {&kMacAppCryptex, &kMacOsCryptex})
    if (mount_active(*m)) path::mount_cryptex(m->on, m->backing);
  init_shared_hints();
  index_system_bundles();
  ILOG(kLoad, "macOS Cryptex volumes: OS=%d App=%d", g_mac_os_cryptex, g_mac_app_cryptex);
}

// Report a path under the same mount that statfs and fsgetpath expose.
// Retain the backing name for internal lookups and explicit physical queries.
const char* mounted_guest_path(const char* guest, char* out) {
  if (!g_mac_system || strncmp(guest, "/System/Volumes/Preboot/", sizeof("/System/Volumes/Preboot/") - 1)) return guest;
  for (const Mount* m : {&kMacAppCryptex, &kMacOsCryptex}) {
    if (!mount_active(*m)) continue;
    size_t n = strlen(m->backing);
    if (strncmp(guest, m->backing, n) || (guest[n] && guest[n] != '/')) continue;
    size_t prefix = strlen(m->on), tail = strlen(guest + n) + 1;
    if (prefix + tail > path::kMax) return guest;
    memcpy(out, m->on, prefix);
    memcpy(out + prefix, guest + n, tail);
    return out;
  }
  return guest;
}

size_t active_fsids(int32_t (*ids)[2], size_t capacity) {
  // Same order and two-word identifiers as getfsstat and getattrlist.
  size_t count = 0;
  for (const auto& mount : mount_table()) {
    if (!mount_active(mount)) continue;
    if (count < capacity) {
      ids[count][0] = mount.fsid;
      ids[count][1] = mount_type(mount);
    }
    ++count;
  }
  return count;
}

const char* mount_point(int32_t fsid) {
  for (const auto& mount : mount_table())
    if (mount.fsid == fsid && mount_active(mount)) return mount.on;
  return nullptr;
}

// Use the same resolved backing path and mount table as statfs. The
// minimal single-volume probes have no separate writable Data mount.
void boot_volume_uuid(uint8_t out[16]) { mount_uuid(kMacSystem, out); }

// The extracted volume pair has logical identities but no host block devices.
// Share the exact mount name, ID and write attributes with IORegistry.
bool mounted_volume(size_t index, MountedVolume* volume) {
  if (!g_mac_system || !path::has_macos_firmlinks() || index >= std::size(kMacMounts)) return false;
  const Mount& mount = kMacMounts[index];
  if (!mount_active(mount) || strcmp(mount.type, "apfs") ||
      strncmp(mount.from, "/dev/disk0s1s", 13)) return false;
  // The APFS index follows the BSD slice number (sN -> N-1). A missing
  // System or Preboot member must not renumber Data or change its role.
  if (&mount == &kMacPreboot) {
    volume->apfs_index = 2;
    volume->apfs_role = 0x10;
  } else if (&mount == &kMacData) {
    volume->apfs_index = 1;
    volume->apfs_role = 0x40;
  } else return false;
  volume->bsd = mount.from + 5;
  volume->fsid = mount.fsid;
  volume->writable = !(mount.flags & 1u);
  struct statfs fs{};
  char hp[path::kMax];
  if (!path::resolve(mount.on,true,hp) && !statfs(hp,&fs) && fs.f_bsize>0) {
    volume->capacity = uint64_t(fs.f_blocks)*uint64_t(fs.f_bsize);
    volume->block_size = uint64_t(fs.f_bsize);
  }
  uint8_t bytes[16];
  mount_uuid(mount, bytes);
  format_volume_uuid(volume->uuid, bytes);
  return true;
}

bool readonly_volume(const char* host_path) {
  if (!g_mac_system || !path::has_macos_firmlinks()) return false;
  if (path::protected_resource(host_path) || path::image_guest_path(host_path)) return true;
  const size_t rl = path::root_len();
  if (!rl || strncmp(host_path, path::root(), rl) ||
      (host_path[rl] && host_path[rl] != '/')) return false;
  return (mount_of(host_path[rl] ? host_path + rl : "/").flags & 1u) != 0;
}

// The guest mount must actually prohibit opening this inode for writing.
// Do not infer protection for unresolved, aliased or deleted files.
static bool on_readonly_mount(const char* host_path, const struct stat* expected) {
  struct stat st{};
  if (!readonly_volume(host_path) || lstat(host_path, &st)) return false;
  // Inspect the inode actually served by open_file. Only verified private
  // snapshots can have zero links. Ordinary files still require one link.
  if (!S_ISDIR(st.st_mode) && (!S_ISREG(st.st_mode) ||
      (!system_jobs::snapshot_stat(host_path, st) && st.st_nlink != 1))) return false;
  return !expected || (st.st_dev == expected->st_dev && st.st_ino == expected->st_ino);
}

bool readonly_file(const char* host_path) {
  return on_readonly_mount(host_path, nullptr);
}

bool readonly_file(int fd) {
  struct stat st{};
  int flags = fcntl(fd, F_GETFL);
  if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY || fstat(fd, &st)) return false;
  char proc[64], host_path[path::kMax];
  snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(proc, host_path, sizeof host_path);
  if (n <= 0 || static_cast<size_t>(n) >= sizeof host_path) return false;
  host_path[n] = 0;
  return on_readonly_mount(host_path, &st);
}

int32_t volume_dev(const char* host_path, uint64_t ino, uint64_t* dir_ino) {
  // Never publish a second, physical ID for a macOS mount root. Match
  // getattrlist and fsgetpath without changing the host stat or walking again.
  const auto identify = [ino, dir_ino](const char* guest) {
    const auto& mount = mount_of(guest);
    if (dir_ino && g_mac_system && volume_root(mount, guest)) *dir_ino = 2;
    else if (ino) {
      // stat and fstat also hand out IDs before any getattrlist call.
      // Keep home paths local, with the same revalidation and shared
      // bundle allowlist as directory enumeration.
      if (g_mac_system && mount.fsid == kMacData.fsid) {
        std::string_view name(guest);
        const size_t length = name.size();
        constexpr std::string_view data = path::kMacDataMount;
        if (name.starts_with(data)) name.remove_prefix(data.size());
        if (name.starts_with("/Users/")) remember_file(mount.fsid, ino, guest, length);
        else publish_file(mount.fsid, ino, guest, length);
      } else publish_file(mount.fsid, ino, guest);
    }
    return mount.fsid;
  };
  if (const char* image = path::image_guest_path(host_path)) return identify(image);
  size_t rl = strlen(path::root());
  while (rl > 1 && path::root()[rl - 1] == '/') --rl;
  if (strncmp(host_path, path::root(), rl) == 0 && (host_path[rl] == '/' || !host_path[rl]))
    return identify(host_path[rl] ? host_path + rl : "/");
  if (path::has_host_share()) {
    char mapped[path::kMax];
    if (path::resource_guest_path(host_path,mapped) &&
        (std::string_view(mapped) == "/Volumes/Host" || std::string_view(mapped).starts_with("/Volumes/Host/")))
      return identify(mapped);
  }
  if (strncmp(host_path, "/dev", 4) == 0 && (host_path[4] == '/' || !host_path[4])) return mount_of("/dev").fsid;
  return -1;
}

int32_t volume_dev(int fd, uint64_t ino, uint64_t* dir_ino) {
  char proc[64], host_path[path::kMax];
  snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(proc, host_path, sizeof host_path - 1);
  if (n <= 0) return -1;
  host_path[n] = 0;
  return volume_dev(host_path, ino, dir_ino);
}

bool fs_call(Ctx& c, int n, const uint64_t* a, Sys* out) {
  char hp[path::kMax], hp2[path::kMax], gpath[path::kMax];
  int e;
  switch (n) {
    case B_statfs64: case B_fstatfs64: {
      if (n == B_statfs64) {
        if ((e = path::resolve(gstr(a[0]), true, hp, gpath))) { *out = Sys::fail(e); return true; }
      } else {
        if ((e = fd_guest_path(static_cast<int>(a[0]), gpath))) { *out = Sys::fail(e); return true; }
        path::resolve(gpath, true, hp);
      }
      fill_statfs(mount_of(gpath), hp, gp<uint8_t>(a[1]));
      *out = Sys::ok();
      return true;
    }
    case B_getfsstat64: {
      constexpr uint64_t kStatfsSize = 2168;
      const uint64_t capacity = a[1] / kStatfsSize;
      uint64_t count = 0;
      for (const auto& mount : mount_table()) {
        if (!mount_active(mount)) continue;
        if (a[0]) {
          if (count == capacity) break;
          path::resolve(mount.on, true, hp);
          fill_statfs(mount, hp, gp<uint8_t>(a[0] + count * kStatfsSize));
        }
        ++count;
      }
#ifndef NDEBUG
      if (g_mac_system && !strcmp(g_exe_path,"/usr/libexec/diskarbitrationd")) {
        static std::atomic<unsigned> reports{};
        if (reports.fetch_add(1,std::memory_order_relaxed)<12)
          ILOG(kLoad,"macOS media mounts pid=%d buffer=%d capacity=%llu count=%llu flags=%u",
               proc::self_pid(),int(a[0]!=0),(unsigned long long)capacity,
               (unsigned long long)count,unsigned(a[2]));
      }
#endif
      *out = Sys::ok(count);
      return true;
    }
    case B_mkdir: case B_mkdirat: {
      bool isat = n == B_mkdirat;
      if ((e = at(isat ? static_cast<int64_t>(a[0]) : d::AT_FDCWD_, a[isat ? 1 : 0], false, hp))) { *out = Sys::fail(e); return true; }
      uint32_t want = static_cast<uint32_t>(a[isat ? 2 : 1]) & 07777;
      if (readonly_volume(hp)) {
        struct stat st;
        *out = Sys::fail(lstat(hp, &st) == 0 ? d::EEXIST_ : d::EROFS_);
        return true;
      }
      if (mkdir(hp, want | 0700) != 0) { *out = Sys::fail(d::err(errno)); return true; }
      if ((want & 0700) != 0700) d::set_guest_mode(hp, -1, want);
      d::set_owner(hp, -1, proc::cred().euid, proc::cred().egid, true, true);
      *out = Sys::ok();
      return true;
    }
    case B_clonefileat: case B_fclonefileat: {
      // clonefileat(src_dirfd, src, dst_dirfd, dst, flags); fclonefileat(srcfd, dst_dirfd,
      // dst, flags). Flags: CLONE_NOFOLLOW 1, CLONE_NOOWNERCOPY 2, CLONE_ACL 4.
      bool byfd = n == B_fclonefileat;
      uint32_t fl = static_cast<uint32_t>(a[byfd ? 3 : 4]);
      if (byfd) {
        char g[path::kMax];
        if ((e = fd_guest_path(static_cast<int>(a[0]), g)) || (e = path::resolve(g, true, hp))) { *out = Sys::fail(e); return true; }
      } else if ((e = at(static_cast<int64_t>(a[0]), a[1], !(fl & 1), hp))) {
        *out = Sys::fail(e);
        return true;
      }
      if ((e = at(static_cast<int64_t>(a[byfd ? 1 : 2]), a[byfd ? 2 : 3], false, hp2))) { *out = Sys::fail(e); return true; }
      struct stat st;
      if (lstat(hp2, &st) == 0) { *out = Sys::fail(d::EEXIST_); return true; }
      if (readonly_volume(hp2)) { *out = Sys::fail(d::EROFS_); return true; }
      // Only root keeps the source's owners; anyone else owns the copy.
      e = clone_tree(hp, hp2, (fl & 2) || proc::cred().euid != 0);
      ILOG(kLoad, "clonefile %s -> %s flags %#x: %d", hp, hp2, fl, e);
      *out = e ? Sys::fail(e) : Sys::ok();
      return true;
    }
    case B_rmdir:
      if ((e = path::resolve(gstr(a[0]), false, hp))) { *out = Sys::fail(e); return true; }
      ILOG(kLoad, "rmdir %s by pid %d", hp, proc::self_pid());
      *out = readonly_volume(hp) ? Sys::fail(d::EROFS_) : host(rmdir(hp));
      if (!out->err) path::names_changed(hp, nullptr, true);
      return true;
    case B_unlink: case B_unlinkat: {
      bool isat = n == B_unlinkat;
      if ((e = at(isat ? static_cast<int64_t>(a[0]) : d::AT_FDCWD_, a[isat ? 1 : 0], false, hp))) { *out = Sys::fail(e); return true; }
      // macOS rm uses AT_REMOVEDIR_DATALESS for the post-order visit.
      // This filesystem only has materialized directories. Use rmdir so a
      // regular file, a link or a nonempty directory is never removed here.
      constexpr unsigned kRemoveDirDataless = 0x0100;
      bool rmd = isat && (a[2] & (d::AT_REMOVEDIR_ | kRemoveDirDataless));
      if (rmd) ILOG(kLoad, "rmdir %s by pid %d", hp, proc::self_pid());
      if (readonly_volume(hp)) {
        struct stat st;
        *out = Sys::fail(lstat(hp, &st) ? d::err(errno) : d::EROFS_);
      } else {
        *out = host(rmd ? rmdir(hp) : unlink(hp));
        if (!out->err) path::names_changed(hp, nullptr, rmd);
      }
      return true;
    }
    case B_rename: case B_renameat: case B_renameatx_np: {
      bool isat = n != B_rename;
      int64_t fd1 = isat ? static_cast<int64_t>(a[0]) : d::AT_FDCWD_, fd2 = isat ? static_cast<int64_t>(a[2]) : d::AT_FDCWD_;
      if ((e = at(fd1, a[isat ? 1 : 0], false, hp)) || (e = at(fd2, a[isat ? 3 : 1], false, hp2))) { *out = Sys::fail(e); return true; }
      if (readonly_volume(hp) || readonly_volume(hp2)) { *out = Sys::fail(d::EROFS_); return true; }
      uint32_t fl = n == B_renameatx_np ? static_cast<uint32_t>(a[4]) : 0;
      // RENAME_SWAP 0x2 / RENAME_EXCL 0x4 -> Linux RENAME_EXCHANGE / RENAME_NOREPLACE
      unsigned lf = (fl & 0x2 ? 2u : 0u) | (fl & 0x4 ? 1u : 0u);
      if (fl & ~0x6u) ILOG(kMissing, "renameatx_np flags %#x", fl);
      *out = host(lf ? syscall(SYS_renameat2, AT_FDCWD, hp, AT_FDCWD, hp2, lf) : rename(hp, hp2));
      if (!out->err) path::names_changed(hp, hp2, true);
      return true;
    }
    case B_symlink: case B_symlinkat: {
      uint64_t target = a[0], lp = n == B_symlink ? a[1] : a[2];
      int64_t fd = n == B_symlink ? d::AT_FDCWD_ : static_cast<int64_t>(a[1]);
      if ((e = at(fd, lp, false, hp))) { *out = Sys::fail(e); return true; }
      if (readonly_volume(hp)) { *out = Sys::fail(d::EROFS_); return true; }
      const int result = path::symlink(gstr(target), hp);
      *out = host(result);
      if (result < 0) ILOG(kMissing, "symlink %s: Darwin errno %d", gstr(lp), out->err);
      return true;
    }
    case B_link: case B_linkat: {
      bool isat = n == B_linkat;
      if ((e = at(isat ? static_cast<int64_t>(a[0]) : d::AT_FDCWD_, a[isat ? 1 : 0], true, hp)) ||
          (e = at(isat ? static_cast<int64_t>(a[2]) : d::AT_FDCWD_, a[isat ? 3 : 1], false, hp2))) { *out = Sys::fail(e); return true; }
      if (readonly_volume(hp) || readonly_volume(hp2)) { *out = Sys::fail(d::EROFS_); return true; }
      *out = host(link(hp, hp2));
      return true;
    }
    case B_chmod_extended: {
      // (path, uid, gid, mode, xsecurity): -1 leaves an id or the mode alone; ACLs are
      // not kept.
      if ((e = at(d::AT_FDCWD_, a[0], true, hp))) { *out = Sys::fail(e); return true; }
      int r = 0;
      if (static_cast<int32_t>(a[3]) != -1) r = d::set_guest_mode(hp, -1, static_cast<uint32_t>(a[3]));
      *out = r ? Sys::fail(r) : Sys::ok();
      return true;
    }
    case B_chmod: case B_fchmodat: {
      bool isat = n == B_fchmodat;
      if ((e = at(isat ? static_cast<int64_t>(a[0]) : d::AT_FDCWD_, a[isat ? 1 : 0], true, hp))) { *out = Sys::fail(e); return true; }
      int r = d::set_guest_mode(hp, -1, static_cast<uint32_t>(a[isat ? 2 : 1]));
      *out = r ? Sys::fail(r) : Sys::ok();
      return true;
    }
    case B_fchmod: {
      int r = d::set_guest_mode(nullptr, static_cast<int>(a[0]), static_cast<uint32_t>(a[1]));
      *out = r ? Sys::fail(r) : Sys::ok();
      return true;
    }
    case B_chown: case B_lchown: case B_fchown: case B_fchownat: {
      // (path|fd, uid, gid) / fchownat(dirfd, path, uid, gid, flag); -1 keeps a value
      struct stat st;
      bool follow = n != B_lchown && !(n == B_fchownat && (a[4] & 0x20 /*AT_SYMLINK_NOFOLLOW*/));
      int fd = n == B_fchown ? static_cast<int>(a[0]) : -1;
      if (fd < 0) {
        e = n == B_fchownat ? at(static_cast<int64_t>(a[0]), a[1], follow, hp) : path::resolve(gstr(a[0]), follow, hp);
        if (e) { *out = Sys::fail(e); return true; }
      }
      int r = fd >= 0 ? fstat(fd, &st) : follow ? stat(hp, &st) : path::lstat(hp, &st);
      if (r != 0) { *out = Sys::fail(d::err(errno)); return true; }
      d::apply_guest_mode(st, fd >= 0 ? nullptr : hp, fd, follow);
      int k = n == B_fchownat ? 2 : 1;
      uint32_t uid = static_cast<uint32_t>(a[k]), gid = static_cast<uint32_t>(a[k + 1]);
      if (proc::cred().euid != 0 && ((uid != 0xffffffffu && uid != st.st_uid) || st.st_uid != proc::cred().euid)) {
        *out = Sys::fail(d::EPERM_);
        return true;
      }
      d::set_owner(fd >= 0 ? nullptr : hp, fd, uid == 0xffffffffu ? st.st_uid : uid,
                   gid == 0xffffffffu ? st.st_gid : gid, follow);
      *out = Sys::ok();
      return true;
    }
    case B_chflags: {
      if ((e = path::resolve(gstr(a[0]), true, hp))) { *out = Sys::fail(e); return true; }
      int r = d::set_guest_flags(hp, -1, static_cast<uint32_t>(a[1]), true);
      *out = r ? Sys::fail(r) : Sys::ok();
      return true;
    }
    case B_fchflags: {
      int r = d::set_guest_flags(nullptr, static_cast<int>(a[0]), static_cast<uint32_t>(a[1]));
      *out = r ? Sys::fail(r) : Sys::ok();
      return true;
    }
    case B_utimes: case B_futimes: {
      struct timeval tv[2], *tp = nullptr;
      if (a[1]) {
        // Darwin arm64 timeval pads its 32-bit microsecond field to 8 bytes.
        // The padding is unspecified and must not reach the host's long.
        struct DarwinTimeval { int64_t sec; int32_t usec, pad; } v[2];
        if (!vm::range_in_guest(a[1], sizeof v)) { *out = Sys::fail(d::EFAULT_); return true; }
        memcpy(v, gp<const void>(a[1]), sizeof v);
        for (int i = 0; i < 2; ++i) tv[i] = {v[i].sec, v[i].usec};
        tp = tv;
      }
      if (n == B_futimes) { *out = host(futimes(static_cast<int>(a[0]), tp)); return true; }
      if ((e = path::resolve(gstr(a[0]), true, hp))) { *out = Sys::fail(e); return true; }
      *out = host(utimes(hp, tp));
      return true;
    }
    case B_truncate:
      if ((e = path::resolve(gstr(a[0]), true, hp))) { *out = Sys::fail(e); return true; }
      *out = host(truncate(hp, static_cast<off_t>(a[1])));
      return true;
    case B_ftruncate:
      if (setup_disk::enabled()) {
        struct stat info{};
        if (!fstat(static_cast<int>(a[0]), &info) && setup_disk::is_image(info)) {
          *out = Sys::fail(d::EINVAL_);
          return true;
        }
      }
      if (is_log_file(static_cast<int>(a[0]))) {
        logf("ikernel: pid %d (%s) truncates the kernel log (fd %d): refused", proc::self_pid(), g_exe_path,
             static_cast<int>(a[0]));
        *out = Sys::ok();
        return true;
      }
      *out = host(ftruncate(static_cast<int>(a[0]), static_cast<off_t>(a[1])));
      return true;
    case B_fdatasync:
      *out = host(fdatasync(static_cast<int>(a[0])));
      return true;
    case B_fsync: case B_fsync_nocancel: {
      const int fd = static_cast<int>(a[0]);
      if (loader::macos_profile()) *out = host(fsync(fd));
      else *out = fcntl(fd, F_GETFD) < 0 ? Sys::fail(d::EBADF_) : Sys::ok();
      return true;
    }
    case B_sync: *out = Sys::ok(); return true;
    case B_chdir:
      *out = (e = path::chdir(gstr(a[0]))) ? Sys::fail(e) : Sys::ok();
      return true;
    case B_fchdir:
      if ((e = fd_guest_path(static_cast<int>(a[0]), gpath))) { *out = Sys::fail(e); return true; }
      *out = (e = path::chdir_fd(static_cast<int>(a[0]), gpath)) ? Sys::fail(e) : Sys::ok();
      return true;
    case B_pipe: {
      int fds[2];
      if (pipe(fds) != 0) { *out = Sys::fail(d::err(errno)); return true; }
      // Keep shell pipe descriptors out of the low-numbered descriptors
      // used by Harmony runtime logging during fork.
      if (has_terminal()) {
        int read_end = fcntl(fds[0], F_DUPFD, 64);
        int write_end = fcntl(fds[1], F_DUPFD, 64);
        if (read_end >= 0 && write_end >= 0) {
          close(fds[0]); close(fds[1]);
          fds[0] = read_end; fds[1] = write_end;
        } else {
          if (read_end >= 0) close(read_end);
          if (write_end >= 0) close(write_end);
        }
      }
      if (has_terminal()) { macpipe::remember(fds[0]); macpipe::remember(fds[1]); }
      *out = Sys::ok(static_cast<uint64_t>(fds[0]), static_cast<uint64_t>(fds[1]));
      return true;
    }
    case B_poll: case B_poll_nocancel: {
      uint32_t nfds = static_cast<uint32_t>(a[1]);
      if (nfds > 4096) { *out = Sys::fail(d::EINVAL_); return true; }
      if (nfds && !vm::range_in_guest(a[0], sizeof(pollfd)*nfds)) {
        *out = Sys::fail(d::EFAULT_);
        return true;
      }
      struct pollfd* gfds = gp<struct pollfd>(a[0]);
      std::vector<struct pollfd> fds(nfds);
      for (uint32_t i=0;i<nfds;++i)
        fds[i]={gfds[i].fd,macpoll::interest(gfds[i].events),0};
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
      if (has_terminal() && macpoll::waits_for_terminal(fds.data(),nfds,static_cast<int>(a[2]),terminal_input))
        ipc::watch_service_sleep();
#endif
      int r = poll(fds.data(), nfds, static_cast<int>(a[2]));
      if (r < 0) { *out = Sys::fail(d::err(errno)); return true; }
      unsigned ready=0;
      for (uint32_t i = 0; i < nfds; ++i) {
        short ev=macpoll::result(gfds[i].events,fds[i].revents);
        if (ev) ++ready;
        gfds[i].revents = ev;
      }
      *out = Sys::ok(ready);
      return true;
    }
    case B_select: case B_select_nocancel: case B_pselect: case B_pselect_nocancel: {
      // (nd, fd_set* in, ou, ex, timeout): timeval for select, timespec (and a signal
      // mask, not applied) for pselect. The sets are bit arrays in both systems.
      int nd = static_cast<int>(a[0]);
      if (nd < 0 || nd > 4096) { *out = Sys::fail(d::EINVAL_); return true; }
      bool ps = n == B_pselect || n == B_pselect_nocancel;
      uint8_t* sets[3] = {a[1] ? gp<uint8_t>(a[1]) : nullptr, a[2] ? gp<uint8_t>(a[2]) : nullptr,
                          a[3] ? gp<uint8_t>(a[3]) : nullptr};
      static const short kEv[3] = {POLLIN, POLLOUT, POLLPRI};
      std::vector<struct pollfd> fds;
      for (int fd = 0; fd < nd; ++fd) {
        short ev = 0;
        for (int k = 0; k < 3; ++k)
          if (sets[k] && (sets[k][fd / 8] >> (fd % 8) & 1)) ev |= kEv[k];
        if (ev) fds.push_back({fd, ev, 0});
      }
      int timeout = -1;
      if (a[4]) {
        int64_t sec;
        memcpy(&sec, gp<uint8_t>(a[4]), 8);
        int64_t sub = 0;
        if (ps) memcpy(&sub, gp<uint8_t>(a[4]) + 8, 8);
        else { int32_t us; memcpy(&us, gp<uint8_t>(a[4]) + 8, 4); sub = int64_t{us} * 1000; }
        int64_t ms = sec * 1000 + (sub + 999999) / 1000000;
        timeout = ms > INT32_MAX ? INT32_MAX : static_cast<int>(ms);
      }
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
      if (has_terminal() && macpoll::waits_for_terminal(fds.data(),fds.size(),timeout,terminal_input))
        ipc::watch_service_sleep();
#endif
      int r = poll(fds.data(), fds.size(), timeout);
      if (r < 0) { *out = Sys::fail(d::err(errno)); return true; }
      for (int k = 0; k < 3; ++k)
        if (sets[k]) memset(sets[k], 0, (static_cast<size_t>(nd) + 31) / 32 * 4);
      int ready = 0;
      for (auto& f : fds) {
        if (f.revents & POLLNVAL) { *out = Sys::fail(d::EBADF_); return true; }
        for (int k = 0; k < 3; ++k) {
          // An error or hangup makes the descriptor readable and writable, as select reports it.
          short hit = k == 2 ? POLLPRI : static_cast<short>(kEv[k] | POLLERR | POLLHUP);
          if (sets[k] && (f.events & kEv[k]) && (f.revents & hit)) {
            sets[k][f.fd / 8] |= static_cast<uint8_t>(1u << (f.fd % 8));
            ++ready;
          }
        }
      }
      *out = Sys::ok(static_cast<uint64_t>(ready));
      return true;
    }
    case B_flock: *out = host(flock(static_cast<int>(a[0]), static_cast<int>(a[1]))); return true;
    case B_getdtablesize: *out = Sys::ok(1000); return true;
    case B_umask: *out = Sys::ok(umask(static_cast<mode_t>(a[0]))); return true;
    case B_mkfifo:
      if ((e = path::resolve(gstr(a[0]), false, hp))) { *out = Sys::fail(e); return true; }
      *out = host(mkfifo(hp, static_cast<mode_t>(a[1])));
      return true;
    case B_pathconf: case B_fpathconf: {
      // _PC_LINK_MAX 1, NAME_MAX 4, PATH_MAX 5, PIPE_BUF 6, CASE_SENSITIVE 11, ...
      static const int64_t kVals[] = {0, 32767, 255, 255, 255, 1024, 512, 1, 0, 0, 0, 1, 1, 64};
      int64_t name = static_cast<int64_t>(a[1]);
      *out = Sys::ok(name >= 0 && name < 14 ? static_cast<uint64_t>(kVals[name]) : 0);
      return true;
    }
    case B_getattrlist: case B_getattrlistat: case B_fgetattrlist: {
      if (n == B_fgetattrlist) {
        if ((e = fd_guest_path(static_cast<int>(a[0]), gpath))) { *out = Sys::fail(e); return true; }
        path::resolve(gpath, true, hp);
        *out = do_getattrlist(hp, gpath, a[1], a[2], a[3], a[4], static_cast<int>(a[0]));
        return true;
      }
      bool isat = n == B_getattrlistat;
      uint64_t opts = isat ? a[5] : a[4];
      struct stat resolved;
      if ((e = at(isat ? static_cast<int64_t>(a[0]) : d::AT_FDCWD_, a[isat ? 1 : 0], !(opts & 1),
                  hp, gpath, &resolved))) { *out = Sys::fail(e); return true; }
      uint32_t* sample = nullptr;
#if defined(__OHOS__) && !defined(NDEBUG)
      sample = c.sampled_attributes;
#endif
      *out = do_getattrlist(hp, gpath, a[isat ? 2 : 1], a[isat ? 3 : 2], a[isat ? 4 : 3], opts,
                            -1, nullptr, 0, nullptr, &resolved, sample);
      return true;
    }
    case B_setattrlist: case B_fsetattrlist: case B_setattrlistat: {
      const bool isat = n == B_setattrlistat;
      const uint64_t* args = a + (isat ? 1 : 0);
      uint32_t attr[6];
      if (!vm::range_in_guest(args[1], sizeof attr)) { *out = Sys::fail(d::EFAULT_); return true; }
      memcpy(attr, gp<void>(args[1]), sizeof attr);
      // Handle a standalone FinderInfo write only. A mixed bitmap has a
      // different layout and must never be mistaken for these 32 bytes.
      if (attr[1] & 0x4000u) {
        if (attr[0] != 5 || attr[1] != 0x4000u || attr[2] || attr[3] || attr[4] || attr[5] ||
            args[3] < sizeof(FinderInfo)) { *out = Sys::fail(d::EINVAL_); return true; }
        if (!vm::range_in_guest(args[2], sizeof(FinderInfo))) { *out = Sys::fail(d::EFAULT_); return true; }
        const bool by_fd = n == B_fsetattrlist;
        const int fd = static_cast<int>(a[0]);
        if (by_fd) {
          if ((e = fd_guest_path(fd, gpath)) || (e = path::resolve(gpath, false, hp))) {
            *out = Sys::fail(e); return true;
          }
        } else if ((e = at(isat ? static_cast<int64_t>(a[0]) : d::AT_FDCWD_, args[0],
                           !(args[4] & 1), hp))) { *out = Sys::fail(e); return true; }
        if (readonly_volume(hp)) { *out = Sys::fail(d::EROFS_); return true; }
        macstat::Mutation mutation;
        const auto data = gp<void>(args[2]);
        // at() already resolved any requested links.
        *out = host(by_fd ? fsetxattr(fd, kFinderInfo, data, sizeof(FinderInfo), 0) :
                            lsetxattr(hp, kFinderInfo, data, sizeof(FinderInfo), 0));
        return true;
      }
      if (!isat) { *out = Sys::ok(); return true; }
      // utimensat (including touch on a new shell history file). Darwin
      // serializes modification time before access time, in bitmap order.
      if (attr[0] != 5 || (attr[1] & ~0x1400u) || attr[2] || attr[3] || attr[4] || attr[5]) {
        *out = Sys::fail(d::ENOSYS_); return true;
      }
      const bool follow = !(a[5] & 1);
      if ((e = at(static_cast<int64_t>(a[0]), a[1], follow, hp))) { *out = Sys::fail(e); return true; }
      if (readonly_volume(hp)) { *out = Sys::fail(d::EROFS_); return true; }
      timespec times[2] = {{0, UTIME_OMIT}, {0, UTIME_OMIT}};
      size_t used = 0;
      for (int i = 1; i >= 0; --i) {
        if (!(attr[1] & (i ? 0x400u : 0x1000u))) continue;
        if (a[4] < used+16 || !vm::range_in_guest(a[3], used+16)) {
          *out = Sys::fail(d::EFAULT_); return true;
        }
        memcpy(&times[i], gp<void>(a[3]+used), 16);
        used += 16;
      }
      *out = host(utimensat(AT_FDCWD, hp, times, follow ? 0 : AT_SYMLINK_NOFOLLOW));
      return true;
    }
    case B_shm_open: case B_shm_unlink: {
      // POSIX shared memory objects: files shared by every process through the host
      // file system.
      const char* nm = gstr(a[0]);
      char safe[256];
      size_t k = 0;
      for (const char* q = nm; *q && k < sizeof safe - 1; ++q) safe[k++] = *q == '/' ? '_' : *q;
      safe[k] = 0;
      // A host directory outside the guest root: the guest cannot list or clean it.
      const char* hdir = path::shm_dir();
      mkdir(hdir, 0777);
      snprintf(hp, sizeof hp, "%s/%s", hdir, safe);
      if (n == B_shm_unlink) { *out = host(unlink(hp)); return true; }
      *out = host(open(hp, d::open_flags_to_linux(static_cast<int>(a[1])) | O_CLOEXEC, static_cast<mode_t>(a[2])));
      return true;
    }
    case B_sem_open: case B_sem_unlink: {
      // POSIX named semaphores: a counter in a file every process can map, kept beside
      // the shared memory objects (so they too last until the next boot). The guest's
      // sem_t* is the descriptor.
      const char* nm = gstr(a[0]);
      char safe[256];
      size_t k = 0;
      for (const char* q = nm; *q && k < sizeof safe - 1; ++q) safe[k++] = *q == '/' ? '_' : *q;
      safe[k] = 0;
      const char* hdir = path::shm_dir();
      mkdir(hdir, 0777);
      snprintf(hp, sizeof hp, "%s/sem-%s", hdir, safe);
      if (n == B_sem_unlink) { *out = host(unlink(hp)); return true; }
      int oflag = static_cast<int>(a[1]);
      int lf = O_RDWR | O_CLOEXEC;
      if (oflag & d::O_CREAT_) lf |= O_CREAT;
      if (oflag & d::O_EXCL_) lf |= O_EXCL;
      // Created under a private name and linked when its value is in place, so nobody
      // opens a semaphore without one.
      int fd = open(hp, O_RDWR | O_CLOEXEC);
      if (fd >= 0 && (lf & O_EXCL) && (lf & O_CREAT)) { close(fd); *out = Sys::fail(d::EEXIST_); return true; }
      if (fd < 0 && (lf & O_CREAT)) {
        char tmp[path::kMax + 32];
        snprintf(tmp, sizeof tmp, "%s.%d", hp, getpid());
        fd = open(tmp, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
        if (fd >= 0) {
          uint32_t v = static_cast<uint32_t>(a[3]);
          bool ok = pwrite(fd, &v, 4, 0) == 4 && ftruncate(fd, 4096) == 0;
          // (Not link(): Android's policy forbids hard links here.)
          if (!ok || syscall(SYS_renameat2, AT_FDCWD, tmp, AT_FDCWD, hp, 1 /*RENAME_NOREPLACE*/) != 0) {
            close(fd);  // lost a race: the other one's is the semaphore
            unlink(tmp);
            fd = ok ? open(hp, O_RDWR | O_CLOEXEC) : -1;
          }
        }
      }
      *out = host(fd);
      return true;
    }
    case B_sem_close: *out = host(close(static_cast<int>(a[0]))); return true;
    case B_sem_wait: case B_sem_wait_nocancel: case B_sem_trywait: case B_sem_post: {
      void* m = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, static_cast<int>(a[0]), 0);
      if (m == MAP_FAILED) { *out = Sys::fail(d::EINVAL_); return true; }
      auto* w = static_cast<std::atomic<uint32_t>*>(m);
      if (n == B_sem_post) {
        w->fetch_add(1);
        shm::wake_all(w);
        *out = Sys::ok();
      } else {
        while (true) {
          uint32_t v = w->load();
          if (v > 0) {
            if (w->compare_exchange_weak(v, v - 1)) { *out = Sys::ok(); break; }
          } else if (n == B_sem_trywait) {
            *out = Sys::fail(d::EAGAIN_);
            break;
          } else {
            shm::wait(w, 0, -1);
          }
        }
      }
      munmap(m, 4096);
      return true;
    }
    case B_getattrlistbulk: {
      // (dirfd, alist, buf, size, options): one packed record per entry, each starting
      // with its u32 length; the directory offset moves past the entries returned.
      int dfd = static_cast<int>(a[0]);
      char dir_guest[path::kMax];
      if (a[4] & 0x40) {  // FSOPT_LIST_SNAPSHOT (fs_snapshot_list): volumes here have none
        if ((e = fd_guest_path(dfd, dir_guest))) { *out = Sys::fail(e); return true; }
        *out = Sys::ok(0);
        return true;
      }
      // FTS calls again to detect EOF. Don't revalidate a directory's
      // physical path or rebuild the attribute context for an empty read.
      // Keep the original offset until a successful batch can be consumed.
      alignas(8) uint8_t dbuf[4096];
      const auto read_batch = [&](uint64_t left) {
        const size_t n = BulkIdentity::read_size(left);
        const long result = syscall(SYS_getdents64, dfd, dbuf, n);
        // A filesystem may return longer names. An undersized buffer
        // then fails without advancing past the next record.
        if (result < 0 && errno == EINVAL && n < sizeof dbuf)
          return syscall(SYS_getdents64, dfd, dbuf, sizeof dbuf);
        return result;
      };
      off_t pos = lseek(dfd, 0, SEEK_CUR);
      if (pos < 0) { *out = Sys::fail(d::err(errno)); return true; }
      static thread_local BulkIdentity::ReadHint hint;
      long nb = read_batch(hint.take(dfd, pos, a[1], a[3]));
      if (nb <= 0) { *out = nb ? Sys::fail(d::err(errno)) : Sys::ok(0); return true; }
      // Delay /proc/self/fd resolution until we have actual entries. If
      // the descriptor cannot be resolved, roll back the initial read.
      // A nonempty getdents64 cannot come from a projected regular
      // file. Keep the directory device/inode check below.
      if ((e = fd_physical_guest_path(dfd, dir_guest))) {
        if (lseek(dfd, pos, SEEK_SET) < 0) e = d::err(errno);
        *out = Sys::fail(e);
        return true;
      }
#if defined(__OHOS__)
      const bool desktop_test = proc::self_pid() == 1 && getenv("MINE_TEST_VIRTUAL_DISPLAY");
      const bool compact_agents = desktop_test && !strcmp(dir_guest, "/System/Library/LaunchAgents");
      // This standalone test guest has no Apple push or iMessage endpoint.
      // Do not advertise a service that will crash and leave XPC clients waiting.
      // The host owns background scheduling while this foreground app runs.
      const bool virtual_daemons = desktop_test && !strcmp(dir_guest, "/System/Library/LaunchDaemons");
      // The standalone display has no iOS USB multiplexing transport.
      // Only launchd's optional Apple device job is affected. Keep all
      // other entries and the normal view of both firmlink paths intact.
      const bool apple_daemons = desktop_test &&
          (!strcmp(dir_guest, "/Library/Apple/System/Library/LaunchDaemons") ||
           !strcmp(dir_guest, "/System/Volumes/Data/Library/Apple/System/Library/LaunchDaemons"));
      const bool local_services = virtual_daemons && getenv("MINE_TEST_LOCAL_SERVICES");
      const bool static_backdrop = compact_agents && getenv("MINE_TEST_LOCAL_SERVICES") &&
                                   getenv("MINE_TEST_STATIC_BACKDROP");
      auto omit_optional_job = [](const char* file, bool daemon, bool local=false,
                                  bool static_backdrop=false) {
        if (strncmp(file, "com.apple.", 10)) return false;
        // Optional jobs only. Keep Campo and Core Spotlight discoverable for Apps.
        // Exact names only. No persistent changes to either Data or System.
        static constexpr std::string_view jobs[] = {
          "controlcenter.PreloginSystemBannerRenderer", "AirPlayUIAgent",
          "CommCenter-osx", "BTServerAgent.le", "cloudpaird", "RapportUIAgent",
          "GameController.gamecontrolleragentd", "cmio.ContinuityCaptureAgent",
          "telephonyutilities.callservicesd", "sidecar-relay", "rapportd-user",
          "sharingd", "cloudphotod", "photolibraryd", "cmfsyncagent", "imagent", "identityservicesd",
          "CallHistorySyncHelper", "chronod", "cloudd", "syncdefaultsd",
          "sociallayerd", "routined", "CoreLocationAgent", "Maps.mapssyncd",
          "biomesyncd", "BiomeAgent", "ContextStoreAgent", "knowledge-agent",
          "suggestd", "triald", "replicatord", "Siri.agent",
          "amp.mediasharingd", "appplaceholdersyncd", "amsengagementd",
          "contacts.donation-agent", "corespeechd", "appleseed.seedusaged", "icdd", "mobiletimerd",
          "AMPDeviceDiscoveryAgent", "linkd", "replayd", "intelligentroutingd",
          "liveactivitiesd", "milod", "wifi.WiFiAgent", "inputanalyticsd", "duetexpertd",
          "coreservices.useractivityd", "calaccessd", "bird", "notificationcenterui",
          "usernotificationsd", "donotdisturbd",
          "assistantd", "assistant_cdmd", "assistant_service", "speechmaintenanced",
          "siriknowledged", "siriinferenced", "sirittsd", "SiriTTSTrainingAgent",
          "intelligencecontextd", "intelligenceflowd", "intelligenceplatformd",
          "intelligencetasksd", "generativeexperiencesd", "visualintelligenced",
          "parsecd", "parsec-fbf", "analyticsagent", "itunescloudd", "amsondevicestoraged",
          "appstoreagent", "appstorecomponentsd", "MTLAssetUpgraderD", "remindd",
          "accessibility.heard", "screensharing.agent", "screensharing.MessagesAgent",
          "screensharing.menuextra", "siriactionsd", "siriappintentsd", "AMPArtworkAgent",
          "GamePolicyAgent", "ptpcamerad",
          // The virtual desktop has no mobile hardware repair endpoint.
          "mobilerepaird",
          // No voice asset downloads in the compact desktop. Its asset agent
          // otherwise loops launching unsupported speech plug-ins at login.
          "accessibility.axassetsd"
        };
        // The foreground-only guest has no radio, cameras, remote accessories
        // or background media/continuity endpoints. Keep both providers
        // of com.apple.coremedia.routingcontext.xpc visible for local audio.
        static constexpr std::string_view daemons[] = {
          "apsd", "dasd-OSX", "nearbyd", "mediaremoted",
          "GameController.gamecontrollerd", "corespeechd.system", "cmio.registerassistantservice",
          "cmio.videodriverkithostextension", "cmio.uvcassistantextension", "cameracaptured",
          "appleh13camerad", "modelmanagerd", "nfcd", "uarpd", "uarpassetmanagerd",
          "accessoryupdaterd", "cloudd", "wallpaper.export", "modelcatalogd",
          "triald.system", "contextstored", "biomed", "ospredictiond", "coreduetd",
          "postfix.master", "postfix.newaliases", "nfsconf", "nfsd", "screensharing",
          "backupd", "backupd-helper", "corecaptured", "gamepolicyd",
          "PerfPowerServices", "PerfPowerServicesExtended", "powerexperienced",
          "wifiFirmwareLoader", "accessoryaccessd", "appleh16camerad",
          // The host owns panel brightness. No Apple Neural Engine, SCSI
          // bus or hardware repair interface is exposed by this profile.
          "aned", "aneuserd", "scsid", "corebrightnessd", "corerepaird"
        };
        // Keep the lists grouped by purpose. Build their sorted views at
        // compile time so directory reads neither allocate nor rescan names.
        constexpr auto sorted = [](const auto& entries) {
          auto names = std::to_array(entries);
          std::sort(names.begin(), names.end());
          return names;
        };
        static constexpr auto agents = sorted(jobs);
        static constexpr auto services = sorted(daemons);
        // Standalone desktop trial. No store, LAN content distribution,
        // Apple remote devices, network shares or physical boot installer.
        // Keep system updates, trust, media routing and local DNS intact.
        static constexpr std::string_view optional[] = {
          "appstored", "AssetCache.builtin", "AssetCacheLocatorService",
          "AssetCacheManagerService", "AssetCacheTetheratorService",
          "netbiosd", "smb.preferences", "remoted", "InstallerProgress",
          "bootinstalld", "analyticsd", "systemstats.analysis", "warmd",
          // No guest automount maps, BLE accessories or physical Apple
          // sensors. Power and thermal management stay with HarmonyOS.
          "autofsd", "automountd", "PowerUIAgent", "thermalmonitord",
          "icloud.searchpartyd"
        };
        static constexpr auto background = sorted(optional);
        std::string_view name(file + 10);
        if (name.size() <= 6 || !name.ends_with(".plist")) return false;
        name.remove_suffix(6);
        if (!daemon && static_backdrop && name == "wallpaper") return true;
        if (daemon && local && std::binary_search(background.begin(), background.end(), name))
          return true;
        return daemon ? std::binary_search(services.begin(), services.end(), name)
                      : std::binary_search(agents.begin(), agents.end(), name);
      };
#endif
      char dir_host[path::kMax];
      // The directory is already open. Check that its physical path still
      // round-trips, including the device and inode, before reusing it.
      uint64_t parent_ino = 0;
      if (!path::directory_mapping(dfd, dir_guest, dir_host, &parent_ino) &&
          (e = path::resolve(dir_guest, true, dir_host))) {
        if (lseek(dfd, pos, SEEK_SET) < 0) e = d::err(errno);
        *out = Sys::fail(e);
        return true;
      }
      // Reuse the directory identity checked against this descriptor for
      // this batch only. Firmlinks and overlay entries can change mounts.
      // Use the same attribute snapshot for eligibility and every packed record.
      uint32_t attrs[6];
      memcpy(attrs, gp<uint8_t>(a[1]), sizeof attrs);
      const uint64_t verified_directory = parent_ino;
      uint32_t identity_dev = 0;
      const bool mounts = path::directory_has_mounts(dir_guest);
      const Mount* batch_mount = nullptr;
      if (parent_ino && g_mac_system) {
        const Mount& m = mount_of(dir_guest);
        batch_mount = directory_mount(dir_guest, m, mounts);
        if (bundle_identity_request(attrs) &&
            (&m == &kMacSystem || &m == &kMacAppCryptex || &m == &kMacOsCryptex || &m == &kMacData))
          identity_dev = m.fsid;
        if (!(attrs[1] & (0x4000000u | 0x80u))) parent_ino = 0;
        else if (volume_root(m, dir_guest))
          parent_ino = 2;
        else
          remember_file(m.fsid, parent_ino, dir_guest);
      } else parent_ino = 0;
      BulkIdentity layout;
      if (identity_dev && batch_mount)
        layout.prepare(attrs[1], attrs[5], identity_dev, mount_type(*batch_mount), parent_ino,
                       a[4] & 0x8 /*FSOPT_PACK_INVAL_ATTRS*/);
      const bool images = path::directory_has_images(dir_guest);
      const size_t host_len = bulk_parent_length(dir_host);
      const size_t guest_len = bulk_parent_length(dir_guest);
      char ch[path::kMax], cg[path::kMax];
      memcpy(ch, dir_host, host_len);
      memcpy(cg, dir_guest, guest_len);
      ch[host_len] = cg[guest_len] = '/';
      // A verified, unredirected directory uses the same volume for
      // every child. Avoid expanding a host path and fabricating a full
      // stat when the dirent already supplies every requested attribute.
      const bool direct_dirents = layout.fixed && !images && !mounts;
      // Only confirmed directories on the immutable system mount. Data,
      // firmlinks, overlays and Cryptex aliases keep live type lookups.
      const uint64_t system_dir = direct_dirents && (attrs[1] & (8 | 0x4000)) &&
          path::has_macos_firmlinks() && immutable_listing({dir_guest, guest_len}, batch_mount)
          ? verified_directory : 0;
      const auto hints = direct_dirents && layout.ids && batch_mount ?
          system_children(identity_dev, {dir_guest, guest_len}) : HintScope::PerName;
      uint64_t packed_host = 0;
      uint64_t used = 0, count = 0;
      while (nb > 0) {
        bool full = false;
        for (long i = 0; i < nb;) {
          auto* de = reinterpret_cast<struct dirent64*>(dbuf + i);
          i += de->d_reclen;
          if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) { pos = de->d_off; continue; }
#if defined(__OHOS__)
          // The imported desktop uses the original launchd jobs and boot
          // helpers. Restore local agents only for PID 1's agent listing.
          const bool agent_needed = compact_agents && getenv("MINE_TEST_LOCAL_SERVICES") &&
              idroid::pane_dependency::discover(de->d_name);
          if ((apple_daemons && !strcmp(de->d_name, "com.apple.usbmuxd.plist")) ||
              (local_services && idroid::pane_dependency::firmware_updater(de->d_name)) ||
              ((compact_agents || virtual_daemons) && getenv("MINE_TEST_LOCAL_SERVICES") &&
               idroid::pane_dependency::omit_container_idle_job(de->d_name, virtual_daemons)) ||
              (!agent_needed && (compact_agents || virtual_daemons) &&
               omit_optional_job(de->d_name, virtual_daemons, local_services, static_backdrop))) {
            pos = de->d_off;
            continue;
          }
#endif
          const size_t bytes = strlen(de->d_name) + 1;
          if (host_len + 1 + bytes > sizeof ch || guest_len + 1 + bytes > sizeof cg) {
            // Never return metadata about a different, truncated entry.
            lseek(dfd, pos, SEEK_SET);
            *out = count ? Sys::ok(count) : Sys::fail(d::ENAMETOOLONG_);
            return true;
          }
          if (direct_dirents && de->d_ino > 2) {
            mode_t kind = snapshot_kind(de->d_type, attrs[1]);
            // The zero-filled header is valid only after a verified ENODATA
            // on this immutable directory entry in the current generation.
            if (layout.finder_at) {
              const bool dir = de->d_type == DT_DIR;
              kind = system_dir && (dir || de->d_type == DT_REG) &&
                  macstat::system_hint(system_dir, de->d_ino, dir, true)
                  ? (dir ? S_IFDIR : S_IFREG) : 0;
            } else if (!kind && system_dir && de->d_type == DT_REG && macstat::system_regular(system_dir, de->d_ino))
              kind = S_IFREG;
            // The virtual console's backing path always ends in /console.
            if (kind && (bytes != sizeof("console") || strcmp(de->d_name, "console"))) {
              const auto length = layout.emit(gp<uint8_t>(a[2] + used), a[3] - used, de->d_name,
                                              bytes, de->d_ino, vnode_type(kind));
              if (!length) { full = true; break; }
              if (layout.ids) {
                memcpy(cg + guest_len + 1, de->d_name, bytes);
                remember_file(identity_dev, de->d_ino, cg, guest_len + bytes, hints);
              }
              used += length;
              packed_host += de->d_reclen;
              ++count;
              pos = de->d_off;
              continue;
            }
          }
          memcpy(ch + host_len + 1, de->d_name, bytes);
          memcpy(cg + guest_len + 1, de->d_name, bytes);
          // Built aside: an entry is returned whole or not at all (getattrlist itself
          // truncates what does not fit, and a cut-off record would end the buffer).
          uint64_t left = a[3] - used;
          alignas(8) uint8_t rec[8192];
          const char* image = images ? path::image_host_path(cg) : nullptr;
          struct stat leaf;
          char target[path::kMax];
          const bool possible_link = mounts && !image && path::firmlink_name(de->d_name);
          const bool mapped = possible_link && path::firmlink_entry(cg, target, &leaf);
          const Mount* identity_mount = identity_dev && !(attrs[1] & 0x4000) && !image && !possible_link ?
              dirent_identity(identity_dev, de->d_ino, de->d_type, attrs[1], cg, &leaf, batch_mount) : nullptr;
          const bool physical = mapped || identity_mount ||
              (!image && path::directory_entry(dfd, de->d_name, ch, de->d_ino, &leaf));
          uint32_t len = 0;
          if (layout.fixed && physical && !mapped && !possible_link && !image &&
              leaf.st_ino > 2 && !path::console_node(ch)) {
            FinderInfo info;
            if (layout.finder_at) info = finder_info(ch, -1, false, &leaf);
            len = layout.emit(gp<uint8_t>(a[2] + used), left, de->d_name, bytes,
                              leaf.st_ino, vnode_type(leaf.st_mode),
                              layout.finder_at ? info.data() : nullptr);
            if (!len) { full = true; break; }
            if (system_dir && (de->d_type == DT_REG || (layout.finder_at && de->d_type == DT_DIR)))
              macstat::remember_system_entry(system_dir, leaf);
            if (layout.ids) remember_file(identity_dev, leaf.st_ino, cg, guest_len + bytes, hints);
            used += len;
            packed_host += de->d_reclen;
            ++count;
            pos = de->d_off;
            continue;
          }
          {
            Sys r = do_getattrlist(image ? image : mapped ? target : ch, cg, reinterpret_cast<uint64_t>(attrs),
                                   reinterpret_cast<uint64_t>(rec), sizeof rec - 8,
                                   1 /*NOFOLLOW*/ | 0x20 /*EXTENDED*/ | (a[4] & 0x8 /*FSOPT_PACK_INVAL_ATTRS*/),
                                   -1, physical ? &leaf : nullptr, mapped || image ? 0 : parent_ino,
                                   physical && !mapped && batch_mount ? batch_mount : identity_mount);
            if (r.err) { pos = de->d_off; continue; }  // gone meanwhile
            memcpy(&len, rec, 4);
          }
          // Records are 8-byte aligned and their length includes the padding (fts walks
          // them by length).
          uint64_t adv = (len + 7) & ~7ull;
          if (len < 4 || len > sizeof rec - 8) { pos = de->d_off; continue; }
          if (adv > left) { full = true; break; }
          memset(rec + len, 0, adv - len);
          uint32_t l32 = static_cast<uint32_t>(adv);
          memcpy(rec, &l32, 4);
          memcpy(gp<uint8_t>(a[2] + used), rec, adv);
          used += adv;
          ++count;
          pos = de->d_off;
        }
        // getdents64 already advanced the cursor on a complete batch.
        if (full) {
          if (lseek(dfd, pos, SEEK_SET) < 0) { *out = Sys::fail(d::err(errno)); return true; }
          if (!count) { *out = Sys::fail(d::ERANGE_); return true; }
          break;
        }
        if (direct_dirents && layout.batch_complete(a[3], used)) break;
        nb = read_batch(direct_dirents ? layout.refill_size(a[3],used) : a[3]-used);
        if (nb < 0 && !count) { *out = Sys::fail(d::err(errno)); return true; }
      }
      if (direct_dirents && nb > 0) hint.learn(dfd, pos, a[1], a[3], used, packed_host);
      *out = Sys::ok(count);
      return true;
    }
    case B_getxattr: case B_fgetxattr: {
      // (path|fd, name, value, size, position, options)
      char nm[256];
      if ((e = xattr_name(gstr(a[1]), nm, sizeof nm))) { *out = Sys::fail(e); return true; }
      ssize_t r;
      if (n == B_fgetxattr) r = fgetxattr(static_cast<int>(a[0]), nm, gp<void>(a[2]), a[3]);
      else {
        if ((e = path::resolve(gstr(a[0]), !(a[5] & 1), hp))) { *out = Sys::fail(e); return true; }
        r = (a[5] & 1) ? lgetxattr(hp, nm, gp<void>(a[2]), a[3]) : getxattr(hp, nm, gp<void>(a[2]), a[3]);
      }
      if (r < 0 && (errno == ENODATA || errno == ENOTSUP || errno == EOPNOTSUPP)) { *out = Sys::fail(d::ENOATTR_); return true; }
      *out = host(r);
      return true;
    }
    case B_setxattr: case B_fsetxattr: {
      macstat::Mutation mutation;
      char nm[256];
      if ((e = xattr_name(gstr(a[1]), nm, sizeof nm))) { *out = Sys::fail(e); return true; }
      int r;
      if (n == B_fsetxattr) r = fsetxattr(static_cast<int>(a[0]), nm, gp<void>(a[2]), a[3], 0);
      else {
        if ((e = path::resolve(gstr(a[0]), !(a[5] & 1), hp))) { *out = Sys::fail(e); return true; }
        r = setxattr(hp, nm, gp<void>(a[2]), a[3], 0);
      }
      *out = (r < 0 && (errno == ENOTSUP || errno == EOPNOTSUPP)) ? Sys::ok() : host(r);
      return true;
    }
    case B_removexattr: case B_fremovexattr: {
      macstat::Mutation mutation;
      char nm[256];
      if ((e = xattr_name(gstr(a[1]), nm, sizeof nm))) { *out = Sys::fail(e); return true; }
      int r;
      if (n == B_fremovexattr) r = fremovexattr(static_cast<int>(a[0]), nm);
      else {
        if ((e = path::resolve(gstr(a[0]), true, hp))) { *out = Sys::fail(e); return true; }
        r = removexattr(hp, nm);
      }
      if (r < 0 && (errno == ENODATA || errno == ENOTSUP || errno == EOPNOTSUPP)) { *out = Sys::fail(d::ENOATTR_); return true; }
      *out = host(r);
      return true;
    }
    case B_listxattr: case B_flistxattr: *out = Sys::ok(0); return true;
    case B_setsid:
      setsid();  // best effort on the host; the guest always becomes a session leader
      *out = proc::set_group(0, 0, true);
      return true;
    case B_setpgid: *out = proc::set_group(int(a[0]), int(a[1]), false); return true;
    case B_getsid: case B_getpgid: case B_getpgrp: {
      int group = proc::group_of(n == B_getpgrp ? 0 : int(a[0]), n == B_getsid);
      *out = group < 0 ? Sys::fail(d::ESRCH_) : Sys::ok(group);
      return true;
    }
    case B_setuid: case B_seteuid: case B_setgid: case B_setegid:
    case B_setreuid: case B_setregid: {
      // XNU's rules: the superuser sets any id (setuid/setgid set all three); others
      // only switch between their real and saved ids.
      proc::Cred& cr = proc::cred();
      bool gid = n == B_setgid || n == B_setegid || n == B_setregid;
      uint32_t& r = gid ? cr.rgid : cr.ruid;
      uint32_t& e = gid ? cr.egid : cr.euid;
      uint32_t& sv = gid ? cr.svgid : cr.svuid;
      bool root = cr.euid == 0;
      auto allowed = [&](uint32_t v) { return root || v == r || v == sv; };
      uint32_t v = static_cast<uint32_t>(a[0]);
      if (n == B_setreuid || n == B_setregid) {
        uint32_t nr = static_cast<uint32_t>(a[0]), ne = static_cast<uint32_t>(a[1]);
        if ((nr != 0xffffffffu && !allowed(nr)) || (ne != 0xffffffffu && !allowed(ne))) {
          *out = Sys::fail(d::EPERM_);
          return true;
        }
        if (nr != 0xffffffffu) r = nr;
        if (ne != 0xffffffffu) e = ne;
        if (nr != 0xffffffffu || (ne != 0xffffffffu && ne != r)) sv = e;
      } else if (!allowed(v)) {
        *out = Sys::fail(d::EPERM_);
        return true;
      } else if (n == B_seteuid || n == B_setegid) {
        e = v;
      } else if (root) {
        r = e = sv = v;
      } else {
        e = v;
      }
      ILOG(kTrap, "  cred uid %u/%u/%u gid %u/%u/%u", cr.ruid, cr.euid, cr.svuid, cr.rgid, cr.egid, cr.svgid);
      *out = Sys::ok();
      return true;
    }
    case B_settid: case B_settid_with_pid: {
      // pthread_setugid_np: the calling thread acts as another user until it goes back
      // (installd works as _installd this way). settid_with_pid takes the ids of a process.
      uint32_t uid = static_cast<uint32_t>(a[0]), gid = static_cast<uint32_t>(a[1]);
      if (n == B_settid_with_pid) {
        proc::Cred other;
        if (!a[1]) uid = gid = proc::kAuthIdNone;
        else if (!proc::cred_of_pid(static_cast<int32_t>(a[0]), &other)) { *out = Sys::fail(d::ESRCH_); return true; }
        else uid = other.euid, gid = other.egid;
      }
      int e = proc::assume_identity(uid, gid);
      ILOG(kTrap, "  thread cred uid %u gid %u: %d", proc::cred().euid, proc::cred().egid, e);
      *out = e ? Sys::fail(e) : Sys::ok();
      return true;
    }
    case B_setgroups: case B_initgroups: case B_setlogin:
      *out = Sys::ok();
      return true;
    case B_getgroups:
      if (a[0] && a[1]) { uint32_t g0 = proc::cred().egid; memcpy(gp<uint8_t>(a[1]), &g0, 4); }
      *out = Sys::ok(1);
      return true;
    case B_getlogin:
      if (a[0] && a[1] >= 5) memcpy(gp<char>(a[0]), "root", 5);
      *out = Sys::ok();
      return true;
    case B_getpriority: *out = Sys::ok(0); return true;
    case B_setpriority: *out = Sys::ok(); return true;
    case B_fmount:
      if (g_mac_preboot && a[0] && strcmp(gstr(a[0]), kMacPreboot.type) == 0 &&
          fd_guest_path(static_cast<int>(a[1]), gpath) == 0 &&
          strcmp(gpath, kMacPreboot.on) == 0) {
        // This descriptor already names the container's Preboot mount.
        *out = Sys::fail(d::EBUSY_);
        return true;
      }
      return false;
    case B_mount:
      if (g_mac_system && a[0] && strcmp(gstr(a[0]), kMacSystem.type) == 0) {
        const char* source = a[3] ? *gp<const char*>(a[3]) : nullptr;
        if (!a[1] || strcmp(gstr(a[1]), kMacSystem.on) != 0 ||
            !source || strcmp(source, kMacSystem.from) != 0 || !(a[2] & 0x10000u)) {
          *out = Sys::fail(d::EINVAL_);
          return true;
        }
        // The backing directory is already attached as the system volume.
        ILOG(kLoad, "macOS system directory remount flags %#llx", (unsigned long long)a[2]);
        *out = Sys::ok();
        return true;
      }
      [[fallthrough]];
    case B_unmount:
      ILOG(kMissing, "%s %s: pretended", bsd_name(n), n == B_mount ? gstr(a[1]) : gstr(a[0]));
      *out = Sys::ok();
      return true;
    default:
      return false;
  }
}

}  // namespace idroid::trap
