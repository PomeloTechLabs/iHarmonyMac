// SPDX-License-Identifier: GPL-3.0-or-later

#include "proc.h"
#include "audit_device.h"

#include "gpu.h"
#include "host_memory.h"
#include "iokit.h"
#include "iosurface.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <cstring>

#include "commpage.h"
#include "darwin.h"
#include "ipc.h"
#include "kevent.h"
#include "loader.h"
#include "log.h"
#include "path.h"
#include "setup_disk.h"
#include "system_jobs.h"
#include "shm.h"
#include "signals.h"
#include "threads.h"
#include "vm.h"

namespace idroid {
extern char g_exe_path[1024];
}

namespace idroid::proc {
const char* g_guest_env[16];
int g_nguest_env = 0;
const char* g_panel_env = nullptr;
namespace {

namespace d = idroid::darwin;
constexpr int kMaxProcs = 512;
constexpr uint32_t kBootAuditSession = 100000;
constexpr uint32_t kAssignAuditSession = UINT32_MAX;
constexpr uint64_t kAuditGraphicalAccess = 0x0010;
constexpr uint64_t kAuditConsoleAccess = 0x2000;
constexpr uint64_t kAuditAuthenticated = 0x4000;

struct AuditSession {
  AuditInfo info;
  AuditSession* next;
  unsigned members;
};

struct ContainerLease {
  char directory[512];
  char key[42];
  dev_t dev;
  ino_t ino;
  uint64_t handle;
  bool consumed;
};

struct Proc {
  ContainerLease leases[3];
  bool used;
  bool exited;
  bool deny_attach;
  int32_t pid;
  int32_t ppid;
  int32_t host_pid;
  ino_t host_proc_inode;
  int32_t task;
  int32_t status;
  int32_t suspend_count;          // > 0: held before entering guest code
  std::atomic<uint32_t> suspend_seq;
  std::atomic<uint32_t> execs;    // EVFILT_PROC: images entered (NOTE_EXEC)
  uint32_t forks;                 // children created (NOTE_FORK)
  char path[256];
  uint8_t image_uuid[16];
  uint8_t cdhash[20];
  ImageNames names;
  bool has_cdhash;
  Cred cred;                      // inherited by spawned children
  std::atomic<AuditSession*> audit;
  Quarantine quarantine;
  int32_t responsible_pid;  // 0 means this process, otherwise the live or retired guest PID
  uint32_t qos_latency;
  uint32_t qos_throughput;
  uint32_t persona;               // kNoPersona, or the persona it was spawned into (inherited)
  bool task_gone;                 // its task (port space) has been destroyed
  bool sandboxed;                 // a sandbox profile was applied to it (inherited); see set_sandboxed
  char container[512];            // sandbox data container path, if containerized
};

struct Table {
  shm::Lock lock;
  shm::Lock audit_lock;
  std::atomic<uint32_t> events;  // bumped on every exec, fork and exit (EVFILT_PROC)
  void* slots[8];                // shared kernel objects other modules keep (by name below)
  int32_t next_pid;
  uint32_t next_audit_session;
  AuditSession* audit_sessions;
  int32_t identity_pid;
  std::atomic<uint32_t> identity_epoch;
  Proc procs[kMaxProcs];  // a slot stays taken until the process is reaped
};

Table* g;
int g_self = 0;  // slot (== task) of this process

Proc& self() { return g->procs[g_self]; }

// Port rights outlive process membership. END is the last process leaving,
// not the destruction of an audit-session port. Caller holds audit_lock.
void move_session_locked(Proc& p, AuditSession* next) {
  auto* old = p.audit.exchange(next, std::memory_order_acq_rel);
  if (old == next) return;
  if (next) ++next->members;
  if (old && --old->members == 0 && old->info.session != kBootAuditSession)
    audit_device::publish(audit_device::End, old->info, p.pid, p.cred);
}

void move_session(Proc& p, AuditSession* next) {
  shm::Hold guard(g->audit_lock);
  move_session_locked(p, next);
}

void mark_exited(Proc& p) {
  if (!p.exited && p.audit.load()) move_session(p, nullptr);
  for (auto& lease : p.leases) lease = {};
  p.exited = true;
}

ino_t host_proc_inode(pid_t pid) {
  char path[48];
  snprintf(path, sizeof path, "/proc/%d", pid);
  struct stat st{};
  return stat(path, &st) == 0 ? st.st_ino : 0;
}

void bind_host_pid(Proc& process, pid_t pid) {
  process.host_pid = pid;
  if (loader::macos_profile() && !process.host_proc_inode)
    process.host_proc_inode = host_proc_inode(pid);
}

// An exec of a running process (not a spawned child's first image): NOTE_EXEC.
void note_exec() {
  {
    shm::Hold h(g->lock);
    for (auto& lease : self().leases) lease = {};
    self().execs++;
    if (loader::macos_profile()) {
      // No reader may associate the old executable with the new version.
      self().path[0] = 0;
      self().has_cdhash = false;
    }
  }
  shm::wake_all(&g->events);
}

Proc* by_pid(int32_t pid) {
  for (auto& p : g->procs)
    if (p.used && p.pid == pid) return &p;
  return nullptr;
}

// posix_spawn's persona attributes (_posix_spawn_persona_info: id, flags, uid, gid): the
// process enters the persona, with the ids the flags name (POSIX_SPAWN_PERSONA_UID/GID).
void adopt_persona(Proc& p, const uint32_t* info) {
  p.persona = info[0];
  if (info[1] & 0x10000) p.cred.ruid = p.cred.euid = p.cred.svuid = info[2];
  if (info[1] & 0x20000) p.cred.rgid = p.cred.egid = p.cred.svgid = info[3];
}

Proc* by_host_pid(int32_t hp) {
  for (auto& p : g->procs)
    if (p.used && p.host_pid == hp) return &p;
  return nullptr;
}

// Copies a NULL-terminated guest string array into the host heap.
// True when --only names this program (or is not given).
bool only_matches(const char* gpath) {
  if (!g_log_only[0]) return true;
  const char* base = strrchr(gpath, '/');
  base = base ? base + 1 : gpath;
  size_t n = strlen(base);
  for (const char* p = g_log_only; *p;) {
    const char* e = strchr(p, ',');
    size_t len = e ? static_cast<size_t>(e - p) : strlen(p);
    if (len == n && strncmp(p, base, n) == 0) return true;
    p += len + (e ? 1 : 0);
  }
  return false;
}

// The strings added to a program's environment, into `out` (room for 17): the --guest-env
// ones, or none of them when --only names other programs (some daemons do not survive a
// changed environment), and the panel's, which every program gets. Returns how many.
int guest_env(const char* gpath, const char** out) {
  int n = 0;
  if (only_matches(gpath))
    for (int i = 0; i < g_nguest_env; ++i) {
      // A later --guest-env of the same name replaces this one (ikernel.args, which follows
      // the app's options, overrides them): a guest's getenv finds the first of a name.
      const char* eq = strchr(g_guest_env[i], '=');
      size_t len = eq ? static_cast<size_t>(eq - g_guest_env[i]) + 1 : strlen(g_guest_env[i]) + 1;
      bool replaced = false;
      for (int j = i + 1; j < g_nguest_env && !replaced; ++j)
        replaced = strncmp(g_guest_env[i], g_guest_env[j], len) == 0;
      if (!replaced) out[n++] = g_guest_env[i];
    }
#if defined(__OHOS__) && !defined(NDEBUG)
  if (loader::macos_profile() && log_on(Log::kFrames) && n < 16 &&
      (strstr(gpath, "/Resources/mbsystemadministration") ||
       strstr(gpath, "/MacOS/diskimagescontroller") ||
       strstr(gpath, "/SharedSupport/SetupAssistantSpringboard")))
    out[n++] = "OS_ACTIVITY_DT_MODE=1";
#endif
  if (g_panel_env) out[n++] = g_panel_env;
  return n;
}

// `extra`: strings appended to the copy (--guest-env, for every program's environment).
char** copy_strings(uint64_t arr, const char* const* extra = nullptr, int nextra = 0) {
  const uint64_t* v = reinterpret_cast<const uint64_t*>(arr);
  size_t n = 0;
  while (v && v[n]) ++n;
  char** r = static_cast<char**>(calloc(n + nextra + 1, sizeof(char*)));
  for (size_t i = 0; i < n; ++i) r[i] = strdup(reinterpret_cast<const char*>(v[i]));
  for (int i = 0; i < nextra; ++i) r[n + i] = strdup(extra[i]);
  return r;
}

const int kSigMap[][2] = {  // Darwin, Linux (those that differ)
    {7, 0} /*SIGEMT*/, {10, SIGBUS}, {12, SIGSYS}, {16, SIGURG}, {17, SIGSTOP}, {18, SIGTSTP},
    {19, SIGCONT}, {20, SIGCHLD}, {23, SIGIO}, {29, 0} /*SIGINFO*/, {30, SIGUSR1}, {31, SIGUSR2},
    {21, SIGTTIN}, {22, SIGTTOU}, {24, SIGXCPU}, {25, SIGXFSZ}, {26, SIGVTALRM}, {27, SIGPROF},
    {28, SIGWINCH}};

int wait_status_to_darwin(int st) {
  if (WIFSIGNALED(st)) return (st & ~0x7f) | (linux_signal_to_darwin(WTERMSIG(st)) & 0x7f);
  if (WIFSTOPPED(st)) return (linux_signal_to_darwin(WSTOPSIG(st)) << 8) | 0x7f;
  return st;
}

}  // namespace

int darwin_signal_to_linux(int sig) {
  for (auto& m : kSigMap)
    if (m[0] == sig) return m[1];
  return sig;
}

int linux_signal_to_darwin(int sig) {
  for (auto& m : kSigMap)
    if (m[1] == sig && m[1]) return m[0];
  return sig;
}

namespace {
const char* const kSlotNames[8] = {"personas", "fileports"};
}

void* shared_slot(const char* name, size_t size) {
  for (int i = 0; i < 8; ++i)
    if (kSlotNames[i] && strcmp(kSlotNames[i], name) == 0) {
      // Made by the first process (before any fork), so every process has the same pointer.
      if (!g->slots[i]) g->slots[i] = shm::alloc(size);
      return g->slots[i];
    }
  return nullptr;
}

void init_first(int32_t pid) {
  g = shm::make<Table>();
  g->next_pid = pid + 1;
  shared_slot("personas", 32 * 1024);
  shared_slot("fileports", 64 * 1024);
  Proc& p = g->procs[0];
  p.used = true;
  p.pid = pid;
  p.ppid = 0;
  bind_host_pid(p, getpid());
  p.task = 0;
  p.persona = kNoPersona;
  if (loader::macos_profile()) {
    audit_device::init();
    g->next_audit_session = kBootAuditSession + 1;
    auto* session = shm::make<AuditSession>();
    session->info.audit_uid = UINT32_MAX;  // AU_DEFAUDITID
    session->info.terminal_address_type = 4;  // AU_IPv4
    session->info.session = kBootAuditSession;
    session->info.flags = 1;  // AU_SESSION_FLAG_IS_INITIAL
    g->audit_sessions = session;
    session->members = 1;
    p.audit.store(session, std::memory_order_relaxed);
  }
  g_self = 0;
}

int32_t self_pid() { return self().pid; }

uint32_t self_pidversion() {
  return loader::macos_profile() ? 1 + self().execs.load() : 1;
}

uint32_t pidversion_of(int32_t pid) {
  shm::Hold hold(g->lock);
  const Proc* target = by_pid(pid);
  if (!target || target->exited) return 0;
  return loader::macos_profile() ? 1 + target->execs.load() : 1;
}

int get_responsible_pid(int32_t pid, int32_t* responsible) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  if (!p || p->exited) return d::ESRCH_;
  if (p != &self() && cred().euid != 0 && cred().euid != p->cred.euid) return d::EPERM_;
  *responsible = p->responsible_pid ? p->responsible_pid : p->pid;
  return 0;
}

