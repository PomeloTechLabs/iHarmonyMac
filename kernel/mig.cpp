// SPDX-License-Identifier: GPL-3.0-or-later

#include "mig.h"

#include <cstdlib>

#include <cstdio>
#include <fcntl.h>
#include <sys/sysinfo.h>
#include <sys/uio.h>
#include "host_memory.h"
#include "mac_host_memory.h"
#include "mac_host_cpu.h"
#include "loader.h"
#include <unistd.h>

#include <atomic>
#include <algorithm>
#include <charconv>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <vector>

#include "log.h"
#include "vm.h"
#include "commpage.h"
#include "mac_reclaim.h"
#include "mac_vm_read.h"
#include "mac_qos.h"
#include "threads.h"
#include "ipc.h"
#include "proc.h"
#include "memobj.h"
#include "iokit.h"
#include "signals.h"
#include "gen/mig_names.inc"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::mig {
namespace {


constexpr int32_t KERN_SUCCESS = 0;
constexpr int32_t KERN_INVALID_ARGUMENT = 4;
constexpr int32_t KERN_NOT_SUPPORTED = 46;
constexpr int32_t MIG_BAD_ID = -303;

constexpr uint32_t MACH_MSGH_BITS_COMPLEX = 0x80000000u;
constexpr uint32_t MACH_MSG_TYPE_MOVE_SEND = 17;
constexpr uint32_t MACH_MSG_TYPE_MOVE_SEND_ONCE = 18;
constexpr uint32_t MACH_MSG_TYPE_COPY_SEND = 19;
constexpr uint32_t MACH_MSG_PORT_DESCRIPTOR = 0;

const char* routine_name(uint32_t id) {
  for (const auto& m : gen::kMigNames)
    if (m.id == id) return m.name;
  return "?";
}

template <typename T>
T arg(const Request& rq, uint32_t off) {  // offset into the inline data (after NDR)
  T v;
  memcpy(&v, rq.data + off, sizeof v);
  return v;
}

// A task may enumerate hundreds of regions in a single walk. Only reuse a
// snapshot for a contiguous walk in this thread, never for a new point query.
struct GuestMap {
  uint64_t lo, hi, off;
  int prot;
  bool shared, file;
  int maximum = 7;
};

// The device reports one VMA per line. Parse only the fixed columns and
// ignore paths, including long names spanning multiple reads.
bool parse_guest_region(const char* first, const char* end, uint64_t want, GuestMap& map) {
  const auto* dash = static_cast<const char*>(memchr(first, '-', end-first));
  if (!dash) return false;
  uint64_t hi, lo, off, inode;
  auto read_hi = std::from_chars(dash+1, end, hi, 16);
  const char* p = read_hi.ptr;
  if (read_hi.ec != std::errc{} || hi <= want || end-p < 7 || *p != ' ') return false;
  auto read_lo = std::from_chars(first, dash, lo, 16);
  if (read_lo.ec != std::errc{} || read_lo.ptr != dash || lo >= hi) return false;
  while (p != end && *p == ' ') ++p;
  if (end-p < 6 || p[4] != ' ' || (p[0] != 'r' && p[0] != '-') ||
      (p[1] != 'w' && p[1] != '-') || (p[2] != 'x' && p[2] != '-') ||
      (p[3] != 's' && p[3] != 'p')) return false;
  const int prot = (p[0]=='r' ? 1 : 0) | (p[1]=='w' ? 2 : 0) | (p[2]=='x' ? 4 : 0);
  if (!prot) return false;
  const bool shared = p[3] == 's';
  p += 4;
  while (p != end && *p == ' ') ++p;
  auto offset = std::from_chars(p, end, off, 16);
  if (offset.ec != std::errc{} || offset.ptr == end || *offset.ptr != ' ') return false;
  p = offset.ptr;
  while (p != end && *p == ' ') ++p;
  while (p != end && *p != ' ') ++p;  // device
  while (p != end && *p == ' ') ++p;
  auto id = std::from_chars(p, end, inode);
  if (id.ec != std::errc{} || (id.ptr != end && *id.ptr != ' ')) return false;
  map = {lo, hi, off, prot, shared, inode != 0};
  return true;
}

int guest_region(uint64_t want, GuestMap& result) {
  struct Walk {
    std::vector<GuestMap> maps;
    uint64_t next = 0, version = 0;
    size_t pos = 0;
    std::chrono::steady_clock::time_point captured;
    pid_t pid = 0;
    bool complete = false;
  };
  using Clock = std::chrono::steady_clock;
  static thread_local Walk walk;
  const auto now = Clock::now();
  const auto version = vm::protection_version();
  const pid_t pid = getpid();
  const bool adjacent = walk.next && walk.next == want && walk.pid == pid &&
      walk.version == version && now - walk.captured <= std::chrono::milliseconds(250);
  if (!adjacent || (!walk.complete && walk.pos == walk.maps.size())) {
    // A Metal buffer query needs only its containing or next region. A
    // walk from the bottom or a second consecutive lookup needs the tail.
    const bool enumerate = adjacent || want <= vm::kGuestLo;
    walk.version = version;
    walk.next = walk.pos = 0;
    walk.maps.clear();
    walk.pid = pid;
    walk.complete = false;
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 5;  // KERN_FAILURE
    static thread_local char text[16384];
    char line[128];
    size_t ll = 0;
    auto record = [&](const char* first, const char* end) {
      GuestMap raw;
      if (!parse_guest_region(first, end, want, raw)) return;
      auto add = [&](uint64_t start, uint64_t limit) {
        uint64_t lo = raw.lo < start ? start : raw.lo, hi = raw.hi > limit ? limit : raw.hi;
        if (lo < hi && hi > want)
          walk.maps.push_back({lo, hi, raw.off + lo - raw.lo, raw.prot, raw.shared, raw.file});
      };
      add(vm::kGuestLo, vm::kGuestHi);
      if (const uint64_t base = vm::wide_base()) add(base, base + vm::wide_size);
      if (vm::g_heap_start) add(vm::g_heap_start, vm::g_heap_end);
    };
    while (enumerate || walk.maps.empty()) {
      ssize_t got = read(fd, text, sizeof text);
      if (got < 0 && errno == EINTR) continue;
      if (got <= 0) {
        if (got < 0) { close(fd); return 5; }
        if (ll) record(line, line+ll);
        walk.complete = true;
        break;
      }
      const char* end = text + got;
      for (const char* p = text; p < end && (enumerate || walk.maps.empty());) {
        const auto* nl = static_cast<const char*>(memchr(p, '\n', end-p));
        if (nl && !ll) {
          record(p, nl);
        } else {
          const size_t bytes = std::min<size_t>((nl ? nl : end)-p, sizeof line - ll);
          memcpy(line+ll, p, bytes);
          ll += bytes;
          if (!nl) break;
          record(line, line+ll);
          ll = 0;
        }
        p = nl + 1;
      }
    }
    close(fd);
    walk.captured = Clock::now();
  }
  if (walk.pos >= walk.maps.size()) {
    walk.next = 0;
    return 1;  // KERN_INVALID_ADDRESS
  }
  result = walk.maps[walk.pos];
  // Linux can merge adjacent mappings having equal current but different maximum rights.
  const auto start = result.lo;
  result.maximum = vm::region_maximum(want < start ? start : want, result.lo, result.hi);
  result.off += result.lo - start;
  if (result.hi == walk.maps[walk.pos].hi) ++walk.pos;
  result.prot = memobj::logical_prot(result.lo, result.prot);
  walk.next = result.hi;
  return KERN_SUCCESS;
}

// Darwin vm_region_submap_info_64 has 4-byte packing. The short form
// omits four page counts between user_tag and ref_count.
#pragma pack(push, 4)
struct SubmapInfo {
  int32_t protection, maximum, inheritance;
  uint64_t offset;
  uint32_t tag, resident, private_pages, swapped, dirty, refs;
  uint16_t shadow_depth;
  uint8_t external, share_mode;
  uint32_t is_submap, behavior, object_id;
  uint16_t wired, flags;
  uint32_t reusable;
  uint64_t object_id_full;
};
#pragma pack(pop)
static_assert(sizeof(SubmapInfo) == 76 && offsetof(SubmapInfo, refs) == 40 &&
              offsetof(SubmapInfo, reusable) == 64 && offsetof(SubmapInfo, object_id_full) == 68);

// Reply writer. Simple: header, NDR, RetCode, data. Complex: header, descriptor count,
// descriptors, NDR, data (no RetCode).
class Reply {
 public:
  Reply(const Request& rq, uint8_t* out, uint32_t cap) : rq_(rq), out_(out), cap_(cap) {}

