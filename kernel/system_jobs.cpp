// SPDX-License-Identifier: GPL-3.0-or-later

#include "system_jobs.h"
#include "mac_launch_jobs.h"

#include <fcntl.h>
#include <unistd.h>

#if defined(__OHOS__)
#include <CryptoArchitectureKit/crypto_architecture_kit.h>
#include <dirent.h>
#include <sys/stat.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

#include "log.h"
#include "mac_audio.h"
#include "mac_launch_events.h"
#include "mac_dns_jobs.h"
#include "mac_trust.h"
#include "path.h"
#include "proc.h"
#if defined(MINE_TRIAL_XPC)
#include "launchd_xpc.h"
#endif
#endif

namespace idroid::system_jobs {
static LaunchProfile profile;
const LaunchProfile& launch_profile() { return profile; }

#if defined(__OHOS__)
namespace {

struct Job {
  const char* path;
  std::string_view sha256;
  bool xpc_cache = false;
  int fd = -1;
  dev_t device = 0;
  ino_t inode = 0;
};

// Original, unmodified service configuration from the user's 26B131 restore.
constexpr Job originals[] = {
#if defined(MINE_TRIAL_XPC)
    {"/System/Library/xpc/launchd.plist",
     "4b1277b303b8dcdc47980a8071f244e1b2d67fbca672ca8cb7fa834167de52ef", true},
#endif
    {"/System/Library/LaunchDaemons/com.apple.WindowServer.plist",
     "4cc2d674019a2cd7a259dce01fe1aae877ca7aadd7578fce75cf9caf766c4517"},
    {"/System/Library/LaunchDaemons/com.apple.notifyd.plist",
     "627b24feb59a493a50f488bc62ec9e878c333757d4ddb7786a977650ed9b1a05"},
    {"/System/Library/LaunchDaemons/com.apple.loginwindow.plist",
     "961147dabf501201582b19c3e1da63f111595c3f9c67a05dd88fdb50f3037c00"},
    // On the imported volume the original profile has two hard links.
    // Give VideoToolbox a verified, private read-only snapshot just like
    // the manifests above. Do not trust the aliased source or ship the file.
    {"/System/Library/Frameworks/VideoToolbox.framework/Versions/A/XPCServices/"
     "VTDecoderXPCService.xpc/Contents/Resources/VTDecoderSandboxProfile.sb",
     "cf00f6a88cd95bfc7a99fd32f497c8a3fd43d093395339fa8e8c3eb9edc8e3ea"},
};
// All backing descriptors are protected by the same close, dup and stat
// hooks. Prepare the additional group before PID 1, never after a fork.
std::array<Job, std::size(originals) + 1 + std::size(launch_demand::providers)> jobs{};
bool have_jobs = false;
Job roots{mac_trust::pem_path, mac_trust::pem_sha};
struct stat original_pem{};
off_t projected_size = 0;
std::string pem_host;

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

void publish(Job& job, const char* scratch, const void* data, size_t size) {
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
  struct stat info{}, written{};
  int fd = write_all(writer, data, size) && !fchmod(writer, 0400) && !fstat(writer, &written)
               ? open(backing, O_RDONLY | O_CLOEXEC | O_NOFOLLOW) : -1;
  const int removed = unlink(backing);
  close(writer);
  if (fd >= 0 && removed == 0 && fstat(fd, &info) == 0 && info.st_nlink == 0 &&
      info.st_dev == written.st_dev && info.st_ino == written.st_ino &&
      (info.st_mode & 0222) == 0 && info.st_size == static_cast<off_t>(size)) {
    job.fd = fd;
    job.device = info.st_dev;
    job.inode = info.st_ino;
    ILOG(kLoad, "macOS verified read-only job %s", job.path);
    return;
  }
  ILOG(kMissing, "macOS system job backing unavailable: %s", job.path);
  if (fd >= 0) close(fd);
}

bool read_regular(const char* file, size_t limit, std::string& bytes, struct stat& before,
                  int directory = AT_FDCWD) {
  const int fd = openat(directory, file, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) return false;
  bool ok = !fstat(fd, &before) && S_ISREG(before.st_mode) && before.st_size > 0 &&
            static_cast<uint64_t>(before.st_size) <= limit;
  if (ok) {
    bytes.resize(before.st_size);
    struct stat after{};
    ok = read_all(fd, bytes.data(), bytes.size()) &&
         !fstat(fd, &after) && mac_trust::unchanged(before, after);
  }
  close(fd);
  return ok;
}

#if defined(MINE_TRIAL_XPC)
bool intel_service(std::string_view executable) {
  char host[path::kMax];
  if (executable.size()>=sizeof host || path::resolve(std::string(executable).c_str(),true,host))
    return false;
  const std::string_view root(path::root(),path::root_len()), file(host);
  if (root.empty() || !file.starts_with(root) ||
      !file.substr(root.size()).starts_with("/System/Library/Frameworks/")) return false;
  const int fd=open(host,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
  if (fd<0) return false;
  struct stat st{};
  char header[32]{};
  const bool drop=!fstat(fd,&st) && S_ISREG(st.st_mode) && read_all(fd,header,sizeof header) &&
                  mine::launchd_xpc::intel_only({header,sizeof header});
  close(fd);
  return drop;
}
#endif

void load(Job& job, const char* scratch) {
  char host[path::kMax];
  if (path::resolve(job.path, true, host) != 0) return;
  struct stat info{};
  std::string data;
  size_t limit=8192;
#if defined(MINE_TRIAL_XPC)
  if (job.xpc_cache) limit=8*1024*1024;
#endif
  if (!read_regular(host, limit, data, info) ||
      !verify(reinterpret_cast<uint8_t*>(data.data()), data.size(), job.sha256)) {
    ILOG(kMissing, "macOS system job digest mismatch: %s", job.path);
    return;
  }
#if defined(MINE_TRIAL_XPC)
  if (job.xpc_cache) {
    const auto removed=mine::launchd_xpc::Cache(data).filter(intel_service);
    ILOG(kLoad,"macOS XPC service cache intelOnly=%u",removed);
    if (!removed) return;
  }
#endif
  publish(job, scratch, data.data(), data.size());
}

#if !defined(MINE_TRIAL_XPC)
#if defined(MINE_UPDATE_LOOKUP_TRIAL)
bool trial_claimed{};
#endif
// Keep the projected plists outside the guest root. Inheriting a descriptor
// for every on-demand provider across every fork would change the guest's
// descriptor space. Only the existing private launchd cache needs a held fd.
struct EventFiles {
  struct File {
    std::string name;
    struct stat identity{};
  };
  static constexpr size_t base = std::size(launch_events::entries);
#if defined(MINE_UPDATE_LOOKUP_TRIAL)
  static constexpr size_t capacity = base + 1;
#else
  static constexpr size_t capacity = base;
#endif
  std::string dns_host[2];
  bool dns_ready = false;
  std::array<File, capacity + 2> files;
  size_t active{};

  static bool digest(std::string& data, std::string_view hash) {
    return verify(reinterpret_cast<uint8_t*>(data.data()), data.size(), hash);
  }

  static bool matches(const File& file, const struct stat& st) {
    return st.st_nlink == 1 && !(st.st_mode & 0222) && mac_trust::unchanged(file.identity, st);
  }

  bool stage(const char* scratch, const launch_events::Entry& job, File& file) {
    char host[path::kMax];
    std::string data;
    struct stat st{};
    if (path::resolve(job.path, false, host) ||
        std::string_view(host) != std::string(path::root(), path::root_len()) + job.path ||
        !read_regular(host, 64 * 1024, data, st) || !launch_events::project(job, data, digest))
      return false;
    return store(scratch, data, job.projected, file);
  }

  bool store(const char* scratch, const std::string& data, const char* fingerprint, File& file) {
    struct stat st{};
    file.name = std::string(scratch) + "/.launch-" + fingerprint;
    // The session directory is private and protected by the launcher's
    // boot lock. Never overwrite an existing file, even after a crash.
    if (lstat(file.name.c_str(), &st) == 0) {
      if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || (st.st_mode & 0222) ||
          st.st_uid != geteuid()) return false;
    } else {
      if (errno != ENOENT) return false;
      std::string temp = file.name + ".XXXXXX";
      const int fd = mkostemp(temp.data(), O_CLOEXEC);
      if (fd < 0) return false;
      const bool written = write_all(fd, data.data(), data.size()) && !fchmod(fd, 0400);
      const bool closed = close(fd) == 0;
      const bool linked = written && closed && link(temp.c_str(), file.name.c_str()) == 0;
      if (unlink(temp.c_str()) || !linked) return false;
    }
    std::string saved;
    return read_regular(file.name.c_str(), 64 * 1024, saved, file.identity) &&
           file.identity.st_uid == geteuid() && matches(file, file.identity) && saved == data;
  }

  bool stage_dns(const char* scratch, std::string& cache) {
    if (!getenv("MINE_DESKTOP_NET") || getenv("MINE_NATIVE_DNSSD")) return false;
    char host[path::kMax];
    struct stat st{};
    std::string helper, manifests[2];
    if (path::resolve("/Library/MineTLV/mine-desktop-network", false, host) ||
        !read_regular(host, 512 * 1024, helper, st) ||
        helper.find("mine.desktop.dnssd") == std::string::npos ||
        helper.find("com.apple.dnssd.service") == std::string::npos) return false;
    for (unsigned i = 0; i < 2; ++i) {
      if (path::resolve(dns_jobs::paths[i], false, host) ||
          !read_regular(host, 64 * 1024, manifests[i], st)) return false;
      dns_host[i] = host;
    }
    return dns_jobs::prepare(cache, manifests, digest, [&](unsigned i, const auto& data, const char* hash) {
      return store(scratch, data, hash, files[capacity + i]);
    });
  }

  size_t prepare(const char* scratch, std::string& cache) {
    char dir[path::kMax];
    const std::string_view root(path::root(), path::root_len());
    if (!realpath(scratch, dir) || root.empty() || root == "/") return 0;
    if (std::string_view(dir).starts_with(root) &&
        (!dir[root.size()] || dir[root.size()] == '/')) return 0;
    if (!launch_events::prepare(cache, [&](const auto& job) {
      if (stage(dir, job, files[&job - launch_events::entries])) return true;
      ILOG(kLoad, "macOS launchd event fallback index=%u", unsigned(&job - launch_events::entries));
      return false;
    }, digest)) return 0;
#if defined(MINE_UPDATE_LOOKUP_TRIAL)
    if (trial_claimed && launch_events::prepare_update(cache, [&](const auto& job) {
          return stage(dir, job, files[base]);
        }, digest)) return base + 1;
#endif
    dns_ready = stage_dns(dir, cache);
    ILOG(kLoad, "macOS desktop DNS service projected=%d", int(dns_ready));
    return base;
  }

  const File* lookup(std::string_view host) const {
    if (!active) return nullptr;
    if (dns_ready) {
      for (unsigned i = 0; i < 2; ++i)
        if (host == dns_host[i]) return &files[capacity + i];
    }
    const std::string_view root(path::root(), path::root_len());
    if (!host.starts_with(root)) return nullptr;
#if defined(MINE_UPDATE_LOOKUP_TRIAL)
    if (active > base && host.substr(root.size()) == launch_events::update.path) return &files[base];
#endif
    const auto* entry = launch_events::find(host.substr(root.size()));
    return entry ? &files[entry - launch_events::entries] : nullptr;
  }

  int open_snapshot(const File& file, int flags) const {
    if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC))) {
      errno = EROFS;
      return -1;
    }
    const int fd = open(file.name.c_str(), flags | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st{};
    if (fstat(fd, &st) == 0 && matches(file, st) &&
        ((flags & (O_PATH | O_NONBLOCK)) || fcntl(fd, F_SETFL, flags) == 0)) {
#if defined(MINE_DESKTOP_PROBE)
      if (proc::self_pid() == 1 && !(flags & O_PATH) && &file < files.data() + capacity) {
        static std::atomic<bool> seen[capacity]{};
        static std::atomic<unsigned> opened{};
        if (!seen[&file - files.data()].exchange(true, std::memory_order_relaxed)) {
          const unsigned n = opened.fetch_add(1, std::memory_order_relaxed) + 1;
          if ((n & (n - 1)) == 0 || n == active)
            ILOG(kLoad, "macOS launchd event manifests opened=%u", n);
        }
      }
#endif
      return fd;
    }
    close(fd);
    errno = EIO;
    return -1;
  }

