// SPDX-License-Identifier: GPL-3.0-or-later

#include "iosurface.h"

#include <mutex>
#include <new>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "gpu.h"
#include "gpu_link.h"
#include "ipc.h"
#include "host_memory.h"
#include "log.h"
#include "path.h"
#include "shm.h"
#include "vm.h"
#include "mac_reuse.h"

namespace idroid::iosurface {
constexpr int kMaxSurfaces = 4096;

// The existing shared row survives task reuse. Allocate use counters
// only for groups that the task has actually used, never per potential
// task or per Mach port. Only shared-arena pointers can cross fork here.
struct ClientRow {
  static constexpr unsigned group = 64;
  uint32_t refs[kMaxSurfaces];
  uint64_t* uses[kMaxSurfaces / group];
  uint64_t* counter(unsigned slot, bool create = false) {
    auto& block = uses[slot / group];
    if (!block && create) block = shm::make<uint64_t>(group);
    return block ? block + slot % group : nullptr;
  }
};

namespace {

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xe00002c2);
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xe00002bd);
constexpr int32_t kIOReturnNotFound = static_cast<int32_t>(0xe00002f0);
constexpr int32_t kIOReturnNotReady = static_cast<int32_t>(0xe00002d8);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xe00002c7);

constexpr uint64_t kStatePage = vm::kPage;  // the shared state before the pixels
constexpr uint64_t kState2 = 0x2000;        // the second shared block (timestamps, ...)

// State every client reads through the pointer at reply + 8 (offsets from
// IOSurface.framework's accessors).
constexpr uint64_t kStRegistryId = 0x0, kStSeed = 0xc, kStUseCount = 0x18, kStDisplayable = 0x2d;
// ikernel's own word at the state page's end, which no client reads: nonzero once the GPU was
// asked to work on the surface in place, so its CPU locks go to the GPU's host.
constexpr uint64_t kStOnGpu = kStatePage - 8;
static_assert(gpulink::SurfaceSeeds::kState == kStatePage && gpulink::SurfaceSeeds::kLock == kStSeed);
static_assert(gpulink::SurfaceSeeds::kUnlock == kStOnGpu + sizeof(uint32_t));
static_assert(gpulink::SurfaceSeeds::kCpuWrite + sizeof(uint32_t) == kStOnGpu);

struct Surface {
  bool used;
  uint32_t id;
  int32_t refs;  // client references in all processes (and one per port made for it)
  Props p;
  // In the surface RAM: its state page and pixels are the `ram_len` bytes from `ram_at`.
  bool in_ram;
  // No longer a surface (find passes it by): its part of the surface RAM is not given out
  // again until the GPU's host uses it no more.
  bool dying;
  bool on_gpu;  // the GPU was asked to work on it in place
  uint64_t ram_at, ram_len;
  unsigned ports;  // independent Mach port pins included in refs
  uint8_t* value_data = nullptr;  // immutable, in the shared arena
  uint32_t value_size = 0;
};

struct Table {
  shm::Lock lock;
  uint32_t next_id;
  Surface s[kMaxSurfaces];
  // Index into s, ordered by ram_at. Dying slots stay in this index
  // until the GPU has released the bytes and the file hole is punched.
  uint16_t order[kMaxSurfaces];
  unsigned occupied;
  std::atomic<bool> editing;
  std::atomic<unsigned> pending;
  unsigned cursor;
  uint8_t retry[kMaxSurfaces];  // keep the scan to one page
  // Only tasks that map a surface allocate the reference row. No guest
  // addresses here. A surviving process can release a killed task's row.
  struct Clients {
    uint64_t epoch;
    ClientRow* counts;
  } clients[ipc::kMaxTasks];
  // A row pins the exact slots even when the IPC task number is reused.
  // The ring and all rows live in shared memory. No guest addresses.
  struct ExitRow { ClientRow* counts; int task; } exits[ipc::kMaxTasks];
  unsigned head, queued;
  bool collecting;
  shm::Lock values[64];
  size_t value_bytes;

};

Table* g;
uint64_t local_epoch;

// g->lock held. A positive count pins the exact Surface slot until
// drop_global, including while a detached row waits for the IPC unlock.
bool add_client(Surface& s, int task, uint32_t n=1) {
  if (unsigned(task)>=ipc::kMaxTasks || !n || n>uint32_t(INT32_MAX-s.refs)) return false;
  auto& owner=g->clients[task];
  if (task==ipc::current_task() && local_epoch!=owner.epoch) return false;
  if (!owner.counts) owner.counts=shm::make<ClientRow>();
  owner.counts->refs[&s-g->s]+=n;
  s.refs+=n;
  return true;
}

bool remove_client(Surface& s) {
  const int t=ipc::current_task();
  if (unsigned(t)>=ipc::kMaxTasks) return false;
  auto& owner=g->clients[t];
  if (local_epoch!=owner.epoch || !owner.counts) return false;
  auto& n=owner.counts->refs[&s-g->s];
  if (!n) return false;
  --n;
  return true;
}

// This process's mappings (g_local_lock: its threads make and drop them at the same time,
// the one that shows the display's swaps among them).
struct Local {
  uint32_t id;
  uint64_t addr, len;
  int refs;
  bool in_ram;
  uint64_t ram_at;
  unsigned pins = 0;
  unsigned use_slot = kMaxSurfaces;
};
std::mutex g_local_lock;
std::vector<Local> g_local;
bool inherited_clients;

void file_of(uint32_t id, char* out, size_t cap) {
  snprintf(out, cap, "%s/ios-%u", path::shm_dir(), id);
}

Surface* find(uint32_t id) {
  for (auto& s : g->s)
    if (s.used && !s.dying && s.id == id) return &s;
  return nullptr;
}

// Called with g->lock held. Its owner can die mid-memmove. Rebuild
// from canonical slots on lock recovery, never trust a partial index.
void ensure_order() {
  if (!g->editing.load(std::memory_order_acquire)) return;
  g->occupied=0;
  for (int i=0;i<kMaxSurfaces;++i)
    if (g->s[i].used && g->s[i].in_ram) g->order[g->occupied++]=i;
  std::sort(g->order,g->order+g->occupied,[](uint16_t l,uint16_t r) {
    return g->s[l].ram_at<g->s[r].ram_at;
  });
  g->editing.store(false,std::memory_order_release);
}

