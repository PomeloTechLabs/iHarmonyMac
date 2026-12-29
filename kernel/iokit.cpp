// SPDX-License-Identifier: GPL-3.0-or-later

#include "setup_disk.h"
#include "desktop_profile.h"
#include "mac_hardware.h"
#include "mac_battery.h"
#include "mac_link.h"
#include "mac_wifi.h"
#include "mac_drag.h"
#include "mac_video.h"
#include "iokit.h"
#include "trap.h"

#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <ctime>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "acm.h"
#include "acm_password.h"
#include "aks.h"
#include "gpu.h"
#include "hostlink.h"
#include "host_memory.h"
#include "iosurface.h"
#include "ipc.h"
#include "loader.h"
#include "log.h"
#include "path.h"
#include "proc.h"
#include "shm.h"
#include "signals.h"
#include "vm.h"
#include "commpage.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::iokit {
namespace {

// Whether this process has met `key` before: for a diagnostic that says the same thing each
// time it is asked. (No lock: a fork may come at any moment. With no room left: no.)
bool said_before(uint64_t key) {
  static std::atomic<uint64_t> seen[512];
  key |= 1;
  for (uint32_t k = 0; k < 8; ++k) {
    std::atomic<uint64_t>& slot = seen[(key + k) % 512];
    uint64_t have = slot.load(std::memory_order_relaxed);
    if (have == key) return true;
    if (!have && slot.compare_exchange_strong(have, key)) return false;
    if (have == key) return true;
  }
  return false;
}

using mig::Kobj;
using mig::ReplySpec;
using mig::Request;

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xe00002c2);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xe00002c7);
constexpr int32_t kIOReturnNotFound = static_cast<int32_t>(0xe00002f0);
constexpr int32_t kIOReturnNoDevice = static_cast<int32_t>(0xe00002c0);
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xe00002bd);
constexpr int32_t kIOReturnNoResources = static_cast<int32_t>(0xe00002be);
constexpr int32_t kIOReturnNoSpace = static_cast<int32_t>(0xe00002db);

// Shared ACM contexts for non-macOS profiles (allocated in shm by iokit::init()).
struct AcmState {
  shm::Lock lock;
  acm::SharedContexts contexts;
};
AcmState* g_acm = nullptr;

// Per-process macOS ACM credential contexts (cleared on fork child and exec).
struct MacCredentials {
  std::mutex lock;
  acm::Contexts contexts;
};
MacCredentials& mac_credentials() {
  static MacCredentials credentials;
  return credentials;
}

