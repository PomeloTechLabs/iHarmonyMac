// SPDX-License-Identifier: GPL-3.0-or-later

// BSD system calls.
#include <dirent.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <utility>

#include "hostlink.h"
#include "mac_link.h"
#include "mac_wifi.h"
#include "mac_audio.h"
#include "fsevents_device.h"
#include "setup_disk.h"
#include "audit_device.h"
#include "iokit.h"
#include "darwin.h"
#include "loader.h"
#include "mac_inherited_text.h"
#include "isa_compat.h"
#include "log.h"
#include "memobj.h"
#include "path.h"
#include "mac_pipe.h"
#include "mac_route.h"
#include "mac_iovec.h"
#include "mac_sendfile.h"
#include "mac_aio.h"
#include "sysv_sem.h"
#include "sysv_shm.h"
#include "mac_filesec.h"
#include "mac_stat.h"
#include "mac_volume_flags.h"
#include "host_memory.h"
#include "image_cdhash.h"
#include "system_jobs.h"
#include "signals.h"
#include "mac_cancel.h"
#include "mac_signal.h"
#include "mac_async_signal.h"
#include "mac_eventlink.h"
#include "threads.h"
#include "mac_qos.h"
#include "ipc.h"
#include "kevent.h"
#include "proc.h"
#include "trap.h"
#include "vm.h"
#include "mac_reuse.h"
#include "commpage.h"
#include "gen/trap_names.inc"
#include "mac_pty.h"
#include "mac_dns.h"
#include "mac_reclaim.h"
#include "mac_openbyid.h"