  const char* guest(const struct stat& st) const {
    if (!active || st.st_nlink != 1 || !S_ISREG(st.st_mode) || (st.st_mode & 0222)) return nullptr;
#if defined(MINE_UPDATE_LOOKUP_TRIAL)
    if (active > base && matches(files[base], st)) return launch_events::update.path;
#endif
    if (dns_ready) {
      for (unsigned i = 0; i < 2; ++i)
        if (matches(files[capacity + i], st)) return dns_jobs::paths[i];
    }
    for (size_t i = 0; i < base; ++i)
      if (matches(files[i], st)) return launch_events::entries[i].path;
    return nullptr;
  }
};
EventFiles event_files{};

bool load_demand(const char* scratch) {
  // Commit the entire group or no view at all. In particular a bad cache
  // must not leave individually valid XML descriptors in the open/stat map.
  std::array<Job, std::size(launch_demand::providers) + 1> pending{};
  static_assert(std::size(pending) <= 32);  // first-open bitmask
  size_t next = 0;
  size_t extended = 0;
  auto stage = [&](const launch_demand::Manifest& item) {
    char host[path::kMax];
    struct stat st{};
    std::string bytes;
    if (path::resolve(item.path, false, host) ||
        !read_regular(host, item.pairs ? 16384 : 3 * 1024 * 1024, bytes, st) ||
        !launch_demand::project(item, bytes, EventFiles::digest)) return false;
    if (!item.pairs) extended = event_files.prepare(scratch, bytes);
    auto& job = pending[next++];
    job = Job{item.path, item.original};
    publish(job, scratch, bytes.data(), bytes.size());
    return job.fd >= 0;
  };
  auto complete = [&] {
    for (const auto& item : launch_demand::providers)
      if (!stage(item)) return false;
    return stage(launch_demand::cache);
  };
  if (complete()) {
    std::copy(pending.begin(), pending.end(), jobs.begin() + std::size(originals));
    event_files.active = extended;
    ILOG(kLoad, "macOS launchd event projections=%u", unsigned(extended));
    return true;
  }
  for (const auto& job : pending) if (job.fd >= 0) close(job.fd);
  return false;
}
#endif