  // Simple reply carrying ret and the given payload.
  uint32_t simple(int32_t ret, const void* data = nullptr, uint32_t len = 0) {
    header(false);
    put_ndr();
    put(&ret, 4);
    if (len) put(data, len);
    return finish();
  }

  // Complex reply with one OOL ports descriptor (names in this task, disposition) and
  // payload after the NDR record.
  uint32_t ool_ports(const uint32_t* names, uint32_t count, uint32_t disposition, const void* data,
                     uint32_t len) {
    header(true);
    uint32_t one = 1;
    put(&one, 4);
    uint64_t addr = reinterpret_cast<uint64_t>(names);
    uint8_t d[16] = {};
    memcpy(d, &addr, 8);
    d[8] = 0;            // deallocate
    d[9] = 1;            // copy: virtual copy
    d[10] = static_cast<uint8_t>(disposition);
    d[11] = 2;           // MACH_MSG_OOL_PORTS_DESCRIPTOR
    memcpy(d + 12, &count, 4);
    put(d, 16);
    put_ndr();
    if (len) put(data, len);
    return finish();
  }

  uint32_t spec(const ReplySpec& sp) {
    bool complex = sp.ret == 0 && (!sp.ports.empty() || sp.has_ool);
    if (!complex) return simple(sp.ret, sp.payload.data(), static_cast<uint32_t>(sp.payload.size()));
    header(true);
    uint32_t count = static_cast<uint32_t>(sp.ports.size()) + (sp.has_ool ? 1 : 0);
    put(&count, 4);
    for (uint32_t name : sp.ports) {
      uint32_t pad1 = 0, bits = (sp.port_disposition << 16);
      put(&name, 4);
      put(&pad1, 4);
      put(&bits, 4);
    }
    if (sp.has_ool) {
      uint64_t addr = reinterpret_cast<uint64_t>(sp.ool);
      uint8_t d[16] = {};
      memcpy(d, &addr, 8);
      d[9] = 0;   // physical copy
      d[11] = 1;  // MACH_MSG_OOL_DESCRIPTOR
      memcpy(d + 12, &sp.ool_len, 4);
      put(d, 16);
    }
    if (!sp.payload.empty()) {
      put_ndr();
      put(sp.payload.data(), static_cast<uint32_t>(sp.payload.size()));
    }
    return finish();
  }

  // Complex reply with port descriptors, then payload.
  uint32_t ports(const uint32_t* names, const uint32_t* dispositions, uint32_t n,
                 const void* data = nullptr, uint32_t len = 0) {
    header(true);
    put(&n, 4);
    for (uint32_t i = 0; i < n; ++i) {
      uint32_t name = names[i], pad1 = 0;
      uint32_t bits = (dispositions[i] << 16) | (MACH_MSG_PORT_DESCRIPTOR << 24);
      put(&name, 4);
      put(&pad1, 4);
      put(&bits, 4);
    }
    // MIG puts an NDR record after the descriptors only when inline data follows.
    if (len) {
      put_ndr();
      put(data, len);
    }
    return finish();
  }

