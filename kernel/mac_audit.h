// SPDX-License-Identifier: GPL-3.0-or-later
// Darwin audit and system events, following tiann/iDroid 4f4802b1
// kernel/bsd_misc.cpp and XNU bsd/bsm/audit.h.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "darwin.h"
#include "host_memory.h"
#include "proc.h"
#include "vm.h"

namespace idroid::mac_audit {
namespace d=darwin;
constexpr uint32_t get_condition_old=20, get_process=28, get_condition=37;

// In auditpinfo_addr_t the pid comes first. ap_flags still requires
// 8-byte alignment. Appending a 48-byte auditinfo_addr_t at offset 4
// misplaces the flags by four bytes.
struct Process {
  int32_t pid;
  uint32_t uid,masks[2];
  int32_t device;
  uint32_t type,address[4],session,pad;
  uint64_t flags;
};
static_assert(sizeof(Process)==56 && offsetof(Process,session)==40 && offsetof(Process,flags)==48);

inline bool load(void* data,uint64_t address,size_t n) {
  return vm::range_in_guest(address,n) &&
         copy_local(data,reinterpret_cast<void*>(address),n)==ssize_t(n);
}
inline int store(uint64_t address,const void* data,size_t n) {
  return !n || (vm::range_in_guest(address,n) &&
                copy_local(reinterpret_cast<void*>(address),data,n)==ssize_t(n)) ? 0 : d::EFAULT_;
}

inline int uid(uint64_t address,bool set) {
  if (!set) {
    const auto value=proc::audit_info().audit_uid;
    return store(address,&value,sizeof value);
  }
  uint32_t value;
  if (!load(&value,address,sizeof value)) return d::EFAULT_;
  return proc::set_audit_uid(value);
}

inline int current(uint64_t address,uint64_t size) {
  auto info=proc::audit_info();
  if (proc::cred().euid) info.masks[0]=info.masks[1]=UINT32_MAX;
  return store(address,&info,std::min<uint64_t>(sizeof info,size));
}

inline int query(uint32_t command,uint64_t address,uint64_t size) {
  if (proc::cred().euid) return d::EPERM_;
  if (command==get_condition || command==get_condition_old) {
    if (size!=4 && size!=8) return d::EINVAL_;
    const uint64_t state=2; // AUC_NOAUDIT. Session events remain available.
    return store(address,&state,size);
  }
  if (command!=get_process || size!=sizeof(Process)) return d::EINVAL_;
  Process reply{};
  if (!load(&reply.pid,address,sizeof reply.pid)) return d::EFAULT_;
  proc::AuditInfo info;
  if (int e=proc::audit_info_for_pid(reply.pid,info)) return e;
  reply.uid=info.audit_uid;
  memcpy(reply.masks,info.masks,sizeof reply.masks);
  reply.device=info.terminal_device;
  reply.type=info.terminal_address_type;
  memcpy(reply.address,info.terminal_address,sizeof reply.address);
  reply.session=info.session;
  reply.flags=info.flags;
  return store(address,&reply,sizeof reply);
}

inline int audit(uint64_t length) {
  if (proc::cred().euid) return d::EPERM_;
  // The audit trail is off. Do not persist user-space BSM records or
  // pass them to any host audit service.
  return length>32767 ? d::EINVAL_ : 0;
}

// Validate the two NUL-terminated fields up to the XNU limits, including
// a terminator at the very last byte before an inaccessible page. Never
// forward either string to the host log.
inline int field(uint64_t addr,size_t limit) {
  char scratch[96];
  if (limit>sizeof scratch) return d::EINVAL_;
  while (limit) {
    const size_t n=std::min<size_t>(limit,4096-(addr&4095));
    if (!load(scratch,addr,n)) return d::EFAULT_;
    if (memchr(scratch,0,n)) return 0;
    addr+=n;
    limit-=n;
  }
  return d::ENAMETOOLONG_;
}
inline int system_event(uint64_t event,uint64_t payload) {
  if (int e=field(event,64)) return e;
  return field(payload,96);
}
} // namespace idroid::mac_audit