int set_responsible_pid(int32_t pid, int32_t responsible) {
  const bool launch_proxy = strcmp(g_exe_path, "/usr/libexec/xpcproxy") == 0;
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  if (!p || p->exited) return d::ESRCH_;
  if (p != &self() && (cred().euid != 0 || p->ppid != self().pid)) return d::EPERM_;
  if (!responsible || responsible == p->pid) {
    p->responsible_pid = 0;
    return 0;
  }
  if (cred().euid != 0 && !launch_proxy) return d::EPERM_;
  Proc* owner = by_pid(responsible);
  if (!owner || owner->exited) return d::ESRCH_;
  p->responsible_pid = responsible;
  return 0;
}

std::atomic<uint32_t>* events_word() { return g ? &g->events : nullptr; }

bool event_state(int32_t pid, uint32_t* execs, uint32_t* forks, bool* exited, int32_t* status) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  *execs = p->execs;
  *forks = p->forks;
  *exited = p->exited;
  *status = p->status;
  return true;
}

trap::Sys deny_debug_attach() {
  shm::Hold hold(g->lock);
  if (prctl(PR_SET_DUMPABLE, 0L, 0L, 0L, 0L) != 0)
    return trap::Sys::fail(d::err(errno));
  self().deny_attach = true;
  ILOG(kLoad, "guest pid %d enabled attach protection", self().pid);
  return trap::Sys::ok();
}

int task_for_caller(int32_t pid) {
  shm::Hold hold(g->lock);
  Proc* target = by_pid(pid);
  if (!target || target->exited || (target != &self() && target->deny_attach))
    return -1;
  return target->task;
}

int task_of_pid(int32_t pid) {
  Proc* p = by_pid(pid);
  return p && !p->exited ? p->task : -1;
}

