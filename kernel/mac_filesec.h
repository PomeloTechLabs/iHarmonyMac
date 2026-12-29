// SPDX-License-Identifier: GPL-3.0-or-later
// Darwin kauth_filesec layout per sys/kauth.h and tiann/iDroid 4f4802b1.
// No translation of guest ACLs into Harmony file permissions.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include "darwin.h"
#include "host_memory.h"
#include "path.h"
#include "vm.h"

namespace idroid::mac_filesec {
namespace d = darwin;

inline int read_path(uint64_t address,char (&name)[path::kMax]) {
  for (size_t n=0;n<sizeof name;) {
    const auto bytes=std::min(sizeof name-n,size_t(4096-((address+n)&4095)));
    if (!vm::range_in_guest(address+n,bytes)) return d::EFAULT_;
    const auto got=copy_local(name+n,reinterpret_cast<const void*>(address+n),bytes);
    if (got<=0) return d::EFAULT_;
    if (memchr(name+n,0,got)) return 0;
    if (size_t(got)!=bytes) return d::EFAULT_;
    n+=bytes;
  }
  return d::ENAMETOOLONG_;
}

// The existing guest metadata stores uid, gid, mode and BSD flags. Never
// silently discard a requested access rule on a successful create.
inline int validate(uint64_t address) {
  if (!address) return 0;
  struct Header {
    uint32_t magic;
    uint8_t owner[16],group[16];
    uint32_t count,flags;
  } h{};
  static_assert(sizeof h==44);
  if (!vm::range_in_guest(address,sizeof h) ||
      copy_local(&h,reinterpret_cast<const void*>(address),sizeof h)!=sizeof h)
    return d::EFAULT_;
  if (h.magic!=0x012cc16du || (h.count!=UINT32_MAX && h.count>128)) return d::EINVAL_;
  if (h.count==UINT32_MAX) return 0;
  uint8_t entry[24];
  for (uint32_t i=0;i<h.count;++i) {
    const auto p=address+sizeof h+i*sizeof entry;
    if (!vm::range_in_guest(p,sizeof entry) ||
        copy_local(entry,reinterpret_cast<const void*>(p),sizeof entry)!=sizeof entry)
      return d::EFAULT_;
  }
  return h.count || h.flags ? d::ENOTSUP_ : 0;
}
} // namespace idroid::mac_filesec