void index_settings() {
  constexpr auto folder = "/System/Library/ExtensionKit/Extensions";
  char host[path::kMax];
  if (path::resolve(folder, false, host)) return;
  DIR* dir = opendir(host);
  if (!dir) return;
  std::string bytes;
  unsigned scanned = 0;
  while (auto* entry = readdir(dir)) {
    if (!std::string_view(entry->d_name).ends_with(".appex")) continue;
    if (scanned == 512) break;
    ++scanned;
    // Walk only real system directories. Never follow an imported symlink
    // or search user-installed extension locations for scheduling hints.
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int bundle = openat(dirfd(dir),entry->d_name,flags);
    if (bundle < 0) continue;
    int contents = openat(bundle,"Contents",flags);
    close(bundle);
    if (contents < 0) continue;
    struct stat info{};
    if (read_regular("Info.plist",65536,bytes,info,contents))
      settings_panes.add(bytes, [&] {
        std::string stem(entry->d_name);
        stem.resize(stem.size() - std::string_view(".appex").size());
        if (stem.empty() || stem == "." || stem == "..") return false;
        int macos = openat(contents, "MacOS", flags);
        if (macos < 0) return false;
        struct stat binary{};
        bool ok = !fstatat(macos, stem.c_str(), &binary, AT_SYMLINK_NOFOLLOW) &&
                  S_ISREG(binary.st_mode) && binary.st_size > 0 && (binary.st_mode & 0111);
        close(macos);
        return ok;
      });
    close(contents);
  }
  closedir(dir);
  ILOG(kLoad, "macOS Settings index panes=%zu scanned=%u", settings_panes.count,scanned);
}

