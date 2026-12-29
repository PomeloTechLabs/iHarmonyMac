// SPDX-License-Identifier: GPL-3.0-or-later

// Guest processes: one host process each. The process table lives in the shared arena;
// guest pids are this kernel's own (launchd is 1), mapped to host pids.
#pragma once
#include <cstddef>
#include <cstdint>
#include "image_cdhash.h"
#include "mac_pressure.h"

#include <atomic>

#include "trap.h"

namespace idroid::trap {
bool has_terminal();
Sys create_session();
bool reserved_endpoint(int fd);
bool launching_terminal();
bool terminal_input(int fd);
void reset_terminal_signals();
}
namespace idroid::idle_pageout { struct Gate; }
namespace idroid::proc {

// Sets up the process table with the first process (pid 1, task 0).
void init_first(int32_t pid);
bool ending();
int32_t self_pid();
void note_cow_text_kib(uint64_t kib);
void publish_workqueue_count(uint32_t count);
int32_t child_pid(int host);
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
void note_service_connect(uint64_t stamp);
#endif
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
#if defined(MINE_TECH_PREVIEW)
void publish_service_memory();
void pageout_idle_service(idle_pageout::Gate& gate,const std::atomic<uint32_t>& events,uint32_t seq);
void pressure_samples(pressure::ResidentProbe* probes, unsigned count);
#endif
pressure::PoolOwner sample_service_memory(pressure::DesktopUsage& footprint,bool pretrim);
#endif
int32_t group_of(int32_t pid, bool session);
void set_controlling_tty(uint64_t inode, int device);
void set_tty_foreground(int session, uint64_t inode, int group);
struct BsdState {
  uint32_t pgid, status, flags, tty, foreground;
  uint64_t seconds, microseconds;
};
bool bsd_state(int32_t pid, BsdState& state);
uint64_t stats_ticket(int32_t pid);
unsigned read_stats(uint64_t ticket, int flavor, int32_t* out, unsigned cap);
trap::Sys kern_procargs2(int32_t pid, uint64_t buffer, uint64_t length);
trap::Sys kern_proc(unsigned n, int selector, int id, uint64_t buffer, uint64_t length);
int signal_terminal_job(int32_t session, int32_t group, uint64_t inode, int sig);
trap::Sys set_group(int32_t pid, int32_t group, bool session);
trap::Sys memory_priority(uint32_t cmd, int32_t pid, uint32_t flags, void* data, size_t size);
#if defined(MINE_DESKTOP_PROBE)
void observe_memory(unsigned operation, int error = 0);
#endif
trap::Sys dirty_control(int32_t pid, int flavor, uint32_t arg);
uint32_t self_pidversion();
#if defined(__OHOS__) && !defined(NDEBUG)
extern int launch_main_tid;
void main_wait(uint64_t start);
#endif
uint32_t pidversion_of(int32_t pid);

// A kernel object shared by every process, created in the first one (names are fixed in
// proc.cpp: "personas").
void* shared_slot(const char* name, size_t size);

// EVFILT_PROC: each macOS monitor sleeps on its own sequence. Reading
// counters subscribes the monitor atomically, failing for absent targets.
std::atomic<uint32_t>* events_word();
bool event_state(int32_t pid, uint32_t* execs, uint32_t* forks, bool* exited, int32_t* status);

// Replaces this process's guest image with `path` and enters it (dyld). The strings are
// copied before the old image goes. Used by the first process, posix_spawn's child and
// execve.
[[noreturn]] void exec_image(const char* path, const char* const* argv, const char* const* envp);

// The guest process is ending (exit or a fatal signal): release its kernel objects.
void on_exit(int status);
// Only at a guest boundary with no shared locks held.
void stay_if_ending();

trap::Sys posix_spawn(trap::Ctx& c, const uint64_t* a);
trap::Sys execve(trap::Ctx& c, const uint64_t* a);
trap::Sys fork();
trap::Sys wait4(trap::Ctx& c, const uint64_t* a);
trap::Sys wait_id(const uint64_t* a);
trap::Sys resource_usage(int who, uint64_t dest);
trap::Sys kill(trap::Ctx& c, const uint64_t* a);
trap::Sys signal_by_token(int32_t pid, uint32_t version, int signum, bool terminate,
                          const uint32_t* instigator = nullptr);
trap::Sys getppid();
// The guest path of a process's executable (false: no such process).
struct ProcessImage {
  char path[1024];
  uint8_t cdhash[20];
  ImageNames names{};
  bool has_cdhash;
};
bool process_image(int32_t pid, const uint32_t* token, ProcessImage* image);
bool path_of(int32_t pid, char* out, size_t cap, uint8_t* image_uuid = nullptr);
int32_t ppid_of(int32_t pid);
// The task index of a live process (-1: none or exited).
trap::Sys deny_debug_attach();
int task_for_caller(int32_t pid);
int task_of_pid(int32_t pid);  // -1: no such process
int32_t host_pid_of(int32_t pid);  // -1: no such process
int32_t guest_pid_of(int32_t host);  // live guest peers only, -1 if not mapped
uint32_t task_memory_info(int32_t pid, int flavor, int32_t* out, uint32_t cap);
// Finds children of this process that died without saying so (see proc.cpp). Returns
// whether it has children that run.
bool poll_children();
// The host pids of the guest processes that run (up to cap). Returns how many.
int host_pids(int32_t* out, int cap);
trap::Sys list_guest_pids(int type, uint32_t id, uint64_t buffer, uint32_t bytes);
unsigned desktop_gui_pids(int32_t* dst, unsigned cap, int32_t front);
void desktop_action();

// This process's credentials (XNU keeps them per process, across fork and exec).
struct Cred {
  uint32_t ruid, euid, svuid, rgid, egid, svgid;
};
// The calling thread's: the process's, unless the thread has assumed another identity
// (settid, pthread_setugid_np), which then is what it acts as.
Cred& cred();

// Darwin's LP64 auditinfo_addr_t.
struct AuditInfo {
  uint32_t audit_uid;
  uint32_t masks[2];
  int32_t terminal_device;
  uint32_t terminal_address_type;
  uint32_t terminal_address[4];
  uint32_t session;
  uint64_t flags;
};
static_assert(sizeof(AuditInfo) == 48);
AuditInfo audit_info();
int set_audit_uid(uint32_t uid);
int audit_info_for_pid(int32_t pid,AuditInfo& info);
bool task_audit_token(int32_t pid, uint32_t token[8]);
void sample_directory_service(int32_t pid);
int audit_info_for_session(uint32_t asid, AuditInfo* info);
int set_audit_flags(uint64_t flags);
int set_audit_info(const AuditInfo& info);
uint64_t audit_session_object();
int audit_session_object(uint32_t asid, uint64_t* object);
uint32_t join_audit_session(uint64_t object);

void set_task_qos(uint32_t latency, uint32_t throughput);
bool task_category(int task, uint32_t* role, bool set);

struct Quarantine {
  char identifier[256];
  uint8_t metadata[64];
  uint8_t tracking[64];
  uint64_t metadata_size;
  uint64_t tracking_size;
  uint32_t flags;
};
Quarantine quarantine();
void set_quarantine(const Quarantine& record);
int get_responsible_pid(int32_t pid, int32_t* responsible);
int set_responsible_pid(int32_t pid, int32_t responsible);

trap::Sys identity_service(uint32_t operation);
inline constexpr uint32_t kAuthIdNone = UINT32_MAX - 100;  // Darwin KAUTH_UID_NONE / KAUTH_GID_NONE
// settid: the calling thread takes uid/gid as its identity, or goes back to the
// process's when uid is kAuthIdNone. Returns 0 or a Darwin errno.
int assume_identity(uint32_t uid, uint32_t gid);
// --guest-env KEY=VALUE: added to the environment of every program spawned or exec'd
// (debugging: OS_ACTIVITY_DT_MODE=1 sends os_log to stderr, which the trap log shows).
extern const char* g_guest_env[16];
extern int g_nguest_env;
// --refresh HZ, as the variable Core Animation reads its display's beat from (null: none):
// added to the environment of every program.
extern const char* g_panel_env;
// The persona a process runs in (kNoPersona: none, or no such process).
inline constexpr uint32_t kNoPersona = 0xffffffffu;
uint32_t self_persona();
uint32_t persona_of_pid(int32_t pid);
bool coalitions_of_pid(int32_t pid, uint64_t* ids);
int coalition_change(unsigned op, uint64_t& id, uint32_t flags);
int coalition_policy(uint64_t id, uint32_t flavor, bool set, uint32_t& value);
// Whether a sandbox profile has been applied to a process (at spawn, or by itself).
void set_sandboxed();
bool sandboxed(int32_t pid);
// The sandbox data container path of a process (empty if uncontainerized).
int container_extension(uint32_t call, uint64_t args);
void set_container(int32_t pid, const char* path);
bool container_of_pid(int32_t pid, char* out, size_t cap);
// Another process's credentials (false: no such process).
bool cred_of_pid(int32_t pid, Cred* out);
trap::Sys suspend_resume(int32_t pid, bool suspend);
// task_suspend/task_resume on a task port (MIG), by task index.
int task_suspend_resume(int task, bool suspend);

int darwin_signal_to_linux(int sig);
int linux_signal_to_darwin(int sig);

}  // namespace idroid::proc
