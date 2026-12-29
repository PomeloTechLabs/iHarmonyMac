// SPDX-License-Identifier: GPL-3.0-or-later

// sysctl: the values an iPhone 14 (iPhone14,7, D27AP, A15) on iOS 27.2.1 (24B156) reports,
// with host counts for CPUs and memory.
#include <sys/random.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <cstdlib>
#include <sys/sysinfo.h>
#include <cerrno>
#include <unistd.h>

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "commpage.h"
#include "cpu_topo.h"
#include "ipc.h"
#include "mac_hardware.h"
#include "mac_host_memory.h"
#include "host_memory.h"
#include "vm.h"
#include "system_jobs.h"
#include "mac_reclaim.h"
#include "darwin.h"
#include "loader.h"
#include "log.h"
#include "path.h"
#include "mac_text.h"
#include "mac_dock.h"
#include "proc.h"
namespace idroid { extern char g_exe_path[1024]; }
#include "../sdk/include/mine/kinfo_abi.h"
#include "threads.h"
#include "trap.h"

namespace idroid::trap {
Sys resolve4(const uint64_t* a);
Sys resolve_desktop(const uint64_t* a);
Sys net_publish_resolver(const uint64_t* a);
Sys route_iflist(int family, int index, const uint64_t* args, bool extended);
Sys route_dump(int af, int op, int flags_arg, const uint64_t* args);
Sys interface_mib(const int* name, unsigned n, const uint64_t* args);
namespace {
constexpr char kInterfaceCountName[]="net.link.generic.system.ifcount";
constexpr int kInterfaceCountOid[]={4,18,0,1,1};

namespace d = idroid::darwin;

enum class T { kStr, kI32, kI64, kOpaque };

struct Value {
  T type;
  const char* s = nullptr;
  int64_t i = 0;
  const void* p = nullptr;
  size_t len = 0;
};

using Getter = Value (*)();

struct Entry {
  const char* name;
  int oid[4];  // CTL_* numbers for the classic MIBs; {0} -> synthetic OID from the index
  Getter get;
};

int ncpu() { return cpu_topo::count(); }
bool two_levels() { return loader::macos_profile() && cpu_topo::info().heterogeneous; }
int performance_cpus() { return two_levels() ? cpu_topo::info().p_cpus : ncpu(); }
int64_t memsize() {
  return static_cast<int64_t>(host_memory_stats::capacity().visible());
}

Value str(const char* s) { return {T::kStr, s}; }
Value i32(int64_t v) { return {T::kI32, nullptr, v}; }
Value i64(int64_t v) { return {T::kI64, nullptr, v}; }

struct timeval32x { int64_t sec; int32_t usec; int32_t pad; };
timeval32x g_boottime;
char g_boot_session[37];
char g_boot_volume[37];
const timeval32x kZeroTimeval{};

const Entry kEntries[] = {
    {"kern.ostype", {1, 1}, [] { return str("Darwin"); }},
    {"kern.osrelease", {1, 2}, [] { return str("27.2.0"); }},
    {"kern.osrevision", {1, 3}, [] { return i32(199506); }},
    {"kern.version", {1, 4}, [] { return str("Darwin Kernel Version 27.2.0: Tue Oct 13 21:26:30 PDT 2026; root:xnu-13432.42.3~28/RELEASE_ARM64_T8110"); }},
    {"kern.maxvnodes", {1, 5}, [] { return i32(150000); }},
    {"kern.maxproc", {1, 6}, [] { return i32(2000); }},
    {"kern.maxfiles", {1, 7}, [] { return i32(150000); }},
    {"kern.argmax", {1, 8}, [] { return i32(1048576); }},
    {"kern.securelevel", {1, 9}, [] { return i32(0); }},
    // XNU KERN_HOSTID is a legacy integer, zero until a host id is assigned.
    {"kern.hostid", {1, 11}, [] { return i32(0); }},
    {"kern.hostname", {1, 10}, [] { return str(loader::macos_profile() ? mine::hardware::profile.hostname.c_str() : "iPhone"); }},
    {"kern.boottime", {1, 21}, [] { return Value{T::kOpaque, nullptr, 0, &g_boottime, 16}; }},
    {"kern.waketime", {0}, [] { return Value{T::kOpaque, nullptr, 0, &kZeroTimeval, 16}; }},
    {"kern.maxfilesperproc", {1, 29}, [] { return i32(10240); }},
    {"kern.maxprocperuid", {1, 30}, [] { return i32(1000); }},
    {"kern.usrstack64", {1, 59}, [] { return i64(0x170000000); }},
    {"kern.osversion", {1, 65}, [] { return str(loader::macos_profile() ? "26B131" : "24B156"); }},
    {"kern.osproductversion", {0}, [] { return str("27.2.1"); }},
    {"kern.osproductversioncompat", {0}, [] { return str("27.2.1"); }},
    {"kern.osreleasetype", {0}, [] { return str("User"); }},
    {"kern.secure_kernel", {0}, [] { return i32(1); }},
    {"kern.hv_vmm_present", {0}, [] { return i32(0); }},
    {"kern.willshutdown", {0}, [] { return i32(0); }},
    {"kern.development", {0}, [] { return i32(0); }},
    {"kern.num_tasks", {0}, [] { return i32(4096); }},
    {"kern.num_threads", {0}, [] { return i32(20480); }},
    {"kern.uuid", {0}, [] { return str("2E2AB47B-9C29-3D5B-9F11-2F6E6C2C1A27"); }},
    {"kern.bootuuid", {0}, [] { return str(g_boot_volume); }},
    {"kern.bootsessionuuid", {0}, [] { return str(loader::macos_profile() ? g_boot_session : "6F1B2B7C-34A4-4E0C-9B0A-1D4D8E2A9C10"); }},
    {"kern.osvariant_status", {0}, [] { return i64(0); }},
    {"kern.dyld_system_flags", {0}, [] { return i64(0); }},
    {"kern.monotonicclock", {0}, [] { return i32(1); }},
    // The RTC's clock, as CoreTime reads it: microseconds, and its resolution.
    {"kern.monotonicclock_usecs", {0}, [] {
       struct timespec ts;
       clock_gettime(CLOCK_REALTIME, &ts);
       return i64(int64_t{ts.tv_sec} * 1000000 + ts.tv_nsec / 1000);
     }},
    {"kern.monotonicclock_rate_usecs", {0}, [] { return i32(1); }},
    {"kern.tcsm_available", {0}, [] { return i32(0); }},
    {"kern.exclaves_status", {0}, [] { return i32(0xFF); }},  // EXCLAVES_STATUS_NOT_SUPPORTED
    {"kern.exclaves_relaxed_requirements", {0}, [] { return i32(1); }},
    {"kern.initproc_spawned", {0}, [] { return i32(1); }},
    {"kern.minimalboot", {0}, [] { return i32(0); }},
    {"kern.bootargs", {0}, [] { return str(""); }},
    {"kern.osbuildconfig", {0}, [] { return str("user"); }},
    {"kern.dyld_flags", {0}, [] { return i64(0); }},
    {"hw.osenvironment", {0}, [] { return str(""); }},
    {"hw.target", {0}, [] { return str(loader::macos_profile() ? "VMA2MACOSAP" : "D27AP"); }},
    {"hw.jetsam_properties_product_type", {0}, [] { return str("D27"); }},
    {"hw.ephemeral_storage", {0}, [] { return i32(0); }},
    {"hw.features.allows_security_research", {0}, [] { return i32(0); }},
    {"security.mac.lockdown_mode_state", {0}, [] { return i32(0); }},
    {"security.mac.lockdown_mode_state_public", {0}, [] { return i32(0); }},
    {"kern.prng.user_reseed_count", {0}, [] { return i64(0); }},
    {"vm.ecc.enabled", {0}, [] { return i32(0); }},
    {"kern.bootobjectspath", {0}, [] { return str(""); }},
    {"kern.memorystatus_level", {0}, [] {
      return i32(loader::macos_profile() ? ipc::memory_available_percent() : 80);
    }},
    {"hw.machine", {6, 1}, [] { return str(loader::macos_profile() ? "arm64" : "iPhone14,7"); }},
    {"hw.model", {6, 2}, [] { return str(loader::macos_profile() ? "VirtualMac2,1" : "D27AP"); }},
    {"hw.ncpu", {6, 3}, [] { return i32(ncpu()); }},
    {"hw.byteorder", {6, 4}, [] { return i32(1234); }},
    {"hw.physmem", {6, 5}, [] { return i32(memsize() > 0x7fffffff ? 0x7fffffff : memsize()); }},
    {"hw.usermem", {6, 6}, [] { return i32(memsize() > 0x7fffffff ? 0x7fffffff : memsize()); }},
    {"hw.pagesize", {6, 7}, [] { return i64(16384); }},
    {"hw.memsize", {6, 24}, [] { return i64(memsize()); }},
    {"hw.availcpu", {6, 25}, [] { return i32(ncpu()); }},
    {"hw.activecpu", {0}, [] { return i32(ncpu()); }},
    {"hw.physicalcpu", {0}, [] { return i32(ncpu()); }},
    {"hw.physicalcpu_max", {0}, [] { return i32(ncpu()); }},
    {"hw.logicalcpu", {0}, [] { return i32(ncpu()); }},
    {"hw.logicalcpu_max", {0}, [] { return i32(ncpu()); }},
    {"hw.cputype", {0}, [] { return i32(0x0100000C); }},
    {"hw.cpusubtype", {0}, [] { return i32(2); }},
    {"hw.cpu64bit_capable", {0}, [] { return i32(1); }},
    {"hw.cpufamily", {0}, [] { return i32(static_cast<int32_t>(0xda33d83du)); }},
    {"hw.cpusubfamily", {0}, [] { return i32(2); }},
    {"hw.cachelinesize", {0}, [] { return i64(128); }},
    {"hw.l1icachesize", {0}, [] { return i64(131072); }},
    {"hw.l1dcachesize", {0}, [] { return i64(65536); }},
    {"hw.l2cachesize", {0}, [] { return i64(4194304); }},
    {"hw.tbfrequency", {0}, [] { return i64(static_cast<int64_t>(commpage::frequency())); }},
    {"hw.pagesize32", {0}, [] { return i64(16384); }},
    {"hw.targettype", {0}, [] { return str(loader::macos_profile() ? "VMA2MACOS" : "D27"); }},
    {"hw.product", {0}, [] { return str(loader::macos_profile() ? "VirtualMac2,1" : "iPhone14,7"); }},
    {"hw.nperflevels", {0}, [] { return i32(two_levels() ? 2 : 1); }},
    {"hw.perflevel0.physicalcpu", {0}, [] { return i32(performance_cpus()); }},
    {"hw.perflevel0.logicalcpu", {0}, [] { return i32(performance_cpus()); }},
    {"hw.perflevel0.physicalcpu_max", {0}, [] { return i32(performance_cpus()); }},
    {"hw.perflevel0.logicalcpu_max", {0}, [] { return i32(performance_cpus()); }},
    {"hw.optional.arm64", {0}, [] { return i32(1); }},
    {"hw.optional.neon", {0}, [] { return i32(1); }},
    {"hw.optional.floatingpoint", {0}, [] { return i32(1); }},
    {"hw.optional.armv8_crc32", {0}, [] { return i32(1); }},
    {"hw.optional.arm.FEAT_LSE", {0}, [] { return i32(1); }},
    {"hw.optional.arm.FEAT_SME", {0}, [] { return i32(0); }},
    {"hw.optional.arm.FEAT_SME2", {0}, [] { return i32(0); }},
    {"hw.optional.arm.FEAT_PAuth", {0}, [] { return i32(1); }},
    {"hw.optional.amx_version", {0}, [] { return i32(0); }},
    {"vm.memory_pressure", {0}, [] {
      return i32(loader::macos_profile() && ipc::memory_pressure_level() != pressure::normal);
    }},
    {"vm.page_free_count", {0}, [] {
      return i32(loader::macos_profile() ? host_memory_stats::free_pages() : 100000);
    }},
    {"vm.vm_page_free_target", {0}, [] { return i32(4000); }},
    {"vm.shared_region_pager_reclaimed", {0}, [] { return i32(0); }},
    {"vm.malloc_ranges", {0}, [] { return str("0x400000000:0x500000000 0x780000000:0xfc0000000"); }},
    {"machdep.wake_abstime", {0}, [] { return i64(0); }},
    {"machdep.wake_conttime", {0}, [] { return i64(0); }},
    {"security.mac.amfi.developer_mode_status", {0}, [] { return i32(1); }},
    {"security.mac.sandbox.sentinel", {0}, [] { return str(".sb-00000000"); }},
    {"kern.wq_max_threads", {0}, [] { return i32(threads::kWorkqueueMaxThreads); }},
    // macOS identification only. Do not change the numeric CPU dispatch ABI.
    {"machdep.cpu.brand_string", {0}, [] { return str(mine::hardware::profile.chip.c_str()); }},
    {"hw.productname", {0}, [] { return str(mine::hardware::profile.product.c_str()); }},
    {"hw.socname", {0}, [] { return str(mine::hardware::profile.chip.c_str()); }},
    {"hw.gpuname", {0}, [] { return str(mine::hardware::profile.gpu.c_str()); }},
    // Advertise the same reclamation support as the VM registration RPC.
    {"vm.reclaim.enabled", {0}, [] { return i32(reclaim::available(has_terminal()) ? 1 : 0); }},
    {"vfs.generic.vfsidlist", {0}, [] { return Value{T::kOpaque}; }},
    {"kern.memorystatus_vm_pressure_level", {0}, [] { return i32(ipc::memory_pressure_level()); }},
    {"vm.swapusage", {2, 5}, [] { return Value{T::kOpaque}; }},
    // Append so existing synthetic OIDs are stable between boots.
    {"hw.perflevel1.physicalcpu", {0}, [] { return i32(cpu_topo::info().e_cpus); }},
    {"hw.perflevel1.logicalcpu", {0}, [] { return i32(cpu_topo::info().e_cpus); }},
    {"hw.perflevel1.physicalcpu_max", {0}, [] { return i32(cpu_topo::info().e_cpus); }},
    {"hw.perflevel1.logicalcpu_max", {0}, [] { return i32(cpu_topo::info().e_cpus); }},
};
constexpr int kCount = sizeof kEntries / sizeof kEntries[0];
constexpr int kSingleLevelCount=kCount-4;
constexpr int kCommonCount=kSingleLevelCount-8;
constexpr int kSyntheticBase = 0x1000;  // OIDs {kSyntheticBase + index}

int visible_count() {
  if (!loader::macos_profile()) return kCommonCount;
  return two_levels() ? kCount : kSingleLevelCount;
}

const Entry* by_name(const char* n, size_t len) {
  if (!loader::macos_profile() && len == 13 && !memcmp(n, "kern.bootuuid", len)) return nullptr;
  const int limit=visible_count();
  for (int i=0;i<limit;++i) {
    const auto& e=kEntries[i];
    if (strlen(e.name) == len && memcmp(e.name, n, len) == 0) return &e;
  }
  return nullptr;
}

const Entry* by_oid(const int* oid, unsigned n) {
  const int limit=visible_count();
  if (n == 1 && oid[0] >= kSyntheticBase && oid[0] < kSyntheticBase + limit)
    return &kEntries[oid[0] - kSyntheticBase];
  if (n != 2 || !oid[0]) return nullptr;
  for (int i = 0; i < limit; ++i)
    if (kEntries[i].oid[0] == oid[0] && kEntries[i].oid[1] == oid[1]) return &kEntries[i];
  return nullptr;
}

// Darwin CTL_SYSCTL. Names and format strings include their trailing NUL.
// A null output buffer queries the size. A short buffer reports bytes copied.
Sys oid_output(const void* src, size_t len, uint64_t oldp, uint64_t oldlenp) {
  if (!oldlenp) return Sys::fail(d::EFAULT_);
  size_t count = len;
  if (oldp) {
    size_t cap;
    memcpy(&cap, reinterpret_cast<void*>(oldlenp), sizeof cap);
    if (cap < count) count = cap;
    if (count) memcpy(reinterpret_cast<void*>(oldp), src, count);
  }
  memcpy(reinterpret_cast<void*>(oldlenp), &count, sizeof count);
  return count == len ? Sys::ok() : Sys::fail(d::ENOMEM_);
}

Sys oid_info(const Entry& entry, int operation, uint64_t out, uint64_t size) {
  if (operation == 1)
    return oid_output(entry.name, strlen(entry.name) + 1, out, size);
  // OIDFMT returns the native kind followed immediately by the format.
  uint32_t kind = 0x80000000u;  // CTLFLAG_RD
  const char* fmt;
  switch (entry.get().type) {
    case T::kStr: kind |= 3; fmt = "A"; break;
    case T::kI32:
      kind |= 2;
      fmt = !strcmp(entry.name, "hw.cpufamily") ? "IU" : "I";
      break;
    case T::kI64: kind |= 4; fmt = "Q"; break;
    case T::kOpaque:
      kind |= 5;
      fmt = !strcmp(entry.name, "vfs.generic.vfsidlist") ? "S,fsid_t" :
            !strcmp(entry.name, "vm.swapusage") ? "S,xsw_usage" : "S,timeval";
      break;
    default: return Sys::fail(d::ENOENT_);
  }
  char data[sizeof kind + sizeof "S,xsw_usage"];
  memcpy(data, &kind, sizeof kind);
  memcpy(data + sizeof kind, fmt, strlen(fmt) + 1);
  return oid_output(data, sizeof kind + strlen(fmt) + 1, out, size);
}

Sys read_value(const Entry& e, uint64_t oldp, uint64_t oldlenp) {
  Value v = e.get();
  int32_t ids[16][2];
  host_memory_stats::SwapUsage swap;
  if (v.type == T::kOpaque && !strcmp(e.name, "vm.swapusage")) {
    struct sysinfo si{};
    if (sysinfo(&si) || !host_memory_stats::swap_usage(si,
          host_memory_stats::capacity(uint64_t(si.totalram) * si.mem_unit), swap))
      return Sys::fail(d::EIO_);
    v.p = &swap;
    v.len = sizeof swap;
  } else if (v.type == T::kOpaque && !strcmp(e.name, "vfs.generic.vfsidlist")) {
    const size_t count = active_fsids(ids, sizeof ids / sizeof ids[0]);
    if (count > sizeof ids / sizeof ids[0]) return Sys::fail(d::ENOMEM_);
    v.p = ids;
    v.len = count * sizeof ids[0];
  }
  int32_t i32v = static_cast<int32_t>(v.i);
  const void* src;
  size_t len;
  switch (v.type) {
    case T::kStr: src = v.s; len = strlen(v.s) + 1; break;
    case T::kI32: src = &i32v; len = 4; break;
    case T::kI64: src = &v.i; len = 8; break;
    default: src = v.p; len = v.len; break;
  }
  if (!oldlenp) return Sys::ok();
  uint64_t cap;
  memcpy(&cap, reinterpret_cast<void*>(oldlenp), 8);
  // XNU's sysctl_io_number: a 64-bit number read into an int when it fits in one
  // (getpagesize reads hw.pagesize that way).
  if (v.type == T::kI64 && oldp && cap == 4 && v.i == static_cast<int64_t>(i32v)) {
    src = &i32v;
    len = 4;
  }
  if (oldp) {
    if (cap < len && v.type != T::kStr) return Sys::fail(d::ENOMEM_);
    size_t n = cap < len ? cap : len;
    memcpy(reinterpret_cast<void*>(oldp), src, n);
#if defined(MINE_DESKTOP_PROBE)
    if (!strcmp(e.name, "vm.memory_pressure")) proc::observe_memory(101);
    else if (!strcmp(e.name, "kern.memorystatus_vm_pressure_level")) proc::observe_memory(102);
    else if (!strcmp(e.name, "kern.memorystatus_level")) proc::observe_memory(103);
    else if (!strcmp(e.name, "vm.swapusage")) proc::observe_memory(104);
#endif
    if (cap < len) {
      memcpy(reinterpret_cast<void*>(oldlenp), &n, 8);
      return Sys::fail(d::ENOMEM_);
    }
  }
  uint64_t l = len;
  memcpy(reinterpret_cast<void*>(oldlenp), &l, 8);
  return Sys::ok();
}

// Values the guest sets for names this table does not know (hw.mempath, ...): kept so
// that a later read returns them.
struct Dyn { char name[96]; uint8_t val[256]; uint32_t len; bool set; };
constexpr int kDynBase = 0x2000;  // OIDs {kDynBase + index} for these
constexpr int kResolve4Oid = 0x1fff;  // net.idroid.resolve4 (bypassing g_dyn)
constexpr char kResolve4Name[] = "net.idroid.resolve4";
Dyn g_dyn[64];
int g_ndyn;

Dyn* dyn_find(const char* n, size_t len) {
  for (int i = 0; i < g_ndyn; ++i)
    if (strlen(g_dyn[i].name) == len && memcmp(g_dyn[i].name, n, len) == 0) return &g_dyn[i];
  return nullptr;
}

Sys dyn_read(const Dyn& dv, uint64_t oldp, uint64_t oldlenp) {
  if (!oldlenp) return Sys::ok();
  uint64_t cap;
  memcpy(&cap, reinterpret_cast<void*>(oldlenp), 8);
  if (oldp) {
    if (cap < dv.len) return Sys::fail(d::ENOMEM_);
    memcpy(reinterpret_cast<void*>(oldp), dv.val, dv.len);
  }
  uint64_t l = dv.len;
  memcpy(reinterpret_cast<void*>(oldlenp), &l, 8);
  return Sys::ok();
}

}  // namespace

// Set before the first guest fork so logd and all its clients share the boot identity.
void format_volume_uuid(char* dst, const uint8_t value[16]) {
  constexpr char hex[] = "0123456789ABCDEF";
  for (size_t i = 0; i < 16; ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10) *dst++ = '-';
    *dst++ = hex[value[i] >> 4];
    *dst++ = hex[value[i] & 15];
  }
  *dst = 0;
}

