// SPDX-License-Identifier: GPL-3.0-or-later

// Builds a guest process image: the shared cache, the commpages, the main executable and
// the initial stack dyld expects (KernelArgs).
#pragma once
#include <cstddef>
#include <cstdint>
#include "image_cdhash.h"

namespace idroid::loader {

struct SharedCache {
  uint64_t base = 0;   // mapped address of the first subcache header
  uint64_t size = 0;   // shared region size (end of the last mapping - base)
  uint8_t uuid[16] = {};
  uint64_t dyld_entry = 0;  // dyldInCacheEntry
  uint64_t dyld_mh = 0;     // dyldInCacheMH
  uint64_t dev = 0, ino = 0;
  uint64_t dynamic_offset = 0, dynamic_size = 0;
};
extern SharedCache g_cache;
extern bool g_fast_svc;
extern bool g_tls_svc;
void configure_macos_cache();
void set_native_cache(const char* root);
bool cache_descriptor(int fd);
bool macos_profile();
bool native_block_abi();
const char* shared_cache_dir();
extern bool g_breakpoint_svc;
constexpr uint32_t kGuestSvcBreak = 0xd429aa80u;  // brk #0x4d54, as in Mine.

// (device, inode) -> guest path for the files the kernel opened itself (fsgetpath).
void register_file(uint64_t dev, uint64_t ino, const char* guest_path);
const char* known_path(uint64_t dev, uint64_t ino);

// Maps every subcache found in the guest directory with the cache (resolved under the
// root). Fatal on failure.
void map_shared_cache(const char* guest_dir);
// Resets guest VM and prepares the shared cache for a fresh exec: when this process
// inherited pristine read-only/RX shared cache mappings, keeps them intact and only
// remaps the writable subcache data segments; otherwise performs a full vm::reset +
// map_shared_cache.
void reset_and_map_shared_cache(const char* guest_dir);

struct Image {
  uint64_t mh = 0;  // address of the image's mach_header_64
  uint64_t entry = 0;  // LC_UNIXTHREAD pc (dyld), slid
  uint64_t dev = 0, ino = 0;
  uint8_t uuid[16] = {};  // LC_UUID of this image, when present
  uint8_t cdhash[20] = {};
  ImageNames names{};
  bool has_cdhash = false;
};
// Maps /usr/lib/dyld (MH_DYLINKER) at a slide. Returns 0 or a Darwin errno.
int map_dylinker(const char* guest_path, Image* out);
// Rewrites `mrs xN, tpidrro_el0` to `mov xN, x18` in a writable code range.
void rewrite_tpidrro(uint64_t addr, uint64_t len);
#if defined(__OHOS__)
// Copy a file's code into an anonymous writable mapping before the caller sets its final protection.
void* copy_executable(uint64_t addr, size_t rounded, int fd, uint64_t offset, size_t bytes,
                      bool shared = false);
extern bool g_share_cache_text;
bool shared_cache_text(uint64_t address, uint64_t length);
#endif
// Maps a thin arm64/arm64e MH_EXECUTE. Returns 0 or a Darwin errno.
int map_executable(const char* guest_path, Image* out);

// Allocates the main thread's stack and writes KernelArgs:
//   [mh] [argc] argv... 0 envp... 0 apple... 0
// Returns the initial sp.
uint64_t build_stack(const Image& exe, const char* guest_path, int argc, const char* const* argv,
                     const char* const* envp, uint64_t* stack_lo, uint64_t* stack_hi, uint32_t main_thread_port);

}  // namespace idroid::loader