// First fit, including the state page. No heap traffic or sorting on a
// normal allocation. Position is valid until the caller drops g->lock.
bool ram_room(uint64_t len, uint64_t size, uint64_t* at, unsigned* position) {
  ensure_order();
  if (g->occupied==kMaxSurfaces || !len || len>size) return false;
  uint64_t from=0;
  unsigned pos=0;
  for (;pos<g->occupied;++pos) {
    const auto& s=g->s[g->order[pos]];
    if (s.ram_at<from || s.ram_at>size || s.ram_len>size-s.ram_at) return false;
    if (s.ram_at-from>=len) break;
    from=s.ram_at+s.ram_len;
  }
  if (len>size-from) return false;
  *at=from;
  *position=pos;
  return true;
}

void publish_ram(Surface& s,unsigned pos) {
  g->editing.exchange(true,std::memory_order_acq_rel);
  std::move_backward(g->order+pos,g->order+g->occupied,g->order+g->occupied+1);
  g->order[pos]=static_cast<uint16_t>(&s-g->s);
  ++g->occupied;
  s.used=true;
  g->editing.store(false,std::memory_order_release);
}

void retire_ram(Surface& s) {
  ensure_order();
  auto* end=g->order+g->occupied;
  auto* it=std::lower_bound(g->order,end,s.ram_at,[](uint16_t i,uint64_t at) {
    return g->s[i].ram_at<at;
  });
  if (it==end || &g->s[*it]!=&s) {
    // Leave the range quarantined if its slot cannot be confirmed.
    g->editing.store(true,std::memory_order_release);
    return;
  }
  g->editing.exchange(true,std::memory_order_acq_rel);
  std::move(it+1,end,it);
  --g->occupied;
  s.used=false;
  g->editing.store(false,std::memory_order_release);
}

#ifndef NDEBUG
// Reserved bytes in the shared pixel file, not RSS. Each slot is
// counted once, regardless of the number of views or Mach rights.
struct RamUsage {
  uint64_t clients{}, ports{}, both{}, retired{};
  unsigned count{};
};
RamUsage ram_usage() {
  shm::Hold h(g->lock);
  ensure_order();
  RamUsage u{};
  u.count=g->occupied;
  for (unsigned i=0;i<g->occupied;++i) {
    const auto& s=g->s[g->order[i]];
    if (s.dying) u.retired+=s.ram_len;
    else if (!s.ports) u.clients+=s.ram_len;
    else if (s.refs==int64_t(s.ports)) u.ports+=s.ram_len;
    else u.both+=s.ram_len;
  }
  return u;
}
#endif

// This process's mapping of surface id, as it is now.
bool local(uint32_t id, Local* out) {
  std::lock_guard<std::mutex> hold(g_local_lock);
  for (auto& l : g_local)
    if (l.id == id && l.refs > 0) { *out = l; return true; }
  return false;
}