void load_roots(const char* scratch) {
  char file[path::kMax], table_file[path::kMax];
  if (path::resolve(mac_trust::pem_path, false, file) ||
      path::resolve(mac_trust::table_path, false, table_file)) return;
  std::string pem, table, device;
  struct stat info{};
  if (!read_regular(file, 512 * 1024, pem, original_pem) ||
      !read_regular(table_file, 512 * 1024, table, info) ||
      !read_regular(mac_trust::device_path, 512 * 1024, device, info) ||
      info.st_uid != 0 || (info.st_mode & 0022)) return;
  const auto extra = mac_trust::supplement(pem, table, device,
      [](std::string_view bytes, std::string_view sha) {
        // OH_CryptoDigest_Update takes a mutable pointer but only reads it.
        return verify(reinterpret_cast<uint8_t*>(const_cast<char*>(bytes.data())), bytes.size(), sha);
      });
  if (extra.empty()) return;
  if (pem.back() != '\n') pem += '\n';
  pem += extra;
  pem_host = file;
  projected_size = pem.size();
  publish(roots, scratch, pem.data(), pem.size());
  if (roots.fd >= 0)
    ILOG(kLoad, "macOS TLS verified shared public root, PEM bytes %zu", pem.size());
}

int reopen(const Job& job, int flags) {
  char fd_path[64];
  snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d", job.fd);
  return open(fd_path, flags & ~O_NOFOLLOW);
}

const Job* lookup(std::string_view host) {
  const std::string_view root(path::root(), path::root_len());
  if (!root.empty() && host.starts_with(root)) {
    const auto guest = host.substr(root.size());
    for (const auto& job : jobs)
      if (job.fd >= 0 && guest == job.path) return &job;
  }
  return nullptr;
}

bool snapshot_identity(const Job& job, struct stat& info) {
  struct stat st{};
  const int flags = fcntl(job.fd, F_GETFL);
  if (flags < 0 || (flags & O_ACCMODE) != O_RDONLY || fstat(job.fd, &st) ||
      !S_ISREG(st.st_mode) || st.st_nlink != 0 || (st.st_mode & 0222) ||
      st.st_dev != job.device || st.st_ino != job.inode) return false;
  info = st;
  return true;
}

}  // namespace

