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
#include "threads.h"
#include "ipc.h"
#include "proc.h"
#include "memobj.h"
#include "iokit.h"
#include "signals.h"
#include "gen/mig_names.inc"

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
      if (const uint64_t base = vm::wide_base()) add(base, base + vm::kWideSize);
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

int ncpu() { return static_cast<int>(sysconf(_SC_NPROCESSORS_CONF)); }
uint64_t memsize() {
  struct sysinfo si;
  sysinfo(&si);
  return static_cast<uint64_t>(si.totalram) * si.mem_unit;
}

// host_info / host_statistics flavors, as integer_t arrays.
uint32_t host_info(int32_t flavor, int32_t* out, uint32_t cap) {
  switch (flavor) {
    case 1: {  // HOST_BASIC_INFO
      int32_t v[12] = {ncpu(), ncpu(), static_cast<int32_t>(memsize() > 0x80000000ull ? 0x80000000u : memsize()),
                       0x0100000C, 2, 0, ncpu(), ncpu(), ncpu(), ncpu(), 0, 0};
      uint64_t mm = memsize();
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


}  // namespace

void parse(Request& rq) {
  const uint8_t* p = rq.body;
  if (rq.bits & MACH_MSGH_BITS_COMPLEX) {
    uint32_t count;
    memcpy(&count, p, 4);
    p += 4;
    for (uint32_t i = 0; i < count && i < 64; ++i) {
      uint8_t type = p[11];
      if (type == 0 /*port*/) {
        if (rq.nports < 8) memcpy(&rq.ports[rq.nports++], p, 4);
        p += 12;
      } else {
        p += 16;  // OOL, OOL ports, guarded port
      }
    }
  }
  rq.data = p + 8;  // NDR record
}

Kobj kobject(uint32_t name) { return ipc::kobject_of(name); }

uint64_t serve(trap::Ctx& c, Kobj kind, const Request& rq, uint8_t* out, uint32_t cap,
               uint32_t* out_size, uint64_t& interest) {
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
    case gen::MIG_host_get_clock_service: {
      uint32_t name = ipc::kClockName, disp = MACH_MSG_TYPE_COPY_SEND;
      n = r.ports(&name, &disp, 1);
      return 0;
    }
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
      uint32_t key = arg<uint32_t>(rq, 0), command = arg<uint32_t>(rq, 4), in_count = arg<uint32_t>(rq, 8);
      uint32_t out_cap = in_count <= 4096 ? arg<uint32_t>(rq, 12 + ((in_count + 3) & ~3u)) : 0;
      if (key != 3 || (command != 3 && command != 4) || out_cap < 4) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint32_t val = command == 3 ? static_cast<uint32_t>(rq.kobj_data) : 1u;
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
    case gen::MIG_mach_vm_deferred_reclamation_buffer_resize:
    case gen::MIG_mach_vm_deferred_reclamation_buffer_query: {
      constexpr int create = gen::MIG_mach_vm_deferred_reclamation_buffer_allocate;
      constexpr int query = gen::MIG_mach_vm_deferred_reclamation_buffer_query;
      if (!loader::macos_profile() || (!reclaim::available(trap::has_terminal()) && !reclaim::active())) {
        n = r.simple(MIG_BAD_ID);
        return 0;
      }
      if (kind != Kobj::kTask || rq.kobj_data != static_cast<uint64_t>(ipc::current_task()) ||
          (rq.bits & MACH_MSGH_BITS_COMPLEX) ||
          rq.size != (rq.id == create ? 40u : rq.id == query ? 24u : 36u)) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint64_t result[2]{};
      if (reclaim::desktop() && rq.id==create)
        ILOG(kLoad,"macOS deferred register task=%d terminal=%d capacity=%u",
             ipc::current_task(),int(trap::has_terminal()),arg<uint32_t>(rq,0));
      int kr = 0;
      if (rq.id == create) {
        kr = reclaim::allocate(arg<uint32_t>(rq, 0), arg<uint32_t>(rq, 4), result[0]);
        result[1] = commpage::frequency();  // one guest second
        ILOG(kLoad, "macOS PTY reclaim allocate capacity %u max %u kr %d",
             arg<uint32_t>(rq, 0), arg<uint32_t>(rq, 4), kr);
      } else if (rq.id == query) {
        reclaim::Guard guard;
        result[0] = reclaim::state.address;
        result[1] = reclaim::state.size;
      } else {
        kr = reclaim::flush(arg<uint32_t>(rq, 0),
             rq.id == gen::MIG_mach_vm_deferred_reclamation_buffer_resize, result[0], &result[1]);
        if (reclaim::desktop())
          ILOG(kLoad, "macOS deferred flush task=%d terminal=%d bytes=%llu kr=%d",
               ipc::current_task(),int(trap::has_terminal()),(unsigned long long)result[0],kr);
        else ILOG(kLoad, "macOS PTY reclaim flush count %u bytes %llu kr %d",
             arg<uint32_t>(rq, 0), (unsigned long long)result[0], kr);
      }
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, result, sizeof result);  // bytes plus cumulative background bytes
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
    case gen::MIG_task_get_exception_ports_from_user:
    case gen::MIG_task_set_exception_ports:
    case gen::MIG_task_swap_exception_ports: {
      const bool update=rq.id!=gen::MIG_task_get_exception_ports_from_user;
      const bool query=rq.id!=gen::MIG_task_set_exception_ports;
      const bool complex=(rq.bits & MACH_MSGH_BITS_COMPLEX)!=0;
      // task.defs: one COPY_SEND port, NDR and three words for both
      // setters. A getter has only NDR and the requested mask.
      if (kind!=Kobj::kTask || complex!=update || rq.size!=(update ? 60u : 36u) ||
          (update && (rq.nports!=1 || rq.data!=rq.body+24 || rq.body[14]!=MACH_MSG_TYPE_COPY_SEND))) {
        n=r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint32_t names[32]{}, result[1+3*32]{};
      const auto mask=arg<uint32_t>(rq,0);
      const int kr=ipc::task_exception_ports(static_cast<int>(rq.kobj_data),rq.remote,
          mask,update,update ? rq.ports[0] : 0,update ? arg<uint32_t>(rq,4) : 0,
          update ? arg<uint32_t>(rq,8) : 0,query ? names : nullptr,query ? result : nullptr);
#if defined(__OHOS__) && !defined(NDEBUG)
      if (getenv("MINE_TEST_PORT_LIFECYCLE")) {
        static std::atomic<unsigned> reports{};
        if (reports.fetch_add(1,std::memory_order_relaxed)<12)
          ILOG(kLoad,"macOS task exceptions pid=%d op=%u mask=%u active=%u status=%d",
               proc::self_pid(),rq.id,mask,result[0],kr);
      }
#endif
      if (kr || !query) n=r.simple(kr);
      else {
        uint32_t disp[32];
        for (auto& d:disp) d=MACH_MSG_TYPE_MOVE_SEND;
        n=r.ports(names,disp,32,result,4+12*result[0]);
      }
      return 0;
    }
    case gen::MIG_host_get_exception_ports:
    case gen::MIG_thread_get_exception_ports_from_user: {
      // No handlers: 32 null port descriptors, then NDR, masksCnt 0 (the other arrays
      // share that count and take no space).
      uint32_t names[32] = {}, disp[32];
      for (auto& x : disp) x = MACH_MSG_TYPE_MOVE_SEND;
      uint32_t zero = 0;
      n = r.ports(names, disp, 32, &zero, 4);
      return 0;
    }
    case gen::MIG_host_set_special_port_from_user:
      // (which, port descriptor)
      n = r.simple(ipc::host_special_set(arg<int32_t>(rq, 0), rq.nports ? rq.ports[0] : 0));
      return 0;
    case gen::MIG_host_set_exception_ports:
    case gen::MIG_thread_set_exception_ports:
      // Exceptions become signals here (no exception messages are sent): accepted.
      n = r.simple(KERN_SUCCESS);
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
    case gen::MIG__mach_make_memory_entry:
    case gen::MIG_mach_make_memory_entry_64: {
      // [parent port] size, offset, permission -> object_handle, size
      uint64_t size = arg<uint64_t>(rq, 0), offset = arg<uint64_t>(rq, 8);
      uint32_t perm = arg<uint32_t>(rq, 16), name = 0;
      int kr = memobj::make_entry(&size, offset, perm, rq.nports ? rq.ports[0] : 0, &name);
      if (kr) {
        n = r.simple(kr);
      } else {
        uint32_t disp = MACH_MSG_TYPE_MOVE_SEND;
        n = r.ports(&name, &disp, 1, &size, 8);
      }
      return 0;
    }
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
    case gen::MIG_mach_vm_map: {
      // [object port] address, size, mask, flags, offset, copy, cur, max, inheritance
      uint64_t addr = arg<uint64_t>(rq, 0);
      uint64_t size = arg<uint64_t>(rq, 8), mask = arg<uint64_t>(rq, 16);
      uint32_t flags = arg<uint32_t>(rq, 24);
      int32_t cur = arg<int32_t>(rq, 40);
      if (kind != Kobj::kTask) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      if (static_cast<int>(rq.kobj_data) != ipc::current_task()) {
        int kr = KERN_NOT_SUPPORTED;
        const int32_t max_prot = arg<int32_t>(rq, 44);
        if (rq.nports == 1 && rq.ports[0] && flags == 1 &&
            !(max_prot & ~3) && cur > 0 && !(cur & ~max_prot)) {
          kr = ipc::task_map_memory_entry(rq.remote, rq.ports[0], &addr, size, mask,
                                          arg<uint64_t>(rq, 28), arg<int32_t>(rq, 36) != 0, cur, max_prot);
        }
        ILOG(kVm, "mach_vm_map task %llu: kr %d, address %#llx", (unsigned long long)rq.kobj_data,
             kr, (unsigned long long)addr);
        n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, &addr, 8);
        return 0;
      }
      if (rq.nports && rq.ports[0]) {
        uint64_t idx = 0;
        if (ipc::kobject_of(rq.ports[0], &idx) != Kobj::kMemEntry) {
          ILOG(kMissing, "mach_vm_map of object %#x (not a memory entry)", rq.ports[0]);
          n = r.simple(KERN_INVALID_ARGUMENT);
          return 0;
        }
        int kr = memobj::map_entry(idx, &addr, size, mask, flags, arg<uint64_t>(rq, 28),
                                   arg<int32_t>(rq, 36) != 0, cur, arg<int32_t>(rq,44));
        n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, &addr, 8);
        return 0;
      }
      int kr = vm::map_anon(&addr, size, mask, flags, cur & 7);
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, &addr, 8);
      return 0;
    }
    case gen::MIG_mach_vm_remap: {
      // [src_task port] target_address, size, mask, flags, src_address, copy, inheritance
      // -> target_address, cur_protection, max_protection
      uint64_t addr = arg<uint64_t>(rq, 0), size = arg<uint64_t>(rq, 8), mask = arg<uint64_t>(rq, 16);
      uint32_t flags = arg<uint32_t>(rq, 24);
      uint64_t src = arg<uint64_t>(rq, 28);
      bool copy = arg<int32_t>(rq, 36) != 0;
      int cur = 0, max = 0;
      int kr = memobj::remap(&addr, size, mask, flags, src, copy, &cur, &max);
      if (kr) {
        n = r.simple(kr);
      } else {
        uint8_t out8[16];
        memcpy(out8, &addr, 8);
        memcpy(out8 + 8, &cur, 4);
        memcpy(out8 + 12, &max, 4);
        n = r.simple(KERN_SUCCESS, out8, 16);
      }
      return 0;
    }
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
    case gen::MIG_mach_vm_copy: {
      // (source_address, size, dest_address), in the caller's own address space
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
    case 3209: { // mach_port_peek (mach_port.defs)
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
    case gen::MIG_mach_vm_read: {
      // (address, size) -> data (out-of-line copy), dataCnt; the target task's memory
      uint64_t addr = arg<uint64_t>(rq, 0), size = arg<uint64_t>(rq, 8);
      int32_t hp = proc::host_pid_of(ipc::pid_of_task(static_cast<int>(rq.kobj_data)));
      if (hp < 0 || !size || size > (64u << 20)) { n = r.simple(KERN_INVALID_ARGUMENT); return 0; }
      static thread_local std::vector<uint8_t> buf;
#if defined(__OHOS__)
      if (hp != getpid()) { n = r.simple(KERN_NOT_SUPPORTED); return 0; }
      buf.assign(size, 0);
      if (copy_local(buf.data(), reinterpret_cast<const void*>(addr), size) != static_cast<ssize_t>(size)) {
#else
      buf.assign(size, 0);
      struct iovec l{buf.data(), size}, rm{reinterpret_cast<void*>(addr), size};
      if (process_vm_readv(hp, &l, 1, &rm, 1, 0) != static_cast<ssize_t>(size)) {
#endif
        n = r.simple(1);  // KERN_INVALID_ADDRESS
        return 0;
      }
      ReplySpec sp;
      sp.has_ool = true;
      sp.ool = buf.data();
      sp.ool_len = static_cast<uint32_t>(size);
      uint32_t cnt = static_cast<uint32_t>(size);
      sp.payload.assign(reinterpret_cast<uint8_t*>(&cnt), reinterpret_cast<uint8_t*>(&cnt) + 4);
      n = r.spec(sp);
      return 0;
    }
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
    case gen::MIG_clock_get_time: {
      struct timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      uint32_t v[2] = {static_cast<uint32_t>(ts.tv_sec), static_cast<uint32_t>(ts.tv_nsec)};
      n = r.simple(KERN_SUCCESS, v, 8);
      return 0;
    }
    // A garbage collector stopping the world (Boehm GC in Unity's IL2CPP): the thread is the
    // one the message was sent to, named by the port in the sender's space (this process's).
    case gen::MIG_thread_info: {
      if (kind != Kobj::kThread || (rq.bits & MACH_MSGH_BITS_COMPLEX) || rq.size != 40) {
        n = r.simple(KERN_INVALID_ARGUMENT);
        return 0;
      }
      uint32_t reply[11] = {};
      reply[0] = arg<uint32_t>(rq, 4);
      int kr = thread_info_port(rq.remote, arg<uint32_t>(rq, 0), reply + 1, reply);
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, reply, 4 * (1 + reply[0]));
      return 0;
    }
    case gen::MIG_thread_suspend:
      n = r.simple(thread_suspend_port(rq.remote));
      return 0;
    case gen::MIG_thread_resume:
      n = r.simple(thread_resume_port(rq.remote));
      return 0;
    case gen::MIG_thread_get_state_to_user: {
      // (flavor, old_stateCnt) -> old_stateCnt, old_state[old_stateCnt]
      uint32_t flavor = arg<uint32_t>(rq, 0), count = arg<uint32_t>(rq, 4);
      uint32_t reply[1 + 70] = {};
      if (count > 70) count = 70;
      int kr = thread_get_state_port(rq.remote, flavor, reply + 1, &count);
      reply[0] = count;
      n = kr ? r.simple(kr) : r.simple(KERN_SUCCESS, reply, 4 * (1 + count));
      return 0;
    }
    case gen::MIG_thread_policy_get: {
      // (flavor, count, get_default) -> policy_info[count], get_default. Policies set
      // are not kept (thread_policy_set is a hint here), so every thread is a timeshare
      // thread with nothing set. get_default comes back true where XNU sets it: for a
      // policy the thread does not have (CoreAudio reads "this is a real-time thread"
      // from THREAD_EXTENDED_POLICY coming back as a default).
      uint32_t flavor = arg<uint32_t>(rq, 0), want = arg<uint32_t>(rq, 4), get_default = arg<uint32_t>(rq, 8);
      uint32_t info[5] = {};
      uint32_t cnt;
      switch (flavor) {
        case 1: cnt = 1; info[0] = 1; break;  // THREAD_EXTENDED_POLICY: timeshare
        case 2: case 10:  // THREAD_TIME_CONSTRAINT(_WITH_PRIORITY)_POLICY: not real-time, the defaults
          cnt = flavor == 2 ? 4 : 5;
          get_default = 1;
          info[1] = 120000;  // half a quantum (10 ms) of computation, in timebase units
          info[2] = 240000;
          info[3] = 1;  // preemptible
          info[4] = 97;  // BASEPRI_RTQUEUES
          break;
        case 3: case 4: case 5: case 7: case 8: cnt = 1; break;  // PRECEDENCE, AFFINITY, BACKGROUND, LATENCY_QOS, THROUGHPUT_QOS
        case 9: cnt = 2; break;  // THREAD_QOS_POLICY: unspecified
        default: cnt = 0; break;
      }
      if (!cnt || (want < cnt && flavor != 1)) {
        n = r.simple(4 /*KERN_INVALID_ARGUMENT*/);
        return 0;
      }
      if (want < cnt) cnt = want;
      uint32_t reply[7] = {cnt};
      memcpy(reply + 1, info, 4 * cnt);
      reply[1 + cnt] = get_default;
      n = r.simple(KERN_SUCCESS, reply, 4 * (cnt + 2));
      return 0;
    }
    default:
      break;
  }
  // Routines that only need success: set-calls and policy hints.
  switch (rq.id) {
    case gen::MIG_mach_port_assert_attributes:  // launchd checks its service ports' attributes
    case gen::MIG_thread_policy_set:
    case gen::MIG_thread_policy:
    case gen::MIG_mach_port_set_attributes:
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
