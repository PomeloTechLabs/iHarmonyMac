// SPDX-License-Identifier: GPL-3.0-or-later

#include "memobj.h"
#include "loader.h"
#include <charconv>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "host_memory.h"
#include "ipc.h"
#include "log.h"
#include "path.h"
#include "proc.h"
#include "shm.h"
#include "vm.h"
#include "mac_reuse.h"
#include "mac_mapping.h"

namespace idroid::memobj {
namespace {

// An entry (a VM object, in XNU's terms) lives while a port names it or a process has it
// mapped. Ports are counted here; mappings are not (they end with munmap and with a
// process's death), so entries no port names are looked for in the processes' maps from
// time to time and the unmapped ones freed (collect()).
struct Entry {
  bool used;
  bool immutable;  // true => CoW snapshot (VM_COPY / vm_copy); clients always map MAP_PRIVATE
  Ledger ledger;
  int32_t owner;   // host pid of the process that made it
  int32_t ports;   // kernel-object ports naming it (and 1 while it is being made)
  uint64_t size;
};

constexpr int kEntries = 4096;
constexpr uint64_t kCowMinSize = 64 * 1024;  // minimum size for zero-copy CoW snapshots
constexpr uint64_t kHostPage = 4096;

struct Table {
  shm::Lock lock;
  int32_t used;        // entries in use
  int32_t collect_at;  // collect when `used` reaches this
  uint64_t bytes_since_scan;
  Entry entries[kEntries];
};

Table* g;

// Per-process cache of memory-entry mappings and write-protected CoW snapshot ranges.
// Protected by an async-signal-safe spinlock that is NEVER held across guest memory
// dereferences, so on_write_fault() can safely acquire it from SIGSEGV context.
struct LocalMap {
  uint64_t lo, hi;
  int entry_id;       // > 0: mem-<entry_id>; 0: transient write-guard during snapshot copy
  uint64_t file_off;  // offset into mem-<entry_id>
  int orig_prot;      // logical guest protection
  bool cow_ro;        // true => host mapping is write-protected (orig_prot & ~PROT_WRITE)
  bool shared;        // true => MAP_SHARED on mutable mem-<entry_id>
  bool immutable;     // true => entry_id is an immutable CoW snapshot
};

constexpr int kLocalMaps = 512;
LocalMap g_local[kLocalMaps];
int g_local_used = 0;
std::atomic_flag g_local_lock = ATOMIC_FLAG_INIT;
std::atomic<uint32_t> g_local_count{0};
std::atomic<uint32_t> g_cow_count{0};

struct LocalGuard {
  LocalGuard() { while (g_local_lock.test_and_set(std::memory_order_acquire)) {} }
  ~LocalGuard() { g_local_lock.clear(std::memory_order_release); }
};

inline void erase_slot_locked(int i) {
  if (i < 0 || i >= g_local_used) return;
  if (g_local[i].cow_ro) g_cow_count.fetch_sub(1, std::memory_order_relaxed);
  --g_local_used;
  if (i < g_local_used) g_local[i] = g_local[g_local_used];
  g_local[g_local_used] = {};
  g_local_count.store(static_cast<uint32_t>(g_local_used), std::memory_order_relaxed);
}

bool insert_slot_locked(const LocalMap& m) {
  if (g_local_used >= kLocalMaps) {
    // Evict a non-write-protected entry (safe: only loses fast-path reuse hint).
    int victim = -1;
    for (int i = 0; i < g_local_used; ++i) {
      if (!g_local[i].cow_ro) {
        victim = i;
        break;
      }
    }
    if (victim < 0) return false;
    erase_slot_locked(victim);
  }
  g_local[g_local_used++] = m;
  g_local_count.store(static_cast<uint32_t>(g_local_used), std::memory_order_relaxed);
  if (m.cow_ro) g_cow_count.fetch_add(1, std::memory_order_relaxed);
  return true;
}

// Removes or splits any LocalMap overlapping [lo, hi). If splitting a cow_ro entry cannot
// allocate a slot for the surviving right tail, unprotects that tail so no writable page
// is ever left write-protected without a LocalMap entry.
void remove_overlap_locked(uint64_t lo, uint64_t hi) {
  if (hi <= lo || g_local_used == 0) return;
  for (int i = g_local_used - 1; i >= 0; --i) {
    if (i >= g_local_used) continue;
    LocalMap& m = g_local[i];
    if (m.hi <= lo || m.lo >= hi) continue;
    if (lo <= m.lo && hi >= m.hi) {
      erase_slot_locked(i);
    } else if (lo <= m.lo) {
      uint64_t delta = hi - m.lo;
      m.lo = hi;
      m.file_off += delta;
    } else if (hi >= m.hi) {
      m.hi = lo;
    } else {
      LocalMap right = m;
      right.lo = hi;
      right.file_off += (hi - m.lo);
      m.hi = lo;
      if (!insert_slot_locked(right) && right.cow_ro && (right.orig_prot & PROT_WRITE)) {
        mprotect(reinterpret_cast<void*>(right.lo), right.hi - right.lo, right.orig_prot);
      }
    }
  }
}

void ensure_table() {
  // The first use happens in the first process (launchd) before any fork that needs it;
  // creating it later in a child would not be seen by the others.
  static bool done = false;
  if (done) return;
  done = true;
  if (!g) g = shm::make<Table>();
}

// Entries live in files beside the guest root, so every process can open them by name
// (another process's memfd cannot be reopened through /proc under Android's policy).
void file_of(int i, char* out, size_t cap) {
  snprintf(out, cap, "%s/mem-%d", path::shm_dir(), i);
}

// An fd for entry i in this process.
int fd_for(int i, bool rdonly = false) {
  shm::Hold h(g->lock);
  if (!g->entries[i].used) return -1;
  char p[path::kMax + 64];
  file_of(i, p, sizeof p);
  int fd = open(p, (rdonly ? O_RDONLY : O_RDWR) | O_CLOEXEC);
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
  if (fd >= 0 && !mac_mapping::pin(fd)) { close(fd); return -1; }
#endif
  if (fd < 0) logf("ikernel: memory entry %d: open %s: %s", i, p, strerror(errno));
  return fd;
}

// Frees entry i: its file goes; pages still mapped somewhere stay with those mappings.
// Lock held.
void free_entry(int i) {
  char p[path::kMax + 64];
  file_of(i, p, sizeof p);
  unlink(p);
  g->entries[i].used = false;
  g->used--;
}

// Frees the entries that no port names and no process maps. Lock held.
void collect() {
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
  // Enforce the same lifetime in debug and release. Sandbox visibility
  // of another live task's /proc/<pid>/maps is not guaranteed.
  int freed=0;
  uint64_t released=0;
  bool complete=true;
  for (int i=1; i<kEntries; ++i) {
    auto& e=g->entries[i];
    if (!e.used || __atomic_load_n(&e.ports,__ATOMIC_ACQUIRE)>0) continue;
    char file[path::kMax+64];
    file_of(i,file,sizeof file);
    int fd=mac_mapping::claim(file);
    if (fd<0) {
      if (errno!=EWOULDBLOCK && errno!=EAGAIN) complete=false;
      continue;
    }
    released+=e.size;
    free_entry(i);
    close(fd);
    ++freed;
  }
#else
  static bool mapped[kEntries];
  memset(mapped, 0, sizeof mapped);
  int32_t pids[1024];
  int n = proc::host_pids(pids, 1024);
  // Every collector holds the same memory-entry lock, just like mapped[].
  // Keep a single process-local scan buffer across worker changes.
  static char chunk[16 << 10];
  static char line[1024];
  bool complete = true;
  for (int k = 0; k < n && complete; ++k) {
    char p[64];
    snprintf(p, sizeof p, "/proc/%d/maps", pids[k]);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
      // Gone is fine; a process that cannot be looked at may map anything.
      if (errno != ENOENT && errno != ESRCH) complete = false;
      continue;
    }
    size_t ll = 0;
    ssize_t got;
    while ((got = read(fd, chunk, sizeof chunk)) > 0) {
      for (ssize_t j = 0; j < got; ++j) {
        if (chunk[j] != '\n') {
          if (ll < sizeof line - 1) line[ll++] = chunk[j];
          continue;
        }
        line[ll] = 0;
        ll = 0;
        if (const char* m = strstr(line, "/.ikernel-shm/mem-")) {
          int id = atoi(m + strlen("/.ikernel-shm/mem-"));
          if (id > 0 && id < kEntries) mapped[id] = true;
        }
      }
    }
    if (got < 0) complete = false;
    if (ll > 0) {
      line[ll] = 0;
      if (const char* m = strstr(line, "/.ikernel-shm/mem-")) {
        int id = atoi(m + strlen("/.ikernel-shm/mem-"));
        if (id > 0 && id < kEntries) mapped[id] = true;
      }
    }
    close(fd);
  }
  int freed = 0;
  uint64_t released = 0;
  if (complete)
    for (int i = 1; i < kEntries; ++i)
      if (g->entries[i].used && __atomic_load_n(&g->entries[i].ports, __ATOMIC_ACQUIRE) <= 0 && !mapped[i]) {
        released += g->entries[i].size;
        free_entry(i);
        ++freed;
      }
#endif
  if (path::has_macos_firmlinks()) {
    ILOG(kLoad, "macOS memory sweep: freed %d entries (%llu MiB logical), live %d, complete %d",
         freed, (unsigned long long)(released >> 20), g->used, int(complete));
    g->bytes_since_scan = 0;
  }
  // Next time when as many again have been made (a scan reads every process's maps).
  g->collect_at = g->used * 2 < 1024 ? 1024 : g->used * 2;
  if (g->collect_at > kEntries - 64) g->collect_at = kEntries - 64;
  ILOG(kVm, "memory entries: %d freed, %d in use%s", freed, g->used, complete ? "" : " (a process could not be read)");
}

// One more port names entry i. False if there is no such entry (any more).
bool retain(int i, bool* is_immutable = nullptr) {
  shm::Hold h(g->lock);
  if (i <= 0 || i >= kEntries || !g->entries[i].used) return false;
  __atomic_add_fetch(&g->entries[i].ports, 1, __ATOMIC_ACQ_REL);
  if (is_immutable) *is_immutable = g->entries[i].immutable;
  return true;
}

// The access mask belongs to the port's view, not the shared backing.
// Use host pages for starts and guest pages for rounded lengths. Keeping
// denied bits in the upper three bits makes a bare object ID unrestricted.
struct EntryView {
  static constexpr unsigned id_bits=12, start_bits=25, length_bits=24;
  static constexpr uint64_t start_mask=(1ull<<start_bits)-1;
  static constexpr uint64_t length_mask=(1ull<<length_bits)-1;
  static_assert(kEntries==1<<id_bits && id_bits+start_bits+length_bits==61);
  static_assert((128ull << 30) / kHostPage <= start_mask + 1 &&
                (vm::kMaxWideSize - vm::kPage) / vm::kPage <= length_mask);
  int id;
  uint64_t start, length;
  unsigned access=7;
  static EntryView decode(uint64_t handle) {
    return {int(handle&(kEntries-1)),((handle>>id_bits)&start_mask)*kHostPage,
            ((handle>>(id_bits+start_bits))&length_mask)*vm::kPage,
            unsigned(handle>>61)^7u};
  }
  uint64_t encode() const {
    return uint64_t(id) | ((start/kHostPage)<<id_bits) |
           ((length/vm::kPage)<<(id_bits+start_bits)) | (uint64_t(access^7u)<<61);
  }
  static constexpr unsigned requested(unsigned prot,unsigned limit) {
    // VM_PROT_IS_MASK permits the kernel to intersect the requested bits.
    return (prot & 7u) & ((prot & 0x40u) ? limit : 7u);
  }
  bool contains(uint64_t relative, uint64_t bytes) const {
    return relative <= length && bytes <= length - relative;
  }
};

uint32_t port_for(int i,unsigned permission) {
  return ipc::kobject_port(mig::Kobj::kMemEntry,EntryView{i,0,0,permission&7u}.encode());
}

// Retain exactly one reference for the new port. Never hold the table
// lock across IPC, which can synchronously release another memory port.
int sub_entry(EntryView parent, uint64_t offset, uint64_t len, uint64_t* size, uint32_t* name,
              unsigned permission) {
  if (!parent.id || offset % kHostPage || len % vm::kPage ||
      len / vm::kPage > EntryView::length_mask) return 4;
  const auto rights=EntryView::requested(permission,parent.access);
  if ((rights & ~parent.access) || (!rights && (permission & 0x40u))) return 2;
  EntryView child{};
  {
    shm::Hold h(g->lock);
    Entry& e = g->entries[parent.id];
    if (!e.used) return 4;
    if (!parent.length) parent.length = e.size;
    if (!parent.contains(offset, len) || offset > EntryView::start_mask * kHostPage - parent.start)
      return 4;
    child = {parent.id, parent.start + offset, len, rights};
    __atomic_add_fetch(&e.ports, 1, __ATOMIC_ACQ_REL);
  }
  *size = len;
  *name = ipc::kobject_port(mig::Kobj::kMemEntry, child.encode());
  return 0;
}

int new_backing(uint64_t len, int* index, bool immutable, Ledger ledger = Ledger::None) {
  int idx;
  {
    shm::Hold h(g->lock);
    if (g->collect_at == 0) g->collect_at = 1024;
    // A single full-screen entry is ~10 MiB. The count threshold alone
    // lets several GiB accumulate before any dead mappings are reclaimed.
    const bool desktop = path::has_macos_firmlinks();
    if (g->used >= g->collect_at || (desktop && g->bytes_since_scan >= (384ull << 20))) collect();
    if (desktop && len >= (1ull << 20)) {
      struct statfs st{};
      if (!statfs(path::shm_dir(), &st) && st.f_bsize > 0) {
        const uint64_t available = uint64_t(st.f_bavail) * st.f_bsize;
        constexpr uint64_t reserve = 256ull << 20;
        if (available <= reserve || len > available - reserve) {
          errno = ENOSPC;
          return -1;
        }
      }
    }
    idx = -1;
    for (int pass = 0; pass < 2 && idx < 0; ++pass) {
      for (int i = 1; i < kEntries; ++i)
        if (!g->entries[i].used) {
          g->entries[i] = {true, immutable, ledger, static_cast<int32_t>(getpid()), 1, len};
          idx = i;
          break;
        }
      if (idx < 0 && pass == 0) collect();
    }
    if (idx >= 0) {
      ++g->used;
      if (desktop) g->bytes_since_scan += len;
    }
  }
  if (idx < 0) {
    logf("ikernel: out of memory entries");
    return -1;
  }
  char p[path::kMax + 64];
  mkdir(path::shm_dir(), 0777);
  file_of(idx, p, sizeof p);
  int fd = open(p, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
  if (fd >= 0 && !mac_mapping::pin(fd)) { close(fd); fd=-1; }
#endif
  if (fd < 0 || ftruncate(fd, static_cast<off_t>(len)) != 0) {
    logf("ikernel: memory entry %d of %llu bytes: %s", idx, (unsigned long long)len, strerror(errno));
    if (fd >= 0) close(fd);
    shm::Hold h(g->lock);
    free_entry(idx);
    return -1;
  }
  *index = idx;
  return fd;
}

// Copy readable spans in bulk. The caller decides which faults leave zero-filled pages: the
// rest of the page src + off is in (src need not be page-aligned) is then zeros in dst.
template <typename Fault>
int read_guest_bytes(void* dst, uint64_t src, uint64_t len, Fault fault) {
  uint64_t off = 0;
  while (off < len) {
    ssize_t got = copy_local(static_cast<uint8_t*>(dst) + off,
                             reinterpret_cast<const void*>(src + off), len - off);
    if (got > 0) {
      off += static_cast<uint64_t>(got);
      continue;
    }
    if (int kr = fault(src + off, got < 0 ? errno : EFAULT); kr) return kr;
    const uint64_t skip = std::min(len - off, kHostPage - ((src + off) & (kHostPage - 1)));
    memset(static_cast<uint8_t*>(dst) + off, 0, skip);
    off += skip;
  }
  return 0;
}

void safe_copy_from_guest(void* dst, uint64_t src, uint64_t len, int log_idx) {
  read_guest_bytes(dst, src, len, [&](uint64_t addr, int) {
    ILOG(kVm, "memory entry %d: page %#llx unreadable, left zero", log_idx,
         (unsigned long long)addr);
    return 0;
  });
}

// One line of /proc/self/maps: the host mapping containing an address.
struct MapInfo {
  uint64_t lo, hi, offset;
  int prot;
  bool shared;
  char path[path::kMax];
};

// Unlocked VM lookups still need independent storage on every thread.
// Lines spanning reads are assembled in g_maps_line.
thread_local char g_maps_chunk[16 << 10];
thread_local char g_maps_line[1024];

// Streams host mappings from the first one intersecting or following addr.
template <typename Visit>
void visit_maps(uint64_t addr, Visit visit) {
  int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  size_t ll = 0;
  bool done = false;
  ssize_t got;
  auto parse_line = [&]() {
    g_maps_line[ll] = 0;
    ll = 0;
    unsigned long long lo = 0, hi = 0, off = 0;
    char perms[8] = {};
    int pos = 0;
    if (sscanf(g_maps_line, "%llx-%llx %7s %llx %*s %*s%n", &lo, &hi, perms, &off, &pos) < 4)
      return;
    if (hi <= addr) return;
    int prot = (perms[0] == 'r' ? PROT_READ : 0) | (perms[1] == 'w' ? PROT_WRITE : 0) |
               (perms[2] == 'x' ? PROT_EXEC : 0);
    done = !visit(lo, hi, off, prot, perms[3] == 's', g_maps_line + pos);
  };
  // Read a single small batch for low mappings, then scan at full size.
  size_t batch = 4096;
  while (!done && (got = read(fd, g_maps_chunk, batch)) > 0) {
    batch = sizeof g_maps_chunk;
    const char* end = g_maps_chunk + got;
    for (const char* p = g_maps_chunk; p < end && !done;) {
      const auto* nl = static_cast<const char*>(memchr(p, '\n', end - p));
      const char* stop = nl ? nl : end;
      // No mapping ending at or below addr can affect this walk. Skip
      // copying and parsing its path, permissions and file identity. Never
      // cache answers or guess when the line crosses a read boundary.
      if (nl && !ll) {
        const auto* dash = static_cast<const char*>(memchr(p, '-', stop - p));
        if (dash) {
          uint64_t hi;
          auto result = std::from_chars(dash + 1, stop, hi, 16);
          if (result.ec == std::errc{} && result.ptr < stop && *result.ptr == ' ' && hi <= addr) {
            p = nl + 1;
            continue;
          }
        }
      }
      const size_t n = std::min<size_t>(stop - p, sizeof g_maps_line - 1 - ll);
      memcpy(g_maps_line + ll, p, n);
      ll += n;
      if (!nl) break;
      parse_line();
      p = nl + 1;
    }
  }
  if (!done && ll > 0) parse_line();
  close(fd);
}

bool map_info(uint64_t addr, MapInfo* out) {
  bool found = false;
  visit_maps(addr, [&](uint64_t lo, uint64_t hi, uint64_t off, int prot, bool shared, const char* p) {
    if (lo <= addr) {
      out->lo = lo;
      out->hi = hi;
      out->offset = off;
      out->prot = prot;
      out->shared = shared;
      while (*p == ' ') ++p;
      snprintf(out->path, sizeof out->path, "%s", p);
      found = true;
    }
    return false;
  });
  return found;
}

// Fast lookup of a local memory-entry mapping covering [addr, addr + len).
bool find_local_covering(uint64_t addr, uint64_t len, LocalMap* out) {
  if (g_local_count.load(std::memory_order_relaxed) == 0) return false;
  LocalGuard lg;
  for (int i = 0; i < g_local_used; ++i) {
    const LocalMap& m = g_local[i];
    if (m.entry_id > 0 && m.lo <= addr && addr + len <= m.hi) {
      *out = m;
      return true;
    }
  }
  return false;
}

// A host VMA can cover multiple adjacent CoW records. Every byte must be logically writable.
bool writable_cow_range(uint64_t addr, uint64_t end) {
  if (g_cow_count.load(std::memory_order_relaxed) == 0) return false;
  LocalGuard lg;
  while (addr < end) {
    uint64_t next = addr;
    for (int i = 0; i < g_local_used; ++i) {
      const LocalMap& m = g_local[i];
      if (m.cow_ro && (m.orig_prot & PROT_WRITE) && m.lo <= addr && m.hi > addr) {
        next = m.hi;
        break;
      }
    }
    if (next == addr) return false;
    addr = next;
  }
  return true;
}

// What mach_vm_copy returns (kern_return_t).
constexpr int kKernInvalidAddress = 1;
constexpr int kKernProtectionFailure = 2;
constexpr int kKernResourceShortage = 6;

// kSnapshot: one private mapping, readable and writable, covers the destination, which a
// CoW snapshot may replace. kBytes: the bytes are copied into the mappings that are there.
enum class CopyTarget { kBytes, kSnapshot };

int mapping_access_failure(uint64_t addr, int prot) {
  // Free guest pages appear in the host's reserved range as PROT_NONE.
  if (prot == PROT_NONE && vm::is_free(vm::round_down(addr), vm::kPage)) return kKernInvalidAddress;
  return kKernProtectionFailure;
}

// A snapshot is a read-only private mapping of a memory entry's file until it is written:
// not for memory that cannot be read, nor code (a file in the app's data cannot be mapped
// executable there).
bool snapshot_prot(int prot) { return (prot & PROT_READ) && !(prot & PROT_EXEC); }

// Checks that every byte of the destination is mapped and writable (as XNU does before it
// overwrites any of it), and picks how a large aligned copy takes the bytes. *prot is the
// guest's protection of a kSnapshot destination.
int classify_copy_target(uint64_t dst, uint64_t size, CopyTarget* target, int* prot) {
  LocalMap local;
  if (find_local_covering(dst, size, &local)) {
    if (!(local.orig_prot & PROT_WRITE)) return kKernProtectionFailure;
    *target = local.shared || !snapshot_prot(local.orig_prot) ? CopyTarget::kBytes : CopyTarget::kSnapshot;
    *prot = local.orig_prot;
    return 0;
  }

  const uint64_t end = dst + size;
  for (int attempt = 0;; ++attempt) {
    uint64_t addr = dst, denied = 0;
    int kr = kKernInvalidAddress;  // if no mapping covers the next byte
    visit_maps(dst, [&](uint64_t lo, uint64_t hi, uint64_t, int host_prot, bool shared, const char*) {
      if (lo > addr) return false;
      const uint64_t next = std::min(hi, end);
      // A CoW snapshot keeps its pages read-only until they are written.
      const bool writable = (host_prot & PROT_WRITE) || writable_cow_range(addr, next);
      if (!writable) {
        denied = addr;
        kr = mapping_access_failure(addr, host_prot);
        return false;
      }
      if (next < end) {
        addr = next;
        return true;
      }
      // Only a whole private mapping, with its protection on the host, takes a snapshot.
      const bool whole = addr == dst && !shared && (host_prot & PROT_WRITE) && snapshot_prot(host_prot);
      *target = whole ? CopyTarget::kSnapshot : CopyTarget::kBytes;
      *prot = host_prot;
      kr = 0;
      return false;
    });
    // make_shareable holds its range read-only while it moves the bytes: wait, then look again.
    if (kr == kKernProtectionFailure && attempt < 2 && vm::write_held(denied)) continue;
    return kr;
  }
}

// Reads the guest's [src, src + size) into bytes. Pages of a readable file mapping that lie
// past the file's end read as zeros; any other fault fails the copy.
int stage_source(void* bytes, uint64_t src, uint64_t size) {
  // Reuse the mapping lookup for repeated page faults in the same file-backed VMA.
  uint64_t file_end = 0;
  return read_guest_bytes(bytes, src, size, [&](uint64_t addr, int error) {
    if (error != EFAULT) return error == ENOMEM ? kKernResourceShortage : kKernInvalidAddress;
    if (addr < file_end) return 0;

    MapInfo mi;
    if (!map_info(addr, &mi)) return kKernInvalidAddress;
    if (!(mi.prot & PROT_READ)) return mapping_access_failure(addr, mi.prot);
    // Retain the existing zero-fill for faults within readable file mappings, including EOF.
    if (mi.path[0] != '/') return kKernInvalidAddress;
    file_end = mi.hi;
    return 0;
  });
}

// Why a write at addr faulted, as mach_vm_copy reports it.
int write_fault_reason(uint64_t addr) {
  MapInfo mi;
  if (!map_info(addr, &mi) || mi.lo > addr) return kKernInvalidAddress;
  // A writable mapping faults where its file no longer covers it.
  if (logical_prot(addr, mi.prot) & PROT_WRITE) return kKernInvalidAddress;
  return mapping_access_failure(addr, mi.prot);
}

// Writes [from, from + size) of ikernel's memory at the guest's dst, without faulting the
// host: a page that cannot be written ends it with the reason.
int write_guest_bytes(uint64_t dst, const void* from, uint64_t size) {
  uint64_t off = 0;
  int retries = 0;
  while (off < size) {
    ssize_t got = copy_local(reinterpret_cast<void*>(dst + off),
                             static_cast<const uint8_t*>(from) + off, size - off);
    if (got > 0) {
      off += static_cast<uint64_t>(got);
      retries = 0;
      continue;
    }
    if (got < 0 && errno == ENOMEM) return kKernResourceShortage;
    // Where a guest store would have faulted into on_write_fault or make_shareable's wait:
    // a CoW guard taken since prepare_write, or a range make_shareable holds read-only.
    if (retries++ < 3 && (prepare_write(dst + off, size - off) || vm::write_held(dst + off))) continue;
    return write_fault_reason(dst + off);
  }
  return 0;
}

// Whether a store to every page of [addr, addr + len) would succeed now, asked of the host
// without storing anything: it faults the pages in for writing (Linux 5.14), which changes
// no byte and needs no read access. False where the host cannot say (an older kernel), or a
// page cannot be written: the mappings then tell which, and why.
bool writable_now(uint64_t addr, uint64_t len) {
  constexpr int kMadvPopulateWrite = 23;
  const uint64_t lo = addr & ~(kHostPage - 1);
  const uint64_t hi = (addr + len + kHostPage - 1) & ~(kHostPage - 1);
  const int saved_errno = errno;
  const bool ok = madvise(reinterpret_cast<void*>(lo), hi - lo, kMadvPopulateWrite) == 0;
  errno = saved_errno;
  return ok;
}

int install_bytes(uint64_t dst, const void* bytes, uint64_t size, bool dst_checked) {
  prepare_write(dst, size);
  const bool one_page = !((dst ^ (dst + size - 1)) & ~(kHostPage - 1));
  if (!dst_checked && !one_page && !writable_now(dst, size)) {
    CopyTarget target;
    int prot;
    if (int kr = classify_copy_target(dst, size, &target, &prot); kr) return kr;
  }
  return write_guest_bytes(dst, bytes, size);
}

// Copies through a staging buffer: the whole source is read before any destination byte is
// written, since it may overlap or alias the destination, or fault. A destination the caller
// has not checked is checked here once the source is known to be good, unless it lies in one
// host page: a write there is whole or not at all. So a copy that cannot finish writes nothing.
int copy_bytes(uint64_t src, uint64_t size, uint64_t dst, bool dst_checked) {
  // A small copy stages on the stack: a mapping made and unmade per call costs more than it.
  constexpr uint64_t kStackStage = 16 << 10;
  alignas(16) uint8_t on_stack[kStackStage];
  uint8_t* bytes = on_stack;
  if (size > kStackStage) {
    void* m = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) return kKernResourceShortage;
    bytes = static_cast<uint8_t*>(m);
  }
  int kr = stage_source(bytes, src, size);
  if (!kr) kr = install_bytes(dst, bytes, size, dst_checked);
  if (bytes != on_stack) munmap(bytes, size);
  return kr;
}

// Atomically registers a transient write-guard for [addr, addr + len) so any concurrent
// write while snapshotting flips the guard off (via on_write_fault). Returns true if the
// guard was installed and the range is now read-only.
bool begin_cow_guard(uint64_t addr, uint64_t len, int orig_prot) {
  LocalGuard lg;
  remove_overlap_locked(addr, addr + len);
  LocalMap m{addr, addr + len, 0, 0, orig_prot, true, false, true};
  if (!insert_slot_locked(m)) return false;
  if (orig_prot & PROT_WRITE) {
    if (reuse::protect(reinterpret_cast<void*>(addr), len, orig_prot & ~PROT_WRITE) != 0) {
      remove_overlap_locked(addr, addr + len);
      return false;
    }
  }
  return true;
}

// Finalizes a cow_guard into a real MAP_PRIVATE | PROT_READ mapping on mem-<idx> if no
// concurrent write invalidated the guard during the snapshot copy.
void commit_cow_guard(uint64_t addr, uint64_t len, int idx, int fd, int orig_prot) {
  LocalGuard lg;
  int slot = -1;
  for (int i = 0; i < g_local_used; ++i) {
    if (g_local[i].lo == addr && g_local[i].hi == addr + len && g_local[i].entry_id == 0 && g_local[i].cow_ro) {
      slot = i;
      break;
    }
  }
  if (slot < 0) return;  // Concurrent writer already dirtied and unprotected the range.
  int ro_prot = orig_prot & ~PROT_WRITE;
  void* r = reuse::map(reinterpret_cast<void*>(addr), len, ro_prot, MAP_PRIVATE | MAP_FIXED, fd, 0);
  if (r == MAP_FAILED) {
    erase_slot_locked(slot);
    if (orig_prot & PROT_WRITE) mprotect(reinterpret_cast<void*>(addr), len, orig_prot);
    return;
  }
  g_local[slot].entry_id = idx;
  g_local[slot].file_off = 0;
  g_local[slot].immutable = true;
}

void abort_cow_guard(uint64_t addr, uint64_t len) {
  LocalGuard lg;
  for (int i = 0; i < g_local_used; ++i) {
    if (g_local[i].lo == addr && g_local[i].hi == addr + len && g_local[i].entry_id == 0 && g_local[i].cow_ro) {
      int orig = g_local[i].orig_prot;
      erase_slot_locked(i);
      if (orig & PROT_WRITE) mprotect(reinterpret_cast<void*>(addr), len, orig);
      return;
    }
  }
}

// A shared mapping can outlive its LocalMap hint (eviction, remap or
// mprotect). Match our live backing file and the complete range only.
int entry_backing_maps(uint64_t addr, uint64_t len, uint64_t* offset, unsigned* access) {
  MapInfo mi;
  if (!map_info(addr, &mi) || !mi.shared || len > mi.hi - addr) return -1;
  const char* m = strstr(mi.path, "/.ikernel-shm/mem-");
  if (!m || strstr(m, "(deleted)")) return -1;
  const int id = atoi(m + strlen("/.ikernel-shm/mem-"));
  if (id <= 0 || id >= kEntries) return -1;
  char file[path::kMax + 64];
  file_of(id, file, sizeof file);
  struct stat actual{}, expected{};
  if (stat(mi.path, &actual) || stat(file, &expected) ||
      actual.st_dev != expected.st_dev || actual.st_ino != expected.st_ino) return -1;
  *access = unsigned(mi.prot) & 7u;
  *offset = mi.offset + (addr - mi.lo);
  return id;
}

}  // namespace

