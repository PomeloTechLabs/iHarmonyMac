// SPDX-License-Identifier: GPL-3.0-or-later

// Policy, accounting and diagnostics calls: jetsam (memorystatus), coalitions, personas,
// I/O policy, work intervals, ledgers, audit sessions, stackshots... They configure
// kernel subsystems that do not exist here; each answers what a system with the feature
// idle would answer.
#include <unistd.h>
#include <cerrno>
#include <cstdio>
#include <sys/syscall.h>
#include <fcntl.h>

#include <atomic>
#include <cstring>

#include "darwin.h"
#include "host_memory.h"
#include "ipc.h"
#include "log.h"
#include "mig.h"
#include "proc.h"
#include "shm.h"
#include "trap.h"
#include "vm.h"
#include "gen/trap_names.inc"

#include "mac_hardware.h"
#include "mac_persona.h"
#include "mac_audit.h"
#include "mac_async_signal.h"
#include "commpage.h"
#include "loader.h"

namespace idroid::trap {
namespace {

using namespace idroid::gen;
namespace d = idroid::darwin;

template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }

std::atomic<uint64_t> g_next_coalition{100};

bool g_macos_audit = false;

// Personas (usermanagerd registers them; others look them up). Kept in the shared arena so
// every process sees the same set. A failed lookup must not return another persona.
struct PersonaTable {
  shm::Lock lock;
  uint32_t next_id;
  int n;
  uint8_t info[64][348];  // struct kpersona_info
};
PersonaTable* g_personas;

void persona_fill(uint8_t* info, uint32_t id, int32_t type, uint32_t uid, const char* name) {
  memset(info, 0, 348);
  uint32_t v = 2;  // PERSONA_INFO_V2
  memcpy(info, &v, 4);
  memcpy(info + 4, &id, 4);
  memcpy(info + 8, &type, 4);
  memcpy(info + 12, &uid, 4);   // gid
  memcpy(info + 84, &uid, 4);   // gmuid
  snprintf(reinterpret_cast<char*>(info + 88), 256, "%s", name);
  memcpy(info + 344, &uid, 4);  // uid
}

PersonaTable* personas() {
  if (!g_personas) {
    g_personas = static_cast<PersonaTable*>(proc::shared_slot("personas", sizeof(PersonaTable)));
    // What a set-up device has before anything asks: the mobile user's personal persona
    // and the system proxy persona launchd looks up.
    shm::Hold h(g_personas->lock);
    if (g_personas->n == 0) {
      persona_fill(g_personas->info[0], 1000, 5 /*PERSONA_DEFAULT*/, 501, "mobile");
      persona_fill(g_personas->info[1], 1001, 6 /*PERSONA_SYSTEM_PROXY*/, 0, "systemproxy");
      g_personas->n = 2;
      g_personas->next_id = 2;
    }
  }
  return g_personas;
}

#if defined(MINE_MAC_FILEPORTS)
Sys fileport_makeport(int fd, uint64_t name_out) {
  if (reserved_endpoint(fd)) return Sys::fail(d::EBADF_);
  const int error = ipc::fileport_create(fd, name_out);
  return error ? Sys::fail(d::err(error)) : Sys::ok(0);
}

Sys fileport_makefd(uint32_t name) {
  int fd=ipc::fileport_take(name);
  return fd<0 ? Sys::fail(d::err(errno)) : Sys::ok(static_cast<uint64_t>(fd));
}
#else
// Fileports: a descriptor sent in a Mach message (xpc_fd_create). The sender keeps a
// duplicate at a high descriptor; another process takes it over with pidfd_getfd (or, if
// that is refused, reopens it through /proc, which works for files).
struct Fileport { int32_t host_pid; int32_t fd; };
struct FileportTable {
  shm::Lock lock;
  uint32_t n;
  Fileport f[4096];
};
FileportTable* fileports() {
  static FileportTable* t;
  if (!t) t = static_cast<FileportTable*>(proc::shared_slot("fileports", sizeof(FileportTable)));
  return t;
}

Sys fileport_makeport(int fd, uint64_t name_out) {
  FileportTable* t = fileports();
  if (!t) return Sys::fail(d::ENOMEM_);
  int keep = fcntl(fd, F_DUPFD_CLOEXEC, 2000);
  if (keep < 0) return Sys::fail(d::err(errno));
  uint32_t idx;
  {
    shm::Hold h(t->lock);
    idx = t->n++ % 4096;
    t->f[idx] = {static_cast<int32_t>(getpid()), keep};
  }
  uint32_t name = ipc::kobject_port(mig::Kobj::kFileport, idx);
  memcpy(gp<uint8_t>(name_out), &name, 4);
  return Sys::ok(0);
}

Sys fileport_makefd(uint32_t name) {
  uint64_t idx = 0;
  if (ipc::kobject_of(name, &idx) != mig::Kobj::kFileport) return Sys::fail(d::EINVAL_);
  FileportTable* t = fileports();
  Fileport fp;
  {
    shm::Hold h(t->lock);
    fp = t->f[idx % 4096];
  }
  int fd = -1;
  if (fp.host_pid == getpid()) {
    fd = fcntl(fp.fd, F_DUPFD, 0);
  } else {
    int pfd = static_cast<int>(syscall(SYS_pidfd_open, fp.host_pid, 0));
    if (pfd >= 0) {
      fd = static_cast<int>(syscall(SYS_pidfd_getfd, pfd, fp.fd, 0));
      close(pfd);
    }
    if (fd < 0) {
      char p[64];
      snprintf(p, sizeof p, "/proc/%d/fd/%d", fp.host_pid, fp.fd);
      fd = open(p, O_RDWR);
      if (fd < 0) fd = open(p, O_RDONLY);
    }
  }
  if (fd < 0) {
    ILOG(kMissing, "fileport_makefd: pid %d fd %d: %s", fp.host_pid, fp.fd, strerror(errno));
    return Sys::fail(d::err(errno));
  }
  return Sys::ok(static_cast<uint64_t>(fd));
}

#endif

Sys persona_call(const uint64_t* a) {
  // persona(operation, flags, kpersona_info* info, uid_t* id, size_t* idlen, char* path)
  uint32_t op = static_cast<uint32_t>(a[0]);
  PersonaTable* t = personas();
  if (!t) return Sys::fail(d::ENOMEM_);
  if (op == 7 || op == 9) {  // FIND / FIND_BY_TYPE
    // Stage both sides of the call. A guest page fault must never occur
    // while holding the shared table lock.
    persona::Query query;
    uint64_t capacity, found;
    uint32_t matches[64];
    if (!vm::range_in_guest(a[4], sizeof capacity) || !vm::range_in_guest(a[2], sizeof query) ||
        copy_local(&capacity, gp<void>(a[4]), sizeof capacity) != sizeof capacity ||
        copy_local(&query, gp<void>(a[2]), sizeof query) != sizeof query)
      return Sys::fail(d::EFAULT_);
    query.name[sizeof query.name - 1] = 0;
    int error;
    {
      shm::Hold hold(t->lock);
      error = query.find(t->info, t->n, matches, found);
    }
    if (copy_local(gp<void>(a[4]), &found, sizeof found) != sizeof found) return Sys::fail(d::EFAULT_);
    if (error) return Sys::fail(error);
    const size_t bytes = (found < capacity ? found : capacity) * sizeof(uint32_t);
    if (bytes && (!vm::range_in_guest(a[3], bytes) ||
                  copy_local(gp<void>(a[3]), matches, bytes) != ssize_t(bytes))) return Sys::fail(d::EFAULT_);
    return Sys::ok();
  }
  // The process an operation is about: the caller, a pid (PIDINFO) or an audit token's.
  int32_t about = proc::self_pid();
  if (op == 6 && a[3]) memcpy(&about, gp<uint8_t>(a[3]), 4);
  if (op == 10 && a[3]) memcpy(&about, gp<uint8_t>(a[3]) + 20, 4);
  uint32_t current = proc::persona_of_pid(about);
  shm::Hold h(t->lock);
  auto id_of = [&](int i) { uint32_t v; memcpy(&v, t->info[i] + 4, 4); return v; };
  auto type_of = [&](int i) { int32_t v; memcpy(&v, t->info[i] + 8, 4); return v; };
  switch (op) {
    case 1: case 2: {  // ALLOC, PALLOC
      if (!a[2] || t->n >= 64) return Sys::fail(d::EINVAL_);
      uint8_t info[348];
      memcpy(info, gp<uint8_t>(a[2]), sizeof info);
      uint32_t id;
      memcpy(&id, info + 4, 4);
      if (id == 0 || id == 0xffffffffu) id = 1000 + t->next_id++;  // PERSONA_ID_NONE: kernel picks
      memcpy(info + 4, &id, 4);
      memcpy(t->info[t->n++], info, sizeof info);
      if (a[3]) memcpy(gp<uint8_t>(a[3]), &id, 4);
      ILOG(kLoad, "persona alloc id %u type %d", id, type_of(t->n - 1));
      return Sys::ok(0);
    }
    case 3: {  // DEALLOC (id*)
      uint32_t id = 0;
      if (a[3]) memcpy(&id, gp<uint8_t>(a[3]), 4);
      for (int i = 0; i < t->n; ++i)
        if (id_of(i) == id) { memmove(t->info[i], t->info[i + 1], 348 * (t->n - i - 1)); --t->n; return Sys::ok(0); }
      return Sys::fail(d::ESRCH_);
    }
    case 4: case 6: case 10: {  // GET (own id), PIDINFO (pid*), PIDINFO by audit token
      for (int i = 0; i < t->n; ++i) {
        if (id_of(i) != current) continue;
        if (op == 4 && a[3]) memcpy(gp<uint8_t>(a[3]), &current, 4);
        if (op != 4 && a[2]) memcpy(gp<uint8_t>(a[2]), t->info[i], 348);
        return Sys::ok(0);
      }
      return Sys::fail(d::ESRCH_);  // no persona, or it is gone
    }
    case 5: {  // INFO (id*, 0: the caller's) -> info
      uint32_t id = 0;
      if (a[3]) memcpy(&id, gp<uint8_t>(a[3]), 4);
      if (!id) id = current;
      for (int i = 0; i < t->n; ++i)
        if (id_of(i) == id) { if (a[2]) memcpy(gp<uint8_t>(a[2]), t->info[i], 348); return Sys::ok(0); }
      return Sys::fail(d::ESRCH_);
    }
    default:
      ILOG(kMissing, "persona op %u", op);
      return Sys::fail(d::ENOTSUP_);
  }
}



}  // namespace