void initialize_macos_boot_identity() {
  uint8_t bytes[16];
  for (size_t done = 0; done < sizeof(bytes);) {
    ssize_t n = getrandom(bytes + done, sizeof(bytes) - done, 0);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) fatal("cannot generate macOS boot session UUID");
    done += static_cast<size_t>(n);
  }
  bytes[6] = (bytes[6] & 0x0f) | 0x40;
  bytes[8] = (bytes[8] & 0x3f) | 0x80;
  format_volume_uuid(g_boot_session, bytes);
  boot_volume_uuid(bytes);
  format_volume_uuid(g_boot_volume, bytes);
  const uint64_t boot_usec = commpage::initialize_macos_boot_clock();
  g_boottime = {static_cast<int64_t>(boot_usec / 1000000), static_cast<int32_t>(boot_usec % 1000000), 0};
  ILOG(kLoad, "macOS boot session %s", g_boot_session);
}

constexpr int kNetworkOid = 0x1ffd;
constexpr int kDesktopAppsOid = 0x1ffc;
constexpr int kDockOid = 0x1ffb;
static Sys dock_status(const uint64_t* a) {
  if (!loader::macos_profile() || strcmp(g_exe_path,"/Library/mine-desktop-backdrop") ||
      proc::cred().euid != 501) return Sys::fail(d::ENOENT_);
  if (a[2] || !a[4] || a[5] != sizeof(uint32_t)) return Sys::fail(d::EINVAL_);
  uint32_t state;
  memcpy(&state, reinterpret_cast<const void*>(a[4]), sizeof state);
  const char* event;
  switch (state) {
    case MineDockWaiting: event = "waiting"; break;
    case MineDockWindow: event = "window"; break;
    case MineDockOverlay: event = "overlay"; break;
    case MineDockCustom: event = "custom"; break;
    case MineDockRequested: event = "requested"; break;
    case MineDockFailed: event = "failed"; break;
    case MineDockAccepted: event = "accepted"; break;
    default: return Sys::fail(d::EINVAL_);
  }
  ILOG(kLoad, "macOS desktop dock %s", event);
  return Sys::ok();
}
constexpr char kDesktopAppsName[] = "mine.desktop.apps";
static Sys desktop_apps(const uint64_t* a) {
  if (!loader::macos_profile() || strcmp(g_exe_path,"/Library/mine-desktop-backdrop") ||
      proc::cred().euid!=501) return Sys::fail(d::ENOENT_);
  int32_t front=0;
  if (a[4] || a[5]) {
    if (!a[4] || a[5]!=sizeof(front) || !a[2] || !a[3]) return Sys::fail(d::EPERM_);
    memcpy(&front,reinterpret_cast<const void*>(a[4]),sizeof front);
  }
  int32_t pids[512];
  auto n=proc::desktop_gui_pids(pids,512,front);
  return oid_output(pids,n*sizeof(*pids),a[2],a[3]);
}
constexpr int kDnsOid = 0x1fdf;
constexpr char kDnsName[] = "mine.desktop.dnssd";
static Sys dns_query(const uint64_t* a) {
  if (!getenv("MINE_DESKTOP_NET") || !loader::macos_profile() || proc::cred().euid != 0 ||
      strcmp(g_exe_path, "/Library/MineTLV/mine-desktop-network")) return Sys::fail(d::ENOENT_);
  const int active = system_jobs::dns_active();
  if (!a[4] && !a[5]) return oid_output(&active, sizeof active, a[2], a[3]);
  return active ? resolve_desktop(a) : Sys::fail(d::ENOENT_);
}