std::vector<uint8_t> read_guest_file(const std::string& guest) {
  std::vector<uint8_t> data;
  char host[path::kMax];
  if (path::resolve(guest.c_str(), true, host)) return data;
  const int fd = ::open(host, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return data;
  constexpr size_t kLimit = 1u << 20;
  uint8_t part[4096];
  ssize_t n;
  while (data.size() < kLimit && (n = ::read(fd, part, sizeof part)) > 0) {
    const size_t take = std::min<size_t>(static_cast<size_t>(n), kLimit - data.size());
    data.insert(data.end(), part, part + take);
  }
  ::close(fd);
  return data;
}

// Verifies whether `password` matches any local administrator in macOS dslocal.
bool mac_admin_password(const std::string& password) {
  static const std::string kNode = "/private/var/db/dslocal/nodes/Default/";
  for (const std::string& user : acm::group_users(read_guest_file(kNode + "groups/admin.plist"))) {
    if (user.empty() || user[0] == '.' || user.find('/') != std::string::npos ||
        user.find('\0') != std::string::npos)
      continue;
    if (acm::record_matches(read_guest_file(kNode + "users/" + user + ".plist"), password))
      return true;
  }
  return false;
}

// IOSurfaceCopyAllValues may switch to out-of-line results mid-session.
// A missing key is a zero-length result, not a caller-sized block of zeros.
// A partial serialized dictionary cannot be decoded by the framework.
int32_t surface_output(uint32_t selector, std::vector<uint8_t>& so, uint64_t addr, uint64_t capacity,
                       uint64_t& written, std::vector<uint8_t>& bytes, uint32_t& count) {
  if (capacity) {
    if (so.size() > capacity) return kIOReturnNoSpace;
    if (!so.empty() && (!vm::range_in_guest(addr, so.size()) ||
        copy_local(reinterpret_cast<void*>(addr), so.data(), so.size()) != static_cast<ssize_t>(so.size())))
      return kIOReturnBadArgument;
    written = so.size();
    count = 0;
  } else {
    if (selector == 10 && so.size() > count) return kIOReturnNoSpace;
    if (so.size() > count) so.resize(count);
    if (!so.empty() || selector == 0 || selector == 4 || selector == 10 || selector == 13 || selector == 34) {
      bytes = std::move(so);
      count = static_cast<uint32_t>(bytes.size());
    }
  }
  return 0;
}

// The built-in panel the framebuffer service reports (iPhone14,7).
constexpr uint32_t kPanelWidth = 1170, kPanelHeight = 2532, kPanelPpi = 460;
constexpr uint32_t kMacPanelWidth = 1920, kMacPanelHeight = 1280, kMacPanelPpi = 160;
bool g_panel_on = true;  // as iBoot leaves it, showing the logo

// ---- values (OSObject trees) ---------------------------------------------------------------

struct Value {
  enum T : uint8_t { kNone, kDict, kArray, kSet, kNumber, kString, kData, kBool } t = kNone;
  uint64_t num = 0;
  uint32_t bits = 64;
  bool b = false;
  std::string s;  // string or data bytes
  std::vector<std::pair<std::string, Value>> dict;
  std::vector<Value> arr;

  const Value* get(const char* key) const {
    for (const auto& kv : dict)
      if (kv.first == key) return &kv.second;
    return nullptr;
  }
};

bool equal(const Value& a, const Value& b) {
  if (a.t != b.t) {
    // a string matches data holding the same bytes (device tree properties are data)
    auto bytes = [](const Value& v, std::string* out) {
      if (v.t == Value::kString) { *out = v.s; return true; }
      if (v.t == Value::kData) {
        *out = v.s;
        while (!out->empty() && out->back() == 0) out->pop_back();
        return true;
      }
      return false;
    };
    std::string x, y;
    return bytes(a, &x) && bytes(b, &y) && x == y;
  }
  switch (a.t) {
    case Value::kNumber: return a.num == b.num;
    case Value::kBool: return a.b == b.b;
    case Value::kString: case Value::kData: return a.s == b.s;
    case Value::kArray: case Value::kSet:
      if (a.arr.size() != b.arr.size()) return false;
      for (size_t i = 0; i < a.arr.size(); ++i)
        if (!equal(a.arr[i], b.arr[i])) return false;
      return true;
    case Value::kDict:
      if (a.dict.size() != b.dict.size()) return false;
      for (const auto& kv : a.dict) {
        const Value* o = b.get(kv.first.c_str());
        if (!o || !equal(kv.second, *o)) return false;
      }
      return true;
    default: return true;
  }
}

// OSSerializeBinary.
class BinParser {
 public:
  BinParser(const uint8_t* p, size_t n) : p_(p), n_(n) {}
  bool parse(Value* out) {
    if (n_ < 4 || (p_[0] != 0xd3 && p_[0] != 0xd4)) return false;
    pos_ = 4;
    bool end;
    return one(out, &end);
  }

 private:
  bool word(uint32_t* w) {
    if (pos_ + 4 > n_) return false;
    memcpy(w, p_ + pos_, 4);
    pos_ += 4;
    return true;
  }
  bool one(Value* v, bool* end) {
    uint32_t key;
    if (!word(&key)) return false;
    uint32_t type = key & 0x7F000000u, len = key & 0x00FFFFFFu;
    *end = key & 0x80000000u;
    size_t padded = (len + 3) & ~3u;
    size_t my_index = objs_.size();
    objs_.emplace_back();
    switch (type) {
      case 0x01000000: case 0x02000000: case 0x03000000: {
        v->t = type == 0x01000000 ? Value::kDict : type == 0x02000000 ? Value::kArray : Value::kSet;
        bool e = len == 0;
        while (!e) {
          if (v->t == Value::kDict) {
            Value k;
            bool ke;
            if (!one(&k, &ke)) return false;
            Value val;
            if (!one(&val, &e)) return false;
            std::string ks = k.s;
            if (k.t == Value::kString && !ks.empty() && ks.back() == 0) ks.pop_back();
            v->dict.emplace_back(ks, std::move(val));
          } else {
            Value val;
            if (!one(&val, &e)) return false;
            v->arr.push_back(std::move(val));
          }
        }
        break;
      }
      case 0x04000000:  // number: len = bits, 8 bytes follow
        if (pos_ + 8 > n_) return false;
        v->t = Value::kNumber;
        v->bits = len;
        memcpy(&v->num, p_ + pos_, 8);
        pos_ += 8;
        break;
      case 0x08000000:  // symbol (length includes the NUL)
        if (pos_ + padded > n_) return false;
        v->t = Value::kString;
        v->s.assign(reinterpret_cast<const char*>(p_ + pos_), len ? len - 1 : 0);
        pos_ += padded;
        break;
      case 0x09000000:  // string
      case 0x0A000000:  // data
        if (pos_ + padded > n_) return false;
        v->t = type == 0x09000000 ? Value::kString : Value::kData;
        v->s.assign(reinterpret_cast<const char*>(p_ + pos_), len);
        pos_ += padded;
        break;
      case 0x0B000000:
        v->t = Value::kBool;
        v->b = len != 0;
        break;
      case 0x0C000000:  // reference to an earlier object
        if (len >= my_index) return false;
        *v = objs_[len];
        objs_.pop_back();
        return true;
      default:
        return false;
    }
    objs_[my_index] = *v;
    return true;
  }
  const uint8_t* p_;
  size_t n_, pos_ = 0;
  std::vector<Value> objs_;
};

void ser(std::vector<uint8_t>& o, const Value& v, bool last) {
  auto word = [&](uint32_t w) { o.insert(o.end(), reinterpret_cast<uint8_t*>(&w), reinterpret_cast<uint8_t*>(&w) + 4); };
  auto bytes = [&](const void* p, size_t n) {
    o.insert(o.end(), static_cast<const uint8_t*>(p), static_cast<const uint8_t*>(p) + n);
    while (o.size() & 3) o.push_back(0);
  };
  uint32_t e = last ? 0x80000000u : 0;
  switch (v.t) {
    case Value::kDict: {
      word(0x01000000u | e | static_cast<uint32_t>(v.dict.size()));
      for (size_t i = 0; i < v.dict.size(); ++i) {
        word(0x08000000u | static_cast<uint32_t>(v.dict[i].first.size() + 1));
        bytes(v.dict[i].first.c_str(), v.dict[i].first.size() + 1);
        ser(o, v.dict[i].second, i + 1 == v.dict.size());
      }
      break;
    }
    case Value::kArray: case Value::kSet:
      word((v.t == Value::kArray ? 0x02000000u : 0x03000000u) | e | static_cast<uint32_t>(v.arr.size()));
      for (size_t i = 0; i < v.arr.size(); ++i) ser(o, v.arr[i], i + 1 == v.arr.size());
      break;
    case Value::kNumber:
      word(0x04000000u | e | v.bits);
      bytes(&v.num, 8);
      break;
    case Value::kString:
      word(0x09000000u | e | static_cast<uint32_t>(v.s.size()));
      bytes(v.s.data(), v.s.size());
      break;
    case Value::kData:
      word(0x0A000000u | e | static_cast<uint32_t>(v.s.size()));
      bytes(v.s.data(), v.s.size());
      break;
    case Value::kBool:
      word(0x0B000000u | e | (v.b ? 1 : 0));
      break;
    default:
      word(0x0A000000u | e);
      break;
  }
}

std::vector<uint8_t> serialize(const Value& v) {
  std::vector<uint8_t> o = {0xd3, 0, 0, 0};
  ser(o, v, true);
  return o;
}

// IOKit's XML (OSSerialize): no plist wrapper.
void xml(std::string& o, const Value& v) {
  auto esc = [&](const std::string& s) {
    for (char ch : s) {
      if (ch == '<') o += "&lt;";
      else if (ch == '>') o += "&gt;";
      else if (ch == '&') o += "&amp;";
      else o += ch;
    }
  };
  static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  switch (v.t) {
    case Value::kDict:
      o += "<dict>";
      for (const auto& kv : v.dict) {
        o += "<key>";
        esc(kv.first);
        o += "</key>";
        xml(o, kv.second);
      }
      o += "</dict>";
      break;
    case Value::kArray: case Value::kSet:
      o += v.t == Value::kArray ? "<array>" : "<set>";
      for (const auto& x : v.arr) xml(o, x);
      o += v.t == Value::kArray ? "</array>" : "</set>";
      break;
    case Value::kNumber: {
      char b[64];
      snprintf(b, sizeof b, "<integer size=\"%u\">0x%llx</integer>", v.bits, (unsigned long long)v.num);
      o += b;
      break;
    }
    case Value::kString: o += "<string>"; esc(v.s); o += "</string>"; break;
    case Value::kBool: o += v.b ? "<true/>" : "<false/>"; break;
    case Value::kData: {
      o += "<data>";
      const auto* d = reinterpret_cast<const uint8_t*>(v.s.data());
      size_t n = v.s.size();
      for (size_t i = 0; i < n; i += 3) {
        uint32_t x = d[i] << 16 | (i + 1 < n ? d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
        o += kB64[(x >> 18) & 63];
        o += kB64[(x >> 12) & 63];
        o += i + 1 < n ? kB64[(x >> 6) & 63] : '=';
        o += i + 2 < n ? kB64[x & 63] : '=';
      }
      o += "</data>";
      break;
    }
    default: break;
  }
}

// A small XML reader for matching dictionaries.
class XmlParser {
 public:
  explicit XmlParser(const std::string& s) : s_(s) {}
  bool parse(Value* v) { skip(); return value(v); }

 private:
  void skip() { while (p_ < s_.size() && (s_[p_] == ' ' || s_[p_] == '\n' || s_[p_] == '\t' || s_[p_] == '\r')) ++p_; }
  bool tag(std::string* name, bool* close, bool* empty) {
    skip();
    if (p_ >= s_.size() || s_[p_] != '<') return false;
    size_t e = s_.find('>', p_);
    if (e == std::string::npos) return false;
    std::string t = s_.substr(p_ + 1, e - p_ - 1);
    p_ = e + 1;
    *close = !t.empty() && t[0] == '/';
    *empty = !t.empty() && t.back() == '/';
    if (*close) t = t.substr(1);
    if (*empty) t.pop_back();
    size_t sp = t.find_first_of(" \t");
    *name = sp == std::string::npos ? t : t.substr(0, sp);
    return true;
  }
  std::string text() {
    size_t e = s_.find('<', p_);
    std::string t = s_.substr(p_, e - p_);
    p_ = e;
    std::string r;
    for (size_t i = 0; i < t.size(); ++i) {
      if (t[i] == '&') {
        if (!t.compare(i, 4, "&lt;")) { r += '<'; i += 3; continue; }
        if (!t.compare(i, 4, "&gt;")) { r += '>'; i += 3; continue; }
        if (!t.compare(i, 5, "&amp;")) { r += '&'; i += 4; continue; }
      }
      r += t[i];
    }
    return r;
  }
  bool value(Value* v) {
    std::string name;
    bool close, empty;
    if (!tag(&name, &close, &empty) || close) return false;
    if (name == "true" || name == "false") { v->t = Value::kBool; v->b = name == "true"; return true; }
    if (name == "dict" || name == "array" || name == "set") {
      v->t = name == "dict" ? Value::kDict : name == "array" ? Value::kArray : Value::kSet;
      if (empty) return true;
      while (true) {
        size_t save = p_;
        std::string n2;
        bool c2, e2;
        if (!tag(&n2, &c2, &e2)) return false;
        if (c2) return true;
        if (v->t == Value::kDict) {
          if (n2 != "key") return false;
          std::string k = text();
          tag(&n2, &c2, &e2);
          Value val;
          if (!value(&val)) return false;
          v->dict.emplace_back(k, std::move(val));
        } else {
          p_ = save;
          Value val;
          if (!value(&val)) return false;
          v->arr.push_back(std::move(val));
        }
      }
    }
    std::string t = empty ? std::string() : text();
    if (!empty) { std::string n2; bool c2, e2; tag(&n2, &c2, &e2); }
    if (name == "string") { v->t = Value::kString; v->s = t; return true; }
    if (name == "integer") { v->t = Value::kNumber; v->num = strtoull(t.c_str(), nullptr, 0); return true; }
    if (name == "data") {
      v->t = Value::kData;
      uint32_t acc = 0;
      int nbits = 0;
      for (char ch : t) {
        const char* k = strchr("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/", ch);
        if (!k || !ch) continue;
        acc = acc << 6 | static_cast<uint32_t>(k - "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/");
        nbits += 6;
        if (nbits >= 8) { nbits -= 8; v->s += static_cast<char>((acc >> nbits) & 0xFF); }
      }
      return true;
    }
    v->t = Value::kString;
    v->s = t;
    return true;
  }
  const std::string& s_;
  size_t p_ = 0;
};

// ---- registry ---------------------------------------------------------------------------------

struct Node {
  std::string name, cls;
  std::vector<std::string> chain;
  uint64_t id = 0;
  int planes = 0;  // 1 IOService, 2 IODeviceTree
  Value props;
  int parent = -1;
  std::vector<int> children;
  uint16_t apfs_role = 0;
  uint32_t apfs_index = 0;
  unsigned wifi_controller = 0;
};

std::vector<Node> g_nodes;
int g_dt_root = -1, g_empty_options = -1, g_battery = -1, g_battery_pack = -1;
std::atomic<bool> g_loaded{};
std::mutex g_registry_lock;
int setup_drive = -1, setup_driver = -1, setup_medium = -1;
bool battery_node(int i) {
  return i >= 0 && (i == g_battery || i == g_battery_pack);
}
bool reject_registry_write(int node, int32_t request) {
  // No setters or hardware user client for these read-only entries.
  return node >= 0 && (node == g_empty_options || battery_node(node)) &&
         (request == 2828 || request == 2821 || request == 2862);
}
bool published(int i) {
  if (g_battery >= 0) {
    if (battery_node(i)) return mac_battery::available(mac_hardware::read());
    if (i >= 0 && !g_nodes[i].planes &&
        (g_nodes[i].cls == mac_battery::service || g_nodes[i].cls == mac_battery::pack_service)) return false;
  }
  return (i != setup_drive && i != setup_driver && i != setup_medium) || setup_disk::active();
}

int add_node(const Value& v, int parent) {
  int idx = static_cast<int>(g_nodes.size());
  g_nodes.emplace_back();
  Node n;
  if (const Value* x = v.get("name")) n.name = x->s;
  if (const Value* x = v.get("class")) n.cls = x->s;
  if (const Value* x = v.get("chain"))
    for (const auto& c : x->arr) n.chain.push_back(c.s);
  if (const Value* x = v.get("id")) n.id = x->num;
  if (const Value* x = v.get("planes")) n.planes = static_cast<int>(x->num);
  if (const Value* x = v.get("props")) n.props = *x;
  n.parent = parent;
  g_nodes[idx] = std::move(n);
  if (const Value* x = v.get("children"))
    for (const auto& c : x->arr) {
      int ci = add_node(c, idx);
      g_nodes[idx].children.push_back(ci);
    }
  if (g_nodes[idx].name == "device-tree" && g_dt_root < 0) g_dt_root = idx;
  return idx;
}

// The GPU, as Metal looks for it: an IOAcceleratorES that names the bundle in
// /System/Library/Extensions to load and the device class in it (reims-vgpu's guest Metal
// bundle). Published only where there is a GPU device (kernel/gpu.cpp): Metal takes the
// hardware path in every process that finds one.
void add_accelerator() {
  if (!gpu::present()) return;
  int platform = -1;
  uint64_t top = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (platform < 0 && g_nodes[i].cls == "AppleARMPE") platform = static_cast<int>(i);
    if (g_nodes[i].id > top) top = g_nodes[i].id;
  }
  const bool macos = loader::macos_profile();
  if (platform < 0) {
    if (!macos) return;
    platform = 0;
  }
  auto str = [](const char* s) {
    Value v;
    v.t = Value::kString;
    v.s = s;
    return v;
  };
  Node n;
  n.name = n.cls = "RgfxAccelerator";
  n.chain = {"RgfxAccelerator", gpu::kServiceClass, "IOService", "IORegistryEntry", "OSObject"};
  if (macos) {
    n.chain.insert(n.chain.begin() + 1, {"IOGPU", "IOGraphicsAccelerator2", "IOAccelerator"});
  }
  n.id = top + 1;
  n.planes = 1;
  n.props.t = Value::kDict;
  n.props.dict = {{"IOClass", str("RgfxAccelerator")},
                  {"IOProviderClass", str("IOResources")},
                  {"IOMatchCategory", str(macos ? "IOAccelerator" : gpu::kServiceClass)},
                  {"MetalPluginName", str("reims-graphics")},
                  {"MetalPluginClassName", str("RgfxMetalDevice")}};
  if (macos && !mine::hardware::profile.gpu.empty()) {
    const auto& name = mine::hardware::profile.gpu;
    Value model;
    model.t = Value::kData;
    model.s = name + '\0';
    n.props.dict.emplace_back("model", model);
    n.props.dict.emplace_back("IOAcceleratorName", str(name.c_str()));
    n.props.dict.emplace_back("IOGPUName", str(name.c_str()));
  }
  n.parent = platform;
  g_nodes[platform].children.push_back(static_cast<int>(g_nodes.size()));
  g_nodes.push_back(std::move(n));
}

void add_macos_display() {
  auto text = [](Value::T type, std::string bytes) {
    Value value;
    value.t = type;
    value.s = std::move(bytes);
    return value;
  };
  auto append = [](int parent, const char* name, const char* cls, int planes) -> Node& {
    const int index = static_cast<int>(g_nodes.size());
    g_nodes[parent].children.push_back(index);
    Node& node = g_nodes.emplace_back();
    node.name = name;
    node.cls = cls;
    node.id = index;
    node.planes = planes;
    node.parent = parent;
    node.props.t = Value::kDict;
    return node;
  };

  // IOMobileFramebuffer counts the internal display pipes under /arm-io,
  // then matches the framebuffer service as disp0.
  g_dt_root = 0;
  const auto& hw = mine::hardware::profile;
  auto data = [&](std::string value) { return text(Value::kData, value + '\0'); };
  auto& tree = g_nodes[0].props;
  tree.t = Value::kDict;
  tree.dict = {{"model", data(hw.model)}, {"manufacturer", data(hw.vendor)},
               {"product-name", data(hw.product)}, {"soc-name", data(hw.chip)}};
  tree.dict.emplace_back("model-number", data(hw.model));
  tree.dict.emplace_back("regulatory-model-number", data(hw.model));
  if (hw.serial[0]) {
    tree.dict.emplace_back("serial-number", data(hw.serial));
    tree.dict.emplace_back("IOPlatformSerialNumber", text(Value::kString, hw.serial));
    tree.dict.emplace_back("IOPlatformUUID", text(Value::kString, hw.uuid));
  }
  auto& platform = append(0, "AppleARMPE", "AppleARMPE", 1);
  platform.chain = {"AppleARMPE", "IOPlatformExpertDevice", "IOService", "IORegistryEntry", "OSObject"};
  platform.props = g_nodes[0].props;
  platform.props.dict.emplace_back("IOClass", text(Value::kString, "AppleARMPE"));
  // The compact About panel also requests sub-product-type. Publish the
  // host variant on /product with its display name, separately from the board.
  const auto soc = hw.gpu.empty() || hw.chip == hw.gpu ? hw.chip : hw.chip + " / " + hw.gpu;
  auto& product = append(0, "product", "IORegistryEntry", 2);
  product.props.dict = {{"product-name", data(hw.product)}, {"product-description", data(hw.product)},
                        {"product-soc-name", data(soc)}, {"soc-name", data(hw.chip)},
                        {"product-model", data(hw.model)}, {"sub-product-type", data(hw.model)}};
  // Supply the AppKit color properties on the fallback registry only.
  // A firmware-provided registry.bin remains authoritative.
  auto& chosen = append(0, "chosen", "IORegistryEntry", 2);
  chosen.props.dict.emplace_back("display-scale", text(Value::kData, std::string("\2\0\0\0", 4)));
  auto add_bytes = [&](const char* key, const auto& bytes) {
    chosen.props.dict.emplace_back(key, text(Value::kData,
        std::string(reinterpret_cast<const char*>(bytes), sizeof bytes)));
  };
  add_bytes("housing-color", mine::desktop::housing);
  add_bytes("syscfg-v2-data", mine::desktop::syscfg);
  const int arm_io = static_cast<int>(g_nodes.size());
  append(0, "arm-io", "AppleARMIODevice", 3).props.dict.emplace_back(
      "soc-generation", text(Value::kData, std::string("H10\0", 4)));
  if (!hw.gpu.empty()) {
    auto& gpu = append(arm_io, "gpu", "AppleARMIODevice", 3);
    gpu.props.dict = {{"model", data(hw.gpu)}, {"device_type", data("gpu")},
                      {"class-code", text(Value::kData, std::string("\x00\x00\x03\x00", 4))}};
  }
  const int pipe = static_cast<int>(g_nodes.size());
  auto& device = append(arm_io, "disp0", "AppleARMIODevice", 3);
  device.props.dict.emplace_back("device_type", text(Value::kData, std::string("display-subsystem\0", 18)));

  auto& fb = append(pipe, "disp0", "IOMobileFramebufferShim", 1);
  fb.chain = {"IOMobileFramebufferShim", "AppleCLCD2", "AppleCLCD", "IOMobileFramebufferLegacy",
              "IOMobileFramebuffer", "IOService", "IORegistryEntry", "OSObject"};
  fb.props.dict.emplace_back("IOClass", text(Value::kString, fb.cls));
  fb.props.dict.emplace_back("IOProviderClass", text(Value::kString, "AppleARMIODevice"));
  fb.props.dict.emplace_back("IOUserClientClass", text(Value::kString, "IOMobileFramebufferUserClient"));
  Value internal;
  internal.t = Value::kBool;
  fb.props.dict.emplace_back("IOMFBDisplayExternal", internal);
}

constexpr uint32_t kDesktopUsagePage = 1;
constexpr uint32_t kMouseUsage = 2;
constexpr uint32_t kKeyboardUsage = 6;

Value string_property(const char* value) {
  Value property;
  property.t = Value::kString;
  property.s = value;
  return property;
}

bool macos_volume_role(const Node& container, uint32_t index, uint16_t* role) {
  for (int child : container.children) {
    const Node& volume = g_nodes[child];
    if (volume.apfs_role && volume.apfs_index == index) {
      *role = volume.apfs_role;
      return true;
    }
  }
  return false;
}

void add_macos_volumes() {
  // Only registry metadata and volume roles are supported. These services
  // expose no raw I/O, crypto operations, snapshots or image management.
  // mounted_volume only publishes internal APFS members. Resolve the icon
  // in the guest's IOStorageFamily, without copying artwork to the Data volume.
  Value icon;
  icon.t = Value::kDict;
  icon.dict = {{"CFBundleIdentifier", string_property("com.apple.iokit.IOStorageFamily")},
               {"IOBundleResourceFile", string_property("Internal.icns")}};
  Value yes, no;
  yes.t = no.t = Value::kBool;
  yes.b = true;
  // Match the leaf media declared by apfs.fs, not the physical-store GUID.
  const Value volume_type = string_property("41504653-0000-11AA-AA11-00306543ECAC");
  int container = -1;
  for (size_t i = 0; i < 4; ++i) {
    trap::MountedVolume v{};
    if (!trap::mounted_volume(i, &v)) continue;
    if (container < 0) {
      // Disk Arbitration walks ancestors until it finds the storage device.
      // This virtual provider has no BSD node and exposes no backing disk.
      Node device;
      const int provider = static_cast<int>(g_nodes.size());
      device.id = provider;
      device.parent = 0;
      device.name = device.cls = "VirtualVolumeDevice";
      device.chain = {device.cls, "IOBlockStorageDevice", "IOService", "IORegistryEntry", "OSObject"};
      device.planes = 1;
      Value protocol;
      protocol.t = Value::kDict;
      protocol.dict = {{"Physical Interconnect", string_property("Virtual Interface")},
                       {"Physical Interconnect Location", string_property("Internal")}};
      device.props.t = Value::kDict;
      device.props.dict = {{"IOClass", string_property(device.cls.c_str())},
                           {"Protocol Characteristics", protocol}, {"IOMediaIcon", icon}};
      g_nodes[0].children.push_back(provider);
      g_nodes.push_back(std::move(device));
      // Unit zero is the shared, non-leaf backing of the logical mounts.
      // Never sum their sizes or claim a real partition table. The whole
      // device is metadata only; individual directory mounts remain writable.
      Node whole;
      const int medium = static_cast<int>(g_nodes.size());
      whole.id = medium;
      whole.parent = provider;
      whole.name = "disk0";
      whole.cls = "IOMedia";
      whole.chain = {whole.cls, "IOStorage", "IOService", "IORegistryEntry", "OSObject"};
      whole.planes = 1;
      whole.props.t = Value::kDict;
      whole.props.dict = {{"IOClass", string_property("IOMedia")}, {"IOIcon", icon},
        {"BSD Name", string_property(whole.name.c_str())},
        {"BSD Major", Value{Value::kNumber, 1, 32}}, {"BSD Minor", Value{Value::kNumber, 0, 32}},
        {"BSD Unit", Value{Value::kNumber, 0, 32}}, {"Base", Value{Value::kNumber, 0, 64}},
        {"Whole", yes}, {"Leaf", no}, {"Writable", no}, {"Removable", no}, {"Ejectable", no},
        {"Content", string_property("Apple_APFS")}, {"Content Hint", string_property("")}};
      if (v.capacity) {
        whole.props.dict.emplace_back("Size", Value{Value::kNumber, v.capacity, 64});
        whole.props.dict.emplace_back("Preferred Block Size", Value{Value::kNumber, v.block_size, 64});
      }
      g_nodes[provider].children.push_back(medium);
      g_nodes.push_back(std::move(whole));
      Node parent;
      parent.id = container = static_cast<int>(g_nodes.size());
      parent.parent = medium;
      parent.name = parent.cls = "AppleAPFSContainer";
      parent.chain = {parent.cls, "IOService", "IORegistryEntry", "OSObject"};
      parent.planes = 1;
      parent.props.t = Value::kDict;
      parent.props.dict.emplace_back("IOClass", string_property(parent.cls.c_str()));
      parent.props.dict.emplace_back("IOMediaIcon", icon);
      g_nodes[medium].children.push_back(container);
      g_nodes.push_back(std::move(parent));
    }
    Node volume;
    const int id = static_cast<int>(g_nodes.size());
    volume.id = id;
    volume.parent = container;
    volume.name = v.bsd;
    volume.apfs_role = v.apfs_role;
    volume.apfs_index = v.apfs_index;
    volume.cls = "AppleAPFSVolume";
    volume.chain = {volume.cls, "IOMedia", "IOStorage", "IOService", "IORegistryEntry", "OSObject"};
    volume.planes = 1;
    Value writable;
    writable.t = Value::kBool;
    writable.b = v.writable;
    const uint32_t dev = static_cast<uint32_t>(v.fsid);
    volume.props.t = Value::kDict;
    volume.props.dict = {{"IOClass", string_property(volume.cls.c_str())},
      {"IOIcon", icon},
      {"Content", volume_type}, {"Content Hint", volume_type},
      {"Base", Value{Value::kNumber, 0, 64}}, {"Whole", no}, {"Leaf", yes},
      {"Removable", no}, {"Ejectable", no},
      {"BSD Name", string_property(v.bsd)}, {"UUID", string_property(v.uuid)},
      {"BSD Major", Value{Value::kNumber, dev >> 24, 32}},
      {"BSD Minor", Value{Value::kNumber, dev & 0xffffffu, 32}},
      {"BSD Unit", Value{Value::kNumber, 0, 32}}, {"Writable", writable}};
    if (v.capacity) {
      volume.props.dict.emplace_back("Size", Value{Value::kNumber,v.capacity,64});
      volume.props.dict.emplace_back("Preferred Block Size", Value{Value::kNumber,v.block_size,64});
    }
    g_nodes[container].children.push_back(id);
    g_nodes.push_back(std::move(volume));
  }
}

// configd opens this service before it publishes InterfaceNamer readiness.
// A socket stack exists even when there is no active or supported adapter.
void add_macos_network_stack() {
  Node stack;
  stack.cls=stack.name="IONetworkStack";
  stack.chain={"IOService","IORegistryEntry","OSObject"};
  stack.id=static_cast<int>(g_nodes.size());
  stack.parent=0;
  stack.planes=1;
  stack.props.t=Value::kDict;
  stack.props.dict={{"IOClass",string_property("IONetworkStack")}};
  g_nodes[0].children.push_back(stack.id);
  g_nodes.push_back(std::move(stack));
}

// Keep adapter identity fixed and resolve its link status at query time.
void add_macos_network_devices(const ifaddrs* list) {
  unsigned count=0;
  for (auto* p=list; p && count<16; p=p->ifa_next) {
    const auto* name=p->ifa_name;
    if (!name || (p->ifa_flags & (IFF_LOOPBACK|IFF_POINTOPOINT)) ||
        !p->ifa_addr || p->ifa_addr->sa_family!=AF_PACKET) continue;
    const auto* packet=reinterpret_cast<const sockaddr_ll*>(p->ifa_addr);
    if (packet->sll_ifindex<=0 || packet->sll_ifindex>UINT16_MAX ||
        packet->sll_hatype!=1 /* ARPHRD_ETHER */) continue;
    const auto type=maclink::functional_type(name,p->ifa_flags);
    if (type!=2 && type!=3) continue;
    const bool wifi=type==3;
    const unsigned prefix=wifi ? 4 : 3;
    const auto length=strnlen(name,IFNAMSIZ);
    if (length<=prefix || length==IFNAMSIZ || (name[prefix]=='0' && length>prefix+1)) continue;
    unsigned unit=0;
    bool valid=true;
    for (size_t i=prefix; i<length; ++i) {
      if (name[i]<'0' || name[i]>'9' || unit>6553) { valid=false; break; }
      unit=unit*10+(name[i]-'0');
    }
    if (!valid || unit>UINT16_MAX) continue;
    bool duplicate=false;
    for (const auto& n:g_nodes) {
      const auto* bsd=n.props.get("BSD Name");
      if (bsd && bsd->s==name) { duplicate=true; break; }
    }
    if (duplicate) continue;

    // SCNetworkInterfaceCopyAll matches IONetworkInterface, reads IFT_ETHER
    // and determines wireless capability from the immediate IOService parent.
    // No radio control, synthetic hardware address or persisted preference.
    const int parent=static_cast<int>(g_nodes.size());
    Node controller;
    controller.name=std::string("host-")+name;
    controller.cls=wifi ? "IO80211Controller" : "IOEthernetController";
    if (wifi) controller.wifi_controller=mac_wifi::unit(name);
    controller.chain={"IOEthernetController","IONetworkController","IOService","IORegistryEntry","OSObject"};
    controller.id=parent;
    controller.planes=1;
    controller.parent=0;
    controller.children.push_back(parent+1);
    controller.props.t=Value::kDict;
    controller.props.dict={{"IOClass",string_property(controller.cls.c_str())}};
    Node iface;
    iface.name=name;
    iface.cls=wifi ? "IO80211Interface" : "IOEthernetInterface";
    iface.chain={"IOEthernetInterface","IONetworkInterface","IOService","IORegistryEntry","OSObject"};
    iface.id=parent+1;
    iface.planes=1;
    iface.parent=parent;
    iface.props.t=Value::kDict;
    iface.props.dict={{"IOClass",string_property(iface.cls.c_str())},
                      {"IOProviderClass",string_property(controller.cls.c_str())},
                      {"BSD Name",string_property(name)},
                      {"IOInterfaceNamePrefix",string_property(std::string(name,prefix).c_str())},
                      {"IOInterfaceUnit",Value{Value::kNumber,unit,32}},
                      {"IOInterfaceState",Value{Value::kNumber,1,32}}, // registered BSD interface
                      {"IOInterfaceType",Value{Value::kNumber,6,32}}};
    if (wifi) {
      // Apple80211GetIfListCopy matches the BSD name, then filters the
      // returned service by role. Mirror IFRTYPE_FUNCTIONAL_WIFI_INFRA.
      // Neither the role nor presence of the service means it is connected.
      iface.props.dict.emplace_back("IOInterfaceName", string_property(name));
      iface.props.dict.emplace_back("IO80211InterfaceRole", string_property("Infrastructure"));
    }
    g_nodes[0].children.push_back(parent);
    g_nodes.push_back(std::move(controller));
    g_nodes.push_back(std::move(iface));
    ++count;
  }
}

void add_macos_input_service(const char* name, const char* product, uint32_t page, uint32_t usage) {
  // As with the iOS panel devices, the guest HID plug-in consumes complete
  // reports from the user-client queue. The host supplies the input samples.
  Node node;
  node.name = name;
  node.cls = "IOHIDEventDriver";
  node.chain = {"IOHIDEventDriver", "IOHIDEventService", "IOService", "IORegistryEntry", "OSObject"};
  node.parent = 0;
  node.planes = 1;
  node.id = g_nodes.size();
  Value built_in;
  built_in.t = Value::kBool;
  built_in.b = true;
  const Value usage_page{Value::kNumber, page, 32};
  const Value primary_usage{Value::kNumber, usage, 32};
  Value pair;
  pair.t = Value::kDict;
  pair.dict = {{"DeviceUsagePage", usage_page}, {"DeviceUsage", primary_usage}};
  Value pairs;
  pairs.t = Value::kArray;
  pairs.arr.push_back(std::move(pair));
  node.props.t = Value::kDict;
  node.props.dict = {
      {"IOClass", string_property("IOHIDEventDriver")}, {"IOProviderClass", string_property("IOHIDInterface")},
      {"IOUserClientClass", string_property("IOHIDEventServiceUserClient")},
      {"HIDServiceSupport", built_in}, {"Built-In", built_in},
      {"Transport", string_property("Virtual")}, {"Product", string_property(product)},
      {"PrimaryUsagePage", usage_page}, {"PrimaryUsage", primary_usage},
      {"DeviceUsagePairs", std::move(pairs)},
  };
  if (page == kDesktopUsagePage && usage == kMouseUsage)
    node.props.dict.emplace_back("HIDPointerButtonCount", Value{Value::kNumber, 3, 32});
  g_nodes[0].children.push_back(static_cast<int>(node.id));
  g_nodes.push_back(std::move(node));
}

void add_resource_service(const char* cls, const char* user_client_cls) {
  int parent = -1;
  uint64_t top = 0;
  for (size_t i = 0; i < g_nodes.size(); ++i) {
    if (g_nodes[i].cls == cls) return;
    if (parent < 0 && g_nodes[i].cls == "IOResources") parent = static_cast<int>(i);
    if (g_nodes[i].id > top) top = g_nodes[i].id;
  }
  if (parent < 0) return;
  Node n;
  n.name = n.cls = cls;
  n.chain = {cls, "IOService", "IORegistryEntry", "OSObject"};
  n.id = top + 1;
  n.planes = 1;
  n.props.t = Value::kDict;
  n.props.dict = {{"IOClass", string_property(cls)},
                  {"IOProviderClass", string_property("IOResources")},
                  {"IOUserClientClass", string_property(user_client_cls)}};
  n.parent = parent;
  g_nodes[parent].children.push_back(static_cast<int>(g_nodes.size()));
  g_nodes.push_back(std::move(n));
}

void add_security_services() {
  add_resource_service("AppleKeyStore", "AppleKeyStoreUserClient");
  add_resource_service("AppleCredentialManager", "AppleCredentialManagerUserClient");
}

void build_registry() {
  char hp[path::kMax];
  path::resolve("/System/Library/Caches/idroid/registry.bin", true, hp);
  int fd = open(hp, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    logf("ikernel: no IOKit registry at %s", hp);
    g_nodes.emplace_back();
    g_nodes[0].name = "Root";
    g_nodes[0].cls = "IORegistryEntry";
    g_nodes[0].planes = 3;
    if (loader::macos_profile()) {
      constexpr int resources = 1;
      for (const auto* service : {"IOResources", "IOSurfaceRoot", "IOPMrootDomain", "IOHIDSystem",
                                  "IOTimeSyncDaemonService", "IOTimeSyncClockManager",
                                  "IOTimeSyncService", "IOTimeSyncgPTPManager"}) {
        Node n;
        n.name = n.cls = service;
        n.chain = {service, "IOService", "IORegistryEntry", "OSObject"};
        n.planes = 1;
        n.id = g_nodes.size();
        n.parent = n.cls == "IOHIDSystem" ? resources : 0;
        n.props.t = Value::kDict;
        if (n.cls == "IOTimeSyncService") {
          // Clock 1 is the local clock referenced by clocksyncd. Its ticks
          // are the guest's mach_absolute_time clock exposed by the commpage.
          n.props.dict.emplace_back("ClockIdentifier", Value{Value::kNumber, 1});
        }
        g_nodes[n.parent].children.push_back(static_cast<int>(g_nodes.size()));
        g_nodes.push_back(std::move(n));
      }
#if defined(__OHOS__) && !defined(NDEBUG)
      // Keep the old diagnostic endpoint independent of the optional RAM medium.
      if (setup_disk::enabled() || access((std::string(path::root()) + "/../macos-probe-disk-images").c_str(), F_OK) == 0) {
        Node n;
        n.name = n.cls = "AppleDiskImagesController";
        n.chain = {n.cls, "IOService", "IORegistryEntry", "OSObject"};
        n.planes = 1;
        n.id = setup_disk::enabled() ? setup_disk::registry_id(g_nodes.size()) : g_nodes.size();
        n.parent = resources;
        n.props.t = Value::kDict;
        g_nodes[resources].children.push_back(static_cast<int>(g_nodes.size()));
        g_nodes.push_back(std::move(n));
        if (setup_disk::enabled()) {
          // Stable node numbers in every process, published by the shared
          // device state only after attachment.
          Node drive;
          setup_drive = static_cast<int>(g_nodes.size());
          drive.id = setup_disk::registry_id(setup_drive);
          drive.parent = setup_drive - 1;
          drive.planes = 1;
          drive.name = drive.cls = "AppleDiskImageDevice";
          drive.chain = {drive.cls, "IOBlockStorageDevice", "IOService", "IORegistryEntry", "OSObject"};
          drive.props.t = Value::kDict;
          drive.props.dict = {{"IOClass", string_property(drive.cls.c_str())}};
          g_nodes[drive.parent].children.push_back(setup_drive);
          g_nodes.push_back(std::move(drive));
          Node driver;
          setup_driver = static_cast<int>(g_nodes.size());
          driver.id = setup_disk::registry_id(setup_driver);
          driver.parent = setup_drive;
          driver.planes = 1;
          driver.name = driver.cls = "IOBlockStorageDriver";
          driver.chain = {driver.cls, "IOStorage", "IOService", "IORegistryEntry", "OSObject"};
          driver.props.t = Value::kDict;
          driver.props.dict = {{"IOClass", string_property("IOBlockStorageDriver")}};
          g_nodes[setup_drive].children.push_back(setup_driver);
          g_nodes.push_back(std::move(driver));
          Node medium;
          setup_medium = static_cast<int>(g_nodes.size());
          medium.id = setup_disk::registry_id(setup_medium);
          medium.parent = setup_driver;
          medium.planes = 1;
          medium.name = "Setup RAM Disk Media";
          medium.cls = "IOMedia";
          medium.chain = {medium.cls, "IOStorage", "IOService", "IORegistryEntry", "OSObject"};
          Value yes;
          yes.t = Value::kBool;
          yes.b = true;
          medium.props.t = Value::kDict;
          medium.props.dict = {{"IOClass", string_property("IOMedia")},
            {"BSD Name", string_property(setup_disk::name)},
            {"BSD Major", Value{Value::kNumber, 1, 32}}, {"BSD Minor", Value{Value::kNumber, 9, 32}},
            {"BSD Unit", Value{Value::kNumber, 9, 32}},
            {"Size", Value{Value::kNumber, setup_disk::capacity}},
            {"Preferred Block Size", Value{Value::kNumber, 512}},
            {"Whole", yes}, {"Writable", yes}, {"Ejectable", yes}, {"Leaf", yes},
            {"Content", string_property("")}, {"Content Hint", string_property("")}};
          g_nodes[setup_driver].children.push_back(setup_medium);
          g_nodes.push_back(std::move(medium));
        } else ILOG(kLoad, "macOS setup storage controller probe active");
      }
#endif
      add_macos_volumes();
      add_macos_display();
      add_macos_input_service("container-keyboard", "Container Keyboard", kDesktopUsagePage, kKeyboardUsage);
      add_macos_input_service("container-mouse", "Container Mouse", kDesktopUsagePage, kMouseUsage);
      add_macos_input_service("container-touchscreen", "Container Touchscreen", 0x0d, 0x04);
      add_security_services();
      add_accelerator();
      if (getenv("MINE_DESKTOP_NET")) {
        ifaddrs* interfaces=nullptr;
        if (!getifaddrs(&interfaces)) {
          add_macos_network_devices(interfaces);
          freeifaddrs(interfaces);
        }
        add_macos_network_stack();
      }
    }
    return;
  }
  std::vector<uint8_t> buf;
  uint8_t tmp[65536];
  ssize_t r;
  while ((r = read(fd, tmp, sizeof tmp)) > 0) buf.insert(buf.end(), tmp, tmp + r);
  close(fd);
  Value root;
  if (!BinParser(buf.data(), buf.size()).parse(&root)) fatal("IOKit registry: bad file");
  add_node(root, -1);
  add_security_services();
  add_accelerator();
  ILOG(kLoad, "IOKit registry: %zu nodes", g_nodes.size());
}

void add_macos_options();

// A second caller must not see a partial registry or nodes still moving.
void load() {
  if (g_loaded.load(std::memory_order_acquire)) return;
  std::lock_guard lock(g_registry_lock);
  if (!g_loaded.load(std::memory_order_relaxed)) {
    build_registry();
    if (loader::macos_profile()) {
      // The source and its pack retain their IDs across host samples.
      g_battery = mac_battery::prepare(g_nodes, g_battery_pack);
      add_macos_options();
    }
    g_loaded.store(true, std::memory_order_release);
  }
}

bool conforms(const Node& n, const std::string& cls) {
  for (const auto& c : n.chain)
    if (c == cls) return true;
  return n.cls == cls;
}

int plane_bit(const std::string& plane) { return plane == "IODeviceTree" ? 2 : 1; }

std::vector<int> children_in(int i, int bit) {
  std::vector<int> r;
  for (int c : g_nodes[i].children)
    if (published(c) && (g_nodes[c].planes & bit)) r.push_back(c);
  return r;
}

// kIORegistryIterateParents (2) selects the direction independently of
// kIORegistryIterateRecursively (1). Never leave the requested plane.
std::vector<int> registry_items(int start, int bit, uint32_t options) {
  std::vector<int> items;
  if (start < 0 || !(g_nodes[start].planes & bit)) return items;
  if (options & 2) {
    for (int p = g_nodes[start].parent; p >= 0; p = g_nodes[p].parent) {
      if (!published(p) || !(g_nodes[p].planes & bit)) break;
      items.push_back(p);
      if (!(options & 1)) break;
    }
  } else {
    items = children_in(start, bit);
    if (options & 1) {
      for (size_t i = 0; i < items.size(); ++i)
        for (int c : children_in(items[i], bit)) items.push_back(c);
    }
  }
  return items;
}

bool name_matches(const Node& n, const std::string& want) {
  if (n.name == want) return true;
  // name@unit
  size_t at = want.find('@');
  if (at != std::string::npos && n.name == want.substr(0, at)) return true;
  if (const Value* c = n.props.get("compatible")) {
    const std::string& s = c->s;
    for (size_t p = 0; p < s.size();) {
      size_t e = s.find('\0', p);
      if (e == std::string::npos) e = s.size();
      if (s.compare(p, e - p, want) == 0) return true;
      p = e + 1;
    }
  }
  if (const Value* nm = n.props.get("name")) {
    std::string s = nm->s;
    while (!s.empty() && s.back() == 0) s.pop_back();
    if (s == want) return true;
  }
  return false;
}

// "IODeviceTree:/chosen", "IOService:/D27AP/AppleMobileFileIntegrity", "IODeviceTree:chosen"
int from_path(const std::string& path) {
  std::string plane = "IOService", rest = path;
  size_t colon = path.find(':');
  if (colon != std::string::npos) {
    plane = path.substr(0, colon);
    rest = path.substr(colon + 1);
  }
  if (plane == "IOPower") {
    // The power plane hangs services under IOPowerConnection objects, which are not
    // published here: resolve the last component among the services.
    std::string last = rest.substr(rest.rfind('/') + 1);
    for (size_t k = 0; k < g_nodes.size(); ++k)
      if ((g_nodes[k].planes & 1) && (g_nodes[k].name == last || g_nodes[k].cls == last) &&
          published(static_cast<int>(k)))
        return static_cast<int>(k);
    return -1;
  }
  int bit = plane_bit(plane);
  int cur = bit == 2 ? g_dt_root : 0;
  if (cur < 0) return -1;
  if (bit == 2 && !rest.empty() && rest[0] != '/') {
    // an alias: /aliases/<name> holds the path
    rest = "/" + rest;
  }
  size_t p = 0;
  while (p < rest.size()) {
    while (p < rest.size() && rest[p] == '/') ++p;
    if (p >= rest.size()) break;
    size_t e = rest.find('/', p);
    std::string comp = rest.substr(p, e == std::string::npos ? std::string::npos : e - p);
    p = e == std::string::npos ? rest.size() : e;
    int found = -1;
    for (int c : children_in(cur, bit))
      if (name_matches(g_nodes[c], comp) || g_nodes[c].cls == comp) { found = c; break; }
    if (found < 0) return -1;
    cur = found;
  }
  return cur;
}

// powerd treats a missing /options as a storage failure, but an absent
// property as an empty history. Never supply values or replace firmware.
void add_macos_options() {
  if (g_nodes.empty()) return;
  if (g_dt_root < 0) {
    g_dt_root = 0;
    g_nodes[0].planes |= 2;
  }
  if (from_path("IODeviceTree:/options") >= 0) return;
  uint64_t top = 0;
  for (const auto& n : g_nodes) top = std::max(top, n.id);
  if (top == UINT64_MAX) return;
  g_empty_options = static_cast<int>(g_nodes.size());
  g_nodes[g_dt_root].children.push_back(g_empty_options);
  auto& node = g_nodes.emplace_back();
  node.name = "options";
  node.cls = "IORegistryEntry";
  node.id = top + 1;
  node.planes = 2;
  node.parent = g_dt_root;
  node.props.t = Value::kDict;
}

std::string path_of(int i, const std::string& plane) {
  int bit = plane_bit(plane);
  std::vector<std::string> comps;
  int stop = bit == 2 ? g_dt_root : 0;
  for (int c = i; c >= 0 && c != stop; c = g_nodes[c].parent) comps.push_back(g_nodes[c].name);
  std::string r = plane + ":";
  if (comps.empty()) return r + "/";
  for (auto it = comps.rbegin(); it != comps.rend(); ++it) r += "/" + *it;
  return r;
}

bool matches(int i, const Value& m);

// Keep a property pointer valid through serialization, even if the host
// publishes another reading meanwhile. Never mutate the shared template.
const Value& properties(int i, Value& snapshot) {
  if (const auto unit=g_nodes[i].wifi_controller) {
    // IONetworkMedium.h: Valid=1, Active=2. The radio can be on without
    // an association. A VPN or a second adapter does not imply link down.
    const auto s=mac_hardware::read();
    const bool active=mac_wifi::station(s)==unit;
    if (!active && s.wifi!=0) return g_nodes[i].props;
    snapshot=g_nodes[i].props;
    snapshot.dict.emplace_back("IOLinkStatus",Value{Value::kNumber,active ? 3u : 1u,32});
    return snapshot;
  }
  if (!battery_node(i)) return g_nodes[i].props;
  snapshot = mac_battery::properties<Value>(mac_hardware::read(), i == g_battery_pack);
  return snapshot;
}

bool prop_match(const Value& props, const Value& want) {
  for (const auto& kv : want.dict) {
    const Value* have = props.get(kv.first.c_str());
    if (!have || !equal(*have, kv.second)) return false;
  }
  return true;
}

bool matches(int i, const Value& m) {
  if (!battery_node(i) && !published(i)) return false;
  const Node& n = g_nodes[i];
  // A program kept from the GPU finds no accelerator, and Metal gives it no device.
  if (n.cls == "RgfxAccelerator" && gpu::kept_from_here()) return false;
  if (const Value* v = m.get("IOProviderClass"))
    if (!conforms(n, v->s)) return false;
  if (const Value* v = m.get("IOClass"))
    if (!conforms(n, v->s)) return false;
  if (const Value* v = m.get("IONameMatch")) {
    bool any = false;
    if (v->t == Value::kString) any = name_matches(n, v->s);
    for (const auto& x : v->arr) any = any || name_matches(n, x.s);
    if (!any) return false;
  }
  Value snapshot;
  const auto& props = properties(i, snapshot);
  if (battery_node(i) && props.t != Value::kDict) return false;
  if (const Value* v = m.get("IOPropertyMatch")) {
    if (v->t == Value::kDict && !prop_match(props, *v)) return false;
    if (v->t == Value::kArray) {
      bool any = false;
      for (const auto& x : v->arr) any = any || prop_match(props, x);
      if (!any) return false;
    }
  }
  if (const Value* v = m.get("IOPropertyExistsMatch")) {
    if (v->t == Value::kString && !props.get(v->s.c_str())) return false;
  }
  if (const Value* v = m.get("IOPathMatch"))
    if (from_path(v->s) != i) return false;
  if (const Value* v = m.get("IORegistryEntryID"))
    if (v->num != n.id) return false;
  if (const Value* v = m.get("IOParentMatch"))
    if (n.parent < 0 || !matches(n.parent, *v)) return false;
  if (const Value* v = m.get("IOResourceMatch")) {
    int res = -1;
    for (size_t k = 0; k < g_nodes.size(); ++k)
      if (g_nodes[k].cls == "IOResources") res = static_cast<int>(k);
    if (res < 0 || !g_nodes[res].props.get(v->s.c_str())) return false;
    // the resource itself is published on IOResources
  }
  // Any other key is a property the entry must have with the same value (IOBSDNameMatching
  // gives {"BSD Name": ...}, IOServiceMatching plus property keys, ...).
  static const char* const kSpecial[] = {
      "IOProviderClass", "IOClass", "IONameMatch", "IOPropertyMatch", "IOPropertyExistsMatch",
      "IOPathMatch", "IORegistryEntryID", "IOParentMatch", "IOResourceMatch", "IOMatchCategory",
      "IOProbeScore", "IOKitDebug", "IOUserClientClass", "IOMatchedPersonality", "IONameMatched",
      "IOMatchedAtBoot", "IOServiceMatchDeferred"};
  for (const auto& kv : m.dict) {
    bool special = false;
    for (const char* k : kSpecial) special = special || kv.first == k;
    if (special) continue;
    // com.apple.airportd's LaunchEvents includes this delivery option
    // alongside the controller selector. It is not a driver property.
    if (n.wifi_controller && kv.first == "IOMatchLaunchStream" &&
        kv.second.t == Value::kBool && kv.second.b) {
      const auto* provider = m.get("IOProviderClass");
      if (provider && provider->s == "IO80211Controller") continue;
    }
    if (kv.first == "IOLocationMatch") return false;
    const char* key = kv.first == "IOBSDName" ? "BSD Name" : kv.first.c_str();
    const Value* have = props.get(key);
    if (!have || !equal(*have, kv.second)) return false;
  }
  return true;
}

std::vector<int> match_all(const Value& m) {
  std::vector<int> r;
  for (size_t i = 0; i < g_nodes.size(); ++i)
    if (matches(static_cast<int>(i), m)) r.push_back(static_cast<int>(i));
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
  if (const auto* daemon = mac_wifi::daemon(g_exe_path); daemon && log_on(Log::kLoad)) {
    const auto* provider = m.get("IOProviderClass");
    const auto* filter = m.get("IOPropertyMatch");
    // Fixed numeric classes only. Never print a matching dictionary.
    const unsigned kind = !provider ? 0 : provider->s == "IO80211Controller" ? 1 :
        provider->s == "IO80211Interface" ? 2 : provider->s == "IOEthernetInterface" ? 3 :
        provider->s == "IOSkywalkEthernetInterface" ? 4 : provider->s == "IONetworkInterface" ? 5 : 0;
    const bool by_name = filter && filter->get("IOInterfaceName");
    if (kind || by_name) {
      static std::atomic<unsigned> seen{};
      const unsigned mask = 1u << (4 * kind + 2 * by_name + r.empty());
      if (!(seen.fetch_or(mask, std::memory_order_relaxed) & mask))
        ILOG(kLoad, "macOS %s wifi registry class=%u nameFilter=%d count=%zu",
             daemon, kind, int(by_name), r.size());
    }
  }
#endif
  return r;
}

// ---- per-process objects ----------------------------------------------------------------------

struct Connection {
  Connection(int n, uint32_t t) : node(n), type(t) {}
  const int node;
  const uint32_t type;
  // Mutable resources are used only by legacy HID and TimeSync.
  std::mutex resources;
  // Only the thread removing this client from the table sets retired.
  // Its strong reference prevents destruction until publication is done.
  // Dropping inherited table entries after fork never closes parent state.
  bool retired = false;
  ~Connection();
  uint64_t hid_memory = 0;
  bool hid_events_enabled = false;
  bool hid_cursor_enabled = false;
  uint32_t timesync_wake_port = 0;
  std::array<uint64_t, 8> timesync_reference{};
  std::vector<int32_t> timesync_processes;
};

// A MIG dispatch runs outside the IPC lock. Keep each open connection
// alive until the last reader returns. Detaching a name is atomic with
// lookup. Never call the GPU, VM or IPC with the table lock held.
class Clients {
  std::unordered_map<uint64_t, std::shared_ptr<Connection>> open;
 public:
  std::mutex lock;
  bool add(uint64_t token, int node, uint32_t type) {
    auto entry = std::make_shared<Connection>(node, type);
    std::lock_guard hold(lock);
    return open.emplace(token, std::move(entry)).second;
  }
  std::vector<uint64_t> snapshot() {
    std::lock_guard hold(lock);
    std::vector<uint64_t> result;
    result.reserve(open.size());
    for (const auto& item : open) result.push_back(item.first);
    return result;
  }
  std::shared_ptr<Connection> find(uint64_t name) {
    std::lock_guard hold(lock);
    const auto it = open.find(name);
    return it == open.end() ? nullptr : it->second;
  }
  std::shared_ptr<Connection> detach(uint64_t name) {
    std::lock_guard hold(lock);
    const auto it = open.find(name);
    if (it == open.end()) return {};
    auto entry = std::move(it->second);
    open.erase(it);
    entry->retired = true;
    return entry;
  }
  void reset() {
    new (&lock) std::mutex();
    open.clear();
  }
} g_clients;

// EvOffsets and EvGlobals version 4, as laid out by the ARM64 macOS SDK.
// The serialized event record is 88 bytes and follows the queue index and lock.
struct LegacyHidQueueEntry {
  uint32_t next;
  uint32_t lock;
  uint8_t event[88];
};

struct LegacyHidGlobals {
  uint32_t cursor_and_bounds[11];
  uint32_t version;
  uint32_t struct_size;
  uint32_t cursor_state[40];
  uint32_t head;
  uint32_t tail;
  uint32_t last;
  LegacyHidQueueEntry entries[240];
};

struct LegacyHidMemory {
  uint32_t globals_offset;
  uint32_t private_offset;
  LegacyHidGlobals globals;
};

static_assert(offsetof(LegacyHidGlobals, entries) == 224);
static_assert(sizeof(LegacyHidGlobals) == 23264);
static_assert(offsetof(LegacyHidMemory, globals) == 8);

// An in-flight call pins the connection and its backing resources. Both
// explicit close and the final send-right drop detach exactly once.
Connection::~Connection() {
  if (!retired) return;
  if (timesync_wake_port) ipc::port_deallocate(timesync_wake_port);
  if (hid_memory) vm::deallocate(hid_memory, vm::round_up(sizeof(LegacyHidMemory)));
  if (conforms(g_nodes[node], gpu::kServiceClass)) gpu::close(type);
}

int allocate_legacy_hid(Connection& connection) {
  const auto size = vm::round_up(sizeof(LegacyHidMemory));
  if (vm::map_anon(&connection.hid_memory, size, 0, 1, PROT_READ | PROT_WRITE) != 0)
    return kIOReturnNoMemory;
  auto* mapped = reinterpret_cast<LegacyHidMemory*>(connection.hid_memory);
  mapped->globals_offset = offsetof(LegacyHidMemory, globals);
  mapped->globals.version = 4;
  mapped->globals.struct_size = sizeof(LegacyHidGlobals);
  mapped->globals.head = mapped->globals.tail = 1;
  const uint32_t count = sizeof(mapped->globals.entries) / sizeof(LegacyHidQueueEntry);
  for (uint32_t i = 0; i < count; ++i)
    mapped->globals.entries[i].next = (i + 1) % count;
  return 0;
}

uint32_t object_port(int node) {
  if (node < 0) return 0;
  return ipc::kobject_port(Kobj::kIoObject, static_cast<uint64_t>(node));
}

uint32_t iterator_port(const std::vector<int>& items) {
  return ipc::io_iterator_port(items.data(), items.size());
}

// ---- request reading ----------------------------------------------------------------------

class Reader {
 public:
  explicit Reader(const Request& rq) : p_(rq.data) {}
  // Darwin MIG c_string followed by a counted natural_t or mach_vm_address_t
  // vector. Do not read beyond the inline request or trust its padding.
  bool general_interest(const Request& rq, uint64_t (&refs)[8]) {
    constexpr char type[]="IOGeneralInterest";
    if (rq.nports!=1 || rq.size<48 || p_!=rq.body+24 || rq.size-48<12) return false;
    const auto remain=rq.size-48;
    if (u32() || u32()!=sizeof type) return false;
    constexpr unsigned padded=(sizeof type+3)&~3u;
    if (remain<12+padded || memcmp(p_,type,sizeof type)) return false;
    p_+=padded;
    const auto count=u32();
    const bool wide=rq.id==2869;
    if (count>8 || remain!=12+padded+count*(wide ? 8 : 4)) return false;
    for (unsigned i=0;i<count;++i) refs[i]=wide ? u64() : u32();
    return true;
  }
  uint32_t u32() { uint32_t v; memcpy(&v, p_, 4); p_ += 4; return v; }
  uint64_t u64() { uint64_t v; memcpy(&v, p_, 8); p_ += 8; return v; }
  std::string cstr() {  // c_string[*:N]: offset, count, bytes (count includes the NUL)
    u32();
    uint32_t n = u32();
    std::string s(reinterpret_cast<const char*>(p_), n);
    p_ += (n + 3) & ~3u;
    while (!s.empty() && s.back() == 0) s.pop_back();
    return s;
  }
  std::string inband() {
    uint32_t n = u32();
    std::string s(reinterpret_cast<const char*>(p_), n);
    p_ += (n + 3) & ~3u;
    return s;
  }
  std::vector<uint64_t> scalars() {
    uint32_t n = u32();
    std::vector<uint64_t> v(n);
    if (n) memcpy(v.data(), p_, n * 8ull);
    p_ += n * 8ull;
    return v;
  }

 private:
  const uint8_t* p_;
};

bool parse_matching(const std::string& s, Value* m) {
  if (!s.empty() && (static_cast<uint8_t>(s[0]) == 0xd3 || static_cast<uint8_t>(s[0]) == 0xd4))
    return BinParser(reinterpret_cast<const uint8_t*>(s.data()), s.size()).parse(m);
  return XmlParser(s).parse(m);
}

std::string describe(const Value& m) {
  std::string x;
  xml(x, m);
  return x.size() > 300 ? x.substr(0, 300) + "..." : x;
}

// Property bytes as io_registry_entry_get_property_bytes returns them.
bool prop_bytes(const Value& v, std::string* out) {
  switch (v.t) {
    case Value::kData: *out = v.s; return true;
    case Value::kString: *out = v.s; out->push_back(0); return true;
    case Value::kNumber: out->assign(reinterpret_cast<const char*>(&v.num), v.bits <= 32 ? 4 : 8); return true;
    // OSBoolean's property bytes include the terminating NUL (as in XNU).
    case Value::kBool: out->assign(v.b ? "Yes" : "No", v.b ? 4 : 3); return true;
    default: return false;
  }
}

// OOL replies keep their bytes alive until the reply is copied (synchronously).
std::vector<uint8_t> g_ool;

void ool_reply(ReplySpec& out, const std::vector<uint8_t>& bytes) {
  g_ool = bytes;
  out.has_ool = true;
  out.ool = g_ool.data();
  out.ool_len = static_cast<uint32_t>(g_ool.size());
}

// The display. A swap makes a surface the front buffer: the framebuffer holds it (it
// stays mapped) until another takes its place, and the panel link reads it when it has
// something to send, as a panel scans out the buffer it is given: not once per swap
// (backboardd swaps sixty times a second, mostly the same picture).
struct FrontBuffer {
  std::mutex lock;  // its fields
  uint32_t id = 0;
  hostlink::Picture picture{};
};
FrontBuffer g_front;
// The surface a thread of the link reads: held for the read, so its pages stay.
thread_local uint32_t t_front_read = 0;

// The link's read of the front buffer. It holds the surface, not the front buffer's lock:
// making the pixels current may wait for the GPU, whose work on the surface may wait for a
// swap to be shown, and showing one takes the lock. (So a swap may come meanwhile, and what
// is read is then a later picture of that surface: one that was or will be on the screen.)
bool front_lock(hostlink::Picture* out) {
  uint32_t id;
  {
    std::lock_guard<std::mutex> hold(g_front.lock);
    id = g_front.id;
    iosurface::Props lay;
    void* base = nullptr;
    if (!id || !iosurface::hold(id, &lay, &base)) return false;
    *out = g_front.picture;
  }
  // The first macOS desktop frame may finish compiling after the initial lock
  // times out. Keep its GPU writes pending and retry once before reading pixels.
  if (loader::macos_profile()) {
    if (!iosurface::cpu_reads(id, true) && !iosurface::cpu_reads(id, true)) {
      iosurface::unhold(id);
      return false;
    }
  } else {
    iosurface::cpu_reads(id);
  }
  t_front_read = id;
  return true;
}
void front_unlock() {
  if (t_front_read) iosurface::unhold(t_front_read);
  t_front_read = 0;
}

// Whether the last swap went to the screen as the GPU's own picture (the host's display link),
// so the panel link has nothing to read of it.
std::atomic<bool> g_front_on_host{false};

// `*copied` (with by_host): the host's display holds the picture in a buffer of its own, and
// reads the surface no more.
void present(uint32_t swap_id, uint32_t surface_id, bool by_host = false, bool* copied = nullptr,
             uint64_t (*panel)[5] = nullptr, const uint64_t* video = nullptr) {
  if (copied) *copied = false;
  if (surface_id != g_front.id) {
    iosurface::Props lay;
    void* base = nullptr;
    if (!iosurface::hold(surface_id, &lay, &base)) {
      ILOG(kMissing, "framebuffer: swap %u names surface %u, which does not exist", swap_id, surface_id);
      return;
    }
    uint32_t w = static_cast<uint32_t>(lay.width), h = static_cast<uint32_t>(lay.height);
    if (!w || !h || w > 8192 || h > 8192 || lay.bytes_per_element != 4) {
      ILOG(kMissing, "framebuffer: swap %u surface %u is %ux%u with %u bytes per element", swap_id, surface_id, w, h,
           lay.bytes_per_element);
      iosurface::unhold(surface_id);
      return;
    }
    uint32_t old;
    {
      std::lock_guard<std::mutex> hold(g_front.lock);
      old = g_front.id;
      g_front.id = surface_id;
      g_front.picture = {static_cast<const uint8_t*>(base), w, h, lay.bytes_per_row};
    }
    if (old) iosurface::unhold(old);
  }
  static std::atomic<bool> bound{false};
  if (log_on(Log::kFrames) && !bound.exchange(true))
    logf("framebuffer first scanout: swap %u surface %u", swap_id, surface_id);
  hostlink::set_scanout(front_lock, front_unlock);
  // The GPU's picture, where the host shows those: the surface's pages are not read at all.
  const bool on_host = by_host && gpu::present_surface(surface_id, copied, panel, video);
  g_front_on_host.store(on_host);
  hostlink::changed(on_host);
}

// A swap names, for each layer, a shared event to wait on and one to signal: the GPU's work
// on the layer's surface gives the first its value once the picture is in it, and the
// display gives the second its value once the surface is off the glass, which is what the
// compositor's next frame into that surface waits for (QuartzCore's CA::shared_event_submit
// and IOMobileFramebuffer.framework's kern_SwapSetEventWait and kern_SwapSetEventSignal;
// measured: its third frame waits for the first surface's event to reach the value its
// first swap named). A phone's framebuffer driver does both in the kernel. Here a thread of
// the process that swaps does, in the swaps' order, so SwapEnd returns at once as the
// driver's does; the events are the GPU's (kernel/gpu.h), a port of theirs a kernel object.
struct SwapEvent {
  uint64_t name;  // the event's port's
  uint64_t value;
};
struct Swap {
  drag_meter::Frame timing{};
  mac_video::Layer movie{};
  bool update_desktop = false;
  uint32_t id = 0;
  uint32_t surface = 0;
  std::vector<SwapEvent> waits, signals;
  uint64_t queued_ms = 0;  // when SwapEnd gave it (--log frames)
  bool blank = false;      // no swap: the panel is turned off, and shows no surface
};
// How long a swap waits for its picture before it is shown as it is.
constexpr uint32_t kSwapWaitMs = 1000;

std::mutex g_swaps_lock;
std::condition_variable g_swaps_changed;
std::deque<Swap> g_swaps;
int g_swaps_pid = 0;  // the process whose thread shows them

uint64_t frames_now_ms() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000 + static_cast<uint64_t>(ts.tv_nsec) / 1000000;
}