void exec_image(const char* path_in, const char* const* argv_in, const char* const* envp_in) {
  // Copy everything that may live in the old image first.
  char path_buf[1024];
  snprintf(path_buf, sizeof path_buf, "%s", path_in);
  int argc = 0, nenv = 0;
  while (argv_in && argv_in[argc]) ++argc;
  while (envp_in && envp_in[nenv]) ++nenv;
  char** argv = static_cast<char**>(calloc(argc + 1, sizeof(char*)));
  char** envp = static_cast<char**>(calloc(nenv + 1, sizeof(char*)));
  for (int i = 0; i < argc; ++i) argv[i] = strdup(argv_in[i]);
  for (int i = 0; i < nenv; ++i) envp[i] = strdup(envp_in[i]);

  snprintf(g_exe_path, 1024, "%s", path_buf);
  {
    shm::Hold hold(g->lock);
    snprintf(self().path, sizeof self().path, "%s", path_buf);
    memset(self().image_uuid, 0, sizeof self().image_uuid);
    self().has_cdhash = false;
  }
  {
    // The host thread name shows the guest program in ps/top (15 characters).
    const char* base = strrchr(path_buf, '/');
    prctl(PR_SET_NAME, base ? base + 1 : path_buf, 0, 0, 0);
    log_program(base ? base + 1 : path_buf);
  }

  ILOG(kLoad, "exec %s: fd0 %s", path_buf, fcntl(0, F_GETFD) >= 0 ? "open" : "closed");
  iosurface::reset();
  gpu::reset();
  loader::reset_and_map_shared_cache(loader::shared_cache_dir());
  commpage::install();
  loader::Image exe;
  if (int e = loader::map_executable(path_buf, &exe)) {
    logf("ikernel: cannot load %s: errno %d", path_buf, e);
    on_exit(127 << 8);
    _exit(127);
  }
  {
    shm::Hold hold(g->lock);
    memcpy(self().image_uuid, exe.uuid, sizeof exe.uuid);
    memcpy(self().cdhash, exe.cdhash, sizeof exe.cdhash);
    self().names = exe.names;
    self().has_cdhash = exe.has_cdhash;
  }
  // The Sandbox policy puts a program into a sandbox as it is entered when its signature
  // names a profile, or when it is an app (those run in containers). "temporary-sandbox"
  // is the profile of daemons that have none of their own yet: it restricts nothing, and
  // such a process does not count as sandboxed (LaunchServices lets it map its database).
  static const char* const kProfileKeys[] = {"com.apple.private.sandbox.profile:embedded",
                                             "com.apple.private.sandbox.profile", "seatbelt-profiles"};
  bool profile = strstr(path_buf, "/var/containers/Bundle/Application/") != nullptr;
  char value[128];
  for (const char* key : kProfileKeys)
    if (trap::entitlement(path_buf, key, value, sizeof value) && strcmp(value, "temporary-sandbox")) profile = true;
  if (trap::entitlement(path_buf, "com.apple.private.security.container-required", value, sizeof value)) profile = true;
  if (profile) set_sandboxed();
  if (loader::macos_profile() && strstr(path_buf, "/MacOS/loginwindow"))
    ILOG(kLoad, "macOS login handoff pid %d mapped CDHash %d", self().pid, exe.has_cdhash);
  if (loader::macos_profile() && (strstr(path_buf, "/SetupAssistantSpringboard") ||
      strstr(path_buf, "/MacOS/loginwindow") || strstr(path_buf, "/MacOS/SecurityAgent") ||
      strstr(path_buf, "/MacOS/authd") || strstr(path_buf, "/MacOS/Finder") ||
      strstr(path_buf, "/CoreServices/UserAccountUpdater") ||
      strstr(path_buf, "/ScreenTimeUAUTool") || strstr(path_buf, "/ScreenTimeAgent") ||
      strstr(path_buf, "/UsageTrackingAgent") ||
      strstr(path_buf, "/libexec/diskimagesiod") || strstr(path_buf, "/MacOS/diskimagescontroller") ||
      strstr(path_buf, "/MacOS/Setup Assistant")))
    ILOG(kLoad, "macOS exec domain pid %d session %u program %s",
         self().pid, audit_info().session, strrchr(path_buf, '/') + 1);
  probes_enable(only_matches(path_buf));
  ThreadHost* th = current_thread();
  if (!th) th = thread_prepare();
  th->host_tid = static_cast<int32_t>(gettid());
  th->thread_port = ipc::kobject_port(mig::Kobj::kThread, 0);
  th->reply_port = 0;
  // An execve's call does not return to the old image: the thread is in no call.
  th->in_call = nullptr;
  th->call_state = 0;
  th->suspend_count = 0;
  th->stopped = 0;

  uint64_t lo, hi;
  uint64_t sp = loader::build_stack(exe, path_buf, argc, argv, envp, &lo, &hi, th->thread_port);
  loader::Image dyld;
  if (int e = loader::map_dylinker("/usr/lib/dyld", &dyld)) fatal("cannot load dyld: errno %d", e);

  // posix_spawn with START_SUSPENDED: hold until task_resume/pid_resume.
  bool warned_suspend = false;
  while (true) {
    uint32_t seq = self().suspend_seq.load();
    if (__atomic_load_n(&self().suspend_count, __ATOMIC_ACQUIRE) <= 0) break;
    if (!shm::wait(&self().suspend_seq, seq,
                   !warned_suspend && loader::macos_profile() ? 5000000000LL : -1) &&
        __atomic_load_n(&self().suspend_count, __ATOMIC_ACQUIRE) > 0) {
      warned_suspend = true;
      ILOG(kLoad, "macOS spawn waiting for resume pid %d host %d", self().pid, getpid());
    }
  }

  ILOG(kLoad, "exec %s: dyld %#llx sp %#llx", path_buf, (unsigned long long)dyld.entry,
       (unsigned long long)sp);
  threads::GuestRegs r{};
  // A CPU-bound loop may never enter a guest trap. Sample only this
  // process, on a bounded schedule in diagnostic builds.
#if defined(__OHOS__) && !defined(NDEBUG)
  if (loader::macos_profile() && log_on(Log::kFrames) &&
      macos_sample_program && strcmp(macos_sample_program, "rootless-init")) {
    pthread_t sampler;
    // The native child also contains Harmony IPC workers without a
    // ThreadHost stack. Sample the exec thread directly. A process-wide
    // signal would fan out to those workers through dump_guest_threads.
    if (!create_host_thread(&sampler, nullptr, [](void* arg) -> void* {
          const auto tid = static_cast<int>(reinterpret_cast<intptr_t>(arg));
          // launchWorkspace may begin long after the first 20 s, after the
          // console user is assigned. Sample only this exec thread.
          const bool desktop = macos_sample_program && (!strcmp(macos_sample_program, "loginwindow") ||
                                                        !strcmp(macos_sample_program, "Finder") ||
                                                        !strcmp(macos_sample_program, "ScreenTimeAgent") ||
                                                        !strcmp(macos_sample_program, "UsageTrackingAgent") ||
                                                        !strcmp(macos_sample_program, "dasd"));
          for (int n = 0; n < (desktop ? 8 : 4); ++n) {
            timespec remaining{n < 4 ? 5 : 12, 0};
            while (nanosleep(&remaining, &remaining) != 0 && errno == EINTR) {}
            if (syscall(SYS_tgkill, getpid(), tid, kDumpSignal) < 0) break;
          }
          return nullptr;
        }, reinterpret_cast<void*>(static_cast<intptr_t>(gettid()))))
      pthread_detach(sampler);
  }
#endif
  r.pc = dyld.entry;
  r.sp = sp;
  idroid_enter_guest_regs(&r.x[0]);
}

void on_exit(int status) {
  if (!g) return;
  if (macos_sample_program && !strcmp(macos_sample_program, "rootless-init"))
    trap::report_boot_cost();
  if (self().pid == 1 || log_on(Log::kLoad))
    logf("ikernel: pid %d (%s) exits, status %#x", self().pid, self().path, status);
  {
    shm::Hold h(g->lock);
    self().status = status;
    mark_exited(self());  // its task slot may be reused; the entry waits for the reaper
    if (g->identity_pid == self().pid) {
      g->identity_pid = 0;
      shm::wake_all(&g->identity_epoch);
    }
  }
  shm::wake_all(&g->events);
  ipc::task_destroy(self().task);
  self().task_gone = true;
}

// A process that is killed (SIGKILL from another guest, from Android, a crash inside the
// kernel) never gets to say so. Its parent finds out here: called from time to time in
// every process that has children, it marks those that have died exited (EVFILT_PROC
// then tells the guest, which reaps them) and ends their tasks. Returns whether this
// process has children that run.
bool poll_children() {
  struct Child { int slot; pid_t host; };
  static thread_local Child kids[kMaxProcs];
  int n = 0;
  {
    shm::Hold h(g->lock);
    for (int k = 0; k < kMaxProcs; ++k) {
      Proc& p = g->procs[k];
      if (!p.used || p.exited || p.ppid != self().pid || p.host_pid <= 0) continue;
      kids[n++] = {k, p.host_pid};
    }
  }
  bool running = false;
  for (int i = 0; i < n; ++i) {
    siginfo_t si{};
    // WNOWAIT: the guest's wait4 collects it.
    if (waitid(P_PID, static_cast<id_t>(kids[i].host), &si, WEXITED | WNOHANG | WNOWAIT) != 0 || si.si_pid == 0) {
      running = true;
      continue;
    }
    int task = -1;
    {
      shm::Hold h(g->lock);
      Proc& p = g->procs[kids[i].slot];
      if (!p.used || p.exited || p.host_pid != kids[i].host) continue;  // said so itself meanwhile
      // It ended without saying so: by a signal of the host's (the guest's own faults and
      // exits are reported by the process itself).
      logf("ikernel: pid %d (%s, host %d) ended without notice: %s %d", p.pid, p.path, kids[i].host,
           si.si_code == CLD_EXITED ? "exit status" : "host signal", si.si_status);
      p.status = si.si_code == CLD_EXITED ? (si.si_status & 0xff) << 8 : linux_signal_to_darwin(si.si_status) & 0x7f;
      mark_exited(p);
      if (g->identity_pid == p.pid) {
        g->identity_pid = 0;
        shm::wake_all(&g->identity_epoch);
      }
      if (!p.task_gone) { task = p.task; p.task_gone = true; }
    }
    if (task >= 0) ipc::task_destroy(task);
    shm::wake_all(&g->events);
  }
  return running;
}

