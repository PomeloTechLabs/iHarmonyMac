// SPDX-License-Identifier: GPL-3.0-or-later

// Builds a guest process image: the shared cache, the commpages, the main executable and
// the initial stack dyld expects (KernelArgs).
#pragma once
#include <cstddef>
#include <cstdint>
#include "image_cdhash.h"
#include "mac_abi.h"
#include "mac_arch.h"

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
#if defined(__OHOS__) && !defined(NDEBUG)
void sample_cache_residency();
void* account_cache_view(void*);
#endif
bool snapshot_mapping(uint64_t addr, uint64_t bytes, uint64_t offset,
                      unsigned dev_major, unsigned dev_minor, uint64_t inode);
bool macos_profile();
bool native_block_abi();
bool arm64_application();
void bind_main_tlv();
bool tracks_application_images();
void application_images_after_fork();
void track_application_text(uint64_t start, uint64_t bytes);
bool application_text(uint64_t pointer);
#if defined(__OHOS__) && !defined(NDEBUG)
void report_fault_abi(int pid, uint64_t pc, uint64_t lr, bool stalled = false, int sig = 0, int code = 0);
#endif
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW) && defined(NDEBUG)
void report_preview_fault(const char* path, int pid, uint64_t pc, uint64_t lr, uint64_t fault_addr,
                          int sig, int code, bool primary);
#endif
void forget_application_text(uint64_t start, uint64_t bytes);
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
  mac_abi::Execution execution{};
  uint64_t text_size = 0;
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
bool fault_lazy_cache(uint64_t addr, uint64_t pc);
bool prepare_cache_read(uint64_t addr, size_t len);
bool prepare_cache_iov(const void* iov, int count);
bool prepare_lazy_ro_protect(uint64_t addr, size_t len, bool pin_writable);
uint32_t trim_idle_ptes();
uint32_t lazy_mapped_chunks();
void before_fork_lazy_cache();
void after_fork_lazy_cache(bool is_child);
void log_lazy_cache_stats();
#else
inline bool fault_lazy_cache(uint64_t, uint64_t) { return false; }
inline bool prepare_cache_read(uint64_t, size_t) { return false; }
inline bool prepare_cache_iov(const void*, int) { return false; }
inline uint32_t trim_idle_ptes() { return 0; }
inline uint32_t lazy_mapped_chunks() { return 0; }
inline void before_fork_lazy_cache() {}
inline void after_fork_lazy_cache(bool) {}
inline void log_lazy_cache_stats() {}
#endif
// Maps a thin or universal arm64/arm64e MH_EXECUTE. Returns 0 or a Darwin errno.
int map_executable(const char* guest_path, Image* out, mac_abi::Policy policy = {},
                   const mac_arch::Preferences& prefs = {});
void track_cf_mapping(uint64_t addr, uint64_t size, int fd, uint64_t offset, bool text);
void bind_cfstrings(uint64_t addr, uint64_t size);
void select_library_abi(void* image, size_t bytes, int fd, uint64_t offset, uint64_t available);

// Allocates the main thread's stack and writes KernelArgs:
//   [mh] [argc] argv... 0 envp... 0 apple... 0
// Returns the initial sp.
uint64_t build_stack(const Image& exe, const char* guest_path, int argc, const char* const* argv,
                     const char* const* envp, uint64_t* stack_lo, uint64_t* stack_hi, uint32_t main_thread_port);

}  // namespace idroid::loader