uint64_t align(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

// IOSurface reports dimensions in pixels, even when one element stores a tile.
bool layout_rows(uint64_t width, uint64_t height, uint64_t ew, uint64_t eh, uint64_t bytes,
                 uint64_t& stride, uint64_t& size) {
  const uint64_t columns = width / ew + (width % ew != 0);
  const uint64_t rows = height / eh + (height % eh != 0);
  if (!stride) {
    uint64_t row_bytes;
    const uint32_t alignment = gpu::surface_alignment();
    if (__builtin_mul_overflow(columns, bytes, &row_bytes) || row_bytes > UINT64_MAX - (alignment - 1)) return false;
    stride = align(row_bytes, alignment);
  }
  uint64_t extent;
  if (__builtin_mul_overflow(rows, stride, &extent)) return false;
  if (!size) size = extent;
  return extent <= size;
}

// Fills in what the creator left out, the way IOSurface derives it.
bool layout(Props& p) {
  if (!p.pixel_format && !p.bytes_per_element && !p.plane_count && !p.alloc_size) p.pixel_format = 0x42475241;  // BGRA
  if (!p.element_width) p.element_width = 1;
  if (!p.element_height) p.element_height = 1;
  bool biplanar = p.pixel_format == 0x34323076 || p.pixel_format == 0x34323066 ||  // 420v 420f
                  p.pixel_format == 0x78343230 || p.pixel_format == 0x78663230;    // x420 xf20
  if (biplanar && !p.plane_count) {
    bool ten = (p.pixel_format >> 24) == 'x';
    p.plane_count = 2;
    p.planes[0] = {p.width, p.height, 0, 0, 0, static_cast<uint16_t>(ten ? 2 : 1), 1, 1};
    p.planes[1] = {(p.width + 1) / 2, (p.height + 1) / 2, 0, 0, 0, static_cast<uint16_t>(ten ? 4 : 2), 1, 1};
  }
  if (p.plane_count > 4) return false;
  if (p.plane_count) {
    uint64_t at = 0;
    for (uint32_t i = 0; i < p.plane_count; ++i) {
      Plane& pl = p.planes[i];
      if (!pl.element_width) pl.element_width = 1;
      if (!pl.element_height) pl.element_height = 1;
      if (!pl.bytes_per_element) pl.bytes_per_element = 1;
      if (!layout_rows(pl.width, pl.height, pl.element_width, pl.element_height, pl.bytes_per_element,
                       pl.bytes_per_row, pl.size)) return false;
      if (!pl.offset && i) pl.offset = align(at, gpu::surface_alignment());
      if (pl.offset > (1ull << 31) || pl.size > (1ull << 31) - pl.offset) return false;
      at = std::max(at, pl.offset + pl.size);
    }
    if (!p.alloc_size) p.alloc_size = at;
    if (p.alloc_size < at) return false;
    if (!p.bytes_per_row) p.bytes_per_row = p.planes[0].bytes_per_row;
    if (!p.bytes_per_element) p.bytes_per_element = p.planes[0].bytes_per_element;
  } else {
    if (!p.bytes_per_element) {
      switch (p.pixel_format) {
        case 0x4c303038: case 0x41303038: p.bytes_per_element = 1; break;  // L008 A008
        case 0x4c303068: case 0x4c303136: case 0x32433038: p.bytes_per_element = 2; break;  // L00h L016 2C08
        case 0x32433066: case 0x52476841: p.bytes_per_element = 8; break;  // 2C0f RGhA
        case 0x52476641: p.bytes_per_element = 16; break;  // RGfA
        default: p.bytes_per_element = 4;
      }
    }
    if (!layout_rows(p.width, p.height, p.element_width, p.element_height, p.bytes_per_element,
                     p.bytes_per_row, p.alloc_size)) return false;
  }
  if (!p.alloc_size) p.alloc_size = vm::kPage;
  if (p.alloc_size > (1ull << 31)) return false;
  p.alloc_size = vm::round_up(p.alloc_size);
  return true;
}

// Maps surface id here (or adds a reference to its mapping): its own file, or with `in_ram`
// its part of the surface RAM from `ram_at`.
struct PixelFile {
  int fd=-1;
  uint64_t size=0;
  PixelFile()=default;
  PixelFile(const PixelFile&)=delete;
  PixelFile& operator=(const PixelFile&)=delete;
  ~PixelFile() { if (fd>=0) close(fd); }
  bool acquire() { return fd>=0 || gpu::surface_ram(&fd,&size); }
};
bool attach(uint32_t id, uint64_t alloc_size, bool create, Local* out, bool in_ram = false,
            uint64_t ram_at = 0, PixelFile* supplied=nullptr) {
  std::lock_guard<std::mutex> hold(g_local_lock);
  for (auto& l : g_local)
    if (l.id == id) { l.refs++; *out = l; return true; }
  char f[path::kMax + 64];
  uint64_t len = kStatePage + alloc_size;
  int fd = -1;
  PixelFile temporary;
  if (in_ram) {
    auto& file=supplied ? *supplied : temporary;
    if (!file.acquire() || ram_at>file.size || len>file.size-ram_at) {
      logf("ikernel: IOSurface %u: no surface RAM here for its %llu bytes at %#llx", id, (unsigned long long)len,
           (unsigned long long)ram_at);
      return false;
    }
    fd=file.fd;
  } else {
    if (create) mkdir(path::shm_dir(), 0777);
    file_of(id, f, sizeof f);
    fd = open(f, create ? O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC : O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0 || (create && ftruncate(fd, static_cast<off_t>(len)) != 0)) {
      logf("ikernel: IOSurface %u: %s: %s", id, f, strerror(errno));
      if (fd >= 0) close(fd);
      return false;
    }
  }
  uint64_t addr = vm::allocate(len, vm::kHeapRangeLo);
  void* r = addr ? reuse::map(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd,
                        static_cast<off_t>(in_ram ? ram_at : 0))
                 : MAP_FAILED;
  if (!in_ram) close(fd);
  if (r == MAP_FAILED) {
    if (addr) vm::release(addr, len);
    return false;
  }
  g_local.push_back({id, addr, len, 1, in_ram, ram_at});
  *out = g_local.back();
  return true;
}

// The public state word contains two independent 32-bit categories.
// Never borrow or carry across the category boundary, including at
// saturation. A client can retire only uses recorded to its own epoch.
uint32_t adjust_uses(uint64_t address, unsigned category, bool add, uint32_t amount) {
  auto& word = *reinterpret_cast<std::atomic<uint64_t>*>(address + kStUseCount);
  const unsigned shift = category * 32;
  uint64_t before = word.load(std::memory_order_acquire);
  for (;;) {
    const uint32_t had = uint32_t(before >> shift);
    const uint32_t change = std::min(amount, add ? UINT32_MAX - had : had);
    if (!change) return 0;
    const uint64_t step = uint64_t(change) << shift;
    const uint64_t after = add ? before + step : before - step;
    if (word.compare_exchange_weak(before, after, std::memory_order_acq_rel,
                                   std::memory_order_acquire)) return change;
  }
}

void return_uses(uint64_t address, uint64_t counts) {
  if (uint32_t(counts)) adjust_uses(address, 0, false, uint32_t(counts));
  if (counts >> 32) adjust_uses(address, 1, false, uint32_t(counts >> 32));
}

// Called with g_local_lock held. Keep the mapping and slot stable
// while touching its state. A fork inherits references, never uses.
bool client_use(Local& l, unsigned category, bool add, bool retire = false) {
  const int t = ipc::current_task();
  if (unsigned(t) >= ipc::kMaxTasks) return false;
  shm::Hold h(g->lock);
  const auto& owner = g->clients[t];
  if (!owner.counts || owner.epoch != local_epoch) return false;
  // The local reference pins its slot. Recheck the slot and task epoch
  // before using the hint, including after a real fork.
  if (l.use_slot == kMaxSurfaces) {
    const auto* surface = find(l.id);
    if (!surface) return false;
    l.use_slot = unsigned(surface - g->s);
  }
  const unsigned slot = l.use_slot;
  const auto& s = g->s[slot];
  if (!s.used || s.dying || s.id != l.id) return false;
  if (!owner.counts->refs[slot]) return false;
  if (category > 1) return true;
  auto* mine = owner.counts->counter(slot, add);
  if (!mine) return true;
  if (retire) {
    const auto uses = std::exchange(*mine, 0);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    return_uses(l.addr, uses);
    return true;
  }
  const unsigned shift = category * 32;
  const uint64_t one = uint64_t{1} << shift;
  // If a process is killed between updates, its exit row must never
  // subtract an increment belonging to another task.
  if (add) {
    if (uint32_t(*mine >> shift) != UINT32_MAX && adjust_uses(l.addr, category, true, 1)) {
      std::atomic_signal_fence(std::memory_order_seq_cst);
      *mine += one;
    }
  } else if (uint32_t(*mine >> shift)) {
    *mine -= one;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    adjust_uses(l.addr, category, false, 1);
  }
  return true;
}

// StatePin and detached rows share this path. Map only the state page,
// never the pixel payload. The caller holds a reference, not a lock.
void* map_state_page(const Surface& slot) {
  PixelFile f;
  uint64_t off = 0;
  if (slot.in_ram) {
    off = slot.ram_at;
    if (!f.acquire() || off > f.size || kStatePage > f.size - off) return nullptr;
  } else {
    char file[path::kMax + 64];
    file_of(slot.id, file, sizeof file);
    f.fd = open(file, O_RDWR | O_CLOEXEC);
    struct stat st{};
    if (f.fd < 0 || fstat(f.fd, &st) || st.st_size < static_cast<off_t>(kStatePage)) return nullptr;
  }
  void* p = mmap(nullptr, kStatePage, PROT_READ | PROT_WRITE, MAP_SHARED, f.fd, static_cast<off_t>(off));
  return p == MAP_FAILED ? nullptr : p;
}

bool detach(uint32_t id, bool pin = false) {
  std::lock_guard<std::mutex> hold(g_local_lock);
  for (size_t i = 0; i < g_local.size(); ++i) {
    if (g_local[i].id != id) continue;
    auto& l = g_local[i];
    if (pin) {
      if (!l.pins) return false;
      --l.pins;
    } else {
      if (!l.refs) return false;
      if (l.refs == 1 && l.use_slot != kMaxSurfaces) client_use(l, 0, false, true);
      --l.refs;
    }
    if (l.refs || l.pins) return true;
    vm::release(g_local[i].addr, g_local[i].len);
    g_local.erase(g_local.begin() + static_cast<long>(i));
    return true;
  }
  return false;
}

// A port is an independent reference. A detached row gives up all
// its client references to one slot at once, never the port's reference.
enum class Release { Client, Port, Detached };
struct Drain {
  PixelFile file;
  uint64_t punched=0;
  unsigned shared=0, pending=0;
};
// This slot is dying, pinned and invisible to lookup. Only the final
// owner, or one allocator claiming its retry, may discard the pages.
void discard_pixels(Surface& slot, bool poll, Drain* stats) {
  const uint32_t id=slot.id;
  const uint64_t ram_at=slot.ram_at, ram_len=slot.ram_len;
  bool busy=false;
  if (slot.on_gpu && !gpu::surface_gone(id,poll,&busy)) {
    if (stats) ++stats->pending;
    if (busy) {
      shm::Hold h(g->lock);
      g->retry[&slot-g->s]=1;
      g->pending.fetch_add(1,std::memory_order_relaxed);
    } else {
      logf("ikernel: IOSurface %u release unconfirmed, quarantining %llu bytes",id,(unsigned long long)ram_len);
    }
    return;
  }
  // Its memory back to the system, and zeros for the surface that takes the part next.
  PixelFile temporary;
  auto& file=stats ? stats->file : temporary;
  int rc=-1, error=ENODEV;
  if (file.acquire() && ram_at<=file.size && ram_len<=file.size-ram_at) {
    do {
      rc=fallocate(file.fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                   static_cast<off_t>(ram_at), static_cast<off_t>(ram_len));
    } while (rc<0 && errno==EINTR);
    if (rc<0) error=errno;
  }
  if (rc<0) {
    // Do not hand the old client's pixels to a new owner.
    if (stats) ++stats->pending;
    logf("ikernel: IOSurface %u cannot discard pixels errno=%d bytes=%llu",id,error,(unsigned long long)ram_len);
    return;
  }
  if (stats) stats->punched+=ram_len;
  shm::Hold h(g->lock);
  retire_ram(slot);
}

// One non-waiting GPU query per new RAM surface or session poll.
// A still-busy slot goes to the back of the rotation. Allocators
// and the exit collector claim distinct slots under the shared lock.
void retry_pixels() {
  if (!g->pending.load(std::memory_order_relaxed)) return;
  Surface* slot=nullptr;
  {
    shm::Hold h(g->lock);
    if (!g->pending.load(std::memory_order_relaxed)) return;
    for (int i=0;i<kMaxSurfaces;++i) {
      const unsigned index=g->cursor++ % kMaxSurfaces;
      if (!g->retry[index]) continue;
      g->retry[index]=0;
      auto& s=g->s[index];
      g->pending.fetch_sub(1,std::memory_order_relaxed);
      if (s.used && s.dying && !s.refs && s.in_ram && s.on_gpu) slot=&s;
      break;
    }
  }
  if (!slot) return;
  Drain stats;
  discard_pixels(*slot,true,&stats);
  if (stats.punched)
    ILOG(kLoad,"macOS surface retry punchedKiB=%llu pending=%u",
         (unsigned long long)(stats.punched>>10),g->pending.load(std::memory_order_relaxed));
}

void drop_global(uint32_t id, Release kind=Release::Client, uint32_t count=1, Drain* stats=nullptr) {
  bool gone = false;
  uint8_t* values = nullptr;
  Surface* retired=nullptr;
  {
    shm::Hold h(g->lock);
    Surface* s = find(id);
    if (!s || !count || count>uint32_t(s->refs)) return;
    if (kind==Release::Client && !remove_client(*s)) return;
    if (kind==Release::Port) {
      if (s->ports<count) return;
      s->ports-=count;
    }
    s->refs-=count;
    if (!s->refs) {
      gone = true;
      // The last client includes any in-flight metadata pins. Retire the
      // values even if GPU ownership delays releasing the pixels.
      g->value_bytes -= s->value_size;
      s->value_size = 0;
      values = std::exchange(s->value_data, nullptr);
      if (s->in_ram) { s->dying = true; retired=s; }
      else s->used = false;
    }
  }
  if (!gone) { if (stats) ++stats->shared; return; }
  shm::free(values);
  if (!retired) {
    char f[path::kMax + 64];
    file_of(id, f, sizeof f);
    unlink(f);
    return;
  }
  discard_pixels(*retired,kind==Release::Detached,stats);
}

// The create/lookup reply ("lock result"): 0x88 bytes, then one 0x98-byte record per
// plane (at least one).
void reply(const Props& p, uint32_t id, const Local& l, std::vector<uint8_t>& out) {
  uint32_t n = p.plane_count ? p.plane_count : 1;
  out.assign(0x88 + n * 0x98ull, 0);
  uint8_t* b = out.data();
  auto u64 = [&](size_t off, uint64_t v) { memcpy(b + off, &v, 8); };
  auto u32 = [&](size_t off, uint32_t v) { memcpy(b + off, &v, 4); };
  auto u16 = [&](size_t off, uint16_t v) { memcpy(b + off, &v, 2); };
  u64(0x00, l.addr + kStatePage);
  u64(0x08, l.addr);
  u64(0x10, l.addr + kState2);
  u32(0x18, id);
  u64(0x20, p.alloc_size);
  u64(0x28, p.width);
  u64(0x30, p.height);
  u64(0x38, p.bytes_per_row);
  u64(0x40, 0);  // offset
  u32(0x48, p.pixel_format);
  u32(0x58, p.plane_count);
  u16(0x60, p.bytes_per_element);
  b[0x62] = p.element_width;
  b[0x63] = p.element_height;
  u32(0x64, p.cache_mode);
  u64(0x78, 0x100001000ull + id);  // trace id
  for (uint32_t i = 0; i < p.plane_count; ++i) {
    size_t o = 0x88 + i * 0x98ull;
    const Plane& pl = p.planes[i];
    u64(o + 0x00, pl.width);
    u64(o + 0x08, pl.height);
    u64(o + 0x18, pl.offset);
    u64(o + 0x20, pl.bytes_per_row);
    u64(o + 0x28, pl.size);
    u16(o + 0x30, pl.bytes_per_element);
    b[o + 0x32] = pl.element_width;
    b[o + 0x33] = pl.element_height;
  }
}

std::atomic<uint32_t>* word(const Local& l, uint64_t off) {
  return reinterpret_cast<std::atomic<uint32_t>*>(l.addr + off);
}

#include "iosurface_attachments.inc"

int32_t lookup(uint32_t id, std::vector<uint8_t>& out) {
  Props p;
  bool in_ram;
  uint64_t ram_at;
  {
    shm::Hold h(g->lock);
    Surface* s = find(id);
    if (!s) return kIOReturnNotFound;
    if (!add_client(*s,ipc::current_task())) return kIOReturnNoMemory;
    p = s->p;
    in_ram = s->in_ram, ram_at = s->ram_at;
  }
  Local l;
  if (!attach(id, p.alloc_size, false, &l, in_ram, ram_at)) { drop_global(id); return kIOReturnNoMemory; }
  reply(p, id, l, out);
  return 0;
}

}  // namespace

