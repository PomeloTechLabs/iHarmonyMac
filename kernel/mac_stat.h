// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <new>
#include <sys/mman.h>
#include <sys/stat.h>

namespace idroid::macstat {

// Keep only Darwin metadata. Every hit still requires the current host stat
// and normal path, symlink and volume resolution. Never cache access decisions.
struct Attributes {
  uint32_t uid, gid, mode, flags;
};
struct Slot {
  std::atomic_flag busy = ATOMIC_FLAG_INIT;
  uint64_t generation, dev, ino;
  timespec changed;
  uint32_t mode, default_uid;
  Attributes value;
};
struct Table {
  std::atomic<uint64_t> generation{1};
  std::atomic<uint64_t> stat_generation{1};
  std::atomic<uint64_t> system_generation{1};
  Slot entries[4096];
  struct MissingAttributes {
    std::atomic_flag busy = ATOMIC_FLAG_INIT;
    uint8_t missing;
    uint64_t generation, dev, ino;
    timespec changed;
    off_t size;
    mode_t mode;
  } absent[4096];
  // A type hint for repeated directory listings on the immutable system
  // mount. A type never authorizes an open, lookup, or metadata request.
  // Share a lock and generation across seven full keys. This keeps
  // the 128 KiB budget while tolerating colliding directory runs.
  struct alignas(64) Regular {
    static constexpr unsigned ways = 7;
    std::atomic_flag busy = ATOMIC_FLAG_INIT;
    uint8_t count, next, directories, no_finder;
    uint64_t generation;
    struct Key { uint64_t parent, ino; } keys[ways];
    unsigned find(uint64_t parent, uint64_t ino) const {
      for (unsigned i=0; i<count; ++i)
        if (keys[i].ino==ino && keys[i].parent==parent) return i;
      return count;
    }
  } regular[1024];
  static_assert(sizeof(regular) == 128 * 1024);
};
inline Table* table;

// Called before the first fork. Never wait for another process or thread.
// A killed writer leaves at most one slot unavailable until the next boot.
inline void initialize() {
  if (table) return;
  void* p = mmap(nullptr, sizeof(Table), PROT_READ | PROT_WRITE,
                 MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (p != MAP_FAILED) table = new(p) Table{};
}
// Removing or renaming entries strictly within Data cannot replace
// immutable System children. Drop stat and negative xattr results on
// every volume anyway. All other changes discard listing hints as well.
enum class Change { All, DataNames };
inline void invalidate(Change change = Change::All) {
  if (!table) return;
  table->generation.fetch_add(1, std::memory_order_release);
  if (change == Change::All)
    table->system_generation.fetch_add(1, std::memory_order_release);
  table->stat_generation.fetch_add(1, std::memory_order_release);
}

// Only for Darwin owner, mode and flags writes. These do not change the
// file type, link target or FinderInfo. The negative xattr cache still
// checks the current stat (including mode and ctime) on every lookup.
// General xattr mutations invalidate all generations.
struct StatMutation {
  ~StatMutation() {
    if (table) table->stat_generation.fetch_add(1, std::memory_order_release);
  }
};

// Invalidate even when an xattr changes within the same filesystem clock tick.
struct Mutation {
  ~Mutation() { invalidate(); }
};

// Keep independent negative results for these two xattrs. A miss for
// one says nothing about the other. No attribute data or access errors
// are cached, and no lock is held across a filesystem call.
enum class Attribute : uint8_t { Link = 1, FinderInfo = 2 };

// Restored directories often have stride-two inode runs. After crossing
// a 4K boundary an odd run can evict a whole earlier even run (or vice
// versa). Spread the two parities across half a table before folding.
// This only selects the slot. Every hit still checks the full key.
inline constexpr size_t slot_for(uint64_t ino, uint64_t dev = 0) {
  return (ino ^ ((ino & 1) << 11) ^ (ino >> 12) ^ dev) & 4095;
}

inline constexpr size_t hint_set(uint64_t ino) {
  return (ino ^ (ino >> 10)) & 1023;
}

inline bool system_hint(uint64_t parent, uint64_t ino, bool directory, bool finder) {
  if (!table || !parent || ino <= 2) return false;
  auto& hint = table->regular[hint_set(ino)];
  if (hint.busy.test_and_set(std::memory_order_acquire)) return false;
  const unsigned i = hint.find(parent, ino);
  const unsigned bit = 1u << i;
  const bool hit = i < hint.count && bool(hint.directories & bit) == directory &&
      (!finder || (hint.no_finder & bit)) &&
      hint.generation == table->system_generation.load(std::memory_order_acquire);
  hint.busy.clear(std::memory_order_release);
  return hit;
}

inline bool system_regular(uint64_t parent, uint64_t ino) {
  return system_hint(parent, ino, false, false);
}

inline void remember_system_entry(uint64_t parent, const struct stat& st) {
  const bool dir = S_ISDIR(st.st_mode);
  if (!table || !parent || st.st_ino <= 2 ||
      (!dir && (!S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_nlink != 1))) return;
  // Require a confirmed ENODATA for the link xattr. An access error,
  // hard link or empty placeholder must never populate this shortcut.
  const auto gen = table->generation.load(std::memory_order_acquire);
  const auto listing = table->system_generation.load(std::memory_order_acquire);
  auto& r = table->absent[slot_for(st.st_ino, st.st_dev)];
  if (r.busy.test_and_set(std::memory_order_acquire)) return;
  const bool missing = r.missing & static_cast<uint8_t>(Attribute::FinderInfo);
  const bool plain = (dir ? missing : (r.missing & static_cast<uint8_t>(Attribute::Link))) &&
      r.generation == gen && r.dev == st.st_dev && r.ino == st.st_ino &&
      r.size == st.st_size && r.mode == st.st_mode &&
      r.changed.tv_sec == st.st_ctim.tv_sec && r.changed.tv_nsec == st.st_ctim.tv_nsec;
  r.busy.clear(std::memory_order_release);
  if (!plain) return;
  auto& hint = table->regular[hint_set(st.st_ino)];
  if (hint.busy.test_and_set(std::memory_order_acquire)) return;
  if (gen == table->generation.load(std::memory_order_acquire) &&
      listing == table->system_generation.load(std::memory_order_acquire)) {
    if (hint.generation != listing) {
      hint.count = hint.next = 0;
      hint.generation = listing;
    }
    unsigned i = hint.find(parent, st.st_ino);
    if (i == hint.count) {
      if (i < Table::Regular::ways) ++hint.count;
      else {
        i = hint.next;
        hint.next = (i + 1) % Table::Regular::ways;
      }
      hint.keys[i] = {parent, st.st_ino};
    }
    const unsigned bit = 1u << i;
    hint.directories = (hint.directories & ~bit) | (dir ? bit : 0);
    hint.no_finder = (hint.no_finder & ~bit) | (missing ? bit : 0);
  }
  hint.busy.clear(std::memory_order_release);
}

inline void remember_system_regular(uint64_t parent, const struct stat& st) {
  if (S_ISREG(st.st_mode)) remember_system_entry(parent, st);
}

template<class Probe>
ssize_t query_attribute(const struct stat& st, Attribute key, Probe probe) {
  if (!table || !(S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) return probe();
  const auto bit = static_cast<uint8_t>(key);
  const auto gen = table->generation.load(std::memory_order_acquire);
  auto& record = table->absent[slot_for(st.st_ino, st.st_dev)];
  const auto same = [&] {
    return record.generation == gen && record.dev == st.st_dev && record.ino == st.st_ino &&
           record.size == st.st_size && record.mode == st.st_mode &&
           record.changed.tv_sec == st.st_ctim.tv_sec && record.changed.tv_nsec == st.st_ctim.tv_nsec;
  };
  if (record.busy.test_and_set(std::memory_order_acquire)) return probe();
  const bool known = same() && (record.missing & bit);
  record.busy.clear(std::memory_order_release);
  if (known) return 0;
  const ssize_t result = probe();
  if (result < 0 && errno == ENODATA && !record.busy.test_and_set(std::memory_order_acquire)) {
    record.missing = (same() ? record.missing : 0) | bit;
    record.generation = gen;
    record.dev = st.st_dev;
    record.ino = st.st_ino;
    record.size = st.st_size;
    record.mode = st.st_mode;
    record.changed = st.st_ctim;
    record.busy.clear(std::memory_order_release);
  }
  return result;
}

// Empty files may be virtual symlink placeholders. Always recheck them.
template<class Probe>
ssize_t link_length(const struct stat& st, Probe probe) {
  if (st.st_size <= 0 || !S_ISREG(st.st_mode)) return probe();
  return query_attribute(st, Attribute::Link, probe);
}

template<class Read>
Attributes lookup(const struct stat& st, uint32_t default_uid, Read read) {
  bool valid = true;
  if (!table || !(S_ISREG(st.st_mode) || S_ISDIR(st.st_mode))) return read(valid);
  const auto gen = table->stat_generation.load(std::memory_order_acquire);
  auto& slot = table->entries[slot_for(st.st_ino, st.st_dev)];
  if (slot.busy.test_and_set(std::memory_order_acquire)) return read(valid);
  if (slot.generation == gen && slot.dev == st.st_dev && slot.ino == st.st_ino &&
      slot.changed.tv_sec == st.st_ctim.tv_sec && slot.changed.tv_nsec == st.st_ctim.tv_nsec &&
      slot.mode == st.st_mode && slot.default_uid == default_uid) {
    auto hit = slot.value;
    slot.busy.clear(std::memory_order_release);
    return hit;
  }
  slot.busy.clear(std::memory_order_release);
  auto value = read(valid);
  if (valid && !slot.busy.test_and_set(std::memory_order_acquire)) {
    slot.generation = gen;
    slot.dev = st.st_dev;
    slot.ino = st.st_ino;
    slot.changed = st.st_ctim;
    slot.mode = st.st_mode;
    slot.default_uid = default_uid;
    slot.value = value;
    slot.busy.clear(std::memory_order_release);
  }
  return value;
}
}  // namespace idroid::macstat

namespace idroid::darwin {
uint32_t apply_stat_attributes(struct ::stat& st, const char* host_path, bool follow);
}
