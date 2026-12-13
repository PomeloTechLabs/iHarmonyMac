// SPDX-License-Identifier: GPL-3.0-or-later

#include "loader.h"
#include "image_cdhash.h"
#include "native_cache.h"
#include <sys/syscall.h>
#include "isa_compat.h"
#include <string>
#include <unordered_map>

#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__OHOS__)
#include <sys/prctl.h>
#include <sys/auxv.h>
#include <asm/hwcap.h>
#endif

#include <algorithm>
#include <alloca.h>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "darwin.h"
#include "gpu.h"
#include "log.h"
#include "path.h"
#include "signals.h"
#include "trap.h"
#include "vm.h"

namespace idroid::loader {

SharedCache g_cache;
bool g_fast_svc = true;
bool g_tls_svc = false;
#if defined(__OHOS__)
extern "C" const uint8_t idroid_tls_thunk[56];
extern "C" void idroid_tls_entry();
#endif
bool g_breakpoint_svc = false;
#if defined(__OHOS__)
bool g_share_cache_text = false;
#endif

namespace {

struct CacheMapping { uint64_t addr, size, file_off; uint32_t max_prot, init_prot; };

// Pre-parsed shared cache layout captured during the first full map_shared_cache() and
// inherited across fork(). Read-only/RX subcache segments + the read-only dynamic region
// stay mapped across exec_image(); only the writable segments (3 .dylddata files on iOS
// 27) are remapped fresh per process.
constexpr int kMaxWrFiles = 64;
constexpr int kMaxWrMaps = 256;
constexpr int kMaxRoRanges = 256;

struct WrMap {
  uint64_t addr, size, file_off;
  uint32_t init_prot;
  int file_idx;
  uint64_t snapshot_offset = 0;
};

constexpr char kIosCacheDir[] = "/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld";
constexpr char kCryptex[] = "/System/Cryptexes/OS";
constexpr char kCacheName[] = "dyld_shared_cache_arm64e";
const char* g_boot_cache_dir = kIosCacheDir;
bool g_macos = false;
bool g_native_block_abi = false;
std::string g_native_root;
std::unordered_map<std::string, std::pair<bool, uint64_t>> g_native_files;
native_cache::Counts g_slides;

void select_native_input(const char* name, char* host) {
  if (g_native_root.empty()) return;
  auto i = g_native_files.find(name);
  if (i == g_native_files.end()) fatal("missing native input %s", name);
  if (i->second.first) {
    int n = snprintf(host, path::kMax, "%s/%s", g_native_root.c_str(), name);
    if (n < 0 || size_t(n) >= path::kMax) fatal("native cache path too long");
  }
  struct stat st{};
  if (lstat(host, &st) || !S_ISREG(st.st_mode) || uint64_t(st.st_size) != i->second.second)
    fatal("native cache file changed: %s", name);
}
char g_cache_dir[256];
char g_cache_path[256];
char g_wr_files[kMaxWrFiles][path::kMax];
int g_nwr_files = 0;
WrMap g_wr_maps[kMaxWrMaps];
int g_nwr_maps = 0;

// The launch process and its fork descendants use the same hardware PAC
// keys and fixed guest addresses. Take a single pristine, sealed snapshot
// before entering dyld. MAP_PRIVATE gives each exec independent dirty pages.
int g_pac_snapshot = -1;
bool restore_snapshot() {
  if (g_pac_snapshot < 0) return false;
  for (int i = 0; i < g_nwr_maps; ++i) {
    const auto& m = g_wr_maps[i];
    void* dst = reinterpret_cast<void*>(m.addr);
    if (mmap(dst, m.size, int(m.init_prot) & 3, MAP_PRIVATE | MAP_FIXED,
             g_pac_snapshot, off_t(m.snapshot_offset)) != dst)
      fatal("remap PAC snapshot: %s", strerror(errno));
    vm::mark(m.addr, m.size, true);
  }
  return true;
}

void build_snapshot() {
  if (g_native_root.empty() || !g_nwr_maps) return;
  uint64_t size = 0;
  for (int i = 0; i < g_nwr_maps; ++i) {
    auto& m = g_wr_maps[i];
    if (m.init_prot & ~3u) return;
    m.snapshot_offset = size;
    size += m.size;
  }
  int fd = int(syscall(SYS_memfd_create, "mine-native-cache", 3 /* CLOEXEC | ALLOW_SEALING */));
  if (fd < 0 || ftruncate(fd, off_t(size))) {
    ILOG(kLoad, "native PAC snapshot unavailable errno %d", errno);
    if (fd >= 0) close(fd);
    return;
  }
  auto* bytes = static_cast<uint8_t*>(mmap(nullptr, size, PROT_WRITE | PROT_READ, MAP_SHARED, fd, 0));
  if (bytes == MAP_FAILED) {
    ILOG(kLoad, "native PAC snapshot map errno %d", errno);
    close(fd);
    return;
  }
  for (int i = 0; i < g_nwr_maps; ++i) {
    const auto& m = g_wr_maps[i];
    memcpy(bytes + m.snapshot_offset, reinterpret_cast<const void*>(m.addr), m.size);
  }
  munmap(bytes, size);
  constexpr int add_seals = 1033, all_seals = 15;  // SEAL | SHRINK | GROW | WRITE
  if (fcntl(fd, add_seals, all_seals) == 0) g_pac_snapshot = fcntl(fd, F_DUPFD_CLOEXEC, 1024);
  if (g_pac_snapshot < 0) ILOG(kLoad, "native PAC snapshot seal/dup errno %d", errno);
  close(fd);
  if (restore_snapshot()) ILOG(kLoad, "native PAC snapshot sealed %llu bytes", (unsigned long long)size);
}
vm::Range g_ro_ranges[kMaxRoRanges];
int g_nro_ranges = 0;
bool g_cache_ready = false;
bool g_cache_overflow = false;
#if defined(__OHOS__)
std::vector<vm::Range> g_shared_cache_text;
#endif

template <typename T>
T rd(const uint8_t* p) {
  T v;
  memcpy(&v, p, sizeof v);
  return v;
}

bool is_cache_file(const char* name) {
  static const char kPrefix[] = "dyld_shared_cache_arm64e";
  if (strncmp(name, kPrefix, sizeof kPrefix - 1) != 0) return false;
  const char* dot = strrchr(name, '.');
  if (!dot) return true;
  return strcmp(dot, ".atlas") != 0 && strcmp(dot, ".symbols") != 0 &&
         strcmp(dot, ".map") != 0 && strcmp(dot, ".json") != 0;
}

int to_host_prot(uint32_t p) {
  int r = 0;
  if (p & 1) r |= PROT_READ;
  if (p & 2) r |= PROT_WRITE;
  if (p & 4) r |= PROT_EXEC;
  return r;
}

#if defined(__OHOS__)
}  // namespace

bool shared_cache_text(uint64_t address, uint64_t length) {
  for (const auto& range : g_shared_cache_text) {
    if (address < range.hi && range.lo < address + length) return true;
  }
  return false;
}

void* copy_executable(uint64_t addr, size_t rounded, int fd, uint64_t offset, size_t bytes, bool shared) {
  void* mapping = mmap(reinterpret_cast<void*>(addr), rounded, PROT_READ | PROT_WRITE,
                       (shared ? MAP_SHARED : MAP_PRIVATE) | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (mapping == MAP_FAILED) return MAP_FAILED;
  auto* dest = static_cast<uint8_t*>(mapping);
  for (size_t done = 0; done < bytes;) {
    ssize_t count = pread(fd, dest + done, std::min<size_t>(bytes - done, 64u << 20),
                          static_cast<off_t>(offset + done));
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) {
      const int error = count == 0 ? EIO : errno;
      munmap(mapping, rounded);
      errno = error;
      return MAP_FAILED;
    }
    done += static_cast<size_t>(count);
  }
  return mapping;
}

namespace {
#endif

#if defined(__OHOS__)
// A native arm64e block's invoke pointer is signed with &block->invoke.
// The prepared cache supports ordinary ARM64 callbacks, but memcpy alone
// cannot relocate a signed callback. Preserve _Block_copy's authentication
// and re-sign for the heap slot on hardware supporting instruction keys.
// This is specific to the prepared 26B131 libsystem_blocks layout. Change
// only the in-memory cache copy before its first RX transition.
void restore_block_abi(const CacheMapping& cm) {
  constexpr uint8_t uuid[] = {0xc2,0x08,0xf2,0xeb,0x29,0xb0,0x3d,0x9e,
                              0xba,0x56,0x45,0xfd,0x90,0xe3,0x7b,0x16};
  constexpr uint64_t start = 0x185507ddc, fault = 0x185507dc0;
  constexpr uint32_t expected[] = {
      0xf9400a90,0xb4000150,0x91004268,0xaa1503f1,0xd503201f,0xaa1003f1,
      0xd503201f,0xeb11021f,0x54000040,0xd4388e00,0xd503201f,0xf9000a70};
  if (!g_macos || cm.addr > 0x185507da0 || cm.addr + cm.size < start + sizeof expected ||
      memcmp(g_cache.uuid, uuid, sizeof uuid) || !(getauxval(AT_HWCAP) & HWCAP_PACA)) return;
  // Original 26B131 libc++abi __dynamic_cast helper: XPACD extracts
  // the vtable address for two metadata loads. The prepared cache has a
  // NOP here, but original ARM64e service objects have signed vptrs.
  constexpr uint64_t rtti = 0x184cb3a5c;
  constexpr uint32_t lookup[] = {0xf9400028, 0xd503201f, 0xf85f0109};
  if (cm.addr <= rtti && cm.addr + cm.size >= rtti + sizeof lookup) {
    auto* ops = reinterpret_cast<uint32_t*>(rtti);
    if (!memcmp(ops, lookup, sizeof lookup)) {
      ops[1] = 0xdac147e8;  // xpacd x8
      ILOG(kLoad, "macOS RTTI: restored vtable metadata lookup");
    }
  }
  auto* slot = reinterpret_cast<uint32_t*>(start);
  if (memcmp(slot, expected, sizeof expected) ||
      *reinterpret_cast<const uint32_t*>(fault) != 0xd4388e00 ||
      *reinterpret_cast<const uint32_t*>(0x185507da0) != 0xf8410eb0) return;
  constexpr uint32_t relocate[] = {
      0xf2503e1f,  // tst x16, #0xffff000000000000
      0x54000100,  // b.eq store (ordinary callback, unchanged)
      0xdac112b0,  // autia x16, x21 (source slot)
      0xaa1003f1,  // mov x17, x16
      0xdac143f1,  // xpaci x17
      0xeb11021f,  // cmp x16, x17
      0x54fffe21,  // b.ne original authentication failure trap
      0x91004268,  // add x8, x19, #16 (destination slot)
      0xdac10110,  // pacia x16, x8
  };
  memcpy(slot + 2, relocate, sizeof relocate);
  g_native_block_abi = true;
  ILOG(kLoad, "macOS Block ABI: native authenticated copy");

  // The same 26B131 cache contains four adjacent libdispatch callout
  // wrappers. Their original BLRAAZ authenticates a C function pointer
  // with key IA and zero discriminator. The prepared BLR instead treats
  // PAC bits as part of a virtual address. Preserve the argument registers
  // and caller's LR by tail calling through IP0 (also valid for BTI c).
  constexpr uint64_t wrappers = 0x185526590;
  constexpr size_t count = 4, words = 6;
  if (cm.addr > wrappers || cm.addr + cm.size < wrappers + count * words * 4) return;
  auto* entry = reinterpret_cast<uint32_t*>(wrappers);
  for (uint32_t reg = 1; reg <= count; ++reg) {
    const uint32_t prepared[words] = {0xd503201f, 0xa9bf7bfd, 0x910003fd,
                                     0xd63f0000u | (reg << 5), 0xa8c17bfd, 0xd65f03c0};
    if (memcmp(entry + (reg - 1) * words, prepared, sizeof prepared)) return;
  }
  // A Block invoke pointer is signed using the address of its slot.
  // Recover libdispatch's original conversion to an IA-zero callback
  // before dispatch_sync, dispatch_once and their siblings enqueue it.
  // Require the pre-indexed load of invoke (+16) and the exact seven
  // prepared instructions. Leave unrelated pointer conversions alone.
  constexpr uint32_t sites[] = {
      0x550c6f0, 0x550f578, 0x55116d4, 0x5511970, 0x55119ec, 0x5511a78,
      0x5511bcc, 0x5511c80, 0x5512934, 0x55129c4, 0x5512de0, 0x5513020,
      0x55130b4, 0x55132d8, 0x5519f3c, 0x5519f68, 0x551bfc4, 0x5520bb8,
      0x5520c40, 0x55225d8, 0x5526680};
  constexpr uint64_t base = 0x180000000ULL;
  constexpr uint32_t original[] = {0xd503201f, 0xaa1003f1, 0xd503201f,
      0xeb11021f, 0x54000040, 0xd4388e00, 0xd503201f};
  constexpr uint32_t convert[] = {
      0xf2503e1f,  // tst x16, #0xffff000000000000
      0x540000c0,  // b.eq end (ordinary C callback)
      0xdac11230,  // autia x16, x17 (invoke field address)
      0xf2503e1f,  // noncanonical result denotes authentication failure
      0x54000040,  // b.eq sign
      0xd4388e00,  // original brk #0xc470
      0xdac123f0,  // sign: paciza x16
  };
  for (uint32_t off : sites) {
    if (cm.addr > base + off - 8 || cm.addr + cm.size < base + off + sizeof original) return;
    const auto* p = reinterpret_cast<const uint32_t*>(base + off);
    if (memcmp(p, original, sizeof original) ||
        (p[-1] != 0xf8410e30 && (p[-2] != 0xf8410e30 || (p[-1] & 0xff00001f) != 0xb4000010)))
      return;
  }
  // Queued Blocks also use a split form. The load advances a saved
  // register to &block->invoke and a later MOV copies that address to
  // x17. Group notification takes a non-contiguous CBNZ branch.
  struct QueuedSite { uint32_t load, load_word, branch, conversion, move; };
  constexpr QueuedSite queued[] = {
      {0x550f170, 0xf8410ef0, 0xb5000650, 0x550f240, 0xaa1703f1},
      {0x550f41c, 0xf8410ed0, 0xb4000870, 0x550f428, 0xaa1603f1},
      {0x55121cc, 0xf8410eb0, 0xb40007d0, 0x55121d8, 0xaa1503f1},
      {0x55124e0, 0xf8410eb0, 0xb40007d0, 0x55124ec, 0xaa1503f1},
      {0x5523c90, 0xf8410f10, 0xb4000430, 0x5523c9c, 0xaa1803f1},
  };
  for (const auto& q : queued) {
    if (cm.addr > base + q.load || cm.addr + cm.size < base + q.conversion + sizeof original)
      return;
    const auto* load = reinterpret_cast<const uint32_t*>(base + q.load);
    const auto* p = reinterpret_cast<const uint32_t*>(base + q.conversion);
    if (load[0] != q.load_word || load[1] != q.branch || p[-1] != q.move ||
        memcmp(p, original, sizeof original)) return;
  }
  for (const auto& q : queued)
    memcpy(reinterpret_cast<void*>(base + q.conversion), convert, sizeof convert);
  for (uint32_t off : sites)
    memcpy(reinterpret_cast<void*>(base + off), convert, sizeof convert);
  for (uint32_t reg = 1; reg <= count; ++reg) {
    const uint32_t callout[words] = {
        0xd503245f,                    // bti c
        0xaa0003f0u | (reg << 16),     // mov x16, xN
        0xf2503e1f,                    // tst x16, #0xffff000000000000
        0x54000040,                    // b.eq plain
        0xd61f0a1f,                    // braaz x16 (authenticate signed callback)
        0xd61f0200,                    // plain: br x16
    };
    memcpy(entry + (reg - 1) * words, callout, sizeof callout);
  }
  // _dispatch_call_block_and_release uses the Block itself, not a
  // continuation's zero-discriminator function. In this 26B131 image
  // only, restore IA authentication with the invoke field address. The
  // callable may also be a plain ARM64 Block. Keep the original frame
  // layout and authenticate the return after _Block_release.
  constexpr uint64_t release = 0x18550ca14;
  constexpr uint32_t prepared_release[] = {
      0xd503201f, 0xa9be4ff4, 0xa9017bfd, 0x910043fd,
      0xaa0003f3, 0xaa0003e8, 0xf8410d09, 0xd63f0120,
      0xaa1303e0, 0xa9417bfd, 0xa8c24ff4, 0xd503201f,
      0xca1e07d0, 0xb6f00050, 0xd4388e20, 0x14ad8184};
  if (cm.addr <= release && cm.addr + cm.size >= release + sizeof prepared_release &&
      !memcmp(reinterpret_cast<const void*>(release), prepared_release, sizeof prepared_release)) {
    constexpr uint32_t native_release[] = {
        0xd503237f, 0xa9be4ff4, 0xa9017bfd, 0x910043fd,  // pacibsp, original prologue
        0xaa0003f3, 0xaa0003e8, 0xf8410d09,              // x8 = &block->invoke, x9 = *x8
        0xf2503d3f,  // tst x9, #0xffff000000000000
        0x54000040,  // b.eq plain
        0xdac11109,  // autia x9, x8
        0xd63f0120,  // plain: blr x9
        0xaa1303e0,  // mov x0, x19
        0x94ad8187,  // bl _Block_release (same target, three instructions earlier)
        0xa9417bfd, 0xa8c24ff4, 0xd65f0fff};  // ldp, ldp, retab
    static_assert(sizeof native_release == sizeof prepared_release);
    memcpy(reinterpret_cast<void*>(release), native_release, sizeof native_release);
    ILOG(kLoad, "macOS dispatch ABI: direct Block call and release");
  }
  // libsystem_platform _os_once calls its callback in x2. Reuse the
  // dual-ABI x2 tail-call stub just installed above, preserving LR.
  constexpr uint64_t once = 0x185552c14;
  constexpr uint32_t prepared_once[] = {0xaa0003f4, 0xaa0103e0, 0xd63f0040, 0xb2704fe8};
  constexpr int64_t delta = static_cast<int64_t>(wrappers + words * 4) - static_cast<int64_t>(once);
  static_assert(delta % 4 == 0 && delta >= -(1LL << 27) && delta < (1LL << 27));
  if (cm.addr <= once - 8 && cm.addr + cm.size >= once + 8 &&
      !memcmp(reinterpret_cast<const void*>(once - 8), prepared_once, sizeof prepared_once)) {
    *reinterpret_cast<uint32_t*>(once) = 0x94000000u | (static_cast<uint32_t>(delta / 4) & 0x03ffffffu);
    ILOG(kLoad, "macOS dispatch ABI: os_once callback");
  }
  ILOG(kLoad, "macOS dispatch ABI: authenticated and plain function callouts");
}
#endif

void map_cache_file(const char* host_path, bool first) {
  int fd = open(host_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) fatal("open %s: %s", host_path, strerror(errno));
  uint8_t hdr[0x200];
  if (pread(fd, hdr, sizeof hdr, 0) != sizeof hdr || memcmp(hdr, "dyld_v1", 7) != 0) {
    close(fd);
    return;
  }
  int wr_file_idx = -1;
  uint32_t moff = rd<uint32_t>(hdr + 0x10), mcount = rd<uint32_t>(hdr + 0x14);
  for (uint32_t i = 0; i < mcount; ++i) {
    uint8_t m[32];
    if (pread(fd, m, sizeof m, moff + i * 32) != sizeof m) fatal("short read %s", host_path);
    CacheMapping cm{rd<uint64_t>(m), rd<uint64_t>(m + 8), rd<uint64_t>(m + 16),
                    rd<uint32_t>(m + 24), rd<uint32_t>(m + 28)};
    if (!vm::range_in_guest(cm.addr, cm.size)) fatal("cache mapping %#llx outside the guest", (unsigned long long)cm.addr);
    // __TPRO_CONST and __DATA_CONST start read-only; dyld makes them writable with
    // mprotect when it must. TPRO hardware is not there: dyld is told so (no
    // dyld_hw_tpro in apple[]).
    void* r = mmap(reinterpret_cast<void*>(cm.addr), cm.size, to_host_prot(cm.init_prot),
                   MAP_PRIVATE | MAP_FIXED, fd, static_cast<off_t>(cm.file_off));
#if defined(__OHOS__)
    if (r == MAP_FAILED && (cm.init_prot & 4)) {
      const int file_error = errno;
      const bool share = g_share_cache_text && !(cm.max_prot & 2);
      const int prot = to_host_prot(cm.init_prot);
      r = copy_executable(cm.addr, cm.size, fd, cm.file_off, cm.size, share);
      if (r != MAP_FAILED) {
        if (g_native_root.empty()) restore_block_abi(cm);
        __builtin___clear_cache(static_cast<char*>(r), static_cast<char*>(r) + cm.size);
        if (mprotect(r, cm.size, prot) != 0) {
          const int protection_error = errno;
          logf("cache %s at %#llx+%#llx offset %#llx prot %d host page %ld: "
               "file mmap errno %d, %s RX mprotect errno %d",
               host_path, (unsigned long long)cm.addr, (unsigned long long)cm.size,
               (unsigned long long)cm.file_off, prot, sysconf(_SC_PAGESIZE),
               file_error, share ? "shared" : "private", protection_error);
          // Match the native HSL loader's OHOS execution-memory request.
          // The host kernel still decides whether the RW-to-RX transition is allowed.
          constexpr int kRequestJitMemory = 0x6a6974;
          if (prctl(kRequestJitMemory, 0UL, 0UL, 0UL, 0UL) != 0)
            fatal("OHOS executable memory request failed: %s", strerror(errno));
          if (mprotect(r, cm.size, prot) != 0)
            fatal("cannot protect copied shared-cache mapping after OHOS request: %s", strerror(errno));
          ILOG(kLoad, "shared-cache RX granted after OHOS executable memory request");
        }
        if (share) g_shared_cache_text.push_back({cm.addr, cm.addr + cm.size});
        ILOG(kLoad, "%s shared-cache code at %#llx", share ? "shared" : "copied",
             (unsigned long long)cm.addr);
      }
    }
#endif
    if (r == MAP_FAILED) fatal("map %s @%#llx: %s", host_path, (unsigned long long)cm.addr, strerror(errno));
    if (!g_native_root.empty() && !(cm.init_prot & 4) && (cm.max_prot & 2) &&
        !native_cache::rebase(fd, cm.addr, cm.size, cm.file_off, to_host_prot(cm.init_prot), g_slides))
      fatal("invalid native slide mapping %s index %u", host_path, i);
    vm::mark(cm.addr, cm.size, true);
    if (first && (!g_cache.base || cm.addr < g_cache.base)) g_cache.base = cm.addr;
    if ((cm.addr & (vm::kPage - 1)) || (cm.size & (vm::kPage - 1))) {
      g_cache_overflow = true;
    } else if ((cm.max_prot & 2) || (cm.init_prot & 2)) {
      if (wr_file_idx < 0) {
        if (g_nwr_files < kMaxWrFiles) {
          wr_file_idx = g_nwr_files++;
          snprintf(g_wr_files[wr_file_idx], sizeof g_wr_files[0], "%s", host_path);
        } else {
          g_cache_overflow = true;
        }
      }
      if (wr_file_idx >= 0 && g_nwr_maps < kMaxWrMaps) {
        g_wr_maps[g_nwr_maps++] = {cm.addr, cm.size, cm.file_off, cm.init_prot, wr_file_idx};
      } else {
        g_cache_overflow = true;
      }
    } else {
      if (g_nro_ranges < kMaxRoRanges) {
        g_ro_ranges[g_nro_ranges++] = {cm.addr, cm.addr + vm::round_up(cm.size)};
      } else {
        g_cache_overflow = true;
      }
    }
    ILOG(kLoad, "cache %s: %#llx+%#llx prot %u", strrchr(host_path, '/') + 1,
         (unsigned long long)cm.addr, (unsigned long long)cm.size, cm.init_prot);
  }
  if (first) {
    memcpy(g_cache.uuid, hdr + 0x58, 16);
    // dyldInCacheMH / dyldInCacheEntry (dyld_cache_header offsets 0x78/0x80, dyld-1378)
    g_cache.dyld_mh = rd<uint64_t>(hdr + 0x78);
    g_cache.dyld_entry = rd<uint64_t>(hdr + 0x80);
    g_cache.size = rd<uint64_t>(hdr + 0xE8);  // sharedRegionSize
    g_cache.dynamic_offset = rd<uint64_t>(hdr + 0x1F0);
    g_cache.dynamic_size = rd<uint64_t>(hdr + 0x1F8);
    struct stat st;
    fstat(fd, &st);
    // As the guest's stat reports it: dyld compares the two.
    g_cache.dev = static_cast<uint32_t>(trap::volume_dev(host_path));
    g_cache.ino = st.st_ino;
  }
  close(fd);
}

// The cache's dynamic region: on iOS launchd's dyld builds it and the kernel copies it
// next to the cache. Layout (dyld-1378 DynamicRegion, v3): magic[16], FileIdTuple
// {fsid_t, fsobj_id_t}, u32 osCryptexPathOffset, u32 cachePathOffset, u64 pad,
// u128 systemWideFunctionVariantFlags, u128 processorFunctionVariantFlags; strings after.
void make_dynamic_region(const char* guest_dir) {
  if (!g_cache.dynamic_offset || !g_cache.dynamic_size) return;
  uint64_t addr = g_cache.base + g_cache.dynamic_offset;
  uint64_t len = vm::round_up(g_cache.dynamic_size);
  if (mmap(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
    fatal("dynamic region: %s", strerror(errno));
  vm::mark(addr, len, true);
  auto* p = reinterpret_cast<uint8_t*>(addr);
  memcpy(p, "dyld_data    v3", 16);
  uint32_t fsid[2] = {static_cast<uint32_t>(g_cache.dev), 0};
  uint32_t objid[2] = {static_cast<uint32_t>(g_cache.ino), static_cast<uint32_t>(g_cache.ino >> 32)};
  memcpy(p + 16, fsid, 8);
  memcpy(p + 24, objid, 8);
  uint32_t cryptex_off = 80;
  memcpy(p + 32, &cryptex_off, 4);
  if (strncmp(guest_dir, kCryptex, sizeof kCryptex - 1) == 0 &&
      guest_dir[sizeof kCryptex - 1] == '/')
    strcpy(reinterpret_cast<char*>(p + cryptex_off), kCryptex);
  uint32_t cache_off = 256;
  memcpy(p + 36, &cache_off, 4);
  if (len < cache_off + strlen(g_cache_path) + 1)
    fatal("shared cache dynamic region too small");
  strcpy(reinterpret_cast<char*>(p + cache_off), g_cache_path);
  mprotect(p, len, PROT_READ);
  register_file(g_cache.dev, g_cache.ino, g_cache_path);
}

// Where there is a GPU, the window server composites with Metal as it does on a phone:
// the two functions of QuartzCore that fwprep turned to the CPU renderer in the cache's
// file (codePatches in tools/fwprep/cache.go) get their first instructions back, in this
// process's copy of the pages. A word that is neither the patch's nor the original's is
// another cache: left alone.
void restore_metal_compositor() {
  struct Word { uint64_t addr; uint32_t patched, original; };
  static const Word kWords[] = {
      {0x184301BB4, 0x140DBE09, 0xD503237F},  // AccelServer::renderer: b sw_renderer / pacibsp
      {0x1846BA540, 0xD2800000, 0xD503237F},  // CAMetalContextCreate: mov x0, #0 / pacibsp
      {0x1846BA544, 0xD65F03C0, 0xA9BE4FF4},  //   ret / stp x20, x19, [sp, #-0x20]!
  };
  for (const Word& w : kWords) {
    auto* p = reinterpret_cast<uint32_t*>(w.addr);
    if (!vm::range_in_guest(w.addr, 4) || (*p != w.patched && *p != w.original)) {
      logf("ikernel: the cache's QuartzCore is not the one known: the window server stays on the CPU");
      return;
    }
  }
  for (const Word& w : kWords)
    if (*reinterpret_cast<uint32_t*>(w.addr) != w.original && !vm::write_code(w.addr, &w.original, 4))
      fatal("cache code at %#llx: %s", (unsigned long long)w.addr, strerror(errno));
}

constexpr uint32_t kSvcInsn = 0xD4001001u;           // svc #0x80
constexpr uint32_t kMrsTpidrMask = 0xFFFFFFE0u;
constexpr uint32_t kMrsTpidrEl0 = 0xD53BD040u;       // mrs xN, tpidr_el0
constexpr uint32_t kMovFromXzr = 0xAA1F03E0u;        // mov xN, xzr

bool encode_b(uint64_t from, uint64_t to, uint32_t* out) {
  int64_t delta = static_cast<int64_t>(to - from);
  if ((delta & 3) != 0) return false;
  int64_t rel = delta >> 2;
  if (rel < -(1LL << 25) || rel >= (1LL << 25)) return false;
  *out = 0x14000000u | (static_cast<uint32_t>(rel) & 0x03FFFFFFu);
  return true;
}

bool is_safe_svc_next(uint32_t next) {
  return next == 0xD65F03C0u ||                      // ret
         next == 0xD65F0FFFu ||                      // retab
         next == 0xD65F0BFFu ||                      // retaa
         (next & 0xFF00001Fu) == 0x54000003u ||      // b.lo
         (next & 0xFF00001Fu) == 0x54000002u;        // b.hs
}

// Finds a free guest range of `len` bytes in the shared region within ARM64 `b` range
// (±120 MiB) of every address in [lo, hi).
uint64_t alloc_trampoline_near(uint64_t lo, uint64_t hi, uint64_t len) {
  constexpr uint64_t kMaxSpan = 0x07800000ull;  // 120 MiB (< 128 MiB B limit)
  uint64_t up_start = vm::round_up(hi);
  uint64_t up_end = lo + kMaxSpan;
  if (up_start < vm::kSharedRegionBase) up_start = vm::kSharedRegionBase;
  for (uint64_t a = up_start; a + len <= up_end && a + len <= vm::kNestingStart; a += vm::kPage) {
    if (vm::is_free(a, len)) return a;
  }
  uint64_t dn_end = hi > kMaxSpan ? hi - kMaxSpan : vm::kSharedRegionBase;
  if (dn_end < vm::kSharedRegionBase) dn_end = vm::kSharedRegionBase;
  uint64_t dn_start = vm::round_down(lo);
  if (dn_start >= len + dn_end) {
    for (uint64_t a = dn_start - len; a >= dn_end; a -= vm::kPage) {
      if (vm::is_free(a, len)) return a;
      if (a < dn_end + vm::kPage) break;
    }
  }
  return 0;
}

// Builds a userspace fast-svc trampoline page at `tramp` (size `tramp_len`) for `sites`.
// Layout:
//   +0x00..+0x17: shared 6-insn dispatcher (saves x15, loads pc_table[i] into fast_uc.pc, br host)
//   +0x18..+0x1F: .quad &idroid_fast_svc_entry
//   +0x20..      : N * 16-byte per-site thunks (mrs x17,tpidr_el0; str x16,[x17,#72]; movz x16,#i; b +0)
//   +pc_table_off: N * 8-byte return PCs (sites[i] + 4)
bool emit_svc_trampoline(uint64_t tramp, uint64_t tramp_len, const std::vector<uint64_t>& sites) {
  if (sites.empty() || sites.size() > 65535) return false;
  uint64_t pc_table_off = 0x20 + sites.size() * 16;
  uint64_t need = pc_table_off + sites.size() * 8;
  if (need > tramp_len || pc_table_off - 4 >= (1ull << 20)) return false;

  void* mem = mmap(reinterpret_cast<void*>(tramp), tramp_len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  if (mem == MAP_FAILED) return false;

#if defined(__OHOS__)
  if (g_tls_svc) {
    if (sites.size() * sizeof idroid_tls_thunk > tramp_len) return false;
    for (size_t i = 0; i < sites.size(); ++i) {
      const uint64_t address = tramp + i * sizeof idroid_tls_thunk;
      auto* dest = reinterpret_cast<uint8_t*>(address);
      const uint64_t pc = sites[i] + 4;
      const auto entry = reinterpret_cast<uintptr_t>(&idroid_tls_entry);
      uint32_t back;
      if (!encode_b(address + 36, pc, &back)) return false;
      memcpy(dest, idroid_tls_thunk, sizeof idroid_tls_thunk);
      memcpy(dest + 36, &back, 4);
      memcpy(dest + 40, &entry, 8);
      memcpy(dest + 48, &pc, 8);
    }
    __builtin___clear_cache(static_cast<char*>(mem), static_cast<char*>(mem) + tramp_len);
    if (mprotect(mem, tramp_len, PROT_READ | PROT_EXEC) != 0) return false;
    vm::mark(tramp, tramp_len, true);
    return true;
  }
#endif
  auto* w = reinterpret_cast<uint32_t*>(tramp);
  constexpr uint32_t kOffTmp15 = static_cast<uint32_t>(__builtin_offsetof(ThreadHost, tmp_x15));
  constexpr uint32_t kOffTmp16 = static_cast<uint32_t>(__builtin_offsetof(ThreadHost, tmp_x16));
  constexpr uint32_t kOffFastPc = static_cast<uint32_t>(__builtin_offsetof(ThreadHost, fast_uc) +
                                                        __builtin_offsetof(ucontext_t, uc_mcontext) +
                                                        __builtin_offsetof(mcontext_t, pc));
  uint32_t imm_adr = static_cast<uint32_t>(pc_table_off - 4);
  w[0] = 0xF9000000u | ((kOffTmp15 / 8) << 10) | (17u << 5) | 15u;  // str x15, [x17, #TH_TMP15]
  w[1] = 0x10000000u | ((imm_adr & 3u) << 29) | (((imm_adr >> 2) & 0x7FFFFu) << 5) | 15u;  // adr x15, pc_table
  w[2] = 0xF87079F0u;  // ldr x16, [x15, x16, lsl #3]
  w[3] = 0xF9000000u | ((kOffFastPc / 8) << 10) | (17u << 5) | 16u;  // str x16, [x17, #TH_FAST_PC]
  w[4] = 0x58000000u | (2u << 5) | 16u;  // ldr x16, [pc, #8] (+0x18)
  w[5] = 0xD61F0200u;  // br x16
  uint64_t host_entry = reinterpret_cast<uint64_t>(&idroid_fast_svc_entry);
  memcpy(reinterpret_cast<void*>(tramp + 0x18), &host_entry, 8);

  for (size_t i = 0; i < sites.size(); ++i) {
    uint64_t t_addr = tramp + 0x20 + i * 16;
    uint32_t* tw = reinterpret_cast<uint32_t*>(t_addr);
    tw[0] = kMrsTpidrEl0 | 17u;  // mrs x17, tpidr_el0
    tw[1] = 0xF9000000u | ((kOffTmp16 / 8) << 10) | (17u << 5) | 16u;  // str x16, [x17, #TH_TMP16]
    tw[2] = 0xD2800000u | (static_cast<uint32_t>(i) << 5) | 16u;  // movz x16, #i
    if (!encode_b(t_addr + 12, tramp, &tw[3])) {
      munmap(mem, tramp_len);
      return false;
    }
    uint64_t ret_pc = sites[i] + 4;
    memcpy(reinterpret_cast<void*>(tramp + pc_table_off + i * 8), &ret_pc, 8);
  }

  __builtin___clear_cache(reinterpret_cast<char*>(tramp), reinterpret_cast<char*>(tramp + tramp_len));
  if (mprotect(mem, tramp_len, PROT_READ | PROT_EXEC) != 0) {
    munmap(mem, tramp_len);
    return false;
  }
  vm::mark(tramp, tramp_len, true);
  return true;
}

void patch_pages_words(std::vector<std::pair<uint64_t, uint32_t>>& patches) {
  if (patches.empty()) return;
  std::sort(patches.begin(), patches.end());
  uint8_t page_buf[vm::kPage];
  for (size_t i = 0; i < patches.size();) {
    uint64_t page = vm::round_down(patches[i].first);
    memcpy(page_buf, reinterpret_cast<const void*>(page), vm::kPage);
    size_t j = i;
    while (j < patches.size() && vm::round_down(patches[j].first) == page) {
      uint64_t off = patches[j].first - page;
      memcpy(page_buf + off, &patches[j].second, 4);
      ++j;
    }
    if (!vm::write_code(page, page_buf, vm::kPage))
      fatal("fast-svc patch page %#llx: %s", (unsigned long long)page, strerror(errno));
    i = j;
  }
}

// Rewrites `mrs xN, tpidr_el0` -> `mov xN, xzr` (so TPIDR_EL0 can hold ThreadHost* in
// guest mode) and redirects `svc #0x80` in libsystem_kernel.dylib and in-cache dyld to
// userspace trampolines, bypassing seccomp/SIGSYS on >99% of guest traps.
void patch_shared_cache_fast_svc() {
  const uint64_t base = g_cache.base;
  if (!base) return;
  uint32_t images[2];  // imagesOffset, imagesCount
  memcpy(images, reinterpret_cast<const void*>(base + 0x1c0), sizeof images);
  if (images[1] > 20000) return;

  std::vector<std::pair<uint64_t, uint32_t>> word_patches;
  size_t total_svc = 0, total_tpidr = 0;

  for (uint32_t idx = 0; idx < images[1]; ++idx) {
    struct { uint64_t address, mod_time, inode; uint32_t path_offset, pad; } info;
    memcpy(&info, reinterpret_cast<const void*>(base + images[0] + idx * sizeof info), sizeof info);
    const char* name = reinterpret_cast<const char*>(base + info.path_offset);
    // macOS IOKit's IOConnectTrap entry points use an in-framework Darwin SVC.
    const bool iokit_svc = g_macos &&
        strcmp(name, "/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit") == 0;
    bool do_svc = (strcmp(name, "/usr/lib/system/libsystem_kernel.dylib") == 0 ||
                   strcmp(name, "/usr/lib/dyld") == 0);
    bool do_tpidr = do_svc ||
                    strcmp(name, "/usr/lib/system/libsystem_malloc.dylib") == 0 ||
                    strcmp(name, "/usr/lib/system/libdispatch.dylib") == 0 ||
                    strcmp(name, "/usr/lib/system/libsystem_pthread.dylib") == 0;
    if (!do_svc && !do_tpidr && !iokit_svc && g_native_root.empty()) continue;

    uint32_t mh[8];
    memcpy(mh, reinterpret_cast<const void*>(info.address), sizeof mh);
    if (mh[0] != 0xFEEDFACF || mh[5] > (1u << 20)) continue;
    const uint8_t* cmds = reinterpret_cast<const uint8_t*>(info.address + 32);

    std::vector<uint64_t> svc_sites;
    for (uint32_t at = 0, k = 0; k < mh[4] && at + 8 <= mh[5]; ++k) {
      uint32_t cmd = rd<uint32_t>(cmds + at), len = rd<uint32_t>(cmds + at + 4);
      if (len < 8 || len > mh[5] - at) break;
      if (cmd == 0x19 && len >= 72) {  // LC_SEGMENT_64
        uint32_t initprot = rd<uint32_t>(cmds + at + 60);
        uint32_t nsects = rd<uint32_t>(cmds + at + 64);
        if (initprot & 4) {
          for (uint32_t s = 0; s < nsects && 72 + (s + 1) * 80ull <= len; ++s) {
            const uint8_t* sect = cmds + at + 72 + s * 80;
            uint64_t saddr = rd<uint64_t>(sect + 32);
            uint64_t ssize = rd<uint64_t>(sect + 40);
            uint32_t sflags = rd<uint32_t>(sect + 64);
            if (!(sflags & 0x80000400u) || ssize < 4) continue;
            const auto* w = reinterpret_cast<const uint32_t*>(saddr);
            uint64_t nw = ssize / 4;
            for (uint64_t i = 0; i < nw; ++i) {
              uint32_t insn = w[i];
              if (!g_native_root.empty() && (insn & kMrsTpidrMask) == 0xd53bd060u) {
                word_patches.emplace_back(saddr + i * 4, 0xaa1203e0u | (insn & 31u));
                ++total_tpidr;
              } else if (do_tpidr && (insn & kMrsTpidrMask) == kMrsTpidrEl0) {
                word_patches.emplace_back(saddr + i * 4, kMovFromXzr | (insn & 31u));
                ++total_tpidr;
              } else if ((do_svc || iokit_svc) && insn == kSvcInsn) {
                if (iokit_svc) ILOG(kLoad, "macOS IOKit SVC at %#llx",
                                    static_cast<unsigned long long>(saddr + i * 4));
                if (g_fast_svc && (!g_tls_svc || !strcmp(name, "/usr/lib/system/libsystem_kernel.dylib")) &&
                    i + 1 < nw && is_safe_svc_next(w[i + 1]))
                  svc_sites.push_back(saddr + i * 4);
                else if (g_breakpoint_svc)
                  word_patches.emplace_back(saddr + i * 4, kGuestSvcBreak);
              }
            }
          }
        }
      }
      at += len;
    }

    if (!svc_sites.empty()) {
      uint64_t tramp_len = vm::round_up(g_tls_svc ? svc_sites.size() * 56 : 0x20 + svc_sites.size() * 24);
      uint64_t tramp = alloc_trampoline_near(svc_sites.front(), svc_sites.back() + 4, tramp_len);
      if (tramp && emit_svc_trampoline(tramp, tramp_len, svc_sites)) {
        if (g_nro_ranges < kMaxRoRanges) {
          g_ro_ranges[g_nro_ranges++] = {tramp, tramp + tramp_len};
        } else {
          g_cache_overflow = true;
        }
        for (size_t i = 0; i < svc_sites.size(); ++i) {
          uint32_t b_insn = 0;
          const uint64_t target = tramp + (g_tls_svc ? i * 56 : 0x20 + i * 16);
          if (encode_b(svc_sites[i], target, &b_insn)) {
            word_patches.emplace_back(svc_sites[i], b_insn);
            ++total_svc;
          } else if (g_breakpoint_svc) {
            word_patches.emplace_back(svc_sites[i], kGuestSvcBreak);
          }
        }
      } else if (g_breakpoint_svc) {
        for (auto site : svc_sites) word_patches.emplace_back(site, kGuestSvcBreak);
        if (tramp && g_tls_svc) mprotect(reinterpret_cast<void*>(tramp), tramp_len, PROT_NONE);
        ILOG(kLoad, "fast-svc: no trampoline for %s (%zu sites)", name, svc_sites.size());
      }
    }
  }

  patch_pages_words(word_patches);
  ILOG(kLoad, "fast-svc: patched %zu svc + %zu tpidr_el0 sites in shared cache", total_svc, total_tpidr);
}

}  // namespace

namespace {
struct KnownFile { uint64_t dev, ino; char path[256]; };
KnownFile g_known[16];
int g_nknown;
}  // namespace

void register_file(uint64_t dev, uint64_t ino, const char* guest_path) {
  if (g_nknown < 16) {
    g_known[g_nknown] = {dev, ino, {}};
    snprintf(g_known[g_nknown].path, sizeof g_known[0].path, "%s", guest_path);
    ++g_nknown;
  }
}

const char* known_path(uint64_t dev, uint64_t ino) {
  for (int i = 0; i < g_nknown; ++i)
    if (static_cast<uint32_t>(g_known[i].dev) == static_cast<uint32_t>(dev) && g_known[i].ino == ino)
      return g_known[i].path;
  return nullptr;
}

bool cache_descriptor(int fd) { return fd >= 0 && fd == g_pac_snapshot; }

void set_native_cache(const char* root) {
  if (!isa_compat::uses_native_pauth() || isa_compat::uses_rewritten_pauth() || !root || !*root)
    fatal("native cache requires native PAC");
  g_native_root = root;
  FILE* input = fopen((g_native_root + "/inputs.txt").c_str(), "r");
  if (!input) fatal("native cache manifest missing");
  char kind[10], name[128], hash[65];
  unsigned long long size;
  while (fscanf(input, "%9s %127s %llu %64[0-9a-f]", kind, name, &size, hash) == 4) {
    bool side = !strcmp(kind, "original");
    if ((!side && strcmp(kind, "base")) || !size || strlen(hash) != 64 ||
        strchr(name, '/') || (!is_cache_file(name) && strcmp(name, "dyld")) ||
        !g_native_files.emplace(name, std::make_pair(side, size)).second)
      fatal("invalid native cache manifest");
  }
  if (!feof(input) || g_native_files.size() != 83 || !g_native_files.count("dyld") || !g_native_files.find("dyld")->second.first)
    fatal("incomplete native cache manifest");
  fclose(input);
  ILOG(kLoad, "native PAC inputs: %zu", g_native_files.size());
}

void configure_macos_cache() {
  static constexpr const char* dirs[] = {
    "/System/Cryptexes/OS/System/Library/dyld",
    "/System/Library/dyld",
  };
  char guest[path::kMax];
  char host[path::kMax];
  for (const char* dir : dirs) {
    snprintf(guest, sizeof guest, "%s/%s", dir, kCacheName);
    if (path::resolve(guest, true, host) == 0 && access(host, R_OK) == 0) {
      g_boot_cache_dir = dir;
      g_macos = true;
      ILOG(kLoad, "macOS cache: %s", guest);
      return;
    }
  }
  fatal("macOS arm64e shared cache missing under the System or Cryptex dyld directory");
}

bool macos_profile() { return g_macos; }
bool native_block_abi() { return g_native_block_abi; }

const char* shared_cache_dir() { return g_boot_cache_dir; }

void map_shared_cache(const char* guest_dir) {
#if defined(__OHOS__)
  g_shared_cache_text.clear();
#endif
  g_nknown = 0;
  g_cache = SharedCache{};
  g_native_block_abi = false;
  g_nwr_files = 0;
  if (g_pac_snapshot >= 0) {
    close(g_pac_snapshot);
    g_pac_snapshot = -1;
  }
  g_nwr_maps = 0;
  g_nro_ranges = 0;
  g_cache_ready = false;
  g_cache_overflow = false;
  snprintf(g_cache_dir, sizeof g_cache_dir, "%s", guest_dir);
  int length = snprintf(g_cache_path, sizeof g_cache_path, "%s/%s", guest_dir, kCacheName);
  if (length < 0 || static_cast<size_t>(length) >= sizeof g_cache_path)
    fatal("shared cache guest path too long");
  char host[path::kMax];
  if (path::resolve(guest_dir, true, host) != 0) fatal("cache dir %s", guest_dir);
  DIR* d = opendir(host);
  if (!d) fatal("cache dir %s: %s", host, strerror(errno));
  char main_path[path::kMax];
  snprintf(main_path, sizeof main_path, "%s/dyld_shared_cache_arm64e", host);
  g_slides = {};
  select_native_input(kCacheName, main_path);
  map_cache_file(main_path, true);
  if (!g_cache.base) fatal("no shared cache at %s", main_path);
  while (dirent* e = readdir(d)) {
    if (!is_cache_file(e->d_name) || strcmp(e->d_name, "dyld_shared_cache_arm64e") == 0) continue;
    char p[path::kMax];
    snprintf(p, sizeof p, "%s/%s", host, e->d_name);
    select_native_input(e->d_name, p);
    map_cache_file(p, false);
  }
  closedir(d);
  if (!g_native_root.empty()) {
    ILOG(kLoad, "native PAC slides: maps %llu plain %llu code %llu data %llu",
         (unsigned long long)g_slides.maps, (unsigned long long)g_slides.plain,
         (unsigned long long)g_slides.code, (unsigned long long)g_slides.data);
    if (g_slides.maps != 14 || g_slides.plain != 19118997 || g_slides.code != 6633080 ||
        g_slides.data != 5065652) fatal("slide counts differ from offline 26B131 inventory");
  }
  if (!g_macos && gpu::present()) restore_metal_compositor();
  patch_shared_cache_fast_svc();
  make_dynamic_region(guest_dir);
  if (g_cache.dynamic_offset && g_cache.dynamic_size) {
    uint64_t daddr = g_cache.base + g_cache.dynamic_offset;
    uint64_t dlen = vm::round_up(g_cache.dynamic_size);
    if ((daddr & (vm::kPage - 1)) == 0 && g_nro_ranges < kMaxRoRanges) {
      g_ro_ranges[g_nro_ranges++] = {daddr, daddr + dlen};
    } else {
      g_cache_overflow = true;
    }
  }
  if (!g_cache_overflow && g_nro_ranges > 0) {
    std::sort(g_ro_ranges, g_ro_ranges + g_nro_ranges,
              [](const vm::Range& a, const vm::Range& b) { return a.lo < b.lo; });
    int merged = 0;
    for (int i = 0; i < g_nro_ranges; ++i) {
      if (merged > 0 && g_ro_ranges[i].lo <= g_ro_ranges[merged - 1].hi) {
        if (g_ro_ranges[i].hi > g_ro_ranges[merged - 1].hi)
          g_ro_ranges[merged - 1].hi = g_ro_ranges[i].hi;
      } else {
        g_ro_ranges[merged++] = g_ro_ranges[i];
      }
    }
    g_nro_ranges = merged;
    bool overlap = false;
    for (int m = 0; m < g_nwr_maps && !overlap; ++m) {
      uint64_t mlo = g_wr_maps[m].addr, mhi = mlo + vm::round_up(g_wr_maps[m].size);
      for (int r = 0; r < g_nro_ranges; ++r) {
        if (mlo < g_ro_ranges[r].hi && g_ro_ranges[r].lo < mhi) { overlap = true; break; }
      }
    }
    if (!overlap) {
      build_snapshot();
      vm::set_ro_cache_ranges(g_ro_ranges, g_nro_ranges);
      g_cache_ready = true;
    }
  }
  ILOG(kLoad, "shared cache base %#llx size %#llx dyld %#llx entry %#llx (ro %d ranges, wr %d maps/%d files)",
       (unsigned long long)g_cache.base, (unsigned long long)g_cache.size,
       (unsigned long long)g_cache.dyld_mh, (unsigned long long)g_cache.dyld_entry,
       g_nro_ranges, g_nwr_maps, g_nwr_files);
}

void reset_and_map_shared_cache(const char* guest_dir) {
  if (g_cache_ready && !vm::ro_cache_dirty() && strcmp(guest_dir, g_cache_dir) == 0) {
    vm::reset_keeping(g_ro_ranges, g_nro_ranges);
    g_slides = {};
    g_nknown = 0;
    register_file(g_cache.dev, g_cache.ino, g_cache_path);
    if (restore_snapshot()) {
      ILOG(kLoad, "native PAC snapshot reused %d maps", g_nwr_maps);
      return;
    }
    for (int f = 0; f < g_nwr_files; ++f) {
      int fd = open(g_wr_files[f], O_RDONLY | O_CLOEXEC);
      if (fd < 0) fatal("open %s: %s", g_wr_files[f], strerror(errno));
      for (int m = 0; m < g_nwr_maps; ++m) {
        if (g_wr_maps[m].file_idx != f) continue;
        const WrMap& wm = g_wr_maps[m];
        void* r = mmap(reinterpret_cast<void*>(wm.addr), wm.size, to_host_prot(wm.init_prot),
                       MAP_PRIVATE | MAP_FIXED, fd, static_cast<off_t>(wm.file_off));
        if (r == MAP_FAILED)
          fatal("remap %s @%#llx: %s", g_wr_files[f], (unsigned long long)wm.addr, strerror(errno));
        if (!g_native_root.empty() &&
            !native_cache::rebase(fd, wm.addr, wm.size, wm.file_off, to_host_prot(wm.init_prot), g_slides))
          fatal("native PAC slide failed on exec");
        vm::mark(wm.addr, wm.size, true);
      }
      close(fd);
    }
    if (!g_native_root.empty() &&
        (g_slides.maps != 14 || g_slides.plain != 19118997 || g_slides.code != 6633080 ||
         g_slides.data != 5065652)) fatal("incomplete native PAC slides after exec");
    ILOG(kLoad, "shared cache reused (%d ro ranges kept, %d wr maps from %d files)",
         g_nro_ranges, g_nwr_maps, g_nwr_files);
    return;
  }
  vm::reset();
  vm::clear_ro_cache_dirty();
  map_shared_cache(guest_dir);
}

void rewrite_tpidrro(uint64_t addr, uint64_t len) {
  // mrs xN, tpidrro_el0 -> mov xN, x18 (guest thread pointer lives in x18);
  // mrs xN, tpidr_el0   -> mov xN, xzr (guest CPU 0; TPIDR_EL0 holds ThreadHost*).
  auto* w = reinterpret_cast<uint32_t*>(addr);
  uint64_t n = len / 4, hits = 0;
  for (uint64_t i = 0; i < n; ++i) {
    if ((w[i] & 0xFFFFFFE0u) == 0xD53BD060u) {
      w[i] = 0xAA1203E0u | (w[i] & 31);
      ++hits;
    } else if ((w[i] & kMrsTpidrMask) == kMrsTpidrEl0) {
      w[i] = kMovFromXzr | (w[i] & 31);
      ++hits;
    }
  }
  if (hits) {
    __builtin___clear_cache(reinterpret_cast<char*>(addr), reinterpret_cast<char*>(addr + len));
    ILOG(kLoad, "rewrote %llu tpidr reads at %#llx", (unsigned long long)hits, (unsigned long long)addr);
  }
}

static int map_macho(const char* guest_path, uint32_t filetype, Image* out) {
  char host[path::kMax];
  if (int e = path::resolve(guest_path, true, host)) return e;
  if (filetype == 7 && !path::image_guest_path(host)) select_native_input("dyld", host);
  int fd = open(host, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return darwin::err(errno);
  struct stat st;
  if (fstat(fd, &st) != 0) { close(fd); return 8; }
  uint8_t hdr[32];
  if (pread(fd, hdr, 32, 0) != 32 || rd<uint32_t>(hdr) != 0xFEEDFACF ||
      rd<uint32_t>(hdr + 4) != 0x0100000C || rd<uint32_t>(hdr + 12) != filetype) {
    close(fd);
    return 8;  // ENOEXEC
  }
  uint32_t ncmds = rd<uint32_t>(hdr + 16), sizeofcmds = rd<uint32_t>(hdr + 20);
  uint8_t* cmds = static_cast<uint8_t*>(alloca(sizeofcmds));
  if (pread(fd, cmds, sizeofcmds, 32) != static_cast<ssize_t>(sizeofcmds)) { close(fd); return 8; }
  uint64_t mh = 0, entry = 0, main_offset = 0;
  const long host_page = sysconf(_SC_PAGESIZE);
  // dyld is linked at 0: slide it to a free range above the executable, as XNU does.
  uint64_t slide = 0, dyld_tramp = 0;
  if (filetype == 7) {
    uint64_t total = 0;
    for (uint32_t i = 0, off = 0; i < ncmds; ++i) {
      if (rd<uint32_t>(cmds + off) == 0x19) {
        uint64_t end = rd<uint64_t>(cmds + off + 24) + rd<uint64_t>(cmds + off + 32);
        if (end > total) total = end;
      }
      off += rd<uint32_t>(cmds + off + 4);
    }
    uint64_t aligned_total = vm::round_up(total);
    slide = vm::allocate(aligned_total + vm::kPage, 0x104000000ull);
    if (!slide) { close(fd); return 12; }
    dyld_tramp = slide + aligned_total;
  }
  for (uint32_t i = 0, off = 0; i < ncmds; ++i) {
    uint32_t cmd = rd<uint32_t>(cmds + off), size = rd<uint32_t>(cmds + off + 4);
    if (cmd == 0x5 /* LC_UNIXTHREAD */ && rd<uint32_t>(cmds + off + 8) == 6 /* ARM_THREAD_STATE64 */) {
      entry = rd<uint64_t>(cmds + off + 16 + 32 * 8) + slide;  // pc after x0..x28, fp, lr, sp
    }
    if (cmd == 0x1b /* LC_UUID */ && size == 24 && off <= sizeofcmds && size <= sizeofcmds - off)
      memcpy(out->uuid, cmds + off + 8, sizeof out->uuid);
    if (cmd == 0x80000028 /* LC_MAIN */ && size >= 24)
      main_offset = rd<uint64_t>(cmds + off + 8);
    if (cmd == 0x19 /* LC_SEGMENT_64 */) {
      const uint8_t* c = cmds + off;
      char name[17] = {};
      memcpy(name, c + 8, 16);
      uint64_t vmaddr = rd<uint64_t>(c + 24) + slide, vmsize = rd<uint64_t>(c + 32);
      uint64_t fileoff = rd<uint64_t>(c + 40), filesize = rd<uint64_t>(c + 48);
      uint32_t initprot = rd<uint32_t>(c + 60);
      if (vmsize && vmaddr >= vm::kGuestLo) {
        if (!vm::range_in_guest(vmaddr, vmsize)) { close(fd); return 8; }
        uint64_t mapped = 0;
        if (filesize) {
          mapped = (filesize + host_page - 1) & ~(host_page - 1);
          int prot = to_host_prot(initprot) | (initprot ? PROT_READ : 0);
          void* r;
#if defined(__OHOS__)
          if (initprot & 4)
            r = copy_executable(vmaddr, mapped, fd, fileoff, filesize);
          else
#endif
            r = mmap(reinterpret_cast<void*>(vmaddr), mapped, prot | PROT_WRITE,
                     MAP_PRIVATE | MAP_FIXED, fd, static_cast<off_t>(fileoff));
          if (r == MAP_FAILED) {
            const int error = errno;
            logf("map %s %s: %s", guest_path, name, strerror(error));
            close(fd);
            return darwin::err(error);
          }
          if (mapped > filesize) memset(reinterpret_cast<void*>(vmaddr + filesize), 0, mapped - filesize);
          if (initprot & 4) {
            rewrite_tpidrro(vmaddr, filesize);
            if ((g_fast_svc || g_breakpoint_svc) && filetype == 7 && dyld_tramp) {
              // Rewrite standalone /usr/lib/dyld's svc #0x80 sites to the adjacent trampoline page.
              auto* w = reinterpret_cast<uint32_t*>(vmaddr);
              uint64_t nw = filesize / 4;
              std::vector<uint64_t> sites;
              for (uint64_t k = 0; k < nw; ++k) {
                if (w[k] != kSvcInsn) continue;
                if (g_fast_svc && !g_tls_svc && k + 1 < nw && is_safe_svc_next(w[k + 1]))
                  sites.push_back(vmaddr + k * 4);
                else if (g_breakpoint_svc)
                  w[k] = kGuestSvcBreak;
              }
              constexpr size_t kMaxOnePage = (vm::kPage - 0x20) / 24;
              if (!sites.empty() && sites.size() <= kMaxOnePage &&
                  emit_svc_trampoline(dyld_tramp, vm::kPage, sites)) {
                for (size_t k = 0; k < sites.size(); ++k) {
                  uint32_t b_insn = 0;
                  if (encode_b(sites[k], dyld_tramp + 0x20 + k * 16, &b_insn)) {
                    *reinterpret_cast<uint32_t*>(sites[k]) = b_insn;
                  }
                }
                __builtin___clear_cache(reinterpret_cast<char*>(vmaddr),
                                        reinterpret_cast<char*>(vmaddr + filesize));
                ILOG(kLoad, "fast-svc: patched %zu svc sites in dyld @%#llx", sites.size(),
                     (unsigned long long)dyld_tramp);
                dyld_tramp = 0;  // consumed
              }
            }
          }
          if (initprot & 4)
            __builtin___clear_cache(static_cast<char*>(r), static_cast<char*>(r) + mapped);
          if (mprotect(r, mapped, prot) != 0) {
            const int error = errno;
            logf("protect %s %s: %s", guest_path, name, strerror(error));
            close(fd);
            return darwin::err(error);
          }
          if (fileoff == 0) mh = vmaddr;
        }
        if (vmsize > mapped) {
          void* r = mmap(reinterpret_cast<void*>(vmaddr + mapped), vmsize - mapped,
                         to_host_prot(initprot), MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
          if (r == MAP_FAILED) { close(fd); return darwin::err(errno); }
        }
        vm::mark(vmaddr, vmsize, true);
        ILOG(kLoad, "exe %s %#llx+%#llx prot %u", name, (unsigned long long)vmaddr,
             (unsigned long long)vmsize, initprot);
      }
    }
    off += size;
  }
  // Bind the digest to the file descriptor of this exec, not a later
  // lookup of the same pathname. Never publish a hash for modified pages.
  if (mh && filetype == 2 && g_macos)
    out->has_cdhash = image_identity(fd, &st, out->cdhash, &out->names);
  close(fd);
  if (!mh) return 8;
  if (!entry && main_offset && main_offset < static_cast<uint64_t>(st.st_size) &&
      vm::range_in_guest(mh, main_offset + 4))
    entry = mh + main_offset;
  out->mh = mh;
  out->entry = entry;
  const uint32_t dev = static_cast<uint32_t>(trap::volume_dev(host));
  register_file(dev, st.st_ino, guest_path);
  out->dev = dev;
  out->ino = st.st_ino;
  return 0;
}

int map_executable(const char* guest_path, Image* out) { return map_macho(guest_path, 2, out); }
int map_dylinker(const char* guest_path, Image* out) { return map_macho(guest_path, 7, out); }

uint64_t build_stack(const Image& exe, const char* guest_path, int argc, const char* const* argv,
                     const char* const* envp, uint64_t* stack_lo, uint64_t* stack_hi, uint32_t main_thread_port) {
  // iOS: a 1 MiB main stack just below the shared region's neighbourhood; we take 8 MiB.
  constexpr uint64_t kSize = 8 << 20;
  constexpr uint64_t kTop = 0x170000000ull;
  uint64_t lo = kTop - kSize;
  if (!vm::is_free(lo - vm::kPage, kSize + vm::kPage)) fatal("stack range taken");
  vm::mark(lo - vm::kPage, kSize + vm::kPage, true);  // guard page stays PROT_NONE
  if (mmap(reinterpret_cast<void*>(lo), kSize, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED)
    fatal("stack: %s", strerror(errno));
  *stack_lo = lo;
  *stack_hi = kTop;

  uint64_t rnd[6];
  getrandom(rnd, sizeof rnd, 0);
  char apple[12][160];
  int napple = 0;
  snprintf(apple[napple++], 160, "executable_path=%s", guest_path);
  snprintf(apple[napple++], 160, "ptr_munge=0x%llx", (unsigned long long)rnd[0]);
  snprintf(apple[napple++], 160, "main_stack=0x%llx,0x%llx,0x%llx,0x%llx",
           (unsigned long long)kTop, (unsigned long long)kSize, (unsigned long long)lo, 0ull);
  snprintf(apple[napple++], 160, "executable_file=0x%llx,0x%llx", (unsigned long long)exe.dev,
           (unsigned long long)exe.ino);
  snprintf(apple[napple++], 160, "dyld_file=0x%llx,0x%llx", (unsigned long long)g_cache.dev,
           (unsigned long long)g_cache.ino);
  if (g_macos) {
    // Match the validated mapped image used by csops. Do not advertise
    // a digest when the executable has no valid CodeDirectory pages.
    if (exe.has_cdhash) {
      char* entry = apple[napple++];
      int pos = snprintf(entry, 160, "executable_cdhash=");
      for (uint8_t byte : exe.cdhash)
        pos += snprintf(entry + pos, 160 - pos, "%02x", unsigned(byte));
    }
  } else {
    snprintf(apple[napple++], 160, "executable_cdhash=%040llx", 0ull);
  }
  snprintf(apple[napple++], 160, "executable_boothash=%040llx", 0ull);
  snprintf(apple[napple++], 160, "arm64e_abi=os");
  snprintf(apple[napple++], 160, "th_port=0x%x", main_thread_port);
  snprintf(apple[napple++], 160, "stack_guard=0x%llx", (unsigned long long)(rnd[1] & ~0xFFull));
  snprintf(apple[napple++], 160, "malloc_entropy=0x%llx,0x%llx", (unsigned long long)rnd[2],
           (unsigned long long)rnd[3]);

  int nenv = 0;
  while (envp && envp[nenv]) ++nenv;

  // Strings at the top, then the pointer block below them.
  uint64_t sp = kTop;
  auto push_str = [&](const char* s) {
    size_t n = strlen(s) + 1;
    sp -= n;
    memcpy(reinterpret_cast<void*>(sp), s, n);
    return sp;
  };
  uint64_t* ptrs = static_cast<uint64_t*>(alloca(sizeof(uint64_t) * (argc + nenv + napple + 8)));
  int np = 0;
  ptrs[np++] = exe.mh;
  ptrs[np++] = static_cast<uint64_t>(argc);
  for (int i = 0; i < argc; ++i) ptrs[np++] = push_str(argv[i]);
  ptrs[np++] = 0;
  for (int i = 0; i < nenv; ++i) ptrs[np++] = push_str(envp[i]);
  ptrs[np++] = 0;
  for (int i = 0; i < napple; ++i) ptrs[np++] = push_str(apple[i]);
  ptrs[np++] = 0;
  sp &= ~15ull;
  sp -= np * 8;
  sp &= ~15ull;
  memcpy(reinterpret_cast<void*>(sp), ptrs, np * 8);
  return sp;
}

}  // namespace idroid::loader