#if !defined(NDEBUG) || (defined(__OHOS__) && defined(MINE_TECH_PREVIEW))
// Only the desktop pressure worker calls this, with no IPC lock held.
// Compare the number of pins with live client rows. A detached task
// can legitimately have unassigned pins while its GPU is draining.
struct RamOwners {
  uint64_t sole{}, common{}, port_only{}, unassigned{}, retired{}, largest{};
  unsigned rows{}, slots{};
  int task=-1;
  uint64_t epoch{};
};

static RamOwners sample_owners() {
  RamOwners u{};
  if (!g) return u;
  // The scan must not allocate under the shared lock. Only touch the
  // prefix of the temporary array that corresponds to occupied ranges.
  uint32_t pins[kMaxSurfaces];
  shm::Hold h(g->lock);
  ensure_order();
  u.slots=g->occupied;
  std::fill_n(pins,u.slots,0);
  for (int t=0;t<ipc::kMaxTasks;++t) {
    const auto& c=g->clients[t];
    if (!c.counts) continue;
    uint64_t sole=0;
    ++u.rows;
    for (unsigned j=0;j<u.slots;++j) {
      const auto index=g->order[j];
      const unsigned n=c.counts->refs[index];
      if (!n) continue;
      pins[j]+=n;
      const auto& s=g->s[index];
      if (!s.dying && s.refs==int64_t(n)) sole+=s.ram_len;
    }
    u.sole+=sole;
    if (sole>u.largest) { u.largest=sole; u.task=t; u.epoch=c.epoch; }
  }
  for (unsigned j=0;j<u.slots;++j) {
    const auto& s=g->s[g->order[j]];
    if (s.dying) u.retired+=s.ram_len;
    else if (s.refs!=int64_t(pins[j])+s.ports) u.unassigned+=s.ram_len;
    else if (!pins[j]) u.port_only+=s.ram_len;
    else u.common+=s.ram_len;
  }
  // Inconsistent rows are diagnostic only and never authorize a drop.
  u.common-=std::min(u.sole,u.common);
  return u;
}

