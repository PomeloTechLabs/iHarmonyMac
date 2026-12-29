// SPDX-License-Identifier: GPL-3.0-or-later
// Linux, run only via check_launch_snapshots.py on a disposable firmware subset.
#include "system_jobs.h"
#include "mac_launch_events.h"
#include "mac_dns_jobs.h"
#include "mac_launch_jobs.h"
#include "mac_pipe.h"
#include "path.h"
#include "log.h"
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fcntl.h>
#include <openssl/evp.h>
#include <sys/mman.h>
#include <sys/wait.h>

namespace idroid::proc { int32_t self_pid() { return 1; } }

using namespace idroid;
namespace fs = std::filesystem;

// A held snapshot has been unlinked. An event file is reopened by name,
// without adding a private fd per service to every guest process.
static void check(const char* name, std::string_view hash, bool active, bool held) {
  char file[path::kMax];
  assert(!path::resolve(name, false, file));
  struct stat original{}, named{}, opened{};
  const bool exists = !lstat(file, &original);
  assert(system_jobs::snapshot_stat(file, named) == active);
  if (!active) {
    if (exists && S_ISREG(original.st_mode)) {
      const int fd = system_jobs::open_file(file, O_RDONLY, 0);
      assert(fd >= 0 && !system_jobs::guest_path(fd));
      assert(!fstat(fd, &opened) && opened.st_ino == original.st_ino);
      close(fd);
    }
    return;
  }
  assert(exists && S_ISREG(original.st_mode));
  const int a = system_jobs::open_file(file, O_RDONLY | O_CLOEXEC | O_NOFOLLOW, 0);
  const int b = system_jobs::open_file(file, O_RDONLY, 0);
  assert(a >= 0 && b >= 0 && a != b && (fcntl(a, F_GETFD) & FD_CLOEXEC));
  assert(!system_jobs::is_backing_fd(a) && !system_jobs::is_backing_fd(b));
  const auto* guest = system_jobs::guest_path(a);
  assert(guest && !strcmp(guest, name));
  assert(!fstat(a, &opened) && opened.st_nlink == (held ? 0u : 1u));
  // The HSM helper gains a MachServices dictionary. System files and the
  // aggregate cache preserve the original byte length.
  constexpr char added[] = "<key>MachServices</key><dict><key>com.apple.dnssd.service</key><true/></dict>";
  const off_t extra = !strcmp(name, dns_jobs::paths[1]) ? sizeof(added) - 1 : 0;
  assert(opened.st_size == original.st_size + extra && opened.st_size == named.st_size);
  assert(opened.st_ino != original.st_ino);
  assert(opened.st_ino == named.st_ino && !(opened.st_mode & 0222));
  system_jobs::project_stat(file, original);
  assert(opened.st_ino == original.st_ino);
  char c;
  assert(read(a, &c, 1) == 1 && lseek(b, 0, SEEK_CUR) == 0);
  for (int flags : {O_WRONLY, O_RDWR, O_RDONLY | O_TRUNC})
    assert(system_jobs::open_file(file, flags, 0) == -1 && errno == EROFS);
  assert(pwrite(a, &c, 1, 0) < 0 && errno == EBADF);
  assert(mmap(nullptr, opened.st_size, PROT_WRITE, MAP_SHARED, a, 0) == MAP_FAILED);
  void* data = mmap(nullptr, opened.st_size, PROT_READ, MAP_PRIVATE, b, 0);
  assert(data != MAP_FAILED);
  unsigned char digest[32]{};
  unsigned int len = 0;
  assert(EVP_Digest(data, opened.st_size, digest, &len, EVP_sha256(), nullptr) == 1 && len == 32);
  char hex[65];
  for (int i = 0; i < 32; i++) snprintf(hex + i*2, 3, "%02x", digest[i]);
  assert(hash == hex);
  munmap(data, opened.st_size);
  macpipe::remember(a);
  assert(macpipe::on_exec(system_jobs::is_backing_fd) == 1);
  assert(fcntl(a, F_GETFD) == -1 && errno == EBADF && fcntl(b, F_GETFD) == 0);
  close(b);
}