// Only report live, tracked shared mappings. An unknown mapping (including
// a private copy) has no usable object identity for a region comparison.
uint32_t shared_entry_id(uint64_t addr, uint64_t offset) {
  LocalMap m;
  if (!find_local_covering(addr, 1, &m) || !m.shared || m.file_off + addr - m.lo != offset) return 0;
  return static_cast<uint32_t>(m.entry_id);
}

void log_host_mapping(uint64_t address) {
  MapInfo mapping{};
  if (map_info(address, &mapping))
    logf("ikernel: host mapping %#llx file offset %#llx %s",
         static_cast<unsigned long long>(address),
         static_cast<unsigned long long>(address - mapping.lo + mapping.offset), mapping.path);
}

// Mixed protections have no single restorable mask. To lower the maximum
// to RW only, checking for holes and executable segments is sufficient.
bool entirely_non_executable(uint64_t addr, uint64_t len) {
  if (!len || len > UINT64_MAX - addr) return false;
  uint64_t next = addr;
  const auto end = addr + len;
  visit_maps(addr, [&](uint64_t lo, uint64_t hi, uint64_t, int prot, bool, const char*) {
    if (lo > next || hi <= next || (prot & PROT_EXEC)) return false;
    next = std::min(hi, end);
    return next < end;
  });
  return next == end;
}