OwnerSample pressure_owner() {
  const auto u=sample_owners();
  if (u.task<0 || u.unassigned || u.retired || !u.largest) return {};
  const int pid=ipc::pid_of_task(u.task);
  if (pid<=1) return {};
  shm::Hold h(g->lock);
  const auto& row=g->clients[u.task];
  if (!row.counts || row.epoch!=u.epoch) return {};
  return {u.task,pid,u.epoch,u.largest>>10,(u.sole+u.common+u.port_only)>>10};
}
#endif

#ifndef NDEBUG
void report_owners() {
  const auto u=sample_owners();
  if (!u.slots) return;
  const int pid=ipc::pid_of_task(u.task);
  if (u.task>=0) {
    shm::Hold h(g->lock);
    if (g->clients[u.task].epoch!=u.epoch) return;
  }
  ILOG(kLoad,"macOS surface owners slots=%u rows=%u soleKiB=%llu sharedKiB=%llu portsKiB=%llu detachedKiB=%llu retiredKiB=%llu topTask=%d guestPid=%d topKiB=%llu",
       u.slots,u.rows,(unsigned long long)(u.sole>>10),(unsigned long long)(u.common>>10),
       (unsigned long long)(u.port_only>>10),(unsigned long long)(u.unassigned>>10),
       (unsigned long long)(u.retired>>10),u.task,pid,(unsigned long long)(u.largest>>10));
}
#endif

void port_gone(uint32_t id) { drop_global(id, Release::Port); }

void ClientExit::take(int slot, bool retiring) {
  if (!g || unsigned(slot)>=ipc::kMaxTasks || task>=0) return;
  shm::Hold h(g->lock);
  auto& owner=g->clients[slot];
  if (!retiring && local_epoch!=owner.epoch) return;
  if (retiring) ++owner.epoch;
  task=slot;
  // A previous owner could have died between queue publication and
  // clearing the owner pointer. Transfer a row at most once.
  if (owner.counts) for (unsigned i=0;i<g->queued;++i) {
    auto& prior=g->exits[(g->head+i)%ipc::kMaxTasks];
    if (prior.counts!=owner.counts) continue;
    owner.counts=nullptr;
    return;
  }
  if (retiring && owner.counts && g->collecting && g->queued<ipc::kMaxTasks) {
    // A departing process can be terminated inside a GPU query. Transfer
    // the full row before returning to IPC. Do not transfer on exec:
    // the same task must complete its reset before the new image runs.
    auto& row=g->exits[(g->head+g->queued)%ipc::kMaxTasks];
    row.task=slot;
    row.counts=owner.counts;
    std::atomic_thread_fence(std::memory_order_release);
    ++g->queued;
    std::atomic_thread_fence(std::memory_order_release);
    owner.counts=nullptr;
    return;
  }
  counts=std::exchange(owner.counts,nullptr);
}

