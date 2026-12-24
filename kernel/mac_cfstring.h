// SPDX-License-Identifier: GPL-3.0-or-later
// Clang constant objects, for the 26B131 Foundation and CoreFoundation cache.
#pragma once
#include "mac_cxx.h"
#include "mac_framework_classes.h"
#include "mac_image.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <iterator>
#include <map>
#include <vector>

namespace idroid::mac_cfstring {

inline bool requested(const char* const* env, unsigned uid, unsigned euid) {
  if (!env || uid != 501 || euid != uid) return false;
  for (; *env; ++env)
    if (!strncmp(*env, "MINE_CFSTRING_ABI=", 18)) return !strcmp(*env, "MINE_CFSTRING_ABI=arm64");
  return false;
}

struct Range {
  uint64_t address = 0, size = 0;
  bool contains(uint64_t p, uint64_t n) const {
    return p >= address && n <= size && p - address <= size - n;
  }
};
struct Section {
  uint64_t image, text_size, segment, size, address, count;
  Range numbers, arrays, dictionaries, elements, constants, code;
  Range classes, data, definitions, descriptors, methods;
  Range swift_data, swift_types, categories;
  Range conformances, swift_const, got, typerefs;
  Range literal_data;
  bool has_classes() const {
    return classes.size && data.size && descriptors.size &&
           (definitions.size || (swift_data.size && swift_types.size));
  }
  bool has_metadata() const {
    return has_classes() || (data.size && descriptors.size && categories.size);
  }
  bool needs_data() const { return has_metadata() || literal_data.size; }
  bool present() const {
    return count || numbers.size || arrays.size || dictionaries.size ||
           (constants.size && code.size) || has_metadata() ||
           ((constants.size || got.size) &&
            ((conformances.size && swift_const.size) || typerefs.size));
  }
};
inline uint64_t wide(const unsigned char* p) {
  uint64_t value;
  memcpy(&value, p, sizeof value);
  return value;
}

// Only accept file-backed, regular, compiler-generated sections of a private image.
// Keep the class declarations separate from immutable Foundation literals.
inline Section find(const void* image, size_t bytes, uint64_t base) {
  using mac_cxx::word;
  auto* h = static_cast<const unsigned char*>(image);
  if ((base & 16383) || mac_abi::identify(h, bytes).arch != mac_abi::Architecture::Arm64 ||
      (word(h+24) & 0x80000080) != 0x80) return {};
  const auto count = word(h+16), size = word(h+20);
  if (size > bytes-32 || size > (1u<<22) || count > size/8) return {};
  uint64_t preferred = 0, text = 0;
  Section result{};
  uint32_t off = 0;
  for (uint32_t i = 0; i < count; ++i) {
    if (size-off < 8) return {};
    const auto* c = h+32+off;
    const auto n = word(c+4);
    if (n < 8 || n % 8 || n > size-off) return {};
    off += n;
    if (word(c) != 0x19) continue;
    if (n < 72 || word(c+64) > (n-72)/80) return {};
    const auto vm = wide(c+24), len = wide(c+32), file = wide(c+40), span = wide(c+48);
    if (!memcmp(c+8, "__TEXT", 7)) {
      if (text || file || span < 32+size || span > bytes || span != len || word(c+60) != 5) return {};
      preferred = vm;
      text = span;
      for (uint32_t j = 0; j < word(c+64); ++j) {
        const auto* s = c+72+j*80;
        const bool methods = !memcmp(s, "__objc_methlist", 16);
        const bool swift = !memcmp(s,"__constg_swiftt",16);
        const bool protocols = !memcmp(s,"__swift5_proto",15);
        const bool typerefs = !memcmp(s,"__swift5_typeref",16);
        const bool rodata = !memcmp(s,"__const",8);
        if (!methods && !swift && !protocols && !typerefs && !rodata && memcmp(s, "__text", 7)) continue;
        const auto addr = wide(s+32), length = wide(s+40);
        if (protocols || typerefs || rodata) {
          auto& metadata = protocols ? result.conformances :
                           typerefs ? result.typerefs : result.swift_const;
          if (metadata.size || memcmp(s+16,"__TEXT",7) || word(s+64) ||
              addr<vm || !length || length>span || addr-vm>span-length ||
              word(s+48)!=addr-vm ||
              (protocols && ((addr|length)%4 || length>65536)) ||
              (typerefs && length>262144)) continue;
          metadata={base+(addr-vm),length};
          continue;
        }
        auto& range = methods ? result.methods : swift ? result.swift_types : result.code;
        if (swift && word(s+64)) continue;
        if (range.size || memcmp(s+16, "__TEXT", 7) || addr < vm ||
            !length || length > span || addr-vm > span-length ||
            // Both are S_REGULAR. S_ATTR_NO_DEAD_STRIP is optional.
            word(s+48) != addr-vm || (methods || swift ? (word(s+64) & ~0x10000000u) != 0 :
                                     !(word(s+64) & 0x80000000))) return {};
        range = {base+(addr-vm),length};
      }
    }
    if (!memcmp(c+8, "__DATA", 7) && (result.classes.size || result.categories.size || result.count)) {
      if (result.data.size || vm < preferred || vm-preferred != file ||
          file < result.segment-base+result.size || file > UINT32_MAX ||
          file > UINT64_MAX-base || len > UINT64_MAX-base-file || span > len ||
          (file | len) % 16384 || word(c+60) != 3) continue;
      // dyld maps the file pages and the zero-fill tail separately. Track the
      // former only. Metadata must still be entirely inside the file span.
      result.data = {base+file, (span+16383) & ~uint64_t(16383)};
      // Only the exact file-backed __data section may supply additional
      // bytes to __cfstring. Do not accept padding, BSS or metadata.
      bool invalid_data=false;
      uint64_t previous=vm;
      for (uint32_t j = 0; j < word(c+64); ++j) {
        const auto* s = c+72+j*80;
        const auto addr = wide(s+32), length = wide(s+40);
        if (length) {
          if (addr<previous || length>len || addr-vm>len-length) invalid_data=true;
          else previous=addr+length;
        }
        if (result.count && !memcmp(s,"__data",7)) {
          if (result.literal_data.size || memcmp(s+16,"__DATA",7) || word(s+64) ||
              !length || addr<vm || length>span || addr-vm>span-length ||
              word(s+48)!=file+(addr-vm)) invalid_data=true;
          else result.literal_data={base+file+(addr-vm),length};
        }
        if (!result.classes.size && !result.categories.size) continue;
        Range* field = !memcmp(s, "__objc_data", 12) ? &result.definitions :
                       result.swift_types.size && !memcmp(s,"__data",7) ? &result.swift_data :
                       !memcmp(s, "__objc_const", 13) ? &result.descriptors : nullptr;
        if (!field) continue;
        if (field->size || memcmp(s+16, "__DATA", 7) || addr < vm ||
            !length || length > span || addr-vm > span-length || (addr & 7) ||
            word(s+48) != file+(addr-vm) || word(s+64)) return {};
        *field = {base+file+(addr-vm), length};
      }
      if (invalid_data) result.literal_data={};
      const auto& a = result.definitions;
      const auto& b = result.descriptors;
      if (a.address < b.address+b.size && b.address < a.address+a.size) return {};
      const auto& t = result.swift_data;
      if ((t.address < b.address+b.size && b.address < t.address+t.size) ||
          (t.address < a.address+a.size && a.address < t.address+t.size)) return {};
    }
    if (memcmp(c+8, "__DATA_CONST", 13)) continue;
    if (!text || result.segment || vm < preferred || vm-preferred != file || file < text || file > UINT32_MAX ||
        file > UINT64_MAX-base || len > UINT64_MAX-base-file || span > len ||
        (file | len) % 16384 || word(c+60) != 3 || word(c+68) != 16) return {};
    result.image = base;
    result.text_size = text;
    result.segment = base+file;
    result.size = len;
    uint64_t previous = vm;
    for (uint32_t j = 0; j < word(c+64); ++j) {
      const auto* s = c+72+j*80;
      const auto addr = wide(s+32), length = wide(s+40);
      if (!length) continue;
      if (addr < previous || length > span || addr-vm > span-length ||
          file+(addr-vm) != word(s+48)) return {};
      previous = addr + length;
      uint32_t stride = 8, flags = 0x10000000;
      Range *field = nullptr;
      if (!memcmp(s, "__cfstring", 11)) { stride = 32; flags = 0; }
      else if (!memcmp(s, "__objc_intobj", 14)) { field = &result.numbers; stride = 24; }
      else if (!memcmp(s, "__objc_arrayobj", 16)) { field = &result.arrays; stride = 24; }
      else if (!memcmp(s, "__objc_dictobj", 15)) { field = &result.dictionaries; stride = 40; }
      else if (!memcmp(s, "__objc_arraydata", 16)) field = &result.elements;
      else if (!memcmp(s, "__objc_classlist", 16)) field = &result.classes;
      else if (!memcmp(s, "__objc_catlist", 15)) field = &result.categories;
      else if (!memcmp(s, "__const", 8)) {
        if ((addr & 7) || length > (1u<<24) || word(s+64) != 0) continue;
        field = &result.constants;
        flags = 0;
        stride = 1;
      } else if (!memcmp(s, "__got", 6)) {
        if ((addr & 7) || (length % 8) || length > (1u<<22) || word(s+64) != 6) continue;
        field = &result.got;
        flags = 6;
        stride = 8;
      } else continue;
      if ((field ? field->size : result.count) || memcmp(s+16, "__DATA_CONST", 13) ||
          (addr & 7) || length % stride || length > (1u<<24) || word(s+64) != flags) return {};
      const auto start = base+file+(addr-vm);
      if (field) *field = {start, length};
      else { result.address = start; result.count = length/32; }
    }
  }
  return off == size ? result : Section{};
}

// Swift 6 emits an indirect relative protocol descriptor in the conformance
// record. Only imported Swift protocols have this private constant slot.
// Direct references, generic type accessors, GOT entries and witness tables
// keep their compiler representation.
template<class Read, class Protocol, class Bind>
unsigned bind_protocols(const Section& s, Read read, Protocol is_protocol, Bind bind) {
  if (!s.constants.size || !s.swift_const.size || !s.conformances.size ||
      s.conformances.size>65536 || (s.conformances.address|s.conformances.size)%4) return 0;
  unsigned done=0;
  for (uint64_t i=0;i<s.conformances.size;i+=4) {
    const auto entry=s.conformances.address+i;
    int32_t offset=0;
    if (!read(entry,&offset,4) || !offset || offset%4) continue;
    const uint64_t record=entry+offset;
    int32_t protocol=0;
    if (!s.swift_const.contains(record,16) || !read(record,&protocol,4) ||
        (protocol&3)!=1) continue;
    const uint64_t slot=record+protocol-1;
    uint64_t target=0;
    if ((slot&7) || (!s.constants.contains(slot,8) && !s.got.contains(slot,8)) ||
        !read(slot,&target,8) || !target || (target&3) || !is_protocol(target)) continue;
    if (bind(slot,target,44678)) ++done;
  }
  return done;
}

// Sign indirect Swift ContextDescriptor slots (DA, addr-div=1, disc=0xae86)
// referenced from __swift5_proto (imported protocols & IndirectTypeDescriptor)
// and __swift5_typeref (0x02 symbolic indirect context descriptor references).
// On plain arm64, ld64/lld may place these slots in __DATA_CONST,__got or
// __DATA_CONST,__const; native arm64e libswiftCore authenticates them all.
template<class Read, class InCache, class Bind>
unsigned bind_swift_metadata(const Section& s, Read read, InCache in_cache, Bind bind) {
  auto slot_valid = [&](uint64_t slot) {
    return !(slot & 7) && (s.constants.contains(slot, 8) || s.got.contains(slot, 8));
  };
  auto check_kind = [&](uint64_t target, unsigned mask) {
    uint32_t flags = 0;
    if (!target || (target & 3) || !in_cache(target) || !read(target, &flags, 4)) return false;
    const unsigned kind = flags & 31u;
    return kind < 32u && ((mask >> kind) & 1u) != 0;
  };
  constexpr unsigned kProtocolMask = 1u << 3;
  constexpr unsigned kTypeMask = (1u << 16) | (1u << 17) | (1u << 18);
  constexpr unsigned kContextMask = (1u << 0) | (1u << 3) | (1u << 4) | kTypeMask;
  unsigned done = 0;
  if ((s.constants.size || s.got.size) && s.swift_const.size && s.conformances.size &&
      s.conformances.size <= 65536 && !((s.conformances.address | s.conformances.size) % 4)) {
    for (uint64_t i = 0; i < s.conformances.size; i += 4) {
      const auto entry = s.conformances.address + i;
      int32_t offset = 0;
      if (!read(entry, &offset, 4) || !offset || offset % 4) continue;
      const uint64_t record = entry + static_cast<int64_t>(offset);
      int32_t fields[4] = {};
      if (!s.swift_const.contains(record, 16) || !read(record, fields, 16)) continue;
      if ((fields[0] & 3) == 1) {
        const uint64_t slot = record + static_cast<int64_t>(fields[0]) - 1;
        uint64_t target = 0;
        if (slot_valid(slot) && read(slot, &target, 8) &&
            check_kind(target, kProtocolMask) && bind(slot, target, 44678))
          ++done;
      }
      const uint32_t cflags = static_cast<uint32_t>(fields[3]);
      if (((cflags >> 3) & 7u) == 1u && fields[1] != 0) {
        const uint64_t slot = (record + 4) + static_cast<int64_t>(fields[1]);
        uint64_t target = 0;
        if (slot_valid(slot) && read(slot, &target, 8) &&
            check_kind(target, kTypeMask) && bind(slot, target, 44678))
          ++done;
      }
    }
  }
  if ((s.constants.size || s.got.size) && s.typerefs.size && s.typerefs.size <= 262144) {
    std::vector<unsigned char> buf(s.typerefs.size);
    if (read(s.typerefs.address, buf.data(), buf.size())) {
      for (size_t pos = 0; pos < buf.size();) {
        const unsigned char b = buf[pos];
        if (b >= 0x01 && b <= 0x17) {
          if (pos + 5 > buf.size()) break;
          if (b == 0x02) {
            int32_t rel = 0;
            memcpy(&rel, buf.data() + pos + 1, 4);
            const uint64_t slot = s.typerefs.address + pos + 1 + static_cast<int64_t>(rel);
            uint64_t target = 0;
            if (slot_valid(slot) && read(slot, &target, 8) &&
                check_kind(target, kContextMask) && bind(slot, target, 44678))
              ++done;
          }
          pos += 5;
        } else if (b >= 0x18 && b <= 0x1f) {
          if (pos + 9 > buf.size()) break;
          pos += 9;
        } else {
          ++pos;
        }
      }
    }
  }
  return done;
}

// The SDK probe resolves the same public export through dlsym for both ABIs.
inline constexpr uint64_t class_reference = 0x1ed8887b8;
inline constexpr uint64_t integer_class = 0x1ed8697a8;
inline constexpr uint64_t dictionary_class = 0x1ed8881a0;
inline constexpr uint64_t array_class = 0x1ed888588;
inline constexpr uint64_t global_block_class = 0x1ed88f940;
struct Literal { uint64_t isa, flags, chars, length; };
static_assert(sizeof(Literal) == 32);
inline bool matches(const Section& s, const Literal& v, bool data_mapped=false) {
  if (v.isa != class_reference || (v.flags != 1992 && v.flags != 2000)) return false;
  const auto unit = v.flags == 2000 ? 2u : 1u;
  const auto fits = [&](Range r) {
    // Require space for a terminator without overflowing length * unit.
    return r.contains(v.chars,unit) && v.length < (r.size-(v.chars-r.address))/unit;
  };
  return fits({s.image,s.text_size}) ||
         (data_mapped && !(v.chars % unit) && fits(s.literal_data));
}

// Values are the compiler layouts from foundation_probe.m in both SDK
// targets. Only relocate the fixed class field. Never change a callback,
// a descriptor, the captured data or any object supplied at runtime.
template<class Read, class Bind>
unsigned bind_objects(const Section& s, Read read, Bind bind) {
  unsigned bound = 0;
  const Range text{s.image, s.text_size};
  for (uint64_t i = 0; i < s.numbers.size; i += 24) {
    uint64_t v[3];
    char type[2];
    const auto p = s.numbers.address + i;
    if (!read(p, v, sizeof v)) break;
    if (v[0] == integer_class && text.contains(v[1], sizeof type) &&
        read(v[1], type, sizeof type) && type[0] && !type[1] &&
        strchr("cCsSiIlLqQB", type[0]) && bind(p, integer_class)) ++bound;
  }
  auto valid_array = [&](uint64_t p, uint64_t count) {
    return !(p & 7) && count && count <= s.elements.size / 8 &&
           s.elements.contains(p, count * 8);
  };
  for (uint64_t i = 0; i < s.arrays.size; i += 24) {
    uint64_t v[3];
    const auto p = s.arrays.address + i;
    if (!read(p, v, sizeof v)) break;
    if (v[0] == array_class && valid_array(v[2],v[1]) && bind(p,array_class)) ++bound;
  }
  for (uint64_t i = 0; i < s.dictionaries.size; i += 40) {
    uint64_t v[5];
    const auto p = s.dictionaries.address + i;
    if (!read(p, v, sizeof v)) break;
    if (v[0] == dictionary_class && v[1] == 1 && valid_array(v[3],v[2]) &&
        valid_array(v[4],v[2]) && bind(p,dictionary_class)) ++bound;
  }
  // A global Block has no captured state. The compiler mixes these with
  // ordinary constants. Read in chunks, then check the entire typed record.
  if (!s.code.size) return bound;
  uint64_t chunk[256];
  for (uint64_t i = 0; i < s.constants.size; i += sizeof chunk) {
    const auto left = s.constants.size - i;
    const auto n = left < sizeof chunk ? left : sizeof chunk;
    if (!read(s.constants.address + i, chunk, n)) break;
    for (size_t j = 0; j < n/8; ++j) {
      if (chunk[j] != global_block_class) continue;
      const auto p = s.constants.address + i + j*8;
      uint64_t block[4], desc[4];
      if (!s.constants.contains(p,sizeof block) || !read(p,block,sizeof block) ||
          block[0] != global_block_class || (block[1] != 0x50000000 && block[1] != 0x70000000) ||
          (block[2] & 3) || !s.code.contains(block[2],4) || (block[3] & 7) ||
          !s.constants.contains(block[3],sizeof desc) || !read(block[3],desc,sizeof desc) ||
          desc[0] || desc[1] != sizeof block || !text.contains(desc[2],2) || desc[3]) continue;
      if (bind(p,global_block_class)) ++bound;
    }
  }
  return bound;
}

// NSObject exports from the same two SDK clients as the literal classes.
inline constexpr uint64_t ns_object = 0x1ed82cf70, ns_meta = 0x1ed82cf98;
inline constexpr uint64_t ns_input = 0x1ed888128, ns_input_meta = 0x1ed887cc8;
inline constexpr uint64_t swift_root = 0x1ed8473a8, swift_meta = 0x1ed847330;
inline constexpr uint64_t empty_cache = 0x180443a60;
// Aggregate rejection reasons per image. No app strings or object contents.
struct ClassStats {
  unsigned unreadable = 0, layout = 0, methods = 0, pair = 0, external = 0,
           unresolved = 0, duplicate = 0, failed = 0, imported = 0;
  // Report the failed ABI check, never names, object bytes or app pointers.
  enum Reason : unsigned {
    Storage = 1, Cache, Tag, SwiftHeader, DescriptorRange, DescriptorFlags,
    DescriptorSize, Name, Root, DifferentNames, Overlap, Parent
  };
  struct Miss {
    unsigned index, reason, swift, meta, root, parent, parent_meta;
  } misses[8]{};
  unsigned recorded = 0;
  void reject(unsigned index, Reason reason, bool swift, bool meta,
              uint64_t root=0, uint64_t parent=0, uint64_t parent_meta=0) {
    if (recorded >= std::size(misses)) return;
    // Only report aligned offsets into the 26B131 framework class range.
    auto offset=[](uint64_t v) -> unsigned {
      return v>=0x1ed800000 && v<0x1eec00000 && !(v%8) ? unsigned(v-0x1ed800000) : ~0u;
    };
    misses[recorded++]={index,reason,swift,meta,offset(root),offset(parent),offset(parent_meta)};
  }
};
using Pairs = std::map<uint64_t,uint64_t>;

template<class Read>
bool relative_methods(const Section& s, Read read, uint64_t list) {
  uint32_t header[2];
  return !(list & 3) && s.methods.contains(list,8) &&
         read(list,header,8) && header[0]==0x8000000c && header[1] &&
         s.methods.contains(list,8+12ull*header[1]);
}

// Category method lists have the same ABI as class_ro_t::baseMethods.
// The class reference itself is a plain pointer. Accept only the 64-byte
// record with relative entries, as emitted by the SDK category probe.
template<class Read, class Relocate>
unsigned bind_categories(const Section& s, Read read, Relocate relocate) {
  if (!s.categories.size || s.categories.size>8192*8 || s.categories.size%8) return 0;
  const Range text{s.image,s.text_size};
  unsigned count=0;
  for (uint64_t i=0;i<s.categories.size;i+=8) {
    uint64_t p, fields[8];
    if (!read(s.categories.address+i,&p,8) || p%8 ||
        !s.descriptors.contains(p,sizeof fields) || !read(p,fields,sizeof fields) ||
        fields[7]!=sizeof fields || !text.contains(fields[0],2) || !fields[1] ||
        fields[1]%8 || (!fields[2] && !fields[3]) ||
        (fields[2] && !relative_methods(s,read,fields[2])) ||
        (fields[3] && !relative_methods(s,read,fields[3]))) continue;
    if ((fields[2] && !relocate(p+16,fields[2],0xc310)) ||
        (fields[3] && !relocate(p+24,fields[3],0xc310))) break;
    ++count;
  }
  return count;
}

// Per address space. Only publish complete, checked images. A remap of text,
// constants or data retires the whole image. A reader may race another
// dlopen or munmap and must see the same publication before and after lookup.
// Fixed storage keeps this path allocation-free when unmapping or forking.
template<size_t capacity, class Version=std::atomic<uint64_t>>
class ClassTable {
  static constexpr size_t limit=256;
  // Readers, fork and exec need only this contiguous array to skip empty
  // slots. Keep it separate from the 256 class pairs in each image.
  Version versions[capacity]{};
  std::atomic<uint64_t> serial{0};
  mac_abi::PublicationRange range;
  struct Image {
    std::atomic<uint64_t> first{}, end{}, count{};
    struct Pair { std::atomic<uint64_t> type{}, meta{}, root{}; } pairs[limit];
    std::atomic<uint64_t> dependencies[capacity]{};
  };
  Image images[capacity]{};
public:
  // Capture the full ancestry, so unloading a grandparent invalidates
  // derived exports even when the same address is reused on another load.
  using Dependencies = std::array<uint64_t,capacity>;
  bool valid(const Dependencies& deps) const {
    for (size_t i=0; i<capacity; ++i)
      if (deps[i] && ((deps[i]&1) || versions[i].load()!=deps[i])) return false;
    return true;
  }
  void remember(const Section& s, const Pairs& pairs, const Pairs& roots={},
                const Dependencies& deps={}) {
    if (pairs.empty() || pairs.size()>limit || pairs.size()*8!=s.classes.size) return;
    if (!s.image || !s.data.size || s.data.address<s.image ||
        s.data.size>UINT64_MAX-s.data.address) return;
    const auto end=s.data.address+s.data.size;
    for (size_t slot=0;slot<capacity;++slot) {
      auto& version=versions[slot];
      if (version.load()) continue;
      uint64_t empty=0;
      auto busy=mac_abi::ImagePublication::pending(s.image,end);
      range.include(slot,busy);
      if (!version.compare_exchange_strong(empty,busy)) continue;
      auto& image=images[slot];
      image.first=s.image;
      image.end=end;
      size_t i=0;
      for (const auto& [p,meta]:pairs) {
        if (!s.definitions.contains(p,40) || !s.definitions.contains(meta,40)) continue;
        const auto root=roots.find(p);
        image.pairs[i].root=root==roots.end() ? ns_meta : root->second;
        image.pairs[i].type=p;
        image.pairs[i++].meta=meta;
      }
      image.count=i;
      for (size_t j=0; j<capacity; ++j)
        if (image.dependencies[j].load()!=deps[j]) image.dependencies[j]=deps[j];
      if (!i || !valid(deps) ||
          !version.compare_exchange_strong(busy,(++serial)<<1)) version=0;
      return;
    }
  }
  bool lookup(uint64_t p, uint64_t meta, uint64_t& root, Dependencies& deps) const {
    for (size_t slot=0,limit=range.candidates(p,1);slot<limit;++slot) {
      const auto& image=images[slot];
      const auto before=versions[slot].load();
      if (!before || (before&1) || p<image.first || p>=image.end) continue;
      const auto n=image.count.load();
      for (size_t i=0;i<n;++i) {
        if (image.pairs[i].type!=p || image.pairs[i].meta!=meta) continue;
        const auto expected=image.pairs[i].root.load();
        auto combined=deps;
        bool conflict=false;
        for (size_t j=0;j<capacity;++j) {
          const auto v=j==slot ? before : image.dependencies[j].load();
          if (!v) continue;
          if (combined[j] && combined[j]!=v) { conflict=true; break; }
          combined[j]=v;
        }
        if (conflict || !valid(combined) || versions[slot].load()!=before) break;
        root=expected;
        deps=combined;
        return true;
      }
    }
    return false;
  }
  bool contains(uint64_t p, uint64_t meta) const {
    uint64_t root;
    Dependencies deps{};
    return lookup(p,meta,root,deps);
  }
  void forget(uint64_t p, uint64_t n) {
    for (size_t i=0,used=range.candidates(p,n);i<used;++i)
      mac_abi::ImagePublication::forget(versions[i],images[i].first,images[i].end,p,n);
  }
  // The lone surviving thread cannot finish a different writer's work.
  // Keep the slots and generations referenced by already published classes.
  void after_fork() {
    for (size_t i=0,n=range.size();i<n;++i) if (versions[i].load()&1) versions[i]=0;
  }
  void reset() {
    // Exec has discarded all writers. Avoid copying untouched table pages.
    for (size_t i=0,n=range.size();i<n;++i) if (versions[i].load()) versions[i]=0;
    range.reset();
  }
};
using LoadedClasses=ClassTable<64>;
// The compiler's arm64e relocations for data fields in class_t and class_ro_t.
// Only support static ObjC pairs. Relative method entries are position independent.
// Classic entries have an additional typed relocation to this image's own code.
template<class Read, class Relocate>
unsigned bind_classes(const Section& s, Read read, Relocate relocate, ClassStats& stats,
                      LoadedClasses* loaded=nullptr) {
  stats = {};
  if (!s.has_classes() || s.classes.size > 8192*8 || s.classes.size%8) return 0;
  struct Class { uint64_t isa, parent, cache, bits, ro; };
  struct Descriptor {
    uint32_t flags, start, size, reserved;
    uint64_t layout, name, methods, protocols, ivars, weak, properties;
  };
  static_assert(sizeof(Class)==40 && sizeof(Descriptor)==72);
  const Range text{s.image,s.text_size};
  auto classic = [&](uint64_t list, bool commit) {
    uint32_t header[2];
    if (list%8 || !s.descriptors.contains(list,8) || !read(list,header,8) ||
        header[0]!=24 || !header[1] || header[1]>4096 ||
        !s.descriptors.contains(list,8+24ull*header[1])) return false;
    for (unsigned k=0; k<header[1]; ++k) {
      const auto entry = list+8+24ull*k;
      uint64_t fields[3];
      if (!read(entry,fields,sizeof fields) || !text.contains(fields[0],2) ||
          !text.contains(fields[1],2) || fields[2]%4 || !s.code.contains(fields[2],4))
        return false;
      if (commit && !relocate(entry+16,fields[2],0)) return false;
    }
    return true;
  };
  // Swift 6.0's fixed, non-generic metadata includes an Objective-C prefix.
  // Check its address point and nominal descriptor before considering that
  // prefix. Neither the Swift method table nor its witnesses are modified.
  auto swift_header = [&](uint64_t p) {
    struct Header {
      uint32_t flags, offset, size;
      uint16_t alignment, reserved;
      uint32_t bytes, point;
      uint64_t descriptor, destroyer;
    } h;
    static_assert(sizeof(Header)==40);
    uint32_t kind;
    return s.swift_data.contains(p,sizeof(Class)+sizeof h) &&
           read(p+sizeof(Class),&h,sizeof h) && h.flags==2 && !h.offset &&
           h.size>=16 && h.alignment==7 && !h.reserved && h.point==24 &&
           h.bytes>=h.point+sizeof(Class)+sizeof h && !(h.bytes%8) &&
           p>=h.point && s.swift_data.contains(p-h.point,h.bytes) &&
           !(h.descriptor%4) && s.swift_types.contains(h.descriptor,44) &&
           read(h.descriptor,&kind,4) && (kind & 0x9f)==16;
  };
  unsigned index=0;
  auto load = [&](uint64_t p, bool meta, bool swift, Class& c, Descriptor& d) {
    const auto& area=swift ? s.swift_data : s.definitions;
    auto reject = [&](ClassStats::Reason why) {
      ++stats.layout;
      stats.reject(index,why,swift,meta);
      return false;
    };
    if (p%8 || !area.contains(p,sizeof c) || !read(p,&c,sizeof c))
      return reject(ClassStats::Storage);
    // IRGen selects 1 or 2 by deployment target, including for the same
    // Swift compiler. Neither value is valid on an ObjC-only record.
    const uint64_t tag=c.ro%8;
    if (c.cache != empty_cache || c.bits) return reject(ClassStats::Cache);
    if (swift && !meta ? tag!=1 && tag!=2 : tag!=0) return reject(ClassStats::Tag);
    if (swift && !meta && !swift_header(p)) return reject(ClassStats::SwiftHeader);
    if (!s.descriptors.contains(c.ro-tag,sizeof d) || !read(c.ro-tag,&d,sizeof d))
      return reject(ClassStats::DescriptorRange);
    if ((d.flags & 1) != unsigned(meta) || (swift && (d.flags & 2)))
      return reject(ClassStats::DescriptorFlags);
    if (d.reserved || d.start > d.size) return reject(ClassStats::DescriptorSize);
    if (!text.contains(d.name,2)) return reject(ClassStats::Name);
    if (!d.methods) return true;
    if (s.descriptors.contains(d.methods,8) ? classic(d.methods,false) :
        relative_methods(s,read,d.methods)) return true;
    ++stats.methods;
    return false;
  };
  auto apply = [&](uint64_t p, const Class& c, const Descriptor& d) {
    if (d.methods && s.descriptors.contains(d.methods,8) && !classic(d.methods,true))
      return false;
    return (!d.methods || relocate((c.ro & ~uint64_t(7))+32,d.methods,0xc310)) &&
           relocate(p,c.isa,0x6ae1) && (!c.parent || relocate(p+8,c.parent,0xb5ab)) &&
           relocate(p+32,c.ro,0x61f8);
  };
  // A class can precede its parent in __objc_classlist. Resolve only pairs
  // rooted in a known export. A missing parent or cycle stays unresolved.
  Pairs bound, local_roots;
  LoadedClasses::Dependencies dependencies{};
  auto parent_known = [&](uint64_t p, uint64_t meta) {
    if (p==swift_root) return meta==swift_meta;
    const auto sys = std::lower_bound(std::begin(framework_classes),std::end(framework_classes),p,
        [](const PublicClass& pair, uint64_t type) { return pair.type < type; });
    if (sys!=std::end(framework_classes) && sys->type==p) return sys->meta==meta;
    const auto it = bound.find(p);
    return it!=bound.end() && it->second==meta;
  };
  struct Pending { uint64_t address, parent, meta_parent; unsigned index; };
  std::vector<Pending> pending;
  auto prepare = [&](uint64_t p, bool defer) {
    Class c, meta;
    Descriptor desc, mdesc;
    if (bound.count(p)) { ++stats.duplicate; return true; }
    const bool swift = s.swift_data.contains(p,sizeof c);
    if (!load(p,false,swift,c,desc) || !load(c.isa,true,swift,meta,mdesc)) return true;
    // clang's objc_root_class has a null superclass (no relocation).
    // Its metaclass points to itself and has the class as superclass.
    // All descendants must agree on the root of their verified parent.
    const bool root = (desc.flags & 2) != 0;
    const bool root_mismatch = ((desc.flags ^ mdesc.flags) & 2) ||
        (swift ? c.parent!=swift_root || meta.isa!=swift_meta || meta.parent!=swift_meta ||
                 !(desc.flags & 128) || !(mdesc.flags & 128) :
         root ? c.parent || meta.isa!=c.isa || meta.parent!=p :
                !c.parent || c.parent==swift_root);
    if (root_mismatch || desc.name != mdesc.name ||
        (c.isa < p+sizeof c && p < c.isa+sizeof c) ||
        (meta.ro < (c.ro & ~uint64_t(7))+sizeof desc && (c.ro & ~uint64_t(7)) < meta.ro+sizeof desc)) {
      ++stats.pair;
      stats.reject(index,root_mismatch ? ClassStats::Root :
                   desc.name!=mdesc.name ? ClassStats::DifferentNames : ClassStats::Overlap,
                   swift,false,meta.isa,c.parent,meta.parent);
      return true;
    }
    const bool known=root || parent_known(c.parent,meta.parent);
    uint64_t inherited=ns_meta;
    if (!known && !swift && loaded &&
        !s.data.contains(c.parent,40) && !s.data.contains(meta.parent,40) &&
        loaded->lookup(c.parent,meta.parent,inherited,dependencies)) {
      ++stats.imported;
    } else if (!known) {
      if (defer && s.definitions.contains(c.parent,sizeof c) &&
          s.definitions.contains(meta.parent,sizeof c))
        pending.push_back({p,c.parent,meta.parent,index});
      else {
        ++stats.external;
        stats.reject(index,ClassStats::Parent,swift,false,meta.isa,c.parent,meta.parent);
      }
      return true;
    }
    if (!root && !swift) {
      const auto parent_root=local_roots.find(c.parent);
      const auto expected=parent_root==local_roots.end() ? inherited : parent_root->second;
      if (meta.isa!=expected) {
        ++stats.pair;
        stats.reject(index,ClassStats::Root,false,false,meta.isa,c.parent,meta.parent);
        return true;
      }
    }
    if (!apply(c.isa,meta,mdesc) || !apply(p,c,desc)) { ++stats.failed; return false; }
    if (!swift && meta.isa!=ns_meta) local_roots.emplace(p,meta.isa);
    bound.emplace(p,c.isa);
    return true;
  };
  for (uint64_t i=0; i<s.classes.size; i+=8) {
    index=unsigned(i/8);
    uint64_t p;
    if (!read(s.classes.address+i,&p,8)) { ++stats.unreadable; continue; }
    if (!prepare(p,true)) return bound.size();
  }
  for (unsigned pass=0; !pending.empty() && pass<32; ++pass) {
    size_t left=0;
    for (const auto entry : pending) {
      index=entry.index;
      if (!parent_known(entry.parent,entry.meta_parent)) pending[left++]=entry;
      else if (!prepare(entry.address,false)) return bound.size();
    }
    if (left==pending.size()) break;
    pending.resize(left);
  }
  stats.unresolved = pending.size();
  if (loaded) loaded->remember(s,bound,local_roots,dependencies);
  return bound.size();
}
template<class Read, class Relocate>
unsigned bind_classes(const Section& s, Read read, Relocate relocate) {
  ClassStats stats;
  return bind_classes(s,read,relocate,stats);
}
}  // namespace idroid::mac_cfstring
