// SPDX-License-Identifier: GPL-3.0-or-later

#include "loader.h"
#include "stack_layout.h"
#include "image_cdhash.h"
#include "host_memory.h"
#include "native_cache.h"
#include "mac_cxx.h"
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
#include "mac_fault_trace.h"
#endif
#include "mac_tlv.h"
#include "mac_cache_data.h"
#include "mac_snapshot.h"
#include "mac_pressure.h"
#include "mac_host_memory.h"
#if defined(__OHOS__)
#include "mac_lazy_cache.h"
#include <sys/uio.h>
#endif
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include "mac_cfstring.h"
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
#include <atomic>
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
#include "mac_reuse.h"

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
#if defined(__OHOS__) && !defined(NDEBUG)
cache_data::CacheSurvey cache_survey;
#endif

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
// keys and fixed guest addresses. Take a single pristine, read-only snapshot
// before entering dyld. MAP_PRIVATE gives each exec independent dirty pages.
int g_pac_snapshot = -1;
uint64_t g_snapshot_ino = 0;
unsigned g_snapshot_major = 0, g_snapshot_minor = 0;
#if defined(__OHOS__)
lazy_cache::SharedTable* g_lazy_table = nullptr;
lazy_cache::LocalState g_lazy_local{};
#endif
bool restore_snapshot() {
  if (g_pac_snapshot < 0) return false;
#if defined(__OHOS__)
  const bool lazy_snap_ro = g_lazy_table && g_lazy_table->snap_ro_enabled != 0;
#else
  const bool lazy_snap_ro = false;
#endif
  for (int i = 0; i < g_nwr_maps; ++i) {
    const auto& m = g_wr_maps[i];
    if (lazy_snap_ro && (m.init_prot & 3) == 1) {
      vm::mark(m.addr, m.size, true);
      continue;
    }
    void* dst = reinterpret_cast<void*>(m.addr);
    if (reuse::map(dst, m.size, int(m.init_prot) & 3, MAP_PRIVATE | MAP_FIXED | MAP_NORESERVE,
             g_pac_snapshot, off_t(m.snapshot_offset)) != dst)
      fatal("remap PAC snapshot: %s", strerror(errno));
    vm::mark(m.addr, m.size, true);
  }
  return true;
}

// Only for a freshly truncated memfd. Leave complete all-zero host pages
// sparse. Never discard a page from a snapshot that is already in use.
size_t fill_snapshot(uint8_t* dst, const uint8_t* src, size_t len) {
  static constexpr uint8_t zero[4096]{};
  size_t skipped=0, i=0;
  for (;len-i>=sizeof zero;i+=sizeof zero) {
    if (!memcmp(src+i,zero,sizeof zero)) skipped+=sizeof zero;
    else memcpy(dst+i,src+i,sizeof zero);
  }
  if (len>i) memcpy(dst+i,src+i,len-i);
  return skipped;
}

void build_memory_snapshot(uint64_t size) {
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
  uint64_t skipped=0;
  for (int i = 0; i < g_nwr_maps; ++i) {
    const auto& m = g_wr_maps[i];
    skipped+=fill_snapshot(bytes+m.snapshot_offset,reinterpret_cast<const uint8_t*>(m.addr),m.size);
  }
  munmap(bytes, size);
  ILOG(kLoad,"macOS desktop cache sparse KiB=%llu total KiB=%llu",
       (unsigned long long)(skipped>>10),(unsigned long long)(size>>10));
  constexpr int add_seals = 1033, all_seals = 15;  // SEAL | SHRINK | GROW | WRITE
  int sealed;
  for (unsigned attempt = 0;; ++attempt) {
    sealed = fcntl(fd, add_seals, all_seals);
    if (sealed == 0 || attempt >= 4 || (errno != EBUSY && errno != EINTR)) break;
    usleep(10000u << attempt);
  }
  if (sealed == 0) g_pac_snapshot = fcntl(fd, F_DUPFD_CLOEXEC, 1024);
  if (g_pac_snapshot < 0) ILOG(kLoad, "native PAC snapshot seal=%d errno=%d", sealed, errno);
  close(fd);
}