void ClientExit::collect(bool running) {
  if (!g) return;
  // New surfaces may stop arriving entirely after an application exits.
  // Use the existing session poll to advance one previously busy slot.
  if (running) retry_pixels();
  // Bound work per poll. Never hold a shared lock across GPU I/O.
  for (unsigned done=0;!running || done<4;++done) {
    ClientExit item;
    {
      shm::Hold h(g->lock);
      g->collecting=running;
      if (!g->queued) return;
      auto& row=g->exits[g->head];
      auto& owner=g->clients[row.task];
      // Interrupted before detaching the client row: the original
      // owner remains authoritative and must not be decremented here.
      if (owner.counts!=row.counts) {
        item.task=row.task;
        item.counts=row.counts;
      }
      row={};
      g->head=(g->head+1)%ipc::kMaxTasks;
      --g->queued;
    }
  }
}

ClientExit::~ClientExit() {
  if (!counts) return;
  Drain stats;
  uint64_t refs=0, bytes=0;
  unsigned surfaces=0;
  for (int i=0;i<kMaxSurfaces;++i) {
    const unsigned n = counts->refs[i];
    if (!n) continue;
    uint32_t id;
    Surface* slot;
    {
      shm::Hold h(g->lock);
      auto& s=g->s[i];
      if (!s.used || s.dying || s.refs<int64_t(n)) continue;
      slot=&s;
      id=s.id;
      bytes+=s.p.alloc_size;
    }
    // This detached row still pins the slot. No table or IPC lock is
    // held across opening the backing file or contacting the GPU.
    if (auto* mine = counts->counter(i); mine && *mine) {
      if (void* state = map_state_page(*slot)) {
        return_uses(reinterpret_cast<uint64_t>(state), *mine);
        munmap(state, kStatePage);
      } else ILOG(kMissing, "IOSurface %u: cannot return uses on client exit", id);
    }
    refs+=n;
    ++surfaces;
    drop_global(id,Release::Detached,n,&stats);
  }
  for (auto* block : counts->uses) if (block) shm::free(block);
  shm::free(counts);
#ifndef NDEBUG
  if (refs) {
    const auto u=ram_usage();
    ILOG(kLoad,"macOS surface RAM task=%d slots=%u clientsKiB=%llu portsKiB=%llu bothKiB=%llu retiredKiB=%llu",
         task,u.count,(unsigned long long)(u.clients>>10),(unsigned long long)(u.ports>>10),
         (unsigned long long)(u.both>>10),(unsigned long long)(u.retired>>10));
  }
#endif
  if (refs) ILOG(kLoad,"macOS surface drain task=%d surfaces=%u refs=%llu referencedKiB=%llu punchedKiB=%llu shared=%u pending=%u",
                 task,surfaces,(unsigned long long)refs,(unsigned long long)(bytes>>10),
                 (unsigned long long)(stats.punched>>10),stats.shared,stats.pending);
}

// BSD fork inherits the mapping vector. Pin exactly its snapshot before
// the parent can detach. Failed forks already destroy the reserved task.
// posix_spawn goes straight through exec and never takes these pins.
pid_t fork_clients(int child, pid_t (*run)()) {
  std::unique_lock<std::mutex> lock(g_local_lock);
  if (!g_local.empty()) {
    shm::Hold h(g->lock);
    for (const Local& l : g_local) {
      if (!l.refs) continue;  // a transient state pin only
      Surface* s=find(l.id);
      if (!s || !add_client(*s,child,uint32_t(l.refs))) {
        errno=EAGAIN;
        return -1;
      }
    }
  }
  const pid_t pid=run();
  if (!pid) {
    lock.release();  // reset_after_fork reconstructs the mutex
    inherited_clients = true;
  }
  return pid;
}

void init() {
  if (!g) g = shm::make<Table>();
  g->next_id = 1;
}

void reset() {
  ClientExit prior;
  prior.take(ipc::current_task(),false);
  new (&g_local_lock) std::mutex();
  g_local.clear();
}

void reset_after_fork() {
  // Held, perhaps, by a thread of the parent's that is not here.
  new (&g_local_lock) std::mutex();
  if (std::exchange(inherited_clients, false)) {
    // Only a true fork inherits local mappings. A sibling's temporary
    // pin is not an entry in the child's ledger.
    for (auto& l : g_local) l.pins = 0;
    g_local.erase(std::remove_if(g_local.begin(), g_local.end(), [](const Local& l) {
      if (l.refs) return false;
      vm::release(l.addr, l.len);
      return true;
    }), g_local.end());
  }
  const int t=ipc::current_task();
  if (g && unsigned(t)<ipc::kMaxTasks) {
    shm::Hold h(g->lock);
    local_epoch=g->clients[t].epoch;
  }
}