bool has_local_overlap(uint64_t addr, uint64_t len) {
  if (!len || g_local_count.load(std::memory_order_relaxed) == 0) return false;
  const uint64_t end = len > UINT64_MAX - addr ? UINT64_MAX : addr + len;
  LocalGuard lg;
  for (int i = 0; i < g_local_used; ++i) {
    const LocalMap& m = g_local[i];
    if (m.lo < end && m.hi > addr) return true;
  }
  return false;
}

int protection_info(uint64_t addr, uint64_t len, int* host, bool* backed) {
  LocalMap local;
  if (find_local_covering(addr, len, &local)) {
    *host = local.cow_ro ? local.orig_prot & ~PROT_WRITE : local.orig_prot;
    *backed = true;
    return 0;
  }
  uint64_t next = addr;
  const uint64_t end = addr + len;
  *backed = false;
  int error = kKernInvalidAddress;
  visit_maps(addr, [&](uint64_t lo, uint64_t hi, uint64_t offset, int prot, bool shared, const char* path) {
    if (lo > next) return false;
    // Do not flatten different permissions when clipping or restoring a range.
    if (next != addr && *host != prot) {
      error = kKernProtectionFailure;
      return false;
    }
    *host = prot;
    while (*path == ' ') ++path;
    bool immutable = false;
    if (!shared && *path == '/') {
      unsigned dev_hi = 0, dev_lo = 0;
      unsigned long long ino = 0;
      int fields = sscanf(g_maps_line, "%*s %*s %*s %x:%x %llu", &dev_hi, &dev_lo, &ino);
      if (fields == 3 && ino)
        immutable = loader::snapshot_mapping(next, std::min(end, hi) - next,
                                              offset + (next - lo), dev_hi, dev_lo, ino);
    }
    *backed |= shared || (*path == '/' && !immutable);
    next = std::min(hi, end);
    if (next == end) error = 0;
    return next < end;
  });
  return error;
}

