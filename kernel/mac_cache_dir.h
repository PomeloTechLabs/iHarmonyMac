// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "darwin.h"
#include "mac_container_identity.h"
#include "path.h"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace idroid::mac_cache {

// A service cache is a single leaf under the caller's private Darwin
// cache directory. Neither the folder key nor the caller UID is fixed.
enum class Location { Unknown, Metadata, Session, SessionMetadata, IdentityMetadata, StoreMetadata };
inline constexpr char identity_service[] =
    "/System/Library/PrivateFrameworks/IDS.framework/identityservicesd.app/Contents/MacOS/identityservicesd";
inline constexpr char store_agent[] =
    "/System/Library/PrivateFrameworks/AppStoreDaemon.framework/Support/appstoreagent";

inline Location location(const char* name) {
  constexpr char prefix[] = "/private/var/folders/";
  if (!strncmp(name, "/private/", 9)) name += 8;
  if (strncmp(name, prefix + 8, sizeof prefix - 9)) return Location::Unknown;
  const char* key = name + sizeof prefix - 9;
  constexpr char alphabet[] = "0123456789abcdefghijklmnopqrstuvwxyz_";
  if (strspn(key, alphabet) != 2 || key[2] != '/' || strspn(key + 3, alphabet) != 30)
    return Location::Unknown;
  if (!strcmp(key + 33, "/C/mds")) return Location::Metadata;
  if (!strcmp(key + 33, "/C/com.apple.nsurlsessiond/mds")) return Location::SessionMetadata;
  if (!strcmp(key + 33, "/C/com.apple.identityservicesd/mds")) return Location::IdentityMetadata;
  if (!strcmp(key + 33, "/C/com.apple.appstoreagent/mds")) return Location::StoreMetadata;
  if (!strcmp(key + 33, "/C/com.apple.nsurlsessiond") ||
      !strcmp(key + 33, "/C/com.apple.nsurlsessiond/")) return Location::Session;
  return Location::Unknown;
}

inline const char* metadata_class(const char* program, const char* directory) {
  switch (location(directory)) {
    case Location::IdentityMetadata:
      // 26B131 IDS obtains its own mds reference before registering with launchd.
      return !strcmp(program, identity_service) ? "identityservicesd:mds" : nullptr;
    case Location::StoreMetadata:
      return !strcmp(program, store_agent) ? "appstoreagent:mds" : nullptr;
    case Location::SessionMetadata:
      return !strcmp(program, "/usr/libexec/nsurlsessiond") ? "nsurlsessiond:mds" : nullptr;
    case Location::Metadata:
      return !strcmp(program, "/usr/libexec/networkserviceproxy") ? "networkserviceproxy:mds" : nullptr;
    default:
      return nullptr;
  }
}

inline bool owned(int fd, uid_t owner, struct stat& st) {
  if (!owner || fstat(fd, &st) || !S_ISDIR(st.st_mode)) return false;
  darwin::apply_guest_mode(st, nullptr, fd);
  return st.st_uid == owner && (st.st_mode & 0700) == 0700 && !(st.st_mode & 0022);
}

// Resolve the guest firmlink, then open each component without following
// host symlinks. Only an existing service container may be referenced.
inline bool geo_identity(std::string_view name, struct stat& info) {
  if (!mac_container::geo_directory(name)) return false;
  char expected[path::kMax], host[path::kMax], guest[path::kMax];
  snprintf(expected,sizeof expected,"%s%s",mac_container::geo_home.data(),
           name.ends_with("/Data") ? "/Data" : "");
  if (path::resolve(expected,false,host,guest)) return false;
  const auto root=path::root_len();
  if (root<=1 || strncmp(host,path::root(),root) || host[root]!='/' ||
      mac_container::logical(guest)!=expected || mac_container::logical(host+root)!=expected) return false;
  constexpr int flags=O_DIRECTORY|O_CLOEXEC|O_NOFOLLOW;
  int fd=open(path::root(),O_PATH|flags);
  if (fd<0) return false;
  bool check=false;
  for (char* part=host+root+1;;) {
    char* end=strchr(part,'/');
    if (end) *end=0;
    check=check || !strcmp(part,"com.apple.geod");
    const int next=openat(fd,part,flags|(check ? O_RDONLY : O_PATH));
    close(fd);
    if (next<0) return false;
    fd=next;
    if (check && !owned(fd,mac_container::geo_uid,info)) {
      close(fd);
      return false;
    }
    if (!end) break;
    part=end+1;
  }
  close(fd);
  return check && info.st_ino;
}