constexpr int kResolverOid=0x1ffa;
constexpr char kResolverName[]="mine.desktop.resolver";
static Sys publish_resolver(const uint64_t* a) {
  if (!getenv("MINE_DESKTOP_NET") || !loader::macos_profile() || proc::cred().euid!=0 ||
      strcmp(g_exe_path,"/Library/MineTLV/mine-desktop-network")) return Sys::fail(d::ENOENT_);
  return net_publish_resolver(a);
}

constexpr char kNetworkName[] = "mine.desktop.network";
static Sys network_snapshot(const uint64_t* a) {
  const auto* file = getenv("MINE_DESKTOP_NET");
  if (!file || !loader::macos_profile() || proc::cred().euid != 0 ||
      strcmp(g_exe_path, "/Library/MineTLV/mine-desktop-network")) return Sys::fail(d::ENOENT_);
  if (a[4] || a[5]) return Sys::fail(d::EPERM_);
  char buf[2048];
  struct stat st{};
  const int fd = open(file, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) return Sys::fail(d::ENOENT_);
  const bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
                  st.st_size > 0 && st.st_size <= off_t(sizeof buf) && read(fd, buf, st.st_size) == st.st_size;
  close(fd);
  if (!ok) return Sys::fail(d::EINVAL_);
  static bool first = true;
  if (first) {
    ILOG(kLoad, "macOS desktop network snapshot ready");
    first = false;
  }
  return oid_output(buf, st.st_size, a[2], a[3]);
}
constexpr int kImeOid = 0x1ffe;
constexpr char kImeName[] = "mine.desktop.ime";
static Sys ime_exchange(const uint64_t* a) {
    static bool first = true;
    if (first) {
      ILOG(kLoad, "macOS PTY input method ready %s uid %d", g_exe_path, int(proc::cred().euid));
      first = false;
    }
    if (!loader::macos_profile() || strcmp(g_exe_path, "/Library/mine-desktop-backdrop") ||
        proc::cred().euid != 501) return Sys::fail(d::ENOENT_);
    if (a[4] && a[5] == 4) {
      unsigned id;
      memcpy(&id, reinterpret_cast<void*>(a[4]), 4);
      return mactext::accept(id) ? Sys::ok() : Sys::fail(d::EAGAIN_);
    }
    if (!a[2] || !a[3]) return Sys::fail(d::EINVAL_);
    auto* size = reinterpret_cast<size_t*>(a[3]);
    *size = mactext::receive(reinterpret_cast<void*>(a[2]), *size);
    if (*size) ILOG(kLoad, "macOS PTY input method received");
    return Sys::ok();
}

