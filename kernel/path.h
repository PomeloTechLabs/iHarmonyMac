// SPDX-License-Identifier: GPL-3.0-or-later

// Guest paths: the guest's "/" is the rootfs directory on the host. Symbolic links are
// resolved here, component by component, so that absolute link targets stay inside the
// root (the firmware has many: /var -> private/var, /System/Cryptexes/OS -> ...).
#pragma once
#include <cstddef>
#include <cstdint>
#include <sys/stat.h>
#include <sys/types.h>

namespace idroid::path {

inline constexpr size_t kMax = 4096;

void set_root(const char* host_root);
const char* root();
size_t root_len();
inline constexpr char kMacDataMount[] = "/System/Volumes/Data";
void configure_macos_firmlinks();
bool has_host_share();
// Only for a verified mount/backing pair from the macOS volume table.
void mount_cryptex(const char* mount, const char* backing);
bool configure_preview_timezone(const char* zone);
void init_console();
bool console_node(const char* host);
void configure_macos_resources(const char* directory, bool native_gpu);
bool has_tlv_runtime();
bool has_cxx_runtime();
bool has_objc_runtime();
bool has_source_runtime();
bool has_monitor_runtime();
bool has_video_runtime();
bool has_audio_runtime();
bool has_notification_runtime();
void configure_macos_images(const char* cache);
const char* image_guest_path(const char* host);
const char* image_host_path(const char* guest);
bool protected_resource(const char* host);
bool resource_guest_path(const char* host, char* out);
bool has_macos_firmlinks();
// Only exact firmlinks or active Cryptex mounts replace directory entries.
bool directory_has_images(const char* directory);
bool directory_has_mounts(const char* directory);
bool firmlink_name(const char* name);
bool firmlink_entry(const char* guest, char* host, struct stat* info);
bool directory_entry(int fd, const char* name, const char* host, uint64_t inode, struct stat* info);
bool on_macos_data(const char* guest);
// Translate a visible firmlink into its Data path, without exposing the host root.
bool physical_guest_path(const char* guest, char* out);
const char* logical_guest_path(const char* guest);
// The host directory of this boot's shared memory files (POSIX shared memory and
// semaphores, IOSurfaces, memory entries): .ikernel-shm beside the root, where the guest
// cannot list or clean it. A boot empties it. set_shm_parent puts it in another directory
// (--scratch), so that a program can run beside a system booted on the same root.
void set_shm_parent(const char* host_dir);
const char* shm_dir();
// A pthread override affects only implicit relative lookups on its thread.
// Changes return zero or a Darwin errno. An explicit dirfd always wins.
int chdir(const char* guest, bool thread_only = false);
int chdir_fd(int fd, const char* guest, bool thread_only = false);
int directory_name(int fd, const char* guest, char* resolved);
void clear_thread_cwd();
pid_t fork_with_cwd(pid_t (*run)());
void adopt_exec_cwd();
// guest must be the physical name just read from the open directory fd.
bool directory_mapping(int fd, const char* guest, char* mapped, uint64_t* inode = nullptr);

// Resolves a guest path (relative to cwd or dirfd_guest_path if not null) to a host path.
// follow_last: resolve a symbolic link in the last component. Returns 0 or a Darwin
// errno (ELOOP, ENAMETOOLONG). A missing component is not an error here: the host call
// on the result reports it.
int resolve(const char* guest, bool follow_last, char* host_out, char* guest_out = nullptr,
            const char* base_guest = nullptr, struct stat* final_stat = nullptr);
void invalidate_directories();
// Resolved physical names after a successful unlink, rmdir or rename.
void names_changed(const char* source, const char* destination, bool directories);

// HSL stores virtual link targets on marker inodes on HarmonyOS.
inline constexpr char kLinkAttribute[] = "user.hsl.symlink-target.v1";
int lstat(const char* host, struct stat* info);
ssize_t readlink(const char* host, char* target, size_t size);
ssize_t readlink_fd(int fd, char (&target)[kMax]);
int symlink(const char* target, const char* host);
bool virtual_link(const char* host);
void link_stat(int fd, struct stat* info);

}  // namespace idroid::path