int32_t method(uint32_t selector, const std::vector<uint64_t>& in, const std::string& struct_in,
               const Props* props, std::vector<uint64_t>& out, std::vector<uint8_t>& struct_out) {
  switch (selector) {
    case 0: {  // create(parent id; serialized properties) -> lock result
      if (!props) return kIOReturnBadArgument;
      // WebKit retries with a linear surface if the Apple lossless format
      // cannot be allocated. A successful allocation leaves its tiles blank.
      if (props->pixel_format == 0x26773372 || props->pixel_format == 0x26623338)  // '&w3r', '&b38'
        return kIOReturnUnsupported;
      Props p = *props;
      const bool valid_layout = layout(p);
#if defined(__OHOS__) && !defined(NDEBUG)
      if (macos_wait_program && strcmp(macos_wait_program, "Dock") && p.width >= 192 && p.height >= 32) {
        // Only geometry and allocation metadata. No addresses or pixels.
        static std::atomic<unsigned> samples{0};
        if (samples.fetch_add(1, std::memory_order_relaxed) < 256)
          ILOG(kLoad, "macOS web surface %s %llux%llu fmt=%08x bpe=%u planes=%u row=%llu/%llu alloc=%llu/%llu valid=%d",
               macos_wait_program, (unsigned long long)p.width, (unsigned long long)p.height,
               p.pixel_format, unsigned(p.bytes_per_element), p.plane_count,
               (unsigned long long)props->bytes_per_row, (unsigned long long)p.bytes_per_row,
               (unsigned long long)props->alloc_size, (unsigned long long)p.alloc_size, int(valid_layout));
      }
#endif
      if (!valid_layout) return kIOReturnBadArgument;
      uint32_t id = 0;
      // In the surface RAM where the GPU's host has one with room; a file of its own otherwise.
      PixelFile file;
      uint64_t ram_at = 0;
      const uint64_t ram_len = kStatePage + p.alloc_size;
      bool in_ram = file.acquire();
      if (in_ram) retry_pixels();
      {
        shm::Hold h(g->lock);
        unsigned position=0;
        in_ram = in_ram && ram_room(ram_len, file.size, &ram_at, &position);
        for (auto& s : g->s)
          if (!s.used) {
            id = g->next_id++;
            s = {false, id, 0, p, in_ram, false, false, ram_at, ram_len, 0};
            if (!add_client(s,ipc::current_task())) return kIOReturnNoMemory;
            if (in_ram) publish_ram(s,position);
            else s.used=true;
            break;
          }
      }
      if (!id) return kIOReturnNoMemory;
      Local l;
      if (!attach(id, p.alloc_size, true, &l, in_ram, ram_at, &file)) { drop_global(id); return kIOReturnNoMemory; }
      uint64_t rid = 0x100001000ull + id;
      memcpy(reinterpret_cast<void*>(l.addr + kStRegistryId), &rid, 8);
      *reinterpret_cast<uint8_t*>(l.addr + kStDisplayable) = 1;
#if defined(__OHOS__) && !defined(NDEBUG)
      static const bool trace = getenv("MINE_TEST_PANEL_LAYERS") != nullptr;
      if (trace && (p.plane_count > 1 || (p.width == 320 && p.height == 180) ||
                    (p.width >= 1536 && p.height >= 1024))) {
        static std::atomic<unsigned> samples{0};
        if (samples.fetch_add(1, std::memory_order_relaxed) < 48)
          ILOG(kLoad, "macOS layer create pid=%d id=%u size=%llux%llu fmt=%08x planes=%u bpe=%u ram=%d",
               getpid(), id, (unsigned long long)p.width, (unsigned long long)p.height,
               p.pixel_format, p.plane_count, unsigned(p.bytes_per_element), int(in_ram));
      }
#endif
      gpulink::SurfaceSeeds{reinterpret_cast<uint8_t*>(l.addr)}.reset();
      reply(p, id, l, struct_out);
      ILOG(kMissing, "IOSurface create id %u %llux%llu fmt %#x planes %u size %#llx at %#llx", id,
           (unsigned long long)p.width, (unsigned long long)p.height, p.pixel_format, p.plane_count,
           (unsigned long long)p.alloc_size, (unsigned long long)l.addr);
      return 0;
    }
    case 4:  // lookup(id) -> lock result
      if (in.empty()) return kIOReturnBadArgument;
      return lookup(static_cast<uint32_t>(in[0]), struct_out);
    case 13: {  // limits: maximum bytes per row, width, height; version 1 at 0x22
      struct_out.assign(40, 0);
      // Let clients align their own rows and plane offsets before allocating.
      // The creation path still honors every explicitly supplied stride.
      const uint32_t mask = gpu::surface_alignment() - 1;
      const uint32_t masks[] = {mask, mask};
      memcpy(struct_out.data(), masks, sizeof masks);
      uint64_t v[3] = {16384ull * 16, 16384, 16384};
      memcpy(struct_out.data() + 8, v, sizeof v);
      uint16_t one = 1;
      memcpy(struct_out.data() + 0x22, &one, 2);
      return 0;
    }
    case 34: {  // lookup from a mach port(name) -> lock result
      if (in.empty()) return kIOReturnBadArgument;
      uint64_t id = 0;
      if (ipc::kobject_of(static_cast<uint32_t>(in[0]), &id) != mig::Kobj::kIoSurface) return kIOReturnBadArgument;
      return lookup(static_cast<uint32_t>(id), struct_out);
    }
    case 35: {  // create a mach port(id, options) -> name
      if (in.empty()) return kIOReturnBadArgument;
      {
        shm::Hold h(g->lock);
        Surface* s = find(static_cast<uint32_t>(in[0]));
        if (!s) return kIOReturnNotFound;
        if (s->refs==INT32_MAX) return kIOReturnNoMemory;
        ++s->ports;
        s->refs++;  // held until the last send right goes away
      }
      if (out.empty()) out.resize(1);
      out[0] = ipc::kobject_port(mig::Kobj::kIoSurface, in[0]);
      if (!out[0]) {
        port_gone(static_cast<uint32_t>(in[0]));
        return kIOReturnNoMemory;
      }
      return 0;
    }
    case 9: case 10: case 11:
      return attachment_values(selector, struct_in, struct_out);
    case 27: {
      if (struct_in.size() < 0xa0) return kIOReturnBadArgument;
      uint64_t have, mask;
      uint32_t id;
      memcpy(&have, struct_in.data() + 0x88, 8);
      memcpy(&mask, struct_in.data() + 0x90, 8);
      memcpy(&id, struct_in.data() + 0x98, 4);
      return change_bulk_attachments(id, reinterpret_cast<const uint8_t*>(struct_in.data()), have, mask);
    }
    case 58: {  // QueryTransactionList, no transaction producer here.
      Local l;
      if (in.size() != 5 || out.size() != 3 || !struct_in.empty() ||
          !local(static_cast<uint32_t>(in[0]), &l)) return kIOReturnBadArgument;
      std::fill(out.begin(), out.end(), 0);
      return 0;
    }
    // Purgeable state, ownership, timestamps, accelerator binding, notifications.
    case 5: case 12: case 17: case 18: case 19: case 20: case 21: case 22: case 24:
    case 31: case 33: case 43: case 44: case 50: case 52: case 54:
      return 0;
    default:
      return kIOReturnUnsupported;
  }
}