// --log frames: once a second while swaps come, how many were shown, and how long they stood
// behind the swaps before them and then waited for their pictures (mean and longest).
void frames_note(uint64_t taken_ms, uint64_t queued_ms, uint64_t ready_ms) {
  static uint64_t since = 0, shown = 0, queued = 0, waited = 0, longest = 0, last_queued = 0, last_shown = 0;
  static uint64_t event_waited = 0;
  // Each swap of the second as "a+b": the milliseconds from the swap before's SwapEnd to its
  // own, and from its own SwapEnd until it was shown; '<' before one given before the swap
  // before it was shown (the compositor a frame ahead of the display).
  static char each[900];
  static int each_len = 0;
  const uint64_t now = frames_now_ms();
  if (!since) since = now;
  ++shown;
  queued += taken_ms - queued_ms;
  waited += now - taken_ms;
  event_waited += ready_ms - taken_ms;
  if (now - taken_ms > longest) longest = now - taken_ms;
  if (each_len < 880)
    each_len += snprintf(each + each_len, sizeof each - each_len, " %s%llu+%llu", queued_ms < last_shown ? "<" : "",
                         (unsigned long long)(last_queued ? queued_ms - last_queued : 0),
                         (unsigned long long)(now - queued_ms));
  last_queued = queued_ms, last_shown = now;
  if (now - since < 1000) return;
  logf("frames: %llu swaps in %llu ms; behind others %llu ms, for the picture %llu ms each (longest %llu), "
       "event wait %llu ms, present %llu ms;%s",
       (unsigned long long)shown, (unsigned long long)(now - since), (unsigned long long)(queued / shown),
       (unsigned long long)(waited / shown), (unsigned long long)longest,
       (unsigned long long)(event_waited / shown), (unsigned long long)((waited - event_waited) / shown), each);
  each_len = 0, each[0] = 0;
  since = now, shown = queued = waited = longest = event_waited = 0;
}