void build_snapshot() {
  if (g_native_root.empty() || !g_nwr_maps) return;
  uint64_t size = 0;
  for (int i = 0; i < g_nwr_maps; ++i) {
    auto& m = g_wr_maps[i];
    if ((m.init_prot & ~3u) || m.size>UINT64_MAX-size) return;
    m.snapshot_offset = size;
    size += m.size;
  }
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
  const char* enabled=getenv("MINE_TEST_FILE_SNAPSHOT");
  if (g_macos && getenv("MINE_TEST_VIRTUAL_DISPLAY") && enabled && !strcmp(enabled,"1")) {
    cache_data::FileSnapshot file;
    uint64_t skipped=0;
    bool ok=file.create(path::shm_dir(),size);
    for (int i=0;ok && i<g_nwr_maps;++i) {
      const auto& m=g_wr_maps[i];
      ok=file.append(reinterpret_cast<const uint8_t*>(m.addr),m.snapshot_offset,m.size,skipped);
    }
    if (ok) g_pac_snapshot=file.finish();
    ILOG(kLoad,"macOS desktop snapshot file=%d sizeKiB=%llu sparseKiB=%llu errno=%d",
         int(g_pac_snapshot>=0),(unsigned long long)(size>>10),(unsigned long long)(skipped>>10),
         g_pac_snapshot>=0 ? 0 : errno);
  }
#endif
  if (g_pac_snapshot<0) build_memory_snapshot(size);
  if (restore_snapshot()) {
    ILOG(kLoad, "native PAC snapshot ready %llu bytes", (unsigned long long)size);
    // Some OHOS devices do not return stat information for a memfd.
    // Record the kernel's identity for our just-mapped private snapshot
    // before any guest code runs. Compare subsequent VMAs in the same namespace.
    g_snapshot_ino = 0;
    if (FILE* maps = fopen("/proc/self/maps", "r")) {
      char line[512];
      while (fgets(line, sizeof line, maps)) {
        unsigned long long begin, end, offset, ino;
        unsigned maj, min;
        char perms[5];
        if (sscanf(line, "%llx-%llx %4s %llx %x:%x %llu", &begin, &end, perms,
                   &offset, &maj, &min, &ino) != 7 || begin != g_wr_maps[0].addr ||
            end - begin < g_wr_maps[0].size || perms[3] != 'p' || offset != 0 || !ino) continue;
        g_snapshot_ino = ino;
        g_snapshot_major = maj;
        g_snapshot_minor = min;
        break;
      }
      fclose(maps);
    }
  }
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
  void* mapping = reuse::map(reinterpret_cast<void*>(addr), rounded, PROT_READ | PROT_WRITE,
                       (shared ? MAP_SHARED : MAP_PRIVATE) | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
  if (mapping == MAP_FAILED) return MAP_FAILED;
  auto* dest = static_cast<uint8_t*>(mapping);
  for (size_t done = 0; done < bytes;) {
    ssize_t count = pread(fd, dest + done, std::min<size_t>(bytes - done, 64u << 20),
                          static_cast<off_t>(offset + done));
    if (count < 0 && errno == EINTR) continue;
    if (count <= 0) {
      const int error = count == 0 ? EIO : errno;
      reuse::unmap(mapping, rounded);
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

#if defined(__OHOS__)
struct PendingText {
  uint64_t addr, size, offset;
  int file_error;
};
// Only anonymous, freshly copied, non-executable segments can be in this list.
// No guest runs until every segment has completed the RW -> RX transition.
std::vector<PendingText> pending_text;
std::vector<uint64_t> cache_images;
uint64_t file_data_bytes{};
size_t file_data_spans{};
bool compact_file_data=false;
bool long_file_data=false;
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
cache_data::SourcePages input_pages;
bool release_inputs=false;
#endif

bool g_lazy_boot_active = false;
bool g_lazy_boot_overflow = false;
bool g_initial_boot_done = false;
uint32_t g_lazy_chunk_shift = lazy_cache::kDefaultChunkShift;

bool reserve_lazy_text(uint64_t addr, uint64_t len, const char* host_path, uint64_t file_off) {
  if (!g_lazy_boot_active || !g_lazy_table || g_lazy_boot_overflow) return false;
  const int16_t fidx = g_lazy_table->add_file(host_path);
  if (fidx < 0) {
    g_lazy_boot_overflow = true;
    return false;
  }
  const uint32_t saved_spans = g_lazy_table->span_count;
  const uint32_t saved_chunks = g_lazy_table->chunk_count;
  const uint64_t saved_lo = g_lazy_table->lo;
  const uint64_t saved_hi = g_lazy_table->hi;
  const uint64_t saved_total = g_lazy_table->total_bytes.load(std::memory_order_relaxed);
  if (!g_lazy_table->add_span(addr, len, file_off, static_cast<uint16_t>(fidx), g_lazy_chunk_shift)) {
    g_lazy_boot_overflow = true;
    return false;
  }
  void* mapping = reuse::map(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE,
                             MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
  if (mapping == MAP_FAILED) {
    g_lazy_table->span_count = saved_spans;
    g_lazy_table->chunk_count = saved_chunks;
    g_lazy_table->lo = saved_lo;
    g_lazy_table->hi = saved_hi;
    g_lazy_table->total_bytes.store(saved_total, std::memory_order_relaxed);
    g_lazy_boot_overflow = true;
    return false;
  }
  return true;
}

int open_lazy_scan_fd(int* scan_fds, uint16_t fidx) {
  if (!g_lazy_table || fidx >= g_lazy_table->file_count) return -1;
  if (scan_fds[fidx] < 0) {
    scan_fds[fidx] = open(g_lazy_table->files[fidx], O_RDONLY | O_CLOEXEC);
  }
  return scan_fds[fidx];
}

void close_lazy_scan_fds(int* scan_fds) {
  if (!g_lazy_table) return;
  for (uint32_t i = 0; i < g_lazy_table->file_count; ++i) {
    if (scan_fds[i] >= 0) {
      (void)posix_fadvise(scan_fds[i], 0, 0, POSIX_FADV_DONTNEED);
      close(scan_fds[i]);
      scan_fds[i] = -1;
    }
  }
}

bool eager_fill_lazy_range(int* scan_fds, uint64_t addr, uint64_t len) {
  if (!g_lazy_table || !len) return false;
  const uint64_t end = addr + len;
  uint64_t cur = addr;
  while (cur < end) {
    const uint32_t c = g_lazy_table->find_chunk(cur);
    if (c == lazy_cache::kNoChunk) return false;
    const auto& ch = g_lazy_table->chunks[c];
    if (g_lazy_table->chunk_state[c].load(std::memory_order_acquire) == lazy_cache::kEmpty) {
      const uint16_t fidx = g_lazy_table->spans[ch.span_idx].file_idx;
      const int fd = open_lazy_scan_fd(scan_fds, fidx);
      if (fd < 0 || !lazy_cache::populate_chunk_rw(*g_lazy_table, c, fd, false, false, false))
        return false;
      g_lazy_table->chunk_eager[c] = 1;
      g_lazy_table->chunk_state[c].store(lazy_cache::kReady, std::memory_order_release);
    }
    cur = ch.addr + ch.size;
  }
  return true;
}

// Start with the unmodified subcache as a read-only file mapping. Only
// copy the complement of validated data pages into the normal shared
// cache builder. This runs once, before the first task or any fixups.
bool map_cache_data(const CacheMapping& cm, int fd, int file_error, const char* host_path) {
  static_assert(cache_data::page==vm::kPage);
  constexpr size_t limit=cache_data::max_ranges;
  const auto threshold=long_file_data ? cache_data::long_minimum : cache_data::minimum;
  if (cache_images.empty() || cm.size<threshold ||
      file_data_spans>=limit || cm.max_prot!=5) return false;
  struct stat st{};
  if ((fcntl(fd,F_GETFL)&O_ACCMODE)!=O_RDONLY ||
      fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_size<0 ||
      cm.file_off>uint64_t(st.st_size) || cm.size>uint64_t(st.st_size)-cm.file_off) return false;
  auto* target=reinterpret_cast<void*>(cm.addr);
  auto* view=reuse::map(target,cm.size,PROT_READ,MAP_PRIVATE|MAP_FIXED,fd,cm.file_off);
  if (view==MAP_FAILED) return false;
  auto spans=cache_data::plan(cache_images,static_cast<const uint8_t*>(view),
                              cm.addr,cm.file_off,cm.size,threshold,limit);
  if (compact_file_data) cache_data::keep_large(spans,file_data_spans);
  if (spans.empty() || spans.size()>limit-file_data_spans) return false;
  const size_t before=pending_text.size();
  const bool use_lazy = g_lazy_boot_active && g_lazy_table && !g_lazy_boot_overflow &&
                        g_lazy_table->span_count + spans.size() + 1 <= lazy_cache::kMaxSpans;
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  // Stage the input views until the last copy succeeds. A fallback needs
  // the entire file again. Do not advise any retained file-backed span.
  std::vector<cache_data::SourcePages::View> inputs(!use_lazy && release_inputs ? spans.size()+1 : 0);
#endif
  uint64_t cursor=0, bytes=0;
  for (size_t i=0;i<=spans.size();++i) {
    const uint64_t end=i==spans.size() ? cm.size : spans[i].begin;
    if (end>cursor) {
      const auto len=end-cursor;
      if (use_lazy) {
        if (!reserve_lazy_text(cm.addr+cursor,len,host_path,cm.file_off+cursor)) {
          pending_text.resize(before);
          return false;
        }
        (void)posix_fadvise(fd,static_cast<off_t>(cm.file_off+cursor),static_cast<off_t>(len),
                            POSIX_FADV_DONTNEED);
      } else {
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
        if (release_inputs)
          inputs[pending_text.size()-before].open_file(fd,cm.file_off+cursor,len);
#endif
        if (copy_executable(cm.addr+cursor,len,fd,cm.file_off+cursor,len,true)==MAP_FAILED) {
          pending_text.resize(before);
          return false; // caller replaces the entire view with the original layout
        }
        pending_text.push_back({cm.addr+cursor,len,cm.file_off+cursor,file_error});
      }
    }
    if (i<spans.size()) {
      cursor=spans[i].end;
      bytes+=cursor-end;
    }
  }
  file_data_spans+=spans.size();
  file_data_bytes+=bytes;
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  if (!use_lazy && release_inputs)
    for (size_t i=before;i<pending_text.size();++i) input_pages.finish(inputs[i-before]);
#endif
  return true;
}

struct SparseText {
  long page{};
  int error{};
  size_t skipped{}, checked{}, absent{};
  uint64_t elapsed{};
  unsigned runs{};
};

void finish_cache_text(void* r, size_t size, int prot, int file_error, const char* host_path,
                       uint64_t addr, uint64_t offset, bool share, SparseText* sparse=nullptr) {
  __builtin___clear_cache(static_cast<char*>(r), static_cast<char*>(r) + size);
  if (share && sparse && sparse->page>0 && !sparse->error) {
    timespec before{},after{};
    clock_gettime(CLOCK_MONOTONIC,&before);
    sparse->skipped+=pressure::sparse_zeros(r,size,sparse->page,[&](void* p,size_t n) {
      if (madvise(p,n,MADV_REMOVE)) { sparse->error=errno; return false; }
      ++sparse->runs;
#ifndef NDEBUG
      // mincore checks residency without touching the contents of a hole.
      unsigned char vec[256];
      for (size_t pos=0;pos<n;) {
        const size_t step=std::min<size_t>(n-pos,sizeof vec*sparse->page);
        if (mincore(static_cast<uint8_t*>(p)+pos,step,vec)) break;
        for (size_t i=0;i<step/sparse->page;++i)
          if (!(vec[i]&1)) sparse->absent+=sparse->page;
        sparse->checked+=step;
        pos+=step;
      }
#endif
      return true;
    });
    clock_gettime(CLOCK_MONOTONIC,&after);
    sparse->elapsed+=(after.tv_sec-before.tv_sec)*1000000000ll+after.tv_nsec-before.tv_nsec;
  }
  if (reuse::protect(r, size, prot) != 0) {
    const int protection_error = errno;
    logf("cache %s at %#llx+%#llx offset %#llx prot %d host page %ld: "
         "file mmap errno %d, %s RX mprotect errno %d",
         host_path, (unsigned long long)addr, (unsigned long long)size,
         (unsigned long long)offset, prot, sysconf(_SC_PAGESIZE),
         file_error, share ? "shared" : "private", protection_error);
    // Match the native HSL loader's OHOS execution-memory request.
    // The host kernel still decides whether the RW-to-RX transition is allowed.
    constexpr int kRequestJitMemory = 0x6a6974;
    if (prctl(kRequestJitMemory, 0UL, 0UL, 0UL, 0UL) != 0)
      fatal("OHOS executable memory request failed: %s", strerror(errno));
    if (reuse::protect(r, size, prot) != 0)
      fatal("cannot protect copied shared-cache mapping after OHOS request: %s", strerror(errno));
    ILOG(kLoad, "shared-cache RX granted after OHOS executable memory request");
  }
}

bool pending_cache_page(uint64_t page, size_t len) {
  for (const auto& t : pending_text) {
    if (page >= t.addr && t.size >= len && page - t.addr <= t.size - len) return true;
  }
  if (g_lazy_boot_active && g_lazy_table) {
    const uint32_t c = g_lazy_table->find_chunk(page);
    if (c != lazy_cache::kNoChunk && g_lazy_table->chunk_eager[c]) return true;
  }
  return false;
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
    void* r = reuse::map(reinterpret_cast<void*>(cm.addr), cm.size, to_host_prot(cm.init_prot),
                   MAP_PRIVATE | MAP_FIXED | MAP_NORESERVE, fd, static_cast<off_t>(cm.file_off));
#if defined(__OHOS__)
    if (r == MAP_FAILED && (cm.init_prot & 4)) {
      const int file_error = errno;
      const bool share = g_share_cache_text && !(cm.max_prot & 2);
      const int prot = to_host_prot(cm.init_prot);
      const bool batch=share && !g_native_root.empty() && prot==(PROT_READ|PROT_EXEC) &&
                       !((cm.addr|cm.size)&(vm::kPage-1));
      const bool split=!g_lazy_boot_active && batch && g_macos && !first && !cache_images.empty() &&
                       map_cache_data(cm,fd,file_error,host_path);
      const bool lazy=!split && batch && !first && g_lazy_boot_active && !g_lazy_boot_overflow;
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
      cache_data::SourcePages::View source;
      const bool measure=release_inputs && batch && !split && !lazy;
      if (measure) source.open_file(fd,cm.file_off,cm.size);
#endif
      bool reserved_lazy = false;
      if (split) {
        r = reinterpret_cast<void*>(cm.addr);
      } else if (lazy && reserve_lazy_text(cm.addr, cm.size, host_path, cm.file_off)) {
        r = reinterpret_cast<void*>(cm.addr);
        reserved_lazy = true;
      } else {
        r = copy_executable(cm.addr, cm.size, fd, cm.file_off, cm.size, share);
      }
      if (r != MAP_FAILED) {
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
        if (measure) input_pages.finish(source);
#endif
        if (g_native_root.empty()) restore_block_abi(cm);
        if (batch) {
          if (!split && !reserved_lazy) pending_text.push_back({cm.addr, cm.size, cm.file_off, file_error});
        } else {
          finish_cache_text(r, cm.size, prot, file_error, host_path, cm.addr, cm.file_off, share);
        }
        if (share) g_shared_cache_text.push_back({cm.addr, cm.addr + cm.size});
        ILOG(kLoad, "%s shared-cache code at %#llx",
             reserved_lazy ? "lazy" : (share ? "shared" : "copied"),
             (unsigned long long)cm.addr);
      }
    }
#endif
    if (r == MAP_FAILED) fatal("map %s @%#llx: %s", host_path, (unsigned long long)cm.addr, strerror(errno));
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    // Keep the compact layout by default. A split multiplies the
    // number of mappings across every process spawned by launchd.
    if (first && g_macos && !g_native_root.empty() && !cm.file_off && (cm.init_prot&1) &&
        (compact_file_data || getenv("MINE_TEST_CACHE_DATA")))
      cache_images=cache_data::images(static_cast<const uint8_t*>(r),cm.size);
#endif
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
#if defined(__OHOS__)
      if (g_lazy_boot_active && g_lazy_table && !g_lazy_boot_overflow &&
          !(cm.init_prot & 4) && !(cm.max_prot & 2) && !(cm.init_prot & 2) &&
          !(first && cm.file_off == 0) && !((cm.addr | cm.size) & (vm::kPage - 1))) {
        const int16_t fidx = g_lazy_table->add_file(host_path);
        if (fidx >= 0) {
          (void)g_lazy_table->add_ro_span(cm.addr, cm.size, cm.file_off,
                                          static_cast<uint16_t>(fidx), lazy_cache::kRoChunkShift);
        }
      }
#endif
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
#if defined(__OHOS__)
  else if (g_lazy_boot_active) {
    (void)posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
  }
#endif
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
  if (reuse::map(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED)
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
  reuse::protect(p, len, PROT_READ);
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

// The fast return uses x17 as its jump target. A sigreturn stub restores
// the interrupted instruction's x17 and FP state too, so keep the normal
// signal entry for the arm64 mov w16/x16, #184; svc #0x80 sequence.
constexpr bool restores_context(uint32_t previous) {
  return (previous & 0x7fffffffu) == (0x52800010u | (184u<<5));
}
static_assert(restores_context(0xd2801710u) && restores_context(0x52801710u) &&
              !restores_context(0xd28016f0u));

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

  void* mem = reuse::map(reinterpret_cast<void*>(tramp), tramp_len, PROT_READ | PROT_WRITE,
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
    if (reuse::protect(mem, tramp_len, PROT_READ | PROT_EXEC) != 0) return false;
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
      reuse::unmap(mem, tramp_len);
      return false;
    }
    uint64_t ret_pc = sites[i] + 4;
    memcpy(reinterpret_cast<void*>(tramp + pc_table_off + i * 8), &ret_pc, 8);
  }

  __builtin___clear_cache(reinterpret_cast<char*>(tramp), reinterpret_cast<char*>(tramp + tramp_len));
  if (reuse::protect(mem, tramp_len, PROT_READ | PROT_EXEC) != 0) {
    reuse::unmap(mem, tramp_len);
    return false;
  }
  vm::mark(tramp, tramp_len, true);
  return true;
}

void patch_pages_words(std::vector<std::pair<uint64_t, uint32_t>>& patches) {
  if (patches.empty()) return;
  std::sort(patches.begin(), patches.end());
  uint8_t page_buf[vm::kPage];
#if defined(__OHOS__)
  size_t batched = 0;
#endif
  for (size_t i = 0; i < patches.size();) {
    uint64_t page = vm::round_down(patches[i].first);
#if defined(__OHOS__)
    // Patching individual RX pages can split an otherwise contiguous shared mapping
    // into thousands of VMAs inherited by every fork. Fill the original RW copy.
    if (pending_cache_page(page, vm::kPage)) {
      do {
        const auto& [address, word] = patches[i++];
        if (address & 3) fatal("unaligned cache instruction");
        memcpy(reinterpret_cast<void*>(address), &word, sizeof word);
      } while (i < patches.size() && vm::round_down(patches[i].first) == page);
      ++batched;
      continue;
    }
#endif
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
#if defined(__OHOS__)
  if (!pending_text.empty())
    ILOG(kLoad, "macOS boot cost: batched %zu code pages across %zu shared segments", batched, pending_text.size());
#endif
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
  // The native 26B131 cache has ~67k instruction sites. Avoid copying
  // successively larger buffers through the launchd host heap. This is a
  // capacity hint only. Unknown layouts can still grow the vector.
  if (g_macos && !g_native_root.empty()) word_patches.reserve(72 * 1024);
  size_t total_svc = 0, total_tpidr = 0;
#if defined(__OHOS__)
  int scan_fds[lazy_cache::kMaxFiles];
  for (uint32_t i = 0; i < lazy_cache::kMaxFiles; ++i) scan_fds[i] = -1;
  std::vector<uint8_t> lazy_cmd_buf;
#endif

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
    const uint8_t* cmds = nullptr;
    bool in_lazy_span = false;
#if defined(__OHOS__)
    uint16_t lazy_fidx = 0;
    uint64_t lazy_foff = 0;
    if (g_lazy_boot_active && g_lazy_table && !g_lazy_boot_overflow &&
        g_lazy_table->file_location(info.address, lazy_fidx, lazy_foff)) {
      in_lazy_span = true;
      const int fd = open_lazy_scan_fd(scan_fds, lazy_fidx);
      if (fd < 0 || !lazy_cache::pread_full(fd, reinterpret_cast<uint8_t*>(mh), sizeof mh, lazy_foff)) {
        g_lazy_boot_overflow = true;
        continue;
      }
      if (mh[0] != 0xFEEDFACF || mh[5] > (1u << 20)) continue;
      lazy_cmd_buf.resize(mh[5]);
      if (mh[5] && !lazy_cache::pread_full(fd, lazy_cmd_buf.data(), mh[5], lazy_foff + 32)) {
        g_lazy_boot_overflow = true;
        continue;
      }
      cmds = lazy_cmd_buf.data();
    } else
#endif
    {
      memcpy(mh, reinterpret_cast<const void*>(info.address), sizeof mh);
      if (mh[0] != 0xFEEDFACF || mh[5] > (1u << 20)) continue;
      cmds = reinterpret_cast<const uint8_t*>(info.address + 32);
    }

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
#if defined(__OHOS__)
            if (in_lazy_span) {
              if (!g_lazy_table->add_code_range(saddr, saddr + ssize)) {
                g_lazy_boot_overflow = true;
              }
              if (!do_svc && !do_tpidr && !iokit_svc) continue;
              if (!eager_fill_lazy_range(scan_fds, saddr, ssize)) {
                g_lazy_boot_overflow = true;
                continue;
              }
            }
#endif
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
                    i + 1 < nw && is_safe_svc_next(w[i + 1]) && !(i && restores_context(w[i-1])))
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
        if (tramp && g_tls_svc) reuse::protect(reinterpret_cast<void*>(tramp), tramp_len, PROT_NONE);
        ILOG(kLoad, "fast-svc: no trampoline for %s (%zu sites)", name, svc_sites.size());
      }
    }
  }

  patch_pages_words(word_patches);
#if defined(__OHOS__)
  if (g_lazy_boot_active && g_lazy_table) {
    g_lazy_table->sort_code_ranges();
    for (uint32_t c = 0; c < g_lazy_table->chunk_count; ++c) {
      if (!g_lazy_table->chunk_eager[c]) continue;
      const auto& ch = g_lazy_table->chunks[c];
      total_tpidr += lazy_cache::patch_tpidrro_in_chunk(
          reinterpret_cast<uint8_t*>(ch.addr), ch.addr, ch.size,
          g_lazy_table->code_ranges, g_lazy_table->code_count);
    }
    close_lazy_scan_fds(scan_fds);
  }
#endif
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
#if defined(__OHOS__) && !defined(NDEBUG)
void sample_cache_residency() {
  timespec t{};
  if (clock_gettime(CLOCK_MONOTONIC,&t)) return;
  cache_data::CacheSurvey::Result s{};
  if (!cache_survey.step(uint64_t(t.tv_sec)*1000+t.tv_nsec/1000000,s)) return;
  auto kib=[](uint64_t n) { return static_cast<unsigned long long>(n>>10); };
  ILOG(kLoad,"macOS cache residency ms=%llu codeKiB=%llu/%llu dataKiB=%llu/%llu failedKiB=%llu/%llu errors=%u errno=%d",
       (unsigned long long)s.duration,kib(s.resident[0]),kib(s.bytes[0]),kib(s.resident[1]),kib(s.bytes[1]),
       kib(s.failed[0]),kib(s.failed[1]),s.errors,s.first_error);
}
void* account_cache_view(void*) {
  cache_data::CacheSurvey::View v{};
  FILE* file=fopen("/proc/self/smaps","re");
  const char* reason="open";
  const bool ok=file && cache_survey.account(file,v,&reason);
  const int error=file ? ferror(file) : errno;
  if (file) fclose(file);
  if (!ok) {
    ILOG(kLoad,"macOS cache view host=%d unavailable io=%d reason=%s",int(getpid()),error,reason);
    return nullptr;
  }
  auto report=[](const char* name,const cache_data::CacheSurvey::Totals& t) {
    ILOG(kLoad,"macOS cache view host=%d kind=%s sizeKiB=%llu rssKiB=%llu pssKiB=%llu anonKiB=%llu dirtyKiB=%llu",
         int(getpid()),name,(unsigned long long)t.size,(unsigned long long)t.rss,
         (unsigned long long)t.pss,(unsigned long long)t.anon,(unsigned long long)t.dirty);
  };
  report("code",v.code);
  report("data",v.data);
  report("other",v.other);
  return nullptr;
}
#endif
// A private mapping of our read-only snapshot already supplies copy-on-write.
// Check the backing object as well as the range and offset. Paths alone
// cannot distinguish two memfds bearing the same name.
bool snapshot_mapping(uint64_t addr, uint64_t bytes, uint64_t offset,
                      unsigned dev_major, unsigned dev_minor, uint64_t inode) {
  if (g_pac_snapshot < 0 || !bytes || !inode) return false;
  for (int i = 0; i < g_nwr_maps; ++i) {
    const auto& m = g_wr_maps[i];
    if (addr < m.addr || addr - m.addr >= m.size || bytes > m.size - (addr - m.addr) ||
        offset != m.snapshot_offset + (addr - m.addr)) continue;
    return g_snapshot_ino == inode && g_snapshot_major == dev_major && g_snapshot_minor == dev_minor;
  }
  return false;
}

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
// The arm64e system cache receives plain C callbacks from plain arm64
// applications. Keep an exec-local list of their file-backed text segments.
// No locks in the reader, which can run on a signal stack.

// Plain ARM64 uses a C function pointer in the first word of a TLV
// descriptor. The 26B131 arm64e dyld writes its own typed resolver there.
// Bind only the documented Mach-O TLV section of a plain main executable,
// after dyld has installed the exact known resolver. Keep dyld's key,
// offset, lazy initialization and per-thread lifetime unchanged.
struct MainTlv {
  uint64_t address;
  unsigned count, attempts;
};
static thread_local MainTlv pending_tlv;

static void remember_tlv(const uint8_t* c, uint32_t size, uint64_t base,
                         uint64_t file_size, uint64_t slide) {
  if (size < 72 || memcmp(c + 8, "__DATA", 7) || (rd<uint32_t>(c+60) & 7) != 3) return;
  const auto count = rd<uint32_t>(c + 64);
  if (count > (size - 72) / 80 || !vm::range_in_guest(base, file_size)) return;
  for (uint32_t i = 0; i < count; ++i) {
    const auto* s = c + 72 + i * 80;
    if ((rd<uint32_t>(s + 64) & 255) != 0x13 || memcmp(s, "__thread_vars", 14) ||
        memcmp(s + 16, "__DATA", 7)) continue;
    uint64_t addr = rd<uint64_t>(s + 32), bytes = rd<uint64_t>(s + 40);
    if (slide > UINT64_MAX - addr || (addr + slide) < base || ((addr + slide) & 7) ||
        !bytes || bytes % 24 || bytes > 24 * 1024 || bytes > file_size ||
        addr + slide - base > file_size - bytes) return;
    pending_tlv = {addr + slide, unsigned(bytes / 24), 0};
  }
}

void bind_main_tlv() {
#if defined(__OHOS__) && defined(__aarch64__)
  auto& tlv = pending_tlv;
  if (!tlv.count) return;
  constexpr uint64_t resolver = 0x180467b08;  // libdyld in the pinned cache
  if (++tlv.attempts > 4096 || (tlv.attempts == 1 && !shared_cache_text(resolver, 32))) {
    ILOG(kLoad, "macOS ARM64 TLV unbound count %u", tlv.count);
    tlv = {};
    return;
  }
  uint64_t expected = resolver;
  asm volatile(".arch_extension pauth\n paciza %0" : "+r"(expected));
  // An unrecognized binding is never used or converted. Check all entries
  // before publishing the plain ABI, including descriptors late in the list.
  for (unsigned i = 0; i < tlv.count; ++i) {
    uint64_t value;
    auto* slot = reinterpret_cast<void*>(tlv.address + i * 24);
    if (copy_local(&value, slot, 8) != 8 || (value != expected && value != resolver)) return;
  }
  unsigned bound = 0;
  for (; bound < tlv.count; ++bound) {
    auto* slot = reinterpret_cast<void*>(tlv.address + bound * 24);
    if (copy_local(slot, &resolver, 8) != 8) break;
  }
  ILOG(kLoad, "macOS ARM64 TLV bound %u of %u descriptors at call %u",
       bound, tlv.count, tlv.attempts);
  tlv = {};
#endif
}

// dyld has already resolved CFConstantStringClassReference by the time
// it seals __DATA_CONST. Finish the typed data relocation in the private
// writable mapping, then allow the original read-only transition to proceed.
static bool cf_enabled;
static mac_cfstring::LoadedClasses class_images;
struct CfMapping {
  mac_cfstring::Section section;
  uint64_t offset;
  dev_t dev;
  ino_t ino;
  bool mapped, data_mapped;
};
// Keep the empty path independent of the emulated TLS arrays. Most
// mapping threads have no pending image; dyld usually seals one at a time.
static thread_local uint64_t cf_active;
static CfMapping& cf_slot(unsigned index) {
  if (index < 4) {
    static thread_local CfMapping first[4];
    return first[index];
  }
  static thread_local CfMapping rest[60];
  return rest[index-4];
}
static bool cf_enqueue(const CfMapping& mapping) {
  const uint64_t free_slots = ~cf_active;
  if (!free_slots) return false;
  const unsigned index = __builtin_ctzll(free_slots);
  cf_slot(index) = mapping;
  cf_active |= 1ull << index;
  return true;
}
static void cf_remove(unsigned index) {
  cf_active &= ~(1ull << index);
  cf_slot(index) = {};
}
static void cf_clear() {
  while (cf_active) cf_remove(__builtin_ctzll(cf_active));
}
void track_cf_mapping(uint64_t addr, uint64_t size, int fd, uint64_t offset, bool text) {
  if (!cf_enabled || !vm::range_in_guest(addr, size)) return;
  struct stat st{};
  if (text) {
    auto s = mac_cfstring::find(reinterpret_cast<void*>(addr), size, addr);
    if (s.needs_data() && (!vm::range_in_guest(s.data.address,s.data.size) ||
        (s.data.address < g_cache.base + g_cache.size && s.data.address+s.data.size > g_cache.base)))
      s.classes = s.categories = s.literal_data = {};
    if (!s.present() || !vm::range_in_guest(s.segment, s.size) ||
        (s.segment < g_cache.base + g_cache.size && s.segment+s.size > g_cache.base) ||
        (fd >= 0 && (fstat(fd, &st) || !S_ISREG(st.st_mode)))) return;
    if (cf_enqueue({s, offset+s.segment-s.image, st.st_dev, st.st_ino, fd < 0, fd < 0})) {
      ILOG(kLoad, "macOS ARM64 CFString image %#llx entries %llu",
           (unsigned long long)addr, (unsigned long long)s.count);
      return;
    }
  } else {
    for (uint64_t bits = cf_active; bits; bits &= bits-1) {
      auto& m = cf_slot(__builtin_ctzll(bits));
      const auto& s = m.section;
      const bool literals = !m.mapped && addr == s.segment && size == s.size && offset == m.offset;
      const bool data = !m.data_mapped && s.needs_data() && addr == s.data.address &&
                        size == s.data.size && offset == m.offset+(s.data.address-s.segment);
      if ((literals || data) && fd >= 0 && !fstat(fd, &st) && st.st_dev == m.dev && st.st_ino == m.ino) {
        m.mapped |= literals;
        m.data_mapped |= data;
      }
    }
  }
}

void bind_cfstrings(uint64_t addr, uint64_t size) {
#if defined(__OHOS__) && defined(__aarch64__)
  if (!cf_enabled) return;
  for (uint64_t bits = cf_active; bits; bits &= bits-1) {
    const unsigned index = __builtin_ctzll(bits);
    const auto& m = cf_slot(index);
    if (!m.mapped || m.section.segment != addr || m.section.size != size) continue;
    const auto s = m.section;
    const bool data_mapped = m.data_mapped;
    const bool definitions = data_mapped && s.has_metadata();
    cf_remove(index);
    auto read = [](uint64_t src, void* out, size_t bytes) {
      return copy_local(out, reinterpret_cast<const void*>(src), bytes) == bytes;
    };
    auto bind = [](uint64_t slot, uint64_t type) {
      // clang arm64e's data relocation for the class of a static object.
      constexpr uint64_t isa = (27361ull << 34) | (1ull << 50) | (1ull << 51);
      const auto value = native_cache::sign(type, slot, isa);
      return copy_local(reinterpret_cast<void*>(slot), &value, sizeof value) == sizeof value;
    };
    unsigned bound = 0;
    for (uint64_t i = 0; i < s.count; ++i) {
      const auto slot = s.address+32*i;
      auto* dest = reinterpret_cast<void*>(slot);
      mac_cfstring::Literal v;
      if (copy_local(&v, dest, sizeof v) != sizeof v) break;
      if (!mac_cfstring::matches(s, v, data_mapped)) {
#if !defined(NDEBUG)
        // Classify rejected compiler records only. No string contents or
        // application data reads, including when a pointer is out of range.
        if (bound+8>i && getenv("MINE_TEST_UI_WAITS")) {
          const char* region=mac_cfstring::Range{s.image,s.text_size}.contains(v.chars,1) ? "text" :
                             s.constants.contains(v.chars,1) ? "constants" :
                             mac_cfstring::Range{s.segment,s.size}.contains(v.chars,1) ? "const-segment" :
                             s.literal_data.contains(v.chars,1) ? "bytes" :
                             s.data.contains(v.chars,1) ? "data" : "other";
          ILOG(kLoad, "macOS ARM64 CFString miss host=%d slot_off=%#llx class=%d flags=%#x upper=%d region=%s",
               getpid(), (unsigned long long)(slot-s.image), int(v.isa==mac_cfstring::class_reference),
               unsigned(v.flags),int((v.flags>>32)!=0),region);
        }
#endif
        continue;
      }
      if (!bind(slot, mac_cfstring::class_reference)) break;
      ++bound;
    }
    if (definitions || s.conformances.size || s.typerefs.size) {
      auto relocate = [&](uint64_t slot, uint64_t value, uint64_t discriminator) {
        uint64_t current;
        if (!read(slot,&current,8) || current != value) return false;
        // The old SDK method-list implementation slot is the only instruction
        // relocation here. All class metadata fields use the data key.
        const auto word = (discriminator << 34) | (1ull << 50) |
                          (discriminator ? 1ull << 51 : 0);
        const auto target = native_cache::sign(value, slot, word);
        return copy_local(reinterpret_cast<void*>(slot),&target,8) == 8;
      };
      if (s.conformances.size || s.typerefs.size) {
        // Sign imported Swift protocols, IndirectTypeDescriptor, and typeref 0x02 slots.
        const auto in_cache = [&](uint64_t target) {
          return shared_cache_text(target,24);
        };
        const unsigned count=mac_cfstring::bind_swift_metadata(s,read,in_cache,relocate);
        ILOG(kLoad,"macOS ARM64 CFString Swift metadata %u at %#llx",count,(unsigned long long)s.image);
      }
      if (definitions) {
      if (s.categories.size) {
        const auto categories=mac_cfstring::bind_categories(s,read,relocate);
        ILOG(kLoad,"macOS ARM64 Categories %u of %llu at %#llx",categories,
             (unsigned long long)(s.categories.size/8),(unsigned long long)s.image);
      }
      mac_cfstring::ClassStats diag;
      const auto count = mac_cfstring::bind_classes(s,read,relocate,diag,&class_images);
      if (diag.imported) ILOG(kLoad,"macOS ARM64 Classes cross-image %u",diag.imported);
      for (unsigned i=0;i<diag.recorded;++i) {
        const auto& r=diag.misses[i];
        ILOG(kLoad,"macOS ARM64 Classes check index=%u reason=%u swift=%u meta=%u root=%x parent=%x mparent=%x",
             r.index,r.reason,r.swift,r.meta,r.root,r.parent,r.parent_meta);
      }
      if (count != s.classes.size/8)
        ILOG(kLoad, "macOS ARM64 Classes skipped layout=%u methods=%u pair=%u external=%u pending=%u duplicate=%u read=%u write=%u",
             diag.layout,diag.methods,diag.pair,diag.external,diag.unresolved,diag.duplicate,diag.unreadable,diag.failed);
      ILOG(kLoad, "macOS ARM64 Classes %u of %llu at %#llx",count,
           (unsigned long long)(s.classes.size/8),(unsigned long long)s.image);
      }
    }
    const auto objects = mac_cfstring::bind_objects(s, read, bind);
    if (objects) ILOG(kLoad, "macOS ARM64 constants %u at %#llx",
                      objects, (unsigned long long)s.image);
    ILOG(kLoad, "macOS ARM64 CFString bound %u of %llu at %#llx",
         bound, (unsigned long long)s.count, (unsigned long long)s.image);
  }
#endif
}

static mac_abi::ImageTable<256> application_images;
static mac_abi::Execution execution;

bool tracks_application_images() { return execution.track(); }
void application_images_after_fork() {
  if (execution.track()) application_images.after_fork();
  if (cf_enabled) class_images.after_fork();
}
void track_application_text(uint64_t start, uint64_t bytes) {
  if (!execution.track() || bytes < 32 || !vm::range_in_guest(start, bytes)) return;
  application_images.track(reinterpret_cast<const void*>(start), bytes, start);
}
void forget_application_text(uint64_t start, uint64_t bytes) {
  if (cf_enabled) {
    class_images.forget(start,bytes);
    for (uint64_t bits = cf_active; bits; bits &= bits-1) {
      const unsigned index = __builtin_ctzll(bits);
      const auto& m = cf_slot(index);
      const auto& s = m.section;
      if ((start < s.image+s.text_size && s.image < start+bytes) ||
          (m.mapped && start < s.segment+s.size && s.segment < start+bytes) ||
          (m.data_mapped && s.needs_data() && start < s.data.address+s.data.size &&
           s.data.address < start+bytes)) cf_remove(index);
    }
  }
  if (execution.track()) application_images.forget(start,bytes);
}
bool application_text(uint64_t pointer) {
  if (!execution.plain() || !vm::range_in_guest(pointer, 4)) return false;
  return application_images.lookup(pointer).image.arch == mac_abi::Architecture::Arm64;
}
bool arm64_application() { return execution.plain(); }
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW) && defined(NDEBUG)
static unsigned classify_fault_addr(uint64_t addr) {
  if (addr < 0x10000ull) return 0;  // null/near-null
  if ((addr >> 48) != 0) return 7;  // non-canonical / PAC auth failure
  if (addr < vm::kGuestLo) return 1;  // low invalid
  for (int i = 0; i < g_nwr_maps; ++i) {
    const auto& m = g_wr_maps[i];
    if (addr >= m.addr && addr - m.addr < m.size) return 3;  // wr_cache (.dylddata)
  }
  for (const auto& r : g_shared_cache_text) if (addr >= r.lo && addr < r.hi) return 2;  // ro_cache text
  for (int i = 0; i < g_nro_ranges; ++i) {
    if (addr >= g_ro_ranges[i].lo && addr < g_ro_ranges[i].hi) return 2;  // ro_cache data_const
  }
  if (application_images.lookup(addr).image.arch != mac_abi::Architecture::Unknown) return 4;  // app_text
  const uint64_t wide = vm::wide_base();
  if (wide && addr >= wide && addr - wide < vm::wide_size) return 6;  // wide window
  if (vm::in_guest(addr)) return 5;  // guest_other (heap/stack/mmap)
  return 8;  // host address
}
void report_preview_fault(const char* path, int pid, uint64_t pc, uint64_t lr, uint64_t fault_addr,
                          int sig, int code, bool primary) {
  if (!g_macos || !path || !g_cache.base || pid<=1) return;
  const char* slash=strrchr(path,'/');
  if (!slash) return;
  const std::string_view leaf(slash+1);
  if (leaf!="com.apple.WebKit.GPU" && leaf!="com.apple.WebKit.WebContent" &&
      leaf!="com.apple.WebKit.Networking" && leaf!="WeChat" && leaf!="WeChatAppEx" &&
      leaf!="WeChatAppEx Helper" && leaf!="WeChatAppEx Helper (GPU)" &&
      leaf!="WeChatAppEx Helper (Renderer)" && leaf!="WeChatAppEx Helper (Plugin)") return;
  // Guest code is not read here. System workers can run without application
  // tracking, so consult the published shared-cache ranges independently.
  const auto locate=[](uint64_t value) {
    return fault_trace::site(mac_abi::origin(application_images,g_shared_cache_text,value),value,g_cache.base);
  };
  const auto at=locate(pc), from=locate(lr>=4 ? lr-4 : 0);
  const unsigned addr_class = classify_fault_addr(fault_addr);
  logf("macOS fault site pid=%d tid=%d signal=%d code=%d text=%u word=%u caller=%u callWord=%u addrClass=%u primary=%u",
       pid,int(gettid()),sig,code,at.kind,at.word,from.kind,from.word,addr_class,unsigned(primary));
}
#endif
#if defined(__OHOS__) && !defined(NDEBUG)
void report_fault_abi(int pid, uint64_t pc, uint64_t lr, bool stalled, int sig, int code) {
  if (!execution.track()) return;
  const auto source = mac_abi::origin(application_images,g_shared_cache_text,pc);
  const auto image = source.image;
  auto abi=[](mac_abi::Architecture arch) {
    return arch == mac_abi::Architecture::Arm64 ? "arm64" :
           arch == mac_abi::Architecture::Arm64e ? "arm64e" : "unknown";
  };
  // Attribute the calling instruction, not the next instruction (which
  // could already be outside the image). An unrecognized LR stays unknown.
  const auto site=lr>=4 ? lr-4 : 0;
  const auto caller=mac_abi::origin(application_images,g_shared_cache_text,site);
  if (!stalled && sig) {
    const auto at=fault_trace::site(source,pc,g_cache.base);
    const auto from=fault_trace::site(caller,site,g_cache.base);
    logf("macOS fault site pid=%d tid=%d signal=%d code=%d text=%u word=%u caller=%u callWord=%u",
         pid,int(gettid()),sig,code,at.kind,at.word,from.kind,from.word);
  }
  if (stalled && (pc>>48)) {
    const auto hint=fault_trace::stalled_hint(application_images,g_shared_cache_text,pc,g_cache.base);
    const auto from=fault_trace::site(caller,site,g_cache.base);
    logf("macOS ABI stalled hint pid=%d text=%u word=%u caller=%u callWord=%u",
         pid,hint.kind,hint.word,from.kind,from.word);
  }
  if (caller.image.arch==mac_abi::Architecture::Unknown && lr && !stalled) {
    const auto hint=fault_trace::caller(application_images,g_shared_cache_text,source.header,lr);
    if (hint.partial)
      logf("macOS ABI caller hint pid=%d arch=%s same=%d cache=%d offset=%#llx",
           pid,abi(hint.arch),int(hint.same_image),int(hint.cache),(unsigned long long)hint.offset);
  }
  logf("macOS ABI %s pid=%d plain=%d type=%u text=%s cache=%d high=%d caller=%s caller_type=%u caller_cache=%d caller_base=%#llx caller_off=%#llx pc_base=%#llx pc_off=%#llx",
       stalled ? "stall" : "fault",pid,int(execution.plain()),image.type,abi(image.arch),
       int(source.cache),int((pc>>48)!=0),
       abi(caller.image.arch),caller.image.type,int(caller.cache),
       (unsigned long long)caller.header,(unsigned long long)(caller.header ? site-caller.header : 0),
       (unsigned long long)source.header,(unsigned long long)(source.header ? pc-source.header : 0));
}
#endif

const char* shared_cache_dir() { return g_boot_cache_dir; }

void map_shared_cache(const char* guest_dir) {
#if defined(__OHOS__)
  g_shared_cache_text.clear();
  pending_text.clear();
  cache_images.clear();
  file_data_bytes=file_data_spans=0;
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  input_pages={};
#ifndef NDEBUG
  cache_survey.cancel();
#endif
  release_inputs=g_macos && getenv("MINE_TEST_CACHE_SOURCE");
  compact_file_data=g_macos && getenv("MINE_TEST_CACHE_COMPACT");
  const char* long_data=getenv("MINE_TEST_CACHE_LONG");
  long_file_data=compact_file_data && long_data && strcmp(long_data,"0");
#endif
  g_lazy_boot_active = false;
  g_lazy_boot_overflow = false;
  if (!g_initial_boot_done && g_macos && !g_native_root.empty() &&
      getenv("MINE_TEST_VIRTUAL_DISPLAY")) {
    const char* lazy_env = getenv("MINE_TEST_LAZY_CACHE");
    if (lazy_env && !strcmp(lazy_env, "1")) {
      struct sysinfo si{};
      const uint64_t phys = !sysinfo(&si) ? uint64_t(si.totalram) * si.mem_unit : 0;
      g_lazy_chunk_shift = host_memory_stats::tablet_12g_tier(phys)
          ? lazy_cache::kCompactChunkShift
          : lazy_cache::kDefaultChunkShift;
      if (const char* shift_env = getenv("MINE_TEST_LAZY_CACHE_SHIFT")) {
        const int parsed = atoi(shift_env);
        if (parsed >= int(lazy_cache::kMinChunkShift) && parsed <= int(lazy_cache::kMaxChunkShift))
          g_lazy_chunk_shift = static_cast<uint32_t>(parsed);
      }
      g_lazy_table = shm::make<lazy_cache::SharedTable>();
      if (g_lazy_table) {
        g_lazy_table->chunk_shift = g_lazy_chunk_shift;
        const long pg = sysconf(_SC_PAGESIZE);
        g_lazy_table->page_size = (pg == 4096 || pg == 16384) ? static_cast<uint32_t>(pg) : 4096u;
        g_lazy_local.reset();
        g_lazy_boot_active = true;
      }
    }
  }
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
#if defined(__OHOS__)
  if (g_lazy_boot_active && g_lazy_table) {
    g_lazy_table->cache_base = g_cache.base;
    g_lazy_table->sort_spans();
  }
#endif
  patch_shared_cache_fast_svc();
#if defined(__OHOS__)
#ifndef NDEBUG
  if (release_inputs)
    ILOG(kLoad,"macOS cache source spans=%u errors=%u rc=%d checkedKiB=%llu warmKiB=%llu copiedKiB=%llu advisedKiB=%llu afterKiB=%llu",
         input_pages.spans,input_pages.errors,input_pages.last_error,
         (unsigned long long)(input_pages.checked>>10),(unsigned long long)(input_pages.warm>>10),
         (unsigned long long)(input_pages.copied>>10),(unsigned long long)(input_pages.advised>>10),
         (unsigned long long)(input_pages.remaining>>10));
#endif
  uint64_t unmapped_ptes = 0;
  SparseText sparse{};
  if (g_macos) sparse.page=sysconf(_SC_PAGESIZE);
  for (const auto& t : pending_text) {
    auto* base = reinterpret_cast<void*>(t.addr);
    finish_cache_text(base, t.size, PROT_READ | PROT_EXEC,
                      t.file_error, "native shared cache", t.addr, t.offset, true,&sparse);
    // The loader touched every page to build this MAP_SHARED object. Drop
    // its own PTEs, leaving the actual backing and all mapped addresses
    // intact. Private copies must never receive this advice.
    if (madvise(base, t.size, MADV_DONTNEED) == 0) unmapped_ptes += t.size;
  }
  if (g_lazy_boot_active && g_lazy_table) {
    auto fallback_eager = [&]() {
      int fds[lazy_cache::kMaxFiles];
      for (uint32_t i = 0; i < lazy_cache::kMaxFiles; ++i) fds[i] = -1;
      for (uint32_t c = 0; c < g_lazy_table->chunk_count; ++c) {
        const auto& ch = g_lazy_table->chunks[c];
        if (g_lazy_table->chunk_state[c].load(std::memory_order_acquire) == lazy_cache::kEmpty) {
          const uint16_t fidx = g_lazy_table->spans[ch.span_idx].file_idx;
          const int fd = open_lazy_scan_fd(fds, fidx);
          if (fd < 0 || !lazy_cache::populate_chunk_rw(*g_lazy_table, c, fd, true, false, false))
            fatal("lazy cache fallback failed on chunk %u", c);
        }
        auto* base = reinterpret_cast<void*>(ch.addr);
        finish_cache_text(base, ch.size, PROT_READ | PROT_EXEC, 0,
                          "native shared cache fallback", ch.addr, ch.file_off, true, &sparse);
        if (madvise(base, ch.size, MADV_DONTNEED) == 0) unmapped_ptes += ch.size;
      }
      close_lazy_scan_fds(fds);
      g_lazy_table = nullptr;
      g_lazy_local.reset();
      ILOG(kLoad, "macOS lazy cache fell back to eager population");
    };
    if (g_lazy_boot_overflow || !g_lazy_table->chunk_count) {
      fallback_eager();
    } else {
      uint64_t eager_bytes = 0;
      for (uint32_t c = 0; c < g_lazy_table->chunk_count; ++c) {
        if (!g_lazy_table->chunk_eager[c]) continue;
        const auto& ch = g_lazy_table->chunks[c];
        auto* base = reinterpret_cast<void*>(ch.addr);
        // Keep spans uniform RW before forking filler so shadow-alias mremap
        // sees a single unsplit VMA per span.
        __builtin___clear_cache(static_cast<char*>(base), static_cast<char*>(base) + ch.size);
        if (sparse.page > 0 && !sparse.error) {
          sparse.skipped += pressure::sparse_zeros(base, ch.size, sparse.page, [&](void* p, size_t n) {
            if (madvise(p, n, MADV_REMOVE)) { sparse.error = errno; return false; }
            ++sparse.runs;
            return true;
          });
        }
        if (madvise(base, ch.size, MADV_DONTNEED) == 0) unmapped_ptes += ch.size;
        g_lazy_table->spans[ch.span_idx].has_eager = 1;
        g_lazy_table->eager_chunks.fetch_add(1, std::memory_order_relaxed);
        eager_bytes += ch.size;
      }
      const pid_t parent_pid = getpid();
      const pid_t filler = ::fork();
      if (filler == 0) {
        for (int i = 0; i < g_nwr_maps; ++i) {
          (void)munmap(reinterpret_cast<void*>(g_wr_maps[i].addr), g_wr_maps[i].size);
        }
        for (uint32_t s = 0; s < g_lazy_table->ro_span_count; ++s) {
          (void)munmap(reinterpret_cast<void*>(g_lazy_table->ro_spans[s].addr),
                       g_lazy_table->ro_spans[s].size);
        }
        lazy_cache::run_filler_loop(g_lazy_table, parent_pid);
      }
      bool filler_ok = false;
      if (filler > 0) {
        for (unsigned attempt = 0; attempt < 25; ++attempt) {
          if (g_lazy_table->filler_ready.load(std::memory_order_acquire) == 1) {
            filler_ok = true;
            break;
          }
          timespec ts{0, 200000000L};
          lazy_cache::futex_wait_shared(&g_lazy_table->filler_ready, 0, &ts);
        }
      }
      if (!filler_ok) {
        if (filler > 0) (void)kill(filler, SIGKILL);
        fallback_eager();
      } else {
        // First transition every unsplit lazy span to PROT_READ|PROT_EXEC.
        for (uint32_t s = 0; s < g_lazy_table->span_count; ++s) {
          const auto& sp = g_lazy_table->spans[s];
          void* ptr = reinterpret_cast<void*>(sp.addr);
          if (::mprotect(ptr, sp.size, PROT_READ | PROT_EXEC) != 0) {
            lazy_cache::request_ohos_jit(g_lazy_local);
            if (::mprotect(ptr, sp.size, PROT_READ | PROT_EXEC) != 0)
              fatal("lazy cache span RX %#llx+%#llx: %s",
                    (unsigned long long)sp.addr, (unsigned long long)sp.size, strerror(errno));
          }
        }
        // Try setting up untouched RX shadow aliases outside guest VA so guest
        // mappings can be collapsed via MAP_FIXED PROT_NONE (free_pgtables) and
        // restored in one mremap(old_size=0) syscall.
        uint64_t total_alias = 0;
        for (uint32_t s = 0; s < g_lazy_table->span_count; ++s)
          total_alias += g_lazy_table->spans[s].size;
        uint64_t alias_base = 0;
        constexpr uint64_t kAliasStep = 4ull << 30;
        constexpr uint64_t kAliasHi = 0x7180000000ull;  // below kMacHeapLo
        const uint64_t wide_lo = vm::wide_start;
        const uint64_t wide_hi = wide_lo ? wide_lo + vm::wide_size : 0;
        if (total_alias > 0) {
          for (uint64_t cand = vm::kGuestHi; cand + total_alias <= kAliasHi; cand += kAliasStep) {
            if (wide_lo && cand < wide_hi && cand + total_alias > wide_lo) continue;
            void* r = ::mmap(reinterpret_cast<void*>(cand), total_alias, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
            if (r == reinterpret_cast<void*>(cand)) {
              alias_base = cand;
              break;
            }
            if (r != MAP_FAILED) ::munmap(r, total_alias);
          }
        }
        bool alias_ok = (alias_base != 0);
        uint32_t moved = 0;
        if (alias_ok) {
          uint64_t cur = alias_base;
          for (; moved < g_lazy_table->span_count; ++moved) {
            auto& sp = g_lazy_table->spans[moved];
            void* dst = reinterpret_cast<void*>(cur);
            if (::mremap(reinterpret_cast<void*>(sp.addr), sp.size, sp.size,
                         MREMAP_MAYMOVE | MREMAP_FIXED, dst) != dst) {
              alias_ok = false;
              break;
            }
            sp.alias_addr = cur;
            cur += sp.size;
          }
        }
        if (alias_ok) {
          for (uint32_t s = 0; s < g_lazy_table->span_count; ++s) {
            const auto& sp = g_lazy_table->spans[s];
            void* r = ::mmap(reinterpret_cast<void*>(sp.addr), sp.size, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
            if (r != reinterpret_cast<void*>(sp.addr)) {
              alias_ok = false;
              break;
            }
          }
        }
        if (alias_ok) {
          // Verify zero-length mremap aliasing works on this kernel by mapping
          // eager chunks (or chunk 0 if none are eager).
          bool verified_mremap = false;
          for (uint32_t c = 0; c < g_lazy_table->chunk_count; ++c) {
            if (!g_lazy_table->chunk_eager[c]) continue;
            const auto& ch = g_lazy_table->chunks[c];
            const auto& sp = g_lazy_table->spans[ch.span_idx];
            void* src = reinterpret_cast<void*>(sp.alias_addr + (ch.addr - sp.addr));
            void* dst = reinterpret_cast<void*>(ch.addr);
            if (::mremap(src, 0, ch.size, MREMAP_MAYMOVE | MREMAP_FIXED, dst) != dst) {
              alias_ok = false;
              break;
            }
            g_lazy_local.mark_rx_eager(c);
            verified_mremap = true;
          }
          if (alias_ok && !verified_mremap && g_lazy_table->chunk_count > 0) {
            const auto& ch = g_lazy_table->chunks[0];
            const auto& sp = g_lazy_table->spans[ch.span_idx];
            void* dst = reinterpret_cast<void*>(ch.addr);
            if (::mremap(reinterpret_cast<void*>(sp.alias_addr), 0, ch.size,
                         MREMAP_MAYMOVE | MREMAP_FIXED, dst) == dst) {
              (void)::mmap(dst, ch.size, PROT_NONE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
            } else {
              alias_ok = false;
            }
          }
        }
        if (alias_ok) {
          g_lazy_table->alias_enabled = 1;
          g_lazy_table->classify_ro_chunks();
        } else {
          // Cleanly restore original spans in place and fall back to mprotect mode.
          for (uint32_t s = 0; s < moved; ++s) {
            auto& sp = g_lazy_table->spans[s];
            if (sp.alias_addr) {
              void* dst = reinterpret_cast<void*>(sp.addr);
              if (::mremap(reinterpret_cast<void*>(sp.alias_addr), sp.size, sp.size,
                           MREMAP_MAYMOVE | MREMAP_FIXED, dst) != dst)
                fatal("lazy cache alias rollback failed on span %u: %s", s, strerror(errno));
              sp.alias_addr = 0;
            }
          }
          if (alias_base) ::munmap(reinterpret_cast<void*>(alias_base), total_alias);
          g_lazy_local.reset();
          for (uint32_t c = 0; c < g_lazy_table->chunk_count; ++c) {
            if (g_lazy_table->chunk_eager[c]) g_lazy_local.mark_rx_eager(c);
          }
          for (uint32_t s = 0; s < g_lazy_table->span_count; ++s) {
            const auto& sp = g_lazy_table->spans[s];
            uint32_t c = sp.first_chunk;
            const uint32_t end_c = sp.first_chunk + sp.chunk_count;
            while (c < end_c) {
              while (c < end_c && g_lazy_table->chunk_eager[c]) ++c;
              if (c >= end_c) break;
              const uint64_t run_lo = g_lazy_table->chunks[c].addr;
              uint64_t run_hi = run_lo;
              while (c < end_c && !g_lazy_table->chunk_eager[c]) {
                run_hi = g_lazy_table->chunks[c].addr + g_lazy_table->chunks[c].size;
                ++c;
              }
              if (::mprotect(reinterpret_cast<void*>(run_lo), run_hi - run_lo, PROT_NONE) != 0)
                fatal("lazy cache PROT_NONE %#llx+%#llx: %s",
                      (unsigned long long)run_lo, (unsigned long long)(run_hi - run_lo), strerror(errno));
            }
          }
        }
        uint32_t eager_spans = 0;
        uint64_t eager_span_bytes = 0;
        for (uint32_t s = 0; s < g_lazy_table->span_count; ++s) {
          if (g_lazy_table->spans[s].has_eager) {
            ++eager_spans;
            eager_span_bytes += g_lazy_table->spans[s].size;
          }
        }
        ILOG(kLoad, "macOS lazy cache ready spans=%u chunks=%u eager=%u eagerSpans=%u(%lluMiB) roOnly=%u(%lluMiB) totalMiB=%llu eagerMiB=%llu codeRanges=%u chunkKiB=%u alias=%u aliasBase=%#llx filler=%d",
             g_lazy_table->span_count, g_lazy_table->chunk_count,
             g_lazy_table->eager_chunks.load(std::memory_order_relaxed),
             eager_spans, (unsigned long long)(eager_span_bytes >> 20),
             g_lazy_table->ro_only_chunks.load(std::memory_order_relaxed),
             (unsigned long long)(g_lazy_table->ro_only_bytes.load(std::memory_order_relaxed) >> 20),
             (unsigned long long)(g_lazy_table->total_bytes.load(std::memory_order_relaxed) >> 20),
             (unsigned long long)(eager_bytes >> 20),
             g_lazy_table->code_count, 1u << (g_lazy_table->chunk_shift - 10),
             unsigned(g_lazy_table->alias_enabled), (unsigned long long)alias_base, int(filler));
      }
    }
    g_lazy_boot_active = false;
  }
  g_initial_boot_done = true;
  if (g_macos) ILOG(kLoad,"macOS shared cache file data KiB=%llu ranges=%zu images=%zu",
                    (unsigned long long)(file_data_bytes>>10),file_data_spans,cache_images.size());
  cache_images.clear();
  if (sparse.page>0)
    ILOG(kLoad,"macOS shared cache sparse KiB=%llu ranges=%u errno=%d ms=%llu checkedKiB=%llu absentKiB=%llu",
         (unsigned long long)(sparse.skipped>>10),sparse.runs,sparse.error,
         (unsigned long long)(sparse.elapsed/1000000),(unsigned long long)(sparse.checked>>10),
         (unsigned long long)(sparse.absent>>10));
  if (unmapped_ptes)
    ILOG(kLoad, "macOS boot cost: detached initial shared text mappings for %llu MiB",
         (unsigned long long)(unmapped_ptes >> 20));
#endif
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
#if defined(__OHOS__)
  // A desktop can start 200 services. Rebuilding the writable cache on
  // every exec would cost hundreds of MiB of private pages per process.
  if (g_macos && !g_native_root.empty() && getenv("MINE_TEST_VIRTUAL_DISPLAY")) {
    if (!g_cache_ready || g_pac_snapshot < 0)
      fatal("macOS desktop cache unavailable ready=%d overflow=%d writable=%d", int(g_cache_ready),
            int(g_cache_overflow), g_nwr_maps);
    ILOG(kLoad, "macOS desktop cache shared writable=%d", g_nwr_maps);
#ifndef NDEBUG
    if (getenv("MINE_TEST_CACHE_SURVEY") &&
        !cache_survey.publish(pending_text,g_wr_maps,g_nwr_maps))
      ILOG(kLoad,"macOS cache residency unavailable");
#endif
  }
  pending_text.clear();
#endif
  ILOG(kLoad, "shared cache base %#llx size %#llx dyld %#llx entry %#llx (ro %d ranges, wr %d maps/%d files)",
       (unsigned long long)g_cache.base, (unsigned long long)g_cache.size,
       (unsigned long long)g_cache.dyld_mh, (unsigned long long)g_cache.dyld_entry,
       g_nro_ranges, g_nwr_maps, g_nwr_files);
#if defined(__OHOS__)
  if (g_lazy_table) {
    // Also convert read-only (__DATA_CONST / __AUTH_CONST / __TPRO_CONST)
    // snapshot mappings into on-demand lazy RO chunks backed by g_pac_snapshot.
    // This eliminates ~300-450 MiB of per-process PTEs across 150+ daemons,
    // keeping 12 GB HarmonyOS tablets well below HMKernel's ~3% PageTables cliff.
    bool snap_ro_added = false;
    bool snap_ro_all = (g_pac_snapshot >= 0 && g_nwr_maps > 0);
    if (snap_ro_all) {
      g_lazy_table->snap_fd = g_pac_snapshot;
      const uint32_t saved_spans = g_lazy_table->ro_span_count;
      const uint32_t saved_chunks = g_lazy_table->ro_chunk_count;
      const uint64_t saved_lo = g_lazy_table->ro_lo;
      const uint64_t saved_hi = g_lazy_table->ro_hi;
      for (int m = 0; m < g_nwr_maps; ++m) {
        const auto& wm = g_wr_maps[m];
        if ((wm.init_prot & 3) != 1) continue;
        if ((wm.addr | wm.size) & (vm::kPage - 1)) {
          snap_ro_all = false;
          break;
        }
        if (!g_lazy_table->add_ro_span(wm.addr, wm.size, wm.snapshot_offset,
                                       lazy_cache::kSnapFileIdx, lazy_cache::kRoChunkShift)) {
          snap_ro_all = false;
          break;
        }
        snap_ro_added = true;
      }
      if (!snap_ro_all) {
        g_lazy_table->ro_span_count = saved_spans;
        g_lazy_table->ro_chunk_count = saved_chunks;
        g_lazy_table->ro_lo = saved_lo;
        g_lazy_table->ro_hi = saved_hi;
        g_lazy_table->snap_fd = -1;
        snap_ro_added = false;
      }
    }
    if (g_lazy_table->ro_span_count > 0) {
      g_lazy_table->sort_ro_spans();
      uint64_t ro_bytes = 0, snap_ro_bytes = 0;
      bool ro_ok = true;
      for (uint32_t s = 0; s < g_lazy_table->ro_span_count; ++s) {
        const auto& sp = g_lazy_table->ro_spans[s];
        void* r = ::mmap(reinterpret_cast<void*>(sp.addr), sp.size, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
        if (r != reinterpret_cast<void*>(sp.addr)) {
          ro_ok = false;
          break;
        }
        ro_bytes += sp.size;
        if (sp.file_idx == lazy_cache::kSnapFileIdx) snap_ro_bytes += sp.size;
      }
      if (ro_ok) {
        g_lazy_table->ro_enabled = 1;
        if (snap_ro_added) g_lazy_table->snap_ro_enabled = 1;
        ILOG(kLoad, "macOS lazy ro cache ready spans=%u chunks=%u totalMiB=%llu snapRoMiB=%llu",
             g_lazy_table->ro_span_count, g_lazy_table->ro_chunk_count,
             (unsigned long long)(ro_bytes >> 20), (unsigned long long)(snap_ro_bytes >> 20));
      }
    }
  }
#endif
}

void reset_and_map_shared_cache(const char* guest_dir) {
  if (g_cache_ready && !vm::ro_cache_dirty() && strcmp(guest_dir, g_cache_dir) == 0) {
    vm::reset_keeping(g_ro_ranges, g_nro_ranges);
#if defined(__OHOS__)
    lazy_cache::reset_local_on_exec(g_lazy_table, g_lazy_local);
#endif
    g_slides = {};
    g_nknown = 0;
    register_file(g_cache.dev, g_cache.ino, g_cache_path);
    if (restore_snapshot()) {
      if (log_on(Log::kMissing) || log_on(Log::kTrap))
        ILOG(kLoad, "native PAC snapshot reused %d maps", g_nwr_maps);
      return;
    }
    for (int f = 0; f < g_nwr_files; ++f) {
      int fd = open(g_wr_files[f], O_RDONLY | O_CLOEXEC);
      if (fd < 0) fatal("open %s: %s", g_wr_files[f], strerror(errno));
      for (int m = 0; m < g_nwr_maps; ++m) {
        if (g_wr_maps[m].file_idx != f) continue;
        const WrMap& wm = g_wr_maps[m];
        void* r = reuse::map(reinterpret_cast<void*>(wm.addr), wm.size, to_host_prot(wm.init_prot),
                       MAP_PRIVATE | MAP_FIXED | MAP_NORESERVE, fd, static_cast<off_t>(wm.file_off));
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

// Scan a cache line at a time. In dyld, record SVC indices during this
// same pass, then inspect their successors after all TLS edits are done.
static void scan_text(uint64_t addr, uint64_t len, std::vector<uint64_t>* svc) {
  // mrs xN, tpidrro_el0 -> mov xN, x18 (guest thread pointer lives in x18);
  // mrs xN, tpidr_el0   -> mov xN, xzr (guest CPU 0; TPIDR_EL0 holds ThreadHost*).
  auto* w = reinterpret_cast<uint32_t*>(addr);
  uint64_t n = len / 4, hits = 0;
  for (uint64_t i = 0; i < n;) {
    const uint64_t end = i + std::min<uint64_t>(16, n-i);
#if defined(__aarch64__)
    if (end-i == 16) {
      uint32x4_t any = vdupq_n_u32(0);
      for (int part = 0; part < 16; part += 4) {
        const auto words = vld1q_u32(w+i+part);
        const auto tls = vandq_u32(words, vdupq_n_u32(0xffffffc0u));
        any = vorrq_u32(any, vceqq_u32(tls, vdupq_n_u32(kMrsTpidrEl0)));
        if (svc) any = vorrq_u32(any, vceqq_u32(words, vdupq_n_u32(kSvcInsn)));
      }
      if (!vmaxvq_u32(any)) { i = end; continue; }
    }
#endif
    for (; i < end; ++i) {
      if (svc && w[i] == kSvcInsn) svc->push_back(i);
      if ((w[i] & 0xFFFFFFE0u) == 0xD53BD060u) {
        w[i] = 0xAA1203E0u | (w[i] & 31);
        ++hits;
      } else if ((w[i] & kMrsTpidrMask) == kMrsTpidrEl0) {
        w[i] = kMovFromXzr | (w[i] & 31);
        ++hits;
      }
    }
  }
  if (hits) {
    // Both callers publish the entire code range after all edits, just before RX.
    ILOG(kLoad, "rewrote %llu tpidr reads at %#llx", (unsigned long long)hits, (unsigned long long)addr);
  }
}

void rewrite_tpidrro(uint64_t addr, uint64_t len) {
  scan_text(addr, len, nullptr);
}

static void select_imports(void* image, size_t bytes, int fd, uint64_t offset, uint64_t length,
                           bool library, mac_abi::Imports plan) {
  const bool methods = plan.strings && path::has_objc_runtime();
  auto deps = mac_tlv::dependencies(image, bytes, fd, offset, length, plan.tlv,
                                    plan.callbacks, library, methods,
                                    methods && path::has_notification_runtime(),
                                    plan.strings && path::has_source_runtime(),
                                    methods && path::has_monitor_runtime(),
                                    plan.callbacks && path::has_video_runtime(), false,
                                    plan.callbacks && path::has_audio_runtime());
  if (deps.audio) {
    memcpy(deps.audio, mac_tlv::audio_runtime, sizeof(mac_tlv::audio_runtime));
    ILOG(kLoad, "macOS ARM64 AudioUnit callback for guest %s", library ? "library" : "program");
  }
  if (deps.audio_device) {
    memcpy(deps.audio_device, mac_tlv::device_runtime, sizeof(mac_tlv::device_runtime));
    ILOG(kLoad, "macOS ARM64 CoreAudio callback for guest %s", library ? "library" : "program");
  }
  if (deps.video) {
    memcpy(deps.video, mac_tlv::video_runtime, sizeof(mac_tlv::video_runtime));
    ILOG(kLoad, "macOS ARM64 VideoToolbox callback for guest %s", library ? "library" : "program");
  }
  if (deps.monitor) {
    memcpy(deps.monitor, mac_tlv::path_runtime, sizeof(mac_tlv::path_runtime));
    ILOG(kLoad, "macOS ARM64 Connection monitor for guest %s at %p", library ? "library" : "program", image);
  }
  if (deps.sources) {
    memcpy(deps.sources, mac_tlv::cf_runtime, sizeof(mac_tlv::cf_runtime));
    ILOG(kLoad, "macOS ARM64 CF sources for guest %s at %p", library ? "library" : "program", image);
  }
  if (deps.system) {
    memcpy(deps.system, mac_tlv::runtime, sizeof(mac_tlv::runtime));
    if (library) ILOG(kLoad, "macOS ARM64 callbacks for guest library at %p", image);
    else ILOG(kLoad, "macOS ARM64 TLV/callback runtime for guest program");
  }
  if (deps.notifications) {
    memcpy(deps.methods, mac_tlv::notice_runtime, sizeof(mac_tlv::notice_runtime));
    ILOG(kLoad, "macOS ARM64 Center notifications for guest %s at %p", library ? "library" : "program", image);
  } else if (deps.methods) {
    memcpy(deps.methods, mac_tlv::method_runtime, sizeof(mac_tlv::method_runtime));
    ILOG(kLoad, "macOS ARM64 Class methods for guest %s at %p", library ? "library" : "program", image);
  }
}

static void select_image_abi(void* image, size_t bytes, int fd, uint64_t offset, uint64_t available,
                             bool main, const mac_abi::Execution& selected) {
  const auto plan = selected.plan(mac_abi::identify(image,bytes),main);
  if ((plan.tlv || plan.callbacks) && path::has_tlv_runtime())
    select_imports(image, bytes, fd, offset, available, !main, plan);
  if (plan.native_video && path::has_video_runtime() &&
      mac_tlv::select_native_video(image, bytes, fd, offset, available))
    ILOG(kLoad, "macOS ARM64e VideoToolbox defaults for guest program");
  if (plan.cxx && mac_cxx::select_runtime(image, bytes, main, path::has_cxx_runtime()))
    ILOG(kLoad, "macOS ARM64 C++ dependency for guest %s", main ? "program" : "library");
}

void select_library_abi(void* image, size_t bytes, int fd, uint64_t offset, uint64_t available) {
#if defined(__OHOS__) && !defined(NDEBUG)
  const auto source = mac_abi::identify(image, bytes);
  if (getenv("MINE_TEST_UI_WAITS") && execution.plain() &&
      source.arch != mac_abi::Architecture::Unknown && (source.type == 6 || source.type == 8)) {
    static std::atomic<unsigned> reports{};
    if (reports.load(std::memory_order_relaxed) < 256 && reports.fetch_add(1, std::memory_order_relaxed) < 256) {
      const int saved = errno;
      char link[48], filename[path::kMax];
      snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
      const auto count = readlink(link, filename, sizeof filename - 1);
      if (count > 0 && count < ssize_t(sizeof filename - 1)) {
        filename[count] = '\0';
        const char* leaf = strrchr(filename, '/');
        ILOG(kLoad, "macOS ABI image host=%d base=%p arch=%s file=%.160s", getpid(), image,
             source.arch == mac_abi::Architecture::Arm64 ? "arm64" : "arm64e", leaf ? leaf + 1 : filename);
      }
      errno = saved;
    }
  }
#endif
  if (execution.adapt_libraries())
    select_image_abi(image, bytes, fd, offset, available, false, execution);
}

static int map_macho(const char* guest_path, uint32_t filetype, Image* out,
                     const mac_arch::Preferences& prefs = {}, mac_abi::Policy policy = {}) {
  char host[path::kMax];
  if (int e = path::resolve(guest_path, true, host)) return e;
  if (filetype == 7 && !path::image_guest_path(host)) select_native_input("dyld", host);
  int fd = open(host, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return darwin::err(errno);
  struct stat st;
  if (fstat(fd, &st) != 0) { close(fd); return 8; }
  uint8_t hdr[32];
  uint64_t base = 0, length = st.st_size;
  if (pread(fd, hdr, 32, 0) != 32) { close(fd); return 8; }
  if (g_macos && filetype == 2) {
    mac_arch::Slice slice{};
    if (int e = mac_arch::select_slice(fd, length, prefs, hdr, slice)) { close(fd); return e; }
    base = slice.base;
    length = slice.length;
    if (base) ILOG(kLoad, "macOS universal ARM64 %s offset %llu", guest_path, (unsigned long long)base);
  }
  if (rd<uint32_t>(hdr) != 0xFEEDFACF ||
      rd<uint32_t>(hdr + 4) != 0x0100000C || rd<uint32_t>(hdr + 12) != filetype) {
    close(fd);
    return 8;  // ENOEXEC
  }
  uint32_t ncmds = rd<uint32_t>(hdr + 16), sizeofcmds = rd<uint32_t>(hdr + 20);
  if (sizeofcmds > length - 32 || sizeofcmds > (1u << 22) || ncmds > sizeofcmds / 8) {
    close(fd); return 8;
  }
  std::vector<uint8_t> buffer(sizeofcmds);
  uint8_t* cmds = buffer.data();
  if (pread(fd, cmds, sizeofcmds, base + 32) != static_cast<ssize_t>(sizeofcmds)) { close(fd); return 8; }
  for (uint32_t i = 0, off = 0; i < ncmds; ++i) {
    if (off > sizeofcmds - 8) { close(fd); return 8; }
    uint32_t cmd = rd<uint32_t>(cmds + off), size = rd<uint32_t>(cmds + off + 4);
    if (size < 8 || size > sizeofcmds - off || (cmd == 0x19 && size < 72) ||
        (cmd == 5 && size < 280)) { close(fd); return 8; }
    off += size;
  }
  out->execution = g_macos && filetype==2
      ? mac_abi::Execution(mac_abi::identify(hdr,sizeof hdr),policy) : mac_abi::Execution{};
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
        if (!vm::range_in_guest(vmaddr, vmsize) || fileoff > length ||
            filesize > length - fileoff || filesize > vmsize) { close(fd); return 8; }
        // Use the selected slice for both ARM64_ALL and ARM64_V8.
        if (out->execution.plain() && !g_native_root.empty())
          remember_tlv(c, size, vmaddr, filesize, slide);
        uint64_t mapped = 0;
        if (filesize) {
          mapped = (filesize + host_page - 1) & ~(host_page - 1);
          int prot = to_host_prot(initprot) | (initprot ? PROT_READ : 0);
          // A complete data mapping requires no initialization. Keep read-only
          // segments read-only and avoid redundant mprotect on writable data.
          // A partial last page still needs a private, writable zero-fill.
          const bool finalize = (initprot & 4) || (mapped > filesize && !(prot & PROT_WRITE));
          void* r;
#if defined(__OHOS__)
          if (initprot & 4)
            r = copy_executable(vmaddr, mapped, fd, base + fileoff, filesize);
          else
#endif
            r = reuse::map(reinterpret_cast<void*>(vmaddr), mapped, finalize ? prot | PROT_WRITE : prot,
                     MAP_PRIVATE | MAP_FIXED | MAP_NORESERVE, fd, static_cast<off_t>(base + fileoff));
          if (r == MAP_FAILED) {
            const int error = errno;
            logf("map %s %s: %s", guest_path, name, strerror(error));
            close(fd);
            return darwin::err(error);
          }
          if (mapped > filesize) memset(reinterpret_cast<void*>(vmaddr + filesize), 0, mapped - filesize);
          if (initprot & 4) {
            if (filetype == 2 && fileoff == 0)
              select_image_abi(r, filesize, fd, base, length, true, out->execution);
            const bool scan_svc = (g_fast_svc || g_breakpoint_svc) && filetype == 7 && dyld_tramp;
            std::vector<uint64_t> candidates;
            scan_text(vmaddr, filesize, scan_svc ? &candidates : nullptr);
            if (scan_svc) {
              // Rewrite standalone /usr/lib/dyld's svc #0x80 sites to the adjacent trampoline page.
              auto* w = reinterpret_cast<uint32_t*>(vmaddr);
              uint64_t nw = filesize / 4;
              std::vector<uint64_t> sites;
              for (uint64_t k : candidates) {
                if (g_fast_svc && !g_tls_svc && k + 1 < nw && is_safe_svc_next(w[k + 1]) &&
                    !(k && restores_context(w[k-1])))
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
                ILOG(kLoad, "fast-svc: patched %zu svc sites in dyld @%#llx", sites.size(),
                     (unsigned long long)dyld_tramp);
                dyld_tramp = 0;  // consumed
              }
            }
          }
          if (initprot & 4)
            __builtin___clear_cache(static_cast<char*>(r), static_cast<char*>(r) + mapped);
          if (finalize && reuse::protect(r, mapped, prot) != 0) {
            const int error = errno;
            logf("protect %s %s: %s", guest_path, name, strerror(error));
            close(fd);
            return darwin::err(error);
          }
          if (fileoff == 0) { mh = vmaddr; out->text_size = (initprot & 4) ? filesize : 0; }
        }
        if (vmsize > mapped) {
          void* r = reuse::map(reinterpret_cast<void*>(vmaddr + mapped), vmsize - mapped,
                         to_host_prot(initprot), MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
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
    out->has_cdhash = image_identity_slice(fd, &st, base, length, out->cdhash, &out->names);
  close(fd);
  if (!mh) return 8;
  if (!entry && main_offset && main_offset < length &&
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

int map_executable(const char* guest_path, Image* out, mac_abi::Policy policy,
                   const mac_arch::Preferences& prefs) {
  execution = {};
  if (cf_enabled) {
    class_images.reset();
    cf_clear();
  }
  cf_enabled = false;
  application_images.reset();
  pending_tlv = {};
  const int result = map_macho(guest_path, 2, out, prefs, policy);
  if (!result) execution = out->execution;
  if (execution.track()) track_application_text(out->mh, out->text_size);
#if defined(__OHOS__) && defined(__aarch64__)
  constexpr uint8_t cache_id[] = {0xc2,0x08,0xf2,0xeb,0x29,0xb0,0x3d,0x9e,
                                  0xba,0x56,0x45,0xfd,0x90,0xe3,0x7b,0x16};
  if (execution.adapt_strings() && !g_native_root.empty() &&
      !memcmp(g_cache.uuid, cache_id, sizeof cache_id) && (getauxval(AT_HWCAP) & HWCAP_PACA)) {
    cf_enabled = true;
    track_cf_mapping(out->mh, out->text_size, -1, 0, true);
  }
#endif
  return result;
}
int map_dylinker(const char* guest_path, Image* out) { return map_macho(guest_path, 7, out); }

uint64_t build_stack(const Image& exe, const char* guest_path, int argc, const char* const* argv,
                     const char* const* envp, uint64_t* stack_lo, uint64_t* stack_hi, uint32_t main_thread_port) {
  // iOS: a 1 MiB main stack just below the shared region's neighbourhood; we take 8 MiB.
  constexpr uint64_t kSize = 8 << 20;
  constexpr uint64_t kTop = 0x170000000ull;
  uint64_t lo = kTop - kSize;
  if (!vm::is_free(lo - vm::kPage, kSize + vm::kPage)) fatal("stack range taken");
  vm::mark(lo - vm::kPage, kSize + vm::kPage, true);  // guard page stays PROT_NONE
  if (reuse::map(reinterpret_cast<void*>(lo), kSize, PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == MAP_FAILED)
    fatal("stack: %s", strerror(errno));
  *stack_lo = lo;
  *stack_hi = kTop;

  uint64_t rnd[6];
  getrandom(rnd, sizeof rnd, 0);
  char apple[12][160];
  int napple = 0;
  // executable_path is variable length. Push it directly onto the guest
  // stack below, without the 160-byte limit on scalar apple entries.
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
  if (!g_macos || exe.execution.native()) snprintf(apple[napple++], 160, "arm64e_abi=os");
  snprintf(apple[napple++], 160, "th_port=0x%x", main_thread_port);
  snprintf(apple[napple++], 160, "stack_guard=0x%llx", (unsigned long long)(rnd[1] & ~0xFFull));
  snprintf(apple[napple++], 160, "malloc_entropy=0x%llx,0x%llx", (unsigned long long)rnd[2],
           (unsigned long long)rnd[3]);

  int nenv = 0;
  while (envp && envp[nenv]) ++nenv;

  char host_exe[path::kMax], canonical_exe[path::kMax];
  const char* exe_path =
      path::resolve(guest_path, true, host_exe, canonical_exe) == 0 ? canonical_exe : guest_path;
  char exec_apple[path::kMax + 32];
  snprintf(exec_apple, sizeof exec_apple, "executable_path=%s", exe_path);

  const char* apple_ptrs[12];
  for (int i = 0; i < napple; ++i) apple_ptrs[i] = apple[i];
  const uint64_t sp =
      layout_stack_args(lo, kTop, exe.mh, exec_apple, argc, argv, nenv, envp, napple, apple_ptrs);
  if (!sp) fatal("stack args overflow");
  return sp;
}

#if defined(__OHOS__)
bool fault_lazy_cache(uint64_t addr, uint64_t pc) {
  return lazy_cache::handle_fault(g_lazy_table, g_lazy_local, addr, pc);
}

bool prepare_cache_read(uint64_t addr, size_t len) {
  return lazy_cache::prepare_read(g_lazy_table, g_lazy_local, addr, len);
}

bool prepare_cache_iov(const void* iov, int count) {
  return lazy_cache::prepare_iov(g_lazy_table, g_lazy_local, static_cast<const iovec*>(iov), count);
}

bool prepare_lazy_ro_protect(uint64_t addr, size_t len, bool pin_writable) {
  return lazy_cache::prepare_ro_protect(g_lazy_table, g_lazy_local, addr, len, pin_writable);
}

uint32_t trim_idle_ptes() {
  return lazy_cache::trim_idle_ptes(g_lazy_table, g_lazy_local);
}

uint32_t lazy_mapped_chunks() {
  return g_lazy_table ? g_lazy_local.reclaimable_total() : 0;
}

void before_fork_lazy_cache() {
  if (g_lazy_table) g_lazy_local.lock();
}

void after_fork_lazy_cache(bool is_child) {
  if (!g_lazy_table) return;
  if (is_child) g_lazy_local.reset_lock_after_fork();
  else g_lazy_local.unlock();
}

void log_lazy_cache_stats() {
  if (!g_lazy_table) return;
  ILOG(kLoad, "macOS lazy cache chunks=%u/%u eager=%u roOnly=%u populatedMiB=%llu/%llu sparseMiB=%llu faults=%llu rxRoFaults=%llu rxRoUpgrades=%llu roFaults=%llu fills=%llu fillMs=%llu alias=%u ro=%u snapRo=%u execReset=%llu idleTrims=%llu(%llu)",
       g_lazy_table->ready_chunks.load(std::memory_order_relaxed),
       g_lazy_table->chunk_count,
       g_lazy_table->eager_chunks.load(std::memory_order_relaxed),
       g_lazy_table->ro_only_chunks.load(std::memory_order_relaxed),
       (unsigned long long)(g_lazy_table->populated_bytes.load(std::memory_order_relaxed) >> 20),
       (unsigned long long)(g_lazy_table->total_bytes.load(std::memory_order_relaxed) >> 20),
       (unsigned long long)(g_lazy_table->sparse_bytes.load(std::memory_order_relaxed) >> 20),
       (unsigned long long)g_lazy_table->fault_count.load(std::memory_order_relaxed),
       (unsigned long long)g_lazy_table->rx_ro_fault_count.load(std::memory_order_relaxed),
       (unsigned long long)g_lazy_table->rx_ro_upgrade_count.load(std::memory_order_relaxed),
       (unsigned long long)g_lazy_table->ro_fault_count.load(std::memory_order_relaxed),
       (unsigned long long)g_lazy_table->fill_count.load(std::memory_order_relaxed),
       (unsigned long long)(g_lazy_table->fill_ns.load(std::memory_order_relaxed) / 1000000ull),
       unsigned(g_lazy_table->alias_enabled),
       unsigned(g_lazy_table->ro_enabled),
       unsigned(g_lazy_table->snap_ro_enabled),
       (unsigned long long)g_lazy_table->exec_reset_chunks.load(std::memory_order_relaxed),
       (unsigned long long)g_lazy_table->idle_trim_runs.load(std::memory_order_relaxed),
       (unsigned long long)g_lazy_table->idle_trimmed_chunks.load(std::memory_order_relaxed));
}
#endif

}  // namespace idroid::loader