// posix_spawn(pid_t* pid, const char* path, struct _posix_spawn_args_desc* adesc,
//             char** argv, char** envp)
trap::Sys posix_spawn(trap::Ctx& c, const uint64_t* a) {
  char hpath[path::kMax];
  const char* gpath = reinterpret_cast<const char*>(a[1]);
  if (int e = path::resolve(gpath, true, hpath)) {
    ILOG(kLoad, "posix_spawn %s: resolve errno %d", gpath, e);
    return trap::Sys::fail(e);
  }
  if (access(hpath, X_OK) != 0) {
    const int error = errno;
    ILOG(kLoad, "posix_spawn %s: access errno %d", gpath, error);
    return trap::Sys::fail(d::err(error));
  }
  ILOG(kLoad, "posix_spawn requested: %s", gpath);

  short flags = 0;
  uint64_t fa = 0, pa = 0;
  AuditSession* spawn_audit = nullptr;
  struct SpawnPortAction {
    int32_t type;
    uint32_t reserved, port, mask, behavior;
    int32_t which;
  };
  static_assert(sizeof(SpawnPortAction) == 24);
  SpawnPortAction actions[64];
  int32_t action_count = 0;
  uint32_t sigmask = 0;
  uint32_t persona[4] = {};
  bool have_persona = false;
  bool spawn_sandbox = false;
  char spawn_container[512] = {};
  if (a[2]) {
    const uint64_t* desc = reinterpret_cast<const uint64_t*>(a[2]);
    uint64_t attr = desc[1];
    fa = desc[3];
    pa = desc[5];
    // Snapshot the port actions before allocating a task. XNU PSPA_AU_SESSION
    // carries a send right in the spawning task, never a numeric session id.
    if (pa) {
      if (desc[4] < 8 || !vm::range_in_guest(pa, 8) ||
          copy_local(&action_count, reinterpret_cast<const void*>(pa + 4), 4) != 4)
        return trap::Sys::fail(d::EFAULT_);
      if (action_count < 0 || action_count > 64) return trap::Sys::fail(d::EINVAL_);
      size_t bytes = size_t(action_count) * sizeof(SpawnPortAction);
      if (bytes > desc[4] - 8) return trap::Sys::fail(d::EINVAL_);
      if (bytes && (!vm::range_in_guest(pa + 8, bytes) ||
          copy_local(actions, reinterpret_cast<const void*>(pa + 8), bytes) != static_cast<ssize_t>(bytes)))
        return trap::Sys::fail(d::EFAULT_);
      for (int i = 0; i < action_count; ++i) {
        if (!loader::macos_profile() || actions[i].type != 2) continue;
        uint64_t object = 0;
        if (ipc::kobject_of(actions[i].port, &object, true) != mig::Kobj::kAuditSession || !object) {
          ILOG(kMissing, "macOS spawn audit: invalid port action");
          return trap::Sys::fail(d::EINVAL_);
        }
        // These objects are kernel-owned for the lifetime of the boot.
        spawn_audit = reinterpret_cast<AuditSession*>(object);
      }
    }
    if (desc[6] >= 8 && desc[7]) {
      // _posix_spawn_mac_policy_extensions: {alloc, count, {policy name[128], data, length}...}.
      // Data for the "Sandbox" policy is sandbox_spawnattrs_t: container length at +0x0c and
      // null-terminated container path at +0x50 (_sandbox_spawnattrs_setcontainer).
      const uint8_t* mx = reinterpret_cast<const uint8_t*>(desc[7]);
      int32_t count;
      memcpy(&count, mx + 4, 4);
      for (int32_t i = 0; i < count && 8 + (i + 1) * 144ull <= desc[6]; ++i) {
        const uint8_t* ent = mx + 8 + i * 144ull;
        if (!strncmp(reinterpret_cast<const char*>(ent), "Sandbox", 128)) {
          spawn_sandbox = true;
          uint64_t sdata = 0, slen = 0;
          memcpy(&sdata, ent + 128, 8);
          memcpy(&slen, ent + 136, 8);
          if (sdata && slen > 0x50 && vm::range_in_guest(sdata, 0x51)) {
            uint32_t clen = 0;
            memcpy(&clen, reinterpret_cast<const void*>(sdata + 0x0c), 4);
            if (clen > 0 && clen < sizeof(spawn_container) && 0x50ull + clen <= slen &&
                vm::range_in_guest(sdata + 0x50, clen)) {
              memcpy(spawn_container, reinterpret_cast<const void*>(sdata + 0x50), clen);
              spawn_container[clen] = 0;
            } else {
              const char* cp = reinterpret_cast<const char*>(sdata + 0x50);
              if (cp[0] == '/') {
                uint64_t maxn = slen - 0x50;
                if (maxn >= sizeof(spawn_container)) maxn = sizeof(spawn_container) - 1;
                size_t n = strnlen(cp, static_cast<size_t>(maxn));
                memcpy(spawn_container, cp, n);
                spawn_container[n] = 0;
              }
            }
          }
        }
      }
    }
    if (desc[10] >= 16 && desc[11]) {
      // _posix_spawn_persona_info: id, flags, uid, gid, ...
      memcpy(persona, reinterpret_cast<void*>(desc[11]), 16);
      have_persona = true;
      ILOG(kLoad, "posix_spawn %s: persona id %u flags %#x uid %u gid %u", gpath, persona[0], persona[1],
           persona[2], persona[3]);
    }
    if (attr) {
      memcpy(&flags, reinterpret_cast<void*>(attr), 2);
      memcpy(&sigmask, reinterpret_cast<uint8_t*>(attr) + 8, 4);
    }
  }
  (void)sigmask;
  bool setexec = flags & 0x40;
  char** argv = copy_strings(a[3]);
  bool login_proxy = false;
  if (loader::macos_profile() && !strcmp(gpath, "/usr/libexec/xpcproxy") && argv)
    for (auto arg = argv; *arg; ++arg)
      if (!strncmp(*arg, "com.apple.loginwindow", 21)) login_proxy = true;
  const bool login_image = loader::macos_profile() && strstr(gpath, "/MacOS/loginwindow");
  const char* added[17];
  const int nadded = guest_env(gpath, added);
  char** envp = copy_strings(a[4], added, nadded);
  if (!spawn_container[0] && envp) {
    // Fallback when launchd/runningboardd passes the app's Data container via
    // CFFIXED_USER_HOME or HOME without sandbox_spawnattrs_setcontainer.
    auto is_container_home = [](const char* v) {
      return strncmp(v, "/private/var/mobile/Containers/Data/", 36) == 0 ||
             strncmp(v, "/var/mobile/Containers/Data/", 28) == 0 ||
             strncmp(v, "/private/var/containers/Data/", 29) == 0;
    };
    const char* found = nullptr;
    for (char** s = envp; *s; ++s) {
      if (strncmp(*s, "CFFIXED_USER_HOME=", 18) == 0 && is_container_home(*s + 18)) {
        found = *s + 18;
        break;
      }
      if (!found && strncmp(*s, "HOME=", 5) == 0 && is_container_home(*s + 5)) found = *s + 5;
    }
    if (found) snprintf(spawn_container, sizeof spawn_container, "%s", found);
  }

  int32_t pid;
  int slot;   // the child's task
  int pslot;  // its process table slot
  if (setexec) {
    pid = self().pid;
    slot = self().task;
    pslot = g_self;
    if (spawn_audit) move_session(self(), spawn_audit);
    if (have_persona) {
      shm::Hold h(g->lock);
      adopt_persona(self(), persona);
    }
    if (spawn_sandbox) self().sandboxed = true;
    if (spawn_container[0]) {
      shm::Hold h(g->lock);
      snprintf(self().container, sizeof self().container, "%s", spawn_container);
    }
  } else {
    shm::Hold h(g->lock);
    pslot = -1;
    for (int k = 0; k < kMaxProcs; ++k)
      if (!g->procs[k].used) { pslot = k; break; }
    if (pslot < 0) return trap::Sys::fail(d::EAGAIN_);
    pid = g->next_pid++;
    slot = ipc::task_create_for_spawn(pid, self().task);
    if (slot < 0) return trap::Sys::fail(d::EAGAIN_);
    Proc& p = g->procs[pslot];
    memset(static_cast<void*>(&p), 0, sizeof p);
    p.used = true;
    p.pid = pid;
    p.ppid = self().pid;
    p.cred = self().cred;
    p.deny_attach = self().deny_attach;
    {
      shm::Hold guard(g->audit_lock);
      move_session_locked(p, spawn_audit ? spawn_audit : self().audit.load());
    }
    p.quarantine = self().quarantine;
    if (self().pid != 1)
      p.responsible_pid = self().responsible_pid ? self().responsible_pid : self().pid;
    p.qos_latency = self().qos_latency;
    p.qos_throughput = self().qos_throughput;
    p.persona = self().persona;
    p.sandboxed = self().sandboxed || spawn_sandbox;
    if (spawn_container[0]) snprintf(p.container, sizeof p.container, "%s", spawn_container);
    else memcpy(p.container, self().container, sizeof p.container);
    if (have_persona) adopt_persona(p, persona);
    self().forks++;
    shm::wake_all(&g->events);
    p.task = slot;
    p.suspend_count = (flags & 0x80) ? 1 : 0;  // POSIX_SPAWN_START_SUSPENDED
    snprintf(p.path, sizeof p.path, "%s", gpath);
  }

  // Port actions: special ports for the child (TASK_BOOTSTRAP_PORT, ...).
  if (pa) {
    for (int i = 0; i < action_count; ++i) {
      const int type = actions[i].type, which = actions[i].which;
      const uint32_t port = actions[i].port;
      if (type == 2 && spawn_audit) {
        if (strstr(gpath, "SetupAssistantSpringboard") || login_image || login_proxy)
          ILOG(kLoad, "macOS spawn audit: pid %d setexec %d inherited via port", pid, setexec);
        continue;
      }
      ILOG(kLoad, "posix_spawn %s: port action type %d port %#x which %d", gpath, type, port, which);
      if (type == 0) ipc::special_port_set(slot, which, port);          // PSPA_SPECIAL
      else if (type == 4) ipc::registered_set(slot, which, port);       // PSPA_REGISTERED_PORTS
      else ILOG(kMissing, "posix_spawn port action type %d", type);
    }
  }

  if (login_proxy || login_image)
    ILOG(kLoad, "macOS login handoff pid %d proxy %d setexec %d suspended %d",
         pid, login_proxy, setexec, !!(flags & 0x80));
  pid_t host = setexec ? 0 : ::fork();
  if (host < 0) {
    const int error = errno;
    {
      shm::Hold h(g->lock);
      mark_exited(g->procs[pslot]);
      g->procs[pslot].used = false;
    }
    ipc::task_destroy(slot);
    return trap::Sys::fail(d::err(error));
  }
  if (host > 0) {
    {
      shm::Hold h(g->lock);
      bind_host_pid(g->procs[pslot], host);
    }
    if (a[0]) memcpy(reinterpret_cast<void*>(a[0]), &pid, 4);
    for (char** s = argv; *s; ++s) free(*s);
    for (char** s = envp; *s; ++s) free(*s);
    free(argv);
    free(envp);
    ILOG(kTrap, "  posix_spawn %s -> pid %d (host %d, task %d)", gpath, pid, host, slot);
    return trap::Sys::ok();
  }

  // Child (or exec in place).
  if (!setexec) {
    g_self = pslot;
    {
      shm::Hold h(g->lock);
      bind_host_pid(g->procs[pslot], getpid());
    }
    ipc::become_task(slot);
    threads::reset_after_fork();
    kevent::reset_after_fork();
    gpu::reset_after_fork();
    iosurface::reset_after_fork();
    iokit::reset_after_fork();
    trap::reset_sync_after_fork();
  }
  // File actions.
  bool keep[1025] = {};
  if (fa) {
    int count;
    memcpy(&count, reinterpret_cast<uint8_t*>(fa) + 4, 4);
    for (int i = 0; i < count && i < 256; ++i) {
      const uint8_t* act = reinterpret_cast<const uint8_t*>(fa) + 8 + i * 1040;
      int type, fd;
      memcpy(&type, act, 4);
      memcpy(&fd, act + 4, 4);
      if (loader::cache_descriptor(fd)) continue;
      if (type == 2) {
        int nfd;
        memcpy(&nfd, act + 8, 4);
        if (loader::cache_descriptor(nfd)) continue;
        if (nfd >= 0 && nfd < 1024) keep[nfd] = true;
      }
      else if (fd >= 0 && fd < 1024 && type != 1) keep[fd] = true;
      switch (type) {
        case 0: {  // OPEN
          int oflag;
          uint16_t mode;
          memcpy(&oflag, act + 8, 4);
          memcpy(&mode, act + 12, 2);
          char hp[path::kMax];
          if (path::resolve(reinterpret_cast<const char*>(act + 14), !(oflag & d::O_NOFOLLOW_), hp) == 0) {
            int nfd = open(hp, d::open_flags_to_linux(oflag), mode);
            if (nfd >= 0 && nfd != fd) {
              dup2(nfd, fd);
              close(nfd);
            }
          }
          break;
        }
        case 1: close(fd); break;                                      // CLOSE
        case 2: { int nfd; memcpy(&nfd, act + 8, 4); dup2(fd, nfd); break; }  // DUP2
        case 3: { int fl = fcntl(fd, F_GETFD); if (fl >= 0) fcntl(fd, F_SETFD, fl & ~FD_CLOEXEC); break; }
        case 5: path::chdir(reinterpret_cast<const char*>(act + 8)); break;  // CHDIR
        default: ILOG(kMissing, "posix_spawn file action %d", type); break;
      }
    }
  }
  if (flags & 0x4000) {  // CLOEXEC_DEFAULT: descriptors no action named are closed
    for (int fd = 0; fd < 1024; ++fd)
      if (!keep[fd] && fd != kLogFd && !system_jobs::is_backing_fd(fd) && !setup_disk::reserved(fd)) close(fd);
  }
  if (flags & 0x400) setsid();  // SETSID
  if (login_proxy || login_image)
    ILOG(kLoad, "macOS login handoff pid %d host %d file actions complete", pid, getpid());
  if (setexec) note_exec();
  exec_image(gpath, argv, envp);
}

