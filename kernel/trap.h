// SPDX-License-Identifier: GPL-3.0-or-later

// Trap dispatch: every guest `svc #0x80` arrives here (SIGSYS from seccomp).
//
// x16 selects the call, as XNU's handle_svc does:
//   0x80000000      platform call (x3 = code: 2 set cthread, 3 get cthread)
//   negative        Mach trap -x16; result (kern_return_t) in x0
//   0               indirect BSD syscall, number in x0, arguments from x1
//   positive        BSD syscall; on error PSTATE.C is set and x0 = errno
#pragma once
#include <cstdint>
#include <ucontext.h>
#include <sys/types.h>

namespace idroid {
struct ThreadHost;
}

namespace idroid::trap {
void report_boot_cost();
#if defined(__OHOS__) && !defined(NDEBUG)
void observe_startup(bool enable);
unsigned startup_generation();
void report_recent_calls();
#endif

struct Ctx {
  ucontext_t* uc;
  ThreadHost* th;
#if defined(__OHOS__) && !defined(NDEBUG)
  uint32_t* sampled_attributes{};
#endif
  uint64_t* x() { return reinterpret_cast<uint64_t*>(uc->uc_mcontext.regs); }
};

// A BSD result: err == 0 -> v0 (and v1 for the calls that return two values).
struct Sys {
  int err = 0;
  uint64_t v0 = 0, v1 = 0;
  static Sys ok(uint64_t v = 0, uint64_t v1 = 0) { return {0, v, v1}; }
  static Sys fail(int e) { return {e, 0, 0}; }
};

void dispatch(ucontext_t* uc);
[[noreturn]] void guest_crashed(int sig);

// Implemented per family.
Sys bsd(Ctx& c, int num, const uint64_t* a);
uint64_t mach(Ctx& c, int num, const uint64_t* a);

// Discard old psynch handoffs and AIO completions. Only a real fork
// leaves the new image without any potentially active sibling threads.
void reset_sync_after_image(bool forked);

// The value of an entitlement in a program's code signature (codesign.cpp): false when it
// is absent or false; otherwise out gets its first string, or "true".
bool entitlement(const char* guest_path, const char* key, char* out, size_t cap);
bool memory_transfer_entitled(const char* guest_path);

// The device number of the volume a file is on (bsd_fs.cpp): what stat's st_dev, the
// first word of an fsid (statfs, getattrlist) and dyld's file identities all are, one per
// guest mount. By host path (resolved, as path::resolve leaves it) or descriptor; -1 when
// the file is outside the guest's root (pipes, sockets, the host's device nodes).
void initialize_macos_boot_identity();
void configure_macos_volumes();
const char* mounted_guest_path(const char* guest, char* out);
size_t active_fsids(int32_t (*ids)[2], size_t capacity);
void configure_macos_audit();
void init_local_sockets(bool datagrams);
// Guest descriptor transitions are shared by kevent and the raw spawn actions.
bool net_monitor_fd(int fd);
Sys net_event_filter(int fd, uint64_t arg, bool get);
Sys net_event_id(int fd, uint64_t arg);
void net_poll_link();
void net_wifi_scan_done(unsigned unit);
void net_resolver_changed();
int net_close_fd(int fd);
int net_duplicate_fd(int from, int arg, int command, int flags = 0);
int guest_get_fd_flags(int fd);
int guest_set_fd_flags(int fd, int flags);
Sys guest_pipe(int flags, bool terminal);
// Kernel-owned snapshot of a spawn action, using the normal guest file layer.
Sys spawn_open(const char* name, int flags, int mode, uint32_t uid, uint32_t gid);
int spawn_directory(int fd, char* resolved);
pid_t fork_with_monitors(pid_t (*run)());
void net_exec();
void net_process_exit(int32_t pid);
bool readonly_volume(const char* host_path);
void boot_volume_uuid(uint8_t out[16]);
struct MountedVolume {
  const char* bsd;
  int32_t fsid;
  bool writable;
  uint64_t capacity, block_size;
  char uuid[37];
  uint16_t apfs_role;
  uint32_t apfs_index;
};
bool mounted_volume(size_t index, MountedVolume* volume);
void format_volume_uuid(char* dst, const uint8_t value[16]);
bool readonly_file(const char* host_path);
bool readonly_file(int fd);
int32_t volume_dev(const char* host_path, uint64_t ino = 0, uint64_t* dir_ino = nullptr);
int32_t volume_dev(int fd, uint64_t ino = 0, uint64_t* dir_ino = nullptr);
bool recent_file_path(uint32_t dev, uint64_t ino, char* out);

const char* bsd_name(int num);
const char* mach_name(int num);

}  // namespace idroid::trap
