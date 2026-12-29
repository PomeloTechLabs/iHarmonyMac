// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <linux/futex.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#include "mac_pressure.h"
#include "shm.h"

// On-demand demand-paged shared-cache executable text and read-only cache
// mappings for OHOS, with reversible page-table (VmPTE) reclamation.
//
// 1. Executable subcache text (`spans` / `chunks`):
//    Backed by MAP_SHARED | MAP_ANONYMOUS. A tiny single-threaded filler child
//    (`hsm-cache-fill`) retains the sole RW mapping and populates each chunk
//    through a single reusable scratch window (unmapped immediately after each
//    fill so the filler itself holds ~0 extra VmPTE). Guest processes keep an
//    untouched PROT_READ | PROT_EXEC shadow alias of each span outside guest VA
//    space (0 VmPTE because never accessed at the alias address) and keep the
//    guest address PROT_NONE until faulted, at which point `mremap(alias, 0,
//    size, MREMAP_MAYMOVE | MREMAP_FIXED, chunk_addr)` attaches the chunk RX in
//    one syscall. Replacing touched spans with `MAP_FIXED PROT_NONE` on execve
//    or in idle daemons invokes `free_pgtables()` and collapses split VMAs,
//    reclaiming both `PageTables` and `SUnreclaim` while remaining 100%
//    transparently restorable on the next access via SIGSEGV.
//
// 2. Read-only file-backed subcache segments (`ro_spans` / `ro_chunks`):
//    Immutable PROT_READ mappings (`__LINKEDIT`, read-only cache sections) are
//    likewise kept PROT_NONE until faulted in 2 MiB chunks from their backing
//    files, and collapsed back to PROT_NONE on execve or idle-trim.
namespace idroid::lazy_cache {

inline constexpr uint32_t kDefaultChunkShift = 18;  // 256 KiB executable chunk (>=16 GiB)
inline constexpr uint32_t kCompactChunkShift = 17;  // 128 KiB executable chunk (12 GiB tablets)
inline constexpr uint32_t kRoChunkShift = 21;       // 2 MiB file-backed RO chunk (1 ARM64 4K PMD)
inline constexpr uint32_t kMinChunkShift = 16;      // 64 KiB
inline constexpr uint32_t kMaxChunkShift = 26;      // 64 MiB
inline constexpr uint64_t kHeadChunkBytes = 64ull << 10;  // 64 KiB subcache header slice
inline constexpr uint32_t kMaxFiles = 96;
inline constexpr uint32_t kMaxSpans = 128;
inline constexpr uint32_t kMaxChunks = 49152;
inline constexpr uint32_t kMaxRoSpans = 256;
inline constexpr uint32_t kMaxRoChunks = 3072;
inline constexpr uint32_t kMaxCodeRanges = 24576;
inline constexpr uint32_t kNoChunk = UINT32_MAX;
inline constexpr uint16_t kSnapFileIdx = UINT16_MAX;

enum ChunkState : uint8_t {
  kEmpty = 0,
  kReady = 1,
  kFailed = 2,
};

struct Span {
  uint64_t addr{};
  uint64_t size{};
  uint64_t file_off{};
  uint64_t alias_addr{};  // Untouched RX shadow VMA for mremap(old_size=0), or 0.
  uint32_t first_chunk{};
  uint32_t chunk_count{};
  uint16_t file_idx{};
  uint8_t has_eager{};
  uint8_t flags{};
};

struct Chunk {
  uint64_t addr{};
  uint64_t file_off{};
  uint32_t size{};
  uint32_t span_idx{};
};

struct CodeRange {
  uint64_t lo{};
  uint64_t hi{};
};

// Zero-initialized in shm::make<SharedTable>(). Every field's zero value is
// its valid initial state.
struct SharedTable {
  uint64_t cache_base{};
  uint64_t lo{};
  uint64_t hi{};
  uint64_t ro_lo{};
  uint64_t ro_hi{};
  uint32_t chunk_shift{};
  uint32_t file_count{};
  uint32_t span_count{};
  uint32_t chunk_count{};
  uint32_t ro_span_count{};
  uint32_t ro_chunk_count{};
  uint32_t code_count{};
  uint32_t page_size{};
  int32_t snap_fd{-1};
  uint8_t alias_enabled{};
  uint8_t ro_enabled{};
  uint8_t snap_ro_enabled{};

  char files[kMaxFiles][256]{};
  Span spans[kMaxSpans]{};
  Chunk chunks[kMaxChunks]{};
  Span ro_spans[kMaxRoSpans]{};
  Chunk ro_chunks[kMaxRoChunks]{};
  CodeRange code_ranges[kMaxCodeRanges]{};

  std::atomic<uint8_t> chunk_state[kMaxChunks]{};
  uint8_t chunk_eager[kMaxChunks]{};
  std::atomic<uint8_t> chunk_ro_only[kMaxChunks]{};

  shm::Lock fill_lock{};
  std::atomic<uint32_t> req_seq{0};
  std::atomic<uint32_t> resp_seq{0};
  uint32_t req_chunk{0};
  std::atomic<int32_t> filler_pid{0};
  std::atomic<uint32_t> filler_ready{0};

  // Telemetry atomics.
  std::atomic<uint32_t> ready_chunks{0};
  std::atomic<uint32_t> eager_chunks{0};
  std::atomic<uint32_t> ro_only_chunks{0};
  std::atomic<uint64_t> ro_only_bytes{0};
  std::atomic<uint64_t> populated_bytes{0};
  std::atomic<uint64_t> sparse_bytes{0};
  std::atomic<uint64_t> total_bytes{0};
  std::atomic<uint64_t> fault_count{0};
  std::atomic<uint64_t> rx_ro_fault_count{0};
  std::atomic<uint64_t> rx_ro_upgrade_count{0};
  std::atomic<uint64_t> ro_fault_count{0};
  std::atomic<uint64_t> fill_count{0};
  std::atomic<uint64_t> fill_ns{0};
  std::atomic<uint64_t> idle_trim_runs{0};
  std::atomic<uint64_t> idle_trimmed_chunks{0};
  std::atomic<uint64_t> exec_reset_chunks{0};

  int16_t add_file(const char* path) {
    if (!path || !*path) return -1;
    const size_t len = strlen(path);
    if (len >= sizeof(files[0])) return -1;
    for (uint32_t i = 0; i < file_count; ++i) {
      if (strcmp(files[i], path) == 0) return static_cast<int16_t>(i);
    }
    if (file_count >= kMaxFiles) return -1;
    const uint32_t idx = file_count++;
    memcpy(files[idx], path, len + 1);
    return static_cast<int16_t>(idx);
  }

