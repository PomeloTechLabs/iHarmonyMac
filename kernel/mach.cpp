// SPDX-License-Identifier: GPL-3.0-or-later

// Mach traps. P1: one process; port names are handed out but messages are not routed
// yet (P2 brings the shared port space and real IPC).
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <ctime>

#include "commpage.h"
#include "mig.h"
#include "host_memory.h"
#include "iokit.h"
#include <sys/sysinfo.h>

#include "ipc.h"
#include "loader.h"
#include "proc.h"
#include "log.h"
#include "signals.h"
#include "threads.h"
#include "trap.h"
#include "vm.h"
#include "mac_reclaim.h"
#include "gen/trap_names.inc"

namespace idroid::trap {
namespace {

using namespace idroid::gen;

constexpr uint64_t KERN_SUCCESS = 0;
constexpr uint64_t KERN_INVALID_ARGUMENT = 4;
constexpr uint64_t KERN_FAILURE = 5;
constexpr uint64_t KERN_ABORTED = 14;
constexpr uint64_t KERN_NOT_SUPPORTED = 46;

}  // namespace
}  // namespace idroid::trap
namespace idroid::mach {
// Thread ports and reply ports are allocated by the IPC layer.
uint32_t new_port_name() { return ipc::port_allocate(1); }
}  // namespace idroid::mach
namespace idroid::trap {
namespace {

template <typename T>
void put(uint64_t addr, T v) { memcpy(reinterpret_cast<void*>(addr), &v, sizeof v); }
template <typename T>
T get(uint64_t addr) { T v; memcpy(&v, reinterpret_cast<void*>(addr), sizeof v); return v; }

int host_prot(uint64_t p) { return static_cast<int>(p & 7); }

uint64_t vm_allocate(uint64_t addr_ptr, uint64_t size, uint64_t flags, uint64_t mask, int prot) {
  uint64_t addr = get<uint64_t>(addr_ptr);
  int kr = vm::map_anon(&addr, size, mask, static_cast<uint32_t>(flags), prot);
  if (kr == 0) put<uint64_t>(addr_ptr, addr);
  return static_cast<uint64_t>(kr);
}

uint64_t mach_msg2(Ctx& c, const uint64_t* a) {
  const uint64_t options = a[1];
  ipc::MsgArgs m{};
  m.options = options;
  m.bits = static_cast<uint32_t>(a[2]);
  m.remote = static_cast<uint32_t>(a[3]);
  m.local = static_cast<uint32_t>(a[3] >> 32);
  m.voucher = static_cast<uint32_t>(a[4]);
  m.id = static_cast<uint32_t>(a[4] >> 32);
  m.rcv_name = static_cast<uint32_t>(a[5] >> 32);
  m.timeout_ms = a[7];
  if (!(options & 0x100000000ull)) {
    m.buf = a[0];
    m.send_size = static_cast<uint32_t>(a[2] >> 32);
    m.rcv_size = static_cast<uint32_t>(a[6]);
    return ipc::mach_msg(c, m);
  }

  // MACH64_MSG_VECTOR. Copy the positional array once, but validate and
  // use its two directions independently. A valid send is committed even
  // when the receive arguments turn out to be invalid.
  struct Vector {
    uint64_t data, receive;
    uint32_t send_size, receive_size;
    uint64_t destination() const { return receive ? receive : data; }
  } v[2]{};
  static_assert(sizeof(Vector)==24);
  constexpr uint32_t send_small=0x10000008, aux_small=0x10000018;
  constexpr uint32_t receive_data=0x10004008, receive_arguments=0x10004013;
  const bool send=options&1, receive=options&2;
  const uint32_t ns=uint32_t(a[2]>>32), nr=uint32_t(a[6]);
  const uint32_t count=ns>nr ? ns : nr;
  if (!count) return send ? send_small : receive_arguments;
  const auto bytes=count*sizeof(Vector);
  if (count>2 || !vm::range_in_guest(a[0],bytes) ||
      copy_local(v,reinterpret_cast<const void*>(a[0]),bytes)!=ssize_t(bytes))
    return send ? uint32_t(ipc::MACH_SEND_INVALID_DATA) : receive_arguments;

  m.buf=v[0].data;
  m.send_size=v[0].send_size;
  m.rcv_size=v[0].receive_size;
  if (send) {
    if (!ns) return send_small;
    if (!vm::range_in_guest(m.buf,m.send_size)) return ipc::MACH_SEND_INVALID_DATA;
    if (m.send_size<24 || (m.send_size&3)) return send_small;
    if (ns==2 && v[1].send_size) {
      if (!v[1].data) return ipc::MACH_SEND_INVALID_DATA;
      if (v[1].send_size<8) return aux_small;
    }
  }
  if (!receive) return ipc::mach_msg(c,m);

  const auto aux=nr==2 ? v[1].destination() : 0;
  const bool invalid=!nr || (nr==2 && (!aux || v[1].receive_size<8));
  const bool outside=!vm::range_in_guest(v[0].destination(),m.rcv_size);
  if (invalid || outside || v[0].receive) {
    if (send) {
      m.options=options&~2ull;
      if (auto r=ipc::mach_msg(c,m)) return r;
    }
    if (invalid) return receive_arguments;
    if (outside) return receive_data;
    m.options=options&~1ull;
    m.buf=v[0].destination();
  }
  const auto result=ipc::mach_msg(c,m);
  // No auxiliary payload is produced here. Write the empty EOF header
  // only on delivery. A failed send or timeout must leave it untouched.
  if (result || !aux) return result;
  const uint64_t empty=0;
  if (!vm::range_in_guest(aux,sizeof empty) ||
      copy_local(reinterpret_cast<void*>(aux),&empty,sizeof empty)!=sizeof empty)
    return receive_data;
  return ipc::MACH_MSG_SUCCESS;
}

}  // namespace

uint64_t mach(Ctx& c, int n, const uint64_t* a) {
  switch (n) {
    case M_task_self_trap: {
      // task_self_trap copies out a send right on every call. In
      // particular, moving that right in a message must not consume
      // the name cached by libsystem during initialization.
      if (!loader::macos_profile()) return ipc::kTaskName;
      const auto name=ipc::task_port_name(ipc::current_task());
      return name==UINT32_MAX ? 0 : name;
    }
    case M_host_self_trap: return ipc::kHostName;
    case M_thread_self_trap: {
      ThreadHost* th = c.th;
      if (!th) return 0;
      // XNU's thread_self_trap copies out a new send right on every call; callers balance
      // it with mach_port_deallocate(mach_task_self(), port).
      const auto name = th->thread_key ? ipc::thread_port_copyout(th->thread_key)
                                       : ipc::thread_port_create(th->thread_key);
      if (name) th->thread_port = name;
      return name;
    }
    case M_mach_reply_port: return ipc::port_allocate(1);
    case M_thread_get_special_reply_port: {
      // XNU binds a new port each call (the old one stays the caller's to destroy):
      // libdispatch asks again after destroying it when a sync wait fails.
      uint32_t n = ipc::port_allocate(1);
      if (c.th) c.th->reply_port = n;
      return n;
    }
    case M__kernelrpc_mach_port_allocate_trap: {
      int kr = 0;
      const uint32_t name = ipc::port_allocate(static_cast<uint32_t>(a[1]), &kr);
      if (kr == 0) put<uint32_t>(a[2], name);
      return kr;
    }
    case M__kernelrpc_mach_port_construct_trap: { // (task, options*, context, name*)
      int kr = 0;
      const uint32_t name = ipc::port_construct(a[1], a[2], &kr);
      if (kr == 0) put<uint32_t>(a[3], name);
      return kr;
    }
    case M__kernelrpc_mach_port_destruct_trap:   // (task, name, srdelta, guard)
      return static_cast<uint64_t>(ipc::port_destruct(static_cast<uint32_t>(a[1]), static_cast<int32_t>(a[2]), a[3], uint32_t(a[0])));
    case M__kernelrpc_mach_port_deallocate_trap:
      return static_cast<uint64_t>(ipc::port_deallocate(static_cast<uint32_t>(a[1]), uint32_t(a[0])));
    case M__kernelrpc_mach_port_mod_refs_trap:   // (task, name, right, delta)
      return static_cast<uint64_t>(ipc::port_mod_refs(static_cast<uint32_t>(a[1]), static_cast<uint32_t>(a[2]), static_cast<int32_t>(a[3]), uint32_t(a[0])));
    case M__kernelrpc_mach_port_insert_right_trap:  // (task, name, poly, disposition)
      return static_cast<uint64_t>(ipc::port_insert_right(static_cast<uint32_t>(a[1]), static_cast<uint32_t>(a[2]), static_cast<uint32_t>(a[3])));
    case M__kernelrpc_mach_port_move_member_trap:
      return static_cast<uint64_t>(ipc::port_move_member(static_cast<uint32_t>(a[1]), static_cast<uint32_t>(a[2])));
    case M__kernelrpc_mach_port_insert_member_trap:
      return static_cast<uint64_t>(ipc::port_insert_member(static_cast<uint32_t>(a[1]), static_cast<uint32_t>(a[2])));
    case M__kernelrpc_mach_port_extract_member_trap:
      return static_cast<uint64_t>(ipc::port_extract_member(static_cast<uint32_t>(a[1]), static_cast<uint32_t>(a[2])));
    case M__kernelrpc_mach_port_guard_trap:  // (task, name, guard, strict): the guard is the context
      return static_cast<uint64_t>(ipc::port_set_context(static_cast<uint32_t>(a[1]), a[2]));
    case M__kernelrpc_mach_port_unguard_trap:  // (task, name, guard)
      return static_cast<uint64_t>(ipc::port_set_context(static_cast<uint32_t>(a[1]), 0));
    case M__kernelrpc_mach_port_request_notification_trap: {
      // (task, name, msgid, sync, notify, notifyPoly, previous*)
      uint32_t prev = 0;
      uint64_t kr = static_cast<uint64_t>(ipc::port_request_notification(
          static_cast<uint32_t>(a[1]), static_cast<int32_t>(a[2]), static_cast<uint32_t>(a[3]),
          static_cast<uint32_t>(a[4]), static_cast<uint32_t>(a[5]), &prev, uint32_t(a[0])));
      if (a[6]) put<uint32_t>(a[6], prev);
      return kr;
    }
    case M__kernelrpc_mach_port_type_trap: {
      uint32_t t = 0;
      uint64_t kr = static_cast<uint64_t>(ipc::port_type(static_cast<uint32_t>(a[1]), &t));
      if (!kr) put<uint32_t>(a[2], t);
      return kr;
    }
    case M__kernelrpc_mach_port_get_attributes_trap:  // (task, name, flavor, info, count*)
      return static_cast<uint64_t>(ipc::port_get_attributes(static_cast<uint32_t>(a[1]), static_cast<int32_t>(a[2]), a[3], a[4], uint32_t(a[0])));
    case M_mk_timer_create_trap: return ipc::mk_timer_create();
    case M_mk_timer_destroy_trap: return static_cast<uint64_t>(ipc::mk_timer_destroy(static_cast<uint32_t>(a[0])));
    case M_mk_timer_arm_trap: return static_cast<uint64_t>(ipc::mk_timer_arm(static_cast<uint32_t>(a[0]), a[1]));
    case M_mk_timer_arm_leeway_trap:  // (name, flags, deadline, leeway)
      return static_cast<uint64_t>(ipc::mk_timer_arm(static_cast<uint32_t>(a[0]), a[2]));
    case M_mk_timer_cancel_trap: {
      uint64_t t = 0;
      uint64_t kr = static_cast<uint64_t>(ipc::mk_timer_cancel(static_cast<uint32_t>(a[0]), &t));
      if (a[1]) put<uint64_t>(a[1], t);
      return kr;
    }

    case M_mach_vm_reclaim_update_kernel_accounting_trap: {
      if (!loader::macos_profile()) return KERN_INVALID_ARGUMENT;
      const bool self = ipc::is_current_task_port(static_cast<uint32_t>(a[0]));
      // The accounting trap reports background work for this registration.
      if (reclaim::desktop()) {
        uint32_t count=0;
        static std::atomic<unsigned> samples{};
        if (reclaim::queued(count) && (count || !samples.fetch_add(1,std::memory_order_relaxed)))
          ILOG(kLoad,"macOS deferred sample task=%d terminal=%d queued=%u",
               ipc::current_task(),int(has_terminal()),count);
      }
      return reclaim::accounting(self, a[1], a[2], commpage::absolute_time(),
                                 c.th ? &c.th->exec_retired : nullptr);
    }
    case M__kernelrpc_mach_vm_allocate_trap:
      if (loader::macos_profile() && !ipc::is_current_task_port(static_cast<uint32_t>(a[0])))
        return KERN_INVALID_ARGUMENT;
      return vm_allocate(a[1], a[2], a[3], 0, PROT_READ | PROT_WRITE);
    case M__kernelrpc_mach_vm_map_trap:
      // (target, address*, size, mask, flags, cur_protection)
      if (loader::macos_profile() && !ipc::is_current_task_port(static_cast<uint32_t>(a[0])))
        return KERN_INVALID_ARGUMENT;
      return vm_allocate(a[1], a[2], a[4], a[3], host_prot(a[5]));
    case M__kernelrpc_mach_vm_deallocate_trap:
      if (loader::macos_profile() && !ipc::is_current_task_port(static_cast<uint32_t>(a[0])))
        return KERN_INVALID_ARGUMENT;
      return static_cast<uint64_t>(vm::deallocate(a[1], a[2]));
    case M__kernelrpc_mach_vm_protect_trap:
      if (loader::macos_profile() && !ipc::is_current_task_port(static_cast<uint32_t>(a[0])))
        return KERN_INVALID_ARGUMENT;
      return static_cast<uint64_t>(vm::mach_protect(a[1], a[2], a[3] != 0, static_cast<int>(a[4])));
    case M__kernelrpc_mach_vm_purgable_control_trap:
      if (loader::macos_profile()) {
        if (!ipc::is_current_task_port(static_cast<uint32_t>(a[0]))) return KERN_INVALID_ARGUMENT;
        auto* p = reinterpret_cast<int32_t*>(a[3]);
        int32_t state = 0;
        if (!vm::range_in_guest(a[3], sizeof(state)) ||
            copy_local(&state, p, sizeof(state)) != sizeof(state)) return 1;
        // SET can release the entire object. First ensure that the
        // caller supplied a writable in/out argument.
        if (!int32_t(a[2]) && copy_local(p, &state, sizeof(state)) != sizeof(state)) return 1;
        int kr = vm::purgable_control(a[1], int32_t(a[2]), state);
        if (kr) return kr;
        return copy_local(p, &state, sizeof(state)) == sizeof(state) ? 0 : 1;
      }
      if (a[3]) put<int32_t>(a[3], 0);
      return KERN_SUCCESS;

    case M_mach_msg2_trap: return mach_msg2(c, a);
    case M_mach_msg_trap: case M_mach_msg_overwrite_trap: {
      // mach_msg(msg, option, send_size, rcv_size, rcv_name, timeout, notify)
      ipc::MsgArgs m{};
      m.options = static_cast<uint32_t>(a[1]);
      m.bits = get<uint32_t>(a[0]);
      m.send_size = static_cast<uint32_t>(a[2]);
      m.remote = get<uint32_t>(a[0] + 8);
      m.local = get<uint32_t>(a[0] + 12);
      m.voucher = get<uint32_t>(a[0] + 16);
      m.id = get<uint32_t>(a[0] + 20);
      m.buf = a[0];
      m.rcv_size = static_cast<uint32_t>(a[3]);
      m.rcv_name = static_cast<uint32_t>(a[4]);
      m.timeout_ms = static_cast<uint32_t>(a[5]);
      return ipc::mach_msg(c, m);
    }

    case M_mach_timebase_info_trap: {
      uint32_t tb[2] = {static_cast<uint32_t>(commpage::g_timebase_numer),
                        static_cast<uint32_t>(commpage::g_timebase_denom)};
      memcpy(reinterpret_cast<void*>(a[0]), tb, 8);
      return KERN_SUCCESS;
    }
    case M_mach_wait_until_trap: {
      const uint64_t now = commpage::absolute_time();
      if (a[0] > now) {
        uint64_t ns = commpage::to_ns(a[0] - now);
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
        if (ns>=1000000000ull) {
          ipc::watch_service_sleep();
          const auto current=commpage::absolute_time();
          if (a[0]<=current) return KERN_SUCCESS;
          ns=commpage::to_ns(a[0]-current);
        }
#endif
        struct timespec ts = {static_cast<time_t>(ns / 1000000000), static_cast<long>(ns % 1000000000)};
        if (nanosleep(&ts, nullptr) < 0 && errno == EINTR) return KERN_ABORTED;
      }
      return KERN_SUCCESS;
    }
    case M_semaphore_signal_trap: return ipc::semaphore_signal(static_cast<uint32_t>(a[0]), false);
    case M_semaphore_signal_all_trap: return ipc::semaphore_signal(static_cast<uint32_t>(a[0]), true);
    case M_semaphore_wait_trap: return ipc::semaphore_wait(static_cast<uint32_t>(a[0]), -1, c.th);
    case M_semaphore_wait_signal_trap:
      return ipc::semaphore_wait(static_cast<uint32_t>(a[0]), -1, c.th, static_cast<uint32_t>(a[1]));
    case M_semaphore_timedwait_trap:
    case M_semaphore_timedwait_signal_trap: {
      const bool paired = n == M_semaphore_timedwait_signal_trap;
      const uint32_t sec = static_cast<uint32_t>(a[paired ? 2 : 1]);
      const uint32_t ns = static_cast<uint32_t>(a[paired ? 3 : 2]);
      if (ns >= 1000000000) return 18; // KERN_INVALID_VALUE, no side effects
      const int64_t timeout = int64_t(sec) * 1000000000 + ns;
      if (paired)
        return ipc::semaphore_wait(static_cast<uint32_t>(a[0]), timeout, c.th, static_cast<uint32_t>(a[1]));
      return ipc::semaphore_wait(static_cast<uint32_t>(a[0]), timeout, c.th);
    }
    case M_swtch_pri: case M_swtch: case M_thread_switch:
      sched_yield();
      return KERN_SUCCESS;
    case M_pid_for_task: {
      // (task, int* pid)
      uint64_t t = 0;
      if (static_cast<uint32_t>(a[0]) == ipc::kTaskName) {
        put<int32_t>(a[1], proc::self_pid());
        return KERN_SUCCESS;
      }
      const auto kind = ipc::kobject_of(static_cast<uint32_t>(a[0]), &t);
      if (kind != mig::Kobj::kTask && kind != mig::Kobj::kTaskNameOnly) return KERN_FAILURE;
      int32_t pid = ipc::pid_of_task(static_cast<int>(t));
      if (pid < 0) return KERN_FAILURE;
      put<int32_t>(a[1], pid);
      return KERN_SUCCESS;
    }
    case M_task_for_pid:
    case M_task_name_for_pid: {
      // (target_tport, pid, mach_port_name_t* t): launchd watches its jobs through these
      int32_t pid = static_cast<int32_t>(a[1]);
      int t = proc::task_for_caller(pid);
      uint32_t name = t >= 0 ? ipc::task_port_name(t) : 0;
      put<uint32_t>(a[2], name);
      return name ? KERN_SUCCESS : KERN_FAILURE;
    }
    case M_mach_generate_activity_id: {
      static std::atomic<uint64_t> next{1};
      put<uint64_t>(a[2], next.fetch_add(a[1] ? a[1] : 1));
      return KERN_SUCCESS;
    }
    case M_host_create_mach_voucher_trap: {
      // host_create_mach_voucher(host, recipes, size, voucher*). Of a voucher's attributes
      // this kernel keeps one, the bank attribute's persona: how a thread acts as another
      // persona (libdispatch asks the adopted voucher for it). A voucher without a bank
      // attribute is the null voucher, which every client takes for "nothing to carry".
      // Messages carry a right. Receipt does not change process credentials.
      // Recipes: {u32 key, command, previous_voucher, content_size; content}.
      constexpr uint32_t kKeyAll = ~0u, kKeyBank = 3, kCopy = 1, kRemove = 2, kSendPreprocess = 5, kRedeem = 10,
                         kBankCreate = 610, kModifyPersona = 611;
      uint32_t persona = 0;
      bool have = false;
      if (a[2] > 5120) return KERN_INVALID_ARGUMENT;
      if (!vm::range_in_guest(a[3],4) || (a[2] && !vm::range_in_guest(a[1],a[2]))) return 1;
      for (uint64_t off = 0; off < a[2];) {
        if (a[2]-off<16) return KERN_INVALID_ARGUMENT;
        uint32_t r[4];
        if (copy_local(r,reinterpret_cast<void*>(a[1]+off),16)!=16) return 1;
        if (r[3] > a[2] - off - 16) return KERN_INVALID_ARGUMENT;
        bool bank = r[0] == kKeyBank;
        if ((r[0] == kKeyAll && r[1] == kCopy) || (bank && (r[1] == kCopy || r[1] == kRedeem))) {
          uint64_t data = 0;
          if (r[2] && ipc::kobject_of(r[2], &data, true) == mig::Kobj::kVoucher) {
            persona = static_cast<uint32_t>(data);
            have = true;
          } else if (bank && r[1] == kRedeem) {
            return 0x14;  // KERN_INVALID_CAPABILITY: nothing to redeem
          }
        } else if (bank && r[1] == kBankCreate) {
          // The calling task's own bank attribute: its persona (mach_voucher_persona_self;
          // libdispatch's task voucher).
          persona = proc::self_persona();
          have = true;
        } else if (bank && r[1] == kSendPreprocess) {
          // (made ready to travel in a message: the same attribute)
        } else if (bank && r[1] == kModifyPersona && r[3] >= 4) {
          // No guest persona-management entitlement is established here.
          if (copy_local(&persona,reinterpret_cast<void*>(a[1]+off+16),4)!=4) return 1;
          if (persona!=proc::self_persona()) return 8; // KERN_NO_ACCESS
          have = true;
        } else if ((bank || r[0] == kKeyAll) && r[1] == kRemove) {
          have = false;
        } else if (bank) {
          ILOG(kMissing, "voucher recipe: bank command %u (previous %#x, %u bytes) not understood", r[1], r[2], r[3]);
        }
        off += 16 + r[3];
      }
      const uint32_t name=have ? ipc::kobject_port(mig::Kobj::kVoucher,persona) : 0;
      if (have && (!name || name==UINT32_MAX)) return 3;
      if (copy_local(reinterpret_cast<void*>(a[3]),&name,4)!=4) {
        if (name) ipc::port_deallocate(name);
        return 1;
      }
      return KERN_SUCCESS;
    }
    case M_task_dyld_process_info_notify_get_trap:
      if (a[1]) put<uint32_t>(a[1], 0);
      return KERN_SUCCESS;
    case M_macx_triggers: {
      constexpr uint64_t kEnableSwap = 0x20;
      if (!loader::macos_profile() || a[0] || a[1] || a[2] != kEnableSwap || a[3])
        return KERN_NOT_SUPPORTED;
      struct sysinfo memory{};
      if (sysinfo(&memory) != 0 || memory.totalswap == 0) return KERN_NOT_SUPPORTED;
      ILOG(kLoad, "macOS swap is provided by the host");
      return KERN_SUCCESS;
    }
    case M_iokit_user_client_trap: return iokit::user_client_trap(a);
    default:
      ILOG(kMissing, "mach %s (%d)", mach_name(n), n);
      return KERN_NOT_SUPPORTED;
  }
}

}  // namespace idroid::trap
