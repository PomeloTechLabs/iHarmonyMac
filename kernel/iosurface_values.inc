// SPDX-License-Identifier: GPL-3.0-or-later
// OSSerializeBinary attachment codec and field masks adapted from tiann/iDroid
// kernel/iosurface.cpp at bd5541f4. Included inside iosurface's anonymous namespace.
// Values are self-contained even when the source references another dictionary item.

constexpr size_t kMaxKvStoreBytes = 4u << 20;

// Full OSSerializeBinary value tree so object references (type 12) can be resolved
// against the original stream before serializing standalone per-key attachment blobs.
struct OssVal {
  uint32_t type = 0;   // 1=dict, 2=array, 3=set, 4=number, 8=symbol, 9=string, 10=data, 11=bool
  uint32_t meta = 0;   // number bit-width or bool value
  size_t footprint = 0;
  int height = 0;
  uint64_t num = 0;
  std::vector<uint8_t> bytes;
  std::vector<OssVal> items;  // for dict: alternating key, val
};

// Bound both the expanded tree and the copies retained for later references.
// The in-memory representation includes vector headers as well as the wire data.
struct OssDecode {
  std::vector<OssVal> objects;
  size_t remaining = 4 * kMaxKvStoreBytes;

  bool reserve(size_t bytes) {
    if (bytes > remaining) return false;
    remaining -= bytes;
    return true;
  }
};

bool oss_decode_one(const uint8_t* buf, size_t len, size_t& off, int depth,
                    OssDecode& state, OssVal& out, bool* end_out) {
  if (depth > 16 || off > len || len - off < 4) return false;
  uint32_t hdr = 0;
  memcpy(&hdr, buf + off, 4);
  off += 4;
  *end_out = (hdr & 0x80000000u) != 0;
  uint32_t type = (hdr >> 24) & 0x7fu;
  uint32_t count = hdr & 0x00ffffffu;
  if (type == 12) {  // kOSSerializeObject: reference to earlier object
    if (count >= state.objects.size()) return false;
    const auto& prior = state.objects[count];
    // Ancestors have a slot, but no completed value yet.
    if (!prior.type || depth + prior.height > 16 || !state.reserve(prior.footprint)) return false;
    out = prior;
    return true;
  }
  if (!state.reserve(sizeof(OssVal))) return false;
  const size_t my_idx = state.objects.size();
  state.objects.emplace_back();
  out = OssVal{};
  out.type = type;
  switch (type) {
    case 1: {  // Dictionary: key-value pairs terminated by kOSSerializeEndCollection
      bool done = (count == 0);
      while (!done) {
        if (out.items.size() >= 4096) return false;
        OssVal k, v;
        bool ke = false;
        if (!oss_decode_one(buf, len, off, depth + 1, state, k, &ke)) return false;
        if (!oss_decode_one(buf, len, off, depth + 1, state, v, &done)) return false;
        out.items.push_back(std::move(k));
        out.items.push_back(std::move(v));
      }
      break;
    }
    case 2: case 3: {  // Array / Set: items terminated by kOSSerializeEndCollection
      bool done = (count == 0);
      while (!done) {
        if (out.items.size() >= 4096) return false;
        OssVal elem;
        if (!oss_decode_one(buf, len, off, depth + 1, state, elem, &done)) return false;
        out.items.push_back(std::move(elem));
      }
      break;
    }
    case 4:  // Number: 64-bit value (8 bytes)
      if (len - off < 8) return false;
      out.meta = count;
      memcpy(&out.num, buf + off, 8);
      off += 8;
      break;
    case 8: case 9: case 10: {  // Symbol / String / Data: count bytes padded to 4
      size_t padded = (static_cast<size_t>(count) + 3u) & ~3ull;
      if (padded > len - off || !state.reserve(count)) return false;
      out.bytes.assign(buf + off, buf + off + count);
      off += padded;
      break;
    }
    case 11:  // Boolean
      out.meta = count;
      break;
    default:
      return false;
  }
  out.footprint = sizeof(OssVal) + out.bytes.size();
  for (const auto& item : out.items) {
    out.footprint += item.footprint;
    out.height = std::max(out.height, item.height + 1);
  }
  if (!state.reserve(out.footprint)) return false;
  state.objects[my_idx] = out;
  return true;
}

void oss_emit_one(const OssVal& v, bool last, std::vector<uint8_t>& out) {
  auto push_u32 = [&](uint32_t w) {
    uint8_t b[4];
    memcpy(b, &w, 4);
    out.insert(out.end(), b, b + 4);
  };
  uint32_t end_bit = last ? 0x80000000u : 0u;
  switch (v.type) {
    case 1: {
      uint32_t pairs = static_cast<uint32_t>(v.items.size() / 2);
      push_u32(end_bit | (1u << 24) | pairs);
      for (size_t i = 0; i + 1 < v.items.size(); i += 2) {
        oss_emit_one(v.items[i], false, out);
        oss_emit_one(v.items[i + 1], i + 2 >= v.items.size(), out);
      }
      break;
    }
    case 2: case 3: {
      push_u32(end_bit | (v.type << 24) | static_cast<uint32_t>(v.items.size()));
      for (size_t i = 0; i < v.items.size(); ++i) {
        oss_emit_one(v.items[i], i + 1 == v.items.size(), out);
      }
      break;
    }
    case 4: {
      push_u32(end_bit | (4u << 24) | (v.meta & 0x00ffffffu));
      uint8_t b[8];
      memcpy(b, &v.num, 8);
      out.insert(out.end(), b, b + 8);
      break;
    }
    case 8: case 9: case 10: {
      push_u32(end_bit | (v.type << 24) | static_cast<uint32_t>(v.bytes.size() & 0x00ffffffu));
      out.insert(out.end(), v.bytes.begin(), v.bytes.end());
      while (out.size() & 3u) out.push_back(0);
      break;
    }
    case 11:
      push_u32(end_bit | (11u << 24) | (v.meta & 0x00ffffffu));
      break;
    default:
      break;
  }
}