  bool add_span(uint64_t addr, uint64_t size, uint64_t file_off, uint16_t file_idx,
                uint32_t shift = kDefaultChunkShift) {
    if (!size || span_count >= kMaxSpans || file_idx >= file_count) return false;
    if (shift < kMinChunkShift || shift > kMaxChunkShift) shift = kDefaultChunkShift;
    const uint64_t unit = 1ull << shift;
    const uint32_t first = chunk_count;
    uint64_t cur = addr;
    const uint64_t end = addr + size;
    if (end < addr) return false;

    // Keep subcache file offset 0 (dyld_cache_header) in a small 64 KiB head
    // chunk so dyld header probes across all subcaches do not pull in full
    // chunks of untouched frameworks.
    if (file_off == 0 && size > kHeadChunkBytes && unit > kHeadChunkBytes) {
      if (chunk_count >= kMaxChunks) return false;
      chunks[chunk_count++] = {cur, 0, static_cast<uint32_t>(kHeadChunkBytes), span_count};
      cur += kHeadChunkBytes;
    }
    while (cur < end) {
      if (chunk_count >= kMaxChunks) {
        chunk_count = first;
        return false;
      }
      uint64_t next = (cur + unit) & ~(unit - 1);
      if (next <= cur || next > end) next = end;
      chunks[chunk_count++] = {cur, file_off + (cur - addr),
                               static_cast<uint32_t>(next - cur), span_count};
      cur = next;
    }

    spans[span_count++] = {addr, size, file_off, 0, first, chunk_count - first, file_idx, 0, 0};
    if (!lo || addr < lo) lo = addr;
    if (end > hi) hi = end;
    total_bytes.fetch_add(size, std::memory_order_relaxed);
    return true;
  }

  bool add_ro_span(uint64_t addr, uint64_t size, uint64_t file_off, uint16_t file_idx,
                   uint32_t shift = kRoChunkShift) {
    if (!size || ro_span_count >= kMaxRoSpans ||
        (file_idx != kSnapFileIdx && file_idx >= file_count)) return false;
    if (shift < kMinChunkShift || shift > kMaxChunkShift) shift = kDefaultChunkShift;
    const uint64_t unit = 1ull << shift;
    const uint32_t first = ro_chunk_count;
    uint64_t cur = addr;
    const uint64_t end = addr + size;
    if (end < addr) return false;
    while (cur < end) {
      if (ro_chunk_count >= kMaxRoChunks) {
        ro_chunk_count = first;
        return false;
      }
      uint64_t next = (cur + unit) & ~(unit - 1);
      if (next <= cur || next > end) next = end;
      ro_chunks[ro_chunk_count++] = {cur, file_off + (cur - addr),
                                     static_cast<uint32_t>(next - cur), ro_span_count};
      cur = next;
    }
    ro_spans[ro_span_count++] = {addr, size, file_off, 0, first, ro_chunk_count - first, file_idx, 0, 0};
    if (!ro_lo || addr < ro_lo) ro_lo = addr;
    if (end > ro_hi) ro_hi = end;
    return true;
  }

  bool add_code_range(uint64_t rlo, uint64_t rhi) {
    if (rhi <= rlo) return true;
    if (code_count >= kMaxCodeRanges) return false;
    code_ranges[code_count++] = {rlo, rhi};
    return true;
  }

  void sort_spans() {
    if (span_count > 1) {
      std::sort(spans, spans + span_count,
                [](const Span& a, const Span& b) { return a.addr < b.addr; });
      for (uint32_t s = 0; s < span_count; ++s) {
        const auto& sp = spans[s];
        for (uint32_t k = 0; k < sp.chunk_count; ++k) {
          chunks[sp.first_chunk + k].span_idx = s;
        }
      }
    }
  }

  void sort_ro_spans() {
    if (ro_span_count > 1) {
      std::sort(ro_spans, ro_spans + ro_span_count,
                [](const Span& a, const Span& b) { return a.addr < b.addr; });
      for (uint32_t s = 0; s < ro_span_count; ++s) {
        const auto& sp = ro_spans[s];
        for (uint32_t k = 0; k < sp.chunk_count; ++k) {
          ro_chunks[sp.first_chunk + k].span_idx = s;
        }
      }
    }
  }

  void sort_code_ranges() {
    if (code_count > 1) {
      std::sort(code_ranges, code_ranges + code_count,
                [](const CodeRange& a, const CodeRange& b) {
                  return a.lo < b.lo || (a.lo == b.lo && a.hi < b.hi);
                });
      uint32_t merged = 0;
      for (uint32_t i = 0; i < code_count; ++i) {
        if (merged > 0 && code_ranges[i].lo <= code_ranges[merged - 1].hi) {
          if (code_ranges[i].hi > code_ranges[merged - 1].hi)
            code_ranges[merged - 1].hi = code_ranges[i].hi;
        } else {
          code_ranges[merged++] = code_ranges[i];
        }
      }
      code_count = merged;
    }
  }

  void finalize() {
    sort_spans();
    sort_ro_spans();
    sort_code_ranges();
  }

  // Marks non-eager executable-span chunks that do not overlap any recorded
  // instruction section (`code_ranges`) as pure read-only file-backed chunks.
  // Requires `alias_enabled` so any unexpected exec fault can self-heal via
  // `mremap` from the untouched RX shadow alias.
  void classify_ro_chunks() {
    uint32_t ro_cnt = 0;
    uint64_t ro_bytes = 0;
    const bool enable = alias_enabled != 0 && code_count > 0;
    for (uint32_t c = 0; c < chunk_count; ++c) {
      if (!enable || chunk_eager[c] ||
          chunk_state[c].load(std::memory_order_relaxed) != kEmpty) {
        chunk_ro_only[c].store(0, std::memory_order_relaxed);
        continue;
      }
      const auto& ch = chunks[c];
      const uint64_t clo = ch.addr;
      const uint64_t chi = clo + ch.size;
      uint32_t l = 0, r = code_count;
      while (l < r) {
        const uint32_t m = l + (r - l) / 2;
        if (code_ranges[m].hi <= clo) l = m + 1;
        else r = m;
      }
      const bool has_code = (l < code_count && code_ranges[l].lo < chi);
      if (has_code) {
        chunk_ro_only[c].store(0, std::memory_order_relaxed);
      } else {
        chunk_ro_only[c].store(1, std::memory_order_relaxed);
        ++ro_cnt;
        ro_bytes += ch.size;
      }
    }
    ro_only_chunks.store(ro_cnt, std::memory_order_relaxed);
    ro_only_bytes.store(ro_bytes, std::memory_order_relaxed);
  }

  // Locate backing file and offset for any address inside a sorted lazy span.
  bool file_location(uint64_t addr, uint16_t& file_idx, uint64_t& file_off) const {
    const uint32_t c = find_chunk(addr);
    if (c == kNoChunk) return false;
    const auto& ch = chunks[c];
    file_idx = spans[ch.span_idx].file_idx;
    file_off = ch.file_off + (addr - ch.addr);
    return true;
  }

  static uint32_t lookup_chunk(const Span* sp_arr, uint32_t sp_cnt,
                               const Chunk* ch_arr, uint64_t bound_lo,
                               uint64_t bound_hi, uint64_t addr) {
    if (!sp_cnt || addr < bound_lo || addr >= bound_hi) return kNoChunk;
    uint32_t l = 0, r = sp_cnt;
    while (l < r) {
      const uint32_t m = l + (r - l) / 2;
      if (sp_arr[m].addr + sp_arr[m].size <= addr) l = m + 1;
      else r = m;
    }
    if (l >= sp_cnt) return kNoChunk;
    const auto& sp = sp_arr[l];
    if (addr < sp.addr || addr >= sp.addr + sp.size) return kNoChunk;
    uint32_t cl = sp.first_chunk, cr = sp.first_chunk + sp.chunk_count;
    while (cl < cr) {
      const uint32_t cm = cl + (cr - cl) / 2;
      if (ch_arr[cm].addr + ch_arr[cm].size <= addr) cl = cm + 1;
      else cr = cm;
    }
    if (cl >= sp.first_chunk + sp.chunk_count) return kNoChunk;
    const auto& ch = ch_arr[cl];
    return (addr >= ch.addr && addr < ch.addr + ch.size) ? cl : kNoChunk;
  }

