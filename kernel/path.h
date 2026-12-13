// SPDX-License-Identifier: GPL-3.0-or-later

// Guest paths: the guest's "/" is the rootfs directory on the host. Symbolic links are
// resolved here, component by component, so that absolute link targets stay inside the
// root (the firmware has many: /var -> private/var, /System/Cryptexes/OS -> ...).
#pragma once
#include <cstddef>
#include <sys/stat.h>
#include <sys/types.h>

namespace idroid::path {

inline constexpr size_t kMax = 4096;

void set_root(const char* host_root);
const char* root();
size_t root_len();
inline constexpr char kMacDataMount[] = "/System/Volumes/Data";
void configure_macos_firmlinks();
void init_console();
bool console_node(const char* host);
void configure_macos_resources(const char* directory, bool native_gpu);
void configure_macos_images(const char* cache);
const char* image_guest_path(const char* host);
const char* image_host_path(const char* guest);
bool protected_resource(const char* host);
bool resource_guest_path(const char* host, char* out);
bool has_macos_firmlinks();
bool on_macos_data(const char* guest);
// The host directory of this boot's shared memory files (POSIX shared memory and
// semaphores, IOSurfaces, memory entries): .ikernel-shm beside the root, where the guest
// cannot list or clean it. A boot empties it. set_shm_parent puts it in another directory
// (--scratch), so that a program can run beside a system booted on the same root.
void set_shm_parent(const char* host_dir);
const char* shm_dir();
// The guest's working directory (a resolved guest path).
const char* cwd();
// Changes the working directory; returns 0 or a Darwin errno.
int chdir(const char* guest);
int chdir_fd(int fd, const char* guest);
// guest must be the physical name just read from the open directory fd.
bool directory_mapping(int fd, const char* guest, char* mapped);

// Resolves a guest path (relative to cwd or dirfd_guest_path if not null) to a host path.
// follow_last: resolve a symbolic link in the last component. Returns 0 or a Darwin
// errno (ELOOP, ENAMETOOLONG). A missing component is not an error here: the host call
// on the result reports it.
int resolve(const char* guest, bool follow_last, char* host_out, char* guest_out = nullptr,
            const char* base_guest = nullptr);

// HSL stores virtual link targets on marker inodes on HarmonyOS.
inline constexpr char kLinkAttribute[] = "user.hsl.symlink-target.v1";
int lstat(const char* host, struct stat* info);
ssize_t readlink(const char* host, char* target, size_t size);
int symlink(const char* target, const char* host);
bool virtual_link(const char* host);
void link_stat(int fd, struct stat* info);

}  // namespace idroid::path