void init() { ensure_table(); }

// A live port prevents collection. Avoid the reverse of the collector's
// lock order and never take the memory table lock while holding IPC.
Ledger named_ledger(uint64_t handle) {
  const int id = EntryView::decode(handle).id;
  if (!g || !id) return Ledger::None;
  const auto& e = g->entries[id];
  return e.used && __atomic_load_n(&e.ports, __ATOMIC_ACQUIRE) > 0 ? e.ledger : Ledger::None;
}

// Called with the IPC lock held: takes no lock of its own (an entry a port names is not
// freed under it, so the count is all that changes).
void port_gone(uint64_t handle) {
  const int index = EntryView::decode(handle).id;
  if (!g || index == 0 || index >= kEntries) return;
  __atomic_sub_fetch(&g->entries[index].ports, 1, __ATOMIC_ACQ_REL);
}

bool on_write_fault(uint64_t addr) {
  if (g_cow_count.load(std::memory_order_relaxed) == 0) return false;
  LocalGuard lg;
  for (int i = 0; i < g_local_used; ++i) {
    LocalMap& m = g_local[i];
    if (m.cow_ro && addr >= m.lo && addr < m.hi) {
      if (!(m.orig_prot & PROT_WRITE)) return false;
      uint64_t lo = m.lo, hi = m.hi;
      int prot = m.orig_prot;
      erase_slot_locked(i);
      mprotect(reinterpret_cast<void*>(lo), hi - lo, prot);
      return true;
    }
  }
  return false;
}

