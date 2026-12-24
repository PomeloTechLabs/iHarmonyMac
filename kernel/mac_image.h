// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "mac_macho_abi.h"

namespace idroid::mac_abi {
enum class Architecture : uint32_t {
  Unknown=MineMachUnknown, Arm64=MineMachArm64, Arm64e=MineMachArm64e
};
inline constexpr uint32_t subtype_bits=MINE_CPU_SUBTYPE_BITS;
inline constexpr Architecture architecture(uint32_t subtype) {
  return static_cast<Architecture>(mine_arm64_abi(subtype));
}
struct Image {
  Architecture arch{};
  uint32_t type{};
  bool matches(Architecture expected, bool main) const {
    return arch != Architecture::Unknown && arch == expected &&
           (main ? type == 2 : type == 6 || type == 8);
  }
};

// Shared by import selection and mapped text. Unknown subtypes must
// never opt into either callback ABI. Ignore only CPU capability bits.
inline Image identify(const void* data, size_t size) {
  uint32_t h[4];
  if (!data || size < 32) return {};
  memcpy(h,data,sizeof h);
  const auto abi=static_cast<Architecture>(mine_macho_abi(h[0],h[1],h[2],h[3]));
  return abi==Architecture::Unknown ? Image{} : Image{abi,h[3]};
}

struct Mapping {
  Image image{};
  uint64_t header{}, begin{}, end{}, generation{};
};

// The system cache is mapped in ranges, not as separate MH_DYLIBs.
// Attribute an entire aligned instruction only. Do not infer a Mach-O
// type or permit an import override from cache membership alone.
struct CodeOrigin {
  Image image{};
  bool cache{};
  uint64_t header{};
};
template<class Table, class Ranges>
CodeOrigin origin(const Table& images, const Ranges& cache, uint64_t pc) {
  if (!pc || (pc & 3) || pc > UINT64_MAX-4) return {};
  const auto mapping = images.lookup(pc);
  if (mapping.generation) return {mapping.image, false, mapping.header};
  for (const auto& range : cache)
    if (range.lo <= pc && pc+4 <= range.hi)
      return {{Architecture::Arm64e, 0}, true};
  return {};
}

// The main executable and each library arrive at different addresses.
// Publish only an actual __TEXT,__text section of the mapped slice.
// Validate the entire command list before sharing its identity with readers.
inline Mapping executable_text(const void* data, size_t bytes, uint64_t address) {
  const auto image = identify(data, bytes);
  if (image.arch == Architecture::Unknown || !address || (address & 3) ||
      bytes > UINT64_MAX - address) return {};
  const auto* h = static_cast<const uint8_t*>(data);
  const auto u32 = [](const uint8_t* p) { uint32_t x; memcpy(&x,p,4); return x; };
  const auto u64 = [](const uint8_t* p) { uint64_t x; memcpy(&x,p,8); return x; };
  const auto commands = u32(h+16), size = u32(h+20);
  if (size > bytes-32 || commands > size/8) return {};
  const uint8_t* cmd = h+32;
  uint32_t left = size;
  Mapping result{};
  for (uint32_t i=0; i<commands; ++i) {
    if (left < 8) return {};
    const auto n = u32(cmd+4);
    if (n < 8 || (n & 7) || n > left) return {};
    if (u32(cmd) == 0x19) { // LC_SEGMENT_64
      if (n < 72 || u32(cmd+64) > (n-72)/80) return {};
      if (!memcmp(cmd+8, "__TEXT", 7) && (u32(cmd+60)&7) == 5) {
        const uint64_t base = u64(cmd+24), vm_size = u64(cmd+32);
        const uint64_t file_size = u64(cmd+48);
        if (u64(cmd+40) || file_size > vm_size) return {};
        for (uint32_t j=0; j<u32(cmd+64); ++j) {
          const auto* s = cmd+72+80*j;
          if (memcmp(s, "__text", 7) || memcmp(s+16, "__TEXT", 7)) continue;
          const uint64_t offset = u32(s+48), length = u64(s+40);
          if (result.header || offset < 32ull+size || (offset & 3) || length < 4 ||
              u64(s+32) < base || u64(s+32)-base != offset ||
              offset > file_size || length > file_size-offset ||
              offset > bytes || length > bytes-offset) return {};
          result = {image, address, address+offset, address+offset+length, 0};
        }
      }
    }
    cmd += n;
    left -= n;
  }
  return left ? Mapping{} : result;
}

// The trap path can interrupt the loader. Readers never take a lock or
// spin on an interrupted writer. Every publication has a fresh stamp,
// including after exec, so reusing a base cannot validate an old read.
struct ImagePublication {
  // Readers ignore odd stamps. Publish both bounds in the initial CAS:
  // a concurrent VM release must not cancel unrelated libraries, even
  // before their fields have been written. Two 31-bit page indices cover
  // the guest address space at 4 KiB granularity. For higher addresses
  // conservatively retain the old cancellation behavior. Completed stamps
  // still use the full generation and exact byte bounds.
  static constexpr uint64_t cancelled = 1;
  static constexpr uint64_t unknown_range = 5;
  static constexpr uint64_t page_mask = (1ULL << 31) - 1;
  static uint64_t pending(uint64_t header, uint64_t end) {
    const auto first = header >> 12, last = (end - 1) >> 12;
    return last > page_mask ? unknown_range : (first << 33) | (last << 2) | 3;
  }
  static bool overlaps(uint64_t start, uint64_t length, uint64_t header, uint64_t end) {
    return start < end && (start >= header || header - start < length);
  }
  static_assert(std::atomic<uint64_t>::is_always_lock_free);
  template<class Stamp>
  static void forget(Stamp& state, const std::atomic<uint64_t>& header,
                     const std::atomic<uint64_t>& end, uint64_t start, uint64_t length) {
    auto stamp = state.load();
    while (stamp && stamp != cancelled) {
      if (stamp & 1) {
        if (stamp != unknown_range &&
            !overlaps(start, length, (stamp >> 33) << 12,
                      (((stamp >> 2) & page_mask) + 1) << 12)) break;
      } else if (!overlaps(start, length, header.load(), end.load())) break;
      if (state.compare_exchange_strong(stamp,(stamp & 1) ? cancelled : 0)) break;
    }
  }
};

// Shared by executable and Objective-C image tables. Announce a slot
// before claiming it, so an interrupted publisher is visible to the VM
// invalidator and to fork. A hole is never an end marker. Shrink only
// during exec, when the former address space has no writers left.
class PublicationRange {
  static_assert(std::atomic<size_t>::is_always_lock_free);
  std::atomic<size_t> limit{0};
  // Widen before claiming a slot. Keep the same page bounds as a
  // pending publication so VM releases cannot miss an interrupted
  // writer. Holes and unloaded images only cause extra scans.
  // Complement the lower bound so the entire image table stays in BSS.
  std::atomic<uint64_t> inverted_low{0}, high{0};
public:
  size_t size() const { return limit.load(); }
  size_t candidates(uint64_t start, uint64_t length) const {
    const auto n=size();
    if (!n || !length || start>=high.load()) return 0;
    const auto first=~inverted_low.load();
    return start<first && first-start>=length ? 0 : n;
  }
  void include(size_t index, uint64_t pending) {
    const bool unknown=pending==ImagePublication::unknown_range;
    const auto first=unknown ? 0 : (pending>>33)<<12;
    const auto end=unknown ? UINT64_MAX : (((pending>>2)&ImagePublication::page_mask)+1)<<12;
    auto inverted=inverted_low.load();
    while (inverted<~first && !inverted_low.compare_exchange_strong(inverted,~first)) {}
    auto hi=high.load();
    while (hi<end && !high.compare_exchange_strong(hi,end)) {}
    auto n=limit.load();
    while (n<=index && !limit.compare_exchange_strong(n,index+1)) {}
  }
  void reset() {
    if (size()) limit=0;
    // A fork can also inherit bounds before a publisher raises limit.
    if (high.load()) high=0;
    if (inverted_low.load()) inverted_low=0;
  }
};

template<size_t Capacity, class Stamp = std::atomic<uint64_t>>
class ImageTable {
  struct Slot {
    Stamp stamp{};
    std::atomic<uint64_t> header{}, begin{}, end{}, identity{};
  } slots[Capacity]{};
  std::atomic<uint64_t> serial{0};
  PublicationRange range;
 public:
  uint64_t track(const void* data, size_t bytes, uint64_t address) {
    const auto m = executable_text(data, bytes, address);
    return m.header ? add(m.image, m.header, m.begin, m.end-m.begin) : 0;
  }
  void reset() {
    for (size_t i=0,n=range.size(); i<n; ++i)
      if (slots[i].stamp.load()) slots[i].stamp = 0;
    range.reset();
  }
  // Only the forking thread survives. Neither a publication in progress
  // nor a cancelled write can finish in the child. Keep completed images
  // and the serial counter, and avoid dirtying pages for ordinary forks.
  void after_fork() {
    for (size_t i=0,n=range.size(); i<n; ++i)
      if (slots[i].stamp.load() & 1) slots[i].stamp = 0;
  }
  void forget(uint64_t start, uint64_t length) {
    for (size_t i=0,n=range.candidates(start,length); i<n; ++i)
      ImagePublication::forget(slots[i].stamp,slots[i].header,slots[i].end,start,length);
  }
  // Called by the loader for a validated, non-overlapping executable
  // mapping. Invalidate the old mapping before MAP_FIXED replacement.
  uint64_t add(Image image, uint64_t header, uint64_t begin, uint64_t length) {
    if (!image.matches(image.arch,image.type == 2) || !header || begin < header ||
        (begin & 3) || length < 4 || length > UINT64_MAX-begin) return 0;
    const auto generation = ++serial;
    for (size_t i=0; i<Capacity; ++i) {
      auto& slot=slots[i];
      if (slot.stamp.load()) continue;
      uint64_t empty = 0;
      uint64_t writing = ImagePublication::pending(header,begin+length);
      range.include(i,writing);
      if (!slot.stamp.compare_exchange_strong(empty,writing)) continue;
      slot.header = header;
      slot.begin = begin;
      slot.end = begin+length;
      slot.identity = (uint64_t(image.arch)<<32) | image.type;
      if (!slot.stamp.compare_exchange_strong(writing,generation<<1)) {
        if (writing == ImagePublication::cancelled) slot.stamp = 0;
        return 0;
      }
      return generation;
    }
    return 0;
  }
  Mapping lookup(uint64_t pc) const {
    if (pc & 3) return {};
    for (size_t i=0,n=range.candidates(pc,4); i<n; ++i) {
      const auto& slot=slots[i];
      const auto stamp = slot.stamp.load();
      if (!stamp || (stamp & 1)) continue;
      const auto begin = slot.begin.load(), end = slot.end.load();
      if (end <= begin || !mine_arm64_instruction(pc, begin, end-begin)) continue;
      const auto id = slot.identity.load(), header = slot.header.load();
      if (stamp == slot.stamp.load())
        return {{Architecture(id>>32),uint32_t(id)},header,begin,end,stamp>>1};
    }
    return {};
  }
};
}  // namespace idroid::mac_abi