std::vector<uint8_t> oss_serialize_standalone(const OssVal& v) {
  std::vector<uint8_t> blob;
  uint32_t magic = 0x000000d3u;
  blob.resize(4);
  memcpy(blob.data(), &magic, 4);
  oss_emit_one(v, true, blob);
  return blob;
}

bool oss_as_key(const OssVal& v, std::string& out) {
  if (v.type != 8 && v.type != 9) return false;
  size_t actual = v.bytes.size();
  while (actual > 0 && v.bytes[actual - 1] == 0) --actual;
  if (!actual || memchr(v.bytes.data(), 0, actual)) return false;
  out.assign(reinterpret_cast<const char*>(v.bytes.data()), actual);
  return true;
}

struct KvEntry {
  std::string key;
  std::vector<uint8_t> val;
};

// Parse IOSurface set_value payload starting after the 12-byte IOSurfaceValueArgs header.
// Handles both single-key OSArray [value, key] (IOSurfaceSetValue) and bulk OSDictionary
// {key: value, ...} (IOSurfaceSetValues) in OSSerializeBinary format, resolving any
// internal object references so each stored value blob is self-contained.
bool oss_parse_set_value(const uint8_t* buf, size_t len, std::vector<KvEntry>& updates) {
  updates.clear();
  if (len < 12 || len > kMaxKvStoreBytes) return false;
  uint32_t magic = 0;
  memcpy(&magic, buf, 4);
  if (magic != 0x000000d3u && magic != 0x000000d4u) return false;
  size_t off = 4;
  OssDecode state;
  OssVal root;
  bool root_end = false;
  if (!oss_decode_one(buf, len, off, 0, state, root, &root_end)) return false;
  if (root.type == 2 && root.items.size() == 2) {  // [value, key]
    std::string key;
    if (!oss_as_key(root.items[1], key)) return false;
    updates.push_back({std::move(key), oss_serialize_standalone(root.items[0])});
    return true;
  }
  const OssVal* dict = nullptr;
  if (root.type == 1) {
    dict = &root;
  } else if (root.type == 2 && root.items.size() == 1 && root.items[0].type == 1) {
    dict = &root.items[0];
  }
  if (dict && !dict->items.empty() && dict->items.size() <= 4096) {  // {key: value, ...}
    for (size_t i = 0; i + 1 < dict->items.size(); i += 2) {
      std::string key;
      if (!oss_as_key(dict->items[i], key)) return false;
      updates.push_back({std::move(key), oss_serialize_standalone(dict->items[i + 1])});
    }
    return !updates.empty();
  }
  return false;
}

// Serialize all surface attachments as an OSSerializeBinary OSDictionary.
void oss_build_dict(const std::vector<KvEntry>& entries, std::vector<uint8_t>& out) {
  out.clear();
  auto push_u32 = [&](uint32_t w) {
    uint8_t b[4];
    memcpy(b, &w, 4);
    out.insert(out.end(), b, b + 4);
  };
  std::vector<const KvEntry*> valid;
  valid.reserve(entries.size());
  for (const auto& e : entries) {
    if (e.val.size() >= 8) valid.push_back(&e);
  }
  push_u32(0x000000d3u);  // kOSSerializeBinarySignature
  push_u32(0x80000000u | (1u << 24) | static_cast<uint32_t>(valid.size()));
  for (size_t i = 0; i < valid.size(); ++i) {
    const auto& e = *valid[i];
    const uint32_t klen1 = static_cast<uint32_t>(e.key.size() + 1);
    push_u32((8u << 24) | klen1);  // kOSSerializeSymbol (NUL-terminated)
    out.insert(out.end(), e.key.begin(), e.key.end());
    out.push_back(0);
    while (out.size() & 3u) out.push_back(0);
    uint32_t vroot = 0;
    memcpy(&vroot, e.val.data() + 4, 4);
    if (i + 1 == valid.size()) vroot |= 0x80000000u;
    else vroot &= ~0x80000000u;
    push_u32(vroot);
    out.insert(out.end(), e.val.begin() + 8, e.val.end());
  }
}

// Which bytes each bit of a change stands for, as IOSurface.framework compares them to make the
// mask it sends (the fields have no public names; 0x4000, the byte at 100, is whether the colour
// is not multiplied by its alpha).
void set_bulk_attachments(uint8_t* at, const uint8_t* from, uint64_t have, uint64_t changed) {
  static constexpr struct { uint8_t offset, size; } kFields[] = {
      {0, 32},  {32, 16}, {48, 8},  {56, 1},  {57, 1},  {58, 1},  {59, 1},   {60, 1},
      {61, 1},  {62, 1},  {63, 1},  {64, 24}, {88, 4},  {92, 8},  {100, 1},  {104, 8},
      {112, 4}, {101, 1}, {102, 1}, {116, 12}, {128, 2}, {130, 2}};
  for (size_t bit = 0; bit < sizeof kFields / sizeof kFields[0]; ++bit) {
    const auto& f = kFields[bit];
    if (!(changed >> bit & 1) || f.offset + uint64_t{f.size} > have) continue;
    if (from) memcpy(at + f.offset, from + f.offset, f.size);
    else memset(at + f.offset, 0, f.size);
  }
}