bool prepare_write(uint64_t addr, uint64_t len) {
  if (!len || g_cow_count.load(std::memory_order_relaxed) == 0) return false;
  uint64_t hi = addr + len;
  if (hi < addr) return false;
  bool changed = false;
  LocalGuard lg;
  for (int i = g_local_used - 1; i >= 0; --i) {
    LocalMap& m = g_local[i];
    if (m.cow_ro && (m.orig_prot & PROT_WRITE) && m.lo < hi && m.hi > addr) {
      uint64_t mlo = m.lo, mhi = m.hi;
      int prot = m.orig_prot;
      erase_slot_locked(i);
      mprotect(reinterpret_cast<void*>(mlo), mhi - mlo, prot);
      changed = true;
    }
  }
  return changed;
}

void on_unmap(uint64_t addr, uint64_t len) {
  if (!len || g_local_count.load(std::memory_order_relaxed) == 0) return;
  LocalGuard lg;
  remove_overlap_locked(addr, addr + len);
}

bool install_private(uint64_t addr, uint64_t len, void* snapshot) {
  LocalGuard lg;
  void* at = reinterpret_cast<void*>(addr);
  if (reuse::move(snapshot, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, at) == MAP_FAILED) return false;
  remove_overlap_locked(addr, addr + len);
  return true;
}

int apply_protection(uint64_t addr, uint64_t len, int new_prot) {
  if (new_prot & PROT_EXEC) vm::note_may_execute(addr, len);
  auto* at = reinterpret_cast<void*>(addr);
  if (!len || g_local_count.load(std::memory_order_relaxed) == 0)
    return reuse::protect(at, len, new_prot);
  uint64_t lo = addr, hi = addr + len;
  // A pending CoW write fault must not restore old rights after a successful change.
  LocalGuard lg;
  if (reuse::protect(at, len, new_prot) != 0) return -1;
  if ((new_prot & PROT_WRITE) || !(new_prot & PROT_READ)) {
    // Becoming writable (may be dirtied without faulting) or unreadable: drop CoW/shared tracking.
    remove_overlap_locked(lo, hi);
    return 0;
  }
  // Remaining read-only (PROT_READ or PROT_READ|PROT_EXEC): keep cow_ro clean, update orig_prot.
  for (int i = g_local_used - 1; i >= 0; --i) {
    if (i >= g_local_used) continue;
    LocalMap& m = g_local[i];
    if (m.hi <= lo || m.lo >= hi) continue;
    if (lo <= m.lo && hi >= m.hi) {
      m.orig_prot = new_prot;
    } else {
      // Partial protect: remove and re-insert split pieces with updated orig_prot.
      LocalMap orig = m;
      erase_slot_locked(i);
      if (orig.lo < lo) {
        LocalMap left = orig;
        left.hi = lo;
        if (!insert_slot_locked(left) && left.cow_ro && (left.orig_prot & PROT_WRITE))
          mprotect(reinterpret_cast<void*>(left.lo), left.hi - left.lo, left.orig_prot);
      }
      LocalMap mid = orig;
      mid.lo = std::max(orig.lo, lo);
      mid.hi = std::min(orig.hi, hi);
      mid.file_off += (mid.lo - orig.lo);
      mid.orig_prot = new_prot;
      insert_slot_locked(mid);
      if (hi < orig.hi) {
        LocalMap right = orig;
        right.lo = hi;
        right.file_off += (hi - orig.lo);
        if (!insert_slot_locked(right) && right.cow_ro && (right.orig_prot & PROT_WRITE))
          mprotect(reinterpret_cast<void*>(right.lo), right.hi - right.lo, right.orig_prot);
      }
    }
  }
  return 0;
}