// sysctl(int* name, u_int namelen, void* oldp, size_t* oldlenp, void* newp, size_t newlen)
Sys sysctl(Ctx&, const uint64_t* a) {
  if (!g_boottime.sec) g_boottime.sec = time(nullptr) - 60;
  const int* name = reinterpret_cast<const int*>(a[0]);
  unsigned n = static_cast<unsigned>(a[1]);
  int network_oid[6];
  if (loader::macos_profile() && (n==5 || n==6)) {
    const auto bytes=n*sizeof(int);
    if (!vm::range_in_guest(a[0],bytes) || copy_local(network_oid,name,bytes)!=ssize_t(bytes))
      return Sys::fail(d::EFAULT_);
    name=network_oid;
    if (name[0]==4 && name[1]==18) return interface_mib(name,n,a);
  }
  if (n > 2 && name[0] == 0 && (name[1] == 1 || name[1] == 4) && loader::macos_profile()) {
    if (a[4]) return Sys::fail(d::EPERM_);
    const Entry* e = by_oid(name + 2, n - 2);
    return e ? oid_info(*e, name[1], a[2], a[3]) : Sys::fail(d::ENOENT_);
  }
  if (n >= 2 && name[0] == 0 && name[1] == 3) {
    // sysctl.name2oid: newp = name, oldp = int[]
    const char* nm = reinterpret_cast<const char*>(a[4]);
    size_t nl = a[5];
    if (!nm || !nl || nl > 1024) return Sys::fail(d::EINVAL_);
    while (nl && nm[nl - 1] == 0) --nl;
    if (nl==sizeof(kInterfaceCountName)-1 && !memcmp(nm,kInterfaceCountName,nl) && loader::macos_profile())
      return oid_output(kInterfaceCountOid,sizeof kInterfaceCountOid,a[2],a[3]);
    if (nl == sizeof(kNetworkName) - 1 && !memcmp(nm, kNetworkName, nl))
      return oid_output(&kNetworkOid, sizeof kNetworkOid, a[2], a[3]);
    if (nl == sizeof(kDnsName) - 1 && !memcmp(nm, kDnsName, nl))
      return oid_output(&kDnsOid, sizeof kDnsOid, a[2], a[3]);
    if (nl == sizeof(kResolverName)-1 && !memcmp(nm,kResolverName,nl))
      return oid_output(&kResolverOid,sizeof kResolverOid,a[2],a[3]);
    if (nl == sizeof(MINE_DOCK_STATUS)-1 && !memcmp(nm,MINE_DOCK_STATUS,nl))
      return oid_output(&kDockOid,sizeof kDockOid,a[2],a[3]);
    if (nl == sizeof(kDesktopAppsName)-1 && !memcmp(nm,kDesktopAppsName,nl))
      return oid_output(&kDesktopAppsOid,sizeof kDesktopAppsOid,a[2],a[3]);
    const bool ime = nl == sizeof(kImeName)-1 && !memcmp(nm, kImeName, nl);
    if (ime || (nl == sizeof(kResolve4Name) - 1 && !memcmp(nm, kResolve4Name, nl))) {
      int oid = ime ? kImeOid : kResolve4Oid;
      return oid_output(&oid, sizeof oid, a[2], a[3]);
    }
    const Entry* e = by_name(nm, nl);
    ILOG(kTrap, "  name2oid %.*s", static_cast<int>(nl), nm);
    if (!e && nl < sizeof g_dyn[0].name) {
      // Unknown: an OID that reads ENOENT until the guest writes a value.
      Dyn* dv = dyn_find(nm, nl);
      if (!dv && g_ndyn < 64) {
        dv = &g_dyn[g_ndyn++];
        memcpy(dv->name, nm, nl);
        dv->name[nl] = 0;
      }
      if (dv) {
        int oid = kDynBase + static_cast<int>(dv - g_dyn);
        ILOG(kMissing, "sysctl name2oid %.*s (unknown: settable)", static_cast<int>(nl), nm);
        return oid_output(&oid, sizeof oid, a[2], a[3]);
      }
    }
    if (!e) {
      ILOG(kMissing, "sysctl name2oid %.*s", static_cast<int>(nl), nm);
      return Sys::fail(d::ENOENT_);
    }
    int oid[2];
    unsigned on = e->oid[0] ? 2 : 1;
    if (e->oid[0]) { oid[0] = e->oid[0]; oid[1] = e->oid[1]; }
    else oid[0] = kSyntheticBase + static_cast<int>(e - kEntries);
    return oid_output(oid, on * sizeof(int), a[2], a[3]);
  }
  if (n == 1 && name[0] == kNetworkOid) return network_snapshot(a);
  if (n == 1 && name[0] == kDnsOid) return dns_query(a);
  if (n == 1 && name[0] == kResolverOid) return publish_resolver(a);
  if (n == 1 && name[0] == kDesktopAppsOid) return desktop_apps(a);
  if (n == 1 && name[0] == kDockOid) return dock_status(a);
  if (n == 1 && name[0] == kImeOid) return ime_exchange(a);
  if (n == 1 && name[0] == kResolve4Oid) return resolve4(a);
  if (n == 1 && name[0] >= kDynBase && name[0] < kDynBase + g_ndyn) {
    Dyn& dv = g_dyn[name[0] - kDynBase];
    if (a[4]) {
      dv.len = static_cast<uint32_t>(a[5] < sizeof dv.val ? a[5] : sizeof dv.val);
      memcpy(dv.val, reinterpret_cast<void*>(a[4]), dv.len);
      dv.set = true;
      return Sys::ok();
    }
    if (!dv.set) return Sys::fail(d::ENOENT_);
    return dyn_read(dv, a[2], a[3]);
  }
  // CTL_NET, PF_ROUTE, protocol 0, address family, NET_RT_IFLIST / NET_RT_DUMP.
  if (n == 6 && name[0] == 4 && name[1] == 17 && name[2] == 0) {
    if (name[4] == 3 || (name[4] == 6 && loader::macos_profile()))
      return route_iflist(name[3], name[5], a, name[4]==6);
    if (loader::macos_profile() && (name[4] == 1 || name[4] == 2 || name[4] == 7 || name[4] == 10))
      return route_dump(name[3], name[4], name[5], a);
  }
  if (loader::macos_profile() && n == 3 && name[0] == 1 && name[1] == 49) {
    if (a[4]) return Sys::fail(d::EPERM_);
    return proc::kern_procargs2(name[2], a[2], a[3]);
  }
  if (loader::macos_profile() && n >= 2 && name[0] == 1 && name[1] == 14) {
    if (a[4]) return Sys::fail(d::EPERM_);
    return proc::kern_proc(n, n > 2 ? name[2] : -1, n == 4 ? name[3] : 0, a[2], a[3]);
  }
  const Entry* e = by_oid(name, n);
  if (!e) {
    if (n >= 2 && name[0] == 1 && name[1] == 14) {  // KERN_PROC: no process list yet
      ILOG(kMissing, "sysctl kern.proc %d", n > 2 ? name[2] : -1);
      if (a[3]) { uint64_t z = 0; memcpy(reinterpret_cast<void*>(a[3]), &z, 8); }
      return Sys::ok();
    }
    ILOG(kMissing, "sysctl oid %d.%d (%u)", n > 0 ? name[0] : -1, n > 1 ? name[1] : -1, n);
    return Sys::fail(d::ENOENT_);
  }
  if (a[4] && (!strcmp(e->name, "vfs.generic.vfsidlist") || !strcmp(e->name, "vm.swapusage")))
    return Sys::fail(d::EPERM_);
  if (a[4]) return Sys::ok();  // writes are accepted and ignored
  return read_value(*e, a[2], a[3]);
}