bool previous_helper(const char* name, char* data, size_t size) {
  // Only replace known shipped previews. The multi-window release (209)
  // has the same length as its predecessor but a different digest.
  auto* bytes = reinterpret_cast<uint8_t*>(data);
  if (!strcmp(name, "mine-web-start")) {
    if (size == 54432)  // 0.1.1
      return verify(bytes, size, "20c1316a365b08d5e2ab0156535e5addbb25020e208d34e81c663f3906460063");
    if (size == 54704)  // 0.1.2
      return verify(bytes, size, "c2069dc02c5e1638f9964c0fc1aee347864596a4f8a7905a861b16b57d8a1f9c");
    if (size == 55312)  // Dock readiness trial
      return verify(bytes, size, "4b5cd46d3f75e619cd246e475956b6e2c34e078984e372216e3ff7e2fd07f8d5");
    return false;
  }
  if (strcmp(name, "mine-desktop-backdrop")) return false;
  if (size == 188976)  // 1.0.6 internal hardware probe, superseded by native powerd
    return verify(bytes, size, "1e9c9a087fa4472ffb4ba1a588a4672a4ffb9907da262745f34b8f1afe1b05c2");
  if (size == 188016)  // Window outlines before tab restoration reconciliation
    return verify(bytes, size, "33c2b8dc459e20eaec690c00fcbfe9d1d00f09f35b9ab4f108557e28a8ac51bc");
  if (size == 187392)  // Corner badges for repeated applications
    return verify(bytes, size, "97c91591c572a089f7b788e6992eb2b962ec7734556a6b9b3119f2bb6a00019a");
  if (size == 187168)  // Multi-window slots and single-window corner badges
    return verify(bytes, size, "2a46934070ea390a62fc2ba2719f4e44f2ef6abf16fc984b78c4386ac2dfb3d4") ||
           verify(bytes, size, "cf735daa1a53bd7dce1102a854ff714b8cdc6ea344ffc2ed0d5fa1172057aa8e");
  if (size == 170320)  // Interpolation before and after final measurement
    return verify(bytes, size, "a7da479e282ce2dfba019a4d9c8cfa33857248a17dfa130d2a3682fabc752fe0") ||
           verify(bytes, size, "2975673dbf85aea0d1ebdd8e2e559156c605f76ac5399d60fbc826e0282ae212") ||
           verify(bytes, size, "0d3cff39b978dc1ac941db5fcf604fe2514d9dffc521c1c557489fd282ec7716") ||
           verify(bytes, size, "c0414f5d67be9be386d54533115349d6421dba2fa1581d9a35cbdaa606fe06e5");
  if (size == 170240)  // Bounded native slide trial
    return verify(bytes, size, "d6413ce6f8a266bd6fdac25705079d79f5d4142b8ad7439c6a8a010ac7f02324");
  if (size == 170224)  // AppKit grouped Apps panel
    return verify(bytes, size, "85b4792767e8b736eb9dc26d26a75fb286cc74d775f8ae6dd56ed030cc6fbc06");
  if (size == 169168)  // Button-triggered Dock tracking
    return verify(bytes, size, "30281e739b401bdca16c54d4cb5c8ea6fcfecf8f215f0ea45844e86a2cfdeab7");
  if (size == 169104)  // Native motion timer and dual-edge trials
    return verify(bytes, size, "83230730d502277da3057a695e5037049456ebbf6d825a27681bd1fb76bab031") ||
           verify(bytes, size, "358dcd1507bd59512173b8936a908344501075f5c317d2ed4ecb6a6c45e102b0");
  if (size == 168896)  // First native edge tracking trial
    return verify(bytes, size, "3c21339fdf1749821d27d8587001ee76c8457ec9b78bd7aca95f4d1a75363d6a");
  if (size == 168592)  // Native Dock artwork comparison
    return verify(bytes, size, "3007f56ea405a0416091c8a14c0911c61d7652f66488325873b58cb7039a7778");
  if (size == 168576)  // Finder activation and startup handoff
    return verify(bytes, size, "a6ba5a90b4b31c2d9453749f991114b5a5f21d9a58bc7fdf232ae403c90c31eb");
  if (size == 168528)  // Workspace activation at login
    return verify(bytes, size, "a4a5de0f5a70f95f0a6923d4de799e300a8b372002cf877daff1f6e871519e94");
  if (size == 168016)  // Process Manager desktop test
    return verify(bytes, size, "46d9c2f16fcc391ae2bbb55a722cddcaa3bb1893bca07294037557bf0685b6ae");
  if (size == 168160)  // Desktop activation event trial
    return verify(bytes, size, "cead37b7e8835853f007a7b3877873c6c3258db5e4e660df2322a932a0d18657");
  if (size == 167872)  // Finder process snapshot
    return verify(bytes, size, "b5e59e225aa16a08f9d81374adf840f917852bbb3b36def3f184d68e1b674ecc");
  if (size == 167792)  // Foreground agent eligibility probe
    return verify(bytes, size, "53856e910e89e712b9c3101117a7c89cd3b7a57f35bd06513cddc436a65be756");
  if (size == 167552)  // Initial desktop menu handoff
    return verify(bytes, size, "f0060e3951bfcd789e766b5a103b16ab4d00d743f590842d3c60134aebd901a7");
  if (size == 167472)  // Native Dock ordered-out window tracking
    return verify(bytes, size, "8200bf904268cd241a1b1e07ff95eed971b6efe8ce81294f792c9e8e9ec87859");
  if (size == 167424)  // Native Dock transition and cache check
    return verify(bytes, size, "dee0532ecebfb1419efdcd2581279984f6538fffa69afb9f42e0810339f6c5f7");
  if (size == 167360)  // First native Dock edge measurement
    return verify(bytes, size, "faba1532e2d56db4b8c111c35b36090eb832ae1ca07343f2e23161ff625ed129");
  if (size == 150624)  // Verified foreground menu handoff
    return verify(bytes, size, "fef668e55f1455d8a7082238b782fff2e54d7bfcfbe2ea56db88917a7216da53");
  if (size == 150464)  // Windowless foreground diagnostics
    return verify(bytes, size, "6572b412db870179fc84d4fd3c8089c3899bdbf769877acd8f02107e6b674e67");
  if (size == 150448)  // Windowed menu handoff diagnostics
    return verify(bytes, size, "acf87b61d5074cfd137202920c05bd6f95c2d24cb3411141c519a694e55c0edb");
  if (size == 150288)  // Initial menu handoff experiment
    return verify(bytes, size, "4e83462b1c1ba731c3849beb1200decca73097f4a1d724eba858c97903e6a7eb");
  if (size == 150192)  // Windowed tabs and verified login restoration
    return verify(bytes, size, "a044bb0ac60dd1d0df60ee1bdcf8f342acab1f6fde12e78347f951e53476dda1") ||
           verify(bytes, size, "149658db2bef67fb41151336a97663630167e6340c080866d7e5aaf294037f21");
  if (size == 150160)  // Fullscreen toolbar classification, before windowed tabs
    return verify(bytes, size, "32003269540a6a32e40a182f60da6396f4be6fac120cfe9347a2ac03037f7f8c");
  if (size == 150112)  // Before fullscreen Space and tab toolbar classification
    return verify(bytes, size, "6f362d442ac8fa6341817b69f1bdf691e12872815dbd131f5a27ce8bb9f25edd") ||
           verify(bytes, size, "ed6f4f9a4de9c8bc12905ef7c4bf78473c2e969e6b30c157a8fa42be1ea2228d");
  if (size == 150080)  // Dynamic restored window cache
    return verify(bytes, size, "5e734d815df86cecfb49be6c1bb30fbeb22514e0657d6a0a8b3983d028762431");
  if (size == 149952)  // Pinned-only restored window cache
    return verify(bytes, size, "6c2a0f7e0e84796ccff8ae325ce3642559ffe595d100b3269463affad7ecebe3");
  if (size == 149920)  // Pro S saved miniature trial
    return verify(bytes, size, "acee9db99d276298b69a54d44b19e9e0470b68c55abdab6b8ff3ab358a522442");
  if (size == 149408)  // Pro S fullscreen grid and empty-stack trials
    return verify(bytes, size, "0b997c52b5fe4409a7d103d7592098099c5936b118f00f6eb62987ed4b972677") ||
           verify(bytes, size, "dab4859011860832d9ade82d890965e85680fa653b241882aa6bfc7e87683cb8");
  if (size == 149504)  // Pro S retained-window trial
    return verify(bytes, size, "2fbad6dde3c2878a1718e72ae86136e53609a9b294232afb9f3ef4df441fff05");
  // These artifacts are present on already imported Data volumes. The
  // corresponding signed device HAP and unsigned APP shipped identical helpers.
  if (size == 148960)  // 0.1.1
    return verify(bytes, size, "816df7844b3815800bf3174ade01ada53e7320368698103bc90f64c8d71d51e4");
  if (size == 149232)  // 0.1.2
    return verify(bytes, size, "05e0076768a75bc57c1c634729c0c8b517f0826712d11a556bf64b60758801af");
  if (size == 149264)  // Dock readiness and session trials
    return verify(bytes, size, "221ade58db163db2376427d70cda9e08f63cb4a6a3029c07bfdba62cbcce9000") ||
           verify(bytes, size, "776b2f8efec8f0cf83f67e8c9443e8689dc6e1d5ebacb804319a6525d5306d8f");
  if (size == 148464)
    return verify(bytes, size, "ae2488dc930de135b710e717f2026cbbe24a2fb061909d8b35a002e2a35d1005");
  if (size == 148208)
    return verify(bytes, size, "bcc9aee1996086d4017dcd12425d9cd952f59382b80ebfec2124a8420e2d3a2e");
  if (size == 129024)
    return verify(bytes, size, "943e061c3accf3e7106136a384d1c8c822ae4a2ac0e51cf560c8eab712b12e96");
  if (size == 128720)
    return verify(bytes, size, "90b4b0e0fc12d28290ee5b554cb67711bc9cc0a973e941cf3782c77d399a49c3") ||
           verify(bytes, size, "461697da1ae04d087114d6bc13f2830ece71a81575c7bdb63e671a1f981de702");
  if (size == 127920)
    return verify(bytes, size, "26797d9ba818c4587bf62bd2025277bb327f57710646e9a0864cdcb64f2189de");
  if (size == 127696)
    return verify(bytes, size, "3a9b462b7ea610801296a99c278493e71dcd456e2b51bf4edf61f63ecc0dfefb");
  if (size == 127472)
    return verify(bytes, size, "3fad97b15cec6f1b40c80981d70af56b140ea7ba8ece3a407236de2fa2ba2f46");
  if (size == 127600)
    return verify(bytes, size, "b62a55ee3aaa9f629b6831a5984ffaa798c31f574eb4dfbdaae3fd96364f26f1");
  if (size == 127744)
    return verify(bytes, size, "a1ec5be8320534110c9c714d21e414546a8a178f8207f9bb565b3b459d8d29f6") ||
           verify(bytes, size, "817be697d96c2db3fffcb500bd07d5c8f136266e08ca954e461c819587f98d0f") ||
           verify(bytes, size, "c2d1412ac6c0d915f8a50e8d03b0c1ecc01d3adec4ac8772cfff9fb2d9cfb342");
  if (size == 127552)
    return verify(bytes, size, "258a43bff728637ed4fb449d1b18123c610a60df2135c0a3e605d601671f338d");
  if (size == 124320)
    return verify(bytes, size, "9406b1ff8585da5a74ff4608281c150f5d99d1078555a3ae7bd55ecdb493c2c8") ||
           verify(bytes, size, "3d2ec2946e2eb70f456cfa0e818a25f9f507f0cc4a3c5d7e03849ff117013dc8") ||
           verify(bytes, size, "8868a56960bdfac82983d183e6c3387eb6279963d9fa21bee71a7e876eda2c61");
  if (size == 124656)
    return verify(bytes, size, "ad8ee7c6c906a198eff27e53c12735455d1440599fa81ae31914b6468aaa2601");
  if (size == 124384)
    return verify(bytes, size, "b033188420bef447bb99d6dbce9bd3f313018b39978f60f345979904fa2f9160");
  if (size == 124272)
    return verify(bytes, size, "39cb51776052ba08a5dac2b1ea67c8879456af6f5fb9b6a6958d2275c9a81cab") ||
           verify(bytes, size, "5a92163c49a93fa3a5327a72462d902c154812144973054ebc0681edffc61d66");
  if (size == 106896)
    return verify(bytes, size, "b8a03b652cc3ccf11c6553a2040525ec836c4bf0a7f7276485112b38ddd1d234");
  if (size == 106816)
    return verify(bytes, size, "321a175a5c344ccf4ce1478422e9b5318a5aeaac37621c7de6780252422abe4d");
  if (size == 106160)
    return verify(bytes, size, "3c2251cb6fee62d5b68491f6e4237b873dd79522473526a99a9c0c61fcfccb10");
  if (size == 100320)
    return verify(bytes, size, "5a49b9611a02d3126dd2e0b6033e354909f69c36724a7ea7d7573b81e42f978d") ||
           verify(bytes, size, "f8ac4a607c465cfd9e5c11292a80794c147631ef567e923edfb142aeac45de88");
  if (size == 100224)
    return verify(bytes, size, "669bcefebcae3d3308cbbde356c5ac9e95f9c60631aed96406189ef383673aa5");
  if (size != 82432) return false;
  return verify(bytes, size, "04103d7b97a35aca63ea32c247842a173e28363c29095a0c96cdec9b01bf815e") ||
         verify(bytes, size, "f5d1568b18690af19a634212962c30be4e542489063d4d58d2953f32542db4fb");
}
#endif