void reset_local() {
  // Called during exec (single-threaded after fork): clear the spinlock directly in case
  // another parent thread held it at the moment of fork(), matching vm::reset().
  g_local_lock.clear(std::memory_order_relaxed);
  // Entries are dense. Clear only the live prefix on exec.
  if (g_local_used) memset(g_local, 0, sizeof(*g_local) * g_local_used);
  g_local_used = 0;
  g_local_count.store(0, std::memory_order_relaxed);
  g_cow_count.store(0, std::memory_order_relaxed);
}

void reset_lock_after_fork() {
  g_local_lock.clear(std::memory_order_relaxed);
}

int logical_prot(uint64_t addr, int host_prot) {
  if (g_cow_count.load(std::memory_order_relaxed) == 0) return host_prot;
  LocalGuard lg;
  for (int i = 0; i < g_local_used; ++i) {
    const LocalMap& m = g_local[i];
    if (m.cow_ro && addr >= m.lo && addr < m.hi) return m.orig_prot;
  }
  return host_prot;
}

int write_staged(uint64_t dst, const void* bytes, uint64_t size) {
  if (!size) return 0;
  if (!vm::range_in_guest(dst, size)) return kKernInvalidAddress;
  return install_bytes(dst, bytes, size, false);
}

int vm_copy(uint64_t src, uint64_t size, uint64_t dst) {
  if (!size) return 0;
  if (!vm::range_in_guest(src, size) || !vm::range_in_guest(dst, size)) return kKernInvalidAddress;

  // Small, unaligned, or overlapping copies take the bytes.
  if (size < kCowMinSize || ((src | dst | size) & (vm::kPage - 1)) ||
      (src < dst + size && dst < src + size))
    return copy_bytes(src, size, dst, /*dst_checked=*/false);

  CopyTarget target;
  int dst_prot;
  if (int kr = classify_copy_target(dst, size, &target, &dst_prot); kr) return kr;
  if (target == CopyTarget::kBytes) return copy_bytes(src, size, dst, /*dst_checked=*/true);
  // The snapshot keeps the destination's protection, write-protected until it is written.
  const int snap_prot = dst_prot & ~PROT_WRITE;

  ensure_table();

  // Fast path 1: src is already backed by a clean immutable CoW snapshot in LocalMap.
  LocalMap sm;
  if (find_local_covering(src, size, &sm) && sm.cow_ro && sm.immutable) {
    bool imm = false;
    if (retain(sm.entry_id, &imm) && imm) {
      int fd = fd_for(sm.entry_id, /*rdonly=*/true);
      if (fd >= 0) {
        uint64_t foff = sm.file_off + (src - sm.lo);
        bool mapped_ok = false;
        {
          LocalGuard lg;
          remove_overlap_locked(dst, dst + size);
          LocalMap dm{dst, dst + size, sm.entry_id, foff, dst_prot, true, false, true};
          if (insert_slot_locked(dm)) {
            vm::note_ro_cache_write(dst, size);
            void* r = reuse::map(reinterpret_cast<void*>(dst), size, snap_prot, MAP_PRIVATE | MAP_FIXED,
                           fd, static_cast<off_t>(foff));
            if (r != MAP_FAILED) {
              mapped_ok = true;
            } else {
              remove_overlap_locked(dst, dst + size);
            }
          }
        }
        close(fd);
        port_gone(static_cast<uint64_t>(sm.entry_id));
        if (mapped_ok) {
          ILOG(kVm, "vm_copy zero-copy %#llx+%#llx -> %#llx (entry %d)",
               (unsigned long long)src, (unsigned long long)size, (unsigned long long)dst, sm.entry_id);
          return 0;
        }
      } else {
        port_gone(static_cast<uint64_t>(sm.entry_id));
      }
    }
  }

  // Fast path 2: first large copy of a private readable mapping -> create ONE immutable
  // snapshot entry, remap both src (if private) and dst as MAP_PRIVATE|PROT_READ CoW.
  MapInfo mi;
  if (map_info(src, &mi) && mi.lo <= src && src + size <= mi.hi && (mi.prot & PROT_READ)) {
    int idx = -1;
    int fd = new_backing(size, &idx, /*immutable=*/true);
    if (fd >= 0) {
      bool guarded = !mi.shared && begin_cow_guard(src, size, mi.prot);
      void* tmp = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      if (tmp != MAP_FAILED) {
        safe_copy_from_guest(tmp, src, size, idx);
        munmap(tmp, size);

        if (guarded) commit_cow_guard(src, size, idx, fd, mi.prot);

        bool dst_ok = false;
        {
          LocalGuard lg;
          remove_overlap_locked(dst, dst + size);
          LocalMap dm{dst, dst + size, idx, 0, dst_prot, true, false, true};
          if (insert_slot_locked(dm)) {
            vm::note_ro_cache_write(dst, size);
            void* r = reuse::map(reinterpret_cast<void*>(dst), size, snap_prot, MAP_PRIVATE | MAP_FIXED, fd, 0);
            if (r != MAP_FAILED) {
              dst_ok = true;
            } else {
              remove_overlap_locked(dst, dst + size);
            }
          }
        }
        close(fd);
        port_gone(static_cast<uint64_t>(idx));
        if (dst_ok) {
          ILOG(kVm, "vm_copy snapshot %#llx+%#llx -> %#llx (new entry %d)",
               (unsigned long long)src, (unsigned long long)size, (unsigned long long)dst, idx);
          return 0;
        }
      } else {
        if (guarded) abort_cow_guard(src, size);
        close(fd);
        port_gone(static_cast<uint64_t>(idx));
      }
    }
  }

  return copy_bytes(src, size, dst, /*dst_checked=*/true);
}