namespace idroid { extern char g_exe_path[1024]; }
namespace idroid::trap {

Sys sysctl(Ctx& c, const uint64_t* a);
Sys sysctlbyname(Ctx& c, const uint64_t* a);
Sys proc_info(Ctx& c, const uint64_t* a);
Sys proc_info_extended_id(Ctx& c, const uint64_t* a);
bool net_call(int n, const uint64_t* a, Sys* out);
Sys net_connection_info(int fd, uint64_t addr);
bool fs_call(Ctx& c, int n, const uint64_t* a, Sys* out);
const char* mount_point(int32_t fsid);
bool misc_call(Ctx& c, int n, const uint64_t* a, Sys* out);
Sys csops(const uint64_t* a, bool audited);

namespace {

using namespace idroid::gen;
namespace d = idroid::darwin;

template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }

// Bound diagnostics to the two system daemons and the first outcome of
// each query. Never record adapter names, addresses or Apple80211 payloads.
static void wifi_query_log(uint32_t op, const char (&name)[16], int error, int detail, uint32_t length = 0) {
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
  const char* daemon = mac_wifi::daemon(g_exe_path);
  if (!daemon || !log_on(Log::kLoad)) return;
  const bool known = mac_wifi::unit({name, strnlen(name, sizeof name)}) != 0;
  if (!known && op != mac_wifi::get) return;
  const unsigned kind = op == maclink::kType ? 0 : op == maclink::kFunctionalType ? 1 :
                        maclink::media_query(op) ? 2 : 3 + mac_wifi::query_slot(detail);
  static std::atomic<uint64_t> seen{};
  const uint64_t mask = uint64_t{1} << (2 * kind + (error != 0));
  if (seen.fetch_or(mask, std::memory_order_relaxed) & mask) return;
  if (op == mac_wifi::get && detail == mac_wifi::ssid)
    ILOG(kLoad, "macOS %s wifi op=%x adapter=%d error=%d detail=%d",
         daemon, op, int(known), error, detail);
  else
    ILOG(kLoad, "macOS %s wifi op=%x adapter=%d error=%d detail=%d length=%u",
         daemon, op, int(known), error, detail, length);
#endif
}
const char* gstr(uint64_t addr) { return reinterpret_cast<const char*>(addr); }

Sys host(long r) { return r < 0 ? Sys::fail(d::err(errno)) : Sys::ok(static_cast<uint64_t>(r)); }


// Guest path of an open directory fd (for *at calls): the host path minus the root.
bool fd_physical_guest_path(int fd, char* out) {
  char proc[64], host[path::kMax];
  snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(proc, host, sizeof host - 1);
  if (n <= 0) return false;
  host[n] = 0;
  if (path::resource_guest_path(host, out)) return true;
  size_t rl = strlen(path::root());
  if (strncmp(host, path::root(), rl) != 0) return false;
  strcpy(out, host[rl] ? host + rl : "/");
  return true;
}

bool fd_guest_path(int fd, char* out) {
  if (const char* job_path = system_jobs::guest_path(fd)) {
    strcpy(out, job_path);
    return true;
  }
  return fd_physical_guest_path(fd, out);
}

// devfs disk nodes. A disk IOKit publishes has a block node (/dev/disk0s1) and a raw one
// (/dev/rdisk0s1); path::resolve leaves /dev names as they are. What the disk holds is an
// image file beside the guest root (disks/disk0s1), if there is one: a disk without an
// image exists but cannot be opened.
bool disk_node(const char* host_path, bool* raw, uint32_t* rdev, char* image) {
  if (strncmp(host_path, "/dev/", 5) != 0 || !iokit::disk_node(host_path + 5, raw, rdev)) return false;
  if (image) snprintf(image, path::kMax, "%s/../disks/%s", path::root(), host_path + 5 + (*raw ? 1 : 0));
  return true;
}

// Is host_path an open disk image? Gives the disk's device number.
bool host_path_is_disk(const char* host, uint32_t* rdev = nullptr) {
  if (!host) return false;
  char dir[path::kMax];
  // path::root() is absolute and has no trailing slash; its parent holds disks/.
  snprintf(dir, sizeof dir, "%s", path::root());
  char* slash = strrchr(dir, '/');
  if (!slash) return false;
  snprintf(slash, sizeof dir - (slash - dir), "/disks/");
  size_t dlen = strlen(dir);
  if (strncmp(host, dir, dlen) != 0) return false;
  bool raw;
  uint32_t dev = 0;
  iokit::disk_node(host + dlen, &raw, &dev);
  if (rdev) *rdev = dev;
  return true;
}

// Is fd an open disk (its image)? Gives the image's stat and the disk's device number.
bool fd_is_disk(int fd, struct stat* st, uint32_t* rdev = nullptr) {
  char proc[64], host[path::kMax];
  snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
  ssize_t n = readlink(proc, host, sizeof host - 1);
  if (n <= 0) return false;
  host[n] = 0;
  if (fstat(fd, st)) return false;
  if (setup_disk::is_image(*st)) {
    if (rdev) *rdev = setup_disk::device;
    return true;
  }
  return host_path_is_disk(host, rdev);
}

void disk_stat(struct stat* st, bool raw, uint32_t rdev) {
  *st = {};
  st->st_mode = (raw ? S_IFCHR : S_IFBLK) | 0640;
  st->st_nlink = 1;
  st->st_gid = 5;  // operator
  st->st_rdev = rdev;
  st->st_ino = 0x300 + (rdev & 0xff) * 2 + raw;
  st->st_blksize = 4096;
}

// Resolves (dirfd, path) to a host path.
int at_path(int64_t dirfd, uint64_t p, bool follow, char* host_out, struct stat* final_stat = nullptr) {
  const char* gpth = gstr(p);
  if (!gpth) return d::EFAULT_;
  if (gpth[0] == '/' || static_cast<int32_t>(dirfd) == d::AT_FDCWD_)
    return path::resolve(gpth, follow, host_out, nullptr, nullptr, final_stat);
  char base[path::kMax];
  if (!fd_guest_path(static_cast<int>(dirfd), base)) return d::EBADF_;
  return path::resolve(gpth, follow, host_out, nullptr, base, final_stat);
}

// Read the open link itself, including a Harmony marker that survived
// removal or replacement of its old directory entry.
[[gnu::noinline]] static Sys descriptor_readlink(int fd, uint64_t output, size_t capacity) {
  if (!capacity) return Sys::fail(d::EINVAL_);
  if (fd < 0 || reserved_endpoint(fd)) return Sys::fail(d::EBADF_);
  char value[path::kMax];
  const auto bytes = path::readlink_fd(fd, value);
  if (bytes < 0) return Sys::fail(d::err(errno));
  const auto size = std::min(capacity, static_cast<size_t>(bytes));
  if (!vm::range_in_guest(output, size)) return Sys::fail(d::EFAULT_);
  auto n = copy_local(gp<void>(output), value, size);
  if (n < 0 && errno == EFAULT && memobj::prepare_write(output, size))
    n = copy_local(gp<void>(output), value, size);
  if (n != static_cast<ssize_t>(size)) return Sys::fail(d::EFAULT_);
  return Sys::ok(size);
}

// Keep the bounded path buffers out of the dispatcher stack on all other syscalls.
[[gnu::noinline]] static Sys open_by_id(const uint64_t* a) {
  // Darwin #479 passes two independent pointers. iDroid #985/#3239:
  // revisiond may reopen object 2 before any listing of this volume.
  if (!loader::macos_profile()) return Sys::fail(d::ENOSYS_);
  int32_t fsid[2];
  uint64_t object;
  if (!vm::range_in_guest(a[0], sizeof fsid) || !vm::range_in_guest(a[1], sizeof object) ||
      copy_local(fsid, gp<const void>(a[0]), sizeof fsid) != sizeof fsid ||
      copy_local(&object, gp<const void>(a[1]), sizeof object) != sizeof object)
    return Sys::fail(d::EFAULT_);
  const int flags = static_cast<int>(a[2]);
  if (const int error = mac_openbyid::flag_error(flags)) return Sys::fail(d::err(error));
  const char* mount = mount_point(fsid[0]);
  if (!mount || !strcmp(mount, "/dev") || !strcmp(mount, "/Volumes/Host") || object < 2)
    return Sys::fail(d::ENOENT_);
  int32_t ids[16][2];
  const auto count = active_fsids(ids, 16);
  bool active = false;
  for (size_t i = 0; i < count && i < 16; ++i)
    if (ids[i][0] == fsid[0] && ids[i][1] == fsid[1]) active = true;
  if (!active) return Sys::fail(d::ENOENT_);
  char recent[path::kMax], host_path[path::kMax], canonical[path::kMax];
  const char* guest = mount;
  if (object != 2) {
    if (!recent_file_path(fsid[0], object, recent)) return Sys::fail(d::ENOENT_);
    guest = recent;
  }
  if (int e = path::resolve(guest, false, host_path, canonical)) return Sys::fail(e);
  if (strcmp(guest, canonical)) return Sys::fail(d::ENOENT_);
  if (!strcmp(guest, "/") && strlen(host_path) == path::root_len() + 1 &&
      host_path[path::root_len()] == '/')
    host_path[path::root_len()] = 0;
  const auto& cred = proc::cred();
  const int fd = mac_openbyid::open_checked(path::root(), host_path, flags, fsid[0], object,
    cred.euid, cred.egid,
    [&](int fd, struct stat& st) {
      if (S_ISREG(st.st_mode)) {
        // Never return the backing bytes of a projected launchd or trust file.
        auto visible = st;
        system_jobs::project_stat(host_path, visible);
        if (visible.st_ino != st.st_ino || visible.st_dev != st.st_dev || visible.st_size != st.st_size) {
          st.st_mode = 0;
          return;
        }
      }
      d::apply_guest_mode(st, nullptr, fd);
      path::link_stat(fd, &st);
    },
    [](const char* physical, uint64_t* ino) { return volume_dev(physical, 0, ino); });
  if (fd >= 0 && (flags & d::O_CLOEXEC_)) macpipe::remember(fd);
  return fd < 0 ? Sys::fail(d::err(-fd)) : Sys::ok(fd);
}

Sys do_open(int64_t dirfd, uint64_t p, int dflags, int mode, const uint32_t* owner = nullptr) {
  char host_path[path::kMax];
  bool follow = !(dflags & (d::O_NOFOLLOW_ | d::O_SYMLINK_));
  if (int e = at_path(dirfd, p, follow, host_path)) return Sys::fail(e);
  if (!follow && !(dflags & d::O_SYMLINK_) && path::virtual_link(host_path))
    return Sys::fail(d::ELOOP_);
  int lflags = d::open_flags_to_linux(dflags);
  // O_SYMLINK still permits reads of regular files and directory listings.
  // O_PATH rejects both. Keep O_NOFOLLOW across a concurrent rename, and
  // never read the ordinary backing file of a Harmony virtual link.
  if ((dflags & d::O_SYMLINK_) && !path::virtual_link(host_path)) {
    struct stat st{};
    if (!lstat(host_path, &st) && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) lflags &= ~O_PATH;
  }
  if ((lflags & O_TRUNC) && is_log_file(-1, host_path)) {
    logf("ikernel: pid %d (%s) opens the kernel log with O_TRUNC (%s): not truncated", proc::self_pid(),
         g_exe_path, host_path);
    lflags &= ~O_TRUNC;
  }
  uint32_t want = static_cast<uint32_t>(mode) & 07777;
  bool narrow = (lflags & O_CREAT) && (want & 0600) != 0600;
  bool creating = (lflags & O_CREAT) && access(host_path, F_OK) != 0;
  bool raw;
  uint32_t rdev;
  char image[path::kMax];
  if (disk_node(host_path, &raw, &rdev, image)) {
    if (setup_disk::enabled() && rdev == setup_disk::device)
      return host(setup_disk::open_image(lflags));
    // Never resolve the virtual whole device to a sibling image.
    if (loader::macos_profile() && rdev == 0x01000000 &&
        (!strcmp(host_path, "/dev/disk0") || !strcmp(host_path, "/dev/rdisk0")))
      return Sys::fail(d::ENXIO_);
    int fd = open(image, (lflags & O_ACCMODE) | O_CLOEXEC);
    ILOG(kPath, "open %s (disk image %s) -> %d", host_path, image, fd);
    return fd < 0 && errno == ENOENT ? Sys::fail(d::ENXIO_) : host(fd);
  }
  if (loader::macos_profile() && !strncmp(host_path, "/dev/", 5)) {
    if (!strcmp(host_path, "/dev/ptmx")) return host(macpty::open_master(lflags));
    // Shell process substitutions (/dev/fd/N) duplicate the indicated
    // open pipe in this guest. Never open a host /dev/fd path.
    if (has_terminal() && !strncmp(host_path, "/dev/fd/", 8)) {
      const char* number = host_path+8;
      if (!*number) return Sys::fail(d::ENOENT_);
      int source = 0;
      for (; *number; ++number) {
        if (*number < '0' || *number > '9' || source > 1023) return Sys::fail(d::EBADF_);
        source = source * 10 + (*number - '0');
      }
      struct stat pipe_stat;
      if (source >= 1024 || source == kLogFd || macpty::reserved(source) ||
          fstat(source, &pipe_stat) || !S_ISFIFO(pipe_stat.st_mode))
        return Sys::fail(d::EBADF_);
      return host(macpipe::remember(kevent::duplicate_fd(source, 0, lflags & O_CLOEXEC ? F_DUPFD_CLOEXEC : F_DUPFD)));
    }
    if (!strcmp(host_path, "/dev/tty") || !strncmp(host_path, "/dev/ttys", 9))
      return host(macpty::open_slave(host_path, lflags));
  }
  // No serial console is attached. Never forward a guest console open to
  // the host console, or let writes accumulate in the metadata inode.
  if (path::console_node(host_path))
    return host(open("/dev/null", (lflags & (O_ACCMODE | O_CLOEXEC | O_NONBLOCK))));
  if (loader::macos_profile() && !strcmp(host_path, "/dev/auditsessions"))
    return host(audit_device::open_device(lflags));
  if (loader::macos_profile() && !strcmp(host_path, "/dev/fsevents"))
    return host(fsevents::open_device());
#ifdef __OHOS__
  if (loader::macos_profile() && !strcmp(host_path, hostlink::kAudioDevice)) {
    if (mac_audio::output < 0) return Sys::fail(d::ENXIO_);
    return host(mac_audio::open_output(lflags & O_CLOEXEC));
  }
#endif
  if (!strcmp(host_path, hostlink::kAudioDevice)) return host(hostlink::audio_open(lflags & O_CLOEXEC));
  if ((creating || (lflags & (O_ACCMODE | O_TRUNC))) && readonly_volume(host_path)) {
    struct stat st;
    if (lstat(host_path, &st) != 0) {
      if (errno != ENOENT || !(lflags & O_CREAT)) return Sys::fail(d::err(errno));
    } else {
      if ((lflags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return Sys::fail(d::EEXIST_);
      if (S_ISDIR(st.st_mode)) return Sys::fail(d::EISDIR_);
    }
    if (macos_sample_program && log_on(Log::kFrames)) {
      static std::atomic<unsigned> ro_samples{0};
      if (ro_samples.fetch_add(1, std::memory_order_relaxed) < 3)
        logf("macOS readonly open %s create %d errno %d", macos_sample_program, creating, d::EROFS_);
    }
    return Sys::fail(d::EROFS_);
  }
  int fd = system_jobs::open_file(host_path, lflags, narrow ? (want | 0600) : want);
  if (fd >= 0 && (lflags & O_CLOEXEC) && loader::macos_profile()) macpipe::remember(fd);
  if (fd >= 0 && narrow && creating) d::set_guest_mode(nullptr, fd, want);
  if (fd >= 0 && creating)
    d::set_owner(host_path, fd, owner ? owner[0] : proc::cred().euid,
                 owner ? owner[1] : proc::cred().egid, true, true);
  ILOG(kPath, "open %s -> %d", host_path, fd);
  return host(fd);
}

Sys do_stat(const char* host_path, bool follow, uint64_t out, const struct stat* final_stat) {
  struct stat st;
  if (macpty::device(host_path, st)) {
    d::stat_from_linux(st, gp<d::stat64_>(out));
    return Sys::ok();
  }
  int r = 0;
  if (final_stat->st_mode) st = *final_stat;
  else r = follow ? stat(host_path, &st) : path::lstat(host_path, &st);
  bool raw;
  uint32_t rdev;
  if (r != 0 && errno == ENOENT && disk_node(host_path, &raw, &rdev, nullptr)) {
    disk_stat(&st, raw, rdev);
    d::stat_from_linux(st, gp<d::stat64_>(out));
    return Sys::ok();
  }
  if (r != 0) return Sys::fail(d::err(errno));
  system_jobs::project_stat(host_path, st);
  const auto flags = d::apply_stat_attributes(st, host_path, follow);
  mac_volume::project_times(host_path, st);
  d::stat_from_linux(st, gp<d::stat64_>(out));
  gp<d::stat64_>(out)->flags = flags;
  auto* result = gp<d::stat64_>(out);
  if (int32_t dev = volume_dev(host_path, st.st_ino, S_ISDIR(st.st_mode) ? &result->ino : nullptr); dev >= 0)
    result->dev = dev;
  return Sys::ok();
}

int linux_prot(uint64_t p) { return static_cast<int>(p & 7); }

Sys do_mmap(const uint64_t* a) {
  uint64_t addr = a[0], len = vm::round_up(a[1]);
  int prot = linux_prot(a[2]);
  int flags = static_cast<int>(a[3]);
  int fd = static_cast<int>(a[4]);
  int64_t off = static_cast<int64_t>(a[5]);
  if (len == 0) return Sys::fail(d::EINVAL_);
  bool anon = flags & d::MAP_ANON_;
  if (flags & d::MAP_FIXED_) {
    if ((addr & (vm::kPage - 1)) || !vm::range_in_guest(addr, len)) return Sys::fail(d::EINVAL_);
    vm::note_ro_cache_write(addr, len);
  } else if (!(addr && !(addr & (vm::kPage - 1)) && vm::is_free(addr, len))) {
    bool heap = anon && vm::is_heap_tag(static_cast<uint32_t>(fd) >> 24);
    addr = vm::allocate(len, heap ? vm::kHeapRangeLo : (addr ? addr : vm::kAllocHint));
    if (!addr) return Sys::fail(d::ENOMEM_);
  }
  // JavaScriptCore remaps MAP_JIT pages into a writable alias. A private
  // executable mapping would be copied by remap, leaving the code view empty.
  bool shared = (flags & d::MAP_SHARED_) || (anon && (flags & d::MAP_JIT_));
  int lflags = MAP_FIXED | (shared ? MAP_SHARED : MAP_PRIVATE);
  if (anon) lflags |= MAP_ANONYMOUS;
  if ((flags & d::MAP_NORESERVE_) || anon || !shared) lflags |= MAP_NORESERVE;
  if (prot & PROT_EXEC) vm::note_may_execute(addr, len);
  vm::retire_purgable(addr, len);
  memobj::on_unmap(addr, len);
  // Code dyld maps from a file (an app's own frameworks and dylibs: everything not in the shared
  // cache or the executable, which the loader rewrites) gets the loader's rewrite too: its inline
  // TSD accesses (`mrs xN, tpidrro_el0`) read the guest thread pointer from x18, as the host's
  // TPIDRRO_EL0 is 0. Unity's UnityFramework wrote its TSD slot through it at start (Sneaky
  // Sasquatch: SIGSEGV at 0x860). Mapped writable for the rewrite, which copies only the pages it
  // changes, then given the asked protection; only the file's own bytes are scanned.
  const bool code = !anon && !(flags & d::MAP_SHARED_) && (prot & PROT_EXEC);
  uint64_t code_bytes = 0, available = 0;
  if (code) {
    struct stat st;
    if (off >= 0 && fstat(fd, &st) == 0 && st.st_size > off) {
      available = static_cast<uint64_t>(st.st_size - off);
      code_bytes = available < len ? available : len;
    }
  }
  void* r;
#if defined(__OHOS__)
  inherited_text::Key candidate{};
  const bool library = code && code_bytes==len && prot==(PROT_READ|PROT_EXEC) &&
      len>=inherited_text::minimum && off>=0 && loader::tracks_application_images() &&
      mac_abi::installed_application(g_exe_path) && inherited_text::identify(fd,off,len,candidate);
  if (code && code_bytes && (off % sysconf(_SC_PAGESIZE)) == 0)
  {
    size_t same=0;
    r = library ? inherited_text::slot.take(reinterpret_cast<void*>(addr),fd,candidate,
                                           inherited_text::now(),same) : MAP_FAILED;
    if (r==MAP_FAILED) r = loader::copy_executable(addr, len, fd, off, code_bytes);
    else {
      proc::note_cow_text_kib(same>>10);
      ILOG(kLoad,"macOS library pages pid=%d stage=3 sizeKiB=%u sameKiB=%u",
           proc::self_pid(),unsigned(len>>10),unsigned(same>>10));
    }
    if (r != MAP_FAILED && !(prot & PROT_WRITE)) loader::select_library_abi(r, code_bytes, fd, off, available);
  } else
#endif
    r = reuse::map(reinterpret_cast<void*>(addr), len, code ? prot | PROT_WRITE : prot, lflags,
             anon ? -1 : fd, anon ? 0 : off, anon && !shared);
  if (r == MAP_FAILED) {
    int e = errno;
    ILOG(kMissing, "mmap failure fd %d len %#llx prot %#x flags %#x off %#llx: host errno %d",
         fd, (unsigned long long)len, prot, flags, (unsigned long long)off, e);
    if (!(flags & d::MAP_FIXED_)) vm::release(addr, len);
    return Sys::fail(d::err(e));
  }
  if (code) {
    loader::rewrite_tpidrro(addr, code_bytes & ~3ull);
    __builtin___clear_cache(static_cast<char*>(r), static_cast<char*>(r) + len);
    if (reuse::protect(r, len, prot) != 0) {
      const int error = errno;
      vm::release(addr, len);
      return Sys::fail(d::err(error));
    }
  }
  vm::mark(addr, len, true, prot);
#if defined(__OHOS__)
  if (library) {
    const auto section=mac_abi::executable_text(r,len,addr);
    const bool valid=section.header && section.image.matches(section.image.arch,false);
    if (valid) inherited_text::slot.remember(r,candidate);
    ILOG(kLoad,"macOS library pages pid=%d stage=%d sizeKiB=%u sameKiB=0",
         proc::self_pid(),int(valid),unsigned(len>>10));
  }
#endif
  if (loader::tracks_application_images()) {
    if (flags & d::MAP_FIXED_) loader::forget_application_text(addr, len);
    if (code && (prot & PROT_READ) && !(prot & PROT_WRITE))
      loader::track_application_text(addr, code_bytes);
    if (loader::arm64_application() && !anon && !shared && (flags & d::MAP_FIXED_) && off >= 0 &&
        (prot == (PROT_READ | PROT_WRITE) || (code && prot == (PROT_READ | PROT_EXEC))))
      loader::track_cf_mapping(addr, code ? code_bytes : len, fd, off, code);
  }
  ILOG(kVm, "mmap %#llx+%#llx prot %d flags %#x fd %d off %#llx", (unsigned long long)addr,
       (unsigned long long)len, prot, flags, fd, (unsigned long long)off);
  return Sys::ok(addr);
}

// Darwin rlimit resource numbers -> Linux.
int rlimit_resource(uint64_t r) {
  switch (r & 0xFFF) {
    case 0: return RLIMIT_CPU;
    case 1: return RLIMIT_FSIZE;
    case 2: return RLIMIT_DATA;
    case 3: return RLIMIT_STACK;
    case 4: return RLIMIT_CORE;
    case 5: return RLIMIT_AS;
    case 6: return RLIMIT_MEMLOCK;
    case 7: return RLIMIT_NPROC;
    case 8: return RLIMIT_NOFILE;
    default: return -1;
  }
}

int fcntl_flags_from_linux(int l) {
  int r = l & 3;
  if (l & O_NONBLOCK) r |= d::O_NONBLOCK_;
  if (l & O_APPEND) r |= d::O_APPEND_;
  // O_SYNC on Linux includes the O_DSYNC bit.
  if ((l & O_SYNC) == O_SYNC) r |= d::O_SYNC_;
  else if (l & O_DSYNC) r |= d::O_DSYNC_;
  return r;
}

Sys do_fcntl(const uint64_t* a) {
  int fd = static_cast<int>(a[0]);
  if (sysv_shm::reserved(fd)) return Sys::fail(d::EBADF_);
  int cmd = static_cast<int>(a[1]);
  uint64_t arg = a[2];
  switch (cmd) {
    case 0: return host(kevent::duplicate_fd(fd, static_cast<int>(arg), F_DUPFD));
    case 67: return host(kevent::duplicate_fd(fd, static_cast<int>(arg), F_DUPFD_CLOEXEC));
    case 1: return host(guest_get_fd_flags(fd));
    case 2:
      if (reserved_endpoint(fd)) return Sys::fail(d::EBADF_);
      return host(guest_set_fd_flags(fd, static_cast<int>(arg)));
    case 3: {
      int r = fcntl(fd, F_GETFL);
      return r < 0 ? host(r) : Sys::ok(fcntl_flags_from_linux(r));
    }
    case 4: return host(kevent::set_status_flags(fd, d::open_flags_to_linux(static_cast<int>(arg)) & (O_NONBLOCK | O_APPEND)));
    case 50:    // F_GETPATH
    case 102: { // F_GETPATH_NOFIRMLINK
      char guest[path::kMax];
      if (!macpty::get_path(fd, guest) && !fd_guest_path(fd, guest)) return Sys::fail(d::EBADF_);
      if (!arg) return Sys::fail(d::EFAULT_);
      // dyld, realpath and bundle discovery use the merged namespace.
      // Keep fd_guest_path physical for relative lookups in the kernel.
      char mounted[path::kMax];
      const char* result = cmd == 50 ? mounted_guest_path(path::logical_guest_path(guest), mounted) : guest;
      const size_t size = strlen(result) + 1;
      if (size > 1024) return Sys::fail(d::ENAMETOOLONG_);
      memcpy(gp<char>(arg), result, size);
      return Sys::ok();
    }
    case 48:   // F_NOCACHE
    case 44:   // F_RDADVISE
    case 45:   // F_RDAHEAD
    case 101:  // F_SPECULATIVE_READ
      return Sys::ok();
    case 51:   // F_FULLFSYNC
    case 85:   // F_BARRIERFSYNC
      // The strongest per-file primitive exposed by the OHOS filesystem.
      // Propagate errors. No direct control over the storage controller.
      return loader::macos_profile() ? host(fsync(fd)) : Sys::ok();
    case 59:   // F_ADDSIGS
    case 61:   // F_ADDFILESIGS
    case 97:   // F_ADDFILESIGS_RETURN (dyld: code signature registered; nothing to check)
    case 98:   // F_CHECK_LV
    case 83:   // F_ADDFILESIGS_FOR_DYLD_SIM
    case 104:  // F_ADDFILESUPPL
      if (cmd == 97 && arg) {
        // fsignatures_t.fs_file_start <- end of the signed range: say the whole file
        struct stat st;
        if (fstat(fd, &st) == 0) memcpy(gp<uint8_t>(arg), &st.st_size, 8);
      }
      return Sys::ok();
    case 7: case 8: case 9:      // F_GETLK, F_SETLK, F_SETLKW
    case 10: case 93:            // F_SETLKWTIMEOUT, F_OFD_SETLKWTIMEOUT
    case 90: case 91: case 92: { // F_OFD_SETLK, F_OFD_SETLKW, F_OFD_GETLK
      // Darwin's struct flock: start, len, pid, type (1 read, 2 unlock, 3 write), whence.
      struct DFlock { int64_t start, len; int32_t pid; int16_t type, whence; } df;
      if (!vm::range_in_guest(arg, sizeof df)) return Sys::fail(d::EFAULT_);
      memcpy(&df, gp<uint8_t>(arg), sizeof df);
      bool ofd = cmd >= 90;
      struct flock64 lf {};
      lf.l_type = df.type == 1 ? F_RDLCK : df.type == 3 ? F_WRLCK : F_UNLCK;
      lf.l_whence = df.whence;
      lf.l_start = df.start;
      lf.l_len = df.len;
      lf.l_pid = 0;
      int lcmd = cmd == 7 ? F_GETLK64 : cmd == 8 ? F_SETLK64 : cmd == 9 ? F_SETLKW64
               : cmd == 90 ? F_OFD_SETLK : cmd == 91 ? F_OFD_SETLKW : F_OFD_GETLK;
      (void)ofd;
      if (cmd == 10 || cmd == 93) {
        // struct flocktimeout: the flock, then a timespec. Linux has no timed lock wait:
        // try, and try again every 5 ms until the time is up.
        struct { int64_t sec, nsec; } to;
        if (!vm::range_in_guest(arg + sizeof df, sizeof to)) return Sys::fail(d::EFAULT_);
        memcpy(&to, gp<uint8_t>(arg + sizeof df), sizeof to);
        int64_t left_ms = to.sec * 1000 + to.nsec / 1000000;
        lcmd = cmd == 10 ? F_SETLK64 : F_OFD_SETLK;
        for (;;) {
          if (fcntl(fd, lcmd, &lf) == 0) return Sys::ok();
          if (errno != EAGAIN && errno != EACCES) return Sys::fail(d::err(errno));
          if (left_ms <= 0) return Sys::fail(d::ETIMEDOUT_);
          usleep(5000);
          left_ms -= 5;
        }
      }
      if (fcntl(fd, lcmd, &lf) != 0) return Sys::fail(d::err(errno));
      if (cmd == 7 || cmd == 92) {
        df.type = lf.l_type == F_RDLCK ? 1 : lf.l_type == F_WRLCK ? 3 : 2;
        df.whence = lf.l_whence;
        df.start = lf.l_start;
        df.len = lf.l_len;
        df.pid = lf.l_pid;
        memcpy(gp<uint8_t>(arg), &df, sizeof df);
      }
      return Sys::ok();
    }
    case 95:   // F_SETCONFINED: the fd stays in this process (no effect here)
      return Sys::ok();
    case 96:   // F_GETCONFINED
      return Sys::ok(0);
    case 63:   // F_GETPROTECTIONCLASS
      return Sys::ok(4);  // NSFileProtectionNone... class D
    case 64:   // F_SETPROTECTIONCLASS
      return Sys::ok();
    case 53:   // F_FREEZE_FS: writes to the file system wait until F_THAW_FS (a live fsck
    case 54:   // reads the disk meanwhile). Nothing writes to a disk's image, so nothing waits.
      return Sys::ok();
    default:
      ILOG(kMissing, "fcntl cmd %d", cmd);
      return Sys::fail(d::EINVAL_);
  }
}

Sys do_getdirentries64(const uint64_t* a) {
  int fd = static_cast<int>(a[0]);
  uint8_t* out = gp<uint8_t>(a[1]);
  size_t cap = a[2];
  char buf[8192];
  size_t used = 0;
#if defined(__OHOS__)
  char descriptor[64];
  snprintf(descriptor, sizeof descriptor, "/proc/self/fd/%d", fd);
  char parent[path::kMax];
  bool checked_parent = false, have_parent = false;
#endif
  while (true) {
    off_t pos = lseek(fd, 0, SEEK_CUR);
    // Darwin devname_r walks /dev and stats its character devices. Advertise
    // the controlling endpoint only in this session's devfs directory.
    const int terminal = macpty::controlling.load();
    if (!pos && terminal >= 0 && cap >= 128) {
      char dir[path::kMax];
      if (fd_guest_path(fd, dir) && !strcmp(dir, "/dev")) {
        auto& e = macpty::slots[terminal];
        if (e.state) {
          uint64_t ino = e.slave;
          uint16_t rec = 32, len = 7;
          memset(out, 0, rec);
          memcpy(out, &ino, 8);
          memcpy(out + 16, &rec, 2);
          memcpy(out + 18, &len, 2);
          out[20] = DT_CHR;
          memcpy(out + 21, e.name + 5, len);
          used = rec;
        }
      }
    }
    long n = syscall(SYS_getdents64, fd, buf, sizeof buf < cap ? sizeof buf : cap);
    if (n < 0) return Sys::fail(d::err(errno));
    if (n == 0) break;
    long i = 0;
    bool full = false;
    while (i < n) {
      auto* e = reinterpret_cast<struct dirent64*>(buf + i);
      size_t namlen = strlen(e->d_name);
      size_t rec = (8 + 8 + 2 + 2 + 1 + namlen + 1 + 7) & ~size_t{7};
      if (used + rec > cap) {
        lseek(fd, pos, SEEK_SET);  // resume at this entry next time
        full = true;
        break;
      }
      uint8_t* r = out + used;
      uint64_t ino = e->d_ino, seek = static_cast<uint64_t>(e->d_off);
#if defined(__OHOS__)
      if ((e->d_type == DT_DIR || e->d_type == DT_UNKNOWN) && path::firmlink_name(e->d_name)) {
        if (!checked_parent) {
          // getdents64 already proved this is a directory.
          have_parent = fd_physical_guest_path(fd, parent);
          checked_parent = true;
        }
        if (have_parent) {
          char guest[path::kMax], target[path::kMax];
          const int len = snprintf(guest, sizeof guest, "%s/%s", !strcmp(parent, "/") ? "" : parent, e->d_name);
          struct stat mapped;
          if (len > 0 && static_cast<size_t>(len) < sizeof guest && path::firmlink_entry(guest, target, &mapped))
            ino = mapped.st_ino;
        }
      }
#endif
      uint16_t reclen = static_cast<uint16_t>(rec), nl = static_cast<uint16_t>(namlen);
      memcpy(r, &ino, 8);
      memcpy(r + 8, &seek, 8);
      memcpy(r + 16, &reclen, 2);
      memcpy(r + 18, &nl, 2);
      r[20] = e->d_type;
#if defined(__OHOS__)
      if (e->d_type == DT_REG) {
        char entry[sizeof descriptor + 256];
        const int length = snprintf(entry, sizeof entry, "%s/%s", descriptor, e->d_name);
        if (length > 0 && static_cast<size_t>(length) < sizeof entry && path::virtual_link(entry))
          r[20] = DT_LNK;
      }
#endif
      memcpy(r + 21, e->d_name, namlen + 1);
      used += rec;
      pos = e->d_off;
      i += e->d_reclen;
    }
    if (full || used) {
      if (!full) lseek(fd, pos, SEEK_SET);
      break;
    }
  }
  if (a[3]) {
    int64_t p = lseek(fd, 0, SEEK_CUR);
    memcpy(gp<uint8_t>(a[3]), &p, 8);
  }
  return Sys::ok(used);
}

// ulock: the low byte of op is the type (XNU: 1 COMPARE_AND_WAIT, 2 UNFAIR_LOCK,
// 3 COMPARE_AND_WAIT_SHARED, 4 UNFAIR_LOCK64_SHARED, 5 COMPARE_AND_WAIT64,
// 6 COMPARE_AND_WAIT64_SHARED); ULF_* flags above it. With ULF_NO_ERRNO (0x01000000) an
// error is the negative return value, not errno.
bool ulock_shared(uint32_t type) { return type == 3 || type == 4 || type == 6; }
bool ulock_64(uint32_t type) { return type == 4 || type == 5 || type == 6; }

Sys ulock_result(uint32_t op, int err, uint64_t value = 0) {
  if (!err) return Sys::ok(value);
  if (op & 0x01000000u) return Sys::ok(static_cast<uint64_t>(-static_cast<int64_t>(err)));
  return Sys::fail(err);
}

// psynch condition variables (pthread condvars over non-ulock mutexes). The userspace
// side keeps the L/S/U sequence words; a signaller advances U before calling in. A
// waiter sleeps on U (a shared futex: process-shared condvars live in shared memory)
// for the value it saw, so a signal that came first is never lost, and returns EINTR:
// libpthread treats that as a wakeup and settles S itself (one waiter fewer).
uint32_t* cv_useq(uint64_t cv) {
  uint32_t bits;
  memcpy(&bits, reinterpret_cast<void*>(cv + 12), 4);
  bool misalign = (bits >> 29) & 1;
  return reinterpret_cast<uint32_t*>(cv + (misalign ? 24 : 32));
}

Sys psynch_mutexdrop(uint64_t m);

Sys psynch_cvwait(const uint64_t* a) {
  // (cv, cvlsgen, cvugen, mutex, mugen, flags, sec, nsec)
  uint32_t* u = cv_useq(a[0]);
  uint32_t seen = static_cast<uint32_t>(a[2]);
  int64_t sec = static_cast<int64_t>(a[6]);
  int32_t nsec = static_cast<int32_t>(a[7]);
  struct timespec ts{static_cast<time_t>(sec), nsec}, *tp = (sec || nsec) ? &ts : nullptr;
  // A mutex passed in had waiters when libpthread released it: the kernel hands it on
  // (XNU's mutexdrop) before the waiter sleeps.
  if (a[3]) psynch_mutexdrop(a[3]);
  long r = syscall(SYS_futex, u, FUTEX_WAIT, seen, tp, nullptr, 0);
  if (r != 0 && errno == ETIMEDOUT) return Sys::fail(d::ETIMEDOUT_);
  return Sys::fail(d::EINTR_);
}

Sys psynch_cvwake(uint64_t cv, bool all) {
  syscall(SYS_futex, cv_useq(cv), FUTEX_WAKE, all ? INT32_MAX : 1, nullptr, nullptr, 0);
  return Sys::ok(0);
}

// psynch mutexes (fairshare and firstfit policies, chosen per mutex). The userspace side
// keeps the sequence words; the kernel only parks lockers and hands the lock on. Here a
// mutex's handoffs are counted (a drop that comes before its waiter is not lost): a
// waiter takes one and returns, and libpthread then takes the lock or, if another
// thread got it first (firstfit), waits again.
struct MutexGrant {
  std::atomic<uint64_t> addr{0};
  std::atomic<uint32_t> grants{0};
};
constexpr int kMutexSlots = 4096;
MutexGrant g_mutex_grants[kMutexSlots];

MutexGrant* mutex_slot(uint64_t m) {
  uint32_t h = static_cast<uint32_t>((m >> 3) * 2654435761u) % kMutexSlots;
  for (int i = 0; i < kMutexSlots; ++i) {
    MutexGrant& g = g_mutex_grants[(h + i) % kMutexSlots];
    uint64_t cur = g.addr.load();
    if (cur == m) return &g;
    if (cur == 0) {
      uint64_t zero = 0;
      if (g.addr.compare_exchange_strong(zero, m) || zero == m) return &g;
    }
  }
  return nullptr;
}

// psynch read-write locks. libpthread keeps the lock's L/S/U sequence words and comes here
// only when a locker has to wait (psynch_rw_rdlock, psynch_rw_wrlock) or when the last
// holder leaves a lock that has waiters (psynch_rw_unlock: U has reached S and L carries
// K, E or W). What XNU's kern_synch.c does is done here: lockers queue by their sequence
// number; an unlock that finds all of them (L - U) queued grants the lowest, one writer or
// every reader below the lowest writer, and answers the bits libpthread folds into L and S;
// an unlock that came before its lockers is kept (a prepost) and granted by the locker
// that completes the count. After readers were granted with no writer behind them, a reader
// that still saw the K bit is let through at once (the overlap).
//
// A lock is known by its address in this process: one that processes share is not carried
// across them.
constexpr uint32_t kRwInc = 0x100, kRwCount = ~0xffu;
constexpr uint32_t kRwlK = 0x01, kRwlE = 0x02, kRwlW = 0x04, kRwlM = 0x40, kRwlI = 0x80;
constexpr uint32_t kRwsS = 0x01, kRwsSave = 0x04;

bool rw_lower(uint32_t x, uint32_t y) {
  x &= kRwCount, y &= kRwCount;
  return x < y ? (y - x) < (kRwCount / 2) : (x - y) > (kRwCount / 2);
}
bool rw_higher(uint32_t x, uint32_t y) {
  x &= kRwCount, y &= kRwCount;
  return x > y ? (x - y) < (kRwCount / 2) : (y - x) > (kRwCount / 2);
}
bool rw_same(uint32_t x, uint32_t y) { return (x & kRwCount) == (y & kRwCount); }

// How many lockers lie between two sequence words.
uint32_t rw_diff(uint32_t upto, uint32_t lowest) {
  upto &= kRwCount, lowest &= kRwCount;
  if (upto == lowest) return 0;
  if (rw_lower(upto, lowest)) std::swap(upto, lowest);
  uint32_t d = upto > lowest ? upto - lowest : (kRwCount - lowest) + upto + kRwInc;
  return d >> 8;
}

struct RwWaiter {
  RwWaiter* next = nullptr;
  uint32_t seq = 0;
  uint32_t bits = 0;  // what its call answers
  std::atomic<uint32_t> granted{0};
};

struct RwQueue {
  uint64_t addr = 0;
  RwWaiter* first[2] = {nullptr, nullptr};  // readers, writers: by sequence number
  uint32_t count[2] = {0, 0};
  bool init_cleared = false;   // the lock was seen reset (I bit) and what was kept is dropped
  bool overlap_guard = false;  // readers were granted and no writer waits
  uint32_t next_seq = kRwsS, last_seq = kRwsS, last_unlock_seq = kRwlI;
  uint32_t prepost_count = 0, prepost_lseq = 0, prepost_sseq = kRwsS;
  int64_t used_at = 0;  // seconds

  bool in_use() const { return count[0] || count[1] || prepost_count; }
  void clear() {
    next_seq = kRwsS, overlap_guard = false;
    prepost_count = 0, prepost_lseq = 0, prepost_sseq = kRwsS;
    last_unlock_seq = kRwlI, last_seq = kRwsS;
  }
};
constexpr int kRwQueues = 512;
constexpr int64_t kRwIdleSeconds = 10;  // XNU frees a queue nobody used for this long
RwQueue g_rw_queues[kRwQueues];
std::atomic<int> g_rw_lock{0};

void rw_table_lock() {
  while (g_rw_lock.exchange(1, std::memory_order_acquire)) sched_yield();
}
void rw_table_unlock() { g_rw_lock.store(0, std::memory_order_release); }

// The lock's queue, made if it has none. Null when every queue has waiters.
RwQueue* rw_queue(uint64_t addr) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  RwQueue* spare = nullptr;
  for (auto& q : g_rw_queues) {
    if (q.addr == addr) {
      // Left alone this long, it is the kernel's freed one: the lock starts over.
      if (!q.in_use() && now.tv_sec - q.used_at >= kRwIdleSeconds) {
        q.clear();
        q.init_cleared = false;
      }
      q.used_at = now.tv_sec;
      return &q;
    }
    if (q.in_use()) continue;
    // One never used, or else the one left alone the longest.
    if (!spare || (spare->addr && (!q.addr || q.used_at < spare->used_at))) spare = &q;
  }
  if (!spare) return nullptr;
  spare->clear();
  spare->init_cleared = false;
  spare->addr = addr;
  spare->used_at = now.tv_sec;
  return spare;
}

void rw_enqueue(RwQueue& q, int kind, RwWaiter* w) {
  RwWaiter** at = &q.first[kind];
  while (*at && !rw_higher((*at)->seq, w->seq)) at = &(*at)->next;
  w->next = *at;
  *at = w;
  ++q.count[kind];
}

// The first waiter of a kind leaves with `bits`.
void rw_wake_first(RwQueue& q, int kind, uint32_t bits) {
  RwWaiter* w = q.first[kind];
  q.first[kind] = w->next;
  --q.count[kind];
  w->bits = bits;
  w->granted.store(1, std::memory_order_release);
  syscall(SYS_futex, &w->granted, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}

// Waiters of a kind up to a sequence number.
uint32_t rw_count_to(const RwQueue& q, int kind, uint32_t upto) {
  if (!q.count[kind] || rw_higher(q.first[kind]->seq, upto)) return 0;
  uint32_t n = 0;
  for (RwWaiter* w = q.first[kind]; w; w = w->next) {
    if (rw_higher(w->seq, upto)) break;
    ++n;
    if (rw_same(w->seq, upto)) break;
  }
  return n;
}

// The lock was reset in userspace (I bit): the first call to notice drops what was kept.
bool rw_check_init(RwQueue& q, uint32_t lgen) {
  if (!(lgen & kRwlI)) return false;
  if (!q.init_cleared) {
    q.clear();
    q.init_cleared = true;
  }
  return true;
}

// An unlock's grants (XNU: kwq_handle_unlock). `self` is -1 for an unlock; for a locker
// that completes a prepost it is its kind (0 reader, 1 writer) and `self_seq` its sequence
// number, and `self_granted` says whether it is among those granted. The update bits.
uint32_t rw_grant(RwQueue& q, uint32_t rw_wc, int self, uint32_t self_seq, bool* self_granted) {
  q.last_seq = rw_wc;
  q.last_unlock_seq = rw_wc & kRwCount;
  q.overlap_guard = false;
  if (self_granted) *self_granted = false;

  bool present[2];
  uint32_t low[2] = {0, 0};
  for (int k = 0; k < 2; ++k) {
    present[k] = q.count[k] || self == k;
    if (!present[k]) continue;
    low[k] = q.count[k] ? q.first[k]->seq : self_seq;
    if (q.count[k] && self == k && rw_lower(self_seq, low[k])) low[k] = self_seq;
  }
  if (!present[0] && !present[1]) return 0;

  uint32_t bits = 0;
  if (present[0] && !(present[1] && rw_lower(low[1], low[0]))) {
    // Readers: all of them, or those below the lowest writer.
    uint32_t n;
    bool mine = false;
    if (present[1]) {
      bits |= kRwlW | kRwlK;
      n = rw_count_to(q, 0, low[1]);
      mine = self == 0 && rw_lower(self_seq, low[1]);
    } else {
      q.overlap_guard = true;
      n = q.count[0];
      mine = self == 0;
    }
    if (mine) ++n;
    bits += n << 8;
    q.next_seq = (rw_wc & kRwCount) + bits;
    if (mine && self_granted) *self_granted = true;
    while (q.count[0] && (!present[1] || rw_lower(q.first[0]->seq, low[1]))) rw_wake_first(q, 0, bits);
  } else {
    // One writer.
    bits = kRwInc | kRwlK | kRwlE;
    if (self == 1 && low[1] == (self_seq & kRwCount)) {
      if (q.count[1]) bits |= kRwlW;
      if (self_granted) *self_granted = true;
    } else {
      if (q.count[1] > 1 || self == 1) bits |= kRwlW;
      rw_wake_first(q, 1, bits);
    }
    q.next_seq = (rw_wc & kRwCount) + bits;
  }
  return bits;
}

Sys psynch_rw_lock(int kind, const uint64_t* a) {
  // (rwlock, lgenval, ugenval, rw_wc, flags)
  uint32_t lgen = static_cast<uint32_t>(a[1]), rw_wc = static_cast<uint32_t>(a[3]);
  uint32_t seq = lgen & kRwCount;
  RwWaiter self;
  self.seq = seq;

  rw_table_lock();
  RwQueue* q = rw_queue(a[0]);
  if (!q) {
    rw_table_unlock();
    logf("psynch rwlock %#llx: every queue is in use", static_cast<unsigned long long>(a[0]));
    return Sys::fail(d::ENOMEM_);
  }
  rw_check_init(*q, lgen);

  // A reader after readers were granted with no writer behind them: through at once.
  if (kind == 0 && q->overlap_guard && !(rw_wc & kRwsSave) && !(lgen & kRwlW) &&
      (rw_lower(rw_wc, q->next_seq) || rw_same(rw_wc, q->next_seq) ||
       rw_higher(q->last_seq, rw_wc) || rw_same(q->last_seq, rw_wc))) {
    q->next_seq += kRwInc;
    uint32_t bits = kRwInc | (q->next_seq & 0xff) | kRwlM;
    rw_table_unlock();
    return Sys::ok(bits);
  }

  // An unlock came before its lockers: the one that completes their count grants.
  if (q->prepost_count && (rw_lower(seq, q->prepost_lseq) || rw_same(seq, q->prepost_lseq))) {
    if (--q->prepost_count == 0) {
      uint32_t sseq = q->prepost_sseq;
      q->prepost_lseq = 0, q->prepost_sseq = kRwsS;
      q->init_cleared = false;
      bool mine = false;
      uint32_t bits = rw_grant(*q, sseq, kind, seq, &mine);
      if (mine) {
        rw_table_unlock();
        return Sys::ok(bits);
      }
    }
  }

  rw_enqueue(*q, kind, &self);
  rw_table_unlock();
  while (!self.granted.load(std::memory_order_acquire))
    syscall(SYS_futex, &self.granted, FUTEX_WAIT_PRIVATE, 0, nullptr, nullptr, 0);
  return Sys::ok(self.bits);
}

Sys psynch_rw_unlock(const uint64_t* a) {
  // (rwlock, lgenval, ugenval, rw_wc, flags)
  uint32_t lgen = static_cast<uint32_t>(a[1]), ugen = static_cast<uint32_t>(a[2]);
  uint32_t rw_wc = static_cast<uint32_t>(a[3]);
  uint32_t seq = lgen & kRwCount;

  rw_table_lock();
  RwQueue* q = rw_queue(a[0]);
  if (!q) {
    rw_table_unlock();
    logf("psynch rwlock %#llx: every queue is in use", static_cast<unsigned long long>(a[0]));
    return Sys::fail(d::ENOMEM_);
  }
  bool init = rw_check_init(*q, lgen);
  uint32_t bits = 0;
  // Older than the last unlock handled: a spurious one.
  if (q->last_unlock_seq == kRwlI || !rw_lower(ugen, q->last_unlock_seq)) {
    uint32_t want = rw_diff(lgen, ugen);
    uint32_t have = rw_count_to(*q, 0, seq);
    if (have < want) have += rw_count_to(*q, 1, seq);
    if (have == 0 || have < want) {
      // Lockers still on their way in: kept for them.
      if ((q->prepost_sseq & kRwsS) || rw_higher(rw_wc, q->prepost_sseq) || rw_same(rw_wc, q->prepost_sseq)) {
        q->prepost_count = want - have;
        q->prepost_lseq = seq;
        q->prepost_sseq = rw_wc;
        bits = lgen;
      }
    } else {
      if (init) q->init_cleared = false;
      q->prepost_count = 0, q->prepost_lseq = 0, q->prepost_sseq = kRwsS;
      bits = rw_grant(*q, rw_wc, -1, 0, nullptr);
    }
  }
  rw_table_unlock();
  return Sys::ok(bits);
}

// Waiters per unfair-lock address in this process. XNU returns how many waiters remain
// after this one leaves: libplatform keeps the lock's "waiters" bit from it (its unlock
// then wakes the next one), and pthread_dependency_wait_np accepts only 0.
struct UlockWaiters {
  uint64_t addr;
  int32_t n;
};
constexpr int kUlockSlots = 512;
UlockWaiters g_ulock_waiters[kUlockSlots];
std::atomic<int> g_ulock_waiters_lock{0};

}  // namespace

bool has_terminal() { return macpty::controlling >= 0; }
Sys spawn_open(const char* name, int flags, int mode, uint32_t uid, uint32_t gid) {
  const uint32_t owner[]{uid, gid};
  return do_open(darwin::AT_FDCWD_, uintptr_t(name), flags, mode, owner);
}
Sys create_session() { return macpty::create_session(); }
bool reserved_endpoint(int fd) {
  return fd==kLogFd || sysv_shm::reserved(fd) || loader::cache_descriptor(fd) || system_jobs::is_backing_fd(fd) ||
         setup_disk::reserved(fd) || macpty::reserved(fd);
}
bool terminal_input(int fd) { return macpty::input_for(fd) != nullptr; }

// The owner has opened the slave, but the first child has not acquired
// a controlling terminal yet. This is scheduling state, not a tty binding.
bool launching_terminal() {
  if (!macpty::enabled) return false;
  shm::Hold hold(macpty::table);
  const auto owner = getpid();
  for (auto& e : macpty::slots) {
    if (!e.state || e.owner != owner || e.pending >= 0) continue;
    shm::Hold guard(e.state->lock);
    if (!e.state->session) return true;
  }
  return false;
}
void reset_sync_after_image(bool forked) {
  mac_aio::reset(forked);
  macpty::after_fork();
  macdns::after_fork();
  // The local IPC watcher survives exec and can still own this lock.
  if (forked) reclaim::lock.clear(std::memory_order_release);
  else reclaim::reset(); // finish any pending drain before resetting VM locks
  memobj::reset_lock_after_fork();
  vm::reset_protection_lock();
  // No other guest thread can see these process-local tables after fork/exec.
  // Avoid dirtying inherited pages for the common case of empty tables.
  for (auto& w : g_ulock_waiters) if (w.n || w.addr) w = {0, 0};
  g_ulock_waiters_lock.store(0);
  for (auto& g : g_mutex_grants) {
    if (g.addr.load(std::memory_order_relaxed)) g.addr.store(0, std::memory_order_relaxed);
    if (g.grants.load(std::memory_order_relaxed)) g.grants.store(0, std::memory_order_relaxed);
  }
  for (auto& q : g_rw_queues) if (q.addr) q = RwQueue{};
  g_rw_lock.store(0);
}

namespace {

Sys psynch_mutexwait(uint64_t m) {
  MutexGrant* g = mutex_slot(m);
  if (!g) return Sys::fail(d::ENOMEM_);
  while (true) {
    uint32_t v = g->grants.load();
    if (v > 0) {
      if (g->grants.compare_exchange_weak(v, v - 1)) return Sys::ok(0);
      continue;
    }
    syscall(SYS_futex, &g->grants, FUTEX_WAIT_PRIVATE, 0, nullptr, nullptr, 0);
  }
}

Sys psynch_mutexdrop(uint64_t m) {
  MutexGrant* g = mutex_slot(m);
  if (!g) return Sys::fail(d::ENOMEM_);
  g->grants.fetch_add(1);
  syscall(SYS_futex, &g->grants, FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
  return Sys::ok(0);
}

void ulock_waiters_lock() {
  while (g_ulock_waiters_lock.exchange(1, std::memory_order_acquire)) sched_yield();
}
void ulock_waiters_unlock() { g_ulock_waiters_lock.store(0, std::memory_order_release); }

void ulock_waiter_enter(uint64_t addr) {
  ulock_waiters_lock();
  int free_slot = -1;
  for (int i = 0; i < kUlockSlots; ++i) {
    if (g_ulock_waiters[i].n > 0 && g_ulock_waiters[i].addr == addr) {
      ++g_ulock_waiters[i].n;
      ulock_waiters_unlock();
      return;
    }
    if (free_slot < 0 && g_ulock_waiters[i].n == 0) free_slot = i;
  }
  if (free_slot >= 0) g_ulock_waiters[free_slot] = {addr, 1};
  ulock_waiters_unlock();
}

// Leaves and returns the waiters that remain.
int ulock_waiter_leave(uint64_t addr) {
  ulock_waiters_lock();
  int left = 0;
  for (auto& w : g_ulock_waiters)
    if (w.n > 0 && w.addr == addr) {
      left = --w.n;
      break;
    }
  ulock_waiters_unlock();
  return left;
}

Sys do_ulock_wait(uint32_t op, uint64_t addr, uint64_t value, uint64_t timeout_ns) {
  uint32_t type = op & 0xFF;
  bool shared = ulock_shared(type);
  if (!vm::range_in_guest(addr, ulock_64(type) ? 8 : 4)) return ulock_result(op, d::EFAULT_);
  if (ulock_64(type)) {
    uint64_t cur;
    memcpy(&cur, gp<uint8_t>(addr), 8);
    if (cur != value) return ulock_result(op, 0);
  }
  struct timespec ts, *tp = nullptr;
  if (timeout_ns) {
    ts.tv_sec = static_cast<time_t>(timeout_ns / 1000000000ull);
    ts.tv_nsec = static_cast<long>(timeout_ns % 1000000000ull);
    tp = &ts;
  }
  // Unfair locks report the waiters that remain (process-private ones are counted here;
  // a shared one across processes reports one, which costs at most a needless wake).
  bool unfair = type == 2 || type == 4;
  if (type == 2) ulock_waiter_enter(addr);
  long r = syscall(SYS_futex, addr, shared ? FUTEX_WAIT : FUTEX_WAIT_PRIVATE,
                   static_cast<uint32_t>(value), tp, 0, 0);
  int err = r < 0 ? errno : 0;
  uint64_t left = type == 2 ? static_cast<uint64_t>(ulock_waiter_leave(addr)) : 1;
  if (err == ETIMEDOUT) return ulock_result(op, d::ETIMEDOUT_);
  if (err == EINTR) return ulock_result(op, d::EINTR_);
  if (err && err != EAGAIN) return ulock_result(op, d::err(err));
  return unfair ? Sys::ok(left) : ulock_result(op, 0);  // EAGAIN: the value changed
}

Sys do_ulock_wake(uint32_t op, uint64_t addr) {
  uint32_t type = op & 0xFF;
  bool shared = ulock_shared(type);
  bool all = op & 0x100;  // ULF_WAKE_ALL
  long r = syscall(SYS_futex, addr, shared ? FUTEX_WAKE : FUTEX_WAKE_PRIVATE, all ? 0x7fffffff : 1, 0, 0, 0);
  if (r < 0) return ulock_result(op, d::err(errno));
  if (r == 0) return ulock_result(op, d::ENOENT_);
  return ulock_result(op, 0);
}

[[noreturn]] void do_exit(int status) {
  ILOG(kTrap, "exit(%d)", status);
  proc::on_exit(status << 8);
  _exit(status);
}

// libquarantine supplies native 64-bit slots. The set call for pid 0
// applies to the current process. The self query returns lengths in place.
Sys responsibility(uint32_t call, uint64_t addr) {
  if (call == 185) {  // responsibility_set_caller_responsible_for_self
    const int error = proc::set_responsible_pid(0, 0);
    return error ? Sys::fail(error) : Sys::ok();
  }
  if (call == 181) {  // responsibility_set_pid_responsible_for_pid / responsibility_init
    int64_t args[2];
    if (!vm::range_in_guest(addr, sizeof args) ||
        copy_local(args, gp<const void>(addr), sizeof args) != sizeof args)
      return Sys::fail(d::EFAULT_);
    if (args[0] < 0 || args[0] > INT32_MAX || args[1] < 0 || args[1] > INT32_MAX)
      return Sys::fail(d::EINVAL_);
    const int error = proc::set_responsible_pid(static_cast<int32_t>(args[0]), static_cast<int32_t>(args[1]));
    return error ? Sys::fail(error) : Sys::ok();
  }
  struct {
    int64_t pid;
    uint64_t responsible_pid, uniqueid, identity, options;
  } args;
  if (!vm::range_in_guest(addr, sizeof args) ||
      copy_local(&args, gp<const void>(addr), sizeof args) != sizeof args)
    return Sys::fail(d::EFAULT_);
  if (args.pid < 0 || args.pid > INT32_MAX) return Sys::fail(d::EINVAL_);
  if (args.identity || args.options) return Sys::fail(d::ENOTSUP_);

  int32_t responsible = 0;
  if (const int error = proc::get_responsible_pid(static_cast<int32_t>(args.pid), &responsible))
    return Sys::fail(error);
  // Guest PIDs increase across the life of the container, as in PROC_PIDUNIQIDENTIFIERINFO.
  const uint64_t value = static_cast<uint64_t>(responsible);
  for (const uint64_t out : {args.responsible_pid, args.uniqueid}) {
    if (out && (!vm::range_in_guest(out, sizeof value) ||
                copy_local(gp<void>(out), &value, sizeof value) != sizeof value))
      return Sys::fail(d::EFAULT_);
  }
  return Sys::ok();
}

// File provenance reads on a directory-backed volume. Consult the same
// guest xattr namespace as getxattr. Do not infer absence from a denied
// read, a missing path, an unsupported filesystem, or an empty record.
static int file_record_status(ssize_t size, int error) {
  if (size >= 0) return d::ENOTSUP_;  // no decoder for populated records yet
  return error == ENODATA ? d::ENOATTR_ : d::err(error);
}

static Sys quarantine_file(uint32_t call, uint64_t addr) {
  uint64_t target = 0;
  if (!vm::range_in_guest(addr, sizeof target) ||
      copy_local(&target, gp<const void>(addr), sizeof target) != sizeof target)
    return Sys::fail(d::EFAULT_);
  constexpr const char* attr = "user.com.apple.quarantine";
  ssize_t bytes;
  if (call == 82) {
    if (target > INT32_MAX || int(target) == kLogFd || volume_dev(int(target)) < 0)
      return Sys::fail(d::EBADF_);
    bytes = fgetxattr(int(target), attr, nullptr, 0);
  } else {
    char guest[path::kMax], host_path[path::kMax];
    if (!target || !vm::range_in_guest(target, sizeof guest)) return Sys::fail(d::EFAULT_);
    const auto n = copy_local(guest, gp<const void>(target), sizeof guest);
    if (n <= 0) return Sys::fail(d::EFAULT_);
    if (!memchr(guest, 0, n))
      return Sys::fail(n == sizeof guest ? d::ENAMETOOLONG_ : d::EFAULT_);
    if (!guest[0]) return Sys::fail(d::ENOENT_);
    if (int e = path::resolve(guest, true, host_path)) return Sys::fail(e);
    if (volume_dev(host_path) < 0) return Sys::fail(d::ENOTSUP_);
    bytes = lgetxattr(host_path, attr, nullptr, 0);
  }
  return Sys::fail(file_record_status(bytes, errno));
}

Sys quarantine_self(uint32_t call, uint64_t addr) {
  if (call == 87) {
    struct {
      uint64_t pid, identifier, metadata_size, metadata, tracking, tracking_size;
      uint64_t exclusion_pattern, exclusion_size, flags;
    } args;
    if (!vm::range_in_guest(addr, sizeof args) ||
        copy_local(&args, gp<const void>(addr), sizeof args) != sizeof args)
      return Sys::fail(d::EFAULT_);
    if (args.pid || args.exclusion_pattern || args.exclusion_size)
      return Sys::fail(d::ENOTSUP_);

    proc::Quarantine record{};
    if (args.flags > 0x3fff || args.metadata_size > sizeof record.metadata ||
        args.tracking_size > sizeof record.tracking)
      return Sys::fail(d::EINVAL_);
    if (!vm::range_in_guest(args.identifier, sizeof record.identifier))
      return Sys::fail(d::EFAULT_);
    const ssize_t copied = copy_local(record.identifier, gp<const void>(args.identifier),
                                      sizeof record.identifier);
    if (copied <= 0) return Sys::fail(d::EFAULT_);
    if (!memchr(record.identifier, 0, copied))
      return Sys::fail(copied == sizeof record.identifier ? d::EINVAL_ : d::EFAULT_);

    const auto read = [](uint64_t ptr, void* out, size_t len) {
      return !len || (vm::range_in_guest(ptr, len) &&
                      copy_local(out, gp<const void>(ptr), len) == static_cast<ssize_t>(len));
    };
    if (!read(args.metadata, record.metadata, args.metadata_size) ||
        !read(args.tracking, record.tracking, args.tracking_size))
      return Sys::fail(d::EFAULT_);

    record.metadata_size = args.metadata_size;
    record.tracking_size = args.tracking_size;
    record.flags = static_cast<uint32_t>(args.flags);
    proc::set_quarantine(record);
    ILOG(kLoad, "guest quarantine set pid %d flags %#x", proc::self_pid(), record.flags);
    return Sys::ok();
  }

  struct {
    uint64_t identifier_size, identifier, metadata_size, metadata, tracking_size, tracking, flags, pid;
  } args;
  if (!vm::range_in_guest(addr, sizeof args) ||
      copy_local(&args, gp<const void>(addr), sizeof args) != sizeof args)
    return Sys::fail(d::EFAULT_);
  if (args.pid) return Sys::fail(d::ENOTSUP_);

  const auto record = proc::quarantine();
  if (!record.flags && !record.identifier[0] && !record.metadata_size && !record.tracking_size)
    return Sys::fail(d::ENOATTR_);
  args.identifier_size = strlen(record.identifier);
  args.metadata_size = record.metadata_size;
  args.tracking_size = record.tracking_size;
  args.flags = record.flags;
  const auto write = [](uint64_t ptr, const void* in, size_t len) {
    return !len || (vm::range_in_guest(ptr, len) &&
                    copy_local(gp<void>(ptr), in, len) == static_cast<ssize_t>(len));
  };
  if (!write(args.identifier, record.identifier, args.identifier_size) ||
      !write(args.metadata, record.metadata, args.metadata_size) ||
      !write(args.tracking, record.tracking, args.tracking_size) ||
      !write(addr, &args, sizeof args))
    return Sys::fail(d::EFAULT_);
  return Sys::ok();
}

}  // namespace

static Sys bsd_call(Ctx& c, int n, const uint64_t* a);
Sys bsd(Ctx& c, int n, const uint64_t* a) {
#if defined(__OHOS__) && !defined(NDEBUG)
  const bool login_trace = macos_sample_program && log_on(Log::kFrames) &&
      (!strcmp(macos_sample_program, "loginwindow") ||
       !strcmp(macos_sample_program, "SetupAssistantSpringboard") ||
       !strcmp(macos_sample_program, "Setup Assistant"));
  if ((login_trace || (macos_sample_program && strstr(g_exe_path, "/ExtensionKit/Extensions/"))) && n == B_exit) {
    // Code addresses only. Do not read past an unmapped frame record.
    logf("macOS login exit %s pid %d session %u status %d lr %#llx",
         macos_sample_program, proc::self_pid(), proc::audit_info().session,
         int(a[0]), (unsigned long long)c.x()[30]);
    uint64_t fp = c.x()[29];
    for (int i = 0; i != 24 && !(fp & 7) && vm::range_in_guest(fp, 16); ++i) {
      uint64_t pair[2];
      if (copy_local(pair, reinterpret_cast<const void*>(fp), 16) != 16) break;
      logf("macOS login exit frame pid %d depth %d pc %#llx", proc::self_pid(), i,
           (unsigned long long)(pair[1] & 0x7fffffffffULL));
      if (pair[0] <= fp) break;
      fp = pair[0];
    }
  }
#endif
#if defined(__OHOS__) && !defined(NDEBUG)
  // Keep process-local syscall names and errno only. Distinguish the
  // local datagram and directory interfaces without logging payloads.
  static std::atomic<unsigned> cursor, recent[16];
  const bool sample_fs = macos_sample_program && macos_sample_program[0] == 'K' &&
      !strcmp(macos_sample_program, "KernelEventAgent") && proc::self_pid() < 180;
  // Keep this separate from the desktop sampler. Only early service
  // instances in a debug session can emit one summary per failed exit.
  static std::atomic<unsigned> failures, errors[16];
  const bool pane = macos_sample_program && strstr(g_exe_path, "/ExtensionKit/Extensions/");
  const bool sample_url = (pane || (macos_url_service && proc::self_pid()<420)) &&
      log_on(Log::kLoad) && loader::macos_profile();
  if (sample_url && n == B_exit && a[0]) {
    const auto dump = [pane](const char* label, unsigned count, const std::atomic<unsigned>* ring) {
      char list[768]{};
      size_t pos = 0;
      for (unsigned j = count > 16 ? count - 16 : 0; j < count; ++j) {
        const auto record = ring[j % 16].load(std::memory_order_relaxed);
        const unsigned code = record >> 16;
        static constexpr const char* names[] = {
          "socket_local_dgram", "container_path", "directory_issue", "directory_consume", "directory_release"};
        const char* name = code >= 0xfff0 && code < 0xfff5 ? names[code - 0xfff0] : bsd_name(code);
        const int len = snprintf(list + pos, sizeof list - pos, " %s=%u", name, record & 65535);
        if (len < 0 || size_t(len) >= sizeof list - pos) break;
        pos += size_t(len);
      }
      logf("macOS %s %s pid %d %s %u%s", pane ? "settings pane" : "URL service",
           pane ? macos_sample_program : macos_url_service, proc::self_pid(), label, count, list);
    };
    dump("calls", cursor.load(std::memory_order_relaxed), recent);
    dump("errors", failures.load(std::memory_order_relaxed), errors);
  }
  if (sample_fs && n == B_exit && a[0]) {
    unsigned count = cursor.load(std::memory_order_relaxed);
    for (auto j = count > 16 ? count - 16 : 0; j < count; ++j) {
      unsigned record = recent[j % 16].load(std::memory_order_relaxed);
      ILOG(kLoad, "macOS fs event service call %u %s errno %u", j, bsd_name(record >> 16), record & 65535);
    }
  }
#endif
  Sys r = bsd_call(c, n, a);
#if defined(__OHOS__) && !defined(NDEBUG)
  // Opt-in settings initialization diagnostics. Emit only fixed categories
  // and operation results. Never log raw paths, policy data or file contents.
  if (macos_settings_io) {
    const auto note = [&] {
      const bool service = macos_settings_io[0]=='c' || macos_settings_io[0]=='s';
      static std::atomic<unsigned> remaining;
      if (service && n==B___mac_syscall && (a[1]==4 || a[1]==51))
        remaining.store(130,std::memory_order_relaxed);
      const bool recent=service && remaining.load(std::memory_order_relaxed)>0;
      unsigned op=0;
      const char* scope="-";
      switch(n) {
        case B___mac_syscall: case B_csops: case B_csops_audittoken:
          op=unsigned(a[1]);
          if (service && n==B___mac_syscall && op==4) {
            char policy[8]{};
            uint64_t fields[4]{};
            if (a[0] && a[2] && vm::range_in_guest(a[0],sizeof policy) &&
                vm::range_in_guest(a[2],sizeof fields) &&
                copy_local(policy,gp<const void>(a[0]),sizeof policy)==ssize_t(sizeof policy) &&
                !memcmp(policy,"Sandbox",sizeof policy) &&
                copy_local(fields,gp<const void>(a[2]),sizeof fields)==ssize_t(sizeof fields)) {
              scope="no-path";
              if (!r.err && fields[2] && fields[3]) {
                char path[320]{};
                const auto length=std::min<uint64_t>(fields[3],sizeof path-1);
                if (vm::range_in_guest(fields[2],length) &&
                    copy_local(path,gp<const void>(fields[2]),length)>0)
                  scope=strstr(path,"/Library/Containers/") ? "app-path" :
                        strstr(path,"/Library/Group Containers/") ? "group-path" :
                        strstr(path,"/var/containers/") ? "system-path" :
                        !strcmp(path,"/Users/mine-test") ? "user-path" :
                        path[0] ? "other-path" : "empty-path";
              }
              static std::atomic<unsigned> lookups;
              if (lookups.fetch_add(1,std::memory_order_relaxed)<512)
                logf("macOS settings lookup %s target %d scope %s errno %d",
                     macos_settings_io,int(fields[0]),scope,r.err);
            } else scope="other-policy";
          }
          if (service && n==B___mac_syscall && op==5) {
            uint64_t fields[7]{};
            char path[320]{};
            if (a[2] && vm::range_in_guest(a[2],sizeof fields) &&
                copy_local(fields,gp<const void>(a[2]),sizeof fields)==ssize_t(sizeof fields) &&
                !fields[1] && fields[2] && vm::range_in_guest(fields[2],sizeof path) &&
                copy_local(path,gp<const void>(fields[2]),sizeof path-1)>0) {
              scope=strstr(path,"/Library/Group Containers/") ? "group-ref" :
                    strstr(path,"/Library/Containers/") ? "app-ref" :
                    strstr(path,"/Library/Daemon Containers/") ? "daemon-ref" :
                    strstr(path,"/var/folders/") ? "temp-ref" : "other-ref";
              static std::atomic<unsigned> refs;
              if (refs.fetch_add(1,std::memory_order_relaxed)<256)
                logf("macOS settings ref %s target %d scope %s flags %#x errno %d",
                     macos_settings_io,int(fields[5]),scope,unsigned(fields[3]),r.err);
            }
          }
          break;
        case B_close: case B_close_nocancel: case B_guarded_close_np:
          if (!recent) return;
          scope=int(a[0])<0 ? "negative" : "descriptor";
          op=unsigned(a[0]);
          break;
        case B_persona:
          op=unsigned(a[0]);
          break;
        case B_mkdir: case B_mkdirat: case B_renameat: case B_rename:
        case B_getattrlist: case B_statfs64: case B_access: case B_readlink:
        case B_listxattr: case B_getxattr: case B_setxattr: case B_unlink:
        case B_openat: case B_openat_nocancel:
        case B_stat64: case B_lstat64: case B_open: case B_open_nocancel:
        case B_fstatat64: case B_fstatat: {
          const bool relative=n==B_openat || n==B_openat_nocancel || n==B_fstatat64 ||
                              n==B_fstatat || n==B_mkdirat || n==B_renameat;
          const bool create=n==B_mkdir || n==B_mkdirat || n==B_renameat;
          if (!create && !relative && !recent) return;
          if (!r.err && (n==B_open || n==B_openat || n==B_open_nocancel || n==B_openat_nocancel))
            op=unsigned(r.v0);
          const auto addr=a[relative ? 1 : 0];
          char path[320]{};
          if (!addr || !vm::range_in_guest(addr,sizeof path)) return;
          const auto got=copy_local(path,gp<const void>(addr),sizeof path-1);
          if (got<=0) return;
          scope=!strcmp(path,"/Users") ? "users" :
                !strcmp(path,"/Users/mine-test") ? "home" :
                !strcmp(path,"/Users/mine-test/Library") ? "library" :
                !strcmp(path,"/Users/mine-test/Library/Containers") ? "containers-root" :
                !strcmp(path,"/Users/mine-test/Library/Group Containers") ? "groups-root" :
                strstr(path,"/Library/Containers/") ? "app-data" :
                strstr(path,"/Library/Group Containers/") ? "group-data" :
                strstr(path,"/Library/Daemon Containers/") ? "daemon-data" :
                strstr(path,"GeneralSettings") ? "General" :
                strstr(path,"DisplaysExt") ? "Display" :
                strstr(path,"AboutExtension") ? "About" :
                strstr(path,"/var/folders/") ? "temp" :
                strstr(path,"/var/db/") ? "db" :
                strstr(path,"/System/Library/") ? "system" :
                strstr(path,"/Library/Preferences/") ? "preferences" :
                strstr(path,"/Library/Caches/") ? "caches" :
                strstr(path,"/Library/Application Support") ? "application-support" :
                strstr(path,"/Library/ContainerManager") ? "manager-home" :
                strstr(path,"/Library/Daemon Containers") ? "daemons-root" :
                strstr(path,"/Library/") ? "other-library" :
                strstr(path,"/Users/") ? "other-user" :
                strstr(path,"/var/") ? "var" :
                strstr(path,"/private/") ? "private" :
                strstr(path,".plist") ? "plist" : *path=='/' ? "absolute" : "relative";
          break;
        }
        case B_connect: case B_socket: case B_shm_open:
          if (service && !r.err) return;
          break;
        default:
          if (!recent || (!r.err && n!=B_getattrlistbulk && n!=B_fgetattrlist &&
              n!=B_fstat64 && n!=B_fstatfs64 && n!=B_getdirentries64 && n!=B_fcntl &&
              n!=B_getfsstat64 && n!=B_fsgetpath && n!=B_proc_info)) return;
      }
      if (recent) {
        auto left=remaining.load(std::memory_order_relaxed);
        while (left && !remaining.compare_exchange_weak(left,left-1,std::memory_order_relaxed)) {}
      }
      static std::atomic<unsigned> reports;
      const auto order=reports.fetch_add(1,std::memory_order_relaxed);
      if (order<80 || (service && order<12000))
        logf("macOS settings IO %s pid %d sample %u %s op %u scope %s errno %d",
             macos_settings_io,proc::self_pid(),order,bsd_name(n),op,scope,r.err);
    };
    const int saved=errno;
    note();
    errno=saved;
  }
  if (sample_fs || sample_url) {
    unsigned code = unsigned(n);
    if (sample_url && n == B_socket && a[0] == 1 && a[1] == 2 && !a[2])
      code = 0xfff0;
    if (sample_url && n == B___mac_syscall && a[1] >= 4 && a[1] <= 7) {
      char policy[8]{};
      if (vm::range_in_guest(a[0], sizeof policy) &&
          copy_local(policy, gp<const void>(a[0]), sizeof policy) == sizeof policy &&
          !memcmp(policy, "Sandbox", sizeof policy))
        code = 0xfff1 + unsigned(a[1]) - 4;
    }
    const unsigned record = (code << 16) | (unsigned(r.err) & 65535);
    recent[cursor.fetch_add(1, std::memory_order_relaxed) % 16].store(record, std::memory_order_relaxed);
    if (sample_url && r.err)
      errors[failures.fetch_add(1, std::memory_order_relaxed) % 16].store(record, std::memory_order_relaxed);
  }
#endif
#if defined(__OHOS__) && !defined(NDEBUG)
  if (login_trace && (n == B_setuid || n == B_setlogin || n == B_setgroups ||
      n == B_setgid || n == B_initgroups || n == B_setauid || n == B_setaudit_addr ||
      n == B_audit_session_join || n == B_audit_session_port || n == B_setreuid ||
      n == B_setegid || n == B_seteuid || n == B_posix_spawn || n == B_auditon)) {
    logf("macOS login switch %s pid %d session %u call %d errno %d",
         macos_sample_program, proc::self_pid(), proc::audit_info().session, n, r.err);
  }
#endif
  if (macos_identity_observer && log_on(Log::kMissing) && loader::macos_profile()) {
    // Only report interface numbers, process ids and errors. No payloads or credentials.
    const bool cs = n == B_csops || n == B_csops_audittoken;
    const bool info = n == B_proc_info || n == B_proc_info_extended_id;
    const bool policy = n == B___mac_syscall && (r.err || int(a[1]) == 102);
    const bool peer = (info || cs) && a[info ? 1 : 0] && int(a[info ? 1 : 0]) != proc::self_pid();
#if defined(__OHOS__) && !defined(NDEBUG)
    // Compare the peer seen by the stock agent with the live task and
    // immutable backing image. No data from the audit token is exported.
    if (peer && n == B_csops_audittoken && a[1] == 0 && !r.err &&
        !strcmp(macos_identity_observer, "SecurityAgent")) {
      const int saved = errno;
      uint32_t observed[8]{}, current[8]{};
      const int target = int(a[0]);
      const bool match = copy_local(observed, gp<const void>(a[4]), sizeof observed) == sizeof observed &&
                         proc::task_audit_token(target, current);
      proc::ProcessImage image{};
      char hp[path::kMax]{};
      const bool known = match && proc::process_image(target, observed, &image) &&
                         !path::resolve(image.path, true, hp);
      const int fd = known ? open(hp, O_RDONLY | O_CLOEXEC | O_NOFOLLOW) : -1;
      uint8_t digest[20];
      struct stat st{};
      ImageNames names{};
      const bool valid = fd >= 0 && !fstat(fd, &st) && image_identity(fd, &st, digest, &names);
      if (fd >= 0) close(fd);
      logf("macOS identity peer %d task_match %d pid_version %d exec_digest %d disk_digest %d equal %d mapped %d same_name %d",
           target, match && !memcmp(observed, current, sizeof observed), known, image.has_cdhash, valid,
           valid && image.has_cdhash && !memcmp(digest, image.cdhash, sizeof digest),
           known && path::image_guest_path(hp) != nullptr,
           valid && image.has_cdhash && names.identifier[0] &&
           !strcmp(names.identifier, image.names.identifier));
      errno = saved;
    }
#endif
    if (cs || (info && (peer || r.err)) || policy || (n == B_sysctl && r.err)) {
      static std::atomic<unsigned> samples{0};
      if (samples.fetch_add(1, std::memory_order_relaxed) < 160) {
        int pid = cs ? int(a[0]) : info ? int(a[1]) : -1;
        int op = (cs || policy) ? int(a[1]) : info ? int(a[2]) : -1;
        if (n == B_sysctl && a[1] >= 2) {
          int mib[2] = {};
          if (copy_local(mib, reinterpret_cast<const void*>(a[0]), sizeof mib) == sizeof mib)
            op = int(uint32_t(mib[0]) * 1000u + uint32_t(mib[1]));
        }
        // The MAC policy name is the interface selector. Never log its argument blob.
        const char* label = "-";
        if (policy) {
          label = "other";
          const char* name = gstr(a[0]);
          for (const char* known : {"AMFI", "Quarantine", "Sandbox", "EndpointSecurity", "TCC", "AppleSystemPolicy"})
            if (name && !strcmp(name, known)) label = known;
        }
        logf("macOS identity %s syscall %d pid %d op %d errno %d size %llu policy %s", macos_identity_observer,
             n, pid, op, r.err, cs ? static_cast<unsigned long long>(a[3]) : 0ull, label);
      }
    }
  }
  return r;
}

static void trace_writev(int fd, const iovec* v, int count) {
#if defined(__OHOS__) && !defined(NDEBUG)
  // Classify only known storage lifecycle events, never the log payload.
  if (fd == 2 && log_on(Log::kFrames) && loader::macos_profile() &&
      (strstr(g_exe_path, "/Resources/mbsystemadministration") ||
       strstr(g_exe_path, "/MacOS/diskimagescontroller") ||
       strstr(g_exe_path, "/libexec/diskimagesiod") ||
       strstr(g_exe_path, "/SharedSupport/SetupAssistantSpringboard"))) {
    constexpr const char* events[] = {
        "MBSetupUser: createHomeDirectory failed", "MBSetupUser: createHomeDirectory succeeded",
        "MBSetupUser: failed to write setup user dictionary", "MBSetupUser: Wrote setup user dictionary",
        "MBSetupUser is already logged in", "Error creating domain for role account",
        "Failed to attach ram://", "Failed to attach disk image", "Failed to create SetupUserSession",
        "Disk image operation failed", "Cannot find IO object", "Failed to switch",
        "Exiting successfully", "Exiting with error", "Failed to find DiskImages2 controller",
        "Failed to mount", "Unable to create", "Failed to create home directory",
        "Cannot find registry entry ID", "Registry entry ID mismatch", "Failed to get registry entry ID",
        "Failed to find IOMedia entry", "Failed to find IO media entry", "Failed to open device",
        "Failed to find dormant device", "Failed to get instance ID", "Cannot find BSD name",
        "BSD name:", "Failed to connect to IO daemon"};
    for (int k = 0; k < count && k < 8; ++k) {
      const iovec& vec = v[k];
      char text[512];
      const auto len = vec.iov_len < sizeof text ? vec.iov_len : sizeof text;
      if (!len || copy_local(text, vec.iov_base, len) != static_cast<ssize_t>(len)) continue;
      for (const char* event : events)
        if (memmem(text, len, event, strlen(event))) {
          logf("macOS setup storage pid %d event %s", proc::self_pid(), event);
          // Inspect only the error domain/code on a failed attachment.
          // Other parts of the formatted error can contain private paths.
          if (strncmp(event, "Failed to attach", 16)) continue;
          constexpr const char* domains[] = {"NSPOSIXErrorDomain", "NSCocoaErrorDomain",
              "NSOSStatusErrorDomain", "NSMachErrorDomain", "com.apple.DiskImages",
              "DIErrorDomain", "DiskImages2", "NSXPCConnection"};
          for (const char* domain : domains)
            if (memmem(text, len, domain, strlen(domain)))
              logf("macOS setup storage error domain %s", domain);
          const char* end = text + len;
          const char* source = text;
          while (source < end) {
            const auto* marker = static_cast<const char*>(memmem(source, end - source, "Code=", 5));
            if (!marker) break;
            source = marker + 5;
            bool negative = source < end && *source == '-';
            if (negative) ++source;
            const char* digits = source;
            int64_t number = 0;
            while (source < end && *source >= '0' && *source <= '9' && source - digits < 10)
              number = number * 10 + (*source++ - '0');
            if (source > digits && number <= 0x7fffffff &&
                (source == end || *source < '0' || *source > '9'))
              logf("macOS setup storage error code %d", static_cast<int>(negative ? -number : number));
          }
        }
    }
  }
#endif
  if (log_on(Log::kTrap) && (fd == 1 || fd == 2)) {
    for (int k = 0; k < count && k < 8; ++k) {
      char t[600];
      size_t m = v[k].iov_len < sizeof t - 1 ? v[k].iov_len : sizeof t - 1;
      if (m && copy_local(t, v[k].iov_base, m) != ssize_t(m)) continue;
      for (size_t q = 0; q < m; ++q) if (t[q] < 0x20 || t[q] > 0x7e) t[q] = '.';
      t[m] = 0;
      logf("  writev fd %d: %s", fd, t);
    }
  }
}

// The setup image has a fixed capacity, even when the host backing
// file is sparse. Linux honors O_APPEND even for positioned writes.
static bool exceeds_image(int fd, uint64_t bytes, bool positioned, uint64_t offset) {
  if (!setup_disk::enabled()) return false;
  struct stat info{};
  if (fstat(fd, &info) || !setup_disk::is_image(info)) return false;
  const int flags = fcntl(fd, F_GETFL);
  if (flags >= 0 && (flags & O_APPEND)) offset = uint64_t(info.st_size);
  else if (!positioned) offset = uint64_t(lseek(fd, 0, SEEK_CUR));
  return offset > setup_disk::capacity || bytes > setup_disk::capacity - offset;
}

static Sys vector_io(int n, const uint64_t* a) {
  const int fd = int(a[0]);
  const bool guarded = n == B_guarded_writev_np;
  const int count = int(a[guarded ? 3 : 2]);
  GuestVectors vectors;
  if (int error = vectors.capture(a[guarded ? 2 : 1], count)) return Sys::fail(error);
  iovec* v = vectors.data();
  if (n == B_preadv || n == B_preadv_nocancel || n == B_readv || n == B_readv_nocancel) {
    const auto receive = [&] {
      if (n == B_preadv || n == B_preadv_nocancel) return preadv(fd, v, count, off_t(a[3]));
      return macpty::read_vectors(fd, v, count);
    };
    ssize_t r = receive();
    if (r < 0 && errno == EFAULT && vectors.prepare_write()) r = receive();
    return host(r);
  }
  const bool positioned = n == B_pwritev || n == B_pwritev_nocancel;
  if (exceeds_image(fd, vectors.length(), positioned, positioned ? a[3] : 0))
    return Sys::fail(d::ENOSPC_);
  if (positioned) {
    ssize_t r = pwritev(fd, v, count, off_t(a[3]));
    if (r < 0 && errno == EFAULT && loader::prepare_cache_iov(v, count))
      r = pwritev(fd, v, count, off_t(a[3]));
    return host(r);
  }
  if (auto id=mac_route::identity(fd))
    return mac_route::acknowledge(fd,id,v,count,vectors.length());
  if (!guarded) trace_writev(fd, v, count);
  ssize_t r = writev(fd, v, count);
  if (r < 0 && errno == EFAULT && loader::prepare_cache_iov(v, count))
    r = writev(fd, v, count);
  return host(r);
}

[[gnu::noinline]] static Sys open_extended(const uint64_t* a) {
  char name[path::kMax];
  if (int e=mac_filesec::validate(a[5])) return Sys::fail(e);
  if (int e=mac_filesec::read_path(a[0],name)) return Sys::fail(e);
  // uid and gid are audit arguments. Keep the creating task's guest identity.
  return do_open(d::AT_FDCWD_,uintptr_t(name),int(a[1]),int(a[4]));
}

static Sys bsd_call(Ctx& c, int n, const uint64_t* a) {
  switch (n) {
    case B_exit: do_exit(static_cast<int>(a[0]));
    case B_mach_eventlink_signal: return eventlink_result(ipc::eventlink_signal(uint32_t(a[0])), 0);
    case B_mach_eventlink_wait_until: return eventlink_wait_until(c.th, a, false);
    case B_mach_eventlink_signal_wait_until: return eventlink_wait_until(c.th, a, true);
    case B_read: case B_read_nocancel: {
      ssize_t r = macpty::read_bytes(static_cast<int>(a[0]), gp<void>(a[1]), a[2]);
      if (r < 0 && errno == EFAULT && memobj::prepare_write(a[1], a[2]))
        r = macpty::read_bytes(static_cast<int>(a[0]), gp<void>(a[1]), a[2]);
      return host(r);
    }
    case B_write: case B_write_nocancel: {
      if (auto id=mac_route::identity(int(a[0])))
        return mac_route::acknowledge(int(a[0]),id,a[1],a[2]);
      if (setup_disk::active() && exceeds_image(int(a[0]), a[2], false, 0)) return Sys::fail(d::ENOSPC_);
      if (log_on(Log::kTrap) && a[2] < 1024) {
        char t[200];
        size_t m = a[2] < sizeof t - 1 ? a[2] : sizeof t - 1;
        memcpy(t, gp<char>(a[1]), m);
        for (size_t q = 0; q < m; ++q) if (t[q] < 0x20 || t[q] > 0x7e) t[q] = '.';
        t[m] = 0;
        logf("  write fd %d: %s", static_cast<int>(a[0]), t);
      }
      long r = write(static_cast<int>(a[0]), gp<void>(a[1]), a[2]);
      if (r < 0 && errno == EFAULT && loader::prepare_cache_read(a[1], a[2]))
        r = write(static_cast<int>(a[0]), gp<void>(a[1]), a[2]);
      if (r < 0 && errno == EBADF && (a[0] == 1 || a[0] == 2)) {
        // stdout/stderr closed by the guest's setup: keep the text in the kernel log.
        logf("[pid %d fd %d] %.*s", proc::self_pid(), static_cast<int>(a[0]),
             static_cast<int>(a[2] > 900 ? 900 : a[2]), gp<char>(a[1]));
      }
      return host(r);
    }
    case B_pread: case B_pread_nocancel: {
      ssize_t r = pread(static_cast<int>(a[0]), gp<void>(a[1]), a[2], static_cast<off_t>(a[3]));
      if (r < 0 && errno == EFAULT && memobj::prepare_write(a[1], a[2]))
        r = pread(static_cast<int>(a[0]), gp<void>(a[1]), a[2], static_cast<off_t>(a[3]));
      return host(r);
    }
    case B_pwrite: case B_pwrite_nocancel: {
      const int fd = static_cast<int>(a[0]);
      if (exceeds_image(fd, a[2], true, a[3])) return Sys::fail(d::ENOSPC_);
      ssize_t r = pwrite(fd, gp<void>(a[1]), a[2], static_cast<off_t>(a[3]));
      if (r < 0 && errno == EFAULT && loader::prepare_cache_read(a[1], a[2]))
        r = pwrite(fd, gp<void>(a[1]), a[2], static_cast<off_t>(a[3]));
      return host(r);
    }
    // Guarded variants (fd, guard*, ...): the guard only makes misuse of the fd fatal.
    case B_guarded_write_np: {
      if (auto id=mac_route::identity(int(a[0])))
        return mac_route::acknowledge(int(a[0]),id,a[2],a[3]);
      if (exceeds_image(int(a[0]), a[3], false, 0)) return Sys::fail(d::ENOSPC_);
      ssize_t r = write(int(a[0]), gp<void>(a[2]), a[3]);
      if (r < 0 && errno == EFAULT && loader::prepare_cache_read(a[2], a[3]))
        r = write(int(a[0]), gp<void>(a[2]), a[3]);
      return host(r);
    }
    case B_guarded_pwrite_np: {
      if (exceeds_image(int(a[0]), a[3], true, a[4])) return Sys::fail(d::ENOSPC_);
      ssize_t r = pwrite(int(a[0]), gp<void>(a[2]), a[3], off_t(a[4]));
      if (r < 0 && errno == EFAULT && loader::prepare_cache_read(a[2], a[3]))
        r = pwrite(int(a[0]), gp<void>(a[2]), a[3], off_t(a[4]));
      return host(r);
    }
    case B_preadv: case B_preadv_nocancel:
    case B_pwritev: case B_pwritev_nocancel:
    case B_readv: case B_readv_nocancel:
    case B_writev: case B_writev_nocancel:
    case B_guarded_writev_np: return vector_io(n, a);
    case B_sendfile: return mac_sendfile::transfer(c.th,a);
    case B_shmget: case B_shmctl: case B_shmat: case B_shmdt:
      if (!loader::macos_profile()) return Sys::fail(d::ENOSYS_);
      if (n==B_shmget) return sysv_shm::get(int32_t(a[0]),a[1],int(a[2]));
      if (n==B_shmat) return sysv_shm::attach(int(a[0]),a[1],int(a[2]));
      if (n==B_shmdt) return sysv_shm::detach(a[0]);
      return sysv_shm::control(int(a[0]),int(a[1]),a[2]);
    case B_semget: case B_semctl: case B_semop:
      if (!loader::macos_profile()) return Sys::fail(d::ENOSYS_);
      if (n==B_semget) return sysv_sem::get(int32_t(a[0]),int(a[1]),int(a[2]));
      if (n==B_semctl) return sysv_sem::control(int(a[0]),int(a[1]),int(a[2]),a[3]);
      return sysv_sem::operate(int(a[0]),a[1],int(a[2]));
    case B_aio_read: case B_aio_write: case B_aio_fsync:
    case B_aio_cancel: case B_aio_error: case B_aio_return:
    case B_aio_suspend: case B_aio_suspend_nocancel: case B_lio_listio:
      return mac_aio::call(c.th,n,a);
    case B_guarded_close_np:
    case B_close: case B_close_nocancel: {
      int fd = static_cast<int>(a[0]);
      if (reserved_endpoint(fd)) return Sys::fail(d::EBADF_);
      return host(kevent::close_fd(fd));
    }
    case B_lseek: return host(lseek(static_cast<int>(a[0]), static_cast<off_t>(a[1]), static_cast<int>(a[2])));
    // Guarded descriptors (path, guard*, guardflags, flags, mode): the guard only makes
    // misuse of the fd fatal, so they are plain descriptors here.
    case B_change_fdguard_np: {
      // (fd, guard*, guardflags, nguard*, nguardflags, fdflagsp*): guards are not enforced
      // here, but preserve XNU's FD_CLOEXEC transition and return the previous fd flags.
      int fd = static_cast<int>(a[0]);
      if (a[5] && !vm::range_in_guest(a[5], sizeof(int))) return Sys::fail(d::EFAULT_);
      int old_flags = fcntl(fd, F_GETFD);
      if (old_flags < 0) return Sys::fail(d::err(errno));
      int new_flags = old_flags;
      if (a[3] && (a[4] & 2 /*GUARD_DUP*/)) {
        new_flags = FD_CLOEXEC;
      } else if (!a[3]) {
        new_flags = a[5] ? (*gp<int>(a[5]) & FD_CLOEXEC) : 0;
      }
      if (new_flags != old_flags && macpipe::set_flags(fd,new_flags)<0) return Sys::fail(d::err(errno));
      if (a[5]) *gp<int>(a[5]) = old_flags;
      return Sys::ok();
    }
    case B_guarded_open_np: return do_open(d::AT_FDCWD_, a[0], static_cast<int>(a[3]), static_cast<int>(a[4]));
    case B_guarded_open_dprotected_np: return do_open(d::AT_FDCWD_, a[0], static_cast<int>(a[3]), static_cast<int>(a[6]));
    case B_open: case B_open_nocancel: return do_open(d::AT_FDCWD_, a[0], static_cast<int>(a[1]), static_cast<int>(a[2]));
    case B_open_extended: return open_extended(a);
    // (path, flags, class, dpflags, mode) / (fd, path, flags, class, dpflags, mode): data
    // protection classes do not exist here; the file is opened as usual.
    case B_open_dprotected_np: return do_open(d::AT_FDCWD_, a[0], static_cast<int>(a[1]), static_cast<int>(a[4]));
    case B_openat_dprotected_np: return do_open(static_cast<int64_t>(a[0]), a[1], static_cast<int>(a[2]), static_cast<int>(a[5]));
    case B_openat: case B_openat_nocancel: return do_open(static_cast<int64_t>(a[0]), a[1], static_cast<int>(a[2]), static_cast<int>(a[3]));
    case B_dup:
      if (sysv_shm::reserved(int(a[0]))) return Sys::fail(d::EBADF_);
      return host(kevent::duplicate_fd(static_cast<int>(a[0]), 0, F_DUPFD));
    case B_dup3: {
      const int from = int(a[0]), to = int(a[1]), flags = int(a[2]);
      if (from == to || (flags & ~(d::O_CLOEXEC_ | d::O_CLOFORK_))) return Sys::fail(d::EINVAL_);
      if (from < 0 || to < 0 || reserved_endpoint(from) || reserved_endpoint(to)) return Sys::fail(d::EBADF_);
      return host(kevent::duplicate_fd(from, to, -1, flags));
    }
    case B_dup2: {
      int from = static_cast<int>(a[0]), to = static_cast<int>(a[1]);
      if (sysv_shm::reserved(from) || sysv_shm::reserved(to)) return Sys::fail(d::EBADF_);
      if (to == kLogFd || macpty::reserved(to) || loader::cache_descriptor(to) || loader::cache_descriptor(from) || system_jobs::is_backing_fd(to)) return Sys::fail(d::EBADF_);
      return host(kevent::duplicate_fd(from, to, -1));
    }
    case B_fstat64: {
      int fd = static_cast<int>(a[0]);
      struct stat st;
      if (fstat(fd, &st) != 0) return Sys::fail(d::err(errno));
      if (macpty::device(nullptr, st)) {
        d::stat_from_linux(st, gp<d::stat64_>(a[1]));
        return Sys::ok();
      }
      // Resolve the fd's host path once: reused for disk detection, immutable-system
      // xattr skipping, default_owner, and volume_dev (instead of three readlinks).
      char hp_buf[path::kMax];
      const char* hp = nullptr;
      if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) {
        char proc[64];
        snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
        ssize_t n = readlink(proc, hp_buf, sizeof hp_buf - 1);
        if (n > 0) { hp_buf[n] = 0; hp = hp_buf; }
      }
      // (Whether it was opened by its block or its raw name is not kept: raw.)
      uint32_t rdev;
      const bool setup_image = setup_disk::is_image(st);
      if (S_ISREG(st.st_mode) && (setup_image || host_path_is_disk(hp, &rdev))) {
        if (setup_image) rdev = setup_disk::device;
        disk_stat(&st, true, rdev);
        d::stat_from_linux(st, gp<d::stat64_>(a[1]));
        return Sys::ok();
      }
      d::apply_guest_mode(st, hp, fd);
      path::link_stat(fd, &st);
      const auto file_flags = d::get_guest_flags(hp, fd, true, st);
      mac_volume::project_times(hp, st);
      d::stat_from_linux(st, gp<d::stat64_>(a[1]));
      gp<d::stat64_>(a[1])->flags = file_flags;
      if (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) {
        auto* result = gp<d::stat64_>(a[1]);
        auto* dir_ino = S_ISDIR(st.st_mode) ? &result->ino : nullptr;
        int32_t dev = hp ? volume_dev(hp, st.st_ino, dir_ino) : volume_dev(fd, st.st_ino, dir_ino);
        if (dev >= 0) result->dev = dev;
      }
      return Sys::ok();
    }
    case B_stat64: case B_lstat64: case B_stat64_extended: case B_lstat64_extended: {
      // _extended: (path, stat*, xsecurity*, size_t* xsecurity_size) also gives the
      // file's ACL. No file here has one: its size comes back 0.
      char hp[path::kMax];
      bool follow = n == B_stat64 || n == B_stat64_extended;
      struct stat final_stat;
      if (int e = path::resolve(gstr(a[0]), follow, hp, nullptr, nullptr, &final_stat)) return Sys::fail(e);
      Sys r = do_stat(hp, follow, a[1], &final_stat);
      if (!r.err && (n == B_stat64_extended || n == B_lstat64_extended) && a[3]) memset(gp<void>(a[3]), 0, 8);
      return r;
    }
    case B_fstat64_extended: {
      uint64_t args[2] = {a[0], a[1]};
      Sys r = bsd(c, B_fstat64, args);
      if (!r.err && a[3]) memset(gp<void>(a[3]), 0, 8);
      return r;
    }
    case B_fstatat64: {
      char hp[path::kMax];
      bool follow = !(a[3] & d::AT_SYMLINK_NOFOLLOW_);
      struct stat final_stat;
      if (int e = at_path(static_cast<int64_t>(a[0]), a[1], follow, hp, &final_stat)) return Sys::fail(e);
      return do_stat(hp, follow, a[2], &final_stat);
    }
    case B_access: case B_faccessat: {
      char hp[path::kMax];
      int e = n == B_access ? path::resolve(gstr(a[0]), true, hp)
                            : at_path(static_cast<int64_t>(a[0]), a[1], true, hp);
      if (e) return Sys::fail(e);
      bool raw;
      uint32_t rdev;
      if (disk_node(hp, &raw, &rdev, nullptr)) return Sys::ok();
      int mode = static_cast<int>(n == B_access ? a[1] : a[2]) & 7;
      if ((mode & W_OK) && readonly_volume(hp) && !access(hp, F_OK)) return Sys::fail(d::EROFS_);
      return host(access(hp, mode));
    }
    case B_access_extended: {
      // (accessx_descriptor* entries, size, int* results, uid): descriptors {name offset,
      // flags, pad[2]} then the names; an offset of 0 reuses the previous name. Each
      // result is an errno. The extended rights (delete, append, ...) map onto W_OK.
      const uint8_t* base = gp<uint8_t>(a[0]);
      uint32_t first;
      memcpy(&first, base, 4);
      uint32_t count = first / 16;
      if (!count || first > a[1]) return Sys::fail(d::EINVAL_);
      const char* name = nullptr;
      for (uint32_t i = 0; i < count; ++i) {
        uint32_t off;
        int32_t flags;
        memcpy(&off, base + i * 16, 4);
        memcpy(&flags, base + i * 16 + 4, 4);
        if (off) name = reinterpret_cast<const char*>(base + off);
        int32_t res = d::EINVAL_;
        char hp[path::kMax];
        if (name && !(res = path::resolve(name, true, hp))) {
          int mode = 0;
          if (flags & ((1 << 9) | 4)) mode |= R_OK;
          if (flags & ((1 << 11) | 1)) mode |= X_OK;
          if (flags & (0x1ff400 | 2) & ~(1 << 11)) mode |= W_OK;
          if ((mode & W_OK) && readonly_volume(hp) && !access(hp, F_OK)) res = d::EROFS_;
          else res = access(hp, mode) == 0 ? 0 : d::err(errno);
        }
        if (a[2]) memcpy(gp<uint8_t>(a[2]) + i * 4, &res, 4);
      }
      return Sys::ok();
    }
    case B_freadlink: return descriptor_readlink(static_cast<int>(a[0]), a[1], a[2]);
    case B_readlink: case B_readlinkat: {
      char hp[path::kMax];
      int e = n == B_readlink ? path::resolve(gstr(a[0]), false, hp)
                              : at_path(static_cast<int64_t>(a[0]), a[1], false, hp);
      if (e) return Sys::fail(e);
      return n == B_readlink ? host(path::readlink(hp, gp<char>(a[1]), a[2]))
                             : host(path::readlink(hp, gp<char>(a[2]), a[3]));
    }
    case B_getdirentries64: return do_getdirentries64(a);
    case B_fcntl: case B_fcntl_nocancel: return do_fcntl(a);
    case B_ioctl: {
      Sys result;
      if (loader::macos_profile() && (fsevents::ioctl(static_cast<int>(a[0]), a[1], a[2], &result) ||
          audit_device::ioctl(static_cast<int>(a[0]), a[1], a[2], &result)))
        return result;
      if (macpty::control(int(a[0]), uint32_t(a[1]), a[2], &result)) return result;
      if (loader::macos_profile() && uint32_t(a[1]) == 0xc0407398u)
        return net_connection_info(int(a[0]), a[2]);
      if (loader::macos_profile() && uint32_t(a[1]) == mac_wifi::set) {
        mac_wifi::Request req;
        if (!a[2] || !vm::range_in_guest(a[2], sizeof req) ||
            copy_local(&req, gp<const void>(a[2]), sizeof req) != sizeof req)
          return Sys::fail(d::EFAULT_);
        unsigned scan_unit = 0;
        const int error = mac_wifi::set_query(req, mac_hardware::read(),
            [&](const char* name, unsigned& flags) { return mac_wifi::interface_flags(int(a[0]), name, flags); },
            scan_unit);
        if (error) return Sys::fail(d::err(error));
        if (scan_unit) net_wifi_scan_done(scan_unit);
        return Sys::ok();
      }
      if (loader::macos_profile() && uint32_t(a[1]) == mac_wifi::get) {
        mac_wifi::Request req;
        if (!a[2] || !vm::range_in_guest(a[2], sizeof req) ||
            copy_local(&req, gp<const void>(a[2]), sizeof req) != sizeof req)
          return Sys::fail(d::EFAULT_);
        auto copy = [](uint64_t addr, const void* src, size_t size) {
          return addr && vm::range_in_guest(addr, size) && copy_local(gp<void>(addr), src, size) == ssize_t(size);
        };
        const int error = mac_wifi::query(req, mac_hardware::read(),
            [&](const char* name, unsigned& flags) { return mac_wifi::interface_flags(int(a[0]), name, flags); },
            copy, g_exe_path);
        wifi_query_log(mac_wifi::get, req.name, error, req.type, req.length);
        if (error) return Sys::fail(d::err(error));
        if (mac_wifi::writes_request(req.type) && !copy(a[2], &req, sizeof req)) return Sys::fail(d::EFAULT_);
        return Sys::ok();
      }
      if (loader::macos_profile() && maclink::media_query(uint32_t(a[1]))) {
        maclink::MediaRequest req;
        if (!a[2] || !vm::range_in_guest(a[2], sizeof req) ||
            copy_local(&req, gp<const void>(a[2]), sizeof req) != sizeof req)
          return Sys::fail(d::EFAULT_);
        const bool copy_list = req.count > 0 && req.list;
        const int error = maclink::read_media(int(a[0]), req, mac_hardware::read());
        wifi_query_log(uint32_t(a[1]), req.name, error, error ? -1 : req.status);
        if (error) return Sys::fail(d::err(error));
        if (copy_list) {
          const uint64_t list = req.list;
          if (!vm::range_in_guest(list, sizeof req.current) ||
              copy_local(gp<void>(list), &req.current, sizeof req.current) != sizeof req.current)
            return Sys::fail(d::EFAULT_);
        }
        if (copy_local(gp<void>(a[2]), &req, sizeof req) != sizeof req) return Sys::fail(d::EFAULT_);
        return Sys::ok();
      }
      if (loader::macos_profile() && maclink::interface_query(uint32_t(a[1]))) {
        maclink::InterfaceRequest req;
        if (!a[2] || !vm::range_in_guest(a[2], sizeof req) ||
            copy_local(&req, gp<const void>(a[2]), sizeof req) != sizeof req)
          return Sys::fail(d::EFAULT_);
        const int error = maclink::read_interface(int(a[0]), uint32_t(a[1]), req, mac_hardware::read());
        if (uint32_t(a[1]) == maclink::kType || uint32_t(a[1]) == maclink::kFunctionalType)
          wifi_query_log(uint32_t(a[1]), req.name, error, error ? -1 :
                         req.data[uint32_t(a[1]) == maclink::kType ? 8 : 0]);
        if (error) return Sys::fail(d::err(error));
        if (copy_local(gp<void>(a[2]), &req, sizeof req) != sizeof req) return Sys::fail(d::EFAULT_);
        return Sys::ok();
      }
      if (loader::macos_profile() && maclink::interface_in6_query(uint32_t(a[1]))) {
        const uint32_t op = uint32_t(a[1]);
        const size_t req_len = (op >> 16) & 0x1fff;
        if (!a[2] || req_len < 16 || !vm::range_in_guest(a[2], req_len))
          return Sys::fail(d::EFAULT_);
        char name[16]{};
        if (copy_local(name, gp<const void>(a[2]), sizeof name) != sizeof name)
          return Sys::fail(d::EFAULT_);
        if (!name[0] || !memchr(name, 0, sizeof name)) return Sys::fail(d::EINVAL_);
        struct ifreq native{};
        const char* host_name = !strcmp(name, "lo0") ? "lo" : name;
        memcpy(native.ifr_name, host_name, strlen(host_name) + 1);
        if (ioctl(int(a[0]), SIOCGIFMTU, &native) < 0) return Sys::fail(d::err(errno));
        if (op == maclink::kAFlagIn6) {
          const int32_t zero = 0;
          if (copy_local(gp<void>(a[2] + 16), &zero, sizeof zero) != sizeof zero)
            return Sys::fail(d::EFAULT_);
        } else if (op == maclink::kInfoIn6) {
          struct NdInfo {
            uint32_t link_mtu, max_mtu, base_reachable, reachable, retrans, flags;
            int32_t recalc;
            uint8_t hop_limit, received_ra, collisions, pad;
          };
          static_assert(sizeof(NdInfo) == 32);
          const uint32_t mtu = native.ifr_mtu > 0 ? uint32_t(native.ifr_mtu) : 1500u;
          const NdInfo info{mtu, mtu, 30000, 30000, 1000, 1, 0, 64, 0, 0, 0};
          if (copy_local(gp<void>(a[2] + 16), &info, sizeof info) != sizeof info)
            return Sys::fail(d::EFAULT_);
        }
        return Sys::ok();
      }
      // Darwin FIODTYPE is a device class enum, not st_mode. dd asks
      // both its input and output descriptors before the first transfer.
      if (loader::macos_profile() && uint32_t(a[1]) == 0x4004667au) {
        const int fd = static_cast<int>(a[0]);
        struct stat st;
        if (fstat(fd, &st) < 0) return Sys::fail(d::err(errno));
        int32_t type;
        char tty[path::kMax];
        if (macpty::get_path(fd, tty) || (S_ISCHR(st.st_mode) && isatty(fd))) type = 3; // D_TTY
        else if (S_ISBLK(st.st_mode) || (S_ISREG(st.st_mode) && fd_is_disk(fd, &st))) type = 2; // D_DISK
        else if (S_ISCHR(st.st_mode)) type = 0; // e.g. zero and null
        else return Sys::fail(d::ENOTTY_);
        if (!vm::range_in_guest(a[2], sizeof type)) return Sys::fail(d::EFAULT_);
        if (copy_local(gp<void>(a[2]), &type, sizeof type) != sizeof type) return Sys::fail(d::EFAULT_);
        return Sys::ok();
      }
      // isatty(): TIOCGETA. Answer "not a tty" except for real terminals.
      if (static_cast<uint32_t>(a[1]) == 0x40487413u)
        return isatty(static_cast<int>(a[0])) ? Sys::ok() : Sys::fail(d::ENOTTY_);
      if (static_cast<uint32_t>(a[1]) == 0x40087468u) {  // TIOCGWINSZ
        return host(ioctl(static_cast<int>(a[0]), 0x5413, gp<void>(a[2])));
      }
      switch (static_cast<uint32_t>(a[1])) {
        case 0x800c6502u:  // SIOCSKEVFILT: the kernel event socket's filter
        case 0x400c6503u:  // SIOCGKEVFILT
          return net_event_filter(int(a[0]), a[2], uint32_t(a[1]) == 0x400c6503u);
        case 0xc0644e03u: {  // CTLIOCGINFO (struct ctl_info: id, name[96])
          if (!a[2] || !vm::range_in_guest(a[2], 100)) return Sys::fail(d::EFAULT_);
          // The desktop has no source-address selection control provider.
          // A connected but unread socket would never answer the query.
          if (loader::macos_profile() &&
              !memcmp(gp<char>(a[2]+4), "com.apple.netsrc", sizeof("com.apple.netsrc")))
            return Sys::fail(d::ENOENT_);
          uint32_t id = 1;
          memcpy(gp<void>(a[2]), &id, 4);
          return Sys::ok();
        }
        case 0x8004667eu: {  // FIONBIO
          int fd = static_cast<int>(a[0]), on = 0;
          memcpy(&on, gp<void>(a[2]), 4);
          int fl = fcntl(fd, F_GETFL);
          if (fl < 0) return Sys::fail(d::err(errno));
          return host(kevent::set_status_flags(fd, on ? fl | O_NONBLOCK : fl & ~O_NONBLOCK));
        }
        case 0x4004667fu:  // FIONREAD
          return host(ioctl(static_cast<int>(a[0]), 0x541B, gp<void>(a[2])));
        case 0x20006601u:  // FIOCLEX
          return host(macpipe::set_flags(static_cast<int>(a[0]), FD_CLOEXEC));
        case 0x20006602u:  // FIONCLEX
          return host(macpipe::set_flags(static_cast<int>(a[0]), 0));
        case 0x40046501u:  // SIOCGKEVID: the id of the last event
          return net_event_id(int(a[0]), a[2]);
      }
      if (struct stat img; (static_cast<uint32_t>(a[1]) & 0xff00) == ('d' << 8) &&
                           fd_is_disk(static_cast<int>(a[0]), &img)) {
        const bool setup = setup_disk::is_image(img);
        const uint32_t kBlock = setup ? setup_disk::block_size() : 4096;
        if (!kBlock) return Sys::fail(d::ENXIO_);
        if (setup && static_cast<uint32_t>(a[1]) == 0x20006415u) {  // DKIOCEJECT
          const int error = setup_disk::eject();
          return error ? Sys::fail(d::err(error)) : Sys::ok();
        }
        switch (static_cast<uint32_t>(a[1])) {
          case 0x40046418u:  // DKIOCGETBLOCKSIZE
          case 0x4004644du:  // DKIOCGETPHYSICALBLOCKSIZE
            memcpy(gp<void>(a[2]), &kBlock, 4);
            return Sys::ok();
          case 0x40086419u: {  // DKIOCGETBLOCKCOUNT
            uint64_t count = static_cast<uint64_t>(img.st_size) / kBlock;
            memcpy(gp<void>(a[2]), &count, 8);
            return Sys::ok();
          }
          case 0x20006416u:  // DKIOCSYNCHRONIZECACHE
            return host(fsync(static_cast<int>(a[0])));
          case 0x4004644cu: {  // DKIOCGETFEATURES: DK_FEATURE_UNMAP
            uint32_t features = 0x10;
            memcpy(gp<void>(a[2]), &features, 4);
            return Sys::ok();
          }
          case 0x4004644fu: {  // DKIOCISSOLIDSTATE
            uint32_t yes = 1;
            memcpy(gp<void>(a[2]), &yes, 4);
            return Sys::ok();
          }
          case 0x8010641fu: {  // DKIOCUNMAP(dk_unmap_t: extents*, count): the blocks read as zeros
            uint64_t extents;
            uint32_t count;
            memcpy(&extents, gp<void>(a[2]), 8);
            memcpy(&count, gp<uint8_t>(a[2]) + 8, 4);
            for (uint32_t k = 0; k < count; ++k) {
              uint64_t ext[2];  // offset, length
              memcpy(ext, gp<uint8_t>(extents) + 16ull * k, 16);
              if (fallocate(static_cast<int>(a[0]), FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                            static_cast<off_t>(ext[0]), static_cast<off_t>(ext[1])) != 0)
                return Sys::fail(d::err(errno));
            }
            return Sys::ok();
          }
        }
      }
      ILOG(kMissing, "ioctl %#llx", (unsigned long long)a[1]);
      return Sys::fail(d::ENOTTY_);
    }

    case B_mmap: return do_mmap(a);
    case B_munmap: {
      uint64_t addr = a[0], len = vm::round_up(a[1]);
      if ((addr & (vm::kPage - 1)) || !vm::range_in_guest(addr, len)) return Sys::fail(d::EINVAL_);
      vm::release(addr, len);
      return Sys::ok();
    }
    case B_mprotect: {
      if (loader::macos_profile()) {
        const int kr = vm::mach_protect(a[0], a[1], false, linux_prot(a[2]));
        if (!kr) return Sys::ok();
        return Sys::fail(kr == 2 ? d::EACCES_ : d::EINVAL_);
      }
      uint64_t addr = vm::round_down(a[0]), len = vm::round_up(a[0] + a[1] - addr);
      if (!vm::range_in_guest(addr, len)) return Sys::fail(d::EINVAL_);
      int prot = linux_prot(a[2]);
#if defined(__OHOS__)
      if ((prot & PROT_WRITE) && loader::shared_cache_text(addr, len))
        return Sys::fail(d::EACCES_);
      if (prot & (PROT_READ | PROT_WRITE)) {
        if (!loader::prepare_lazy_ro_protect(addr, len, (prot & PROT_WRITE) != 0))
          return Sys::fail(d::EACCES_);
      }
#endif
      if (prot & PROT_WRITE) vm::note_ro_cache_write(addr, len);
      if (prot == PROT_READ && loader::arm64_application()) loader::bind_cfstrings(addr, len);
      return host(memobj::apply_protection(addr, len, prot));
    }
    case B_mincore: {
      // mincore(addr, len, vec): a byte per (16 KiB) page: MINCORE_INCORE (1) when the page
      // is in memory (any of the host's pages in it: touching one faults the guest's page). As XNU: any range inside the user address space succeeds, and pages
      // nothing is mapped at report 0; only a range outside it is EINVAL. (libsqlite3
      // checks callers' function pointers this way before it calls them.)
      uint64_t addr = a[0];
      if (loader::macos_profile() && !a[1]) return Sys::ok();
#if defined(__aarch64__)
      // A native arm64e caller may pass a function pointer to this query.
      // Obtain its virtual address only for the read-only residency lookup.
      if (loader::macos_profile() && isa_compat::uses_native_pauth() && !vm::in_guest(addr))
        asm(".arch_extension pauth\nxpaci %0" : "+r"(addr));
#endif
      if (!vm::range_in_guest(addr, a[1])) return Sys::fail(d::EINVAL_);
      const uint64_t lo = vm::round_down(addr), hi = vm::round_up(addr + a[1]);
      if (!vm::range_in_guest(lo, hi - lo)) return Sys::fail(d::EINVAL_);
      uint64_t pages = (hi - lo) / vm::kPage;
      if (!vm::range_in_guest(a[2], pages)) return Sys::fail(d::EFAULT_);
      long host_page = sysconf(_SC_PAGESIZE);
      uint64_t per = vm::kPage / static_cast<uint64_t>(host_page);  // host pages in a guest page
      for (uint64_t i = 0; i < pages; ++i) {
        unsigned char hv[16] = {};
        bool in = false;
        if (per <= sizeof hv && ::mincore(reinterpret_cast<void*>(lo + i * vm::kPage), vm::kPage, hv) == 0)
          for (uint64_t k = 0; k < per; ++k) in |= hv[k] & 1;
        *gp<uint8_t>(a[2] + i) = in ? 1 : 0;
      }
      return Sys::ok();
    }
    case B_madvise: {
      // MADV_ZERO (11): exactly [addr, addr+len) reads as zeroes afterwards (xzm relies
      // on it). Verify entire range before discarding or writing; refuse holes, read-only,
      // executable, file-backed, shared or CoW-backed ranges.
      if (a[2] == 11 && a[1]) {
        if (a[1] > UINT64_MAX - a[0] || !vm::range_in_guest(a[0], a[1]))
          return Sys::fail(d::EINVAL_);
        const int zr = vm::zero_range(a[0], a[1]);
        if (zr == 1 /* InvalidAddress */ || zr == 4 /* InvalidArgument */)
          return Sys::fail(d::EINVAL_);
        if (zr == 2 /* ProtectionFailure */)
          return Sys::fail(d::EFAULT_);
      }
      // MADV_FREE (5), MADV_FREE_REUSABLE (7): the contents are not needed any more (how
      // malloc gives freed pages back). Discard tracked private anonymous pages immediately
      // on OHOS via MADV_DONTNEED, avoiding MADV_FREE failure / unbounded heap retention.
      if ((a[2] == 5 || a[2] == 7) && a[1] && vm::range_in_guest(a[0], a[1])) {
#ifndef NDEBUG
        const long granule = sysconf(_SC_PAGESIZE);
        if (granule >= 4096 && !(granule & (granule - 1))) {
          const uint64_t mask = static_cast<uint64_t>(granule) - 1;
          const uint64_t plo = (a[0] + mask) & ~mask, phi = (a[0] + a[1]) & ~mask;
          const uint64_t bytes = phi > plo ? phi - plo : 0;
          if (reuse::enabled && a[2] == 7 && bytes >= vm::kPage && bytes <= 1024 * 1024 &&
              loader::macos_profile()) {
            auto* start = reinterpret_cast<void*>(plo);
            static std::atomic<unsigned> calls[2]{};
            const unsigned n = calls[bytes >= 65536].fetch_add(1, std::memory_order_relaxed) + 1;
            const bool sample = n && !(n & (n - 1)) && (n == 1 || n >= 64);
            timespec t0{};
            if (sample) clock_gettime(CLOCK_MONOTONIC, &t0);
            auto resident = [&]() -> int {
              unsigned char pages[256];
              if (::mincore(start, bytes, pages)) return -1;
              int total = 0;
              for (size_t i = 0; i < bytes / granule; ++i) total += pages[i] & 1;
              return total;
            };
            int before = -1, after = -1, error = 0;
            bool owned = false;
            const bool dropped = reuse::discard(plo, bytes, [&]() {
              owned = true;
              if (sample) before = resident();
              if (madvise(start, bytes, MADV_DONTNEED)) { error = errno; return false; }
              if (sample) after = resident();
              return true;
            });
            if (sample) {
              timespec t1{};
              clock_gettime(CLOCK_MONOTONIC, &t1);
              const auto us = (t1.tv_sec - t0.tv_sec) * 1000000LL + (t1.tv_nsec - t0.tv_nsec) / 1000;
              logf("macOS tracked reusable pid=%d call=%u pages=%zu owned=%d dropped=%d err=%d before=%d after=%d us=%lld",
                   getpid(), n, static_cast<size_t>(bytes / granule), owned, dropped, error, before, after, us);
            }
            if (dropped) return Sys::ok();
          }
        }
#endif
        vm::discard_reusable(a[0], a[1]);
      }
      return Sys::ok();
    }
    case B_minherit: return Sys::ok();
    case B_mlock: case B_munlock: return Sys::ok();
    case B_msync: case B_msync_nocancel: {
      // Darwin MS_SYNC is 0x10. Passing that value through would change
      // the requested semantics on Linux, where MS_SYNC is 0x04.
      int flags = MS_SYNC;
      if (loader::macos_profile()) {
        if ((a[2] & 0x11) == 0x11) return Sys::fail(d::EINVAL_);
        if (a[2] & 1) flags = MS_ASYNC;
        if (a[2] & 2) flags |= MS_INVALIDATE;
      }
      if (!vm::range_in_guest(a[0], a[1])) return Sys::fail(d::ENOMEM_);
      return host(msync(reinterpret_cast<void*>(a[0]), a[1], flags));
    }

    case B_getpid: return Sys::ok(static_cast<uint64_t>(proc::self_pid()));
    case B_identitysvc: return proc::identity_service(static_cast<uint32_t>(a[0]));
    case B_getppid: return proc::getppid();
    case B_posix_spawn: return proc::posix_spawn(c, a);
    case B_execve: return proc::execve(c, a);
    case B_fork: return proc::fork();
    case B_wait4: case B_wait4_nocancel: return proc::wait4(c, a);
    case B_waitid: case B_waitid_nocancel:
      return loader::macos_profile() ? proc::wait_id(a) : Sys::fail(d::ENOSYS_);
    case B_pid_suspend: return proc::suspend_resume(static_cast<int32_t>(a[0]), true);
    case B_pid_resume: return proc::suspend_resume(static_cast<int32_t>(a[0]), false);
    case B_getuid: return Sys::ok(proc::cred().ruid);
    case B_geteuid: return Sys::ok(proc::cred().euid);
    case B_getgid: return Sys::ok(proc::cred().rgid);
    case B_getegid: return Sys::ok(proc::cred().egid);
    case B_issetugid: return Sys::ok(0);
    case B_thread_selfid: return Sys::ok(static_cast<uint64_t>(gettid()));
    case B_getentropy: return getrandom(gp<void>(a[0]), a[1], 0) < 0 ? Sys::fail(d::EIO_) : Sys::ok();
    case B_gettimeofday: {
      struct timeval tv;
      gettimeofday(&tv, nullptr);
      if (a[0]) {
        int64_t v[2] = {tv.tv_sec, tv.tv_usec};
        memcpy(gp<uint8_t>(a[0]), v, 16);
      }
      if (a[2]) {
        const uint64_t t = commpage::absolute_time();
        memcpy(gp<uint8_t>(a[2]), &t, 8);
      }
      return Sys::ok(0, 0);
    }
    case B_getrlimit: case B_setrlimit: {
      int r = rlimit_resource(a[0]);
      if (r < 0) return Sys::fail(d::EINVAL_);
      struct rlimit rl;
      // Keep the host's RLIMIT_NOFILE intact: ikernel places internal descriptors (log,
      // inert control sockets, fileports) at high numbers (>= 900, 2000+), and lowering
      // the hard limit in an unprivileged process would permanently break them.
      static std::atomic<uint64_t> g_nofile_cur{~0ull}, g_nofile_max{~0ull};
      if (n == B_setrlimit) {
        memcpy(&rl, gp<uint8_t>(a[1]), 16);
        if (r == RLIMIT_NOFILE) {
          g_nofile_cur.store(rl.rlim_cur, std::memory_order_relaxed);
          g_nofile_max.store(rl.rlim_max, std::memory_order_relaxed);
          return Sys::ok();
        }
        setrlimit(r, &rl);  // best effort
        return Sys::ok();
      }
      if (r == RLIMIT_NOFILE) {
        uint64_t cur = g_nofile_cur.load(std::memory_order_relaxed);
        if (cur != ~0ull) {
          rl.rlim_cur = cur;
          rl.rlim_max = g_nofile_max.load(std::memory_order_relaxed);
          memcpy(gp<uint8_t>(a[1]), &rl, 16);
          return Sys::ok();
        }
      }
      if (getrlimit(r, &rl) != 0) return Sys::fail(d::err(errno));
      memcpy(gp<uint8_t>(a[1]), &rl, 16);
      return Sys::ok();
    }
    case B_getitimer: case B_setitimer: {
      if (!loader::macos_profile() || !c.th) return Sys::fail(d::ENOSYS_);
      const bool set=n==B_setitimer;
      if (uint32_t(a[0])>=3) return Sys::fail(d::EINVAL_);
      if (!set && !a[1]) return Sys::fail(d::EFAULT_);
      const int e=mac_signal::interval_timer(*c.th,uint32_t(a[0]),set ? a[1] : 0,set ? a[2] : a[1]);
      return e ? Sys::fail(e) : Sys::ok();
    }
    case B_sigsuspend: case B_sigsuspend_nocancel: {
      if (loader::macos_profile() && c.th)
        return Sys::fail(mac_signal::suspend(*c.th,uint32_t(a[0]),n==B_sigsuspend));
      // Other profiles keep the parked dispatch_main path.
      static uint32_t never = 0;
      while (true) syscall(SYS_futex, &never, FUTEX_WAIT_PRIVATE, 0, nullptr, nullptr, 0);
    }
    case B_sigaction: case B_sigprocmask: case B_sigaltstack: case B___pthread_sigmask:
      if (loader::macos_profile() && c.th) {
        auto& state=c.th->signals;
        const int error=n==B_sigaction ? mac_signal::action(a[0],a[1],a[2],discard_directed_signals) :
                        n==B_sigaltstack ? mac_signal::altstack(state,a[0],a[1]) :
                        mac_signal::mask(state,a[0],a[1],a[2]);
        return error ? Sys::fail(error) : Sys::ok();
      }
      if (n == B_sigaction && a[2]) memset(gp<uint8_t>(a[2]), 0, 16);
      if ((n == B_sigprocmask || n == B___pthread_sigmask) && a[2]) memset(gp<uint8_t>(a[2]), 0, 4);
      return Sys::ok();
    case B___sigwait: case B___sigwait_nocancel: {
      if (!loader::macos_profile() || !c.th) return Sys::ok();
      const int e=mac_signal::sigwait(*c.th,a[0],a[1],n==B___sigwait);
      return e ? Sys::fail(e) : Sys::ok();
    }
    case B_ptrace:
      if (loader::macos_profile() && a[0] == 31 /* Darwin PT_DENY_ATTACH */)
        return proc::deny_debug_attach();
      return Sys::fail(d::ENOSYS_);
    case B_kill: return proc::kill(c, a);
    case B___pthread_markcancel:
      return thread_mark_cancel(static_cast<uint32_t>(a[0])) ? Sys::ok() : Sys::fail(d::ESRCH_);
    case B___disable_threadsignal:
      mac_cancel::action(c.th, 2); // never cancel the cleanup handlers a second time
      return Sys::ok();
    case B___pthread_canceled:
      return mac_cancel::action(c.th, static_cast<int32_t>(a[0])) ? Sys::ok() : Sys::fail(d::EINVAL_);
    case B___pthread_kill:
      // A joinable pthread can outlive the kernel thread it represents.
      if (static_cast<int>(a[1]) == 0)
        return thread_port_live(static_cast<uint32_t>(a[0])) ? Sys::ok() : Sys::fail(d::ESRCH_);
      if (loader::macos_profile()) {
        const int e=thread_post_signal(uint32_t(a[0]),uint32_t(a[1]));
        return e ? Sys::fail(e) : Sys::ok();
      }
      ILOG(kMissing, "%s(%llu, %llu)", bsd_name(n), (unsigned long long)a[0], (unsigned long long)a[1]);
      return Sys::ok();

    case B_shared_region_check_np:
      // -1 (DYLD_VM_END_MWL): dyld is done with map_with_linking_np.
      if (a[0] == ~0ull) return Sys::ok();
      if (!vm::range_in_guest(a[0], 8)) return Sys::fail(d::EFAULT_);
      memcpy(gp<uint8_t>(a[0]), &loader::g_cache.base, 8);
      return Sys::ok();
    case B_csops: case B_csops_audittoken: return csops(a, n == B_csops_audittoken);
    case B___mac_syscall: {
      const char* policy = gstr(a[0]);
      uint32_t call = static_cast<uint32_t>(a[1]);
      if (loader::macos_profile() && policy && strcmp(policy, "Quarantine") == 0) {
        if (call == 80 || call == 82) return quarantine_file(call, a[2]);
        if (call == 84 || call == 87) return quarantine_self(call, a[2]);
        if (call == 180 || call == 181 || call == 185) return responsibility(call, a[2]);
      }
      if (policy && strcmp(policy, "AMFI") == 0 && call == 90) {
        // amfi_check_dyld_policy_self: allow everything (paths, interposing, printing).
        struct { uint64_t in; uint64_t out_ptr; } args;
        memcpy(&args, gp<uint8_t>(a[2]), 16);
        uint64_t out = 0x3FF;
        if (args.out_ptr) memcpy(gp<uint8_t>(args.out_ptr), &out, 8);
        return Sys::ok();
      }
      if (policy && strcmp(policy, "AMFI") == 0 && call == 102) {
        // amfi_launch_constraint_matches_process(audit token, lwcr, size, result): every
        // process satisfies every constraint. The result (0x404 bytes) starts with the code,
        // 0 for a match.
        uint64_t result;
        memcpy(&result, gp<uint8_t>(a[2]) + 0x30, 8);
        if (!vm::range_in_guest(result, 4)) return Sys::fail(d::EFAULT_);
        memset(gp<uint8_t>(result), 0, 4);
        return Sys::ok();
      }
      if (loader::macos_profile() && policy && !strcmp(policy, "Sandbox") &&
          call >= 5 && call <= 7 && getenv("MINE_TEST_VIRTUAL_DISPLAY")) {
        const int e = proc::container_extension(call, a[2]);
        if (e != d::ENOTSUP_)
          ILOG(kLoad, "macOS fs lease pid %d op %u result %d", proc::self_pid(), call, e);
        return e ? Sys::fail(e) : Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 4) {
        // sandbox_container_path_for_pid / _for_audit_token: {pid, pidversion, buffer, size,
        // is_audit_token}. Real XNU returns ENOTSUP when the process has no container, and
        // writes the container path + returns 0 when it does.
        uint64_t args[4];
        if (!vm::range_in_guest(a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        memcpy(args, gp<uint8_t>(a[2]), sizeof args);
        if (args[3] && !vm::range_in_guest(args[2], args[3])) return Sys::fail(d::EFAULT_);
        char cpath[512];
        if (!proc::container_of_pid(static_cast<int32_t>(args[0]), cpath, sizeof cpath))
          return Sys::fail(d::ENOTSUP_);
        size_t need = strlen(cpath) + 1;
        if (args[3] < need) return Sys::fail(d::ENOMEM_);
        memcpy(gp<char>(args[2]), cpath, need);
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 0x42) {
        // sandbox_set_container_path_for_audit_token: {pid, pidversion, path_ptr}.
        uint64_t args[3];
        if (!vm::range_in_guest(a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        memcpy(args, gp<uint8_t>(a[2]), sizeof args);
        if (args[2] && vm::range_in_guest(args[2], 1))
          proc::set_container(static_cast<int32_t>(args[0]), gstr(args[2]));
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && (call == 0 || call == 1 || call == 0x1e)) {
        // sandbox_apply_bytecode, sandbox_init_with_parameters, sandbox_init_from_pid: the
        // process enters a sandbox. The profile is not evaluated (nothing is denied).
        proc::set_sandboxed();
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 2) {
        // sandbox_check: {result*, pid, operation, type, ...}. The answer goes to result
        // (the caller presets 0): nonzero for "denied", or, with no operation, for "is
        // sandboxed".
        uint64_t args[3];
        if (!vm::range_in_guest(a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        memcpy(args, gp<uint8_t>(a[2]), sizeof args);
        if (!vm::range_in_guest(args[0], 8)) return Sys::fail(d::EFAULT_);
        uint64_t result = !args[2] && proc::sandboxed(static_cast<int32_t>(args[1]));
        if (loader::macos_profile() && args[2]) {
          char operation[sizeof("file-write-data")];
          const bool readable = vm::range_in_guest(args[2], sizeof(operation)) &&
              copy_local(operation, gp<const void>(args[2]), sizeof(operation)) == sizeof(operation);
          uint64_t filter[3];
          // rootless_check_trusted_fd asks whether its open file can be written.
          // Use the same mount decision as open/access. Only classify existing,
          // resolved files. A descriptor must still identify the same inode.
          if (readable && memcmp(operation, "file-write-data", sizeof(operation)) == 0 &&
              vm::range_in_guest(a[2], 6 * sizeof(uint64_t)) &&
              copy_local(filter, gp<const void>(a[2] + 3 * sizeof(uint64_t)), sizeof(filter)) == sizeof(filter) &&
              filter[2] == 0x20000005) {
            if (filter[0] == 0xf0 && filter[1] <= INT32_MAX) {
              int fd = static_cast<int>(filter[1]);
              if (const char* job_path = system_jobs::guest_path(fd)) {
                result = 1;
                ILOG(kLoad, "macOS system job write denied: %s", job_path);
              } else {
                result = readonly_file(fd);
              }
            } else if (filter[0] == 1 && vm::range_in_guest(filter[1], path::kMax)) {
              char guest[path::kMax], host_path[path::kMax];
              const auto length = copy_local(guest, gp<const void>(filter[1]), sizeof guest);
              if (length > 0 && memchr(guest, 0, static_cast<size_t>(length)) &&
                  path::resolve(guest, true, host_path) == 0)
                result = path::protected_resource(host_path) || readonly_file(host_path);
            }
          }
        }
        if (args[2]) {
          // sandbox_query_approval_policy_for_path sets bit 28 in args[5], with output
          // buffer in args[8] and in/out length pointer in args[9]. Report no approval
          // category (*len = 0) so libsystem_sandbox returns NULL instead of strdup("")
          // (which makes QuickLookSupport deny Finder thumbnails/previews).
          constexpr uint64_t kSandboxCheckApprovalPolicyFlag = 1ull << 28;
          constexpr uint64_t kMaxApprovalBuf = 64ull << 10;
          uint64_t ext[5] = {};  // args[5..9]: {flags, ..., approval_buf, &approval_len}
          if (vm::range_in_guest(a[2] + 5 * sizeof(uint64_t), sizeof ext) &&
              copy_local(ext, gp<const void>(a[2] + 5 * sizeof(uint64_t)), sizeof ext) == sizeof ext &&
              (ext[0] & kSandboxCheckApprovalPolicyFlag) != 0 && ext[3] && ext[4] &&
              vm::range_in_guest(ext[4], sizeof(uint64_t))) {
            uint64_t cap = 0;
            if (copy_local(&cap, gp<const void>(ext[4]), sizeof cap) == sizeof cap &&
                cap >= 1 && cap <= kMaxApprovalBuf && vm::range_in_guest(ext[3], cap)) {
              uint8_t nul = 0;
              uint64_t zero = 0;
              if (copy_local(gp<void>(ext[3]), &nul, sizeof nul) != sizeof nul ||
                  copy_local(gp<void>(ext[4]), &zero, sizeof zero) != sizeof zero)
                return Sys::fail(d::EFAULT_);
            }
          }
        }
        memcpy(gp<uint8_t>(args[0]), &result, 8);
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0 && call == 0x105) {
        // rootless_set_storage_class: {int64_t fd, const char* storage_class}. Writes the
        // com.apple.rootless extended attribute checked by rootless_check_datavault_flag.
        uint64_t args[2];
        if (!vm::range_in_guest(a[2], sizeof args)) return Sys::fail(d::EFAULT_);
        memcpy(args, gp<uint8_t>(a[2]), sizeof args);
        int fd = static_cast<int>(args[0]);
        if (!args[1]) return Sys::fail(d::EINVAL_);
        const char* sc = gstr(args[1]);
        int r = fsetxattr(fd, "user.com.apple.rootless", sc, strlen(sc), 0);
        if (r < 0 && errno != ENOTSUP && errno != EOPNOTSUPP) return Sys::fail(d::err(errno));
        return Sys::ok();
      }
      if (policy && strcmp(policy, "Sandbox") == 0) return Sys::ok();
      ILOG(kMissing, "__mac_syscall %s %u", policy ? policy : "?", call);
      return Sys::fail(d::ENOSYS_);
    }
    case B_sysctl: return sysctl(c, a);
    case B_sysctlbyname: return sysctlbyname(c, a);
    case B_bsdthread_register: {
      threads::g_reg.thread_start = a[0];
      threads::g_reg.wqthread = a[1];
      threads::g_reg.pthread_size = a[2];
      if (a[3] && a[4] >= 56) {
        uint8_t* data = gp<uint8_t>(a[3]);
        memcpy(&threads::g_reg.tsd_offset, data + 24, 4);
        memcpy(&threads::g_reg.mach_thread_self_offset, data + 32, 4);
        // exec derives the main class from the actual GUI spawn request.
        const bool app=c.th && (mac_qos::read(*c.th)&qos_nice::kStateQosMask)==qos_nice::kQosUserInteractive;
        uint64_t main_qos = qos_nice::main_priority(app), hint = 0x16f000000ull;
        memcpy(data + 16, &main_qos, 8);
        memcpy(data + 40, &hint, 8);   // stack_addr_hint
        uint32_t policy = 0x100 | 0;   // ulock-based mutexes, first-fit
        memcpy(data + 48, &policy, 4);
      }
      threads::registered();
      // FINEPRIO | BSDTHREADCTL | SETSELF | QOS_MAINTENANCE | DISPATCHFUNC | KEVENT |
      // QOS_DEFAULT (no WORKLOOP: libdispatch then delivers events with kevent threads)
      return Sys::ok(0x400000DF);  // + WORKLOOP
    }
    case B_kqueue: return kevent::kqueue_create();
    case B_guarded_kqueue_np: return kevent::kqueue_create();  // (guard*, guardflags)
    case B_kevent: return kevent::kevent(c, 363, a);
    case B_kevent64: return kevent::kevent(c, 369, a);
    case B_kevent_qos: return kevent::kevent(c, 374, a);
    case B_kevent_id: return kevent::kevent(c, 375, a);
    case B_kqueue_workloop_ctl: return kevent::workloop_ctl(a);
    case B_bsdthread_create: return threads::bsdthread_create(c, a);
    case B_bsdthread_terminate: return threads::bsdthread_terminate(c, a);
    case B_workq_open: return Sys::ok();
    case B_workq_kernreturn: return threads::workq_kernreturn(c, a);
    case B_bsdthread_ctl:
      return loader::macos_profile() ? mac_qos::control(c.th,a,ipc::set_self_voucher) : Sys::ok();
    case B___semwait_signal: case B___semwait_signal_nocancel: {
      // (cond_sem, mutex_sem, timeout, relative, tv_sec, tv_nsec): nanosleep and the
      // legacy condition variables.
      uint32_t cond = static_cast<uint32_t>(a[0]), mutex = static_cast<uint32_t>(a[1]);
      if (mutex) ipc::semaphore_signal(mutex, false);
      int64_t ns = -1;
      if (a[2]) {
        int64_t sec = static_cast<int64_t>(a[4]), nsec = static_cast<int64_t>(a[5]);
        if (sec < 0) sec = 0;
        if (nsec < 0) nsec = 0;
        if (sec > INT64_MAX / 1000000000ll - 1) ns = INT64_MAX;
        else {
          int64_t s = sec * 1000000000ll;
          ns = nsec > INT64_MAX - s ? INT64_MAX : s + nsec;
        }
      }
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
      if (ns>=1000000000ll) ipc::watch_service_sleep();
#endif
      if (cond) {
        mac_cancel::Point point(n == B___semwait_signal ? c.th : nullptr, mac_cancel::condition);
        uint64_t kr = ipc::semaphore_wait(cond, ns, c.th);
        if (kr == 14) return Sys::fail(d::EINTR_);
        if (kr == 49) return Sys::fail(d::ETIMEDOUT_);
        return kr ? Sys::fail(d::EINVAL_) : Sys::ok();
      }
      if (ns > 0) {
        if (n == B___semwait_signal && c.th)
          return Sys::fail(mac_cancel::interrupted_sleep(*c.th, ns) ? d::EINTR_ : d::ETIMEDOUT_);
        struct timespec ts = {static_cast<time_t>(ns / 1000000000), static_cast<long>(ns % 1000000000)};
        if (nanosleep(&ts, nullptr) < 0 && errno == EINTR) return Sys::fail(d::EINTR_);
      }
      return Sys::fail(d::ETIMEDOUT_);
    }
    case B_gettid: {
      // gettid(uid*, gid*): per-thread credentials; none set
      if (a[0]) { int32_t m = -1; memcpy(gp<uint8_t>(a[0]), &m, 4); }
      if (a[1]) { int32_t m = -1; memcpy(gp<uint8_t>(a[1]), &m, 4); }
      return Sys::fail(d::ESRCH_);
    }
    case B_psynch_mutexwait: return psynch_mutexwait(a[0]);
    case B_psynch_mutexdrop: return psynch_mutexdrop(a[0]);
    case B_psynch_cvwait: return psynch_cvwait(a);
    case B_psynch_cvsignal: return psynch_cvwake(a[0], a[3] != 0);  // to a given thread: wake all
    case B_psynch_cvbroad: return psynch_cvwake(a[0], true);
    case B_psynch_cvclrprepost: return Sys::ok(0);
    case B_psynch_rw_rdlock: return psynch_rw_lock(0, a);
    case B_psynch_rw_wrlock: return psynch_rw_lock(1, a);
    case B_psynch_rw_unlock: return psynch_rw_unlock(a);
    case B_ulock_wait: return do_ulock_wait(static_cast<uint32_t>(a[0]), a[1], a[2], a[3] * 1000);
    case B_ulock_wait2: return do_ulock_wait(static_cast<uint32_t>(a[0]), a[1], a[2], a[3]);
    case B_ulock_wake: return do_ulock_wake(static_cast<uint32_t>(a[0]), a[1]);
    case B_kdebug_trace64: case B_kdebug_trace: case B_kdebug_trace_string: return Sys::ok();
    case B_kdebug_typefilter: return Sys::fail(d::EINVAL_);
    case B_terminate_with_payload: case B_abort_with_payload: {
      // abort_with_payload(reason_namespace, reason_code, payload, size, reason_string, flags)
      uint64_t str = n == B_abort_with_payload ? a[4] : a[5];
      if (n == B_terminate_with_payload && static_cast<int32_t>(a[0]) != proc::self_pid()) {
        // terminate_with_payload(pid, namespace, code, payload, size, reason_string, flags):
        // another process (RunningBoard ending an app or extension): SIGKILL with a reason.
        ILOG(kMissing, "terminate_with_payload: pid %d ends pid %d: %s", proc::self_pid(),
             static_cast<int32_t>(a[0]), str ? gstr(str) : "");
        const uint64_t k[3] = {a[0], 9, 0};
        return proc::kill(c, k);
      }
      logf("ikernel: %s (pid %d %s) namespace %llu code %#llx: %s", bsd_name(n), proc::self_pid(), g_exe_path,
           (unsigned long long)a[n == B_abort_with_payload ? 0 : 1],
           (unsigned long long)a[n == B_abort_with_payload ? 1 : 2], str ? gstr(str) : "");
      log_guest_frames(c.x()[29]);
      log_crash_messages();
      proc::on_exit(6);
      _exit(134);
    }
    case B_openbyid_np: return open_by_id(a);
    case B_fsgetpath_ext:
    case B_fsgetpath: {
      // XNU fsgetpath_extended. Our mount table already uses the real
      // volume ID for Data entries reached through a firmlink.
      const uint32_t options = n == B_fsgetpath_ext ? uint32_t(a[4]) : 0;
      constexpr uint32_t no_firmlink = 0x80, real_fsid = 0x200;
      if (options & ~(no_firmlink | real_fsid)) return Sys::fail(d::EINVAL_);
      if (!a[1] || a[1] > 8192) return Sys::fail(d::EINVAL_);
      if (!a[0] || !a[2]) return Sys::fail(d::EFAULT_);
      uint32_t fsid[2];
      memcpy(fsid, gp<uint8_t>(a[2]), 8);
      const char* known = loader::known_path(fsid[0], a[3]);
      // Object 2 is a volume's root directory (Foundation finds the volume of a file
      // this way before replacing it atomically).
      if (!known && a[3] == 2) known = mount_point(static_cast<int32_t>(fsid[0]));
      char recent[path::kMax];
      if (!known && recent_file_path(fsid[0], a[3], recent)) known = recent;
      if (!known) {
        ILOG(kMissing, "fsgetpath dev %#x ino %llu", fsid[0], (unsigned long long)a[3]);
        return Sys::fail(d::ENOENT_);
      }
      char physical[path::kMax];
      if (options & no_firmlink) {
        if (!path::physical_guest_path(known, physical)) return Sys::fail(d::ENAMETOOLONG_);
        known = physical;
      } else {
        known = mounted_guest_path(path::logical_guest_path(known), physical);
      }
      size_t len = strlen(known) + 1;
      if (len > a[1]) return Sys::fail(d::ENOSPC_);
      memcpy(gp<char>(a[0]), known, len);
      return Sys::ok(len);
    }
    case B_crossarch_trap: return Sys::fail(d::ENOTSUP_);
    case B_fsctl: case B_ffsctl: {
      // (path or fd, request, data, options): file-system private requests (APFS 'J'
      // group, ...). Reads answer zeroes: no snapshot, sealed state or device status.
      uint32_t req = static_cast<uint32_t>(a[1]);
      // rootless-init queries APFS firmlink metadata for each entry it visits.
      // The directory backend has no native APFS firmlink control operation.
      constexpr uint32_t kApfsFirmlinkControl = 0xc4084a3c;
      if (loader::macos_profile() && req == kApfsFirmlinkControl) {
        ILOG(kTrap, "%s: unsupported APFS firmlink control", bsd_name(n));
        return Sys::fail(d::ENOTSUP_);
      }
      uint32_t len = (req >> 16) & 0x1FFF;
      ILOG(kMissing, "%s request %#x ('%c' %u, %u bytes): zeroes", bsd_name(n), req,
           static_cast<char>((req >> 8) & 0xFF), req & 0xFF, len);
      if ((req & 0x40000000u) && a[2] && len) memset(gp<uint8_t>(a[2]), 0, len);
      return Sys::ok();
    }
    case B_proc_info: return proc_info(c, a);
    case B_proc_info_extended_id: return proc_info_extended_id(c, a);
    default: {
      Sys r;
      if (net_call(n, a, &r)) return r;
      if (fs_call(c, n, a, &r)) return r;
      if (misc_call(c, n, a, &r)) return r;
      ILOG(kMissing, "bsd %s (%d)", bsd_name(n), n);
      return Sys::fail(d::ENOSYS_);
    }
  }
}

}  // namespace idroid::trap