#if defined(MINE_UPDATE_LOOKUP_TRIAL) && defined(__OHOS__)
// Called under boot.lock for the imported local desktop only. Consume the
// trial before PID 1 even if preparation fails or the host is later killed.
// This marker is outside the guest and outside the transient session cache.
void claim_update_trial(const char* app_dir) {
  trial_claimed = false;
  const int dir = open(app_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dir < 0) return;
  const int fd = openat(dir, ".hsm-r17-update-lookup-used",
                        O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd >= 0) {
    const bool saved = fsync(fd) == 0;
    trial_claimed = close(fd) == 0 && saved && fsync(dir) == 0;
  }
  close(dir);
}
#endif

void initialize(const char* scratch) {
#if defined(__OHOS__)
  if (scratch) {
    index_settings();
    for (size_t i = 0; i < std::size(originals); ++i) {
      jobs[i] = originals[i];
      load(jobs[i], scratch);
    }
  }
  profile = LaunchProfile::prepare([](const char* name) { return getenv(name) != nullptr; }, [&] {
#if !defined(MINE_TRIAL_XPC)
    return scratch && load_demand(scratch);
#else
    return false;
#endif
  });
#if defined(MINE_UPDATE_LOOKUP_TRIAL)
  profile.update_lookup = profile.demand && event_files.active > EventFiles::base;
  ILOG(kLoad, "macOS update lookup trial claimed=%d active=%d", int(trial_claimed),
       int(profile.update_lookup));
#endif
  if (!scratch) return;
#if !defined(MINE_TRIAL_XPC)
  ILOG(kLoad, "macOS Settings on-demand providers=%u",
       profile.demand ? unsigned(std::size(launch_demand::providers)) : 0u);
#endif
  load_roots(scratch);
  have_jobs = roots.fd >= 0 || std::any_of(jobs.begin(), jobs.end(), [](const Job& j) { return j.fd >= 0; });
#endif
}

