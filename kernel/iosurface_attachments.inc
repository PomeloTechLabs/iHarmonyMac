// SPDX-License-Identifier: GPL-3.0-or-later
// Included after drop_global and word, inside iosurface's anonymous namespace.
// Mirrors the IOSurfaceRoot ABI in tiann/iDroid bd5541f4. Keep only immutable
// payloads in HSM's process-shared arena. No paths, file I/O or guest pointers
// in the shared table, and no metadata allocation for a bulk-only video frame.
#include "iosurface_values.inc"

constexpr uint64_t kStAttachSeed = 0x20, kStAttachSize = 0x28, kStBulk = 0x34;
constexpr size_t kBulkAttachments = 0x84;
static_assert(kStBulk + kBulkAttachments <= kState2);
constexpr size_t kSessionValues = 32u << 20;
constexpr size_t kMaxKeys = 2048;

shm::Lock& value_lock(uint32_t id) {
  return g->values[id % std::size(g->values)];
}

// Pins are task-owned (so ClientExit also collects an interrupted operation).
// Local::pins protects the mapping, but is neither releasable by trap 5 nor
// inherited by fork. Acquire local -> table, release both before taking a
// value stripe. A port-only caller may map just the state for methods 9-11.
struct StatePin {
  Surface* slot = nullptr;
  Local view{};
  void* temporary = nullptr;
  int32_t error = kIOReturnNotFound;

  explicit StatePin(uint32_t id, bool require_local = false) {
    {
      std::lock_guard<std::mutex> lock(g_local_lock);
      Local* mapped = nullptr;
      for (auto& l : g_local)
        if (l.id == id && l.refs > 0) { mapped = &l; break; }
      if (require_local && !mapped) return;
      shm::Hold h(g->lock);
      Surface* s = find(id);
      if (!s) return;
      error = kIOReturnNoMemory;
      if (!add_client(*s, ipc::current_task())) return;
      slot = s;
      if (mapped) {
        ++mapped->pins;
        view = *mapped;
        error = 0;
        return;
      }
    }
    temporary = map_state_page(*slot);
    if (!temporary) return;
    view.addr = reinterpret_cast<uint64_t>(temporary);
    error = 0;
  }

  ~StatePin() {
    if (!slot) return;
    const uint32_t id = slot->id;
    if (temporary) munmap(temporary, kStatePage);
    else if (view.addr) detach(id, true);
    drop_global(id);
  }
  StatePin(const StatePin&) = delete;
  StatePin& operator=(const StatePin&) = delete;
};

// Readers and writers hold the same stripe for this surface. Length-prefixed
// independent blobs avoid re-expanding a whole dictionary of object references
// on every update. Stored lengths are kernel-owned, never read from the state page.
bool read_values(const Surface& s, std::vector<KvEntry>& entries) {
  size_t pos = 0;
  while (pos < s.value_size) {
    if (s.value_size - pos < 8 || entries.size() >= kMaxKeys) return false;
    uint32_t lengths[2];
    memcpy(lengths, s.value_data + pos, 8);
    pos += 8;
    auto [key, value] = lengths;
    if (!key || value < 8 || key > s.value_size - pos || value > s.value_size - pos - key) return false;
    KvEntry e;
    e.key.assign(reinterpret_cast<const char*>(s.value_data + pos), key);
    pos += key;
    e.val.assign(s.value_data + pos, s.value_data + pos + value);
    pos += value;
    entries.push_back(std::move(e));
  }
  return true;
}