 private:
  void header(bool complex) {
    size_ = 24;
    complex_ = complex;
  }
  void put(const void* p, uint32_t n) {
    if (size_ + n <= cap_) memcpy(out_ + size_, p, n);
    size_ += n;
  }
  void put_ndr() {
    static const uint8_t kNdr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
    put(kNdr, 8);
  }
  uint32_t finish() {
    // Received header: remote = null, local = the reply port, id = request + 100.
    uint32_t bits = (MACH_MSG_TYPE_MOVE_SEND_ONCE << 8) | (complex_ ? MACH_MSGH_BITS_COMPLEX : 0);
    uint32_t h[6] = {bits, size_, 0, rq_.local, 0, rq_.id + 100};
    if (cap_ >= 24) memcpy(out_, h, 24);
    // Minimal trailer (format 0, size 8) after the message.
    uint32_t trailer[2] = {0, 8};
    if (size_ + 8 <= cap_) memcpy(out_ + size_, trailer, 8);
    return size_;
  }
  const Request& rq_;
  uint8_t* out_;
  uint32_t cap_;
  uint32_t size_ = 0;
  bool complex_ = false;
};

uint32_t read_memory(Kobj kind, const Request& rq, Reply& r, ReadBuffer& storage,
                     uint8_t* out, uint32_t cap) {
  const bool overwrite = rq.id != gen::MIG_mach_vm_read;
  if ((rq.bits & MACH_MSGH_BITS_COMPLEX) || rq.size != (overwrite ? 56u : 48u))
    return r.simple(-304);  // MIG_BAD_ARGUMENTS
  if (kind != Kobj::kTask) return r.simple(KERN_INVALID_ARGUMENT);
  const uint64_t addr = arg<uint64_t>(rq, 0), size = arg<uint64_t>(rq, 8);
  const uint64_t dst = overwrite ? arg<uint64_t>(rq, 16) : 0;
  if ((!overwrite && !size) || size > (64u << 20)) return r.simple(KERN_INVALID_ARGUMENT);
  if (size && (!vm::range_in_guest(addr, size) || (overwrite && !vm::range_in_guest(dst, size))))
    return r.simple(1);
  const bool local = rq.kobj_data == static_cast<uint64_t>(ipc::current_task());
#if defined(__OHOS__)
  if (!local) return r.simple(KERN_NOT_SUPPORTED);
#else
  const int32_t pid = local ? getpid() : proc::host_pid_of(ipc::pid_of_task(static_cast<int>(rq.kobj_data)));
  if (pid <= 0) return r.simple(KERN_INVALID_ARGUMENT);
#endif
  if (!size) return r.simple(KERN_SUCCESS, &size, sizeof size);
  auto* bytes = storage.stage(static_cast<uint32_t>(size), out, cap);
  if (!bytes) return r.simple(6);  // KERN_RESOURCE_SHORTAGE
  // Read before writing: overlapping ranges, aliases and faults at
  // the end of a source must not expose a partial source snapshot.
#if defined(__OHOS__)
  const auto got = copy_local(bytes, reinterpret_cast<const void*>(addr), size);
#else
  iovec l{bytes, size}, rm{reinterpret_cast<void*>(addr), size};
  const auto got = process_vm_readv(pid, &l, 1, &rm, 1, 0);
#endif
  if (got != static_cast<ssize_t>(size)) return r.simple(1);
  if (overwrite) {
    const int kr = memobj::write_staged(dst, bytes, size);
    return kr ? r.simple(kr) : r.simple(KERN_SUCCESS, &size, sizeof size);
  }
  ReplySpec sp;
  sp.has_ool = true;
  sp.ool = bytes;
  sp.ool_len = static_cast<uint32_t>(size);
  sp.u32(sp.ool_len);
  return r.spec(sp);
}

// vm_map.defs and mach_vm.defs use the same packed LP64 layout. The
// descriptor is present even for anonymous memory (a null object).
bool memory_request(const Request& rq, uint32_t args) {
  return (rq.bits & MACH_MSGH_BITS_COMPLEX) && rq.size == 48 + args &&
         rq.nports == 1 && rq.data == rq.body + 24 && rq.body[14] == MACH_MSG_TYPE_COPY_SEND;
}

// 4902, as used by Core Audio. Match iDroid's validation semantics.
// The host accounts for the backing independently of Darwin ledger tags.
uint32_t memory_ownership(Kobj kind, const Request& rq, Reply& r) {
  if (!loader::macos_profile()) return r.simple(MIG_BAD_ID);
  if (!memory_request(rq, 8) || (rq.bits & 31u) != MACH_MSG_TYPE_COPY_SEND)
    return r.simple(-304);
  const auto tag = arg<int32_t>(rq, 0);
  const auto flags = arg<uint32_t>(rq, 4);
  if (flags & ~3u) return r.simple(KERN_INVALID_ARGUMENT);
  const auto rights = ipc::memory_ownership_rights(rq.remote, rq.kobj_data, rq.ports[0]);
  if (rights.owner == ipc::MemoryOwner::Invalid) return r.simple(KERN_INVALID_ARGUMENT);
  if ((rights.owner == ipc::MemoryOwner::Other || tag == 2 || flags) &&
      !trap::memory_transfer_entitled(g_exe_path)) return r.simple(8); // KERN_NO_ACCESS
  if (kind != Kobj::kMemEntry || tag < -1 || tag > 5 ||
      rights.ledger == memobj::Ledger::None ||
      (!tag && rights.ledger != memobj::Ledger::Purgeable))
    return r.simple(KERN_INVALID_ARGUMENT);
  return r.simple(KERN_SUCCESS);
}

uint32_t make_memory(Kobj kind, const Request& rq, Reply& r) {
  if (!memory_request(rq, 20)) return r.simple(-304);
  if (kind != Kobj::kTask) return r.simple(KERN_INVALID_ARGUMENT);
  uint64_t size = arg<uint64_t>(rq, 0);
  const auto offset = arg<uint64_t>(rq, 8);
  const auto perm = arg<uint32_t>(rq, 16);
  // A named allocation and a subview apply to the object only. Never
  // interpret an address from a foreign task in the caller's map.
  if (!rq.ports[0] && !(perm & 0x020000) &&
      rq.kobj_data != static_cast<uint64_t>(ipc::current_task())) return r.simple(KERN_NOT_SUPPORTED);
  uint32_t name = 0;
  const int kr = memobj::make_entry(&size, offset, perm, rq.ports[0], &name);
  if (kr) return r.simple(kr);
  const uint32_t disp = MACH_MSG_TYPE_MOVE_SEND;
  return r.ports(&name, &disp, 1, &size, sizeof size);
}

uint32_t map_memory(Kobj kind, const Request& rq, Reply& r) {
  if (!memory_request(rq, 52)) return r.simple(-304);
  if (kind != Kobj::kTask) return r.simple(KERN_INVALID_ARGUMENT);
  uint64_t addr = arg<uint64_t>(rq, 0);
  const auto size = arg<uint64_t>(rq, 8), mask = arg<uint64_t>(rq, 16);
  const auto flags = arg<uint32_t>(rq, 24);
  const auto offset = arg<uint64_t>(rq, 28);
  const bool copy = arg<int32_t>(rq, 36) != 0;
  const int32_t cur = arg<int32_t>(rq, 40), maximum = arg<int32_t>(rq, 44);
  const uint32_t object = rq.ports[0];
  int kr;
  if (rq.kobj_data != static_cast<uint64_t>(ipc::current_task())) {
    // Only the existing cooperative, non-executable mapping path may
    // install an entry in a different guest.
    if (!object || flags != 1 || (maximum & ~3) || cur <= 0 || (cur & ~maximum))
      return r.simple(KERN_NOT_SUPPORTED);
    kr = ipc::task_map_memory_entry(rq.remote, object, &addr, size, mask, offset, copy, cur, maximum);
    ILOG(kVm, "mach_vm_map task %llu: kr %d, address %#llx", (unsigned long long)rq.kobj_data,
         kr, (unsigned long long)addr);
  } else if (object) {
    uint64_t handle = 0;
    if (ipc::kobject_of(object, &handle, true) != Kobj::kMemEntry) return r.simple(KERN_INVALID_ARGUMENT);
    kr = memobj::map_entry(handle, &addr, size, mask, flags, offset, copy, cur, maximum);
  } else {
    const int limit = loader::macos_profile() ? (maximum & 7) : 7;
    kr = vm::map_anon(&addr, size, mask, flags, cur & limit);
    if (!kr && limit != 7) vm::entry_maximum(addr, vm::round_up(size), limit);
  }
  return kr ? r.simple(kr) : r.simple(KERN_SUCCESS, &addr, sizeof addr);
}

uint32_t remap_memory(Kobj kind, const Request& rq, Reply& r) {
  const bool inout = rq.id == gen::MIG_vm_remap_new || rq.id == gen::MIG_mach_vm_remap_new;
  if (!memory_request(rq, inout ? 52 : 44)) return r.simple(-304);
  if (kind != Kobj::kTask) return r.simple(16);
  const auto self = static_cast<uint64_t>(ipc::current_task());
  if (rq.kobj_data != self) return r.simple(KERN_NOT_SUPPORTED);
  uint64_t task = 0;
  if (!rq.ports[0] || ipc::kobject_of(rq.ports[0], &task, true) != Kobj::kTask || task != self)
    return r.simple(KERN_INVALID_ARGUMENT);
  uint64_t addr = arg<uint64_t>(rq, 0);
  const auto size = arg<uint64_t>(rq, 8), mask = arg<uint64_t>(rq, 16);
  const auto flags = arg<uint32_t>(rq, 24);
  const auto src = arg<uint64_t>(rq, 28);
  const bool copy = arg<int32_t>(rq, 36) != 0;
  if (inout && ((flags & ~0x00104069u) || arg<uint32_t>(rq, 48) > 2)) return r.simple(KERN_INVALID_ARGUMENT);
  int cur = inout ? arg<int32_t>(rq, 40) : 0;
  int maximum = inout ? arg<int32_t>(rq, 44) : 0;
  const int kr = memobj::remap(&addr, size, mask, flags, src, copy, &cur, &maximum, inout);
  if (kr) return r.simple(kr);
  struct { uint64_t addr; int32_t current, maximum; } answer{addr, cur, maximum};
  static_assert(sizeof answer == 16);
  return r.simple(KERN_SUCCESS, &answer, sizeof answer);
}

int ncpu() { return cpu_topo::count(); }
uint64_t memsize() {
  return host_memory_stats::capacity().visible();
}

// host_info / host_statistics flavors, as integer_t arrays.
uint32_t host_info(int32_t flavor, int32_t* out, uint32_t cap) {
  switch (flavor) {
    case 1: {  // HOST_BASIC_INFO
      const uint64_t mm = memsize();
      int32_t v[12] = {ncpu(), ncpu(), static_cast<int32_t>(mm > 0x80000000ull ? 0x80000000u : mm),
                       0x0100000C, 2, 0, ncpu(), ncpu(), ncpu(), ncpu(), 0, 0};
      memcpy(&v[10], &mm, 8);
      uint32_t n = cap < 12 ? cap : 12;
      memcpy(out, v, n * 4);
      return n;
    }
    case 3: {  // HOST_SCHED_INFO: min_timeout, min_quantum (ms)
      int32_t v[2] = {1, 1};
      memcpy(out, v, 8);
      return 2;
    }
    case 5: {  // HOST_PRIORITY_INFO
      int32_t v[8] = {31, 47, 31, 0, 4, 63, 80, 127};
      uint32_t n = cap < 8 ? cap : 8;
      memcpy(out, v, n * 4);
      return n;
    }
    case 11: {  // HOST_CAN_HAS_DEBUGGER
      out[0] = 0;
      return 1;
    }
    case 12: {  // HOST_PREFERRED_USER_ARCH
      out[0] = 0x0100000C;
      out[1] = 2;
      return 2;
    }
    default: {
      // Statistics flavors: zeroes of the requested size.
      uint32_t n = cap > 64 ? 64 : cap;
      memset(out, 0, n * 4);
      ILOG(kMissing, "host_info flavor %d: zeroes", flavor);
      return n;
    }
  }
}

uint32_t task_info(int task, int32_t flavor, int32_t* out, uint32_t cap) {
  memset(out, 0, cap * 4);
  switch (flavor) {
    case 15: {  // TASK_AUDIT_TOKEN: auid euid egid ruid rgid pid asid pidversion
      int32_t pid = ipc::pid_of_task(task);
      if (cap < 8 || pid < 0) return 0;
      if (loader::macos_profile())
        return proc::task_audit_token(pid, reinterpret_cast<uint32_t*>(out)) ? 8 : 0;
      proc::Cred cr{};
      if (!proc::cred_of_pid(pid, &cr)) return 0;
      int32_t v[8] = {-1, static_cast<int32_t>(cr.euid), static_cast<int32_t>(cr.egid), static_cast<int32_t>(cr.ruid),
                      static_cast<int32_t>(cr.rgid), pid, pid, 1};
      memcpy(out, v, 32);
      return 8;
    }
    case 17:  // TASK_DYLD_INFO: all_image_info_addr, size, format (none registered)
      return cap < 5 ? cap : 5;
    case 3:     // TASK_THREAD_TIMES_INFO
    case 18: {  // ARM64 TASK_BASIC_INFO_64_2, packed to 4-byte alignment
      // The caller's count is a capacity in natural_t units. Returning
      // that capacity as the structure size can overwrite a 40-byte
      // task_basic_info buffer when the caller passed sizeof(info).
      if (!loader::macos_profile()) return cap > 128 ? 128 : cap;
      if (cap < (flavor == 18 ? 10u : 4u)) return 0;
      const auto ticket = proc::stats_ticket(ipc::pid_of_task(task));
      return proc::read_stats(ticket, flavor, out, cap);
    }
    case 22:  // TASK_VM_INFO
    case 23:  // TASK_VM_INFO_PURGEABLE
      if (!loader::macos_profile()) return cap > 128 ? 128 : cap;
      [[fallthrough]];
    case 20: {  // MACH_TASK_BASIC_INFO
      if (loader::macos_profile()) {
        const int32_t pid = ipc::pid_of_task(task);
        return proc::task_memory_info(pid, flavor, out, cap);
      }
      if (cap < 12) return 0;
      uint64_t v[5] = {memsize(), 64ull << 20, 64ull << 20, 0, 0};
      memcpy(out, v, 40);
      out[10] = 1;  // policy
      return 12;
    }
    default:
      // No structure layout means no valid success size. In particular,
      // never turn an oversized natural_t capacity into a zero-filled reply.
      if (loader::macos_profile()) return 0;
      ILOG(kMissing, "task_info flavor %d: zeroes", flavor);
      return cap > 128 ? 128 : cap;
  }
}


// XNU policy calls with variable-size arrays. parse() already copied the
// complete inline request. Reject mismatched counts before reading a word.
uint32_t policy_call(Kobj kind,const Request& rq,Reply& r) {
  namespace q=qos_nice;
  auto invalid=[&] { return r.simple(KERN_INVALID_ARGUMENT); };
  const bool set=rq.id==gen::MIG_thread_set_policy;
  const bool complex=(rq.bits&MACH_MSGH_BITS_COMPLEX)!=0;
  if (kind!=Kobj::kThread || set!=complex || !rq.data || !rq.kobj_data) return invalid();
  const uint32_t header=set ? 48u : 32u;
  if (rq.size<header+8 || rq.size%4 || rq.data!=rq.body+(header-24)) return invalid();
  if (set) {
    uint32_t descriptors=0;
    memcpy(&descriptors,rq.body,4);
    if (descriptors!=1 || rq.nports!=1 || !rq.ports[0] || rq.body[14]!=MACH_MSG_TYPE_COPY_SEND ||
        ipc::kobject_of(rq.ports[0],nullptr,true)!=Kobj::kProcessorSet) return invalid();
  }
  const auto flavor=arg<uint32_t>(rq,0), count=arg<uint32_t>(rq,4);
  const uint32_t bytes=rq.size-header;
  uint32_t state=0;
  if (rq.id==gen::MIG_thread_policy_get) {
    if (bytes!=12 || thread_policy_port(rq.kobj_data,nullptr,0,state)) return invalid();
    auto defaults=arg<uint32_t>(rq,8)!=0;
    if (defaults) state=0;
    uint32_t response[7]{},*info=response+1;
    uint32_t n=1;
    switch (flavor) {
      case q::kPolicyStandard: info[0]=1; break;
      case q::kPolicyTimeConstraint: case q::kPolicyTimeConstraintWithPriority:
        // A requested constraint is a scheduling hint. Never claim hard
        // real-time scheduling to CoreAudio when the host cannot supply it.
        n=flavor==q::kPolicyTimeConstraint ? 4 : 5;
        defaults=true;
        info[1]=120000;
        info[2]=240000;
        info[3]=1;
        info[4]=97;
        break;
      case q::kPolicyPrecedence: info[0]=uint32_t(q::unpack_importance(state)); break;
      case q::kPolicyBackground: info[0]=(state&q::kStateBackgroundBit) ? q::kPolicyDarwinBg : 0; break;
      case q::kPolicyAffinity: case q::kPolicyLatencyQos: case q::kPolicyThroughputQos: break;
      case q::kPolicyQos:
        n=2;
        info[0]=state&q::kStateQosMask;
        info[1]=uint32_t(mac_qos::relative(state));
        break;
      default: return invalid();
    }
    if (count<n && flavor!=q::kPolicyStandard) return invalid();
    response[0]=std::min(n,count);
    response[1+response[0]]=defaults;
    return r.simple(0,response,4*(2+response[0]));
  }
  if (count>q::kThreadPolicyStateMax || bytes<8+4*count) return invalid();
  int32_t words[q::kThreadPolicyStateMax]{};
  if (count) memcpy(words,rq.data+8,4*count);
  q::PolicyAction act;
  int rel=0;
  if (rq.id==gen::MIG_thread_policy_set) {
    if (bytes!=8+4*count) return invalid();
    act=q::decode_thread_policy_set(flavor,count,words);
    if (flavor==q::kPolicyQos) rel=words[1];
  } else {
    if (count>q::kPolicyBaseMax || bytes<12+4*count) return invalid();
    if (set) {
      const auto n=arg<uint32_t>(rq,8+4*count);
      if (n!=1 || bytes!=16+4*count) return invalid();
      const auto limit=arg<int32_t>(rq,12+4*count);
      act=q::decode_thread_set_policy(int32_t(flavor),count,words,n,&limit);
    } else {
      if (bytes!=12+4*count) return invalid();
      act=q::decode_thread_policy(int32_t(flavor),count,words);
    }
  }
  if (act.kr) return r.simple(act.kr);
  return r.simple(thread_policy_port(rq.kobj_data,&act,rel,state));
}

}  // namespace