// fork(): the child is a copy of this process (the host's fork) with only the calling
// thread, as a new task with an empty port space that inherits the special ports.
// Returns the child's pid and 0 to the parent, and (anything, 1) to the child.
trap::Sys fork() {
  int32_t pid;
  int slot, pslot = -1;
  {
    shm::Hold h(g->lock);
    for (int k = 0; k < kMaxProcs; ++k)
      if (!g->procs[k].used) { pslot = k; break; }
    if (pslot < 0) return trap::Sys::fail(d::EAGAIN_);
    pid = g->next_pid++;
    slot = ipc::task_create_for_spawn(pid, self().task);
    if (slot < 0) return trap::Sys::fail(d::EAGAIN_);
    Proc& p = g->procs[pslot];
    memset(static_cast<void*>(&p), 0, sizeof p);
    p.used = true;
    p.pid = pid;
    p.ppid = self().pid;
    p.cred = self().cred;
    p.deny_attach = self().deny_attach;
    {
      shm::Hold guard(g->audit_lock);
      move_session_locked(p, self().audit.load());
    }
    p.quarantine = self().quarantine;
    if (self().pid != 1)
      p.responsible_pid = self().responsible_pid ? self().responsible_pid : self().pid;
    p.qos_latency = self().qos_latency;
    p.qos_throughput = self().qos_throughput;
    p.persona = self().persona;
    p.sandboxed = self().sandboxed;
    memcpy(p.container, self().container, sizeof p.container);
    p.task = slot;
    snprintf(p.path, sizeof p.path, "%s", self().path);
    memcpy(p.image_uuid, self().image_uuid, sizeof p.image_uuid);
    p.names = self().names;
    p.has_cdhash = self().has_cdhash;
    memcpy(p.cdhash, self().cdhash, sizeof p.cdhash);
    self().forks++;
    shm::wake_all(&g->events);
  }
  pid_t host = ::fork();
  if (host < 0) {
    int e = errno;
    shm::Hold h(g->lock);
    mark_exited(g->procs[pslot]);
    g->procs[pslot].used = false;
    return trap::Sys::fail(d::err(e));
  }
  if (host > 0) {
    shm::Hold h(g->lock);
    bind_host_pid(g->procs[pslot], host);
    ILOG(kTrap, "  fork -> pid %d (host %d, task %d)", pid, host, slot);
    return trap::Sys::ok(static_cast<uint64_t>(pid), 0);
  }
  g_self = pslot;
  {
    shm::Hold h(g->lock);
    bind_host_pid(g->procs[pslot], getpid());
  }
  ipc::become_task(slot);
  threads::reset_after_fork();
  kevent::reset_after_fork();
  gpu::reset_after_fork();
  iosurface::reset_after_fork();
  iokit::reset_after_fork();
  trap::reset_sync_after_fork();
  if (ThreadHost* th = current_thread()) {
    th->host_tid = static_cast<int32_t>(gettid());
    th->thread_port = ipc::kobject_port(mig::Kobj::kThread, 0);
    th->reply_port = 0;
  }
  return trap::Sys::ok(static_cast<uint64_t>(pid), 1);
}

// execve(path, argv, envp)
trap::Sys execve(trap::Ctx& c, const uint64_t* a) {
  char hpath[path::kMax];
  const char* gpath = reinterpret_cast<const char*>(a[0]);
  if (int e = path::resolve(gpath, true, hpath)) {
    ILOG(kLoad, "execve %s: resolve errno %d", gpath, e);
    return trap::Sys::fail(e);
  }
  if (access(hpath, X_OK) != 0) {
    const int error = errno;
    ILOG(kLoad, "execve %s: access errno %d", gpath, error);
    return trap::Sys::fail(d::err(error));
  }
  char path_copy[1024];
  snprintf(path_copy, sizeof path_copy, "%s", gpath);
  char** argv = copy_strings(a[1]);
  const char* added[17];
  const int nadded = guest_env(gpath, added);
  char** envp = copy_strings(a[2], added, nadded);
  // Other threads of the old image end with it (exec keeps only the calling thread).
  threads::kill_others();
  threads::reset_after_fork();
  kevent::reset_after_fork();
  gpu::reset_after_fork();
  iosurface::reset_after_fork();
  iokit::reset_after_fork();
  trap::reset_sync_after_fork();
  note_exec();
  exec_image(path_copy, argv, envp);
}

// The identity the calling thread has assumed (settid), if any: that of the process whose
// pid is t_assumed_by. A fork's child (another pid) acts as its process again: XNU takes
// the child's credentials from the process, not from the forking thread.
static thread_local int32_t t_assumed_by;  // 0: none
static thread_local Cred t_cred;

static bool assumed() { return t_assumed_by && t_assumed_by == self().pid; }

Cred& cred() { return assumed() ? t_cred : self().cred; }

AuditInfo audit_info() {
  shm::Hold hold(g->audit_lock);
  const auto* session = self().audit.load(std::memory_order_relaxed);
  return session ? session->info : AuditInfo{};
}