  // O(log spans + log chunks) lookup; async-signal-safe, read-only after finalize().
  uint32_t find_chunk(uint64_t addr) const {
    return lookup_chunk(spans, span_count, chunks, lo, hi, addr);
  }

  uint32_t find_ro_chunk(uint64_t addr) const {
    if (!ro_enabled) return kNoChunk;
    return lookup_chunk(ro_spans, ro_span_count, ro_chunks, ro_lo, ro_hi, addr);
  }
};

// Rewrites `mrs xN, tpidrro_el0` (0xd53bd060 | reg) -> `mov xN, x18`
// (0xaa1203e0 | reg) strictly inside recorded executable __TEXT code sections
// overlapping [chunk_addr, chunk_addr + chunk_size). Idempotent and safe on
// arbitrary read-only data outside code_ranges.
inline size_t patch_tpidrro_in_chunk(uint8_t* ptr, uint64_t chunk_addr, uint64_t chunk_size,
                                     const CodeRange* ranges, uint32_t range_count) {
  if (!ptr || !chunk_size || !ranges || !range_count) return 0;
  const uint64_t chunk_hi = chunk_addr + chunk_size;
  uint32_t l = 0, r = range_count;
  while (l < r) {
    const uint32_t m = l + (r - l) / 2;
    if (ranges[m].hi <= chunk_addr) l = m + 1;
    else r = m;
  }
  size_t patched = 0;
  constexpr uint32_t kMask = 0xFFFFFFE0u;
  constexpr uint32_t kMrsTpidrro = 0xD53BD060u;
  constexpr uint32_t kMovX18 = 0xAA1203E0u;
  for (uint32_t idx = l; idx < range_count && ranges[idx].lo < chunk_hi; ++idx) {
    const uint64_t lo = (std::max(ranges[idx].lo, chunk_addr) + 3ull) & ~3ull;
    const uint64_t hi = std::min(ranges[idx].hi, chunk_hi) & ~3ull;
    if (hi <= lo) continue;
    auto* w = reinterpret_cast<uint32_t*>(ptr + (lo - chunk_addr));
    const uint64_t n = (hi - lo) / 4;
    for (uint64_t i = 0; i < n;) {
      const uint64_t end = i + std::min<uint64_t>(16, n - i);
#if defined(__aarch64__)
      if (end - i == 16) {
        uint32x4_t any = vdupq_n_u32(0);
        const uint32x4_t mask = vdupq_n_u32(kMask);
        const uint32x4_t want = vdupq_n_u32(kMrsTpidrro);
        for (int part = 0; part < 16; part += 4) {
          const auto words = vld1q_u32(w + i + part);
          any = vorrq_u32(any, vceqq_u32(vandq_u32(words, mask), want));
        }
        if (!vmaxvq_u32(any)) {
          i = end;
          continue;
        }
      }
#endif
      for (; i < end; ++i) {
        if ((w[i] & kMask) == kMrsTpidrro) {
          w[i] = kMovX18 | (w[i] & 31u);
          ++patched;
        }
      }
    }
  }
  return patched;
}

inline bool pread_full(int fd, uint8_t* dst, size_t bytes, uint64_t offset) {
  for (size_t done = 0; done < bytes;) {
    const ssize_t n = ::pread(fd, dst + done, std::min<size_t>(bytes - done, 64u << 20),
                              static_cast<off_t>(offset + done));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    done += static_cast<size_t>(n);
  }
  return true;
}

inline void futex_wake_shared(std::atomic<uint32_t>* word, int count) {
  (void)syscall(SYS_futex, reinterpret_cast<uint32_t*>(word), FUTEX_WAKE, count,
                nullptr, nullptr, 0);
}

inline void futex_wait_shared(std::atomic<uint32_t>* word, uint32_t expect,
                              const timespec* timeout = nullptr) {
  (void)syscall(SYS_futex, reinterpret_cast<uint32_t*>(word), FUTEX_WAIT, expect,
                timeout, nullptr, 0);
}

inline uint64_t monotonic_ns() {
  timespec ts{};
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

// Populates chunk `c` in-place through a writable mapping of the shared
// anonymous object (`write_ptr`, or `ch.addr` if null). Pure syscalls, zero
// heap allocations.
inline bool populate_chunk_rw(SharedTable& t, uint32_t c, int fd, bool apply_patches,
                              bool punch_zeros, bool drop_ptes, uint8_t* write_ptr = nullptr) {
  if (c >= t.chunk_count || fd < 0) return false;
  const auto& ch = t.chunks[c];
  auto* dst = write_ptr ? write_ptr : reinterpret_cast<uint8_t*>(ch.addr);
  const uint64_t began = monotonic_ns();
  if (!pread_full(fd, dst, ch.size, ch.file_off)) return false;
  (void)posix_fadvise(fd, static_cast<off_t>(ch.file_off), static_cast<off_t>(ch.size),
                      POSIX_FADV_DONTNEED);
  if (apply_patches) {
    (void)patch_tpidrro_in_chunk(dst, ch.addr, ch.size, t.code_ranges, t.code_count);
  }
  size_t skipped = 0;
  if (punch_zeros && (t.page_size == 4096 || t.page_size == 16384)) {
    skipped = pressure::sparse_zeros(dst, ch.size, t.page_size, [](void* p, size_t n) {
      return ::madvise(p, n, MADV_REMOVE) == 0;
    });
  }
  __builtin___clear_cache(reinterpret_cast<char*>(dst), reinterpret_cast<char*>(dst + ch.size));
  if (drop_ptes) {
    (void)::madvise(dst, ch.size, MADV_DONTNEED);
  }
  const uint64_t ended = monotonic_ns();
  t.ready_chunks.fetch_add(1, std::memory_order_relaxed);
  t.populated_bytes.fetch_add(ch.size - skipped, std::memory_order_relaxed);
  if (skipped) t.sparse_bytes.fetch_add(skipped, std::memory_order_relaxed);
  if (ended >= began) t.fill_ns.fetch_add(ended - began, std::memory_order_relaxed);
  return true;
}

// Pure-syscall worker loop executed in the dedicated single-threaded filler
// child forked from launchd before lazy spans become PROT_NONE.
// Uses a single scratch VA slot via `mremap(old_size=0)` and unmaps it with
// `MAP_FIXED PROT_NONE` after every chunk so `hsm-cache-fill` retains ~0 extra
// VmPTE even after populating thousands of chunks.
[[noreturn]] inline void run_filler_loop(SharedTable* t, pid_t parent_pid) {
  (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
  if (getppid() != parent_pid) _exit(0);
  (void)prctl(PR_SET_NAME, "hsm-cache-fill", 0, 0, 0);

  int fds[kMaxFiles];
  for (uint32_t i = 0; i < kMaxFiles; ++i) fds[i] = -1;

  size_t max_chunk = 0;
  for (uint32_t c = 0; c < t->chunk_count; ++c) {
    if (t->chunks[c].size > max_chunk) max_chunk = t->chunks[c].size;
  }
  void* scratch = MAP_FAILED;
  if (max_chunk > 0) {
    scratch = ::mmap(nullptr, max_chunk, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  }

  t->filler_pid.store(getpid(), std::memory_order_release);
  t->filler_ready.store(1, std::memory_order_release);
  futex_wake_shared(&t->filler_ready, INT32_MAX);

  uint32_t last_seq = t->req_seq.load(std::memory_order_acquire);
  for (;;) {
    uint32_t cur_seq = t->req_seq.load(std::memory_order_acquire);
    while (cur_seq == last_seq) {
      if (getppid() != parent_pid) _exit(0);
      timespec wait_ts{5, 0};
      futex_wait_shared(&t->req_seq, last_seq, &wait_ts);
      cur_seq = t->req_seq.load(std::memory_order_acquire);
    }
    const uint32_t c = t->req_chunk;
    if (c < t->chunk_count && t->chunk_state[c].load(std::memory_order_acquire) == kEmpty) {
      const auto& ch = t->chunks[c];
      const uint16_t fidx = t->spans[ch.span_idx].file_idx;
      if (fidx < t->file_count && fds[fidx] < 0) {
        fds[fidx] = ::open(t->files[fidx], O_RDONLY | O_CLOEXEC);
      }
      bool ok = false;
      if (fidx < t->file_count && fds[fidx] >= 0) {
        bool used_scratch = false;
        if (scratch != MAP_FAILED && ch.size <= max_chunk) {
          void* alias = ::mremap(reinterpret_cast<void*>(ch.addr), 0, ch.size,
                                 MREMAP_MAYMOVE | MREMAP_FIXED, scratch);
          if (alias == scratch) {
            used_scratch = true;
            ok = populate_chunk_rw(*t, c, fds[fidx], true, true, false,
                                   static_cast<uint8_t*>(scratch));
            (void)::mmap(scratch, max_chunk, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
          }
        }
        if (!used_scratch) {
          ok = populate_chunk_rw(*t, c, fds[fidx], true, true, true);
        }
      }
      t->fill_count.fetch_add(1, std::memory_order_relaxed);
      t->chunk_state[c].store(ok ? kReady : kFailed, std::memory_order_release);
    }
    last_seq = cur_seq;
    t->resp_seq.store(last_seq, std::memory_order_release);
    futex_wake_shared(&t->resp_seq, INT32_MAX);
  }
}

// Process-local state tracking which lazy RX chunks and file_ro chunks are
// currently mapped in this address space. Inherited across fork() under
// `map_lock`.
struct LocalState {
  std::atomic_flag map_lock = ATOMIC_FLAG_INIT;
  std::atomic<uint64_t> rx_bits[(kMaxChunks + 63) / 64]{};
  std::atomic<uint64_t> rx_file_ro_bits[(kMaxChunks + 63) / 64]{};
  std::atomic<uint64_t> rx_span_dirty[(kMaxSpans + 63) / 64]{};
  std::atomic<uint64_t> ro_bits[(kMaxRoChunks + 63) / 64]{};
  std::atomic<uint64_t> ro_pinned[(kMaxRoChunks + 63) / 64]{};
  std::atomic<uint64_t> ro_span_dirty[(kMaxRoSpans + 63) / 64]{};
  std::atomic<uint32_t> rx_gen{0};
  std::atomic<uint32_t> mapped_rx_count{0};
  std::atomic<uint32_t> eager_rx_count{0};
  std::atomic<uint32_t> mapped_ro_count{0};
  std::atomic<uint32_t> pinned_ro_count{0};
  std::atomic<bool> jit_requested{false};

  void lock() {
    while (map_lock.test_and_set(std::memory_order_acquire)) {}
  }
  void unlock() {
    map_lock.clear(std::memory_order_release);
  }
  void reset_lock_after_fork() {
    map_lock.clear(std::memory_order_release);
  }

  void reset() {
    for (auto& w : rx_bits) w.store(0, std::memory_order_relaxed);
    for (auto& w : rx_file_ro_bits) w.store(0, std::memory_order_relaxed);
    for (auto& w : rx_span_dirty) w.store(0, std::memory_order_relaxed);
    for (auto& w : ro_bits) w.store(0, std::memory_order_relaxed);
    for (auto& w : ro_pinned) w.store(0, std::memory_order_relaxed);
    for (auto& w : ro_span_dirty) w.store(0, std::memory_order_relaxed);
    rx_gen.store(0, std::memory_order_relaxed);
    mapped_rx_count.store(0, std::memory_order_relaxed);
    eager_rx_count.store(0, std::memory_order_relaxed);
    mapped_ro_count.store(0, std::memory_order_relaxed);
    pinned_ro_count.store(0, std::memory_order_relaxed);
    jit_requested.store(false, std::memory_order_relaxed);
    map_lock.clear(std::memory_order_release);
  }

  bool is_rx(uint32_t c) const {
    return c < kMaxChunks &&
           ((rx_bits[c >> 6].load(std::memory_order_acquire) >> (c & 63)) & 1ull) != 0;
  }

  void mark_rx(uint32_t c, uint32_t span_idx) {
    if (c >= kMaxChunks) return;
    if (span_idx < kMaxSpans) {
      rx_span_dirty[span_idx >> 6].fetch_or(1ull << (span_idx & 63), std::memory_order_release);
    }
    const uint64_t bit = 1ull << (c & 63);
    if ((rx_bits[c >> 6].fetch_or(bit, std::memory_order_acq_rel) & bit) == 0) {
      mapped_rx_count.fetch_add(1, std::memory_order_relaxed);
      rx_gen.fetch_add(1, std::memory_order_release);
    }
  }

  void mark_rx_eager(uint32_t c) {
    if (c >= kMaxChunks) return;
    const uint64_t bit = 1ull << (c & 63);
    if ((rx_bits[c >> 6].fetch_or(bit, std::memory_order_acq_rel) & bit) == 0) {
      mapped_rx_count.fetch_add(1, std::memory_order_relaxed);
      eager_rx_count.fetch_add(1, std::memory_order_relaxed);
      rx_gen.fetch_add(1, std::memory_order_release);
    }
  }

  void clear_rx(uint32_t c) {
    if (c >= kMaxChunks) return;
    const uint64_t bit = 1ull << (c & 63);
    if ((rx_bits[c >> 6].fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0) {
      mapped_rx_count.fetch_sub(1, std::memory_order_relaxed);
    }
  }

  bool is_rx_file_ro(uint32_t c) const {
    return c < kMaxChunks &&
           ((rx_file_ro_bits[c >> 6].load(std::memory_order_acquire) >> (c & 63)) & 1ull) != 0;
  }

  void mark_rx_file_ro(uint32_t c) {
    if (c >= kMaxChunks) return;
    rx_file_ro_bits[c >> 6].fetch_or(1ull << (c & 63), std::memory_order_acq_rel);
  }

  void clear_rx_file_ro(uint32_t c) {
    if (c >= kMaxChunks) return;
    rx_file_ro_bits[c >> 6].fetch_and(~(1ull << (c & 63)), std::memory_order_acq_rel);
  }

  bool is_rx_span_dirty(uint32_t s) const {
    return s < kMaxSpans &&
           ((rx_span_dirty[s >> 6].load(std::memory_order_acquire) >> (s & 63)) & 1ull) != 0;
  }

  void clear_rx_span_dirty(uint32_t s) {
    if (s >= kMaxSpans) return;
    rx_span_dirty[s >> 6].fetch_and(~(1ull << (s & 63)), std::memory_order_acq_rel);
  }

  bool is_ro(uint32_t c) const {
    return c < kMaxRoChunks &&
           ((ro_bits[c >> 6].load(std::memory_order_acquire) >> (c & 63)) & 1ull) != 0;
  }

  void mark_ro(uint32_t c, uint32_t span_idx) {
    if (c >= kMaxRoChunks) return;
    if (span_idx < kMaxRoSpans) {
      ro_span_dirty[span_idx >> 6].fetch_or(1ull << (span_idx & 63), std::memory_order_release);
    }
    const uint64_t bit = 1ull << (c & 63);
    if ((ro_bits[c >> 6].fetch_or(bit, std::memory_order_acq_rel) & bit) == 0) {
      mapped_ro_count.fetch_add(1, std::memory_order_relaxed);
      rx_gen.fetch_add(1, std::memory_order_release);
    }
  }

  void clear_ro(uint32_t c) {
    if (c >= kMaxRoChunks) return;
    const uint64_t bit = 1ull << (c & 63);
    if ((ro_bits[c >> 6].fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0) {
      mapped_ro_count.fetch_sub(1, std::memory_order_relaxed);
    }
  }

  bool is_ro_span_dirty(uint32_t s) const {
    return s < kMaxRoSpans &&
           ((ro_span_dirty[s >> 6].load(std::memory_order_acquire) >> (s & 63)) & 1ull) != 0;
  }

  void clear_ro_span_dirty(uint32_t s) {
    if (s >= kMaxRoSpans) return;
    ro_span_dirty[s >> 6].fetch_and(~(1ull << (s & 63)), std::memory_order_acq_rel);
  }

  bool is_ro_pinned(uint32_t c) const {
    return c < kMaxRoChunks &&
           ((ro_pinned[c >> 6].load(std::memory_order_acquire) >> (c & 63)) & 1ull) != 0;
  }

  void mark_ro_pinned(uint32_t c) {
    if (c >= kMaxRoChunks) return;
    const uint64_t bit = 1ull << (c & 63);
    if ((ro_pinned[c >> 6].fetch_or(bit, std::memory_order_acq_rel) & bit) == 0) {
      pinned_ro_count.fetch_add(1, std::memory_order_relaxed);
    }
  }

  void clear_ro_pinned(uint32_t c) {
    if (c >= kMaxRoChunks) return;
    const uint64_t bit = 1ull << (c & 63);
    if ((ro_pinned[c >> 6].fetch_and(~bit, std::memory_order_acq_rel) & bit) != 0) {
      pinned_ro_count.fetch_sub(1, std::memory_order_relaxed);
    }
  }

  uint32_t mapped_total() const {
    return mapped_rx_count.load(std::memory_order_relaxed) +
           mapped_ro_count.load(std::memory_order_relaxed);
  }

  uint32_t reclaimable_total() const {
    const uint32_t rx = mapped_rx_count.load(std::memory_order_relaxed);
    const uint32_t erx = eager_rx_count.load(std::memory_order_relaxed);
    const uint32_t ro = mapped_ro_count.load(std::memory_order_relaxed);
    const uint32_t pro = pinned_ro_count.load(std::memory_order_relaxed);
    return (rx > erx ? rx - erx : 0) + (ro > pro ? ro - pro : 0);
  }
};

struct LocalHold {
  LocalState& s;
  explicit LocalHold(LocalState& st) : s(st) { s.lock(); }
  ~LocalHold() { s.unlock(); }
};

// Requests `cache_filler` to populate chunk `c` if not yet populated.
// Async-signal-safe: uses only shm::Lock + raw futex + kill(0) liveness probe.
inline bool ensure_chunk_populated(SharedTable* t, uint32_t c) {
  if (!t || c >= t->chunk_count) return false;
  uint8_t state = t->chunk_state[c].load(std::memory_order_acquire);
  if (state == kReady) return true;
  if (state == kFailed) return false;

  shm::Hold hold(t->fill_lock);
  state = t->chunk_state[c].load(std::memory_order_acquire);
  if (state == kReady) return true;
  if (state == kFailed) return false;

  const pid_t filler = t->filler_pid.load(std::memory_order_acquire);
  if (filler <= 0) return false;

  t->req_chunk = c;
  const uint32_t seq = t->req_seq.load(std::memory_order_relaxed) + 1;
  t->req_seq.store(seq, std::memory_order_release);
  futex_wake_shared(&t->req_seq, 1);

  for (unsigned waits = 0; waits < 15; ++waits) {
    const uint32_t resp = t->resp_seq.load(std::memory_order_acquire);
    if (resp == seq) break;
    timespec wait_ts{2, 0};
    futex_wait_shared(&t->resp_seq, resp, &wait_ts);
    if (t->resp_seq.load(std::memory_order_acquire) == seq) break;
    if (::kill(filler, 0) != 0 && errno == ESRCH) return false;
  }
  return t->chunk_state[c].load(std::memory_order_acquire) == kReady;
}

inline bool request_ohos_jit(LocalState& local) {
#if defined(__OHOS__)
  constexpr int kRequestJitMemory = 0x6a6974;
  if (!local.jit_requested.exchange(true, std::memory_order_acq_rel)) {
    return ::prctl(kRequestJitMemory, 0UL, 0UL, 0UL, 0UL) == 0;
  }
#else
  (void)local;
#endif
  return false;
}

// Caller holds `local.map_lock`.
inline bool map_chunk_rx_locked(const SharedTable* t, uint32_t c, LocalState& local) {
  const auto& ch = t->chunks[c];
  auto* dst = reinterpret_cast<void*>(ch.addr);
  if (t->alias_enabled) {
    const auto& sp = t->spans[ch.span_idx];
    if (!sp.alias_addr) return false;
    auto* src = reinterpret_cast<void*>(sp.alias_addr + (ch.addr - sp.addr));
    void* r = ::mremap(src, 0, ch.size, MREMAP_MAYMOVE | MREMAP_FIXED, dst);
    if (r == dst) return true;
    if (r == MAP_FAILED && (errno == EACCES || errno == EPERM)) {
      request_ohos_jit(local);
      r = ::mremap(src, 0, ch.size, MREMAP_MAYMOVE | MREMAP_FIXED, dst);
      if (r == dst) return true;
    }
    return false;
  }
  if (::mprotect(dst, ch.size, PROT_READ | PROT_EXEC) == 0) return true;
  if (errno == EACCES || errno == EPERM) {
    request_ohos_jit(local);
    if (::mprotect(dst, ch.size, PROT_READ | PROT_EXEC) == 0) return true;
  }
  return false;
}

// Caller holds `local.map_lock`.
inline bool map_rx_chunk_file_ro_locked(const SharedTable* t, uint32_t c) {
  const auto& ch = t->chunks[c];
  const auto& sp = t->spans[ch.span_idx];
  if (sp.file_idx >= t->file_count) return false;
  const int fd = ::open(t->files[sp.file_idx], O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  auto* dst = reinterpret_cast<void*>(ch.addr);
  void* r = ::mmap(dst, ch.size, PROT_READ, MAP_PRIVATE | MAP_FIXED | MAP_NORESERVE,
                   fd, static_cast<off_t>(ch.file_off));
  ::close(fd);
  return r == dst;
}

// Caller holds `local.map_lock`.
inline bool map_ro_chunk_locked(const SharedTable* t, uint32_t rc) {
  const auto& ch = t->ro_chunks[rc];
  const auto& sp = t->ro_spans[ch.span_idx];
  auto* dst = reinterpret_cast<void*>(ch.addr);
  if (sp.file_idx == kSnapFileIdx) {
    if (t->snap_fd < 0) { errno = EBADF; return false; }
    void* r = ::mmap(dst, ch.size, PROT_READ, MAP_PRIVATE | MAP_FIXED | MAP_NORESERVE,
                     t->snap_fd, static_cast<off_t>(ch.file_off));
    return r == dst;
  }
  if (sp.file_idx >= t->file_count) { errno = ENOENT; return false; }
  const int fd = ::open(t->files[sp.file_idx], O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  void* r = ::mmap(dst, ch.size, PROT_READ, MAP_PRIVATE | MAP_FIXED | MAP_NORESERVE,
                   fd, static_cast<off_t>(ch.file_off));
  const int map_err = errno;
  ::close(fd);
  if (r != dst) errno = map_err;
  return r == dst;
}

inline void barrier_after_map() {
#if defined(__aarch64__)
  asm volatile("dsb ish\n isb" ::: "memory");
#else
  std::atomic_thread_fence(std::memory_order_seq_cst);
#endif
}

// Async-signal-safe SIGSEGV handler hook. Returns true if the faulting
// instruction should be retried, false to fall through to normal handling.
inline bool handle_fault(SharedTable* t, LocalState& local, uint64_t addr, uint64_t pc) {
  if (!t) return false;
  const bool in_rx = (addr >= t->lo && addr < t->hi);
  const bool in_ro = (t->ro_enabled && addr >= t->ro_lo && addr < t->ro_hi);
  if (!in_rx && !in_ro) return false;
  const int saved = errno;

  static thread_local uint64_t last_rx_pc = 0;
  static thread_local uint64_t last_rx_addr = 0;
  static thread_local uint32_t last_rx_gen = 0;

  if (in_rx) {
    const uint32_t c = t->find_chunk(addr);
    if (c != kNoChunk) {
      const auto& ch = t->chunks[c];
      const bool exec_fault = (pc >= ch.addr && pc < ch.addr + ch.size);
      const bool want_file_ro = t->alias_enabled && !exec_fault &&
                                t->chunk_ro_only[c].load(std::memory_order_acquire) != 0;
      if (want_file_ro) {
        bool mapped_now = false;
        bool retry_stale = false;
        bool already_mapped = false;
        {
          LocalHold hold(local);
          if (local.is_rx(c)) {
            already_mapped = true;
            const uint32_t gen = local.rx_gen.load(std::memory_order_acquire);
            if (pc && (last_rx_pc != pc || last_rx_addr != addr || last_rx_gen != gen)) {
              last_rx_pc = pc;
              last_rx_addr = addr;
              last_rx_gen = gen;
              retry_stale = true;
            }
          } else {
            t->rx_ro_fault_count.fetch_add(1, std::memory_order_relaxed);
            if (map_rx_chunk_file_ro_locked(t, c)) {
              local.mark_rx_file_ro(c);
              local.mark_rx(c, ch.span_idx);
              mapped_now = true;
            }
          }
        }
        if (mapped_now) {
          barrier_after_map();
          errno = saved;
          return true;
        }
        if (already_mapped) {
          errno = saved;
          return retry_stale;
        }
        // Transient open()/mmap() failure (e.g. EMFILE): fall through to fd-free RX shmem alias.
      }

      const bool upgrading_global =
          exec_fault && t->chunk_ro_only[c].exchange(0, std::memory_order_acq_rel) != 0;
      // Ensure shared backing is populated outside `local.map_lock` so other
      // threads/trims never wait on filler IPC.
      if (t->chunk_state[c].load(std::memory_order_acquire) != kReady) {
        if (!ensure_chunk_populated(t, c)) {
          errno = saved;
          return false;
        }
      }
      bool mapped_now = false;
      bool retry_stale = false;
      {
        LocalHold hold(local);
        const bool upgrade_local = exec_fault && local.is_rx(c) && local.is_rx_file_ro(c);
        if (local.is_rx(c) && !upgrade_local) {
          const uint32_t gen = local.rx_gen.load(std::memory_order_acquire);
          if (pc && (last_rx_pc != pc || last_rx_addr != addr || last_rx_gen != gen)) {
            last_rx_pc = pc;
            last_rx_addr = addr;
            last_rx_gen = gen;
            retry_stale = true;
          }
        } else {
          t->fault_count.fetch_add(1, std::memory_order_relaxed);
          if (map_chunk_rx_locked(t, c, local)) {
            if (upgrade_local || upgrading_global) {
              t->rx_ro_upgrade_count.fetch_add(1, std::memory_order_relaxed);
            }
            local.clear_rx_file_ro(c);
            local.mark_rx(c, ch.span_idx);
            if (upgrade_local) local.rx_gen.fetch_add(1, std::memory_order_release);
            mapped_now = true;
          }
        }
      }
      if (mapped_now) {
        barrier_after_map();
        errno = saved;
        return true;
      }
      errno = saved;
      return retry_stale;
    }
  }

  if (in_ro) {
    const uint32_t rc = t->find_ro_chunk(addr);
    if (rc != kNoChunk) {
      const auto& ch = t->ro_chunks[rc];
      bool mapped_now = false;
      bool retry_stale = false;
      {
        LocalHold hold(local);
        if (local.is_ro(rc)) {
          const uint32_t gen = local.rx_gen.load(std::memory_order_acquire);
          if (pc && (last_rx_pc != pc || last_rx_addr != addr || last_rx_gen != gen)) {
            last_rx_pc = pc;
            last_rx_addr = addr;
            last_rx_gen = gen;
            retry_stale = true;
          }
        } else {
          t->ro_fault_count.fetch_add(1, std::memory_order_relaxed);
          if (map_ro_chunk_locked(t, rc)) {
            local.mark_ro(rc, ch.span_idx);
            mapped_now = true;
          }
        }
      }
      if (mapped_now) {
        barrier_after_map();
        errno = saved;
        return true;
      }
      errno = saved;
      return retry_stale;
    }
  }

  errno = saved;
  return false;
}

// Ensures every lazy RX or file_ro chunk overlapping [addr, addr + len) is
// mapped in this process. Used as an EFAULT retry path for direct Linux kernel
// syscalls (write/sendto) reading from guest pointers.
inline bool prepare_read(SharedTable* t, LocalState& local, uint64_t addr, size_t len) {
  if (!t || !len) return false;
  const uint64_t end = addr > UINT64_MAX - len ? UINT64_MAX : addr + len;
  const bool hit_rx = (addr < t->hi && end > t->lo);
  const bool hit_ro = (t->ro_enabled && addr < t->ro_hi && end > t->ro_lo);
  if (!hit_rx && !hit_ro) return false;
  const int saved = errno;
  bool made_progress = false;

  if (hit_rx) {
    uint64_t cur = std::max(addr, t->lo);
    const uint64_t stop = std::min(end, t->hi);
    while (cur < stop) {
      const uint32_t c = t->find_chunk(cur);
      if (c == kNoChunk) {
        uint64_t next_span = stop;
        for (uint32_t i = 0; i < t->span_count; ++i) {
          if (t->spans[i].addr > cur && t->spans[i].addr < next_span) next_span = t->spans[i].addr;
        }
        cur = next_span;
        continue;
      }
      const auto& ch = t->chunks[c];
      if (!local.is_rx(c)) {
        bool mapped_ro = false;
        if (t->alias_enabled && t->chunk_ro_only[c].load(std::memory_order_acquire) != 0) {
          LocalHold hold(local);
          if (!local.is_rx(c)) {
            t->rx_ro_fault_count.fetch_add(1, std::memory_order_relaxed);
            if (map_rx_chunk_file_ro_locked(t, c)) {
              local.mark_rx_file_ro(c);
              local.mark_rx(c, ch.span_idx);
              mapped_ro = true;
              made_progress = true;
            }
          } else {
            mapped_ro = true;
          }
        }
        if (!mapped_ro) {
          if (!ensure_chunk_populated(t, c)) {
            errno = saved;
            return made_progress;
          }
          LocalHold hold(local);
          if (!local.is_rx(c)) {
            t->fault_count.fetch_add(1, std::memory_order_relaxed);
            if (!map_chunk_rx_locked(t, c, local)) {
              errno = saved;
              return made_progress;
            }
            local.clear_rx_file_ro(c);
            local.mark_rx(c, ch.span_idx);
            made_progress = true;
          }
        }
      }
      cur = ch.addr + ch.size;
    }
  }

  if (hit_ro) {
    uint64_t cur = std::max(addr, t->ro_lo);
    const uint64_t stop = std::min(end, t->ro_hi);
    while (cur < stop) {
      const uint32_t rc = t->find_ro_chunk(cur);
      if (rc == kNoChunk) {
        uint64_t next_span = stop;
        for (uint32_t i = 0; i < t->ro_span_count; ++i) {
          if (t->ro_spans[i].addr > cur && t->ro_spans[i].addr < next_span) next_span = t->ro_spans[i].addr;
        }
        cur = next_span;
        continue;
      }
      const auto& ch = t->ro_chunks[rc];
      if (!local.is_ro(rc)) {
        LocalHold hold(local);
        if (!local.is_ro(rc)) {
          t->ro_fault_count.fetch_add(1, std::memory_order_relaxed);
          if (!map_ro_chunk_locked(t, rc)) {
            errno = saved;
            return made_progress;
          }
          local.mark_ro(rc, ch.span_idx);
          made_progress = true;
        }
      }
      cur = ch.addr + ch.size;
    }
  }

  if (made_progress) barrier_after_map();
  errno = saved;
  return made_progress;
}

inline bool prepare_iov(SharedTable* t, LocalState& local, const iovec* v, int count) {
  if (!t || !v || count <= 0) return false;
  bool any = false;
  for (int i = 0; i < count; ++i) {
    if (v[i].iov_base && v[i].iov_len &&
        prepare_read(t, local, reinterpret_cast<uintptr_t>(v[i].iov_base), v[i].iov_len)) {
      any = true;
    }
  }
  return any;
}

// Materializes any lazy read-only chunks overlapping [addr, addr + len) before
// a guest mprotect() changes their protection. When `pin_writable` is true
// (PROT_WRITE requested), marks those chunks pinned so idle PTE reclamation
// never drops guest writes before the next exec. Returns false (with errno set
// and any chunks newly mapped/pinned by this call rolled back) if backing
// materialization fails.
inline bool prepare_ro_protect(SharedTable* t, LocalState& local, uint64_t addr, size_t len,
                               bool pin_writable) {
  if (!t || !t->ro_enabled || !len) return true;
  const uint64_t end = addr > UINT64_MAX - len ? UINT64_MAX : addr + len;
  if (addr >= t->ro_hi || end <= t->ro_lo) return true;
  const int saved = errno;
  bool mapped_any = false;
  uint64_t added_map[(kMaxRoChunks + 63) / 64]{};
  uint64_t added_pin[(kMaxRoChunks + 63) / 64]{};
  bool any_added_map = false;
  bool any_added_pin = false;

  uint64_t cur = std::max(addr, t->ro_lo);
  const uint64_t stop = std::min(end, t->ro_hi);
  while (cur < stop) {
    const uint32_t rc = t->find_ro_chunk(cur);
    if (rc == kNoChunk) {
      uint64_t next_span = stop;
      for (uint32_t i = 0; i < t->ro_span_count; ++i) {
        if (t->ro_spans[i].addr > cur && t->ro_spans[i].addr < next_span) next_span = t->ro_spans[i].addr;
      }
      cur = next_span;
      continue;
    }
    const auto& ch = t->ro_chunks[rc];
    bool ok = true;
    int fail_err = 0;
    {
      LocalHold hold(local);
      if (!local.is_ro(rc)) {
        if (map_ro_chunk_locked(t, rc)) {
          local.mark_ro(rc, ch.span_idx);
          added_map[rc >> 6] |= 1ull << (rc & 63);
          any_added_map = true;
          mapped_any = true;
        } else {
          ok = false;
          fail_err = errno ? errno : EIO;
        }
      }
      if (ok && pin_writable && !local.is_ro_pinned(rc)) {
        local.mark_ro_pinned(rc);
        added_pin[rc >> 6] |= 1ull << (rc & 63);
        any_added_pin = true;
      }
    }
    if (!ok) {
      if (any_added_map || any_added_pin) {
        LocalHold hold(local);
        bool rolled_map = false;
        for (uint32_t w = 0; w < (kMaxRoChunks + 63) / 64; ++w) {
          uint64_t pm = added_pin[w];
          while (pm) {
            const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(pm));
            local.clear_ro_pinned((w << 6) + bit);
            pm &= pm - 1;
          }
          uint64_t mm = added_map[w];
          while (mm) {
            const uint32_t bit = static_cast<uint32_t>(__builtin_ctzll(mm));
            const uint32_t r = (w << 6) + bit;
            if (r < t->ro_chunk_count && local.is_ro(r) && !local.is_ro_pinned(r)) {
              const auto& rch = t->ro_chunks[r];
              void* res = ::mmap(reinterpret_cast<void*>(rch.addr), rch.size, PROT_NONE,
                                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
              if (res == reinterpret_cast<void*>(rch.addr)) {
                local.clear_ro(r);
                rolled_map = true;
              }
            }
            mm &= mm - 1;
          }
        }
        if (rolled_map) local.rx_gen.fetch_add(1, std::memory_order_release);
      }
      errno = fail_err;
      return false;
    }
    cur = ch.addr + ch.size;
  }
  if (mapped_any) barrier_after_map();
  errno = saved;
  return true;
}

// Collapses all non-eager lazy RX spans (when alias_enabled) and all file_ro
// spans that have any mapped chunks back to a single PROT_NONE anonymous VMA
// via `MAP_FIXED`, invoking `free_pgtables()` and collapsing split VMAs.
// Returns total number of mapped chunks reclaimed.
inline uint32_t reclaim_local_ptes(SharedTable* t, LocalState& local, bool is_exec) {
  if (!t) return 0;
  uint32_t reclaimed = 0;
  bool bumped_gen = false;

  if (t->alias_enabled) {
    for (uint32_t s = 0; s < t->span_count; ++s) {
      const auto& sp = t->spans[s];
      if (!local.is_rx_span_dirty(s)) continue;
      LocalHold hold(local);
      if (sp.has_eager) {
        // Collapse every maximal contiguous run of non-eager chunks inside
        // spans that contain eager chunks (libsystem/libdispatch/IOKit),
        // keeping only the tiny permanent eager chunks mapped.
        bool span_clean = true;
        uint32_t k = 0;
        while (k < sp.chunk_count) {
          while (k < sp.chunk_count && t->chunk_eager[sp.first_chunk + k]) ++k;
          if (k >= sp.chunk_count) break;
          const uint32_t run_start = k;
          uint32_t run_mapped = 0;
          while (k < sp.chunk_count && !t->chunk_eager[sp.first_chunk + k]) {
            if (local.is_rx(sp.first_chunk + k)) ++run_mapped;
            ++k;
          }
          if (!run_mapped) continue;
          const uint64_t run_lo = t->chunks[sp.first_chunk + run_start].addr;
          const auto& last_ch = t->chunks[sp.first_chunk + k - 1];
          const uint64_t run_size = (last_ch.addr + last_ch.size) - run_lo;
          void* r = ::mmap(reinterpret_cast<void*>(run_lo), run_size, PROT_NONE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
          if (r == reinterpret_cast<void*>(run_lo)) {
            for (uint32_t j = run_start; j < k; ++j) {
              const uint32_t c = sp.first_chunk + j;
              local.clear_rx(c);
              local.clear_rx_file_ro(c);
            }
            reclaimed += run_mapped;
            bumped_gen = true;
          } else {
            span_clean = false;
          }
        }
        if (span_clean) local.clear_rx_span_dirty(s);
        continue;
      }
      uint32_t span_cnt = 0;
      for (uint32_t k = 0; k < sp.chunk_count; ++k) {
        if (local.is_rx(sp.first_chunk + k)) ++span_cnt;
      }
      if (!span_cnt) {
        local.clear_rx_span_dirty(s);
        continue;
      }
      void* r = ::mmap(reinterpret_cast<void*>(sp.addr), sp.size, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
      if (r == reinterpret_cast<void*>(sp.addr)) {
        for (uint32_t k = 0; k < sp.chunk_count; ++k) {
          const uint32_t c = sp.first_chunk + k;
          local.clear_rx(c);
          local.clear_rx_file_ro(c);
        }
        local.clear_rx_span_dirty(s);
        reclaimed += span_cnt;
        bumped_gen = true;
      }
    }
  } else if (is_exec) {
    // Fallback mode without shadow alias: drop PTE entries via MADV_DONTNEED.
    for (uint32_t s = 0; s < t->span_count; ++s) {
      if (!local.is_rx_span_dirty(s)) continue;
      const auto& sp = t->spans[s];
      for (uint32_t k = 0; k < sp.chunk_count; ++k) {
        const uint32_t c = sp.first_chunk + k;
        if (local.is_rx(c)) {
          (void)::madvise(reinterpret_cast<void*>(t->chunks[c].addr), t->chunks[c].size, MADV_DONTNEED);
        }
      }
    }
  }

  if (t->ro_enabled) {
    for (uint32_t s = 0; s < t->ro_span_count; ++s) {
      const auto& sp = t->ro_spans[s];
      if (!local.is_ro_span_dirty(s) && !(is_exec && sp.file_idx == kSnapFileIdx)) continue;
      LocalHold hold(local);
      uint32_t span_cnt = 0;
      bool pinned_locked = false;
      for (uint32_t k = 0; k < sp.chunk_count; ++k) {
        const uint32_t rc = sp.first_chunk + k;
        if (local.is_ro(rc)) ++span_cnt;
        if (!is_exec && local.is_ro_pinned(rc)) pinned_locked = true;
      }
      if (!span_cnt && !is_exec) {
        local.clear_ro_span_dirty(s);
        continue;
      }
      if (pinned_locked) {
        // Reclaim only unpinned mapped chunks so guest-writable snapshot pages
        // stay intact while the rest of a large span still gives up its PTEs.
        for (uint32_t k = 0; k < sp.chunk_count; ++k) {
          const uint32_t rc = sp.first_chunk + k;
          if (!local.is_ro(rc) || local.is_ro_pinned(rc)) continue;
          const auto& ch = t->ro_chunks[rc];
          void* r = ::mmap(reinterpret_cast<void*>(ch.addr), ch.size, PROT_NONE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
          if (r == reinterpret_cast<void*>(ch.addr)) {
            local.clear_ro(rc);
            ++reclaimed;
            bumped_gen = true;
          }
        }
        continue;
      }
      void* r = ::mmap(reinterpret_cast<void*>(sp.addr), sp.size, PROT_NONE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
      if (r == reinterpret_cast<void*>(sp.addr)) {
        for (uint32_t k = 0; k < sp.chunk_count; ++k) {
          const uint32_t rc = sp.first_chunk + k;
          local.clear_ro(rc);
          if (is_exec) local.clear_ro_pinned(rc);
        }
        local.clear_ro_span_dirty(s);
        reclaimed += span_cnt;
        bumped_gen = true;
      }
    }
  }

  if (bumped_gen) {
    local.rx_gen.fetch_add(1, std::memory_order_release);
  }
  if (reclaimed) {
    if (is_exec) {
      t->exec_reset_chunks.fetch_add(reclaimed, std::memory_order_relaxed);
    } else {
      t->idle_trim_runs.fetch_add(1, std::memory_order_relaxed);
      t->idle_trimmed_chunks.fetch_add(reclaimed, std::memory_order_relaxed);
    }
  }
  return reclaimed;
}

inline void reset_local_on_exec(SharedTable* t, LocalState& local) {
  local.reset_lock_after_fork();
  (void)reclaim_local_ptes(t, local, true);
}

inline uint32_t trim_idle_ptes(SharedTable* t, LocalState& local) {
  return reclaim_local_ptes(t, local, false);
}

}  // namespace idroid::lazy_cache