// Resolve the firmlink, then walk from the volume root without following
// host symlinks. A missing leaf is valid only under a verified parent.
// Always repeat the walk on consumption, including the guest owner check.
inline bool cache_identity(const char* name, uid_t owner, struct stat& info,
                           struct stat* existing = nullptr) {
  if (existing) *existing = {};
  const Location kind = location(name);
  if (kind == Location::Unknown || !owner) return false;
  char host[path::kMax], guest[path::kMax];
  if (path::resolve(name, false, host, guest)) return false;
  auto physical = [](const char* value) {
    constexpr auto offset = sizeof path::kMacDataMount - 1;
    return strncmp(value, path::kMacDataMount, offset) ? value : value + offset;
  };
  char expected[path::kMax] = "/private";
  strcpy(expected + 8, !strncmp(name, "/private/", 9) ? name + 8 : name);
  if (expected[strlen(expected) - 1] == '/') expected[strlen(expected) - 1] = 0;
  const size_t root = path::root_len();
  if (strcmp(physical(guest), expected) || root <= 1 || strncmp(host, path::root(), root) ||
      host[root] != '/' || strcmp(physical(host + root), expected)) return false;
  constexpr int flags = O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
  int fd = open(path::root(), O_PATH | flags);
  if (fd < 0) return false;
  char* part = host + root + 1;
  bool check = false;
  while (char* end = strchr(part, '/')) {
    *end = 0;
    // location() admits only fixed leaves. Validate C and the service
    // directory below it, even if the mds directory does not yet exist.
    check = check || !strcmp(part, "C");
    int next = openat(fd, part, flags | (check ? O_RDONLY : O_PATH));
    close(fd);
    if (next < 0) return false;
    if (check && !owned(next, owner, info)) {
      close(next);
      return false;
    }
    fd = next;
    part = end + 1;
  }
  bool ok = owned(fd, owner, info);
  if (ok) {
    int leaf = openat(fd, part, flags | O_RDONLY);
    struct stat st{};
    ok = leaf < 0 ? kind != Location::Session && errno == ENOENT : owned(leaf, owner, st);
    if (ok && kind == Location::Session) info = st;
    if (ok && existing && leaf >= 0) *existing = st;
    if (leaf >= 0) close(leaf);
  }
  close(fd);
  return ok;
}

// The parent must be the original directory. A missing mds may have
// been created in the meantime, but an existing mds must not be replaced.
struct Identity {
  uid_t owner;
  dev_t device;
  ino_t parent;
  ino_t child;
};

inline bool identify(const char* program, const char* name, uid_t owner, Identity& id) {
  struct stat parent{}, child{};
  if (!metadata_class(program, name) || !owner || owner == uid_t(-1) ||
      !cache_identity(name, owner, parent, &child)) return false;
  if (child.st_ino && child.st_dev != parent.st_dev) return false;
  id = {owner, parent.st_dev, parent.st_ino, child.st_ino};
  return true;
}

inline bool unchanged(const Identity& id, const char* program, const char* name, uid_t owner) {
  Identity current{};
  return id.owner == owner && identify(program, name, owner, current) &&
         id.device == current.device && id.parent == current.parent &&
         (!id.child || id.child == current.child);
}

}  // namespace idroid::mac_cache