int main(int argc, char** argv) {
  assert(argc == 4 || argc == 5);
  path::set_root(argv[1]);
  path::configure_macos_firmlinks();
  g_log_mask = static_cast<uint32_t>(Log::kLoad);
  log_init();
  const std::string_view mode = argv[3];
  const bool trial = mode == "trial";
  const bool dns = mode == "dns";
  const bool full = mode == "full" || trial || mode.starts_with("dns");
  if (mode.starts_with("dns")) setenv("MINE_DESKTOP_NET", "test", 1);
  if (mode == "dns-off") setenv("MINE_NATIVE_DNSSD", "1", 1);
  const bool active = full || mode == "settings";
  if (mode != "nodisplay") setenv("MINE_TEST_VIRTUAL_DISPLAY", "1", 1);
  if (mode != "standard") setenv("MINE_TEST_LOCAL_SERVICES", "1", 1);
#if defined(MINE_UPDATE_LOOKUP_TRIAL)
  if (argc == 5) {
    system_jobs::claim_update_trial(argv[4]);
    if (mode == "interrupted") _exit(0);
  }
#endif
  system_jobs::initialize(argv[2]);
  const auto& profile = system_jobs::launch_profile();
  assert(profile.demand == active && system_jobs::demand_ready() == active);
  assert(profile.desktop == (mode != "nodisplay"));
  assert(profile.local == (profile.desktop && mode != "standard"));
  const bool hidden = profile.desktop && !active;
  assert(profile.omit("com.apple.assistantd.plist", false) == hidden);
  assert(profile.omit("com.apple.contextstored.plist", true) == hidden);
  assert(!profile.omit("com.apple.identityservicesd.plist", false));
  assert(!profile.omit("com.apple.replayd.plist", false));
  check("/System/Library/LaunchAgents/com.apple.replayd.plist", {}, false, false);
  assert(profile.omit("com.apple.softwareupdated.plist", true) == (profile.local && !trial));
  assert(!profile.omit("com.apple.softwareupdated.plist", false));
  assert(profile.omit("com.apple.mobile.softwareupdated.plist", true) == profile.local);
  assert(profile.omit("com.apple.suhelperd.plist", true) == profile.local);
  unsetenv("MINE_TEST_LOCAL_SERVICES");
  unsetenv("MINE_TEST_VIRTUAL_DISPLAY");
  setenv("MINE_MAC_APPLE_PUSH", "1", 1);
  assert(profile.omit("com.apple.assistantd.plist", false) == hidden);
  assert(profile.omit("com.apple.apsd.plist", true) == profile.desktop);
  int count = 0;
  for (int i = 0; i < 1024; i++) {
    if (!system_jobs::is_backing_fd(i)) continue;
    assert(fcntl(i, F_GETFD) >= 0);
    macpipe::remember(i);
    ++count;
  }
  assert(count == (active ? 4 : 0));
  if (full) {
    const auto files = std::distance(fs::directory_iterator(argv[2]), {});
    const auto base = std::size(launch_events::entries);
    // An inactive trial may have left a cached file. It must be unreachable.
    if (mode.starts_with("dns")) assert(size_t(files) >= base && size_t(files) <= base + 2);
    else assert(size_t(files) == base + trial || (!trial && argc == 5 && size_t(files) == base + 1));
  }
  for (const auto& job : launch_events::entries) check(job.path, job.projected, full, false);
  for (const auto& job : launch_demand::providers) check(job.path, job.projected, active, true);
  const auto& cache = launch_demand::cache;
  auto hash = full ? std::string_view(launch_events::cache_digest) : cache.projected;
#if defined(MINE_UPDATE_LOOKUP_TRIAL)
  assert(profile.update_lookup == trial);
  check(launch_events::update.path, launch_events::update.projected, trial, false);
  if (trial) hash = launch_events::update_digest;
#endif
  assert(system_jobs::dns_active() == dns);
  if (mode.starts_with("dns")) {
    if (dns) hash = dns_jobs::cache_digest;
    for (unsigned i = 0; i < 2; ++i) check(dns_jobs::paths[i], dns_jobs::projected[i], dns, false);
  }
  check(cache.path, hash, active, true);
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    check(cache.path, hash, active, true);
    const auto& first = launch_events::entries[0];
    check(first.path, first.projected, full, false);
    _exit(0);
  }
  int status;
  assert(waitpid(child, &status, 0) == child && status == 0);
}