// sysctlbyname(const char* name, size_t namelen, void* oldp, size_t* oldlenp, void* newp, size_t newlen)
Sys sysctlbyname(Ctx&, const uint64_t* a) {
  if (!g_boottime.sec) g_boottime.sec = time(nullptr) - 60;
  const char* nm = reinterpret_cast<const char*>(a[0]);
  if (a[1]==sizeof(kInterfaceCountName)-1 && !memcmp(nm,kInterfaceCountName,a[1]) && loader::macos_profile())
    return interface_mib(kInterfaceCountOid,5,a);
  if (a[1] == sizeof(kNetworkName)-1 && !memcmp(nm,kNetworkName,a[1])) return network_snapshot(a);
  if (a[1] == sizeof(kDnsName) - 1 && !memcmp(nm, kDnsName, a[1])) return dns_query(a);
  if (a[1] == sizeof(kResolverName)-1 && !memcmp(nm,kResolverName,a[1])) return publish_resolver(a);
  if (a[1] == sizeof(kDesktopAppsName)-1 && !memcmp(nm,kDesktopAppsName,a[1])) return desktop_apps(a);
  if (a[1] == sizeof(MINE_DOCK_STATUS)-1 && !memcmp(nm,MINE_DOCK_STATUS,a[1])) return dock_status(a);
  if (a[1] == sizeof(kImeName) - 1 && !memcmp(nm, kImeName, a[1])) return ime_exchange(a);
  if (a[1] == sizeof(kResolve4Name) - 1 && !memcmp(nm, kResolve4Name, a[1])) return resolve4(a);
  const Entry* e = by_name(nm, a[1]);
  if (!e) {
    Dyn* dv = dyn_find(nm, a[1]);
    if (a[4] && a[1] < sizeof g_dyn[0].name) {  // a write: remember it
      if (!dv && g_ndyn < 64) {
        dv = &g_dyn[g_ndyn++];
        memcpy(dv->name, nm, a[1]);
        dv->name[a[1]] = 0;
      }
      if (dv) {
        dv->len = static_cast<uint32_t>(a[5] < sizeof dv->val ? a[5] : sizeof dv->val);
        memcpy(dv->val, reinterpret_cast<void*>(a[4]), dv->len);
        dv->set = true;
      }
      ILOG(kMissing, "sysctlbyname %.*s set (kept)", static_cast<int>(a[1]), nm);
      return Sys::ok();
    }
    if (dv && dv->set) return dyn_read(*dv, a[2], a[3]);
    ILOG(kMissing, "sysctlbyname %.*s", static_cast<int>(a[1]), nm);
    return Sys::fail(d::ENOENT_);
  }
  if (a[4] && (!strcmp(e->name, "vfs.generic.vfsidlist") || !strcmp(e->name, "vm.swapusage")))
    return Sys::fail(d::EPERM_);
  if (a[4]) return Sys::ok();
  return read_value(*e, a[2], a[3]);
}

}  // namespace idroid::trap