bool demand_ready() { return profile.demand; }
bool dns_active() {
#if defined(__OHOS__) && !defined(MINE_TRIAL_XPC)
  return profile.demand && event_files.active && event_files.dns_ready;
#else
  return false;
#endif
}

int open_file(const char* host_path, int flags, int mode) {
#if defined(__OHOS__)
  if (!have_jobs) return open(host_path, flags, mode);
  const std::string_view root(path::root(), path::root_len());
  const std::string_view host(host_path);
#if !defined(MINE_TRIAL_XPC)
  if (const auto* file = event_files.lookup(host)) return event_files.open_snapshot(*file, flags);
#endif
  if (host.starts_with(root)) {
    if (roots.fd >= 0 && host == pem_host && (flags & O_ACCMODE) == O_RDONLY &&
        !(flags & (O_CREAT | O_TRUNC | O_PATH | O_DIRECTORY))) {
      // Respect permissions and user replacements even during a session.
      // Reopen the projection only after opening the exact original inode.
      const int source = open(host_path, flags, mode);
      struct stat current{};
      if (source < 0 || fstat(source, &current) || !mac_trust::unchanged(original_pem, current))
        return source;
      const int projected = reopen(roots, flags);
      if (projected < 0) return source;
      close(source);
      return projected;
    }
    if (const Job* job = lookup(host)) {
      if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC))) {
        errno = EROFS;
        return -1;
      }
      // Reopen the backing inode for each guest open so offsets are independent.
