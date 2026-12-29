// SPDX-License-Identifier: GPL-3.0-or-later

// Transmutes XML plist entitlements (0xfade7171) into Apple CoreEntitlements DER format
// (0xfade7172) when a Mach-O signature carries XML entitlements without a DER slot.
// Matches XNU csops_internal / AMFI behavior so Security.framework's
// SecTaskCopyValueForEntitlement sees entitlements (keychain-access-groups, app groups,
// CloudKit, etc.) on third-party binaries signed without an explicit DER blob.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace idroid::trap::codesign_der {

namespace detail {

constexpr unsigned kMaxDepth = 16;
constexpr size_t kMaxNodes = 1024;
constexpr size_t kMaxStr = 65536;
constexpr size_t kMaxDerBlob = 1u << 20;

struct Val {
  enum Kind : uint8_t { kBool, kInt, kString, kArray, kDict } kind = kBool;
  bool b = false;
  int64_t i = 0;
  std::string s;
  std::vector<Val> arr;
  std::vector<std::pair<std::string, Val>> dict;
};

struct Cursor {
  const char* p;
  size_t pos;
  size_t len;
  size_t nodes;
};

inline bool is_ws(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

inline bool is_name_char(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
         c == '-' || c == '_';
}

inline bool skip_misc(Cursor& x) {
  for (;;) {
    while (x.pos < x.len && is_ws(x.p[x.pos])) ++x.pos;
    if (x.pos + 4 <= x.len && memcmp(x.p + x.pos, "<!--", 4) == 0) {
      x.pos += 4;
      while (x.pos + 3 <= x.len && memcmp(x.p + x.pos, "-->", 3) != 0) ++x.pos;
      if (x.pos + 3 > x.len) return false;
      x.pos += 3;
      continue;
    }
    if (x.pos + 2 <= x.len && memcmp(x.p + x.pos, "<?", 2) == 0) {
      x.pos += 2;
      while (x.pos + 2 <= x.len && memcmp(x.p + x.pos, "?>", 2) != 0) ++x.pos;
      if (x.pos + 2 > x.len) return false;
      x.pos += 2;
      continue;
    }
    if (x.pos + 9 <= x.len && memcmp(x.p + x.pos, "<!DOCTYPE", 9) == 0) {
      x.pos += 9;
      unsigned bracket = 0;
      char quote = 0;
      while (x.pos < x.len) {
        const char c = x.p[x.pos++];
        if (quote) {
          if (c == quote) quote = 0;
        } else if (c == '\'' || c == '"') {
          quote = c;
        } else if (c == '[') {
          ++bracket;
        } else if (c == ']' && bracket > 0) {
          --bracket;
        } else if (c == '>' && bracket == 0) {
          break;
        }
      }
      if (x.pos > x.len || quote != 0 || bracket != 0 || x.p[x.pos - 1] != '>') return false;
      continue;
    }
    return true;
  }
}

inline bool read_open(Cursor& x, std::string& name, bool& self_closed) {
  name.clear();
  self_closed = false;
  if (x.pos >= x.len || x.p[x.pos] != '<') return false;
  if (x.pos + 1 < x.len && (x.p[x.pos + 1] == '/' || x.p[x.pos + 1] == '!' || x.p[x.pos + 1] == '?'))
    return false;
  ++x.pos;
  while (x.pos < x.len && is_name_char(x.p[x.pos])) {
    if (name.size() >= 31) return false;
    name.push_back(x.p[x.pos++]);
  }
  if (name.empty()) return false;
  if (x.pos < x.len && !is_ws(x.p[x.pos]) && x.p[x.pos] != '>' && x.p[x.pos] != '/') return false;
  char quote = 0;
  while (x.pos < x.len) {
    const char c = x.p[x.pos++];
    if (quote) {
      if (c == quote) quote = 0;
    } else if (c == '\'' || c == '"') {
      quote = c;
    } else if (c == '>') {
      if (x.pos >= 2 && x.p[x.pos - 2] == '/') self_closed = true;
      return true;
    }
  }
  return false;
}

inline bool match_close(Cursor& x, const char* tag) {
  const size_t n = strlen(tag);
  if (x.pos + 2 + n >= x.len || x.p[x.pos] != '<' || x.p[x.pos + 1] != '/') return false;
  if (memcmp(x.p + x.pos + 2, tag, n) != 0) return false;
  size_t cur = x.pos + 2 + n;
  while (cur < x.len && is_ws(x.p[cur])) ++cur;
  if (cur >= x.len || x.p[cur] != '>') return false;
  x.pos = cur + 1;
  return true;
}

inline void append_utf8(std::string& out, uint32_t cp) {
  if (cp <= 0x7Fu) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFu) {
    out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0xFFFFu) {
    out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0x10FFFFu) {
    out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  }
}

inline bool read_text_until_close(Cursor& x, const char* tag, std::string& out) {
  out.clear();
  while (x.pos < x.len) {
    const char c = x.p[x.pos];
    if (c == '<') return match_close(x, tag);
    if (c == '&') {
      ++x.pos;
      const size_t start = x.pos;
      while (x.pos < x.len && x.p[x.pos] != ';' && x.pos - start < 16) ++x.pos;
      if (x.pos >= x.len || x.p[x.pos] != ';') return false;
      const size_t elen = x.pos - start;
      const char* ent = x.p + start;
      ++x.pos;
      if (elen == 3 && memcmp(ent, "amp", 3) == 0) out.push_back('&');
      else if (elen == 2 && memcmp(ent, "lt", 2) == 0) out.push_back('<');
      else if (elen == 2 && memcmp(ent, "gt", 2) == 0) out.push_back('>');
      else if (elen == 4 && memcmp(ent, "quot", 4) == 0) out.push_back('"');
      else if (elen == 4 && memcmp(ent, "apos", 4) == 0) out.push_back('\'');
      else if (elen >= 2 && ent[0] == '#') {
        uint32_t cp = 0;
        const bool hex = (ent[1] == 'x' || ent[1] == 'X');
        const size_t d0 = hex ? 2 : 1;
        if (d0 >= elen) return false;
        for (size_t i = d0; i < elen; ++i) {
          const char ch = ent[i];
          uint32_t digit = 0;
          if (ch >= '0' && ch <= '9') digit = static_cast<uint32_t>(ch - '0');
          else if (hex && ch >= 'a' && ch <= 'f') digit = static_cast<uint32_t>(10 + ch - 'a');
          else if (hex && ch >= 'A' && ch <= 'F') digit = static_cast<uint32_t>(10 + ch - 'A');
          else return false;
          cp = cp * (hex ? 16u : 10u) + digit;
          if (cp > 0x10FFFFu) return false;
        }
        if (cp == 0 || (cp >= 0xD800u && cp <= 0xDFFFu)) return false;
        append_utf8(out, cp);
      } else {
        return false;
      }
    } else {
      out.push_back(c);
      ++x.pos;
    }
    if (out.size() > kMaxStr) return false;
  }
  return false;
}

inline bool parse_int64(const std::string& raw, int64_t& out) {
  size_t i = 0;
  while (i < raw.size() && is_ws(raw[i])) ++i;
  size_t j = raw.size();
  while (j > i && is_ws(raw[j - 1])) --j;
  if (i >= j) return false;
  bool neg = false;
  if (raw[i] == '-' || raw[i] == '+') {
    neg = raw[i] == '-';
    ++i;
  }
  if (i >= j) return false;
  int base = 10;
  if (j - i > 2 && raw[i] == '0' && (raw[i + 1] == 'x' || raw[i + 1] == 'X')) {
    base = 16;
    i += 2;
  }
  uint64_t acc = 0;
  const uint64_t limit = neg ? (uint64_t{1} << 63) : static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
  for (; i < j; ++i) {
    const char ch = raw[i];
    uint64_t d = 0;
    if (ch >= '0' && ch <= '9') d = static_cast<uint64_t>(ch - '0');
    else if (base == 16 && ch >= 'a' && ch <= 'f') d = static_cast<uint64_t>(10 + ch - 'a');
    else if (base == 16 && ch >= 'A' && ch <= 'F') d = static_cast<uint64_t>(10 + ch - 'A');
    else return false;
    if (acc > (limit - d) / static_cast<uint64_t>(base)) return false;
    acc = acc * static_cast<uint64_t>(base) + d;
  }
  if (neg) {
    out = acc == (uint64_t{1} << 63) ? std::numeric_limits<int64_t>::min()
                                    : -static_cast<int64_t>(acc);
  } else {
    out = static_cast<int64_t>(acc);
  }
  return true;
}

inline bool parse_value(Cursor& x, unsigned depth, Val& out) {
  if (depth > kMaxDepth || ++x.nodes > kMaxNodes) return false;
  if (!skip_misc(x)) return false;
  std::string tag;
  bool self_closed = false;
  if (!read_open(x, tag, self_closed)) return false;

  if (tag == "true" || tag == "false") {
    if (!self_closed && !match_close(x, tag.c_str())) return false;
    out = {};
    out.kind = Val::kBool;
    out.b = (tag == "true");
    return true;
  }
  if (tag == "string") {
    out = {};
    out.kind = Val::kString;
    if (self_closed) return true;
    return read_text_until_close(x, "string", out.s);
  }
  if (tag == "integer") {
    if (self_closed) return false;
    std::string text;
    if (!read_text_until_close(x, "integer", text)) return false;
    out = {};
    out.kind = Val::kInt;
    return parse_int64(text, out.i);
  }
  if (tag == "array") {
    out = {};
    out.kind = Val::kArray;
    if (self_closed) return true;
    for (;;) {
      if (!skip_misc(x)) return false;
      if (match_close(x, "array")) return true;
      Val item;
      if (!parse_value(x, depth + 1, item)) return false;
      out.arr.push_back(std::move(item));
    }
  }
  if (tag == "dict") {
    out = {};
    out.kind = Val::kDict;
    if (self_closed) return true;
    for (;;) {
      if (!skip_misc(x)) return false;
      if (match_close(x, "dict")) return true;
      std::string ktag;
      bool kself = false;
      if (!read_open(x, ktag, kself) || ktag != "key") return false;
      std::string key;
      if (!kself && !read_text_until_close(x, "key", key)) return false;
      Val val;
      if (!parse_value(x, depth + 1, val)) return false;
      bool replaced = false;
      for (auto& kv : out.dict) {
        if (kv.first == key) {
          kv.second = std::move(val);
          replaced = true;
          break;
        }
      }
      if (!replaced) out.dict.emplace_back(std::move(key), std::move(val));
    }
  }
  return false;
}

inline void sort_val(Val& v) {
  if (v.kind == Val::kArray) {
    for (auto& item : v.arr) sort_val(item);
  } else if (v.kind == Val::kDict) {
    for (auto& kv : v.dict) sort_val(kv.second);
    std::sort(v.dict.begin(), v.dict.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
  }
}

inline void emit_tlv(std::vector<uint8_t>& out, uint8_t tag, const uint8_t* data, size_t n) {
  out.push_back(tag);
  if (n < 0x80u) {
    out.push_back(static_cast<uint8_t>(n));
  } else {
    unsigned bytes = n > 0xFFFFFFu ? 4u : n > 0xFFFFu ? 3u : n > 0xFFu ? 2u : 1u;
    out.push_back(static_cast<uint8_t>(0x80u | bytes));
    for (unsigned i = bytes; i > 0; --i)
      out.push_back(static_cast<uint8_t>(n >> ((i - 1u) * 8u)));
  }
  if (n) out.insert(out.end(), data, data + n);
}

inline void emit_string(std::vector<uint8_t>& out, const std::string& s) {
  emit_tlv(out, 0x0Cu, reinterpret_cast<const uint8_t*>(s.data()), s.size());
}

inline void emit_int(std::vector<uint8_t>& out, int64_t v) {
  uint8_t buf[8];
  uint64_t u = 0;
  memcpy(&u, &v, sizeof u);
  for (int i = 0; i < 8; ++i) buf[i] = static_cast<uint8_t>((u >> ((7 - i) * 8)) & 0xFFu);
  int start = 0;
  while (start < 7) {
    if (v >= 0 && buf[start] == 0x00u && (buf[start + 1] & 0x80u) == 0) ++start;
    else if (v < 0 && buf[start] == 0xFFu && (buf[start + 1] & 0x80u) != 0) ++start;
    else break;
  }
  emit_tlv(out, 0x02u, buf + start, static_cast<size_t>(8 - start));
}

inline void emit_val(std::vector<uint8_t>& out, const Val& v) {
  if (v.kind == Val::kBool) {
    const uint8_t b = v.b ? 0xFFu : 0x00u;
    emit_tlv(out, 0x01u, &b, 1);
  } else if (v.kind == Val::kInt) {
    emit_int(out, v.i);
  } else if (v.kind == Val::kString) {
    emit_string(out, v.s);
  } else if (v.kind == Val::kArray) {
    std::vector<uint8_t> inner;
    for (const auto& item : v.arr) emit_val(inner, item);
    emit_tlv(out, 0x30u, inner.data(), inner.size());
  } else if (v.kind == Val::kDict) {
    std::vector<uint8_t> inner;
    for (const auto& kv : v.dict) {
      std::vector<uint8_t> pair;
      emit_string(pair, kv.first);
      emit_val(pair, kv.second);
      emit_tlv(inner, 0x30u, pair.data(), pair.size());
    }
    emit_tlv(out, 0xB0u, inner.data(), inner.size());
  }
}

}  // namespace detail

// Parses an XML entitlements plist [xml_data, xml_data + xml_len) and returns a complete
// CS_OPS_DER_ENTITLEMENTS_BLOB (8-byte 0xfade7172 header + CoreEntitlements DER payload),
// or an empty vector if the XML is malformed or contains unsupported value types.
inline std::vector<uint8_t> transmute_xml_to_der(const uint8_t* xml_data, size_t xml_len) {
  if (!xml_data || xml_len == 0 || memchr(xml_data, '\0', xml_len) != nullptr) return {};
  detail::Cursor x{reinterpret_cast<const char*>(xml_data), 0, xml_len, 0};
  if (!detail::skip_misc(x)) return {};
  bool wrapped = false;
  const size_t saved = x.pos;
  std::string tag;
  bool self_closed = false;
  if (!detail::read_open(x, tag, self_closed)) return {};
  if (tag == "plist") {
    if (self_closed) return {};
    wrapped = true;
  } else {
    x.pos = saved;
  }
  detail::Val root;
  if (!detail::parse_value(x, 0, root) || root.kind != detail::Val::kDict) return {};
  if (!detail::skip_misc(x)) return {};
  if (wrapped && (!detail::match_close(x, "plist") || !detail::skip_misc(x))) return {};
  if (x.pos != x.len) return {};

  detail::sort_val(root);
  std::vector<uint8_t> dict_tlv;
  detail::emit_val(dict_tlv, root);

  std::vector<uint8_t> body;
  body.reserve(3 + dict_tlv.size());
  body.push_back(0x02u);
  body.push_back(0x01u);
  body.push_back(0x01u);
  body.insert(body.end(), dict_tlv.begin(), dict_tlv.end());

  std::vector<uint8_t> der;
  detail::emit_tlv(der, 0x70u, body.data(), body.size());
  if (der.empty() || der.size() > detail::kMaxDerBlob - 8) return {};

  const uint32_t total = static_cast<uint32_t>(8 + der.size());
  std::vector<uint8_t> blob;
  blob.reserve(total);
  const uint8_t head[8] = {0xfa, 0xde, 0x71, 0x72,
                           static_cast<uint8_t>(total >> 24),
                           static_cast<uint8_t>(total >> 16),
                           static_cast<uint8_t>(total >> 8),
                           static_cast<uint8_t>(total)};
  blob.insert(blob.end(), head, head + 8);
  blob.insert(blob.end(), der.begin(), der.end());
  return blob;
}

}  // namespace idroid::trap::codesign_der
