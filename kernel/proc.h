// SPDX-License-Identifier: GPL-3.0-or-later

// Guest processes: one host process each. The process table lives in the shared arena;
// guest pids are this kernel's own (launchd is 1), mapped to host pids.
#pragma once
#include <cstddef>
#include <cstdint>
#include "image_cdhash.h"

#include <atomic>

#include "trap.h"

namespace idroid::proc {

// Sets up the process table with the first process (pid 1, task 0).
void init_first(int32_t pid);
int32_t self_pid();
uint32_t self_pidversion();
uint32_t pidversion_of(int32_t pid);

// A kernel object shared by every process, created in the first one (names are fixed in
// proc.cpp: "personas").
void* shared_slot(const char* name, size_t size);

// EVFILT_PROC: a shared word bumped (and futex-woken) on every exec, fork and exit, and a
// process's counters. False if there is no such process.
std::atomic<uint32_t>* events_word();
bool event_state(int32_t pid, uint32_t* execs, uint32_t* forks, bool* exited, int32_t* status);

// Replaces this process's guest image with `path` and enters it (dyld). The strings are
// copied before the old image goes. Used by the first process, posix_spawn's child and
// execve.
[[noreturn]] void exec_image(const char* path, const char* const* argv, const char* const* envp);

// The guest process is ending (exit or a fatal signal): release its kernel objects.
void on_exit(int status);

trap::Sys posix_spawn(trap::Ctx& c, const uint64_t* a);
trap::Sys execve(trap::Ctx& c, const uint64_t* a);
trap::Sys fork();
trap::Sys wait4(trap::Ctx& c, const uint64_t* a);
trap::Sys kill(trap::Ctx& c, const uint64_t* a);
trap::Sys signal_by_token(int32_t pid, uint32_t version, int signum, bool terminate,
                          const uint32_t* instigator = nullptr);
trap::Sys getppid();
// The guest path of a process's executable (false: no such process).
struct ProcessImage {
  char path[256];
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
// Finds children of this process that died without saying so (see proc.cpp). Returns
// whether it has children that run.
bool poll_children();
// The host pids of the guest processes that run (up to cap). Returns how many.
int host_pids(int32_t* out, int cap);
trap::Sys list_guest_pids(int type, uint32_t id, uint64_t buffer, uint32_t bytes);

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
bool task_audit_token(int32_t pid, uint32_t token[8]);
void sample_directory_service(int32_t pid);
int audit_info_for_session(uint32_t asid, AuditInfo* info);
int set_audit_flags(uint64_t flags);
int set_audit_info(const AuditInfo& info);
uint64_t audit_session_object();
int audit_session_object(uint32_t asid, uint64_t* object);
uint32_t join_audit_session(uint64_t object);

void set_task_qos(uint32_t latency, uint32_t throughput);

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
uint32_t persona_of_pid(int32_t pid);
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
