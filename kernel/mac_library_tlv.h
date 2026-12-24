// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "mac_image.h"

namespace idroid::mac_tlv {
// The code mapping identifies the slice. Only the corresponding private
// file-backed part of __DATA can later supply the descriptors.
struct Library {
  mac_abi::Mapping text{};
  uint64_t data{}, size{}, offset{}, descriptors{};
  unsigned count{};
  bool matches(uint64_t address,uint64_t length,uint64_t file_offset) const {
    return count && data==address && size==length && offset==file_offset;
  }
};
inline Library library(const void* image, size_t bytes, uint64_t base, uint64_t offset) {
  const auto* h=static_cast<const uint8_t*>(image);
  auto u32=[](const uint8_t* p){uint32_t v; memcpy(&v,p,4); return v;};
  auto u64=[](const uint8_t* p){uint64_t v; memcpy(&v,p,8); return v;};
  if (!h || bytes<32 || !(u32(h+24)&0x800000) || // MH_HAS_TLV_DESCRIPTORS
      !mac_abi::identify(image,bytes).matches(mac_abi::Architecture::Arm64,false)) return {};
  // executable_text checks every load command and the section table sizes.
  auto text=mac_abi::executable_text(image,bytes,base);
  if (!text.header) return {};
  uint64_t preferred=0;
  bool seen=false, data=false;
  Library out{};
  for (auto* c=h+32; c<h+32+u32(h+20); c+=u32(c+4)) {
    if (u32(c)!=0x19) continue;
    const auto vm=u64(c+24), span=u64(c+32), file=u64(c+40), size=u64(c+48);
    if (!memcmp(c+8,"__TEXT",7)) {
      if (seen || file || size!=bytes || span!=size || u32(c+60)!=5) return {};
      preferred=vm;
      seen=true;
    }
    if (memcmp(c+8,"__DATA",7)) continue;
    if (!seen || data || vm<preferred || vm-preferred!=file || file<bytes ||
        (file|span)%16384 || u32(c+60)!=3 || !size || size>span ||
        file>UINT64_MAX-base || span>UINT64_MAX-base-file ||
        file>UINT64_MAX-offset || size>UINT64_MAX-offset-file) return {};
    data=true;
    for (unsigned j=0;j<u32(c+64);++j) {
      const auto* s=c+72+80*j;
      if ((u32(s+64)&255)!=0x13) continue; // S_THREAD_LOCAL_VARIABLES
      const auto pos=u64(s+32), n=u64(s+40);
      if (out.count || memcmp(s,"__thread_vars",14) || memcmp(s+16,"__DATA",7) ||
          pos<vm || (pos&7) || !n || n%24 || n>24*1024 || n>size ||
          pos-vm>size-n || u32(s+48)!=file+(pos-vm)) return {};
      out={text,base+file,(size+16383)&~uint64_t(16383),offset+file,
           base+file+(pos-vm),unsigned(n/24)};
    }
  }
  return out;
}
} // namespace idroid::mac_tlv
