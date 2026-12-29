// SPDX-License-Identifier: GPL-3.0-or-later

// Code signatures of guest executables: the identifier, team ID and entitlements from the
// Mach-O's embedded signature (LC_CODE_SIGNATURE superblob), for csops. Nothing is
// verified; the firmware's binaries are all platform binaries.
#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string_view>

#include "codesign_der.h"
#include "darwin.h"
#include "host_memory.h"
#include "loader.h"
#include "log.h"
#include "path.h"
#include "proc.h"
#include "trap.h"
#include "vm.h"

namespace idroid::trap {
namespace {

namespace d = idroid::darwin;

uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
uint32_t le32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }

struct Sig {
  uint32_t hash;
  char path[256];
  char ident[256];
  char team[64];
  uint8_t* ents;      // XML entitlements blob, with its header
  uint32_t ents_len;
  uint8_t* der;       // DER entitlements blob, with its header
  uint32_t der_len;
};

constexpr int kCache = 512;
std::mutex g_sig_mu;
Sig g_cache[kCache];
int g_next;
int g_count;

uint32_t path_hash(const char* s) {
  uint32_t h = 2166136261u;
  for (const auto* p = reinterpret_cast<const unsigned char*>(s); *p; ++p)
    h = (h ^ *p) * 16777619u;
  return h;
}

// Reads the signature of a (thin or fat) arm64e Mach-O.
bool load(const char* guest_path, Sig* s) {
  char hp[path::kMax];
  if (path::resolve(guest_path, true, hp)) return false;
  int fd = open(hp, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  uint8_t h[32];
  uint64_t base = 0;
  bool ok = false;
  if (pread(fd, h, 32, 0) == 32 && be32(h) == 0xCAFEBABE) {  // fat: pick arm64
    uint32_t n = be32(h + 4);
    for (uint32_t i = 0; i < n && i < 8; ++i) {
      uint8_t a[20];
      if (pread(fd, a, 20, 8 + i * 20) != 20) break;
      if (be32(a) == 0x0100000C) { base = be32(a + 8); if ((be32(a + 4) & 0xff) == 2) break; }
    }
    pread(fd, h, 32, static_cast<off_t>(base));
  }
  if (le32(h) == 0xFEEDFACF) {
    uint32_t ncmds = le32(h + 16), sz = le32(h + 20);
    uint8_t* cmds = static_cast<uint8_t*>(malloc(sz));
    if (pread(fd, cmds, sz, static_cast<off_t>(base + 32)) == static_cast<ssize_t>(sz)) {
      for (uint32_t i = 0, off = 0; i < ncmds && off + 8 <= sz; ++i) {
        uint32_t cmd = le32(cmds + off), csz = le32(cmds + off + 4);
        if (cmd == 0x1d) {  // LC_CODE_SIGNATURE
          uint32_t dataoff = le32(cmds + off + 8), datasize = le32(cmds + off + 12);
          uint8_t* blob = static_cast<uint8_t*>(malloc(datasize));
          if (pread(fd, blob, datasize, static_cast<off_t>(base + dataoff)) == static_cast<ssize_t>(datasize) &&
              be32(blob) == 0xfade0cc0) {
            uint32_t count = be32(blob + 8);
            for (uint32_t k = 0; k < count; ++k) {
              uint32_t type = be32(blob + 12 + k * 8), boff = be32(blob + 16 + k * 8);
              if (boff + 8 > datasize) continue;
              const uint8_t* b = blob + boff;
              uint32_t magic = be32(b), blen = be32(b + 4);
              if (boff + blen > datasize) continue;
              if (type == 0 && magic == 0xfade0c02) {
                uint32_t version = be32(b + 8), ioff = be32(b + 20);
                if (ioff < blen) snprintf(s->ident, sizeof s->ident, "%s", reinterpret_cast<const char*>(b + ioff));
                if (version >= 0x20200) {
                  uint32_t toff = be32(b + 48);
                  if (toff && toff < blen) snprintf(s->team, sizeof s->team, "%s", reinterpret_cast<const char*>(b + toff));
                }
                ok = true;
              } else if (magic == 0xfade7171) {
                s->ents = static_cast<uint8_t*>(malloc(blen));
                memcpy(s->ents, b, blen);
                s->ents_len = blen;
              } else if (magic == 0xfade7172) {
                s->der = static_cast<uint8_t*>(malloc(blen));
                memcpy(s->der, b, blen);
                s->der_len = blen;
              }
            }
          }
          free(blob);
        }
        off += csz;
      }
    }
    free(cmds);
  }
  close(fd);
  if (s->ents && s->ents_len > 8 && !s->der) {
    auto der = codesign_der::transmute_xml_to_der(s->ents + 8, s->ents_len - 8);
    if (!der.empty()) {
      s->der = static_cast<uint8_t*>(malloc(der.size()));
      if (s->der) {
        memcpy(s->der, der.data(), der.size());
        s->der_len = static_cast<uint32_t>(der.size());
      }
    }
  }
  return ok;
}

const Sig* sig_of(const char* guest_path) {
  const uint32_t h = path_hash(guest_path);
  for (int i = 0; i < g_count; ++i)
    if (g_cache[i].hash == h && strcmp(g_cache[i].path, guest_path) == 0) return &g_cache[i];
  const int idx = g_next++ % kCache;
  if (g_count < kCache) ++g_count;
  Sig& s = g_cache[idx];
  free(s.ents);
  free(s.der);
  s = {};
  s.hash = h;
  snprintf(s.path, sizeof s.path, "%s", guest_path);
  load(guest_path, &s);
  return &s;
}

int copy_token(const void* start, uint32_t length, uint64_t usize, uint64_t uaddr) {
  uint8_t fake[8] = {};
  if (usize < 8) return d::ERANGE_;
  if (!start) {
    memcpy(reinterpret_cast<void*>(uaddr), fake, 8);
    return 0;
  }
  if (usize < length) {
    uint32_t l = __builtin_bswap32(length);
    memcpy(fake + 4, &l, 4);
    memcpy(reinterpret_cast<void*>(uaddr), fake, 8);
    return d::ERANGE_;
  }
  memcpy(reinterpret_cast<void*>(uaddr), start, length);
  return 0;
}

}  // namespace

// The value of an entitlement in a program's signature, read from the XML form
// (<key>NAME</key> followed by the value): "" when the entitlement is absent or false, the
// text of its first string when it is a string or a list of strings, "true" otherwise.
bool entitlement(const char* guest_path, const char* key, char* out, size_t cap) {
  out[0] = 0;
  std::lock_guard<std::mutex> lock(g_sig_mu);
  const Sig* s = sig_of(guest_path);
  if (!s->ents || s->ents_len <= 8) return false;
  char want[200];
  int n = snprintf(want, sizeof want, "<key>%s</key>", key);
  const char* p = static_cast<const char*>(memmem(s->ents + 8, s->ents_len - 8, want, static_cast<size_t>(n)));
  if (!p) return false;
  const char* end = reinterpret_cast<const char*>(s->ents) + s->ents_len;
  p += n;
  auto skip = [&](const char* tag) {
    while (p < end && (*p == ' ' || *p == '\n' || *p == '\t' || *p == '\r')) ++p;
    size_t len = strlen(tag);
    if (static_cast<size_t>(end - p) < len || memcmp(p, tag, len)) return false;
    p += len;
    return true;
  };
  if (skip("<false/>")) return false;
  skip("<array>");
  if (skip("<string>")) {
    const char* e = static_cast<const char*>(memmem(p, static_cast<size_t>(end - p), "</string>", 9));
    size_t len = e ? static_cast<size_t>(e - p) : 0;
    if (len >= cap) len = cap - 1;
    memcpy(out, p, len);
    out[len] = 0;
  } else {
    snprintf(out, cap, "true");
  }
  return true;
}

// A string, array or other truthy value returned by entitlement() does
// not grant this privilege. Only consult the imported read-only system.
bool memory_transfer_entitled(const char* guest_path) {
  if (!guest_path || !loader::macos_profile()) return false;
  const std::string_view image(guest_path);
  if (!image.starts_with("/System/Library/") && !image.starts_with("/usr/")) return false;
  char host[path::kMax];
  if (path::resolve(guest_path, true, host) || !readonly_file(host)) return false;
  std::lock_guard<std::mutex> lock(g_sig_mu);
  const auto* s = sig_of(guest_path);
  if (!s->ents || s->ents_len <= 8) return false;
  const std::string_view xml(reinterpret_cast<const char*>(s->ents + 8), s->ents_len - 8);
  constexpr std::string_view key = "<key>com.apple.private.memory.ownership_transfer</key>";
  const auto pos = xml.find(key);
  if (pos == xml.npos || xml.find(key, pos + key.size()) != xml.npos) return false;
  const auto value = xml.find_first_not_of(" \t\r\n", pos + key.size());
  return value != xml.npos && xml.substr(value).starts_with("<true/>");
}

// csops(pid, ops, useraddr, usersize) / csops_audittoken(..., token)
Sys csops(const uint64_t* a, bool audited) {
  int32_t pid = static_cast<int32_t>(a[0]);
  uint32_t ops = static_cast<uint32_t>(a[1]);
  uint64_t uaddr = a[2], usize = a[3];
  proc::ProcessImage image{};
  if (!pid) pid = proc::self_pid();
  if (loader::macos_profile()) {
    uint32_t token[8];
    const bool check = audited && a[4] != 0;
    if (check && (!vm::range_in_guest(a[4], sizeof token) ||
                  copy_local(token, reinterpret_cast<const void*>(a[4]), sizeof token) != sizeof token))
      return Sys::fail(d::EFAULT_);
    if (!proc::process_image(pid, check ? token : nullptr, &image))
      return Sys::fail(d::ESRCH_);
  } else if (!proc::path_of(pid, image.path, sizeof image.path)) {
    return Sys::fail(d::ESRCH_);
  }
  const char* gpath = image.path;
  switch (ops) {
    case 0: {  // STATUS: as a hardened, validated platform binary: CS_VALID, HARD, KILL,
               // RESTRICT, ENFORCEMENT, REQUIRE_LV, ENTITLEMENTS_VALIDATED, DYLD_PLATFORM,
               // PLATFORM_BINARY, SIGNED (daemons trust entitlements only when validated)
      uint32_t flags = 0x1 | 0x100 | 0x200 | 0x800 | 0x1000 | 0x2000 | 0x4000 | 0x2000000 | 0x4000000 | 0x20000000;
      if (usize >= 4) memcpy(reinterpret_cast<void*>(uaddr), &flags, 4);
      return Sys::ok();
    }
    case 5: {  // CDHASH
      if (usize < 20) return Sys::fail(d::EINVAL_);
      if (loader::macos_profile() && !image.has_cdhash) return Sys::fail(d::ENOENT_);
      if (copy_local(reinterpret_cast<void*>(uaddr), image.cdhash, sizeof image.cdhash) != sizeof image.cdhash)
        return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 6: {  // CS_OPS_PIDOFFSET
      // The executable loader accepts only thin ARM64 Mach-O images.
      const uint64_t offset = 0;
      if (usize < sizeof(offset)) return Sys::fail(d::ERANGE_);
      if (copy_local(reinterpret_cast<void*>(uaddr), &offset, sizeof(offset)) != sizeof(offset))
        return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 7: case 16: {  // ENTITLEMENTS_BLOB, DER_ENTITLEMENTS_BLOB
      std::lock_guard<std::mutex> lock(g_sig_mu);
      const Sig* s = sig_of(gpath);
      int e = ops == 7 ? copy_token(s->ents, s->ents_len, usize, uaddr) : copy_token(s->der, s->der_len, usize, uaddr);
      return e ? Sys::fail(e) : Sys::ok();
    }
    case 11: case 14: {  // IDENTITY, TEAMID
      if (usize < 8) return Sys::fail(d::ERANGE_);
      // A validated image keeps its names across rename/unlink and fork.
      // The old preprocessed mode has images without matching page hashes.
      const char* id = ops == 11 ? image.names.identifier : image.names.team;
      std::unique_lock<std::mutex> lock(g_sig_mu, std::defer_lock);
      if (!loader::macos_profile() || !image.has_cdhash) {
        lock.lock();
        const Sig* s = sig_of(gpath);
        id = ops == 11 ? s->ident : s->team;
      }
      if (!id[0]) return Sys::fail(d::ENOENT_);
      uint32_t idlen = static_cast<uint32_t>(strlen(id)) + 1, len = idlen + 8;
      uint8_t fake[8] = {};
      uint32_t l = __builtin_bswap32(len);
      memcpy(fake + 4, &l, 4);
      if (!vm::range_in_guest(uaddr, 8) ||
          copy_local(reinterpret_cast<void*>(uaddr), fake, 8) != 8)
        return Sys::fail(d::EFAULT_);
      if (usize < len) return Sys::fail(d::ERANGE_);
      if (!vm::range_in_guest(uaddr, len) ||
          copy_local(reinterpret_cast<uint8_t*>(uaddr) + 8, id, idlen) != idlen)
        return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 17: {  // VALIDATION_CATEGORY: platform
      uint32_t cat = 1;
      if (usize >= 4) memcpy(reinterpret_cast<void*>(uaddr), &cat, 4);
      return Sys::ok();
    }
    case 1: case 2: case 3: case 8: case 9: case 12: case 13: case 15:
      return Sys::ok();  // mark/clear operations
    default:
      ILOG(kMissing, "csops op %u", ops);
      return Sys::fail(d::EINVAL_);
  }
}

}  // namespace idroid::trap