bool task_audit_token(int32_t pid, uint32_t token[8]) {
  shm::Hold hold(g->lock);
  const Proc* target = by_pid(pid);
  if (!target || target->exited) return false;
  shm::Hold audit_hold(g->audit_lock);
  const auto* session = target->audit.load(std::memory_order_acquire);
  if (!session) return false;
  const auto& cr = target->cred;
  const uint32_t fields[] = {session->info.audit_uid, cr.euid, cr.egid, cr.ruid, cr.rgid,
                             static_cast<uint32_t>(pid), session->info.session, 1 + target->execs.load()};
  memcpy(token, fields, sizeof fields);
  return true;
}

static AuditSession* find_audit_session(uint32_t asid) {
  for (auto* session = g->audit_sessions; session; session = session->next)
    if (session->info.session == asid) return session;
  return nullptr;
}

void sample_directory_service(int32_t pid) {
  shm::Hold hold(g->lock);
  const auto* process = by_pid(pid);
  if (process && !process->exited && process->host_pid > 0 &&
      strcmp(process->path, "/usr/libexec/opendirectoryd") == 0)
    ::kill(process->host_pid, kDumpSignal);
}

int audit_info_for_session(uint32_t asid, AuditInfo* info) {
  shm::Hold hold(g->audit_lock);
  const auto* session = find_audit_session(asid);
  if (!session) return d::EINVAL_;
  *info = session->info;
  if (cred().euid != 0) info->masks[0] = info->masks[1] = UINT32_MAX;
  return 0;
}

int set_audit_flags(uint64_t flags) {
  shm::Hold hold(g->audit_lock);
  auto* session = self().audit.load(std::memory_order_relaxed);
  if (!session) return d::EINVAL_;
  const uint64_t current = session->info.flags;
  const uint64_t privileged = kAuditGraphicalAccess | kAuditConsoleAccess | kAuditAuthenticated;
  const bool root = cred().euid == 0;
  const uint64_t settable = root ? privileged : 0;
  const uint64_t clearable = root ? privileged : kAuditAuthenticated;
  if ((flags & ~current & ~settable) || (current & ~flags & ~clearable)) return d::EINVAL_;
  if (flags != current) {
    session->info.flags = flags;
    audit_device::publish(audit_device::Update, session->info, self().pid, self().cred);
  }
  return 0;
}

int set_audit_info(const AuditInfo& info) {
  if (cred().euid != 0) return d::EPERM_;
  if (info.terminal_address_type != 4 && info.terminal_address_type != 16) return d::EINVAL_;
  shm::Hold hold(g->audit_lock);
  auto* session = self().audit.load(std::memory_order_relaxed);
  if (!session) return d::EINVAL_;
  if (info.session == kAssignAuditSession) {
    if (g->next_audit_session == kAssignAuditSession) return d::ENOSPC_;
    // Session ports can retain the record after the last current member exits.
    auto* created = shm::make<AuditSession>();
    created->info = info;
    created->info.session = g->next_audit_session++;
    created->next = g->audit_sessions;
    g->audit_sessions = created;
    move_session_locked(self(), created);
    audit_device::publish(audit_device::Start, created->info, self().pid, self().cred);
    ILOG(kLoad, "macOS audit session %u created by pid %d", created->info.session, self().pid);
    return 0;
  }
  if (info.session != session->info.session) return d::EINVAL_;
  if (session->info.audit_uid != UINT32_MAX && session->info.audit_uid != info.audit_uid)
    return d::EINVAL_;
  if (memcmp(&session->info, &info, sizeof(info))) {
    session->info = info;
    audit_device::publish(audit_device::Update, info, self().pid, self().cred);
  }
  return 0;
}

uint64_t audit_session_object() {
  return reinterpret_cast<uint64_t>(self().audit.load(std::memory_order_acquire));
}

int audit_session_object(uint32_t asid, uint64_t* object) {
  shm::Hold hold(g->audit_lock);
  const auto* session = self().audit.load(std::memory_order_relaxed);
  if (asid != kAssignAuditSession && (!session || session->info.session != asid)) {
    if (cred().euid != 0) return d::EPERM_;
    session = find_audit_session(asid);
  }
  if (!session) return d::EINVAL_;
  *object = reinterpret_cast<uint64_t>(session);
  return 0;
}

uint32_t join_audit_session(uint64_t object) {
  shm::Hold hold(g->audit_lock);
  auto* session = reinterpret_cast<AuditSession*>(object);
  move_session_locked(self(), session);
  return session->info.session;
}

void set_task_qos(uint32_t latency, uint32_t throughput) {
  // Keep the Darwin policy on the guest task across exec.
  shm::Hold hold(g->lock);
  self().qos_latency = latency;
  self().qos_throughput = throughput;
}

Quarantine quarantine() {
  shm::Hold hold(g->lock);
  return self().quarantine;
}

void set_quarantine(const Quarantine& record) {
  shm::Hold hold(g->lock);
  self().quarantine = record;
}

trap::Sys identity_service(uint32_t operation) {
  using trap::Sys;
  char value[8];
  if (cred().euid != 0 ||
      !trap::entitlement(self().path, "com.apple.private.identitysvc", value, sizeof value) ||
      strcmp(value, "true"))
    return Sys::fail(d::EPERM_);

  constexpr uint32_t kRegister = 0, kWorker = 2, kDeregister = 4;
  uint32_t epoch;
  {
    shm::Hold hold(g->lock);
    const auto pid = self().pid;
    if (operation == kRegister) {
      if (g->identity_pid != pid) {
        g->identity_pid = pid;
        shm::wake_all(&g->identity_epoch);
        ILOG(kLoad, "guest identity resolver registered pid %d", pid);
      }
      return Sys::ok();
    }
    if (g->identity_pid != pid) return Sys::fail(d::EPERM_);
    if (operation == kDeregister) {
      g->identity_pid = 0;
      shm::wake_all(&g->identity_epoch);
      return Sys::ok();
    }
    if (operation != kWorker) return Sys::fail(d::EINVAL_);
    epoch = g->identity_epoch.load(std::memory_order_relaxed);
  }
  // Guest lookups go through userspace Mach services. The kernel currently
  // generates no identity work, so idle resolver threads wait for deregistration.
  while (g->identity_epoch.load(std::memory_order_acquire) == epoch)
    shm::wait(&g->identity_epoch, epoch, -1);
  return Sys::fail(d::EIO_);
}

int assume_identity(uint32_t uid, uint32_t gid) {
  if (self().cred.euid != 0) return d::EPERM_;
  if (uid == kAuthIdNone) {
    if (!assumed()) return d::EPERM_;
    t_assumed_by = 0;
    return 0;
  }
  if (assumed()) return d::EPERM_;
  t_cred = {uid, uid, uid, gid, gid, gid};
  t_assumed_by = self().pid;
  return 0;
}

// The Sandbox policy. Profiles are not evaluated here, so nothing is ever denied; what is
// kept is whether a process has had one applied, which programs ask about themselves
// (sandbox_check with no operation) and some insist on.
void set_sandboxed() { self().sandboxed = true; }

bool sandboxed(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p && p->sandboxed;
}

// Single-use data directory reference in the test guest. secinitd selects
// the container, and only the intended process image can open the reference.
// It never contains a host path or changes any host permissions.
namespace {
// The first launch asks for this leaf before it exists. Pin its parent
// until the guest creates it. The client may only refer to the named leaf.
bool activity_directory(const char* name) {
  constexpr char prefix[] = "/var/folders/";
  if (strncmp(name, prefix, sizeof prefix-1)) return false;
  const char* key = name + sizeof prefix-1;
  constexpr char allowed[] = "0123456789abcdefghijklmnopqrstuvwxyz_";
  return strspn(key, allowed) == 2 && key[2] == '/' && strspn(key+3, allowed) == 30 &&
         !strcmp(key+33, "/0/com.apple.ScreenTimeAgent/Store/Library/com.apple.DeviceActivity");
}

bool container_directory(const char* name, struct stat* info) {
  if (activity_directory(name)) {
    char host[path::kMax], resolved[path::kMax], expected[path::kMax];
    snprintf(expected, sizeof expected, "/private%s", name);
    if (path::resolve(name, false, host, resolved)) return false;
    const char* physical = resolved;
    if (!strncmp(physical, path::kMacDataMount, sizeof(path::kMacDataMount)-1))
      physical += sizeof(path::kMacDataMount)-1;
    if (strcmp(physical, expected)) return false;
    struct stat leaf{};
    if (!lstat(host, &leaf) ? !S_ISDIR(leaf.st_mode) : errno != ENOENT) return false;
    char* slash = strrchr(host, '/');
    if (!slash) return false;
    *slash = 0;
    return !lstat(host, info) && S_ISDIR(info->st_mode);
  }
  constexpr char prefix[] = "/Users/mine-test/Library/Containers/";
  constexpr char family[] = "/Users/mine-test/Library/Group Containers/";
  const bool group = !strncmp(name, family, sizeof family-1);
  if (!group && strncmp(name, prefix, sizeof prefix - 1)) return false;
  const char* id = name + (group ? sizeof family : sizeof prefix) - 1;
  if (group && strcmp(id, "group.com.apple.DeviceActivity")) return false;
  if (!*id || *id == '.') return false;
  const char* suffix = strchr(id, '/');
  if (suffix && strcmp(suffix, "/Data")) return false;
  char host[path::kMax], canonical[path::kMax];
  if (path::resolve(name, false, host, canonical)) return false;
  const char* relative = canonical;
  if (!strncmp(relative, path::kMacDataMount, sizeof(path::kMacDataMount)-1))
    relative += sizeof(path::kMacDataMount)-1;
  return !strcmp(relative, name) && !lstat(host, info) && S_ISDIR(info->st_mode);
}

bool extension_copy(void* local, uint64_t addr, size_t size, bool output = false) {
  if (!addr || !vm::range_in_guest(addr, size)) return false;
  auto* remote = reinterpret_cast<void*>(addr);
  return (output ? copy_local(remote, local, size) : copy_local(local, remote, size)) == ssize_t(size);
}
}