// Input and swap threads share only counters. An idle desktop is normal.
// Correlate repeated interaction without a completed swap, without logging
// pointer coordinates or typed text. No timer, lock or forced presentation.
struct DisplayProgress {
  std::atomic<uint64_t> submitted{0}, taken{0}, ready{0}, presented{0}, done{0};
  std::atomic<uint32_t> id{0}, releases{0};
} g_display_progress;

// Enabled only by the panel timing test. One writer (show_swaps) and one
// reader (pointer_from_host, under g_hid_lock). Sample completed swaps,
// including any in flight at the start, excluding those unfinished on up.
bool drag_timing() {
  static const bool enabled = getenv("MINE_TEST_DRAG_TIMING") != nullptr;
  return enabled;
}

struct DragTotals {
  uint64_t swaps, queued, event, present, release;
};
struct DragCounters {
  std::atomic<uint64_t> swaps{0}, queued{0}, event{0}, present{0}, release{0};
  DragTotals snapshot() const {
    return {swaps.load(std::memory_order_relaxed), queued.load(std::memory_order_relaxed),
            event.load(std::memory_order_relaxed), present.load(std::memory_order_relaxed),
            release.load(std::memory_order_relaxed)};
  }
} g_drag;
drag_meter::Timeline g_timeline;

void* show_swaps(void*) {
  uint64_t generation = 0;
  uint32_t movie_desktop = 0;
  std::vector<SwapEvent> shown;  // the signals of the swap on the glass
  bool settle = false;
  for (;;) {
    Swap swap;
    {
      std::unique_lock<std::mutex> hold(g_swaps_lock);
      while (g_swaps.empty()) {
        if (!settle) {
          g_swaps_changed.wait(hold);
        } else if (g_swaps_changed.wait_for(hold, std::chrono::milliseconds(100)) == std::cv_status::timeout) {
          // The last swap's picture is whole by now, where its event came before its copy.
          // (And one the GPU's host shows itself is read once it stands still, by a client
          // of the panel link that takes those: a tool's screenshot.)
          settle = false;
          hold.unlock();
          hostlink::changed(g_front_on_host.load());
          hold.lock();
        }
      }
      swap = std::move(g_swaps.front());
      g_swaps.pop_front();
    }
    if (swap.blank) {
      // The GPU's host shows the surface no longer, so the compositor may let go of it.
      movie_desktop = 0;
      if (g_front_on_host.exchange(false)) gpu::present_surface(0);
      continue;
    }
    auto& f = swap.timing;
    if (f.down) f.take = drag_meter::nanos(CLOCK_MONOTONIC);
    const uint64_t taken_ms = frames_now_ms();
    if (loader::macos_profile()) g_display_progress.taken.store(taken_ms, std::memory_order_relaxed);
    bool ready_for_upload = true;
    for (const SwapEvent& e : swap.waits)
      if (!gpu::event_wait(e.name, e.value, kSwapWaitMs)) {
        ready_for_upload = false;
        ILOG(kMissing, "framebuffer: swap %u is shown before its event %llu reached %llu", swap.id,
             (unsigned long long)e.name, (unsigned long long)e.value);
      }
    const bool measure = log_on(Log::kFrames);
    const bool desktop = loader::macos_profile();
    const uint64_t ready_ms = (measure || desktop) ? frames_now_ms() : 0;
    if (desktop) g_display_progress.ready.store(ready_ms, std::memory_order_relaxed);
    bool copied = false;
    if (f.down) f.ready = drag_meter::nanos(CLOCK_MONOTONIC);
    // Only the swapping thread changes the desktop generation. Separate
    // video presents reuse its GPU snapshot, never a released client buffer.
    const bool keep_video = swap.update_desktop && !swap.movie.id && movie_desktop;
    if (swap.surface) {
      ++generation;
      movie_desktop = 0;
    }
    bool composed = false;
    const uint32_t screen = swap.surface ? swap.surface : movie_desktop;
    auto& layer = swap.movie;
    if (screen && layer.id && ready_for_upload) {
      iosurface::Props props{};
      void* base = nullptr;
      if (iosurface::hold(layer.id, &props, &base)) {
        uint64_t video[13]{}, offset = 0;
        composed = iosurface::panel_offset(layer.id, props.alloc_size, &offset) &&
                   mac_video::describe(props, layer, offset, screen, generation, swap.surface != 0, video) &&
                   iosurface::cpu_reads(layer.id, true);
        if (composed) {
          present(swap.id, screen, true, &copied, f.down ? &f.panel : nullptr, video);
          if (swap.surface && copied) movie_desktop = screen;
        }
#if defined(__OHOS__) && !defined(NDEBUG)
        if ((swap.id % 24 == 0 || swap.surface) && getenv("MINE_TEST_PANEL_LAYERS"))
          ILOG(kLoad, "macOS layer video seq=%u screen=%u fmt=%08x planes=%u pitch=%llu/%llu bounds=%ux%u valid=%d copied=%d",
               swap.id, screen, props.pixel_format, props.plane_count,
               (unsigned long long)props.planes[0].bytes_per_row, (unsigned long long)props.planes[1].bytes_per_row,
               layer.src[2], layer.src[3], int(composed), int(copied));
#endif
        iosurface::unhold(layer.id);
      }
    }
    if (keep_video) {
      // The same underlay remains on the glass. Keep its host-owned image
      // while WindowServer changes only the desktop above it (e.g. controls).
      uint64_t retain[13]{};
      retain[0] = screen;
      retain[12] = (generation << 1) | 1;
      present(swap.id, screen, true, &copied, f.down ? &f.panel : nullptr, retain);
      if (copied) movie_desktop = screen;
    } else if (!composed && swap.surface) {
      present(swap.id, swap.surface, true, &copied, f.down ? &f.panel : nullptr);
    }
    if (f.down) f.returned = drag_meter::nanos(CLOCK_MONOTONIC);
    const uint64_t presented_ms = desktop ? frames_now_ms() : 0;
    if (desktop) g_display_progress.presented.store(presented_ms, std::memory_order_relaxed);
    if (measure) frames_note(taken_ms, swap.queued_ms, ready_ms);
    // The surfaces of the swap before are off the glass.
    for (const SwapEvent& e : shown) gpu::event_signal(e.name, e.value);
    shown = std::move(swap.signals);
    // And this swap's own, where the screen shows a copy of it the host's display made: a
    // phone's panel scans the surface out until the next swap, this one does not. The
    // compositor has two surfaces, and draws its next frame into the one the swap before
    // showed; freed only as this swap is shown, that frame could not start on the GPU until
    // this one's picture was whole, and the GPU stood idle between frames. Freed here, the
    // next frame is on the GPU's queue behind this one's.
    if (copied) {
      for (const SwapEvent& e : shown) gpu::event_signal(e.name, e.value);
      shown.clear();
    }
    if (loader::macos_profile()) {
      g_display_progress.releases.store(shown.size(), std::memory_order_relaxed);
      const uint64_t done_ms = frames_now_ms();
      g_display_progress.done.store(done_ms, std::memory_order_relaxed);
#if defined(__OHOS__) && !defined(NDEBUG)
      // Only the swap thread writes these samples. Keep boot and slow cases.
      static unsigned samples = 0;
      if (samples < 16 || (samples < 32 && done_ms - taken_ms >= 100)) {
        ++samples;
        ILOG(kLoad, "macOS panel swap id=%u surface=%u queued=%llu event=%llu present=%llu release=%llu held=%zu copied=%d",
             swap.id, screen, (unsigned long long)(taken_ms - swap.queued_ms),
             (unsigned long long)(ready_ms - taken_ms), (unsigned long long)(presented_ms - ready_ms),
             (unsigned long long)(done_ms - presented_ms), shown.size(), int(copied));
      }
#endif
      if (drag_timing()) {
        if (f.down) {
          f.done_work = drag_meter::ClientWork::sample(gpu::client_times());
          f.done = drag_meter::nanos(CLOCK_MONOTONIC);
          f.done_cpu = drag_meter::main_cpu(getpid());
          g_timeline.finish(f);
        }
        g_drag.queued.fetch_add(taken_ms - swap.queued_ms, std::memory_order_relaxed);
        g_drag.event.fetch_add(ready_ms - taken_ms, std::memory_order_relaxed);
        g_drag.present.fetch_add(presented_ms - ready_ms, std::memory_order_relaxed);
        g_drag.release.fetch_add(done_ms - presented_ms, std::memory_order_relaxed);
        g_drag.swaps.fetch_add(1, std::memory_order_relaxed);
      }
    }
    settle = true;
  }
  return nullptr;
}

// The panel is turned off: after the swaps given so far, it shows no surface.
void swaps_blank() {
  std::lock_guard<std::mutex> hold(g_swaps_lock);
  if (g_swaps_pid != getpid()) return;  // no swap of this process went to the GPU's host
  Swap blank;
  blank.blank = true;
  g_swaps.push_back(std::move(blank));
  g_swaps_changed.notify_one();
}

// The event a port of the caller's names in a swap's state: 0 where it is none of the GPU's.
uint64_t swap_event_name(uint32_t port) {
  uint64_t data = 0;
  if (!port || ipc::kobject_of(port, &data) != Kobj::kIoConnect || !(data & gpu::kEventPortTag)) return 0;
  return data & ~gpu::kEventPortTag;
}

void swap_end(Swap swap) {
  if (loader::macos_profile() && !swap.surface && !swap.movie.id && swap.waits.empty() && swap.signals.empty()) return;
  std::unique_lock<std::mutex> hold(g_swaps_lock);
  if (g_swaps_pid != getpid()) {
    // No thread of this process shows swaps (yet, or it was a fork's parent's).
    if (!loader::macos_profile() && swap.waits.empty() && swap.signals.empty()) {
      hold.unlock();
      if (swap.surface) present(swap.id, swap.surface);
      return;
    }
    g_swaps.clear();
    pthread_t thread;
    if (create_host_thread(&thread, nullptr, show_swaps, nullptr) != 0) {
      logf("ikernel: no thread for the display's swaps (errno %d)", errno);
      hold.unlock();
      if (swap.surface) present(swap.id, swap.surface);
      return;
    }
    pthread_detach(thread);
    g_swaps_pid = getpid();
  }
  swap.queued_ms = frames_now_ms();
  if (loader::macos_profile()) {
    if (drag_timing() && g_timeline.active.load())
      swap.timing = g_timeline.submit(swap.id, swap.surface, drag_meter::nanos(CLOCK_MONOTONIC));
    g_display_progress.id.store(swap.id, std::memory_order_relaxed);
    g_display_progress.submitted.store(swap.queued_ms, std::memory_order_relaxed);
  }
  // On macOS eventless swaps may outrun presentation. Retain the newest
  // pending frame, never coalesce swaps that own a wait or release signal.
  if (loader::macos_profile() && !g_swaps.empty() && !g_swaps.back().blank &&
      swap.surface && !swap.update_desktop && !g_swaps.back().update_desktop &&
      !swap.movie.id && !g_swaps.back().movie.id && swap.waits.empty() && swap.signals.empty() &&
      g_swaps.back().waits.empty() && g_swaps.back().signals.empty())
    g_swaps.back() = std::move(swap);
  else
    g_swaps.push_back(std::move(swap));
  g_swaps_changed.notify_all();
}

}  // namespace

// Fork takes a coherent snapshot of process-local containers. A newly
// spawned task starts without the parent's user clients. Shared GPU
// events use tagged kobjects and do not live in either container.
pid_t fork_clients(pid_t (*run)()) {
  std::unique_lock registry(g_registry_lock);
  std::unique_lock clients(g_clients.lock);
  std::unique_lock creds(mac_credentials().lock);
  const pid_t pid = run();
  if (!pid) {
    creds.release();
    clients.release();
    registry.release();
  }
  return pid;
}

void reset_after_fork() {
  new (&g_registry_lock) std::mutex();
  g_clients.reset();
  new (&mac_credentials().lock) std::mutex();
  mac_credentials().contexts.clear();
  // Held, perhaps, by a thread that is not here; the swaps in it are the parent's to show.
  new (&g_swaps_lock) std::mutex();
  new (&g_swaps_changed) std::condition_variable();
  g_swaps.clear();
  g_swaps_pid = 0;
}

namespace {

// ---- input: the touch sensor and the buttons -------------------------------------------------
//
// IOHIDEventServices, as IOHIDFamily's event drivers are to user space: the client
// (IOHIDEventServicePlugin in the HID event system, backboardd) opens a user client of
// type 'esuc', maps the service's event queue (an IODataQueue) and gives a port that is
// sent a message when the queue goes from empty to not. Each queue entry is one
// IOHIDEvent with its children as IOHIDEventCreateWithBytes reads it from a queue: per
// event a header (u64 timestamp, u64 sender, u32 options, u32 attribute length, u32
// event count) and its data, a child after its parent (tests/guest/hidparse.c checks the
// layout against the firmware). What happens to the sensor and the buttons comes from
// the host over the panel link.

constexpr uint32_t kHidEventServiceClientType = 0x65737563;  // 'esuc'
constexpr uint32_t kHidQueueBytes = 0x10000;                // the whole mapping
// IODataQueueMemory: u32 queueSize, u32 head, u32 tail, entries (u32 size, data). After
// the queue an IODataQueueAppendix (u32 version, mach_msg_header_t) the client ignores.
constexpr uint32_t kHidQueueSize = kHidQueueBytes - 12 - 28;
constexpr uint32_t kUsagePageConsumer = 0x0C, kUsagePageDigitizer = 0x0D;

struct HidService {
  int node = -1;
  uint32_t usage_page = 0;
  uint32_t usage = 0;
  uint32_t* queue = nullptr;     // mapped in the guest (this process is its only client)
  uint32_t notify_port = 0;      // the client's receive right, by name
  uint32_t traced_events = 0;
};
std::mutex g_hid_lock;
std::vector<HidService> g_hid;   // the services with a client
struct { bool down, from_edge; int source; float x, y; } g_fingers[5];

// The service of a node (made on first use), or of a usage page. Lock held.
HidService* hid_service(int node) {
  for (auto& h : g_hid)
    if (h.node == node) return &h;
  HidService h;
  h.node = node;
  if (const Value* v = g_nodes[node].props.get("PrimaryUsagePage")) h.usage_page = static_cast<uint32_t>(v->num);
  if (const Value* v = g_nodes[node].props.get("PrimaryUsage")) h.usage = static_cast<uint32_t>(v->num);
  g_hid.push_back(h);
  return &g_hid.back();
}

HidService* hid_service_for_page(uint32_t page, uint32_t usage = 0) {
  for (auto& h : g_hid)
    if (h.usage_page == page && (!usage || h.usage == usage)) return &h;
  return nullptr;
}

uint64_t mach_time_now() { return commpage::absolute_time(); }

// The mach time of a moment of the host's monotonic clock, for an input event that says
// when it happened (0, or a time that cannot be one: now). Never before the one given
// last: an event queue's times do not go back. Lock held.
uint64_t g_input_time = 0;
uint64_t mach_time_of(uint64_t host_ns) {
  uint64_t at = mach_time_now();
  if (host_ns) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now_ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
    const uint64_t rate = commpage::frequency();
    // An app that was held up hands on what it has late: a quarter of a second is believed.
    if (host_ns <= now_ns && now_ns - host_ns < 250000000ull) at -= (now_ns - host_ns) * rate / 1000000000ull;
  }
  if (at < g_input_time) at = g_input_time;
  g_input_time = at;
  return at;
}