uint64_t trap(uint32_t index, const uint64_t* p) {
  uint32_t id = static_cast<uint32_t>(p[0]);
  switch (index) {
    case 0: case 1: {  // increment / decrement this task's uses (id, category)
      std::lock_guard<std::mutex> hold(g_local_lock);
      for (auto& l : g_local) {
        if (l.id != id || !l.refs) continue;
        return client_use(l, uint32_t(p[1]), index == 0) ? 0 : static_cast<uint32_t>(kIOReturnNotFound);
      }
      return static_cast<uint32_t>(kIOReturnNotFound);
    }
    case 2: case 3: {  // lock / unlock (id, options, seed*): writers change the seed
      StatePin pin(id, true);
      if (pin.error) return static_cast<uint32_t>(pin.error);
      const Local& l = pin.view;
      bool read_only = p[1] & 1;
      // A surface the GPU works on in place: its pixels hold what the GPU drew once the lock
      // is given, and what a CPU writes under it the GPU reads at its next use.
      const gpulink::SurfaceSeeds seeds{reinterpret_cast<uint8_t*>(l.addr)};
      if (index == 2) {
        // Pair with GpuPages. A writer either prevents deferral or
        // waits for the GPU host to attach the pages before returning.
        if (!read_only) seeds.mark_cpu_write();
        if (word(l, kStOnGpu)->load(std::memory_order_seq_cst) &&
            !gpu::surface_lock(id, read_only)) return static_cast<uint32_t>(kIOReturnNotReady);
      }
      if (!read_only) {
        if (gpu::surface_refill()) {
          if (index == 2) seeds.begin();
          else seeds.end();
        } else if (index == 3) {
          // Standard mode exposes the completed write only, at unlock.
          seeds.begin();
        }
      }
      const uint32_t seed = seeds.started();
      if (p[2] && (!vm::range_in_guest(p[2], sizeof seed) ||
                   copy_local(reinterpret_cast<void*>(p[2]), &seed, sizeof seed) != sizeof seed))
        return static_cast<uint32_t>(kIOReturnBadArgument);
      return 0;
    }
    case 4: {
      // The client's end (id), which IOSurfaceClientRelease calls at its last reference,
      // before trap 5: it lets go of no reference. Counted as one, a lookup that another
      // thread made meanwhile lost its mapping at the trap 5 that followed.
      Local l;
      return local(id, &l) ? 0 : static_cast<uint32_t>(kIOReturnNotFound);
    }
    case 5: {
      // Lets go of one reference (id): the one a create or a lookup gave. The framework
      // keeps one client a surface in a process, and calls this for each lookup that found
      // the client it already had, and once more as that client ends.
      if (!detach(id)) return static_cast<uint32_t>(kIOReturnNotFound);
      drop_global(id);
      return 0;
    }
    case 8:  // CVPixelBuffer reuse: clear only matrix, primaries and transfer.
      return static_cast<uint32_t>(change_bulk_attachments(id, nullptr, kBulkAttachments, 0xe0));
    case 9:
      return static_cast<uint32_t>(change_bulk_attachments(id, nullptr, kBulkAttachments, p[1]));
    default:
      ILOG(kMissing, "IOSurface trap %u", index);
      return static_cast<uint32_t>(kIOReturnUnsupported);
  }
}

bool hold(uint32_t id, Props* layout_out, void** base) {
  Props p;
  bool in_ram;
  uint64_t ram_at;
  {
    shm::Hold h(g->lock);
    Surface* s = find(id);
    if (!s) return false;
    p = s->p;
    if (!add_client(*s,ipc::current_task())) return false;
    in_ram = s->in_ram, ram_at = s->ram_at;
  }
  Local l;
  if (!attach(id, p.alloc_size, false, &l, in_ram, ram_at)) { drop_global(id); return false; }
  *layout_out = p;
  *base = reinterpret_cast<void*>(l.addr + kStatePage);
  return true;
}

void unhold(uint32_t id) {
  if (detach(id)) drop_global(id);
}

GpuPages::GpuPages(uint32_t id, uint64_t base, uint64_t required) {
  if (!id) return;
  StatePin pin(id, true);
  const auto& l = pin.view;
  if (pin.error || !l.in_ram || l.len < kStatePage || base != l.addr + kStatePage ||
      required > l.len - kStatePage) return;
  {
    shm::Hold h(g->lock);
    if (!pin.slot->in_ram || pin.slot->ram_at != l.ram_at) return;
    pin.slot->on_gpu = true;
  }
  word(l, kStOnGpu)->store(1, std::memory_order_seq_cst);
  may_defer = gpulink::SurfaceSeeds{reinterpret_cast<uint8_t*>(l.addr)}.untouched();
  offset = l.ram_at + kStatePage;
  length = l.len - kStatePage;
  // require_local excludes a temporary mapping. Transfer exactly this
  // task-owned pin without acquiring any locks during the GPU exchange.
  held = id;
  pin.slot = nullptr;
}

GpuPages::~GpuPages() {
  if (!held) return;
  detach(held, true);
  drop_global(held);
}

// A read-only CPU upload, not a GPU registration. Keep kStOnGpu unchanged.
bool panel_offset(uint32_t id, uint64_t length, uint64_t* offset) {
  Local l;
  if (!local(id, &l) || !l.in_ram || l.len < kStatePage || length > l.len - kStatePage) return false;
  *offset = l.ram_at + kStatePage;
  return true;
}

bool write_seeds(uint32_t id, uint64_t* started, uint64_t* finished) {
  if (!id) return false;
  std::lock_guard<std::mutex> hold(g_local_lock);
  for (const auto& l : g_local) {
    if (l.id != id || !l.refs) continue;
    const gpulink::SurfaceSeeds seeds{reinterpret_cast<uint8_t*>(l.addr)};
    *finished = seeds.finished();
    *started = seeds.started();
    return true;
  }
  return false;
}

bool cpu_reads(uint32_t id, bool require_ready) {
  StatePin pin(id, true);
  if (pin.error) return false;
  return !word(pin.view, kStOnGpu)->load(std::memory_order_relaxed) ||
         gpu::surface_lock(id, true, require_ready);
}

}  // namespace idroid::iosurface