int container_extension(uint32_t call, uint64_t args) {
  uint64_t a[7]{};
  if (!extension_copy(a, args, call == 5 ? sizeof a : 24)) return d::EFAULT_;
  if (call == 5) {
    // Directory requests from the three guest brokers seen on 26B131.
    if (a[1] || !a[5] || a[5] > INT32_MAX) return d::ENOTSUP_;
    const bool group = !strcmp(self().path, "/usr/libexec/containermanagerd");
    const bool activity = !strcmp(self().path,
        "/System/Library/Frameworks/ManagedSettings.framework/Versions/A/ManagedSettingsAgent");
    if (!activity && !group && strcmp(self().path, "/usr/libexec/secinitd")) return d::ENOTSUP_;
    if (a[3] != (group || activity ? 0x30000u : 0x30020u)) return d::ENOTSUP_;
    const char* expected = activity ? "com.apple.app-sandbox.read-write" :
                           group ? "com.apple.sandbox.application-group" : "com.apple.sandbox.container";
    char cls[64];
    if (!extension_copy(cls, a[0], strlen(expected)+1)) return d::EFAULT_;
    if (memcmp(cls, expected, strlen(expected)+1)) return d::ENOTSUP_;
    ContainerLease lease{};
    if (!vm::range_in_guest(a[2], sizeof lease.directory)) return d::EFAULT_;
    const auto n = copy_local(lease.directory, reinterpret_cast<void*>(a[2]), sizeof lease.directory);
    if (n < 1 || !memchr(lease.directory, 0, n)) return d::EFAULT_;
    struct stat st{};
    if (group != bool(strstr(lease.directory, "/Library/Group Containers/"))) return d::ENOTSUP_;
    if (group && !strstr(lease.directory, "/group.com.apple.DeviceActivity")) return d::ENOTSUP_;
    if (activity != activity_directory(lease.directory)) return d::ENOTSUP_;
    if (!container_directory(lease.directory, &st)) return d::ENOENT_;
    lease.dev = st.st_dev;
    lease.ino = st.st_ino;
    uint64_t nonce[3];
    if (syscall(SYS_getrandom, nonce, sizeof nonce, 0) != sizeof nonce) return d::EIO_;
    snprintf(lease.key, sizeof lease.key, "mine-dir-%016llx%016llx",
             (unsigned long long)nonce[0], (unsigned long long)nonce[1]);
    lease.handle = (nonce[2] & INT64_MAX) | 1;
    shm::Hold h(g->lock);
    auto* p = by_pid(int32_t(a[5]));
    if (!p || p->exited || a[6] != 1 + p->execs.load()) return d::ESRCH_;
    if (p->cred.euid != 501 || (self().cred.euid && self().cred.euid != p->cred.euid)) return d::EACCES_;
    if (group && strcmp(p->path, "/System/Library/PrivateFrameworks/UsageTracking.framework/Versions/A/UsageTrackingAgent") &&
        strcmp(p->path, "/System/Library/PrivateFrameworks/ScreenTimeCore.framework/Versions/A/ScreenTimeAgent"))
      return d::EACCES_;
    if (activity && strcmp(p->path,
        "/System/Library/PrivateFrameworks/UsageTracking.framework/Versions/A/UsageTrackingAgent"))
      return d::EACCES_;
    auto& slot = p->leases[activity ? 2 : group ? 1 : 0];
    if (slot.handle) return d::EBUSY_;
    if (!extension_copy(lease.key, a[4], sizeof lease.key, true)) return d::EFAULT_;
    slot = lease;
    return 0;
  }
  if (call == 6) {
    // consume: revalidate the inode outside the process-table lock.
    ContainerLease snapshot;
    unsigned index = 0;
    char key[sizeof snapshot.key];
    if (a[1] != sizeof key) return d::EINVAL_;
    if (!extension_copy(key, a[0], sizeof key)) return d::EFAULT_;
    {
      shm::Hold h(g->lock);
      for (const auto& lease : self().leases) {
        if (lease.handle && !lease.consumed && !memcmp(key, lease.key, sizeof key)) break;
        ++index;
      }
      if (index == 3) return d::EACCES_;
      snapshot = self().leases[index];
    }
    if (!snapshot.handle || snapshot.consumed || memcmp(key, snapshot.key, sizeof key)) return d::EACCES_;
    struct stat st{};
    if (!container_directory(snapshot.directory, &st) || snapshot.dev != st.st_dev ||
        snapshot.ino != st.st_ino) return d::ENOENT_;
    shm::Hold h(g->lock);
    auto& live = self().leases[index];
    if (live.consumed || live.handle != snapshot.handle || self().cred.euid != 501) return d::EACCES_;
    if (!extension_copy(&snapshot.handle, a[2], sizeof snapshot.handle, true)) return d::EFAULT_;
    live.consumed = true;
    memset(live.key, 0, sizeof live.key);
    return 0;
  }
  if (call == 7) {
    shm::Hold h(g->lock);
    for (auto& live : self().leases) {
      if (live.consumed && a[0] == live.handle) {
        live = {};
        return 0;
      }
    }
    return d::EINVAL_;
  }
  return d::ENOTSUP_;
}

void set_container(int32_t pid, const char* path) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  if (!p) return;
  if (path && path[0]) snprintf(p->container, sizeof p->container, "%s", path);
  else p->container[0] = 0;
}

bool container_of_pid(int32_t pid, char* out, size_t cap) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  if (!p || !p->container[0]) return false;
  snprintf(out, cap, "%s", p->container);
  return true;
}

uint32_t persona_of_pid(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p ? p->persona : kNoPersona;
}

bool cred_of_pid(int32_t pid, Cred* out) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  *out = p->cred;
  return true;
}

trap::Sys list_guest_pids(int type, uint32_t id, uint64_t buffer, uint32_t bytes) {
  if (type < 1 || type > 7) return trap::Sys::fail(d::EINVAL_);
  if (buffer && bytes < sizeof(int32_t)) return trap::Sys::fail(d::ENOMEM_);
  int32_t pids[kMaxProcs];
  size_t count = 0;
  {
    shm::Hold hold(g->lock);
    for (const auto& p : g->procs) {
      if (!p.used) continue;
      if (!buffer) { ++count; continue; }
      // The process group agrees with PROC_PIDTBSDINFO. This desktop has no
      // guest controlling terminal and does not select any PID for kdebug.
      if ((type == 2 && static_cast<uint32_t>(p.pid) != id) || type == 3 ||
          (type == 4 && p.cred.euid != id) || (type == 5 && p.cred.ruid != id) ||
          (type == 6 && static_cast<uint32_t>(p.ppid) != id) || type == 7) continue;
      pids[count++] = p.pid;
      if (count == bytes / sizeof(int32_t)) break;
    }
  }
  if (!buffer) return trap::Sys::ok((count + 20) * sizeof(int32_t));
  const size_t size = count * sizeof(int32_t);
  if (size && (!vm::range_in_guest(buffer, size) ||
               copy_local(reinterpret_cast<void*>(buffer), pids, size) != static_cast<ssize_t>(size)))
    return trap::Sys::fail(d::EFAULT_);
  return trap::Sys::ok(size);
}

int host_pids(int32_t* out, int cap) {
  shm::Hold h(g->lock);
  int n = 0;
  for (auto& p : g->procs)
    if (p.used && !p.exited && p.host_pid > 0 && n < cap) out[n++] = p.host_pid;
  return n;
}