// --log frames: once a second while a finger moves, how its samples were spaced as they
// arrived and as the times they carry say (the link's 'IDTM'): how many came within a
// millisecond of the one before, and the longest gap. Lock held.
void touches_note(uint64_t arrived, uint64_t stamped) {
  static uint64_t since = 0, moves = 0, last[2], close[2], longest[2];
  const uint64_t rate = commpage::frequency();
  const uint64_t at[2] = {arrived, stamped};
  if (moves && arrived - last[0] > rate / 4) moves = 0;  // another touch: its first sample has no gap
  if (!moves) since = arrived, close[0] = close[1] = longest[0] = longest[1] = 0;
  for (int k = 0; k < 2; ++k) {
    const uint64_t gap = moves ? (at[k] - last[k]) * 1000000 / rate : 0;  // microseconds
    if (moves && gap < 1000) ++close[k];
    if (gap > longest[k]) longest[k] = gap;
    last[k] = at[k];
  }
  ++moves;
  if (arrived - since < rate) return;
  logf("touches: %llu moves in %llu ms; as they arrived %llu within 1 ms of the one before, longest gap %.1f ms; "
       "by their times %llu, %.1f ms",
       (unsigned long long)moves, (unsigned long long)((arrived - since) * 1000 / rate), (unsigned long long)close[0],
       longest[0] / 1000.0, (unsigned long long)close[1], longest[1] / 1000.0);
  moves = 0;
}

// IOSharedDataQueue::enqueue. Lock held.
bool hid_enqueue(HidService& d, const void* data, uint32_t size, uint32_t* pending = nullptr) {
  if (!d.queue) return false;
  uint32_t head = __atomic_load_n(&d.queue[1], __ATOMIC_ACQUIRE);
  uint32_t tail = __atomic_load_n(&d.queue[2], __ATOMIC_ACQUIRE);
  uint8_t* entries = reinterpret_cast<uint8_t*>(d.queue + 3);
  if (pending) *pending = tail >= head ? tail - head : kHidQueueSize - head + tail;
  uint32_t entry = size + 4, new_tail;
  if (tail >= head) {
    if (tail + entry <= kHidQueueSize) {
      memcpy(entries + tail, &size, 4);
      memcpy(entries + tail + 4, data, size);
      new_tail = tail + entry;
    } else if (head > entry) {  // wraps: the size at the old tail tells the reader so
      memcpy(entries, &size, 4);
      if (kHidQueueSize - tail >= 4) memcpy(entries + tail, &size, 4);
      memcpy(entries + 4, data, size);
      new_tail = entry;
    } else {
      return false;  // full: the event is lost
    }
  } else if (head - tail > entry) {
    memcpy(entries + tail, &size, 4);
    memcpy(entries + tail + 4, data, size);
    new_tail = tail + entry;
  } else {
    return false;
  }
  __atomic_store_n(&d.queue[2], new_tail, __ATOMIC_RELEASE);
  const bool notify = tail == __atomic_load_n(&d.queue[1], __ATOMIC_ACQUIRE) && d.notify_port;
  uint64_t result = 0;
  if (notify) {
    // Data available: an empty message to the notification port.
    uint32_t msg[6] = {20 /*MAKE_SEND*/, 24, d.notify_port, 0, 0, 0};
    result = ipc::kernel_send(d.notify_port, 20, reinterpret_cast<const uint8_t*>(msg), sizeof msg);
  }
  if (loader::macos_profile() && log_on(Log::kFrames) && d.traced_events < 2) {
    ++d.traced_events;
    logf("macOS HID %s: queued %u bytes, head %u tail %u -> %u, notify %u result %#llx",
         g_nodes[d.node].name.c_str(), size, head, tail, new_tail, notify,
         static_cast<unsigned long long>(result));
  }
  return true;
}

struct HidEventHeader {
  uint64_t timestamp, sender;
  uint32_t options, attribute_length, event_count;
} __attribute__((packed));

struct HidDigitizerEventData {  // IOHIDDigitizerEventData, 160 bytes
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  double x, y, z;  // 0..1 across the surface
  uint32_t transducer_index, transducer_type, identity, event_mask, child_event_mask, button_mask;
  double tip_pressure, barrel_pressure, twist;
  uint32_t orientation_type, pad;
  double quality, density, irregularity, major_radius, minor_radius, accuracy;
  uint32_t generation, will_update_mask, did_update_mask, pad2;
};
static_assert(sizeof(HidDigitizerEventData) == 160);

struct HidKeyboardEventData {  // IOHIDKeyboardEventData, 32 bytes
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  uint16_t usage_page, usage;
  uint32_t down, flags, press_count;
};
static_assert(sizeof(HidKeyboardEventData) == 32);

struct HidPointerEventData {
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  double x, y, z;
  uint32_t buttons, pad;
};
static_assert(sizeof(HidPointerEventData) == 48);

constexpr uint32_t kHidOptAbsolute = 1;

void note_display_input(HidService& service) {
  if (!service.queue || !log_on(Log::kLoad)) return;
  static uint64_t last_done, first, logged;
  static unsigned count;
  const auto& d = g_display_progress;
  const uint64_t done = d.done.load(std::memory_order_relaxed);
  const uint64_t now = frames_now_ms();
  if (!done || last_done != done) {
    last_done = done;
    first = now;
    count = 1;
    return;
  }
  if (++count < 2 || now - first < 2000 || now - logged < 3000) return;
  logged = now;
  auto age = [now](const std::atomic<uint64_t>& stamp) {
    const auto t = stamp.load(std::memory_order_relaxed);
    return static_cast<unsigned long long>(t && t < now ? now - t : 0);
  };
  logf("macOS HID display idle pid %d presses %u swap %u ms submitted %llu taken %llu ready %llu presented %llu done %llu retained %u queue %u/%u",
       getpid(), count, d.id.load(), age(d.submitted), age(d.taken), age(d.ready), age(d.presented), age(d.done),
       d.releases.load(), __atomic_load_n(&service.queue[1], __ATOMIC_ACQUIRE),
       __atomic_load_n(&service.queue[2], __ATOMIC_ACQUIRE));
}

struct HidButtonEventData {
  uint32_t size, type, options;
  uint8_t depth, reserved[3];
  uint32_t buttons, pressure;  // 16.16 fixed point, unlike pointer coordinates
  uint8_t number, state, pad[2];
  uint32_t clicks;
};
static_assert(sizeof(HidButtonEventData) == 32);

struct HidPointerReport {
  HidEventHeader header;
  HidPointerEventData event;
  struct Child {
    HidEventHeader header;
    HidButtonEventData button;
  } __attribute__((packed)) children[3];
} __attribute__((packed));
static_assert(offsetof(HidPointerReport, children) == 76);
static_assert(sizeof(HidPointerReport::Child) == 60);

struct {
  int source = -1;
  float x = 0, y = 0;
  uint32_t buttons = 0;
} g_pointer;

// Store no input payload. Peak is the unread ring extent in bytes before
// enqueue, including wrap padding. Never wait for the reader or the display.
void drag_input(uint32_t buttons, uint32_t changed, uint32_t pending, bool enqueued, bool disconnected) {
  static struct DragInput {
    uint64_t down, first, last, gap;
    unsigned moves, lost, peak;
    DragTotals begin;
    gpu::ClientTimes client;
  } drag{};
  const uint64_t now = frames_now_ms();
  if (buttons && changed == buttons) {
    drag = {};
    drag_meter::meter.main.store(0, std::memory_order_release);
    drag.down = now;
  }
  if (!drag.down) return;
  if (!enqueued) ++drag.lost;
  drag.peak = std::max(drag.peak, pending);
  if (buttons && !changed) {
    if (!drag.moves) {
      drag.first = now;
      drag.begin = g_drag.snapshot();
      drag.client = gpu::client_times();
      g_timeline.start(drag.down);
      drag_meter::meter.begin(getpid());
    } else {
      drag.gap = std::max(drag.gap, now - drag.last);
    }
    ++drag.moves;
    if (enqueued) g_timeline.enqueue(drag.moves,drag_meter::nanos(CLOCK_MONOTONIC));
    drag.last = now;
  }
  if (buttons) return;
  if (drag.moves) {
    drag_meter::Stats st{};
    const bool have_main = drag_meter::meter.end(st);
    const auto end = g_drag.snapshot();
    const drag_meter::Frame* previous=nullptr;
    g_timeline.stop([&](const drag_meter::Frame& f) {
      // Match by consecutive host swap numbers. IPC waits are clipped to
      // this wall interval only. CPU can overlap them and is not additive.
      const auto& history=drag_meter::meter.history;
      if (previous && have_main && history.covers(previous->done) && previous->panel[4] &&
          f.panel[4]==previous->panel[4]+1 && f.begin>previous->done &&
          previous->done_cpu && f.begin_cpu>=previous->done_cpu) {
        const auto w=history.between(previous->done,f.begin);
        const auto& a = previous->done_work;
        const auto& b = f.begin_work;
        char worker[128] = {};
        if (w.local.mode)
          snprintf(worker, sizeof worker, " worker %u %llu %llu %llu %llu %llu",w.local.mode,
                   (unsigned long long)w.local.prior, (unsigned long long)w.local.in_call,
                   (unsigned long long)w.local.since_return, (unsigned long long)w.local.wall,
                   (unsigned long long)w.local.cpu);
        char local[96] = {};
        if (w.local.sampled)
          snprintf(local, sizeof local, " self %llu %llu %llu %llu",
                   (unsigned long long)w.local.until_send, (unsigned long long)w.local.lock_wait,
                   (unsigned long long)w.local.inside, (unsigned long long)w.local.after);
        char work[128] = {};
        if (b.covers(a))
          snprintf(work, sizeof work, " client %llu %llu %llu %llu",
                   (unsigned long long)(b.calls-a.calls), (unsigned long long)(b.us-a.us),
                   (unsigned long long)(b.batches-a.batches), (unsigned long long)(b.batch_us-a.batch_us));
        logf("macOS drag gap pid %d down %llu swap %u previous %u ns %llu %llu %llu %llu count %u peak %llu sender %d id %u timers %u %llu %llu%s%s%s",
             getpid(), (unsigned long long)f.down, f.swap, previous->swap,
             (unsigned long long)(f.begin-previous->done), (unsigned long long)(f.begin_cpu-previous->done_cpu),
             (unsigned long long)w.before, (unsigned long long)w.after, w.count,
             (unsigned long long)w.longest,w.sender,w.id,w.timers,
             (unsigned long long)w.timer_wait,(unsigned long long)w.timer_late,local,worker,work);
      }
      previous=&f;
      logf("macOS drag frame pid %d down %llu move %u swap %u surface %u ns %llu %llu %llu %llu %llu %llu begin %llu panel %llu %llu %llu %llu %llu",
           getpid(), (unsigned long long)f.down, f.move, f.swap, f.surface,
           (unsigned long long)f.input, (unsigned long long)f.submit, (unsigned long long)f.take,
           (unsigned long long)f.ready, (unsigned long long)f.returned, (unsigned long long)f.done,
           (unsigned long long)f.begin, (unsigned long long)f.panel[0], (unsigned long long)f.panel[1],
           (unsigned long long)f.panel[2], (unsigned long long)f.panel[3], (unsigned long long)f.panel[4]);
    });
    const auto& b = drag.begin;
    const auto t = gpu::client_times();
    const auto& c = drag.client;
    logf("macOS drag pid %d down %llu first %llu last %llu up %llu moves %u gap %llu peak %u lost %u "
         "disconnect %d swaps %llu queued %llu event %llu present %llu release %llu "
         "methods %llu method_us %llu batches %llu batch_us %llu waits %llu wait_us %llu other %llu other_us %llu",
         getpid(), (unsigned long long)drag.down, (unsigned long long)drag.first,
         (unsigned long long)drag.last, (unsigned long long)now, drag.moves,
         (unsigned long long)drag.gap, drag.peak, drag.lost, disconnected,
         (unsigned long long)(end.swaps - b.swaps), (unsigned long long)(end.queued - b.queued),
         (unsigned long long)(end.event - b.event), (unsigned long long)(end.present - b.present),
         (unsigned long long)(end.release - b.release),
         (unsigned long long)(t.methods - c.methods), (unsigned long long)(t.method_us - c.method_us),
         (unsigned long long)(t.batches - c.batches), (unsigned long long)(t.batch_us - c.batch_us),
         (unsigned long long)(t.waits - c.waits), (unsigned long long)(t.wait_us - c.wait_us),
         (unsigned long long)(t.other - c.other), (unsigned long long)(t.other_us - c.other_us));
    if (have_main) {
      using namespace drag_meter;
      const auto calls = [&](Kind k) { return (unsigned long long)st.count[k]; };
      const auto micros = [&](Kind k) { return (unsigned long long)st.ns[k] / 1000; };
      logf("macOS drag main pid %d down %llu first %llu up %llu cpu_us %llu "
           "send %llu/%llu recv %llu/%llu rpc %llu/%llu wait %llu/%llu io %llu/%llu "
           "mach %llu/%llu bsd %llu/%llu protect %llu/%llu max %llu/%llu copy %llu/%llu "
           "limits %llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu "
           "wake %llu/%llu timeout %llu/%llu longest %d/%llu",
           getpid(), (unsigned long long)drag.down, (unsigned long long)drag.first,
           (unsigned long long)now, (unsigned long long)st.cpu_ns / 1000,
           calls(Send), micros(Send), calls(Receive), micros(Receive), calls(Rpc), micros(Rpc),
           calls(Wait), micros(Wait), calls(IO), micros(IO), calls(Mach), micros(Mach),
           calls(Bsd), micros(Bsd), calls(Protect), micros(Protect), calls(Maximum), micros(Maximum),
           calls(Copy), micros(Copy),
           (unsigned long long)st.limits[0], (unsigned long long)st.limits[1],
           (unsigned long long)st.limits[2], (unsigned long long)st.limits[3],
           (unsigned long long)st.limits[4], (unsigned long long)st.limits[5],
           (unsigned long long)st.limits[6], (unsigned long long)st.limits[7],
           calls(Wake), micros(Wake), calls(TimedOut), micros(TimedOut),
           st.longest_call, (unsigned long long)st.longest_ns / 1000);
      // One bounded record after release. No port names, payloads or
      // per-message logging in the IPC critical section.
      auto& a = st.arrivals;
      std::sort(a.slots, a.slots + 24, [](const Delivery& x, const Delivery& y) {
        return x.total() > y.total();
      });
      char summary[304]{};
      size_t used = 0;
      for (auto& d : a.slots) {
        if (!d.count) continue;
        int n = snprintf(summary + used, sizeof summary - used, " %d/%u/%u/%llu/%llu",
                         d.sender, d.id, d.count, (unsigned long long)d.before / 1000,
                         (unsigned long long)d.after / 1000);
        if (n > 0 && size_t(n) < sizeof summary - used) {
          used += n;
        } else {
          summary[used] = 0;
          a.missing += d.count;
          a.missing_ns += d.total();
        }
      }
      logf("macOS drag IPC pid %d down %llu first %llu up %llu guest %d other %u/%llu%s",
           getpid(), (unsigned long long)drag.down, (unsigned long long)drag.first,
           (unsigned long long)now, proc::self_pid(), a.missing,
           (unsigned long long)a.missing_ns / 1000, summary);
    }
  }
  drag = {};
}

// A relative scroll is a separate event on the current mouse service.
// The desktop queue uses signed 16.16 axes even with a double-precision
// absolute pointer. See the synthetic serialization in hid_report_probe.c.
struct HidWheelReport {
  HidEventHeader header;
  uint32_t size, type, options, depth_reserved;
  int32_t x, y, z;
} __attribute__((packed));
static_assert(sizeof(HidWheelReport) == 56);

void pointer_from_host(HidService& service, const hostlink::Input& in) {
  const bool disconnected = in.kind == hostlink::Input::kDisconnected;
  uint32_t buttons = 0;
  if (disconnected) {
    if (in.source != g_pointer.source) return;
    if (!g_pointer.buttons) { g_pointer = {}; return; }
  } else {
    if (g_pointer.buttons && g_pointer.source != in.source) return;
    if (!(in.x >= 0 && in.x <= 1 && in.y >= 0 && in.y <= 1)) return;
    // Scroll packets never own a button transition or release a drag.
    if (in.b && (in.a & 7) != g_pointer.buttons) return;
    if (g_pointer.source != in.source) g_pointer = {};
    g_pointer.source = in.source;
    g_pointer.x = in.x;
    g_pointer.y = in.y;
    buttons = in.a & 7;
  }
  const uint32_t changed = g_pointer.buttons ^ buttons;
  if (changed & buttons) note_display_input(service);
  HidPointerReport report{};
  const uint64_t now = mach_time_of(0);
  report.header.timestamp = now;
  report.header.sender = g_nodes[service.node].id;
  report.header.options = kHidOptAbsolute;
  report.header.event_count = 1;
  report.event.size = sizeof report.event;
  report.event.type = 17;  // kIOHIDEventTypePointer
  report.event.options = kHidOptAbsolute;
  report.event.x = g_pointer.x;
  report.event.y = g_pointer.y;
  report.event.buttons = buttons;
  uint32_t bytes = offsetof(HidPointerReport, children);
  for (unsigned i = 0; i < 3; ++i) {
    const unsigned bit = 1u << i;
    // Absolute input: WindowServer counts a button child as a click.
    // Report releases through the parent mask to avoid counting twice.
    if (!(changed & buttons & bit)) continue;
    // Queue format: each child has its own header and subtree count.
    auto& child = report.children[report.header.event_count - 1];
    child.header = report.header;
    child.header.event_count = 1;
    child.button.size = sizeof child.button;
    child.button.type = 2;  // kIOHIDEventTypeButton
    child.button.depth = 1;
    child.button.options = kHidOptAbsolute;
    child.button.buttons = buttons;
    child.button.pressure = 0x10000;
    child.button.number = i + 1;
    child.button.state = 1;
    child.button.clicks = 1;
    ++report.header.event_count;
    bytes += sizeof child;
  }
  g_pointer.buttons = buttons;
  if (disconnected) g_pointer = {};
  uint32_t pending = 0;
  const bool trace = drag_timing() && (buttons || changed);
  const bool sent = hid_enqueue(service, &report, bytes, trace ? &pending : nullptr);
  if (sent && (changed & buttons)) proc::desktop_action();
  if (trace) drag_input(buttons, changed, pending, sent, disconnected);
  if (sent && !disconnected && in.b) {
    HidWheelReport wheel{};
    wheel.header.timestamp = mach_time_of(0);
    wheel.header.sender = report.header.sender;
    wheel.header.event_count = 1;
    wheel.size = sizeof wheel - sizeof wheel.header;
    wheel.type = 6;  // kIOHIDEventTypeScroll
    wheel.x = static_cast<int16_t>(in.b) * 256;
    wheel.y = static_cast<int16_t>(in.b >> 16) * 256;
    hid_enqueue(service, &wheel, sizeof wheel, nullptr);
  }
}

// A touch becomes what a digitizer driver reports: a hand event (the collection) with one
// finger event per contact.
void touch_from_host(HidService& d, uint32_t finger, uint32_t phase, float x, float y, uint64_t time_ns) {
  if (finger >= 5 || phase > 3) return;
  auto& f = g_fingers[finger];
  if ((phase == 0) == f.down) return;  // a second down, or a move or up with no contact
  f.x = x < 0 ? 0 : x > 1 ? 1 : x;
  f.y = y < 0 ? 0 : y > 1 ? 1 : y;
  f.down = phase < 2;
  enum : uint32_t { kRange = 1, kTouch = 2, kPosition = 4, kCancel = 1u << 7, kFromEdgeTip = 1u << 11 };  // kIOHIDDigitizerEvent*
  constexpr uint32_t kOptRange = 1u << 16, kOptTouch = 1u << 17, kOptDisplayIntegrated = 1u << 19;
  constexpr uint32_t kDigitizer = 11, kHand = 3, kFinger = 2;
  uint32_t change = phase == 1 ? kPosition : (kRange | kTouch);
  // A contact that begins at the rim of the sensor is a finger coming in over the edge
  // of the glass; the sensor says so, and edge swipes (Home, Control Center, back) are
  // only recognized for touches that began that way. 2 mm of the panel count as the rim.
  constexpr float kRimX = 2.0f / 25.4f * kPanelPpi / kPanelWidth, kRimY = 2.0f / 25.4f * kPanelPpi / kPanelHeight;
  // The sensor keeps saying so for every report of that contact, to its lift: UIKit's edge pan
  // recognizers read the flag from each sample, and one that needs some travel before it
  // begins (the Home gesture from the bottom edge) fails on moves without it.
  if (phase == 0) f.from_edge = f.x < kRimX || f.x > 1 - kRimX || f.y < kRimY || f.y > 1 - kRimY;
  if (phase == 3) change |= kCancel;
  if (f.from_edge) change |= kFromEdgeTip;
  bool any = false;
  for (auto& g : g_fingers) any |= g.down;

  struct Element {
    HidEventHeader h;
    HidDigitizerEventData e;
  } __attribute__((packed));
  Element q[6] = {};
  HidEventHeader head{};
  const uint64_t arrived = mach_time_now();
  head.timestamp = mach_time_of(time_ns);
  if (phase == 1 && log_on(Log::kFrames)) touches_note(arrived, head.timestamp);
  head.sender = g_nodes[d.node].id;
  head.options = kHidOptAbsolute | (any ? kOptRange | kOptTouch : 0);
  HidDigitizerEventData hand{};
  hand.size = sizeof hand;
  hand.type = kDigitizer;
  hand.options = head.options | kOptDisplayIntegrated;
  hand.x = f.x;
  hand.y = f.y;
  hand.transducer_type = kHand;
  hand.event_mask = change & ~kFromEdgeTip;
  uint32_t n = 1;
  for (uint32_t k = 0; k < 5; ++k) {
    auto& g = g_fingers[k];
    bool changed = k == finger;
    if (!g.down && !changed) continue;
    HidDigitizerEventData e{};
    e.size = sizeof e;
    e.type = kDigitizer;
    e.options = kHidOptAbsolute | (g.down ? kOptRange | kOptTouch : 0);
    e.depth = 1;
    e.x = g.x;
    e.y = g.y;
    e.transducer_index = k + 1;
    e.transducer_type = kFinger;
    e.identity = k + 2;
    e.event_mask = changed ? change : 0;
    e.orientation_type = 2;  // quality: the values the firmware gives a finger event
    e.quality = e.density = e.irregularity = 1.0;
    e.major_radius = e.minor_radius = 5.0;
    hand.child_event_mask |= e.event_mask;
    q[n].h = head;
    q[n].h.options = e.options;
    q[n++].e = e;
  }
  q[0].h = head;
  q[0].e = hand;
  for (uint32_t k = 0; k < n; ++k) q[k].h.event_count = n;
  hid_enqueue(d, q, n * static_cast<uint32_t>(sizeof(Element)));
}