int make_entry(uint64_t* size, uint64_t offset, uint32_t permission, uint32_t parent, uint32_t* name) {
  ensure_table();
  uint64_t len = vm::round_up(*size);
  if (!len) return 4;
  const unsigned rights=path::has_macos_firmlinks() ? permission : 7u;
  if (parent) {
    uint64_t handle = 0;
    if (ipc::kobject_of(parent, &handle, true) != mig::Kobj::kMemEntry) return 4;
    return sub_entry(EntryView::decode(handle), offset, len, size, name, rights);
  }

  const bool named_create = (permission & 0x020000 /*NAMED_CREATE*/) != 0;
  const bool want_copy = (permission & 0x200000 /*VM_COPY*/) != 0;
  uint64_t addr = 0;

  if (!named_create) {
    addr = vm::round_down(offset);
    if (!vm::range_in_guest(addr, len)) return 1;

    LocalMap lm;
    if (find_local_covering(addr, len, &lm)) {
      if ((want_copy && lm.cow_ro && lm.immutable) || (!want_copy && lm.shared && !lm.immutable))
        return sub_entry({lm.entry_id,0,0,path::has_macos_firmlinks() ? unsigned(lm.orig_prot)&7u : 7u},
                         lm.file_off + (addr - lm.lo),len,size,name,rights);
    } else if (!want_copy) {
      uint64_t file_offset = 0;
      unsigned access=7;
      const int id = entry_backing_maps(addr,len,&file_offset,&access);
      if (id>0) return sub_entry({id,0,0,path::has_macos_firmlinks() ? access : 7u},
                                 file_offset,len,size,name,rights);
    }
  }

  int idx = -1;
  const auto ledger = !named_create ? Ledger::None :
                      (permission & 0x040000) ? Ledger::Purgeable :
                      (permission & 0x002000) ? Ledger::Tagged : Ledger::None;
  int fd = new_backing(len, &idx, /*immutable=*/!named_create && want_copy, ledger);
  if (fd < 0) return 6;  // KERN_RESOURCE_SHORTAGE

  if (!named_create) {
    // If making a large VM_COPY snapshot from a private mapping, also CoW-guard src so any
    // repeat VM_COPY on the same unmodified buffer hits zero-copy too.
    bool guarded = false;
    int orig_prot = PROT_READ | PROT_WRITE;
    if (want_copy && len >= kCowMinSize) {
      MapInfo mi;
      if (map_info(addr, &mi) && mi.lo <= addr && addr + len <= mi.hi && !mi.shared && (mi.prot & PROT_READ)) {
        orig_prot = mi.prot;
        guarded = begin_cow_guard(addr, len, orig_prot);
      }
    }

    void* tmp = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (tmp == MAP_FAILED) {
      if (guarded) abort_cow_guard(addr, len);
      close(fd);
      port_gone(static_cast<uint64_t>(idx));
      return 6;
    }
    safe_copy_from_guest(tmp, addr, len, idx);
    munmap(tmp, len);

    if (want_copy) {
      if (guarded) commit_cow_guard(addr, len, idx, fd, orig_prot);
    } else {
      // Shared extract (VM_SHARE or plain named entry): replace owner's mapping with MAP_SHARED
      // so both sides see the same pages, and record it in LocalMap.
      vm::note_ro_cache_write(addr, len);
      {
        LocalGuard lg;
        remove_overlap_locked(addr, addr + len);
      }
      if (reuse::map(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE,
               MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) {
        close(fd);
        port_gone(static_cast<uint64_t>(idx));
        return 1;
      }
      LocalGuard lg;
      insert_slot_locked({addr, addr + len, idx, 0, PROT_READ | PROT_WRITE, false, true, false});
    }
  }

  close(fd);
  *size = len;
#if defined(__OHOS__) && !defined(NDEBUG)
  // QA only. Correlate shared VM entries by id, never log memory or addresses.
  if (len >= (8ull << 20) && getenv("MINE_TEST_DRAG_TIMING"))
    logf("macOS VM create host=%d entry=%d len=%llu named=%d copy=%d access=%u",
         int(getpid()), idx, (unsigned long long)len, int(named_create), int(want_copy), permission & 7u);
#endif
  *name = port_for(idx,rights);  // takes over the reference the entry was made with
  ILOG(kVm, "memory entry %d: %#llx bytes (flags %#x) from %#llx", idx, (unsigned long long)len, permission,
       (unsigned long long)offset);
  return 0;
}

int map_entry(uint64_t handle, uint64_t* addr_io, uint64_t size, uint64_t mask, uint32_t flags,
              uint64_t offset, bool copy, int cur_prot, int max_prot) {
  ensure_table();
  const auto view = EntryView::decode(handle);
  const int index = view.id;
  Entry e{};
  {
    shm::Hold h(g->lock);
    if (index == 0) return 4;
    e = g->entries[index];
  }
  if (!e.used) return 4;
  const bool desktop=path::has_macos_firmlinks();
  // Darwin clips current protection to the requested maximum before
  // applying the entry's mask. Keep explicit requests strict: only a
  // VM_PROT_IS_MASK argument can silently lose rights held by the view.
  unsigned requested = unsigned(cur_prot);
  if (desktop) {
    requested &= unsigned(max_prot) | 0x40u;
    if (requested & PROT_EXEC) requested |= PROT_READ;
  }
  const unsigned current=EntryView::requested(requested,view.access);
  const unsigned maximum=desktop ? EntryView::requested(max_prot,view.access) : 7u;
  if ((current | maximum) & ~view.access) {
#if defined(__OHOS__) && !defined(NDEBUG)
    if (trap::startup_generation()) {
      static std::atomic<unsigned> seen{};
      if (seen.fetch_add(1,std::memory_order_relaxed)<8)
        ILOG(kLoad,"macOS VM entry rights host=%d access=%u current=%u maximum=%u kr=17",
             int(getpid()),view.access,current,maximum);
    }
#endif
    return 17; // KERN_INVALID_RIGHT before reserving or replacing a mapping
  }
  if (current & ~maximum) return 4;
  const uint64_t extent = view.length ? view.length : e.size;
  if (!size) size = extent > offset ? extent - offset : 0;
  const uint64_t len = vm::round_up(size);
  if (!len || offset % kHostPage || (view.length && !view.contains(offset, len))) return 4;
  if (offset > INT64_MAX - view.start || len > INT64_MAX - view.start - offset) return 4;
  offset += view.start;

  const bool use_private = copy || e.immutable;
  const bool need_grow = offset + len > e.size;
  if (need_grow && !(view.access & PROT_WRITE)) return 4;
  const bool read_only=!(maximum & PROT_WRITE);
  int fd = fd_for(index, (use_private || read_only) && !need_grow);
  if (fd < 0) return 4;
  // The mapping may reach past the object's end (rounded sizes, offsets into it): grow
  // the file so those pages read as zeros instead of raising SIGBUS.
  if (need_grow) {
    struct stat st;
    if (fstat(fd, &st) || (static_cast<uint64_t>(st.st_size) < offset + len &&
                           ftruncate(fd, static_cast<off_t>(offset + len)) != 0)) {
      close(fd);
      return 6;
    }
  }
  uint64_t addr = *addr_io;
  // Reserve the range like an anonymous allocation, then put the object there.
  int kr = vm::map_anon(&addr, len, mask, flags, PROT_NONE);
  if (kr) { close(fd); return kr; }
  int prot = !desktop && !current ? PROT_READ : int(current);
  if (prot & PROT_EXEC) vm::note_may_execute(addr, len);
  // For immutable CoW snapshots >= kCowMinSize, map write-protected initially and track in
  // LocalMap so immediate client `mach_vm_copy` (e.g. CSStore moving into a tagged heap
  // range) stays zero-copy; any guest write transparently unprotects via on_write_fault().
  bool track_cow = e.immutable && len >= kCowMinSize && (prot & PROT_READ);
  int map_prot = track_cow ? (prot & ~PROT_WRITE) : prot;
  bool tracked = false;
  if (track_cow) {
    LocalGuard lg;
    remove_overlap_locked(addr, addr + len);
    tracked = insert_slot_locked({addr, addr + len, static_cast<int>(index), offset, prot, true, false, true});
    if (!tracked) map_prot = prot;
  }
  void* r = reuse::map(reinterpret_cast<void*>(addr), len, map_prot,
                 (use_private ? MAP_PRIVATE : MAP_SHARED) | MAP_FIXED | MAP_NORESERVE, fd, static_cast<off_t>(offset));
  close(fd);
  if (r == MAP_FAILED) {
    if (tracked) on_unmap(addr, len);
    vm::release(addr, len);
    return 3;
  }
  if (!tracked) {
    LocalGuard lg;
    remove_overlap_locked(addr, addr + len);
    if (!use_private) {
      insert_slot_locked({addr, addr + len, static_cast<int>(index), offset, prot, false, true, false});
    } else if (e.immutable && !(prot & PROT_WRITE)) {
      insert_slot_locked({addr, addr + len, static_cast<int>(index), offset, prot, true, false, true});
    }
  }
  if (maximum!=7) vm::entry_maximum(addr,len,int(maximum));
  *addr_io = addr;
#if defined(__OHOS__) && !defined(NDEBUG)
  if (len >= (8ull << 20) && getenv("MINE_TEST_DRAG_TIMING"))
    logf("macOS VM mapped host=%d owner=%d entry=%u len=%llu shared=%d access=%d",
         int(getpid()), int(e.owner), unsigned(index), (unsigned long long)len, int(!use_private), prot);
#endif
  ILOG(kVm, "map memory entry %llu at %#llx+%#llx", (unsigned long long)index, (unsigned long long)addr,
       (unsigned long long)len);
  return 0;
}

namespace {

// mach_vm_remap without copy: the pages at [start, start + len) at dst too, so that a
// write at either address is read at the other (AttributeGraph grows its table so and keeps
// using pointers into the old one: with a copy, every SwiftUI program stopped at
// "attribute failed to set an initial value" once its table had grown). Shared memory is
// mapped again; private anonymous memory first becomes shared memory of this process. False,
// with dst to be filled another way, where part of the range is neither.
bool share_range(uint64_t start, uint64_t len, uint64_t dst, const MapInfo* first_mi) {
  for (uint64_t p = start; p < start + len;) {
    MapInfo mi;
    if (p == start && first_mi) {
      mi = *first_mi;
    } else if (!map_info(p, &mi)) {
      return false;
    }
    const uint64_t n = (mi.hi < start + len ? mi.hi : start + len) - p;
    if (!mi.shared) {
      const bool anonymous = mi.path[0] == 0 || mi.path[0] == '[';
      if (!anonymous || (mi.prot & PROT_EXEC) || !vm::make_shareable(p, n, mi.prot)) return false;
    }
    if (!vm::share_at(p, n, dst + (p - start))) return false;
    p += n;
  }
  return true;
}

// A shared file mapped MAP_PRIVATE still observes writes to clean pages.
// Snapshot before committing the target. For overlapping non-copy maps,
// hold another alias instead, so writes remain visible at both addresses.
int stage_remap(uint64_t& addr, uint64_t len, uint64_t mask, uint32_t flags,
                uint64_t start, const MapInfo& mi, int prot, bool copy) {
  if (!copy && start + len > mi.hi) return 46;
  void* temp = mmap(nullptr, len, copy ? PROT_READ | PROT_WRITE : PROT_NONE,
                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (temp == MAP_FAILED) return kKernResourceShortage;
  int kr = 0;
  if (copy) kr = stage_source(temp, start, len);
  else if (!share_range(start, len, reinterpret_cast<uint64_t>(temp), &mi)) kr = 46;
  if (!kr && (prot & PROT_EXEC))
    __builtin___clear_cache(static_cast<char*>(temp), static_cast<char*>(temp) + len);
  if (!kr && mprotect(temp, len, prot) != 0) kr = kKernProtectionFailure;
  const bool replace = !(flags & 1) && (flags & 0x4000);
  if (!kr && !replace) kr = vm::map_anon(&addr, len, mask, flags, PROT_NONE);
  if (!kr) {
    // Do not replace an overlapping destination with zeroes before
    // the atomic move. A failed move leaves the old mapping intact.
    if (install_private(addr, len, temp)) {
      if (replace) {
        loader::forget_application_text(addr, len);
        vm::note_ro_cache_write(addr, len);
        vm::mark(addr, len, true, prot);
      } else if (prot & PROT_EXEC) vm::note_may_execute(addr, len);
      return 0;
    }
    if (!replace) vm::release(addr, len);
    kr = 3;
  }
  munmap(temp, len);
  return kr;
}

}  // namespace

int remap(uint64_t* addr_io, uint64_t size, uint64_t mask, uint32_t flags, uint64_t src, bool copy,
          int* cur, int* max, bool inout) {
  if (!size || mask == UINT64_MAX || (inout && ((*max & ~7) || (*cur & ~*max)))) return 4;
  if (inout && (*max & 6) == 6) return kKernProtectionFailure;
  const uint64_t start = vm::round_down(src), off = src - start;
  if (size > UINT64_MAX - off - (vm::kPage - 1)) return kKernInvalidAddress;
  const uint64_t len = vm::round_up(size + off);
  if (!vm::range_in_guest(start, len)) return kKernInvalidAddress;
  uint64_t addr = *addr_io;
  if (!(flags & 1) && ((addr & (vm::kPage - 1)) || !vm::range_in_guest(addr, len)))
    return kKernInvalidAddress;
  const bool overlap = !(flags & 1) && addr < start + len && start < addr + len;
  if (overlap && !(flags & 0x4000)) return 3;

  // Capture permissions before an overwrite can remove their source.
  int ceiling = 7;
  for (uint64_t p = start; p < start + len;) {
    uint64_t lo = p, hi = start + len;
    ceiling &= vm::region_maximum(p, lo, hi);
    p = hi;
  }
  if (inout && (*max & ~ceiling)) return kKernProtectionFailure;
  MapInfo mi;
  if (!map_info(start, &mi)) return kKernInvalidAddress;
  const int first = logical_prot(start, mi.prot);
  const int prot = inout ? *cur : first;
  const int needed = copy ? PROT_READ : prot;
  if (prot & ~ceiling) return kKernProtectionFailure;
  for (uint64_t p = start; p < start + len;) {
    MapInfo next;
    if (p != start && !map_info(p, &next)) return kKernInvalidAddress;
    const auto& m = p == start ? mi : next;
    const uint64_t end = std::min(m.hi, start + len);
    for (;;) {
      if (!m.prot && vm::is_free(vm::round_down(p), vm::kPage)) return kKernInvalidAddress;
      const int access = logical_prot(p, m.prot);
      if ((needed & ~access) || ((prot & PROT_EXEC) && !(access & PROT_EXEC)))
        return kKernProtectionFailure;
      if (m.prot && !g_cow_count.load(std::memory_order_relaxed)) break;
      p = vm::round_down(p) + vm::kPage;
      if (p >= end) break;
    }
    p = end;
  }
  if (!copy) prepare_write(start, len);
  mi.prot = first;
  const bool whole = start + len <= mi.hi;
  // Preserve file-backed code and read-only dyld segments. Writable
  // private data may already differ from the file on disk.
  const bool file_ro = whole && !mi.shared && mi.path[0] == '/' &&
                       (mi.prot & PROT_READ) && !(mi.prot & PROT_WRITE) &&
                       !strstr(mi.path, "/.ikernel-shm/mem-");
  const bool replace = !(flags & 1) && (flags & 0x4000);
  if (overlap || (copy && !file_ro) || (inout && replace)) {
    const int kr = stage_remap(addr, len, mask, flags, start, mi, prot, copy);
    if (kr) return kr;
  } else {
    int kr = vm::map_anon(&addr, len, mask, flags, PROT_NONE);
    if (kr) return kr;
    vm::note_may_execute(addr, len);
    bool done = !copy && share_range(start, len, addr, &mi);
    if (done && inout && reuse::protect(reinterpret_cast<void*>(addr), len, prot) != 0) {
      vm::release(addr, len);
      return kKernProtectionFailure;
    }
    if (!done && file_ro) {
      int fd = open(mi.path, O_RDONLY | O_CLOEXEC);
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
      if (fd >= 0 && strstr(mi.path,"/.ikernel-shm/mem-") && !mac_mapping::pin(fd)) {
        close(fd);
        fd = -1;
      }
#endif
      if (fd >= 0) {
        done = reuse::map(reinterpret_cast<void*>(addr), len, prot, MAP_PRIVATE | MAP_FIXED, fd,
                          static_cast<off_t>(mi.offset + (start - mi.lo))) != MAP_FAILED;
        close(fd);
      }
    }
    if (!done) {
      // Legacy callers keep the existing fallback for non-shareable
      // regions. An explicit remap_new alias cannot silently be a copy.
      if (inout && !copy) kr = 46;
      else kr = stage_remap(addr, len, 0, 0x4000, start, mi, prot, true);
      if (kr) {
        vm::release(addr, len);
        return kr;
      }
    }
  }
  *addr_io = addr + off;
  *cur = prot;
  if (!inout) *max = ceiling;
  if (inout || overlap) vm::entry_maximum(addr, len, *max);
  else vm::inherit_maximum(start, len, addr);
  return 0;
}

}  // namespace idroid::memobj