int32_t host_pid_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p ? p->host_pid : -1;
}

// wait4(pid, status*, options, rusage*)
trap::Sys wait4(trap::Ctx& c, const uint64_t* a) {
  int32_t gpid = static_cast<int32_t>(a[0]);
  pid_t hpid = -1;
  if (gpid > 0) {
    shm::Hold h(g->lock);
    Proc* p = by_pid(gpid);
    if (!p || p->ppid != self().pid) return trap::Sys::fail(d::ECHILD_);
    hpid = p->host_pid;
  }
  int options = static_cast<int>(a[2]) & (WNOHANG | WUNTRACED);
  int st = 0;
  pid_t r;
  do {
    r = waitpid(hpid, &st, options);
  } while (r < 0 && errno == EINTR);
  if (r < 0) return trap::Sys::fail(d::err(errno));
  if (r == 0) return trap::Sys::ok(0);
  int32_t out_pid = 0;
  int reap_task = -1;
  {
    shm::Hold h(g->lock);
    Proc* p = by_host_pid(r);
    if (p) {
      out_pid = p->pid;
      if (WIFEXITED(st) || WIFSIGNALED(st)) {
        mark_exited(*p);
        p->used = false;
        if (!p->task_gone) reap_task = p->task;  // (its slot may be another process's by now)
        p->task_gone = true;
      }
    }
  }
  if (reap_task >= 0) ipc::task_destroy(reap_task);  // when the child could not (killed)
  int dst = wait_status_to_darwin(st);
  if (a[1]) memcpy(reinterpret_cast<void*>(a[1]), &dst, 4);
  if (a[3]) memset(reinterpret_cast<void*>(a[3]), 0, 144);
  return trap::Sys::ok(static_cast<uint64_t>(out_pid));
}

// The directory identity established at fork binds a newly opened pidfd to this
// guest task even if the native PID was reaped between lookup and delivery.
trap::Sys signal_by_token(int32_t pid, uint32_t version, int signum, bool terminate,
                          const uint32_t* instigator) {
  using trap::Sys;
  if (signum <= 0 || signum >= 32) return Sys::fail(d::EINVAL_);
  auto deliver = [&](int fd) {
    const int result = syscall(SYS_pidfd_send_signal, fd, signum, nullptr, 0);
    const int error = result < 0 ? d::err(errno) : 0;
    close(fd);
    if (error) return Sys::fail(error);
    shm::wake_all(&g->events);
    return Sys::ok(terminate ? signum : 0);
  };
  int fd;
  {
    shm::Hold hold(g->lock);
    Proc* target = by_pid(pid);
    if (!target || target->exited || version != 1 + target->execs.load() || target->host_pid <= 0)
      return Sys::fail(d::ESRCH_);
    auto may_signal = [&](const Proc& sender, const Cred& caller) {
      if (target == &sender) return true;
      if (pid == 1 || (sender.sandboxed && target->ppid != sender.pid)) return false;
      return !caller.euid || caller.euid == target->cred.ruid || caller.euid == target->cred.svuid ||
             caller.ruid == target->cred.ruid || caller.ruid == target->cred.svuid;
    };
    if (!may_signal(self(), cred())) return Sys::fail(d::EPERM_);
    if (instigator) {
      const Proc* sender = by_pid(static_cast<int32_t>(instigator[5]));
      if (!sender || sender->exited || instigator[7] != 1 + sender->execs.load())
        return Sys::fail(d::ESRCH_);
      Cred request_cred = sender->cred;
      request_cred.euid = instigator[1];
      request_cred.ruid = instigator[3];
      if (!may_signal(*sender, sender->cred) || !may_signal(*sender, request_cred))
        return Sys::fail(d::EPERM_);
    }
    // The guest signal dispatcher currently supports native default termination.
    // Other Darwin signals may be reserved by iKernel's own handlers.
    if (signum != SIGKILL && signum != SIGTERM) return Sys::fail(d::ENOTSUP_);
    fd = static_cast<int>(syscall(SYS_pidfd_open, target->host_pid, 0));
    if (fd < 0) return Sys::fail(d::err(errno));
    if (!target->host_proc_inode || target->host_proc_inode != host_proc_inode(target->host_pid)) {
      close(fd);
      return Sys::fail(d::ESRCH_);
    }
    if (target != &self()) {
      // Keep the version check synchronized with NOTE_EXEC until delivery.
      return deliver(fd);
    }
  }
  return deliver(fd);
}

// kill(pid, signum, posix)
trap::Sys kill(trap::Ctx& c, const uint64_t* a) {
  int32_t gpid = static_cast<int32_t>(a[0]);
  int sig = darwin_signal_to_linux(static_cast<int>(a[1]));
  pid_t hpid;
  {
    shm::Hold h(g->lock);
    if (gpid <= 0) {
      ILOG(kMissing, "kill to group %d", gpid);
      return trap::Sys::ok();
    }
    Proc* p = by_pid(gpid);
    if (!p) return trap::Sys::fail(d::ESRCH_);
    hpid = p->host_pid;
  }
  if (sig == 0) return trap::Sys::ok();
  if (sig == SIGCONT) {
    // Also releases a child held by POSIX_SPAWN_START_SUSPENDED.
    Proc* p;
    {
      shm::Hold h(g->lock);
      p = by_pid(gpid);
    }
    if (p && p->suspend_count > 0) {
      __atomic_store_n(&p->suspend_count, 0, __ATOMIC_RELEASE);
      shm::wake_all(&p->suspend_seq);
    }
  }
  if (gpid == self().pid && sig != SIGKILL && sig != SIGSTOP && sig != SIGCONT) {
    ILOG(kMissing, "kill(self, %d): guest signal delivery not implemented", static_cast<int>(a[1]));
    return trap::Sys::ok();
  }
  if (::kill(hpid, sig) != 0) return trap::Sys::fail(d::err(errno));
  if (sig == SIGKILL) {
    // Its parent looks for dead children when the process events change: tell it once
    // the process is gone (a moment; not waited for longer).
    for (int i = 0; i < 50; ++i) {
      char path[40], buf[128];
      snprintf(path, sizeof path, "/proc/%d/stat", hpid);
      int fd = open(path, O_RDONLY | O_CLOEXEC);
      if (fd < 0) break;
      ssize_t n = read(fd, buf, sizeof buf - 1);
      close(fd);
      if (n <= 0) break;
      buf[n] = 0;
      const char* paren = strrchr(buf, ')');
      if (paren && (paren[2] == 'Z' || paren[2] == 'X')) break;
      usleep(2000);
    }
    shm::wake_all(&g->events);
  }
  return trap::Sys::ok();
}

// XNU csops_internal checks the audit PID and image version together.
bool process_image(int32_t pid, const uint32_t* token, ProcessImage* image) {
  shm::Hold h(g->lock);
  const Proc* p = by_pid(pid);
  if (!p || p->exited || !p->path[0]) return false;
  if (token && (token[5] != static_cast<uint32_t>(pid) || token[7] != 1 + p->execs.load()))
    return false;
  static_assert(sizeof image->path == sizeof p->path);
  memcpy(image->path, p->path, sizeof image->path);
  image->has_cdhash = p->has_cdhash;
  if (p->has_cdhash) {
    memcpy(image->cdhash, p->cdhash, sizeof image->cdhash);
    image->names = p->names;
  }
  return true;
}

bool path_of(int32_t pid, char* out, size_t cap, uint8_t* image_uuid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  if (out && cap) snprintf(out, cap, "%s", p->path);
  if (image_uuid) memcpy(image_uuid, p->image_uuid, sizeof p->image_uuid);
  return true;
}

int32_t ppid_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p ? p->ppid : -1;
}

trap::Sys getppid() { return trap::Sys::ok(static_cast<uint64_t>(self().ppid)); }

trap::Sys suspend_resume(int32_t pid, bool suspend) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return trap::Sys::fail(d::ESRCH_);
  if (suspend) {
    __atomic_add_fetch(&p->suspend_count, 1, __ATOMIC_RELEASE);
  } else if (p->suspend_count > 0) {
    __atomic_sub_fetch(&p->suspend_count, 1, __ATOMIC_RELEASE);
    shm::wake_all(&p->suspend_seq);
  }
  return trap::Sys::ok();
}

int task_suspend_resume(int task, bool suspend) {
  int32_t pid = -1;
  {
    shm::Hold h(g->lock);
    for (auto& p : g->procs)
      if (p.used && !p.exited && p.task == task) pid = p.pid;
    if (pid < 0) return 4;
  }
  trap::Sys r = suspend_resume(pid, suspend);
  return r.err ? 4 : 0;
}

}  // namespace idroid::proc