// A button is a key of the consumer page (0x30 power: the side button, 0xE9 and 0xEA
// volume), down or up.
void key_from_host(HidService& d, uint32_t usage_page, uint32_t usage, bool down) {
  struct {
    HidEventHeader h;
    HidKeyboardEventData e;
  } __attribute__((packed)) q{};
  q.h.timestamp = mach_time_of(0);
  q.h.sender = g_nodes[d.node].id;
  q.h.options = kHidOptAbsolute;
  q.h.event_count = 1;
  q.e.size = sizeof q.e;
  q.e.type = 3;  // keyboard
  q.e.options = kHidOptAbsolute;
  q.e.usage_page = static_cast<uint16_t>(usage_page);
  q.e.usage = static_cast<uint16_t>(usage);
  q.e.down = down;
  q.e.press_count = 1;
  if (hid_enqueue(d, &q, sizeof q) && down && usage_page==7) proc::desktop_action();
}

// Keep each key with the panel connection that pressed it. A window close
// can drop queued key-up packets before the socket has flushed.
int key_owner[256] = {};

void input_from_host(const hostlink::Input& in) {
  std::lock_guard<std::mutex> hold(g_hid_lock);
  if (loader::macos_profile() && (in.kind == hostlink::Input::kPointer || in.kind == hostlink::Input::kDisconnected)) {
    if (HidService* mouse = hid_service_for_page(kDesktopUsagePage, kMouseUsage))
      pointer_from_host(*mouse, in);
    if (in.kind == hostlink::Input::kDisconnected) {
      if (auto* keyboard = hid_service_for_page(kDesktopUsagePage, kKeyboardUsage)) {
        for (unsigned i = 1; i < 256; ++i) {
          if (key_owner[i] != in.source + 1) continue;
          key_owner[i] = 0;
          key_from_host(*keyboard, 7, i, false);
        }
      }
    }
  }
  if (in.kind == hostlink::Input::kTouch || in.kind == hostlink::Input::kDisconnected) {
    HidService* d = hid_service_for_page(kUsagePageDigitizer);
    if (!d) return;
    if (in.kind == hostlink::Input::kDisconnected) {
      for (uint32_t i = 0; i < 5; ++i) {
        auto& f = g_fingers[i];
        if (f.down && f.source == in.source) touch_from_host(*d, i, 3, f.x, f.y, 0);
      }
      return;
    }
    if (in.a >= 5) return;
    auto& f = g_fingers[in.a];
    if (in.b == 0) {
      // A new panel may already be taking input while the old connection is closing.
      if (f.down) touch_from_host(*d, in.a, 3, f.x, f.y, in.time_ns);
      f.source = in.source;
    } else if (f.source != in.source) return;
    touch_from_host(*d, in.a, in.b, in.x, in.y, in.time_ns);
  } else if (in.kind == hostlink::Input::kKey) {
    const uint32_t page = in.a >> 16;
    // A keyboard's application collection is on Generic Desktop, while its
    // key usages are on the Keyboard/Keypad page.
    const bool keyboard = loader::macos_profile() && page == 0x07;
    const uint32_t collection = keyboard ? kDesktopUsagePage : kUsagePageConsumer;
    if (HidService* d = hid_service_for_page(collection, keyboard ? kKeyboardUsage : 0)) {
      const uint32_t usage = in.a & 0xffff;
      if (keyboard) {
        if (!usage || usage >= 256) return;
        int& owner = key_owner[usage];
        if (in.b ? owner != 0 : owner != in.source + 1) return;
        owner = in.b ? in.source + 1 : 0;
      }
      key_from_host(*d, page, usage, in.b != 0);
    }
  }
}

// User clients: services that accept io_connect_method without doing anything need a
// class name here; the rest answer kIOReturnUnsupported.
// Accepting clients answer success with zeroed outputs of the sizes asked for.
bool accepting(const std::string& cls) {
  return cls == "AppleMobileFileIntegrity" || cls == "IOKitDiagnostics" || cls == "AppleSEPManager" ||
         cls == "AppleKeyStore" || cls == "IOPMrootDomain" || cls == "IOMobileFramebufferShim";
}

// The layout properties of an IOSurface creation dictionary.
uint64_t num_of(const Value& d, const char* key) {
  const Value* v = d.get(key);
  return v && v->t == Value::kNumber ? v->num : 0;
}

int32_t surface_props(const std::string& ser, iosurface::Props* p) {
  Value d;
  if (!parse_matching(ser, &d) || d.t != Value::kDict) return kIOReturnBadArgument;
  // IOSurfaceAddress requests the caller's existing storage. Our allocator
  // only creates new pages. Returning success here gives Core Image a blank
  // source. Let it upload to an ordinary GPU surface instead. Never follow
  // a guest address or substitute a one-time copy for a shared mapping.
  if (const auto* address = d.get("IOSurfaceAddress")) {
    if (address->t != Value::kNumber) return kIOReturnBadArgument;
    if (address->num) return kIOReturnUnsupported;
  }
  *p = {};
  p->width = num_of(d, "IOSurfaceWidth");
  p->height = num_of(d, "IOSurfaceHeight");
  p->bytes_per_row = num_of(d, "IOSurfaceBytesPerRow");
  p->alloc_size = num_of(d, "IOSurfaceAllocSize");
  p->pixel_format = static_cast<uint32_t>(num_of(d, "IOSurfacePixelFormat"));
  p->cache_mode = static_cast<uint32_t>(num_of(d, "IOSurfaceCacheMode"));
  p->bytes_per_element = static_cast<uint16_t>(num_of(d, "IOSurfaceBytesPerElement"));
  p->element_width = static_cast<uint8_t>(num_of(d, "IOSurfaceElementWidth"));
  p->element_height = static_cast<uint8_t>(num_of(d, "IOSurfaceElementHeight"));
  if (const Value* planes = d.get("IOSurfacePlaneInfo"); planes && planes->t == Value::kArray) {
    for (const Value& pl : planes->arr) {
      if (p->plane_count >= 4 || pl.t != Value::kDict) break;
      iosurface::Plane& o = p->planes[p->plane_count++];
      o.width = num_of(pl, "IOSurfacePlaneWidth");
      o.height = num_of(pl, "IOSurfacePlaneHeight");
      o.offset = num_of(pl, "IOSurfacePlaneOffset");
      o.bytes_per_row = num_of(pl, "IOSurfacePlaneBytesPerRow");
      o.size = num_of(pl, "IOSurfacePlaneSize");
      o.bytes_per_element = static_cast<uint16_t>(num_of(pl, "IOSurfacePlaneBytesPerElement"));
      o.element_width = static_cast<uint8_t>(num_of(pl, "IOSurfacePlaneElementWidth"));
      o.element_height = static_cast<uint8_t>(num_of(pl, "IOSurfacePlaneElementHeight"));
    }
  }
  return 0;
}

}  // namespace

bool disk_node(const char* name, bool* raw, uint32_t* rdev) {
  *raw = name[0] == 'r';
  if (*raw) ++name;
  if (strncmp(name, "disk", 4) != 0) return false;
  load();
  for (size_t index = 0; index < g_nodes.size(); ++index) {
    if (!published(static_cast<int>(index))) continue;
    const Node& n = g_nodes[index];
    // The media object: the node with the device number (drivers above it repeat the name).
    const Value* bsd = n.props.get("BSD Name");
    const Value* major = n.props.get("BSD Major");
    const Value* minor = n.props.get("BSD Minor");
    if (!bsd || bsd->s != name || !major || !minor) continue;
    *rdev = static_cast<uint32_t>(major->num << 24 | minor->num);
    return true;
  }
  return false;
}

void reap_clients() {
  // No IPC call with the client lock held. A newer connection in the
  // same port slot has a different token and cannot be detached here.
  unsigned removed = 0;
  for (auto key : g_clients.snapshot())
    if (!ipc::io_client_alive(key) && g_clients.detach(key)) ++removed;
#if defined(__OHOS__) && !defined(NDEBUG)
  if (removed && getenv("MINE_TEST_PORT_LIFECYCLE")) {
    static std::atomic<unsigned> total{};
    unsigned old = total.fetch_add(removed, std::memory_order_relaxed);
    if (!old || (old >> 6) != ((old + removed) >> 6))
      ILOG(kLoad, "macOS IOKit detached pid=%d abandoned=%u", proc::self_pid(), old + removed);
  }
#else
  (void)removed;
#endif
}

uint64_t user_client_trap(const uint64_t* a) {
  load();
  uint64_t data = 0;
  if (ipc::kobject_of(static_cast<uint32_t>(a[0]), &data) != Kobj::kIoConnect)
    return static_cast<uint32_t>(kIOReturnBadArgument);
  const auto client = g_clients.find(data);
  if (!client || static_cast<size_t>(client->node) >= g_nodes.size())
    return static_cast<uint32_t>(kIOReturnBadArgument);
  const std::string& cls = g_nodes[client->node].cls;
  if (cls == "IOSurfaceRoot") return iosurface::trap(static_cast<uint32_t>(a[1]), a + 2);
  ILOG(kMissing, "IOConnectTrap %s index %llu", cls.c_str(), (unsigned long long)a[1]);
  return static_cast<uint32_t>(kIOReturnUnsupported);
}