#if defined(MINE_TRIAL_XPC)
      if (job->xpc_cache) ILOG(kLoad,"macOS XPC service cache opened");
#endif
      int fd = reopen(*job, flags);
      if (fd >= 0 && profile.demand && job >= jobs.data() + std::size(originals) &&
          proc::self_pid() == 1) {
        // Only record the first successful launchd open of each fixed file.
        static std::atomic<unsigned> seen{};
        const unsigned index = unsigned(job - jobs.data() - std::size(originals));
        if (!(seen.fetch_or(1u << index, std::memory_order_relaxed) & (1u << index)))
          ILOG(kLoad, "macOS Settings on-demand launchd open=%u", index);
      }
      return fd;
    }
  }
#endif
  return open(host_path, flags, mode);
}

// Named queries and open must refer to the same verified inode. Never
// transfer its protection to the original inode or any other hard link.
bool snapshot_stat(const char* host_path, struct stat& info) {
#if defined(__OHOS__)
  if (have_jobs && host_path) {
#if !defined(MINE_TRIAL_XPC)
    if (const auto* file = event_files.lookup(host_path)) {
      struct stat current{};
      if (lstat(file->name.c_str(), &current) || !EventFiles::matches(*file, current)) return false;
      info = current;
      return true;
    }
#endif
    if (const auto* job = lookup(host_path)) return snapshot_identity(*job, info);
  }
#endif
  return false;
}

void project_stat(const char* host_path, struct stat& info) {
#if defined(__OHOS__)
  if (S_ISREG(info.st_mode) && snapshot_stat(host_path, info)) return;
  if (roots.fd >= 0 && info.st_ino == original_pem.st_ino && host_path &&
      pem_host == host_path && mac_trust::unchanged(original_pem, info))
    info.st_size = projected_size;
#endif
}

const char* guest_path(int fd) {
#if defined(__OHOS__)
  if (!have_jobs || fd < 0) return nullptr;
  struct stat info{};
  if (fstat(fd, &info) != 0) return nullptr;
#if !defined(MINE_TRIAL_XPC)
  if (info.st_nlink == 1) return event_files.guest(info);
#endif
  if (info.st_nlink != 0) return nullptr;
  if (roots.fd >= 0 && roots.device == info.st_dev && roots.inode == info.st_ino) return roots.path;
  for (const auto& job : jobs) {
    if (job.fd >= 0 && job.device == info.st_dev && job.inode == info.st_ino) return job.path;
  }
#endif
  return nullptr;
}

bool is_backing_fd(int fd) {
#if defined(__OHOS__)
  if (fd >= 0 && fd == mac_audio::output) return true;
  if (!have_jobs || fd < 0) return false;
  if (roots.fd == fd) return true;
  for (const auto& job : jobs) {
    if (job.fd == fd) return true;
  }
#endif
  return false;
}

}  // namespace idroid::system_jobs