void configure_macos_audit() { g_macos_audit = true; }

bool misc_call(Ctx& c, int n, const uint64_t* a, Sys* out) {
  switch (n) {
    case B_memorystatus_control: {
      // (command, pid, flags, buffer, buffersize)
      uint32_t cmd = static_cast<uint32_t>(a[0]);
      if (loader::macos_profile() && (cmd == 1 || cmd == 2 || cmd == 7 || cmd == 8 ||
          (cmd >= 14 && cmd <= 17) || cmd == 35 || cmd == 100)) {
        *out = proc::memory_priority(cmd, static_cast<int32_t>(a[1]), static_cast<uint32_t>(a[2]),
                                    gp<void>(a[3]), a[4]);
#if defined(MINE_DESKTOP_PROBE)
        proc::observe_memory(cmd == 2 && (a[2] & 1) ? 106 : cmd, out->err);
#endif
        return true;
      }
      switch (cmd) {
        case 1:   // GET_PRIORITY_LIST: no entries
        case 3:   // GET_SNAPSHOT
          *out = Sys::ok(0);
          return true;
        case 2:   // SET_PRIORITY_PROPERTIES
        default:
          ILOG(kTrap, "  memorystatus_control cmd %u pid %d", cmd, static_cast<int>(a[1]));
          *out = Sys::ok(0);
          return true;
      }
    }
    case B_memorystatus_available_memory:
      if (!loader::macos_profile()) return false;
      *out = Sys::ok(ipc::self_memory_available_bytes());
      return true;
    case B_memorystatus_get_level:
      if (loader::macos_profile()) {
        int32_t level = ipc::memory_available_percent();
        if (!vm::range_in_guest(a[0], sizeof level) ||
            copy_local(gp<int32_t>(a[0]), &level, sizeof level) != sizeof level)
          *out = Sys::fail(d::EFAULT_);
        else
          *out = Sys::ok();
#if defined(MINE_DESKTOP_PROBE)
        proc::observe_memory(107, out->err);
#endif
        return true;
      }
      if (a[0]) { int32_t lvl = 80; memcpy(gp<uint8_t>(a[0]), &lvl, 4); }
      *out = Sys::ok();
      return true;
    case B_proc_rlimit_control:
    case B_process_policy:
    case B_proc_uuid_policy:
    case B_usrctl:
    case B_ledger:
    case B_vfs_purge:
    case B_sfi_ctl:
    case B_sfi_pidctl:
    case B_system_override:
    case B_telemetry:
    case B_log_data:
    case B_debug_syscall_reject:
    case B_debug_syscall_reject_config:
    case B_coalition_ledger:
    case B_objc_bp_assist_cfg_np:
    case B_pid_shutdown_sockets:
      *out = Sys::ok(0);
      return true;
    case B_work_interval_ctl: {
      // (operation, id, arg, len). Work intervals tell the scheduler about deadlines;
      // nothing is scheduled by them here. They exist as objects: a joinable one is a
      // port (libdispatch's workgroups are made of it and refuse a null one) that
      // remembers the flags it was created with.
      const uint32_t op = static_cast<uint32_t>(a[0]);
      struct CreateParams { uint64_t id; uint32_t port, flags; };
      switch (op) {
        case 4: {  // CREATE2: struct work_interval_create_params, in/out
          if (!a[2] || a[3] < sizeof(CreateParams)) { *out = Sys::fail(d::EINVAL_); return true; }
          CreateParams p;
          memcpy(&p, gp<uint8_t>(a[2]), sizeof p);
          static std::atomic<uint32_t> next{1};
          p.id = static_cast<uint64_t>(getpid()) << 32 | next.fetch_add(1);
          p.port = (p.flags & 0x1 /*JOINABLE*/) ? ipc::kobject_port(mig::Kobj::kWorkInterval, p.flags) : 0;
          memcpy(gp<uint8_t>(a[2]), &p, sizeof p);
          *out = Sys::ok(0);
          return true;
        }
        case 9: {  // GET_FLAGS: id is the port's name
          uint64_t flags = 0;
          if (!a[2] || a[3] < sizeof(CreateParams) ||
              ipc::kobject_of(static_cast<uint32_t>(a[1]), &flags) != mig::Kobj::kWorkInterval) {
            *out = Sys::fail(d::EINVAL_);
            return true;
          }
          CreateParams p{0, static_cast<uint32_t>(a[1]), static_cast<uint32_t>(flags)};
          memcpy(gp<uint8_t>(a[2]), &p, sizeof p);
          *out = Sys::ok(0);
          return true;
        }
        case 1: *out = Sys::fail(d::ENOTSUP_); return true;  // CREATE: removed from XNU
        default:  // DESTROY, NOTIFY, JOIN, SET_NAME, SET_WORKLOAD_ID (its parameters stay as given)
          *out = Sys::ok(0);
          return true;
      }
    }
    case B_iopolicysys: {
      // (cmd, struct _iopol_param_t* {iop_scope, iop_iotype, iop_policy}):
      // IOPOL_CMD_GET 1, IOPOL_CMD_SET 2.
      // Scope: IOPOL_SCOPE_PROCESS 0, IOPOL_SCOPE_THREAD 1, IOPOL_SCOPE_DARWIN_BG 2.
      static std::atomic<int32_t> g_iopol[3][32]{};
      thread_local int32_t t_iopol[32]{};
      if (!a[1]) { *out = Sys::fail(d::EFAULT_); return true; }
      int32_t p[3];
      memcpy(p, gp<uint8_t>(a[1]), sizeof p);
      int32_t scope = p[0], type = p[1], policy = p[2];
      if (scope < 0 || scope > 2 || type < 0 || type >= 32) { *out = Sys::fail(d::EINVAL_); return true; }
      if (a[0] == 2) {
        if (scope == 1) t_iopol[type] = policy;
        else g_iopol[scope][type].store(policy, std::memory_order_relaxed);
      } else if (a[0] == 1) {
        int32_t v = scope == 1 ? t_iopol[type] : g_iopol[scope][type].load(std::memory_order_relaxed);
        memcpy(gp<uint8_t>(a[1]) + 8, &v, 4);
      } else {
        *out = Sys::fail(d::EINVAL_);
        return true;
      }
      *out = Sys::ok(0);
      return true;
    }
    case B_coalition_policy_get:
    case B_coalition_policy_set: {
      if (!loader::macos_profile()) return false;
      const bool set = n == B_coalition_policy_set;
      uint32_t value = set ? uint32_t(a[2]) : 0;
      const int e = proc::coalition_policy(a[0], uint32_t(a[1]), set, value);
      static std::atomic<unsigned> changes{};
      auto count = changes.fetch_add(1, std::memory_order_relaxed) + 1;
      if (count <= 4 || !(count & (count - 1)))
        ILOG(kLoad, "macOS coalition policy count %u set %d id %llu value %u errno %d",
             count, set, (unsigned long long)a[0], value, e);
      *out = e ? Sys::fail(e) : Sys::ok(set ? 0 : value);
      return true;
    }
    case B_coalition: {
      if (loader::macos_profile()) {
        uint64_t id = 0;
        void* address = gp<void>(a[1]);
        if (!address || !vm::range_in_guest(a[1], sizeof id) ||
            (a[0] != 1 && copy_local(&id, address, sizeof id) != sizeof id)) {
          *out = Sys::fail(d::EFAULT_);
          return true;
        }
        int e = proc::coalition_change(uint32_t(a[0]), id, uint32_t(a[2]));
        if (!e && a[0] == 1 && copy_local(address, &id, sizeof id) != sizeof id) {
          proc::coalition_change(2, id, 0);
          proc::coalition_change(3, id, 0);
          e = d::EFAULT_;
        }
        *out = e ? Sys::fail(e) : Sys::ok(0);
        return true;
      }
      // (operation, uint64_t* cid, flags): CREATE 1 returns a new id
      if (a[0] == 1 && a[1]) {
        uint64_t id = g_next_coalition.fetch_add(1);
        memcpy(gp<uint8_t>(a[1]), &id, 8);
      }
      *out = Sys::ok(0);
      return true;
    }
    case B_coalition_info:
      *out = Sys::fail(d::ENOTSUP_);
      return true;
    case B_persona:
      *out = persona_call(a);
      return true;
    case B_fileport_makeport:
      *out = fileport_makeport(static_cast<int>(a[0]), a[1]);
      return true;
    case B_fileport_makefd:
      *out = fileport_makefd(static_cast<uint32_t>(a[0]));
      return true;
    case B_csrctl:
      *out = Sys::fail(d::EPERM_);    // all protections on
      return true;
    case B_record_system_event: {
      if (!loader::macos_profile()) return false;
      const int e=mac_audit::system_event(a[2],a[3]);
      *out=e ? Sys::fail(e) : Sys::ok();
      return true;
    }
    case B_getauid: case B_setauid: case B_audit: {
      if (!g_macos_audit) return false;
      const int e=n==B_audit ? mac_audit::audit(a[1]) : mac_audit::uid(a[0],n==B_setauid);
      *out=e ? Sys::fail(e) : Sys::ok();
      return true;
    }
    case B_auditon: {
      constexpr uint64_t kGetSessionInfo = 32;  // A_GETSINFO_ADDR
      constexpr uint64_t kGetSessionFlags = 39;
      constexpr uint64_t kSetSessionFlags = 40;
      const uint64_t command = a[0];
      if (g_macos_audit && (command==mac_audit::get_process || command==mac_audit::get_condition ||
                            command==mac_audit::get_condition_old)) {
        const int e=mac_audit::query(uint32_t(command),a[1],a[2]);
        *out=e ? Sys::fail(e) : Sys::ok();
        return true;
      }
      if (!g_macos_audit ||
          (command != kGetSessionInfo && command != kGetSessionFlags && command != kSetSessionFlags)) {
        *out = Sys::ok();
        return true;
      }
      proc::AuditInfo info{};
      uint64_t flags = 0;
      void* value = command == kGetSessionInfo ? static_cast<void*>(&info) : &flags;
      const size_t size = command == kGetSessionInfo ? sizeof(info) : sizeof(flags);
      if (a[2] != size) { *out = Sys::fail(d::EINVAL_); return true; }
      auto* user = gp<void>(a[1]);
      if (!vm::range_in_guest(a[1], size) ||
          (command != kGetSessionFlags &&
           copy_local(value, user, size) != static_cast<ssize_t>(size))) {
        *out = Sys::fail(d::EFAULT_);
        return true;
      }
      int error = 0;
      if (command == kGetSessionInfo) {
        error = proc::audit_info_for_session(info.session, &info);
        // Keep high-rate session queries in the opt-in trap trace.
        ILOG(kTrap, "auditon session %u flags %#llx error %d", info.session,
             static_cast<unsigned long long>(info.flags), error);
      } else if (command == kGetSessionFlags) {
        flags = proc::audit_info().flags;
      } else {
        error = proc::set_audit_flags(flags);
      }
      if (!error && command != kSetSessionFlags &&
          copy_local(user, value, size) != static_cast<ssize_t>(size)) error = d::EFAULT_;
      *out = error ? Sys::fail(error) : Sys::ok();
      return true;
    }
    case B_audit_session_self:
      *out = Sys::ok(g_macos_audit
          ? ipc::kobject_port(mig::Kobj::kAuditSession, proc::audit_session_object()) : 0);
      return true;
    case B_audit_session_port: {
      if (!g_macos_audit) { *out = Sys::fail(d::ENOSYS_); return true; }
      if (!vm::range_in_guest(a[1], sizeof(uint32_t))) {
        *out = Sys::fail(d::EFAULT_);
        return true;
      }
      const uint32_t asid = static_cast<uint32_t>(a[0]);
      uint64_t session = 0;
      const int error = proc::audit_session_object(asid, &session);
      if (error) { *out = Sys::fail(error); return true; }
      const uint32_t port = ipc::kobject_port(mig::Kobj::kAuditSession, session);
      if (!port) { *out = Sys::fail(d::EINVAL_); return true; }
      if (copy_local(gp<void>(a[1]), &port, sizeof(port)) != static_cast<ssize_t>(sizeof(port))) {
        ipc::port_deallocate(port);
        *out = Sys::fail(d::EFAULT_);
        return true;
      }
      *out = Sys::ok();
      return true;
    }
    case B_audit_session_join: {
      if (!g_macos_audit) {
        *out = Sys::ok(0);
        return true;
      }
      uint64_t session = 0;
      const auto kind = ipc::kobject_of(static_cast<uint32_t>(a[0]), &session);
      *out = kind == mig::Kobj::kAuditSession && session
          ? Sys::ok(proc::join_audit_session(session)) : Sys::fail(d::EINVAL_);
      return true;
    }
    case B_setaudit_addr: {
      if (!g_macos_audit) { *out = Sys::ok(); return true; }
      proc::AuditInfo info{};
      if (a[1] < sizeof(info)) { *out = Sys::fail(d::EINVAL_); return true; }
      if (!vm::range_in_guest(a[0], sizeof(info)) ||
          copy_local(&info, gp<void>(a[0]), sizeof(info)) != static_cast<ssize_t>(sizeof(info))) {
        *out = Sys::fail(d::EFAULT_);
        return true;
      }
      const int error = proc::set_audit_info(info);
      *out = error ? Sys::fail(error) : Sys::ok();
      return true;
    }
    case B_getaudit_addr: {
      const proc::AuditInfo empty{};
      const int e=g_macos_audit ? mac_audit::current(a[0],a[1])
          : mac_audit::store(a[0],&empty,std::min<uint64_t>(a[1],sizeof empty));
      *out=e ? Sys::fail(e) : Sys::ok();
      return true;
    }
    case B_kas_info:
      *out = Sys::fail(d::ENOTSUP_);
      return true;
    case B_stack_snapshot_with_config:
    case B_microstackshot:
    case B_grab_pgo_data:
      *out = Sys::fail(d::ENOTSUP_);
      return true;
    case B_thread_selfusage: {
      // XNU reports this thread's cumulative user + kernel CPU time in
      // Mach units. A successful constant zero breaks time accounting.
      uint64_t ns;
      if (!mac_clock::thread_cpu_ns(ns)) {
        *out=Sys::fail(d::err(errno));
        return true;
      }
      const auto ticks=commpage::to_ticks(ns);
#if defined(__OHOS__) && !defined(NDEBUG)
      if (loader::arm64_application() && trap::startup_generation()) {
        static std::atomic<int> reported{};
        const int pid=proc::self_pid();
        if (reported.load(std::memory_order_relaxed)!=pid &&
            reported.exchange(pid,std::memory_order_relaxed)!=pid)
          ILOG(kLoad,"macOS thread usage pid=%d nonzero=%d timebase=%llu/%llu",
               pid,int(ticks!=0),(unsigned long long)commpage::g_timebase_numer,
               (unsigned long long)commpage::g_timebase_denom);
      }
#endif
      *out=Sys::ok(ticks);
      return true;
    }
    case B_thread_selfcounts:
      if (a[1] && a[2]) memset(gp<uint8_t>(a[1]), 0, a[2]);
      *out = Sys::ok();
      return true;
    case B_os_fault_with_payload:
      logf("ikernel: os_fault_with_payload ns %llu code %#llx: %s", (unsigned long long)a[0],
           (unsigned long long)a[1], a[4] ? reinterpret_cast<const char*>(a[4]) : "");
      *out = Sys::ok();
      return true;
    case B_gethostuuid: {
      // (uuid_t, timespec*): the platform UUID (IOPlatformUUID)
      static const uint8_t kUuid[16] = {0x6B, 0x0E, 0x3C, 0x9A, 0x1D, 0x27, 0x4F, 0x2A,
                                        0x9C, 0x11, 0xD2, 0x7A, 0x00, 0x00, 0x00, 0x01};
      const auto& machine = mine::hardware::profile;
      memcpy(gp<uint8_t>(a[0]), loader::macos_profile() && machine.uuid[0] ? machine.bytes : kUuid, 16);
      *out = Sys::ok();
      return true;
    }
    case B_getrusage:
      if (loader::macos_profile()) {
        *out = proc::resource_usage(static_cast<int32_t>(a[0]), a[1]);
        return true;
      }
      if (a[1]) memset(gp<uint8_t>(a[1]), 0, 144);
      *out = Sys::ok();
      return true;
    case B_setrlimit:
      *out = Sys::ok();
      return true;
    case B_sigpending:
      if (loader::macos_profile() && c.th) {
        const int e=mac_signal::pending_set(*c.th,a[0]);
        *out=e ? Sys::fail(e) : Sys::ok();
        return true;
      }
      if (a[0]) memset(gp<uint8_t>(a[0]), 0, 4);
      *out = Sys::ok();
      return true;
    case B_task_read_for_pid: {
      // Narrow macOS subset for readers of task accounting. Recheck the
      // caller and image version on use. Never substitute the task port.
      if (!loader::macos_profile() || uint32_t(a[0]) != ipc::kTaskName) {
        *out = Sys::fail(d::EPERM_);
        return true;
      }
      if (!a[2] || !vm::range_in_guest(a[2], 4)) {
        *out = Sys::fail(d::EFAULT_);
        return true;
      }
      const auto ticket = proc::stats_ticket(int32_t(a[1]));
      if (!ticket) {
        *out = Sys::fail(d::EPERM_);
        return true;
      }
      const auto name = ipc::kobject_port(mig::Kobj::kTaskStats, ticket);
      if (!name || name == UINT32_MAX) *out = Sys::fail(d::ENOMEM_);
      else if (copy_local(gp<uint32_t>(a[2]), &name, sizeof name) != sizeof name) {
        ipc::port_deallocate(name);
        *out = Sys::fail(d::EFAULT_);
      } else *out = Sys::ok();
      return true;
    }
    case B_task_inspect_for_pid:
      *out = Sys::fail(d::EPERM_);
      return true;
    default:
      return false;
  }
}

}  // namespace idroid::trap