bool parse(Request& rq) {
  if (rq.size < 24) return false;
  const auto body_size = rq.size - 24;
  // The VM request may reside in the very mapping it is replacing.
  // Keep its descriptor and arguments together through the whole call.
  const auto snapshot=[&](uint32_t limit) {
    if (body_size>limit || copy_local(rq.vm_body,rq.body,body_size)!=body_size) return false;
    rq.body=rq.vm_body;
    return true;
  };
  switch (rq.id) {
    case gen::MIG_thread_set_policy:
    case gen::MIG_thread_policy:
    case gen::MIG_thread_policy_set:
    case gen::MIG_thread_policy_get:
      if (!snapshot(sizeof rq.vm_body)) return false;
      break;
    case gen::MIG_vm_map:
    case gen::MIG_mach_vm_deferred_reclamation_buffer_allocate:
    case gen::MIG_mach_vm_deferred_reclamation_buffer_flush:
    case gen::MIG_mach_vm_deferred_reclamation_buffer_resize:
    case gen::MIG_vm_map_64:
    case gen::MIG_mach_vm_map:
    case gen::MIG_mach_memory_entry_ownership_from_user:
    case gen::MIG_mach_make_memory_entry:
    case gen::MIG__mach_make_memory_entry:
    case gen::MIG_mach_make_memory_entry_64:
    case gen::MIG_mach_vm_read:
    case gen::MIG_mach_vm_read_overwrite:
    case gen::MIG_vm_read_overwrite:
    case gen::MIG_vm_copy:
    case gen::MIG_mach_vm_copy:
    case gen::MIG_vm_remap:
    case gen::MIG_mach_vm_remap:
    case gen::MIG_vm_remap_new:
    case gen::MIG_mach_vm_remap_new:
      if (!snapshot(76)) return false;
      break;
    default: break;
  }
  const uint8_t* p = rq.body;
  uint32_t left = body_size;
  if (rq.bits & MACH_MSGH_BITS_COMPLEX) {
    if (left < 4) return false;
    uint32_t count;
    memcpy(&count, p, 4);
    p += 4;
    left -= 4;
    for (uint32_t i = 0; i < count && i < 64; ++i) {
      if (left < 12) return false;
      uint8_t type = p[11];
      if (type == 0 /*port*/) {
        if (rq.nports < 8) memcpy(&rq.ports[rq.nports++], p, 4);
        p += 12;
        left -= 12;
      } else {
        if (left < 16) return false;
        p += 16;  // OOL, OOL ports, guarded port
        left -= 16;
      }
    }
  }
  rq.data = left >= 8 ? p + 8 : p;  // NDR record, absent on empty requests
  return true;
}