bool serve(Kobj kind, const Request& rq, ReplySpec& out) {
  load();
  // The registry is process local. A disk is created once per boot and
  // the shared publication can arrive after this process has loaded it.
  static std::atomic<bool> drive_properties = false;
  if (setup_drive >= 0 && setup_disk::active() && !drive_properties.load()) {
    static std::mutex init;
    std::lock_guard lock(init);
    if (!drive_properties.load()) {
      Value uuid;
      uuid.t = Value::kData;
      uuid.s = setup_disk::instance();
      g_nodes[setup_drive].props.dict.emplace_back("InstanceID", std::move(uuid));
      for (auto& [key, value] : g_nodes[setup_medium].props.dict)
        if (key == "Preferred Block Size") value.num = setup_disk::block_size();
      drive_properties.store(true);
    }
  }
  if (setup_disk::enabled() && macos_identity_observer &&
      !strcmp(macos_identity_observer, "diskimagesiod") && said_before(0xd1800000ull + rq.id) == false)
    ILOG(kLoad, "macOS setup disk daemon pid %d first IOKit request %d", proc::self_pid(), rq.id);
  // Acquire exactly once per call, before parsing any payload. The
  // close winner removes the entry before releasing its resources.
  std::shared_ptr<Connection> client;
  if (kind == Kobj::kIoConnect && !(rq.kobj_data & gpu::kEventPortTag)) {
    client = rq.id == 2816 ? g_clients.detach(rq.kobj_data) : g_clients.find(rq.kobj_data);
    if (client && static_cast<size_t>(client->node) >= g_nodes.size()) {
      out.ret = kIOReturnBadArgument;
      return true;
    }
  }
  Reader rd(rq);
  int node = kind == Kobj::kIoObject ? static_cast<int>(rq.kobj_data) : -1;
  if (node >= static_cast<int>(g_nodes.size())) node = -1;
  if (reject_registry_write(node, rq.id)) {
    out.ret = kIOReturnUnsupported;
    return true;
  }
  if (battery_node(node)) {
    // A stale send right must not expose a fabricated gauge. Property and
    // matching requests take their own complete snapshot below.
    switch (rq.id) {
      case 2805: case 2811: case 2812: case 2844: case 2855:
      case 2878: case 2879: case 2882: case 2888: case 2889: break;
      default:
        if (!published(node)) { out.ret = kIOReturnNoDevice; return true; }
    }
  }
  auto need_node = [&]() {
    if (node < 0) { out.ret = kIOReturnBadArgument; return false; }
    return true;
  };
  switch (rq.id) {
    case 2877: {  // io_server_version
      out.u64(0x0000000013480000ull);
      return true;
    }
    case 2800: {  // io_object_get_class
      if (kind == Kobj::kIoIterator) { out.cstr("IOUserIterator", 15); return true; }
      if (kind == Kobj::kIoConnect) { out.cstr("IOUserClient", 13); return true; }
      if (!need_node()) return true;
      const std::string& c = g_nodes[node].cls;
      out.cstr(c.c_str(), c.size() + 1);
      return true;
    }
    case 2801: {  // io_object_conforms_to
      std::string cls = rd.cstr();
      out.u32(node >= 0 && conforms(g_nodes[node], cls) ? 1 : 0);
      return true;
    }
    case 2860: {  // io_object_get_superclass(main, obj_name)
      std::string cls = rd.cstr();
      std::string sup;
      for (const auto& nd : g_nodes)
        for (size_t k = 0; k + 1 < nd.chain.size(); ++k)
          if (nd.chain[k] == cls) { sup = nd.chain[k + 1]; break; }
      if (sup.empty()) { out.ret = kIOReturnNotFound; return true; }
      out.cstr(sup.c_str(), sup.size() + 1);
      return true;
    }
    case 2802: {  // io_iterator_next
      int item = kind == Kobj::kIoIterator ? ipc::io_iterator_next(rq.kobj_data) : -1;
      while (battery_node(item) && !published(item))
        item = ipc::io_iterator_next(rq.kobj_data);
      out.ports.push_back(object_port(item));
      return true;
    }
    case 2803:  // io_iterator_reset
      if (kind != Kobj::kIoIterator || !ipc::io_iterator_reset(rq.kobj_data))
        out.ret = kIOReturnBadArgument;
      return true;
    case 2834:  // io_iterator_is_valid
      out.u32(kind == Kobj::kIoIterator && ipc::io_iterator_valid(rq.kobj_data));
      return true;
    case 2844: case 2882: {  // io_service_match_property_table(_bin): does this entry match?
      if (!need_node()) return true;
      std::string ms = rq.id == 2844 ? rd.cstr() : rd.inband();
      Value m;
      if (!parse_matching(ms, &m)) { out.ret = kIOReturnBadArgument; return true; }
      const bool match = matches(node, m);
#ifndef NDEBUG
      if (g_nodes[node].apfs_role && m.get("Content Hint") &&
          !said_before(0x4441505200000000ull + uint64_t(node)*2 + match))
        ILOG(kLoad, "macOS media probe pid=%d index=%u match=%d",
             proc::self_pid(), g_nodes[node].apfs_index, int(match));
#endif
      out.u32(match ? 1 : 0);
      return true;
    }
    case 2873: case 2804: case 2880: case 2881: {
      // get_matching_service(s): XML c_string (2873/2804) or binary inband (2880/2881)
      std::string ms = (rq.id == 2873 || rq.id == 2804) ? rd.cstr() : rd.inband();
      Value m;
      if (!parse_matching(ms, &m)) { out.ret = kIOReturnBadArgument; return true; }
      std::vector<int> found = match_all(m);
      if (setup_disk::active() && (m.get("IORegistryEntryID") ||
          (!found.empty() && (found[0] == setup_drive || found[0] == setup_medium))))
        ILOG(kLoad, "macOS setup disk match pid %d registry %d count %zu",
             proc::self_pid(), m.get("IORegistryEntryID") != nullptr, found.size());
      ILOG(kMissing, "IOKit match %s -> %zu", describe(m).c_str(), found.size());
      if (rq.id == 2873 || rq.id == 2880) out.ports.push_back(object_port(found.empty() ? -1 : found[0]));
      else out.ports.push_back(iterator_port(found));
      return true;
    }
    case 2883: case 2884: case 2849: case 2868: {  // io_service_add_notification(_bin, _64): current matches
      std::string type = rd.cstr();
      std::string ms = (rq.id == 2849 || rq.id == 2868) ? rd.cstr() : rd.inband();
      Value m;
      std::vector<int> found;
      if (parse_matching(ms, &m) && (type == "IOServiceFirstPublish" || type == "IOServicePublish" ||
                                     type == "IOServiceFirstMatch" || type == "IOServiceMatched"))
        found = match_all(m);
      if (const auto* provider=m.get("IOProviderClass"); provider &&
          (provider->s=="IOPMPowerSource" || provider->s==mac_battery::service))
        ILOG(kLoad,"macOS battery match pid=%d count=%zu",proc::self_pid(),found.size());
#ifndef NDEBUG
      if (const auto* provider = m.get("IOProviderClass"); provider && provider->s == "IOMedia")
        ILOG(kLoad, "macOS media notification %.64s count=%zu", type.c_str(), found.size());
#endif
      ILOG(kMissing, "IOKit notification %s %s -> %zu", type.c_str(), describe(m).c_str(), found.size());
      out.ports.push_back(iterator_port(found));
      return true;
    }
    case 2850: case 2869:  // io_service_add_interest_notification(_64)
      if (battery_node(node)) {
        uint64_t refs[8]{};
        if (!rd.general_interest(rq,refs)) { out.ret=kIOReturnBadArgument; return true; }
        out.interest=ipc::battery_interest(rq.ports[0],rq.remote,rq.kobj_data,refs);
        if (out.interest) out.ports.push_back(0);
        else out.ret=kIOReturnNoMemory;
        ILOG(kLoad,"macOS battery interest pid=%d registered=%d",proc::self_pid(),int(out.interest!=0));
        return true;
      }
      // The notification object: nothing here changes state, so it never fires. A null
      // object reads as a failure (IORegisterForSystemPower's callers give up).
      out.ports.push_back(iterator_port({}));
      return true;
    case 2809: {  // io_registry_entry_from_path
      std::string p = rd.cstr();
      int i = from_path(p);
      ILOG(kMissing, "IOKit path %s -> %d", p.c_str(), i);
      out.ports.push_back(object_port(i));
      return true;
    }
    case 2827:  // io_registry_get_root_entry
      out.ports.push_back(object_port(0));
      return true;
    case 2887: {  // io_device_tree_entry_exists_with_name
      std::string nm = rd.cstr();
      bool any = false;
      for (const auto& nd : g_nodes)
        if ((nd.planes & 2) && nd.name == nm) any = true;
      out.u32(any);
      return true;
    }
    case 2810: case 2843: {  // get_name(_in_plane)
      if (!need_node()) return true;
      const std::string& nm = g_nodes[node].name;
      out.cstr(nm.c_str(), nm.size() + 1);
      return true;
    }
    case 2854: {  // io_registry_entry_get_location_in_plane(plane): position among siblings
      if (!need_node()) return true;
      std::string plane = rd.cstr();
      int parent = g_nodes[node].parent;
      if (parent < 0) { out.ret = kIOReturnNotFound; return true; }
      std::vector<int> sib = children_in(parent, plane_bit(plane));
      size_t k = 0;
      while (k < sib.size() && sib[k] != node) ++k;
      char loc[16];
      snprintf(loc, sizeof loc, "%zu", k + 1);
      out.cstr(loc, strlen(loc) + 1);
      return true;
    }
    case 2826: {  // io_registry_entry_get_path(plane)
      if (!need_node()) return true;
      const std::string plane = rd.cstr();
      if (!(g_nodes[node].planes & plane_bit(plane))) { out.ret = kIOReturnNotFound; return true; }
      std::string p = path_of(node, plane);
      out.cstr(p.c_str(), p.size() + 1);
      return true;
    }
    case 2829: {  // io_registry_entry_in_plane
      std::string plane = rd.cstr();
      out.u32(node >= 0 && (g_nodes[node].planes & plane_bit(plane)) ? 1 : 0);
      return true;
    }
    case 2871:  // io_registry_entry_get_registry_entry_id
      out.u64(node >= 0 ? g_nodes[node].id : 0);
      return true;
    case 2813: case 2814: case 2833: case 2806: {
      // child / parent iterator (plane), create_iterator(plane, options), registry_create_iterator
      std::string plane = rd.cstr();
      int bit = plane_bit(plane);
      const uint32_t options = rq.id == 2813 ? 0u : rq.id == 2814 ? 2u : rd.u32();
      const int start = rq.id == 2806 ? (bit == 2 ? g_dt_root : 0) : node;
      auto items = registry_items(start, bit, options);
#ifndef NDEBUG
      if (start >= 0 && g_nodes[start].apfs_role && (options & 2) &&
          !said_before(0x4441504100000000ull + uint64_t(start) * 8 + (options & 3)))
        ILOG(kLoad, "macOS media parents %s options=%u count=%zu", g_nodes[start].name.c_str(), options, items.size());
#endif
      out.ports.push_back(iterator_port(items));
      return true;
    }
    case 2812: {  // io_registry_entry_get_property_bytes(name, dataCnt)
      if (!need_node()) return true;
      std::string nm = rd.cstr();
      uint32_t cap = rd.u32();
      Value snapshot;
      const Value* v = properties(node, snapshot).get(nm.c_str());
      std::string bytes;
      if (!v || !prop_bytes(*v, &bytes)) { out.ret = v ? kIOReturnBadArgument : kIOReturnNotFound; return true; }
      if (bytes.size() > cap) bytes.resize(cap);
      out.inband(bytes.data(), static_cast<uint32_t>(bytes.size()));
      return true;
    }
    case 2805: case 2879: case 2889: case 2855: {
      // get_property (XML, by name), get_property_bin(plane, name, options),
      // get_property_bin_buf(plane, name, options, buf, bufsize), get_property_recursively
      if (!need_node()) return true;
      std::string plane, nm;
      uint32_t options = 0;
      if (rq.id == 2805) {
        nm = rd.cstr();
      } else {
        plane = rd.cstr();
        nm = rd.cstr();
        options = rd.u32();
      }
      const Value* v = nullptr;
      Value snapshot;
      for (int c = node; c >= 0 && !v; c = (options & 2) ? g_nodes[c].parent : -1) {
        const auto& props = properties(c, snapshot);
        if (battery_node(c) && props.t != Value::kDict) { out.ret = kIOReturnNoDevice; return true; }
        v = props.get(nm.c_str());
      }
      // Once a process for each: the compositor asks its display for two of them (underrun,
      // IdleState) every few frames.
      if (log_on(Log::kMissing) &&
          (log_on(Log::kTrap) || !said_before(std::hash<std::string>()(nm) * 31 + static_cast<uint64_t>(node))))
        logf("IOKit property %s of %s: %s", nm.c_str(), g_nodes[node].name.c_str(), v ? "found" : "not found");
      if (!v) { out.ret = kIOReturnNotFound; return true; }
      std::vector<uint8_t> bytes;
      if (rq.id == 2805 || rq.id == 2855) {
        std::string x;
        xml(x, *v);
        bytes.assign(x.begin(), x.end());
        bytes.push_back(0);
      } else {
        bytes = serialize(*v);
      }
      if (rq.id == 2889) {
        uint64_t buf = rd.u64(), bufsize = rd.u64();
        if (buf && bufsize >= bytes.size()) {
          memcpy(reinterpret_cast<void*>(buf), bytes.data(), bytes.size());
          ool_reply(out, {});
          out.u64(bytes.size());
          out.u32(0);
          return true;
        }
        ool_reply(out, bytes);
        out.u64(0);
        out.u32(static_cast<uint32_t>(bytes.size()));
        return true;
      }
      ool_reply(out, bytes);
      out.u32(static_cast<uint32_t>(bytes.size()));
      return true;
    }
    case 2811: case 2878: case 2888: {  // get_properties (XML), _bin, _bin_buf(buf, bufsize)
      if (!need_node()) return true;
      Value all;
      const auto& props=properties(node,all);
      if (&props!=&all) all=props;
      if (battery_node(node) && all.t != Value::kDict) { out.ret = kIOReturnNoDevice; return true; }
      if (all.t != Value::kDict) all.t = Value::kDict;
      std::vector<uint8_t> bytes;
      if (rq.id == 2811) {
        std::string x;
        xml(x, all);
        bytes.assign(x.begin(), x.end());
        bytes.push_back(0);
      } else {
        bytes = serialize(all);
      }
      if (rq.id == 2888) {
        uint64_t buf = rd.u64(), bufsize = rd.u64();
        if (buf && bufsize >= bytes.size()) {
          memcpy(reinterpret_cast<void*>(buf), bytes.data(), bytes.size());
          ool_reply(out, {});
          out.u64(bytes.size());
          out.u32(0);
          return true;
        }
        ool_reply(out, bytes);
        out.u64(0);
        out.u32(static_cast<uint32_t>(bytes.size()));
        return true;
      }
      ool_reply(out, bytes);
      out.u32(static_cast<uint32_t>(bytes.size()));
      return true;
    }
    case 2863: {  // io_connect_map_memory_into_task(memory_type, task, address, size, flags)
      if (!client || rd.u32() != 0) {
        out.ret = kIOReturnUnsupported;
        return true;
      }
      Connection& connection = *client;
      if (g_nodes[connection.node].cls == "IOHIDSystem") {
        std::lock_guard guard(connection.resources);
        if (connection.type != 0 || !connection.hid_memory) {
          out.ret = static_cast<int32_t>(0xe00002cd);  // kIOReturnNotOpen
          return true;
        }
        out.u64(connection.hid_memory);
        out.u64(vm::round_up(sizeof(LegacyHidMemory)));
        return true;
      }
      if (!conforms(g_nodes[connection.node], "IOHIDEventService")) {
        out.ret = kIOReturnUnsupported;
        return true;
      }
      // The event queue.
      std::lock_guard<std::mutex> hold(g_hid_lock);
      HidService* h = hid_service(client->node);
      if (!h->queue) {
        uint64_t addr = 0;
        if (vm::map_anon(&addr, kHidQueueBytes, 0, 1 /*ANYWHERE*/, PROT_READ | PROT_WRITE) != 0) {
          out.ret = kIOReturnNoMemory;
          return true;
        }
        h->queue = reinterpret_cast<uint32_t*>(addr);
        h->queue[0] = kHidQueueSize;
        if (loader::macos_profile())
          ILOG(kLoad, "macOS HID %s: mapped queue", g_nodes[h->node].name.c_str());
      }
      out.u64(reinterpret_cast<uint64_t>(h->queue));
      out.u64(kHidQueueBytes);
      return true;
    }
    case 2864:  // io_connect_unmap_memory_from_task: the queue stays (one client, one mapping)
      return true;
    case 2818: case 2867:  // io_connect_set_notification_port(_64)(type, port, reference)
      if (client &&
          conforms(g_nodes[client->node], "IOHIDEventService")) {
        std::lock_guard<std::mutex> hold(g_hid_lock);
        HidService* h = hid_service(client->node);
        h->notify_port = rq.nports ? rq.ports[0] : 0;
        if (loader::macos_profile())
          ILOG(kLoad, "macOS HID %s: notification port %#x", g_nodes[h->node].name.c_str(), h->notify_port);
      }
      return true;
    case 2828: case 2821: case 2816: case 2832: case 2890: case 2851:
      // set_properties, connect_set_properties,
      // service_close, wait_quiet(_with_options), acknowledge_notification
      if (rq.id == 2828 || rq.id == 2821) out.u32(0);  // result
      return true;
    case 2831:  // io_service_get_busy_state
      out.u32(0);
      return true;
    case 2856:  // io_service_get_state: state, busy_state, accumulated_busy_time
      out.u64(0);
      out.u32(0);
      out.u64(0);
      return true;
    case 2862: {  // io_service_open_extended(owningTask, connect_type, ndr, properties)
      if (!need_node()) return true;
      uint32_t type = rd.u32();
      if (g_nodes[node].cls == "AppleDiskImagesController")
        ILOG(kLoad, "macOS setup storage controller open type %u", type);
      if (setup_drive >= 0 && (node == setup_drive || node == setup_medium || node == setup_driver))
        ILOG(kLoad, "macOS setup disk open pid %d class %s type %u", proc::self_pid(), g_nodes[node].cls.c_str(), type);
      ILOG(kMissing, "IOServiceOpen %s type %u", g_nodes[node].cls.c_str(), type);
      if (conforms(g_nodes[node], gpu::kServiceClass) && type == gpu::kEventClient) {
        // A shared event's port: no connection of this process's, an object every process
        // that is handed it reads the same.
        const uint64_t name = gpu::event_port_open();
        if (!name) { out.ret = kIOReturnUnsupported; return true; }
        out.ports.push_back(ipc::kobject_port(Kobj::kIoConnect, gpu::kEventPortTag | name));
        out.u32(0);  // result
        return true;
      }
      if (conforms(g_nodes[node], gpu::kServiceClass)) {
        if (int32_t r = gpu::open(type)) { out.ret = r; return true; }
      }
      if (g_nodes[node].cls == "IOHIDSystem" && type != 0 && type != 1) {
        out.ret = kIOReturnUnsupported;
        return true;
      }
      if (conforms(g_nodes[node], "IOHIDEventService")) {
        if (type != kHidEventServiceClientType) { out.ret = kIOReturnUnsupported; return true; }
        std::lock_guard<std::mutex> hold(g_hid_lock);
        hid_service(node);
        hostlink::set_input_sink(input_from_host);
        hostlink::start();
      }
      uint64_t handle;
      bool sweep;
      const uint32_t port = ipc::io_client_port(&handle, &sweep);
      if (sweep) reap_clients();
      if (!port || !g_clients.add(handle, node, type)) {
        if (port) ipc::port_deallocate(port);
        if (conforms(g_nodes[node], gpu::kServiceClass)) gpu::close(type);
        out.ret = kIOReturnNoMemory;
        return true;
      }
      out.ports.push_back(port);
      out.u32(0);  // result
      return true;
    }
    case 2820: {  // io_connect_add_client(connect_to)
      // The GPU bundle asks its own connection whether a port it was handed is a shared
      // event's port of the accelerator's, before it calls on it.
      uint64_t data = 0;
      const bool ours = client &&
                        client->type == gpu::kBundleClient &&
                        conforms(g_nodes[client->node], gpu::kServiceClass);
      if (!ours || !rq.nports || ipc::kobject_of(rq.ports[0], &data) != Kobj::kIoConnect ||
          !(data & gpu::kEventPortTag))
        out.ret = kIOReturnBadArgument;
      return true;
    }
    case 2817: {  // io_connect_get_service
      if (client)
        out.ports.push_back(object_port(client->node));
      else out.ret = kIOReturnBadArgument;
      return true;
    }
    case 2865: case 2866: {  // io_connect_method, io_connect_async_method
      // The GPU bundle's calls are every frame's: in the log only with the traps.
      const bool event_port = kind == Kobj::kIoConnect && (rq.kobj_data & gpu::kEventPortTag);
      const bool gpu_call = (event_port || (client &&
                                            client->type == gpu::kBundleClient &&
                                            conforms(g_nodes[client->node], gpu::kServiceClass))) &&
                            !log_on(Log::kTrap);
      if (!event_port && !client) {
        out.ret = kIOReturnBadArgument;
        return true;
      }
      const bool async = rq.id == 2866;
      std::array<uint64_t, 8> reference{};
      uint32_t reference_count = 0;
      if (async) {
        reference_count = rd.u32();
        if (reference_count > reference.size()) {
          out.ret = kIOReturnBadArgument;
          return true;
        }
        for (uint32_t k = 0; k < reference_count; ++k) reference[k] = rd.u64();
      }
      uint32_t selector = rd.u32();
      std::vector<uint64_t> scalars = rd.scalars();
      std::string inband = rd.inband();
      uint64_t ool_in = rd.u64(), ool_in_size = rd.u64();
      if (ool_in_size && !event_port &&
          (g_nodes[client->node].cls == "IOSurfaceRoot" ||
           g_nodes[client->node].cls == "AppleKeyStore" ||
           g_nodes[client->node].cls == "AppleCredentialManager")) {
        const bool is_surface = g_nodes[client->node].cls == "IOSurfaceRoot";
        const size_t limit =
            !is_surface ? (4u << 20) : (selector >= 9 && selector <= 11 ? (4u << 20) + 12 : (64u << 20));
        if (ool_in_size > limit || !vm::range_in_guest(ool_in, ool_in_size)) {
          out.ret = kIOReturnBadArgument;
          return true;
        }
        inband.resize(ool_in_size);
        if (copy_local(inband.data(), reinterpret_cast<const void*>(ool_in), ool_in_size) !=
            static_cast<ssize_t>(ool_in_size)) {
          out.ret = kIOReturnBadArgument;
          return true;
        }
      } else if (ool_in && ool_in_size && ool_in_size <= (64u << 20)) {
        inband.assign(reinterpret_cast<const char*>(ool_in), ool_in_size);
      }
      uint32_t inband_out = rd.u32(), scalar_out = rd.u32();
      // A struct output of more than 4096 bytes is written at ool_output, in the caller.
      uint64_t ool_addr = rd.u64();
      uint64_t ool_out = rd.u64();
      uint64_t ool_written = 0;
      if (event_port) {
        if (scalar_out > 16) scalar_out = 16;
        std::vector<uint64_t> oscal(scalar_out);
        int32_t r = gpu::event_method(rq.kobj_data & ~gpu::kEventPortTag, selector, scalars, oscal);
        if (r) {
          ILOG(kMissing, "GPU event port %llu method %u -> %#x",
               (unsigned long long)(rq.kobj_data & ~gpu::kEventPortTag), selector, r);
          out.ret = r;
          return true;
        }
        out.inband(nullptr, 0);
        out.u32(scalar_out);
        for (uint32_t k = 0; k < scalar_out; ++k) out.u64(oscal[k]);
        out.u64(0);  // ool_output_size
        return true;
      }
      Connection& cn = *client;
      const std::string& cls = g_nodes[cn.node].cls;
      if (setup_drive >= 0 && cn.node == setup_drive)
        ILOG(kLoad, "macOS setup disk service pid %d selector %u in %zu/%zu out %u/%u",
             proc::self_pid(), selector, scalars.size(), inband.size(), scalar_out, inband_out);
      if (cls == "AppleDiskImagesController") {
        ILOG(kLoad, "macOS setup storage type %u selector %u async %d in %zu/%zu out %u/%u/%llu",
             cn.type, selector, async, scalars.size(), inband.size(), scalar_out, inband_out,
             (unsigned long long)ool_out);
        if (selector == 0 && cn.type == 0 && !async && scalars.empty() && !scalar_out &&
            inband_out == 12 && !ool_out && setup_drive >= 0) {
          uint32_t created = 0;
          const int err = setup_disk::attach(inband, created);
          ILOG(kLoad, "macOS setup disk attach result %d created=%u", err, created);
          if (err) {
            out.ret = err == EBUSY ? static_cast<int32_t>(0xe00002d5) : kIOReturnUnsupported;
            return true;
          }
          uint8_t result[12] = {};
          memcpy(result, &g_nodes[setup_drive].id, 8);
          memcpy(result + 8, &created, 4);
          out.inband(result, sizeof result);
          out.u32(0);
          out.u64(0);
          return true;
        }
        out.ret = kIOReturnUnsupported;
        return true;
      }
      // So are the display's calls of a swap and IOSurface transaction list queries,
      // which the compositor calls four times a frame: seven calls a frame, a hundred and
      // fifty megabytes of log an hour at 120 frames a second.
      const bool frame_call = !log_on(Log::kTrap) &&
                              ((cls == "IOMobileFramebufferShim" && selector >= 4 && selector <= 6) ||
                               (cls == "IOSurfaceRoot" && selector == 58));
      // Keep Keychain / credential payloads and password sizes out of diagnostic logs.
      const bool credential = cls == "AppleCredentialManager";
      const bool redact_body =
          (cls == "AppleKeyStore" && (selector == 10 || selector == 11 || selector == 43)) ||
          credential;
      if (log_on(Log::kMissing) && !gpu_call && !frame_call) {
        if (!redact_body) {
          char hex[400] = {};
          uint32_t n = rq.size > 24 + 120 ? 120 : rq.size - 24;
          for (uint32_t k = 0; k < n; ++k) snprintf(hex + 3 * k, 4, "%02x ", rq.body[k]);
          logf("  io_connect_method body(%u): %s", rq.size, hex);
        }
        if (!credential)
          logf("IOConnectCall %s type %u selector %u (in %zu/%zu, out %u/%u/%llu)", cls.c_str(), cn.type,
               selector, scalars.size(), inband.size(), scalar_out, inband_out, (unsigned long long)ool_out);
      }
      if (inband_out > 4096) inband_out = 4096;
      if (scalar_out > 16) scalar_out = 16;
      std::vector<uint8_t> obytes(inband_out);
      std::vector<uint64_t> oscal(scalar_out);
      auto method_reply = [&](const uint8_t* data, uint32_t len, const std::vector<uint64_t>& sc) {
        out.inband(data, len);
        out.u32(static_cast<uint32_t>(sc.size()));
        for (uint64_t v : sc) out.u64(v);
        out.u64(ool_written);
      };
      if (cls == "AppleAPFSContainer" && selector == 9 && inband.size() >= 4 && inband_out >= 2) {
        // volume role (APFS_VOL_ROLE_*, u16) by 0-based APFS volume index
        uint32_t idx;
        memcpy(&idx, inband.data(), 4);
        uint16_t role;
        if (loader::macos_profile()) {
          if (!macos_volume_role(g_nodes[cn.node], idx, &role)) { out.ret = kIOReturnNotFound; return true; }
        } else {
          static const uint16_t kRoles[] = {0x1, 0x40, 0x10, 0x8, 0xC0, 0x100, 0x140};
          if (idx >= 7) { out.ret = kIOReturnNotFound; return true; }
          role = kRoles[idx];
        }
        memcpy(obytes.data(), &role, sizeof role);
      } else if (cls == "AppleAPFSContainer" && selector == 19 && inband.size() >= 4 && inband_out >= 2) {
        // APFSVolumeGetVEKState (APFS.framework -> FileProvider FPVolumeFPFSSupported):
        // 4-byte 0-based volume index -> 2-byte VEK state (0 = unencrypted / no VEK).
        uint32_t idx;
        memcpy(&idx, inband.data(), 4);
        bool found = false;
        if (loader::macos_profile()) {
          uint16_t role = 0;
          found = macos_volume_role(g_nodes[cn.node], idx, &role);
        } else {
          uint32_t vol_idx = 0;
          for (int child : g_nodes[cn.node].children) {
            if (child < 0 || static_cast<size_t>(child) >= g_nodes.size()) continue;
            if (g_nodes[child].cls != "AppleAPFSVolume") continue;
            if (vol_idx == idx) { found = true; break; }
            ++vol_idx;
          }
        }
        if (!found) { out.ret = kIOReturnNotFound; return true; }
        uint16_t state = 0;
        memcpy(obytes.data(), &state, sizeof state);
        inband_out = sizeof state;
      } else if (conforms(g_nodes[cn.node], gpu::kServiceClass)) {
        std::vector<uint8_t> so;
        int32_t r = gpu::method(cn.type, selector, scalars, inband, ool_addr && ool_out ? ool_out : inband_out,
                                oscal, so);
        if (r) {
          ILOG(kMissing, "GPU client %#x method %u -> %#x", cn.type, selector, r);
          out.ret = r;
          return true;
        }
        if (ool_addr && ool_out) {
          if (so.size() > ool_out || !vm::range_in_guest(ool_addr, so.size())) {
            out.ret = kIOReturnBadArgument;
            return true;
          }
          memcpy(reinterpret_cast<void*>(ool_addr), so.data(), so.size());
          ool_written = so.size();
          inband_out = 0;
        } else {
          obytes = so;
          inband_out = static_cast<uint32_t>(so.size());
        }
      } else if (cls == "IOSurfaceRoot" && async) {
        // Notification registrations (surface events for this client): accepted, never
        // fired.
        ILOG(kMissing, "IOSurface async method %u: accepted", selector);
      } else if (cls == "IOSurfaceRoot") {
        iosurface::Props props;
        if (selector == 0) {
          out.ret = surface_props(inband, &props);
          if (out.ret) return true;
        }
        std::vector<uint8_t> so;
        int32_t r = iosurface::method(selector, scalars, inband, selector == 0 ? &props : nullptr, oscal, so);
#if defined(__OHOS__) && !defined(NDEBUG)
        static const bool trace_layers = getenv("MINE_TEST_PANEL_LAYERS") != nullptr;
        if (trace_layers && r && !said_before(0x701000000ULL + selector))
          ILOG(kLoad, "macOS layer unsupported pid=%d selector=%u in=%zu/%zu out=%zu/%u kr=%#x",
               getpid(), selector, scalars.size(), inband.size(), oscal.size(), inband_out, unsigned(r));
#endif
        if (r) {
          if (!frame_call) ILOG(kMissing, "IOSurface method %u -> %#x", selector, r);
          out.ret = r;
          return true;
        }
        out.ret = surface_output(selector, so, ool_addr, ool_out, ool_written, obytes, inband_out);
        if (out.ret) return true;
      } else if (cls == "IOMobileFramebufferShim") {
        const bool macos = loader::macos_profile();
        const bool small = macos && getenv("MINE_MACOS_PANEL_SMALL");
        const uint32_t width = macos ? (small ? 1536 : kMacPanelWidth) : kPanelWidth;
        const uint32_t height = macos ? (small ? 1024 : kMacPanelHeight) : kPanelHeight;
        const uint32_t ppi = macos ? (small ? kMacPanelPpi * 4 / 5 : kMacPanelPpi) : kPanelPpi;
        if (selector == 8 && scalar_out >= 2) {  // GetDisplaySize
          oscal[0] = width;
          oscal[1] = height;
        } else if (selector == 28 && scalar_out >= 1) {  // GetDotPitch
          oscal[0] = ppi;
        } else if (selector == 29 && inband_out >= 8) {  // GetDisplayArea: mm, two floats
          float mm[2] = {width * 25.4f / ppi, height * 25.4f / ppi};
          memcpy(obytes.data(), mm, 8);
        } else if (selector == 12 && !scalars.empty()) {  // RequestPowerChange(on)
          g_panel_on = scalars[0] != 0;
          hostlink::power(g_panel_on);
          if (!g_panel_on) swaps_blank();
        } else if (selector == 25 && scalar_out >= 1) {  // GetPowerState
          oscal[0] = g_panel_on;
        } else if (selector == 4 && scalar_out >= 1) {  // SwapBegin -> swap id
          static std::atomic<uint32_t> swap_id{0};
          oscal[0] = ++swap_id;
          if (macos && drag_timing() && g_timeline.active.load()) {
            const auto now = drag_meter::nanos(CLOCK_MONOTONIC);
            const auto cpu = drag_meter::main_cpu(getpid());
            g_timeline.begin(oscal[0], now, cpu, drag_meter::ClientWork::sample(gpu::client_times()));
          }
        } else if (selector == 5 && inband.size() >= 0xac) {  // SwapEnd(swap state)
          uint32_t ids[5];
          memcpy(ids, inband.data() + 0x98, sizeof ids);
          // Keep startup IPC visible during continuous desktop compositing.
          if (log_on(Log::kMissing) && (!macos || (ids[0] % 120) == 1)) {
            // The whole state, as non-zero 32-bit words (to learn its layout).
            char line[1024];
            int n = 0;
            for (size_t o = 0; o + 4 <= inband.size() && n < 980; o += 4) {
              uint32_t v;
              memcpy(&v, inband.data() + o, 4);
              if (v) n += snprintf(line + n, sizeof line - n, "%zx:%x ", o, v);
            }
            logf("  SwapEnd state: %s", line);
          }
          // The state IOMobileFramebuffer.framework builds between SwapBegin and SwapEnd:
          // the swap id at 0x98, then the IOSurface id of each of the 4 layers.
          // Where it names events (its 5 slots of them: the value to wait for at 0x50 and
          // the value to signal at 0x78, 8 bytes each; the two events' ports at 0x2a8 and
          // 0x2bc, 4 bytes each), the swap is shown once those it waits on are there.
          Swap swap;
          swap.id = ids[0];
          if (macos) {
            // A secondary surface can be a small cursor or the full desktop
            // covering a separate YUV plane. Never promote a cursor to the screen.
            swap.surface = ids[1];
#if defined(__OHOS__)
            if (!ids[1] && ids[3] && !ids[4] && inband.size() >= 0x13c) {
              swap.movie.id = ids[3];
              swap.movie.width = width;
              swap.movie.height = height;
              memcpy(swap.movie.src, inband.data() + 0xcc, sizeof swap.movie.src);
              memcpy(swap.movie.dst, inband.data() + 0x12c, sizeof swap.movie.dst);
            }
            if (!ids[1] && ids[2] && !ids[4] && inband.size() >= 0x12c) {
              // A cursor can use this slot too. Check destination geometry
              // before mapping it, then check its actual storage.
              uint32_t rect[4];
              memcpy(rect, inband.data() + 0x11c, sizeof rect);
              if (!rect[0] && !rect[1] && rect[2] == width && rect[3] == height) {
                iosurface::Props props{};
                void* base = nullptr;
                if (iosurface::hold(ids[2], &props, &base)) {
                  if (props.width == width && props.height == height && props.bytes_per_element == 4 &&
                      props.plane_count <= 1) {
                    swap.surface = ids[2];
                    swap.update_desktop = true;
                  }
                  iosurface::unhold(ids[2]);
                }
              }
            }
#endif
#if defined(__OHOS__) && !defined(NDEBUG)
            static const bool layers = getenv("MINE_TEST_PANEL_LAYERS") != nullptr;
            if (layers) {
              static std::atomic<unsigned> primary{0}, secondary{0}, empty{0};
              // The rectangles immediately after the layer IDs. Do not log
              // frame bytes, port names or any guest pointers.
              if ((ids[3] || ids[4]) && (ids[2] || (ids[0] & 31) == 1) && inband.size() >= 0x160) {
                char record[600]{};
                size_t pos = 0;
                for (size_t at = 0xac; at < 0x160 && pos + 24 < sizeof record; at += 4) {
                  uint32_t v;
                  memcpy(&v, inband.data() + at, 4);
                  if (v) pos += snprintf(record + pos, sizeof record - pos, " %zx=%x", at, v);
                }
                ILOG(kLoad, "macOS layer bounds seq=%u chosen=%u%s", ids[0], swap.surface, record);
              }
              if (ids[1]) ++primary;
              else if (ids[2] || ids[3] || ids[4]) ++secondary;
              else ++empty;
              if ((ids[0] & 7) == 0 || ids[3] || ids[4])
                ILOG(kLoad, "macOS layer swap pid=%d seq=%u ids=%u/%u/%u/%u totals=%u/%u/%u",
                     getpid(), ids[0], ids[1], ids[2], ids[3], ids[4],
                     primary.load(), secondary.load(), empty.load());
            }
#endif
            if (log_on(Log::kFrames) && (ids[0] <= 4 || ids[0] % 240 == 0))
              logf("macOS layers swap %u primary %u cursor %u extra %u %u", ids[0], ids[1], ids[2], ids[3], ids[4]);
          } else {
            for (int layer = 1; layer <= 4 && !swap.surface; ++layer) swap.surface = ids[layer];
          }
          if (inband.size() >= 0x2d0) {
            for (int slot = 0; slot < 5; ++slot) {
              uint32_t ports[2];
              uint64_t values[2];
              memcpy(&ports[0], inband.data() + 0x2a8 + 4 * slot, 4);
              memcpy(&ports[1], inband.data() + 0x2bc + 4 * slot, 4);
              memcpy(&values[0], inband.data() + 0x50 + 8 * slot, 8);
              memcpy(&values[1], inband.data() + 0x78 + 8 * slot, 8);
              if (uint64_t name = swap_event_name(ports[0])) swap.waits.push_back({name, values[0]});
              if (uint64_t name = swap_event_name(ports[1])) swap.signals.push_back({name, values[1]});
            }
          }
          swap_end(std::move(swap));
        }
      } else if (cls == "AppleKeyStore" && selector == 7 && scalar_out >= 1) {
        // aks_get_lock_state(handle) -> keybag state bits: locked 1, no passcode set 2,
        // has been unlocked since boot 4.
        oscal[0] = 2 | 4;
      } else if (cls == "AppleKeyStore" && selector == 10) {
        // aks_wrap_key(handle, class, [flags]; inband=key) -> wrapped key, class.
        const int32_t handle = !scalars.empty() ? static_cast<int32_t>(scalars[0]) : 0;
        const uint32_t cls_id = scalars.size() > 1 ? static_cast<uint32_t>(scalars[1]) : 0;
        std::vector<uint8_t> wrapped;
        const int32_t r = aks::wrap_key(handle, cls_id,
                                        reinterpret_cast<const uint8_t*>(inband.data()),
                                        inband.size(), wrapped);
        if (r) { out.ret = r; return true; }
        if (inband_out < wrapped.size()) { out.ret = kIOReturnNoSpace; return true; }
        inband_out = static_cast<uint32_t>(wrapped.size());
        obytes.assign(wrapped.begin(), wrapped.end());
        if (scalar_out >= 1) oscal[0] = cls_id;
      } else if (cls == "AppleKeyStore" && selector == 11) {
        // aks_unwrap_key(handle, class; inband=wrapped) -> key
        const int32_t handle = !scalars.empty() ? static_cast<int32_t>(scalars[0]) : 0;
        const uint32_t cls_wanted = scalars.size() > 1 ? static_cast<uint32_t>(scalars[1]) : 0;
        std::vector<uint8_t> plain;
        const int32_t r = aks::unwrap_key(handle, cls_wanted,
                                          reinterpret_cast<const uint8_t*>(inband.data()),
                                          inband.size(), plain);
        if (r) { out.ret = r; return true; }
        if (inband_out < plain.size()) {
          aks::crypto::secure_zero(plain.data(), plain.size());
          out.ret = kIOReturnNoSpace;
          return true;
        }
        method_reply(plain.data(), static_cast<uint32_t>(plain.size()), oscal);
        aks::crypto::secure_zero(plain.data(), plain.size());
        return true;
      } else if (cls == "AppleKeyStore" && (selector == 17 || selector == 35)) {
        // aks_get_device_state / aks_get_extended_device_state: DER SET {"sls": 3 (disabled)}.
        constexpr uint8_t state[] = {0x31, 10, 0x30, 8, 0x0c, 3, 's', 'l', 's', 0x02, 1, 3};
        if (scalars.size() != 1 || !inband.empty() || scalar_out != 0) {
          out.ret = kIOReturnBadArgument;
          return true;
        }
        if (inband_out < sizeof state) { out.ret = kIOReturnNoSpace; return true; }
        inband_out = sizeof state;
        memcpy(obytes.data(), state, sizeof state);
      } else if (cls == "AppleKeyStore" && selector == 43) {
        // aks_ref_key_* multiplexer: scalar[0] is the keybag handle, input struct is a DER
        // dictionary with operation "o", output struct (often 32 KiB OOL) is DER-encoded.
        if (async) { out.ret = kIOReturnUnsupported; return true; }
        if (scalars.size() != 1 || inband.empty() || scalar_out != 0) {
          out.ret = kIOReturnBadArgument;
          return true;
        }
        std::vector<uint8_t> resp;
        std::string op_name;
        const int32_t r = aks::ref_key_method(
            static_cast<int32_t>(scalars[0]),
            reinterpret_cast<const uint8_t*>(inband.data()), inband.size(), resp,
            aks::default_random, nullptr, &op_name);
        if (r) {
          ILOG(kMissing, "AppleKeyStore ref_key op=%s -> %#x (in %zu)",
               op_name.empty() ? "?" : op_name.c_str(), r, inband.size());
          out.ret = r;
          return true;
        }
        if (ool_out) {
          if (!ool_addr) {
            aks::crypto::secure_zero(resp.data(), resp.size());
            out.ret = kIOReturnBadArgument;
            return true;
          }
          if (resp.size() > ool_out) {
            aks::crypto::secure_zero(resp.data(), resp.size());
            out.ret = kIOReturnNoSpace;
            return true;
          }
          if (!resp.empty() &&
              (!vm::range_in_guest(ool_addr, resp.size()) ||
               copy_local(reinterpret_cast<void*>(ool_addr), resp.data(), resp.size()) !=
                   static_cast<ssize_t>(resp.size()))) {
            aks::crypto::secure_zero(resp.data(), resp.size());
            out.ret = kIOReturnBadArgument;
            return true;
          }
          ool_written = resp.size();
          inband_out = 0;
        } else {
          if (resp.size() > inband_out) {
            aks::crypto::secure_zero(resp.data(), resp.size());
            out.ret = kIOReturnNoSpace;
            return true;
          }
          method_reply(resp.data(), static_cast<uint32_t>(resp.size()), oscal);
          aks::crypto::secure_zero(resp.data(), resp.size());
          return true;
        }
        aks::crypto::secure_zero(resp.data(), resp.size());
      } else if (cls == "AppleCredentialManager") {
        ILOG(kMissing, "ACM command %#x, selector %u",
             inband.size() > 4 ? static_cast<uint8_t>(inband[4]) : 0, selector);
        const bool mac = loader::macos_profile();
        const bool command = selector == 0 && inband.size() >= 8 && !memcmp(inband.data(), "DRCS", 4);
        if (command && mac) {
          MacCredentials& creds = mac_credentials();
          std::lock_guard<std::mutex> hold(creds.lock);
          std::vector<uint8_t> answer;
          const auto served = creds.contexts.serve(
              reinterpret_cast<const uint8_t*>(inband.data()), inband.size(), inband_out, answer,
              [](const std::string& password) {
                const bool ok = mac_admin_password(password);
                ILOG(kLoad, "iokit: the credential manager %s a password", ok ? "takes" : "refuses");
                return ok;
              });
          if (served == acm::Contexts::Answer::kNoRoom) { out.ret = kIOReturnNoSpace; return true; }
          if (served == acm::Contexts::Answer::kDone) {
            method_reply(answer.data(), static_cast<uint32_t>(answer.size()), oscal);
            aks::crypto::secure_zero(answer.data(), answer.size());
            return true;
          }
        }
        if (selector == 2 && scalar_out >= 1) {
          oscal[0] = 0;
        } else if (command &&
                   (static_cast<uint8_t>(inband[4]) == 0x24 || static_cast<uint8_t>(inband[4]) == 0x34)) {
          if (inband_out < 21) { out.ret = kIOReturnBadArgument; return true; }
          inband_out = 21;
          obytes.assign(21, 0);
          if (mac) {
            if (!aks::default_random(obytes.data(), 16)) { out.ret = kIOReturnNoResources; return true; }
            uint8_t seed[acm::kSeedSize];
            if (!aks::default_random(seed, sizeof seed)) { out.ret = kIOReturnNoResources; return true; }
            MacCredentials& creds = mac_credentials();
            std::lock_guard<std::mutex> hold(creds.lock);
            creds.contexts.add(obytes.data(), seed);
            aks::crypto::secure_zero(seed, sizeof seed);
          } else {
            if (!g_acm) { out.ret = kIOReturnNoResources; return true; }
            shm::Hold hold(g_acm->lock);
            if (!aks::default_random(obytes.data(), 16) ||
                !g_acm->contexts.create(obytes.data(), proc::self_pid())) {
              out.ret = kIOReturnNoResources;
              return true;
            }
          }
        } else if (command) {
          switch (static_cast<uint8_t>(inband[4])) {
            case 0x02:
              if (!mac && g_acm) {
                shm::Hold hold(g_acm->lock);
                g_acm->contexts.remove(inband.data(), inband.size(), proc::self_pid());
              }
              inband_out = 0;
              break;
            case 0x13:
              if (!mac) {
                if (!g_acm) { out.ret = kIOReturnNotFound; return true; }
                shm::Hold hold(g_acm->lock);
                if (!g_acm->contexts.export_id(inband.data(), inband.size(), proc::self_pid())) {
                  out.ret = kIOReturnNotFound;
                  return true;
                }
              }
              inband_out = 0;
              break;
            case 0x05: case 0x06: case 0x09:
              inband_out = 0;
              break;
            case 0x16:
              if (!mac) { out.ret = kIOReturnUnsupported; return true; }
              inband_out = 0;
              break;
            case 0x12: case 0x25: {
              bool non_zero = false;
              if (!acm::external_form_request(inband.data(), inband.size(), non_zero)) {
                out.ret = kIOReturnBadArgument;
                return true;
              }
              const uint32_t need = static_cast<uint8_t>(inband[4]) == 0x25 ? 9u : 5u;
              if (inband_out < need) { out.ret = kIOReturnNoSpace; return true; }
              inband_out = need;
              obytes.assign(inband_out, 0);
              const uint32_t valid = non_zero ? 1u : 0u;
              memcpy(obytes.data(), &valid, 4);
              if (need == 9u && non_zero) {
                const uint32_t tracking = 1u;
                memcpy(obytes.data() + 5, &tracking, 4);
              }
              break;
            }
            case 0x28: case 0x29: {
              const bool write = static_cast<uint8_t>(inband[4]) == 0x28;
              if (mac) {
                if (write) { out.ret = kIOReturnUnsupported; return true; }
                if (inband_out < 4) { out.ret = kIOReturnNoSpace; return true; }
                inband_out = 4;
                obytes.assign(4, 0);
                break;
              }
              if (!g_acm) { out.ret = kIOReturnNoResources; return true; }
              acm::DataReply result;
              {
                shm::Hold hold(g_acm->lock);
                const int32_t pid = proc::self_pid();
                result = write ? g_acm->contexts.set_empty(inband.data(), inband.size(), pid)
                               : g_acm->contexts.read(inband.data(), inband.size(), obytes.data(),
                                                      inband_out, aks::default_random, pid);
              }
              switch (result) {
                case acm::DataReply::kInvalid: out.ret = kIOReturnBadArgument; return true;
                case acm::DataReply::kMissing: out.ret = kIOReturnNotFound; return true;
                case acm::DataReply::kNoSpace: out.ret = kIOReturnNoSpace; return true;
                case acm::DataReply::kRandomError: out.ret = kIOReturnNoResources; return true;
                case acm::DataReply::kOk:
                  if (write) {
                    inband_out = 0;
                    break;
                  }
                  method_reply(obytes.data(), inband_out, oscal);
                  aks::crypto::secure_zero(obytes.data(), inband_out);
                  return true;
                case acm::DataReply::kOther:
                  if (write) { out.ret = kIOReturnUnsupported; return true; }
                  if (inband_out < 4) { out.ret = kIOReturnNoSpace; return true; }
                  inband_out = 4;
                  obytes.assign(4, 0);
                  break;
              }
              break;
            }
            case 0x19:
              if (acm::absent_env_variable(inband.data(), inband.size())) {
                out.ret = kIOReturnNotFound;
                return true;
              }
              if (inband_out < 4) { out.ret = kIOReturnNoSpace; return true; }
              inband_out = 4;
              obytes.assign(4, 0);
              break;
            case 0x03: {
              if (!acm::device_owner_policy(inband.data(), inband.size())) {
                out.ret = kIOReturnUnsupported;
                return true;
              }
              if (inband_out < sizeof acm::kUnsatisfiedPasscode) {
                out.ret = kIOReturnNoSpace;
                return true;
              }
              inband_out = sizeof acm::kUnsatisfiedPasscode;
              obytes.assign(inband_out, 0);
              memcpy(obytes.data(), acm::kUnsatisfiedPasscode, inband_out);
              break;
            }
            case 0x0b: case 0x20: {
              const uint8_t cmd = static_cast<uint8_t>(inband[4]);
              const auto verdict =
                  acm::verify_acl_constraint(inband.data(), inband.size(), cmd == 0x20);
              if (verdict == acm::AclVerdict::kInvalid) {
                ILOG(kMissing, "ACM command %#x: invalid ACL request (%zu bytes)", cmd, inband.size());
                out.ret = kIOReturnBadArgument;
                return true;
              }
              const uint32_t* words = acm::kUnsatisfiedPasscode;
              uint32_t bytes = static_cast<uint32_t>(sizeof acm::kUnsatisfiedPasscode);
              if (verdict == acm::AclVerdict::kSatisfied) {
                words = acm::kSatisfiedEmpty;
                bytes = static_cast<uint32_t>(sizeof acm::kSatisfiedEmpty);
              } else if (verdict == acm::AclVerdict::kUnsatisfiedDenied) {
                words = acm::kUnsatisfiedEmpty;
                bytes = static_cast<uint32_t>(sizeof acm::kUnsatisfiedEmpty);
              }
              if (inband_out < bytes) { out.ret = kIOReturnNoSpace; return true; }
              inband_out = bytes;
              obytes.assign(inband_out, 0);
              memcpy(obytes.data(), words, inband_out);
              break;
            }
            case 0x33: {
              uint32_t length = 0;
              if (!acm::sep_control(inband.data(), inband.size(), length)) {
                out.ret = kIOReturnBadArgument;
                return true;
              }
              ILOG(kMissing, "ACM SEPControl: %zu bytes in, %u data bytes out", inband.size(), length);
              if (inband_out < 4 + length) { out.ret = kIOReturnNoSpace; return true; }
              inband_out = 4 + length;
              obytes.assign(inband_out, 0);
              memcpy(obytes.data(), &length, 4);
              break;
            }
            default:
              out.ret = kIOReturnUnsupported;
              return true;
          }
        } else {
          out.ret = kIOReturnUnsupported;
          return true;
        }
      } else if (cls == "IOPMrootDomain" && selector == 17 && scalar_out >= 1) {
        // kPMRequestIdleSleepRevert -> bool (1 = awake / revert succeeded).
        // powerd calls this in IOPMAssertionDeclareSystemActivityWithProperties;
        // returning 0 makes powerd report systemState=1 (sleeping), causing
        // SWSystemActivityAssertion (BKBootUIPresenter, BacklightServices) to
        // hang waiting for the next wake instead of activating immediately.
        oscal[0] = 1;
      } else if (cls == "IOTimeSyncDaemonService" && cn.type == 42) {
        std::lock_guard guard(cn.resources);
        if (selector != 0) { out.ret = kIOReturnUnsupported; return true; }
        if (!inband.empty() || inband_out || ool_out) {
          out.ret = kIOReturnBadArgument;
          return true;
        }
        // Type 42 registers the daemon's callback and the guest processes it
        // represents. The local clock has no external devices producing events.
        if (async) {
          if (scalars.size() != 1 || scalars[0] != 2 || scalar_out ||
              reference_count != reference.size() || rq.nports != 1 ||
              ipc::port_mod_refs(rq.ports[0], 0, 1) != 0) {
            out.ret = kIOReturnBadArgument;
            return true;
          }
          if (cn.timesync_wake_port) ipc::port_deallocate(cn.timesync_wake_port);
          cn.timesync_wake_port = rq.ports[0];
          cn.timesync_reference = reference;
        } else {
          if (scalars.size() != 2 || scalars[0] > 1 || scalars[1] > INT32_MAX ||
              scalar_out != (scalars[0] == 0 ? 1u : 0u) || !cn.timesync_wake_port) {
            out.ret = kIOReturnBadArgument;
            return true;
          }
          const auto pid = static_cast<int32_t>(scalars[1]);
          auto& registered = cn.timesync_processes;
          auto it = std::find(registered.begin(), registered.end(), pid);
          if (scalars[0] == 1) {
            if (it != registered.end()) registered.erase(it);
          } else {
            if (proc::task_of_pid(pid) < 0) { out.ret = kIOReturnNotFound; return true; }
            oscal[0] = it != registered.end();
            if (!oscal[0]) registered.push_back(pid);
            ILOG(kLoad, "guest TimeSync registered pid %d", pid);
          }
        }
      } else if (cls == "IOHIDSystem" && cn.type == 0) {
        std::lock_guard guard(cn.resources);
        if (selector > 2) { out.ret = kIOReturnUnsupported; return true; }
        if (scalars.size() != 1 || scalar_out || inband_out || !inband.empty()) {
          out.ret = kIOReturnBadArgument;
          return true;
        }
        if (selector == 0) {
          if (!cn.hid_memory) out.ret = allocate_legacy_hid(cn);
          if (out.ret) return true;
        } else if (selector == 1) {
          cn.hid_events_enabled = scalars[0] != 0;
        } else {
          cn.hid_cursor_enabled = scalars[0] != 0;
        }
      } else if (conforms(g_nodes[cn.node], "IOHIDEventService")) {
        // IOHIDEventServiceUserClient: 0 open(options), 1 close. Nothing here answers
        // copyEvent or takes element values.
        if (selector > 1) { out.ret = kIOReturnUnsupported; return true; }
      } else if (!accepting(cls)) {
        out.ret = kIOReturnUnsupported;
        return true;
      }
      method_reply(obytes.data(), inband_out, oscal);
      return true;
    }
    default:
      ILOG(kMissing, "IOKit routine %u on kobject %d", rq.id, static_cast<int>(kind));
      return false;
  }
  (void)kIOReturnUnsupported;
  (void)kIOReturnNoDevice;
}

void init() {
  g_acm = shm::make<AcmState>();
}

void init_aks(const char* root, const char* scratch) {
  bool created = false;
  if (aks::init_master_key(root, scratch, aks::default_random, &created)) {
    ILOG(kLoad, "iokit: AKS master key %s", created ? "created" : "loaded");
  } else {
    logf("ikernel: AKS master key unavailable (errno %d)", errno);
  }
}

}  // namespace idroid::iokit