bool commit_values(Surface& s, const std::vector<KvEntry>& entries, uint32_t& dict_size) {
  if (entries.size() > kMaxKeys) return false;
  size_t bytes = 0;
  dict_size = entries.empty() ? 0 : 8;
  for (const auto& e : entries) {
    const size_t n = 8 + e.key.size() + e.val.size();
    if (n > kMaxKvStoreBytes - bytes) return false;
    bytes += n;
    dict_size += static_cast<uint32_t>(align(e.key.size() + 1, 4) + e.val.size());
  }
  std::vector<uint8_t> data;
  data.reserve(bytes);
  for (const auto& e : entries) {
    const uint32_t lengths[] = {static_cast<uint32_t>(e.key.size()), static_cast<uint32_t>(e.val.size())};
    const auto* p = reinterpret_cast<const uint8_t*>(lengths);
    data.insert(data.end(), p, p + 8);
    data.insert(data.end(), e.key.begin(), e.key.end());
    data.insert(data.end(), e.val.begin(), e.val.end());
  }
  if (bytes == s.value_size && (!bytes || !memcmp(s.value_data, data.data(), bytes))) return true;
  // The arena reuses large blocks by exact size. Avoid fragmenting the arena
  // with a different block size for every large attachment update.
  if (bytes >= (1u << 19)) data.resize(bytes <= (1u << 20) ? 1u << 20 :
                                         bytes <= (2u << 20) ? 2u << 20 : 4u << 20);
  uint8_t* next = bytes ? shm::copy_payload(data.data(), data.size()) : nullptr;
  uint8_t* release = next;
  bool ok = false;
  {
    shm::Hold h(g->lock);
    const size_t other = g->value_bytes - s.value_size;
    if (bytes <= kSessionValues - other) {
      g->value_bytes = other + bytes;
      release = std::exchange(s.value_data, next);
      s.value_size = static_cast<uint32_t>(bytes);
      ok = true;
    }
  }
  shm::free(release);
  return ok;
}

int32_t attachment_values(uint32_t selector, const std::string& args, std::vector<uint8_t>& result) {
  if (args.size() < 13 || args.size() - 12 > kMaxKvStoreBytes) return kIOReturnBadArgument;
  uint32_t id;
  memcpy(&id, args.data(), 4);
  const char* body = args.data() + 12;
  const size_t n = args.size() - 12;
  std::vector<KvEntry> updates;
  std::string key;
  if (selector == 9) {
    if (!oss_parse_set_value(reinterpret_cast<const uint8_t*>(body), n, updates)) return kIOReturnBadArgument;
  } else {
    key.assign(body, strnlen(body, n));
  }
  StatePin pin(id);
  if (pin.error) return pin.error;
  shm::Hold lock(value_lock(id));
  std::vector<KvEntry> entries;
  if ((selector != 11 || !key.empty()) && !read_values(*pin.slot, entries)) return kIOReturnNoMemory;
  auto* generation = word(pin.view, kStAttachSeed);
  const uint32_t previous = generation->load();
  if (selector == 10) {
    std::vector<uint8_t> payload;
    if (key.empty()) oss_build_dict(entries, payload);
    else for (auto& e : entries) if (key == e.key) { payload = std::move(e.val); break; }
    result.clear();
    if (payload.empty()) return 0;
    const uint32_t seed = previous ? previous : 3;
    const uint32_t hdr[] = {seed, seed, 0};
    result.resize(12 + payload.size());
    memcpy(result.data(), hdr, 12);
    memcpy(result.data() + 12, payload.data(), payload.size());
    return 0;
  }
  if (selector == 9) {
    for (auto& u : updates) {
      auto it = std::find_if(entries.begin(), entries.end(), [&](const KvEntry& e) { return e.key == u.key; });
      if (it != entries.end()) it->val = std::move(u.val);
      else entries.push_back(std::move(u));
    }
  } else if (!key.empty()) {
    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                 [&](const KvEntry& e) { return e.key == key; }), entries.end());
  }
  uint32_t size;
  if (!commit_values(*pin.slot, entries, size)) return kIOReturnNoMemory;
  const uint32_t seed = (previous | 1u) + 2u;
  word(pin.view, kStAttachSize)->store(size);
  generation->store(seed);
  result.resize(4);
  memcpy(result.data(), &seed, 4);
  return 0;
}

// The caller must still own a live mapping. Keep it mapped through the
// masked update, include the empty dictionary required by QuartzCore.
int32_t change_bulk_attachments(uint32_t id, const uint8_t* from, uint64_t have, uint64_t changed) {
  if (have > kBulkAttachments) return kIOReturnBadArgument;
  StatePin pin(id, true);
  if (pin.error) return pin.error;
  const auto& l = pin.view;
  shm::Hold lock(value_lock(id));
  set_bulk_attachments(reinterpret_cast<uint8_t*>(l.addr + kStBulk), from, have, changed);
  if (from && changed && have == kBulkAttachments && !word(l, kStAttachSize)->load()) {
    word(l, kStAttachSize)->store(8);
    if (!word(l, kStAttachSeed)->load()) word(l, kStAttachSeed)->store(3);
  }
  return 0;
}
