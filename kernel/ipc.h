// SPDX-License-Identifier: GPL-3.0-or-later

// Mach IPC: ports, port sets, rights in the task's name space, messages and their
// queues, mk_timer ports. One task for now (P1); everything is reachable through ids
// rather than pointers so the tables can move to memory shared between processes (P2).
#pragma once
#include "mac_pressure.h"
#include "mac_pane_dependency.h"
#include <atomic>
#include <cstdint>
#include <optional>
#if defined(MINE_ACCOUNT_WAITS)
#include <string_view>
#endif

#include "mig.h"
#include "memobj.h"
#include "trap.h"

namespace idroid::mac_exception { struct State; struct Fault; }

namespace idroid::ipc {

// Fixed names of this task's kernel-object ports (as XNU hands them out at exec).
inline constexpr uint32_t kTaskName = 0x103;
inline constexpr uint32_t kHostName = 0x203;
inline constexpr uint32_t kHostPrivName = 0x303;
inline constexpr uint32_t kClockName = 0x403;

inline constexpr int kMaxTasks = 512;

// Creates the shared IPC tables (in the shared arena) and the first task.
void init(int32_t pid);
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
#define MINE_MAC_FILEPORTS 1
#endif
#if defined(MINE_MAC_FILEPORTS)
// Returns a host errno, or zero after publishing the new send right.
int fileport_create(int fd, uint64_t name_out);
int fileport_take(uint32_t name);
#endif
// Spawn captures only a queue generation. Return Darwin errno, not a host fd.
int fileport_for_spawn(uint32_t name,uint64_t& token);
int install_spawn_fileport(uint64_t token,int target,bool setexec);
using PressureHook = void (*)(const pressure::Pending&);
void bind_pressure_input(int fd);
bool report_login_stall(bool window=false);
void report_boot_failure();
bool host_memory_normal();
bool pace_new_window(uint64_t now);
bool trimming_caches();
bool launch_headroom_low(uint64_t now);
int memory_available_percent();
uint64_t memory_available_bytes(uint64_t resident);
uint64_t self_memory_available_bytes();
uint32_t memory_pressure_level();
uint8_t pte_pressure_level();
uint64_t pte_current_kib();
uint64_t pte_baseline_kib();
bool request_pte_trim();
bool watch_pressure(PressureHook hook);
void watch_network();
void network_changed();
#if defined(MINE_ACCOUNT_WAITS)
void account_wait_image(std::string_view image);
#endif
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
void watch_service_sleep();
#endif
int current_task();
void publish_reclaim_buffer(int32_t expected_pid);
bool is_current_task_port(uint32_t name);

// Processes: a new task for a spawned child (inherits the parent's special ports), the
// switch to it in the new process, and its teardown when the process ends.
// The guest pid of task t (-1: none).
int32_t pid_of_task(int t);
int task_create_for_spawn(int32_t pid, int parent_task, unsigned* inherited_mask = nullptr);
void become_task(int task);
void task_destroy(int task, int32_t expected_pid);
struct ServiceQueues {
  bool valid, pending, recoverable, unbacked, manager, client, unresolved;
};
ServiceQueues service_queues(int t, int32_t pid, unsigned max_names=65536);
pane_dependency::Caller queued_pane_client(pane_dependency::Service kind, uint64_t now);
#if defined(__OHOS__) && !defined(NDEBUG)
struct WaitPort {
  bool valid{}, set{}, truncated{};
  uint32_t members{}, queued{}, waiters{}, sends{}, delivered{}, clients{};
  int32_t peers[4]{};
  int32_t target{}, sender{}, current{}, carrier{}, holder{};
  uint32_t remote_once{};
  bool destination_valid{}, carrier_valid{};
  uint32_t backlog{}, carrier_message{}, transfers{};
  const char* service{};
  uint64_t handshake_us{};
  uint32_t carrier_depth{}, carrier_position{};
  bool request{}, alive{}, same_receiver{}, delivery{}, notice{}, kernel{};
  uint32_t last_id{}, last_seq{}, last_right{}, kind{}, local_once{};
  uint32_t message{}, once{}, queued_reply{}, seq_at_send{}, disposition{};
};
WaitPort inspect_wait(uint32_t name);
#endif

// A send right to task t's task port, inserted into this task's space.
uint32_t task_port_name(int task);
int task_create_identity_token(int task, uint32_t* name);
int task_identity_token_get_task_port(uint64_t identity, uint32_t flavor, uint32_t* name);
enum class MemoryOwner { Invalid, None, Self, Other };
struct MemoryRights {
  MemoryOwner owner = MemoryOwner::Invalid;
  memobj::Ledger ledger = memobj::Ledger::None;
};
MemoryRights memory_ownership_rights(uint32_t destination, uint64_t handle, uint32_t owner);
int task_map_memory_entry(uint32_t task, uint32_t entry, uint64_t* addr, uint64_t size,
                          uint64_t mask, uint64_t offset, bool copy, int prot, int max_prot);
// Task special ports (TASK_BOOTSTRAP_PORT 4, ...): get inserts a send right into this
// task's space; set takes a name from this task's space.
int special_port_get(int task, int which, uint32_t* name);
int special_port_set(int task, int which, uint32_t name);
// Host special ports (HOST_PORT 1, HOST_PRIV_PORT 2, others set by launchd).
int host_special_get(int which, uint32_t* name);
int host_special_set(int which, uint32_t name);
void coalition_empty(uint64_t id);
// Registered ports (mach_ports_register/lookup, posix_spawn PSPA_REGISTERED_PORTS).
// One IPC transaction per MIG array. Spawn actions configure a single
// position of a child that is still private to the spawning process.
int registered_lookup(int task, uint32_t remote, uint32_t names[3]);
int registered_replace(int task, uint32_t remote, const uint32_t* names, uint32_t count);
int registered_set(int task, int which, uint32_t name);
bool exception_has_handler(uint64_t thread_key, uint32_t type);
bool exception_raise(uint64_t thread_key, uint64_t thread_id, const mac_exception::Fault& fault,
                     mac_exception::State& state);

uint32_t semaphore_create(int32_t value);
uint64_t semaphore_destroy(uint32_t name);
uint64_t semaphore_signal(uint32_t name, bool all);
uint64_t eventlink_signal(uint32_t name);
uint64_t eventlink_wait(uint32_t name, uint64_t& count, bool signal, int64_t timeout_ns, ThreadHost* th);
// timeout_ns < 0: forever. A retiring image returns KERN_ABORTED.
uint64_t semaphore_wait(uint32_t name, int64_t timeout_ns, ThreadHost* th = nullptr,
                        std::optional<uint32_t> signal = std::nullopt);
// Called with the host thread registry pinned. Never takes the IPC lock.
void retire_mach_wait(ThreadHost& th);

// A new kernel-object port (thread, semaphore, ...) with a send right in the task's
// space; returns its name.
uint32_t kobject_port(mig::Kobj kind, uint64_t data);
// Iterator state follows the port, including when another task holds
// its last send right. A MIG request receives a lifetime token only.
uint32_t io_iterator_port(const int* items, size_t count);
uint64_t battery_interest(uint32_t wake, uint32_t service, uint64_t node, const uint64_t (&refs)[8]);
int io_iterator_next(uint64_t token);
bool io_iterator_reset(uint64_t token);
bool io_iterator_valid(uint64_t token);
// An untagged IOKit client belongs to its creating process. The last
// send right can disappear in a different task, including during exit.
uint32_t io_client_port(uint64_t* token, bool* sweep);
bool io_client_alive(uint64_t token);
// Thread identity survives dropping and reacquiring the last local send
// right. Only consume the supplied pthread right if it still names this key.
uint32_t thread_port_create(uint64_t& key);
uint32_t thread_port_copyout(uint64_t key);
void thread_port_destroy(uint64_t key, uint32_t name);
void clear_worker_voucher(uint64_t key);
bool set_self_voucher(ThreadHost* caller,uint32_t name);
void thread_ports_exec();
// The kernel object behind a name (kNone if it is not one).
mig::Kobj kobject_of(uint32_t name, uint64_t* data = nullptr, bool require_send = false);

// mach_msg return codes.
enum : uint32_t {
  MACH_MSG_SUCCESS = 0,
  MACH_SEND_INVALID_DATA = 0x10000002,
  MACH_SEND_INVALID_DEST = 0x10000003,
  MACH_SEND_TIMED_OUT = 0x10000004,
  MACH_SEND_INVALID_VOUCHER = 0x10000005,
  MACH_SEND_INTERRUPTED = 0x10000007,
  MACH_SEND_MSG_TOO_SMALL = 0x10000008,
  MACH_SEND_INVALID_REPLY = 0x10000009,
  MACH_SEND_INVALID_RIGHT = 0x1000000a,
  MACH_SEND_TOO_LARGE = 0x1000000e,
  MACH_SEND_INVALID_HEADER = 0x10000010,
  MACH_RCV_INVALID_NAME = 0x10004002,
  MACH_RCV_TIMED_OUT = 0x10004003,
  MACH_RCV_TOO_LARGE = 0x10004004,
  MACH_RCV_INTERRUPTED = 0x10004005,
  MACH_RCV_PORT_DIED = 0x10004009,
  MACH_RCV_BODY_ERROR = 0x1000400c,
  MACH_MSG_VM_SPACE = 0x00001000,
};

// Port rights (mach_port_type_t bits).
enum : uint32_t {
  TYPE_SEND = 1u << 16,
  TYPE_RECEIVE = 1u << 17,
  TYPE_SEND_ONCE = 1u << 18,
  TYPE_PORT_SET = 1u << 19,
  TYPE_DEAD_NAME = 1u << 20,
};

// --- name space -------------------------------------------------------------------
uint32_t port_allocate(uint32_t right, int* kr_out = nullptr);  // MACH_PORT_RIGHT_RECEIVE 1, PORT_SET 3, DEAD_NAME 4
uint32_t port_construct(uint64_t options_ptr, uint64_t context, int* kr_out = nullptr);
int port_destruct(uint32_t name, int32_t srdelta, uint64_t guard, uint32_t task=kTaskName);
int port_deallocate(uint32_t name, uint32_t task=kTaskName);
int port_mod_refs(uint32_t name, uint32_t right, int32_t delta, uint32_t task=kTaskName);
// Mach port metadata. No descriptor transfer, copyout, or dequeue.
struct PeekInfo {
  uint32_t seqno, size, id, count;
  uint8_t trailer[68];
};
int port_peek(uint32_t name, uint32_t options, uint32_t requested, uint32_t capacity, PeekInfo& info);
int port_get_refs(int task, uint32_t name, uint32_t right, uint32_t* refs);
int port_insert_right(uint32_t name, uint32_t poly, uint32_t disposition);
int port_move_member(uint32_t member, uint32_t after);   // after = 0: remove from its set
int port_insert_member(uint32_t name, uint32_t pset);
int port_extract_member(uint32_t name, uint32_t pset);
int port_type(uint32_t name, uint32_t* type);
int port_request_notification(uint32_t name, int32_t msgid, uint32_t sync, uint32_t notify,
                              uint32_t disposition, uint32_t* previous, uint32_t task=kTaskName);
int port_get_attributes(uint32_t name, int32_t flavor, uint64_t info, uint64_t count_ptr,
                        uint32_t task=kTaskName);
int port_set_attributes(uint32_t name, int32_t flavor, const int32_t* info, uint32_t count);
int port_get_context(uint32_t name, uint64_t* context);
int port_set_context(uint32_t name, uint64_t context);
bool port_is_receive(uint32_t name);

// --- messages ----------------------------------------------------------------------
// mach_msg2 in scalar form: the header comes in registers, the rest from `buf`.
struct MsgArgs {
  uint64_t options;  // mach_msg_option64_t
  uint32_t bits, send_size, remote, local, voucher, id;
  uint64_t buf;       // user message buffer (send data and receive area)
  uint32_t rcv_size;
  uint32_t rcv_name;
  uint64_t timeout_ms;
};
uint64_t mach_msg(trap::Ctx& c, const MsgArgs& m);

// Sends a message the kernel built (a MIG reply, a notification, a timer expiry) to
// `port_name` in the task's space with `disposition` (MOVE_SEND_ONCE, ...). `msg` is a
// complete message with header; port descriptors carry names in the task's space.
uint64_t kernel_send(uint32_t dest_name, uint32_t dest_disposition, const uint8_t* msg, uint32_t size);

// Receive readiness for kevent: does the port or port set have a message, and its size.
bool peek(uint32_t name, uint32_t* size, uint32_t* member_name = nullptr);
// EVFILT_MACHPORT with MACH_RCV_MSG. Select, receive and sample the
// remaining queue in one IPC transaction. An oversized message stays put.
struct PortEvent {
  uint64_t address{};
  uint32_t size{}, member{};
  bool more{};
};
uint64_t receive_into(uint32_t name, uint64_t options, uint64_t buf, uint32_t size, PortEvent& event,
                      uint64_t stack_top = 0);

// kevent hooks: a knote is told when its port or set gets a message.
using ReadyHook = void (*)(uint64_t cookie);
// False means the original registration could not be published. A
// concurrently cancelled registration has already been handled by drop.
bool set_ready_hook(uint32_t name, ReadyHook hook, uint64_t cookie,
                    const std::atomic<uint32_t>& generation);
void clear_ready_hook(uint32_t name, uint64_t cookie);

// --- mk_timer ----------------------------------------------------------------------
uint32_t mk_timer_create();
int mk_timer_destroy(uint32_t name);
int mk_timer_arm(uint32_t name, uint64_t deadline_abs);
int mk_timer_cancel(uint32_t name, uint64_t* result_time);

}  // namespace idroid::ipc