Kobj kobject(uint32_t name) { return ipc::kobject_of(name); }

uint64_t serve(trap::Ctx& c, Kobj kind, const Request& rq, uint8_t* out, uint32_t cap,
               uint32_t* out_size, uint64_t& interest, ReadBuffer& storage) {
  Reply r(rq, out, cap);
  uint32_t& n = *out_size;
  int32_t buf[128];
  // A statistical view never supplies a task control or VM right.
  if ((kind == Kobj::kTaskStats && (rq.id != gen::MIG_task_info_from_user ||
       (rq.bits & MACH_MSGH_BITS_COMPLEX) || rq.size != 40)) ||
      (kind == Kobj::kTaskNameOnly && rq.id != gen::MIG_task_info_from_user) ||
      (kind == Kobj::kTaskIdentityToken && rq.id != gen::MIG_task_identity_token_get_task_port)) {
    n = r.simple(MIG_BAD_ID);
    return 0;
  }
  switch (rq.id) {
    case gen::MIG_task_threads_from_user:
      // Task rights are served directly by IPC, with no temporary names.
      n = r.simple(KERN_INVALID_ARGUMENT);
      return 0;
    case gen::MIG_task_create_identity_token:
    case gen::MIG_task_identity_token_get_task_port: {
      const bool create = rq.id == gen::MIG_task_create_identity_token;
      if (kind != (create ? Kobj::kTask : Kobj::kTaskIdentityToken) ||
          (rq.bits & MACH_MSGH_BITS_COMPLEX) || rq.size != (create ? 24u : 36u)) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint32_t name = 0;
      const uint32_t disp = MACH_MSG_TYPE_MOVE_SEND;
      const int kr = create ? ipc::task_create_identity_token(static_cast<int>(rq.kobj_data), &name)
                            : ipc::task_identity_token_get_task_port(rq.kobj_data, arg<uint32_t>(rq, 0), &name);
      n = kr ? r.simple(kr) : r.ports(&name, &disp, 1);
      return 0;
    }
    case gen::MIG_host_processor_info: {
      // Host request 204: header, NDR, flavor. ReplySpec serializes one
      // OOL descriptor followed by NDR, processor count and word count.
      if (!loader::macos_profile() || (kind != Kobj::kHost && kind != Kobj::kHostPriv)) {
        n = r.simple(MIG_BAD_ID);
        return 0;
      }
      if ((rq.bits & MACH_MSGH_BITS_COMPLEX) || rq.size != 36) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      // The synchronous kernel_send copies this payload after serve returns.
      static thread_local std::vector<uint32_t> words;
      const int count = ncpu();
      if (!host_cpu::fill(words, count, arg<uint32_t>(rq, 0), host_cpu::sample)) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      ReplySpec sp;
      sp.has_ool = true;
      sp.ool = words.data();
      sp.ool_len = uint32_t(words.size() * sizeof(uint32_t));
      sp.u32(uint32_t(count));
      sp.u32(uint32_t(words.size()));
      n = r.spec(sp);
      return 0;
    }
    case gen::MIG_host_info: case gen::MIG_host_statistics64_from_user: case gen::MIG_host_statistics_from_user: {
      const bool stats = loader::macos_profile() && rq.id != gen::MIG_host_info;
      if (stats && ((rq.bits & MACH_MSGH_BITS_COMPLEX) || rq.size != 40)) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      int32_t flavor = arg<int32_t>(rq, 0);
      uint32_t cnt = arg<uint32_t>(rq, 4);
      if (cnt > 128) cnt = 128;
      uint32_t got;
      if (stats && flavor == 3) {  // HOST_CPU_LOAD_INFO, not HOST_SCHED_INFO
        std::vector<uint32_t> words;
        if ((kind != Kobj::kHost && kind != Kobj::kHostPriv) || cnt < host_cpu::kLoadWords ||
            !host_cpu::fill(words, ncpu(), host_cpu::kLoad, host_cpu::sample)) {
          n = r.simple(KERN_INVALID_ARGUMENT);
          return 0;
        }
        host_cpu::total(words, buf);
        got = host_cpu::kLoadWords;
      } else if (stats && (flavor == 2 || flavor == 4)) {
        if (flavor == 4 && rq.id != gen::MIG_host_statistics64_from_user) {
          n = r.simple(KERN_INVALID_ARGUMENT);
          return 0;
        }
        got = host_memory_stats::encode(host_memory_stats::read_counts(), flavor == 4, buf, cnt);
        if (!got) {
          n = r.simple(KERN_INVALID_ARGUMENT);
          return 0;
        }
      } else {
        got = host_info(flavor, buf, cnt);
      }
      // reply: NDR, RetCode, count, data
      uint8_t payload[4 + 128 * 4];
      memcpy(payload, &got, 4);
      memcpy(payload + 4, buf, got * 4);
      n = r.simple(KERN_SUCCESS, payload, 4 + got * 4);
      return 0;
    }
    case gen::MIG_host_page_size: {
      uint64_t ps = 16384;
      n = r.simple(KERN_SUCCESS, &ps, 8);
      return 0;
    }
    // Clock service rights and time reads are resolved by ipc::port_rpc_locked.
    case gen::MIG_host_get_special_port_from_user: {
      // (node, which): a send right moved into the reply
      uint32_t name = 0, disp = MACH_MSG_TYPE_MOVE_SEND;
      int which = arg<int32_t>(rq, 4);
      int kr = 0;
      if (which == 3) name = ipc::kobject_port(Kobj::kIoMain, 0);  // HOST_IO_MAIN_PORT
      else kr = ipc::host_special_get(which, &name);
      n = kr ? r.simple(kr) : r.ports(&name, &disp, 1);
      return 0;
    }
    case gen::MIG_task_get_special_port_from_user: {
      // A send right is inserted into the caller's space and moved into the reply.
      uint32_t name = 0, disp = MACH_MSG_TYPE_MOVE_SEND;
      int kr = ipc::special_port_get(static_cast<int>(rq.kobj_data), arg<int32_t>(rq, 0), &name);
      ILOG(kTrap, "  task_get_special_port task %llu which %d -> kr %d name %#x",
           (unsigned long long)rq.kobj_data, arg<int32_t>(rq, 0), kr, name);
      n = kr ? r.simple(kr) : r.ports(&name, &disp, 1);
      return 0;
    }
    case gen::MIG_task_set_special_port_from_user: {
      // (which, special_port: port descriptor, COPY_SEND)
      uint32_t name = rq.nports ? rq.ports[0] : 0;
      ILOG(kLoad, "task_set_special_port task %llu which %d name %#x", (unsigned long long)rq.kobj_data,
           arg<int32_t>(rq, 0), name);
      n = r.simple(ipc::special_port_set(static_cast<int>(rq.kobj_data), arg<int32_t>(rq, 0), name));
      return 0;
    }
    case gen::MIG_task_policy_get: {
      // TASK_CATEGORY_POLICY has a single integer plus get_default.
      if (kind != Kobj::kTask || !loader::macos_profile() ||
          (rq.bits & MACH_MSGH_BITS_COMPLEX) || rq.size != 44 ||
          arg<uint32_t>(rq, 0) != 1 || arg<uint32_t>(rq, 4) < 1) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint32_t reply[3] = {1, 0, arg<uint32_t>(rq, 8)};
      if (!proc::task_category(static_cast<int>(rq.kobj_data), &reply[1], false)) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      if (reply[2]) reply[1] = 0;
      n = r.simple(KERN_SUCCESS, reply, sizeof reply);
      return 0;
    }
    case gen::MIG_task_policy_set: {
      if (kind == Kobj::kTask && loader::macos_profile() &&
          !(rq.bits & MACH_MSGH_BITS_COMPLEX) && rq.size == 44 &&
          arg<uint32_t>(rq, 0) == 1 && arg<uint32_t>(rq, 4) == 1) {
        uint32_t role = arg<uint32_t>(rq, 8);
        bool ok = proc::task_category(static_cast<int>(rq.kobj_data), &role, true);
        n = r.simple(ok ? KERN_SUCCESS : KERN_INVALID_ARGUMENT);
        return 0;
      }
      constexpr int32_t kTaskQosPolicy = 8;
      constexpr uint32_t kQosFields = 2;
      if (kind != Kobj::kTask || rq.kobj_data != static_cast<uint64_t>(ipc::current_task()) ||
          (rq.bits & MACH_MSGH_BITS_COMPLEX) || rq.size != 48 || arg<int32_t>(rq, 0) != kTaskQosPolicy || arg<uint32_t>(rq, 4) != kQosFields) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      proc::set_task_qos(arg<uint32_t>(rq, 8), arg<uint32_t>(rq, 12));
      n = r.simple(KERN_SUCCESS);
      return 0;
    }
    case gen::MIG_task_info_from_user: {
      if ((rq.bits & MACH_MSGH_BITS_COMPLEX) || rq.size != 40 ||
          (kind != Kobj::kTask && kind != Kobj::kTaskStats && kind != Kobj::kTaskNameOnly)) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      int32_t flavor = arg<int32_t>(rq, 0);
      uint32_t cnt = arg<uint32_t>(rq, 4);
      if (kind == Kobj::kTaskNameOnly && flavor != 15 && flavor != 20) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      if (cnt > 128) cnt = 128;
      uint32_t got = kind == Kobj::kTaskStats ?
          proc::read_stats(rq.kobj_data, flavor, buf, cnt) :
          task_info(static_cast<int>(rq.kobj_data), flavor, buf, cnt);
      if (!got || got > cnt) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint8_t payload[4 + 128 * 4];
      memcpy(payload, &got, 4);
      memcpy(payload + 4, buf, got * 4);
      n = r.simple(KERN_SUCCESS, payload, 4 + got * 4);
      return 0;
    }
    case gen::MIG_mach_voucher_attr_command: {
      // (voucher) key, command, in_content[*], out_content size -> out_content[*].
      // The bank attribute's BANK_PERSONA_ID (3) returns the voucher's persona;
      // BANK_PERSONA_ADOPT_ANY (4) reports whether the caller may adopt arbitrary personas.
      if (kind != Kobj::kVoucher) break;
      if ((rq.bits&MACH_MSGH_BITS_COMPLEX) || rq.size<48) {
        n=r.simple(-304);
        return 0;
      }
      uint32_t key = arg<uint32_t>(rq, 0), command = arg<uint32_t>(rq, 4), in_count = arg<uint32_t>(rq, 8);
      if (in_count>4096 || rq.size!=48+((in_count+3)&~3u)) {
        n=r.simple(-304);
        return 0;
      }
      uint32_t out_cap=arg<uint32_t>(rq,12+((in_count+3)&~3u));
      if (key != 3 || (command != 3 && command != 4) || out_cap < 4) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint32_t val = command == 3 ? static_cast<uint32_t>(rq.kobj_data) : 0u;
      uint32_t payload[2] = {4, val};
      n = r.simple(KERN_SUCCESS, payload, 8);
      return 0;
    }
    case gen::MIG_semaphore_destroy:
      // (task) semaphore: a port descriptor
      n = r.simple(rq.nports ? static_cast<int>(ipc::semaphore_destroy(rq.ports[0])) : KERN_INVALID_ARGUMENT);
      return 0;
    case gen::MIG_semaphore_create: {
      // policy, value
      // The new right is the caller's only one: hand it over (MOVE_SEND).
      int32_t value = arg<int32_t>(rq, 4);
      if (value < 0) {
        n = r.simple(18 /*KERN_INVALID_VALUE*/);
        return 0;
      }
      uint32_t name = ipc::semaphore_create(value), disp = MACH_MSG_TYPE_MOVE_SEND;
      n = r.ports(&name, &disp, 1);
      return 0;
    }
    case gen::MIG_mach_vm_deferred_reclamation_buffer_allocate:
    case gen::MIG_mach_vm_deferred_reclamation_buffer_flush:
    case gen::MIG_mach_vm_deferred_reclamation_buffer_resize: {
      constexpr int create = gen::MIG_mach_vm_deferred_reclamation_buffer_allocate;
      if (!loader::macos_profile() || (!reclaim::available(trap::has_terminal()) && !reclaim::active())) {
        n = r.simple(MIG_BAD_ID);
        return 0;
      }
      if (kind != Kobj::kTask || rq.kobj_data != static_cast<uint64_t>(ipc::current_task())) {
        n = r.simple(16);  // KERN_INVALID_TASK
        return 0;
      }
      if ((rq.bits & MACH_MSGH_BITS_COMPLEX) ||
          rq.size != (rq.id == create ? 40u : 36u)) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint64_t result[2]{};
      if (reclaim::desktop() && rq.id==create)
        ILOG(kLoad,"macOS deferred register task=%d terminal=%d capacity=%u",
             ipc::current_task(),int(trap::has_terminal()),arg<uint32_t>(rq,0));
      int kr = 0;
      if (rq.id == create) {
        const bool managed=reclaim::adaptive() && !trap::has_terminal();
        kr = reclaim::allocate(arg<uint32_t>(rq, 0), arg<uint32_t>(rq, 4), result[0],managed,
                               c.th ? &c.th->exec_retired : nullptr);
        if (!kr) ipc::publish_reclaim_buffer(proc::self_pid());
        result[1] = commpage::absolute_time();
        if (!managed || kr) ILOG(kLoad, "macOS reclaim allocate capacity %u max %u kr %d",
             arg<uint32_t>(rq, 0), arg<uint32_t>(rq, 4), kr);
      } else {
        kr = reclaim::flush(arg<uint32_t>(rq, 0),
             rq.id == gen::MIG_mach_vm_deferred_reclamation_buffer_resize, result[0],
             c.th ? &c.th->exec_retired : nullptr);
        result[1] = commpage::absolute_time();
        if (reclaim::desktop())
          ILOG(kLoad, "macOS deferred flush task=%d terminal=%d bytes=%llu kr=%d",
               ipc::current_task(),int(trap::has_terminal()),(unsigned long long)result[0],kr);
        else if (!reclaim::adaptive() || kr) ILOG(kLoad, "macOS reclaim flush count %u bytes %llu kr %d",
             arg<uint32_t>(rq, 0), (unsigned long long)result[0], kr);
      }
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, result, sizeof result);
      return 0;
    }
    case gen::MIG_mach_vm_purgable_control:
    case gen::MIG_vm_purgable_control: {
      if (!loader::macos_profile()) { n = r.simple(MIG_BAD_ID); return 0; }
      if (kind != Kobj::kTask || rq.kobj_data != static_cast<uint64_t>(ipc::current_task()) ||
          (rq.bits & MACH_MSGH_BITS_COMPLEX) || rq.size != 48) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      int32_t state = arg<int32_t>(rq, 12);
      int kr = vm::purgable_control(arg<uint64_t>(rq, 0), arg<int32_t>(rq, 8), state);
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, &state, sizeof(state));
      return 0;
    }
    case gen::MIG_mach_vm_allocate: {
      // address, size, flags
      if (loader::macos_profile() &&
          (kind != Kobj::kTask || rq.kobj_data != static_cast<uint64_t>(ipc::current_task()))) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint64_t addr = arg<uint64_t>(rq, 0);
      int kr = vm::map_anon(&addr, arg<uint64_t>(rq, 8), 0, arg<uint32_t>(rq, 16), 3);
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, &addr, 8);
      return 0;
    }
    case gen::MIG_mach_vm_deallocate:
      if (loader::macos_profile() &&
          (kind != Kobj::kTask || rq.kobj_data != static_cast<uint64_t>(ipc::current_task())))
        n = r.simple(KERN_INVALID_ARGUMENT);
      else
        n = r.simple(vm::deallocate(arg<uint64_t>(rq, 0), arg<uint64_t>(rq, 8)));
      return 0;
    case gen::MIG_mach_vm_protect:
      // address, size, set_maximum, new_protection
      if (loader::macos_profile() &&
          (kind != Kobj::kTask || rq.kobj_data != static_cast<uint64_t>(ipc::current_task())))
        n = r.simple(KERN_INVALID_ARGUMENT);
      else
        n = r.simple(vm::mach_protect(arg<uint64_t>(rq, 0), arg<uint64_t>(rq, 8),
                                      arg<int32_t>(rq, 16) != 0, arg<int32_t>(rq, 20)));
      return 0;
    case gen::MIG_mach_ports_lookup: {
      // _kernelrpc_mach_ports_lookup3 (same id): three port descriptors
      uint32_t names[3] = {0, 0, 0}, disp[3] = {MACH_MSG_TYPE_MOVE_SEND, MACH_MSG_TYPE_MOVE_SEND, MACH_MSG_TYPE_MOVE_SEND};
      const int kr = kind == Kobj::kTask
          ? ipc::registered_lookup(static_cast<int>(rq.kobj_data), rq.remote, names)
          : KERN_INVALID_ARGUMENT;
      n = kr ? r.simple(kr) : r.ports(names, disp, 3);
      return 0;
    }
    case gen::MIG_host_get_io_main: {
      // A new send right each time (names cached across fork would be stale).
      uint32_t name = ipc::kobject_port(Kobj::kIoMain, 0), disp = MACH_MSG_TYPE_MOVE_SEND;
      n = r.ports(&name, &disp, 1);
      return 0;
    }
    // Host, task and thread exception registrations are served atomically in IPC.
    case gen::MIG_host_set_special_port_from_user:
      // (which, port descriptor)
      n = r.simple(ipc::host_special_set(arg<int32_t>(rq, 0), rq.nports ? rq.ports[0] : 0));
      return 0;
    case gen::MIG_mach_ports_register:  // _kernelrpc_mach_ports_register3: three ports
      n = r.simple(kind == Kobj::kTask
          ? ipc::registered_replace(static_cast<int>(rq.kobj_data), rq.remote, rq.ports, rq.nports)
          : KERN_INVALID_ARGUMENT);
      return 0;
    case gen::MIG_host_set_atm_diagnostic_flag:
      n = r.simple(KERN_SUCCESS);
      return 0;
    case 8000:  // task_restartable_ranges_register (objc_msgSend's ranges)
    case 8001:  // task_restartable_ranges_synchronize
      n = r.simple(KERN_SUCCESS);
      return 0;
    case gen::MIG_mach_port_is_connection_for_service: {
      // (connection_port, service_port) -> filter_policy_id: an XPC listener checks that
      // a new peer's port belongs to its service. Every connection does; no filter policy.
      uint64_t policy = 0;
      n = r.simple(KERN_SUCCESS, &policy, 8);
      return 0;
    }
    case gen::MIG_task_suspend:
    case gen::MIG_task_resume:
      n = r.simple(proc::task_suspend_resume(static_cast<int>(rq.kobj_data), rq.id == gen::MIG_task_suspend));
      return 0;
    case gen::MIG_mach_memory_entry_ownership_from_user:
      n = memory_ownership(kind, rq, r);
      return 0;
    case gen::MIG_mach_make_memory_entry:
    case gen::MIG__mach_make_memory_entry:
    case gen::MIG_mach_make_memory_entry_64:
      n = make_memory(kind, rq, r);
      return 0;
    default:
      break;
  }
  if (rq.id >= 2800 && rq.id < 2900) {
    ReplySpec sp;
    if (iokit::serve(kind, rq, sp)) {
      interest = sp.interest;
      n = r.spec(sp);
      return 0;
    }
  }
  switch (rq.id) {
    case gen::MIG_mach_vm_range_create:
      // malloc's own ranges in the right hole: nothing to reserve in a flat allocator,
      // fixed mappings into them succeed as long as they are free.
      n = r.simple(KERN_SUCCESS);
      return 0;
    case gen::MIG_mach_vm_inherit:
      n = r.simple(KERN_SUCCESS);
      return 0;
    case gen::MIG_mach_vm_behavior_set:
    case gen::MIG_vm_behavior_set: {
      // address, size, new_behavior (XNU mach_vm.defs / 64-bit vm_map.defs).
      if (!loader::macos_profile()) {
        n = r.simple(KERN_SUCCESS);
        return 0;
      }
      if (kind != Kobj::kTask ||
          rq.kobj_data != static_cast<uint64_t>(ipc::current_task()) ||
          (rq.bits & MACH_MSGH_BITS_COMPLEX) || rq.size != 52) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      const uint64_t addr = arg<uint64_t>(rq, 0);
      const uint64_t size = arg<uint64_t>(rq, 8);
      const int32_t behavior = arg<int32_t>(rq, 16);
      if (behavior < 0 || behavior > 12) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      if (!size) {
        n = r.simple(KERN_SUCCESS);
        return 0;
      }
      if (size > UINT64_MAX - addr) {
        n = r.simple(1);  // KERN_INVALID_ADDRESS
        return 0;
      }
      // Match XNU vm_user.c: trunc_page(address) .. round_page(address + size).
      const uint64_t lo = vm::round_down(addr);
      const uint64_t hi = vm::round_up(addr + size);
      if (hi < lo || !vm::range_in_guest(lo, hi - lo)) {
        n = r.simple(1);  // KERN_INVALID_ADDRESS
        return 0;
      }
      if (behavior == 6 /* VM_BEHAVIOR_FREE */ || behavior == 8 /* VM_BEHAVIOR_REUSABLE */) {
        vm::discard_reusable(lo, hi - lo);
        n = r.simple(KERN_SUCCESS);
        return 0;
      }
      if (behavior == 12 /* VM_BEHAVIOR_ZERO */) {
        n = r.simple(vm::zero_range(lo, hi - lo));
        return 0;
      }
      n = r.simple(KERN_SUCCESS);
      return 0;
    }
    case gen::MIG_vm_map:
    case gen::MIG_vm_map_64:
    case gen::MIG_mach_vm_map:
      n = map_memory(kind, rq, r);
      return 0;
    case gen::MIG_vm_remap:
    case gen::MIG_mach_vm_remap:
    case gen::MIG_vm_remap_new:
    case gen::MIG_mach_vm_remap_new:
      n = remap_memory(kind, rq, r);
      return 0;
    case gen::MIG_mach_vm_region_recurse:
    case gen::MIG_mach_vm_region: {
      const bool recurse = rq.id == gen::MIG_mach_vm_region_recurse;
      if (kind != Kobj::kTask || rq.kobj_data != static_cast<uint64_t>(ipc::current_task()) ||
          (rq.bits & MACH_MSGH_BITS_COMPLEX) || rq.size != 48) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint64_t want = arg<uint64_t>(rq, 0);
      int32_t flavor = arg<int32_t>(rq, 8);  // input depth for recurse
      uint32_t cnt = arg<uint32_t>(rq, 12);
      if (recurse ? cnt < 12 : (flavor != 9 && flavor != 10)) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      GuestMap region;
      if (int kr = guest_region(want, region)) {
        n = r.simple(kr);
        return 0;
      }
      const auto [lo, hi, off, prot, shared, file, maximum] = region;
      if (recurse) {
        SubmapInfo info{};
        info.protection = prot;
        info.maximum = maximum;
        info.inheritance = shared ? 0 : 1;
        info.offset = off;
        info.refs = 1;
        info.external = file;
        if (shared && file) {
          info.object_id = memobj::shared_entry_id(lo, off);
          info.object_id_full = info.object_id;
        }
        info.share_mode = shared ? 4 : file ? 1 : 2;
        uint32_t words = cnt >= 19 ? 19 : cnt >= 17 ? 17 : cnt >= 16 ? 16 : 12;
        ReplySpec reply;
        reply.u64(lo);
        reply.u64(hi - lo);
        reply.u32(0);  // flat guest map
        reply.u32(words);
        if (words == 12) {
          reply.append(&info, offsetof(SubmapInfo, resident));
          reply.append(&info.refs, offsetof(SubmapInfo, reusable) - offsetof(SubmapInfo, refs));
        } else {
          reply.append(&info, words * 4);
        }
        n = r.spec(reply);
        return 0;
      }
      ReplySpec sp;
      sp.ports.push_back(0);  // object_name: always null
      sp.u64(lo);
      sp.u64(hi - lo);
      // vm_region_basic_info_64 (packed, 36 bytes): protection, max_protection, inheritance,
      // shared, reserved, offset, behavior, user_wired_count. Flavor 10 is the 32-bit form.
      uint32_t words = flavor == 9 ? 9 : 8;
      if (cnt < words) words = cnt;
      uint8_t info[36] = {};
      int32_t v32[5] = {prot, maximum, 1 /*VM_INHERIT_COPY*/, shared, 0};
      memcpy(info, v32, 20);
      if (flavor == 9) memcpy(info + 20, &off, 8);
      else { uint32_t o32 = static_cast<uint32_t>(off); memcpy(info + 20, &o32, 4); }
      sp.u32(words);
      sp.append(info, words * 4);
      n = r.spec(sp);
      return 0;
    }
    case gen::MIG_vm_copy:
    case gen::MIG_mach_vm_copy: {
      // (source_address, size, dest_address), in the caller's own address space
      if ((rq.bits & MACH_MSGH_BITS_COMPLEX) || rq.size != 56) { n = r.simple(-304); return 0; }
      if (kind != Kobj::kTask) { n = r.simple(KERN_INVALID_ARGUMENT); return 0; }
      uint64_t src = arg<uint64_t>(rq, 0), size = arg<uint64_t>(rq, 8), dst = arg<uint64_t>(rq, 16);
      if (static_cast<int>(rq.kobj_data) != ipc::current_task() || !vm::range_in_guest(src, size) ||
          !vm::range_in_guest(dst, size)) {
        ILOG(kMissing, "mach_vm_copy task %llu %#llx+%#llx -> %#llx: not this task's memory",
             (unsigned long long)rq.kobj_data, (unsigned long long)src, (unsigned long long)size,
             (unsigned long long)dst);
        n = r.simple(1);  // KERN_INVALID_ADDRESS
        return 0;
      }
      int kr = memobj::vm_copy(src, size, dst);
      n = r.simple(kr);
      return 0;
    }
    case gen::MIG_mach_port_peek: {
      if (kind != Kobj::kTask || rq.kobj_data != static_cast<uint64_t>(ipc::current_task()) ||
          rq.size != 48 || (rq.bits & MACH_MSGH_BITS_COMPLEX)) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      ipc::PeekInfo info{};
      static_assert(sizeof(info) == 16 + 68);
      int kr = ipc::port_peek(arg<uint32_t>(rq, 0), arg<uint32_t>(rq, 4),
                              arg<uint32_t>(rq, 8), arg<uint32_t>(rq, 12), info);
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, &info, 16 + info.count);
      return 0;
    }
    case gen::MIG_mach_port_get_refs: {
      if (kind != Kobj::kTask) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint32_t refs = 0;
      int kr = ipc::port_get_refs(static_cast<int>(rq.kobj_data), arg<uint32_t>(rq, 0),
                                  arg<uint32_t>(rq, 4), &refs);
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, &refs, sizeof refs);
      return 0;
    }
    case gen::MIG_mach_port_extract_right: {
      // (name, msgt_name) -> the right, taken from the caller's space as a message would
      // (MOVE_RECEIVE, MAKE_SEND, COPY_SEND, ...) and handed back in the reply.
      uint32_t name = arg<uint32_t>(rq, 0), disp = arg<uint32_t>(rq, 4);
      if (static_cast<int>(rq.kobj_data) != ipc::current_task()) { n = r.simple(KERN_INVALID_ARGUMENT); return 0; }
      n = r.ports(&name, &disp, 1);
      return 0;
    }
    case gen::MIG_vm_read_overwrite:
    case gen::MIG_mach_vm_read_overwrite:
    case gen::MIG_mach_vm_read:
      n = read_memory(kind, rq, r, storage, out, cap);
      return 0;
    case gen::MIG_mach_port_get_context_from_user: {
      // (name) -> context (this task's own ports)
      uint64_t ctx = 0;
      int kr = ipc::port_get_context(arg<uint32_t>(rq, 0), &ctx);
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, &ctx, 8);
      return 0;
    }
    case gen::MIG_mach_port_set_context: {
      // (name: u32, context: u64 at offset 4 after NDR)
      n = r.simple(ipc::port_set_context(arg<uint32_t>(rq, 0), arg<uint64_t>(rq, 4)));
      return 0;
    }
    case gen::MIG_host_request_notification:  // calendar changes: never sent here
      n = r.simple(KERN_SUCCESS);
      return 0;
    // A garbage collector stopping the world (Boehm GC in Unity's IL2CPP): the thread is the
    // one the message was sent to, named by the port in the sender's space (this process's).
    case gen::MIG_thread_info: {
      if (kind != Kobj::kThread || (rq.bits & MACH_MSGH_BITS_COMPLEX) || rq.size != 40) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint32_t reply[11] = {};
      reply[0] = arg<uint32_t>(rq, 4);
      int kr = thread_info_port(rq.kobj_data, arg<uint32_t>(rq, 0), reply + 1, reply);
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, reply, 4 * (1 + reply[0]));
      return 0;
    }
    case gen::MIG_thread_suspend:
      n = r.simple(kind == Kobj::kThread ? thread_suspend_port(rq.kobj_data) : KERN_INVALID_ARGUMENT);
      return 0;
    case gen::MIG_thread_resume:
      n = r.simple(kind == Kobj::kThread ? thread_resume_port(rq.kobj_data) : KERN_INVALID_ARGUMENT);
      return 0;
    case gen::MIG_thread_get_state_to_user: {
      // (flavor, old_stateCnt) -> old_stateCnt, old_state[old_stateCnt]
      uint32_t flavor = arg<uint32_t>(rq, 0), count = arg<uint32_t>(rq, 4);
      uint32_t reply[1 + 70] = {};
      if (count > 70) count = 70;
      int kr = kind == Kobj::kThread ? thread_get_state_port(rq.kobj_data, flavor, reply + 1, &count)
                                     : KERN_INVALID_ARGUMENT;
      reply[0] = count;
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, reply, 4 * (1 + count));
      return 0;
    }
    case gen::MIG_thread_set_policy:
    case gen::MIG_thread_policy:
    case gen::MIG_thread_policy_set:
    case gen::MIG_thread_policy_get:
      n=policy_call(kind,rq,r);
      return 0;
    default:
      break;
  }
  // Attribute assertions from launchd.
  switch (rq.id) {
    case gen::MIG_mach_port_assert_attributes:  // launchd checks its service ports' attributes
      n = r.simple(KERN_SUCCESS);
      return 0;
    default:
      break;
  }
  ILOG(kMissing, "MIG %u %s on kobject %d", rq.id, routine_name(rq.id), static_cast<int>(kind));
  n = r.simple(MIG_BAD_ID);
  (void)c;
  (void)KERN_NOT_SUPPORTED;
  return 0;
}

}  // namespace idroid::mig
