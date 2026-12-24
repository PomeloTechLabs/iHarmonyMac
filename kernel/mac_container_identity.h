// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstring>
#include <cstdio>
#include <string_view>
#include <sys/stat.h>

namespace idroid::mac_container {
// A name and inode identify an existing guest directory. This is never
// an extension token or an authorization decision. A child starts with
// empty leases, even if its parent consumed a directory reference.
struct Identity {
  dev_t dev;
  ino_t ino;
  bool matches(const struct stat& st) const {
    return ino && S_ISDIR(st.st_mode) && dev==st.st_dev && ino==st.st_ino;
  }
};

// LaunchServices can ask for the directory of the calling executable.
// Require a real bundle boundary, including for helpers inside nested apps.
// Reject aliases other than the standard Data firmlink and never accept
// another app, a sibling resource, a system path or an arbitrary home.
inline std::string_view logical(std::string_view s) {
  constexpr std::string_view data="/System/Volumes/Data/";
  if (s.starts_with(data)) s.remove_prefix(data.size()-1);
  return s;
}
inline bool own_bundle(std::string_view directory, std::string_view executable) {
  auto dir=logical(directory);
  auto exe=logical(executable);
  constexpr std::string_view suffix="/Contents/MacOS/";
  if (!dir.starts_with("/Applications/") || !dir.ends_with(".app") ||
      !exe.starts_with(dir)) return false;
  auto tail=exe.substr(dir.size());
  if (!tail.starts_with(suffix)) return false;
  tail.remove_prefix(suffix.size());
  if (tail.empty() || tail.front()=='.' || tail.find('/')!=tail.npos) return false;
  dir.remove_prefix(1);
  while (!dir.empty()) {
    if (dir.front()=='.' || dir.front()=='/') return false;
    auto end=dir.find('/');
    if (end==dir.npos) break;
    dir.remove_prefix(end+1);
  }
  return true;
}

inline bool launch_services(std::string_view executable, unsigned uid, int parent) {
  return !uid && parent==1 && executable=="/System/Library/CoreServices/launchservicesd";
}

// The location daemon's XPC service runs in the _locationd user domain.
// No other home, bundle ID, user or descendant inherits this reference.
inline constexpr unsigned geo_uid=205;
inline constexpr std::string_view geo_executable=
    "/System/Library/PrivateFrameworks/GeoServices.framework/Versions/A/XPCServices/"
    "com.apple.geod.xpc/Contents/MacOS/com.apple.geod";
inline constexpr std::string_view geo_home="/private/var/db/locationd/Library/Containers/com.apple.geod";
inline bool geo_directory(std::string_view name) {
  if (name.starts_with("/private/")) name.remove_prefix(8);
  if (name.ends_with("/Data")) name.remove_suffix(5);
  return name==geo_home.substr(8);
}
template<class Process>
bool geo_client(const Process& p) {
  return !p.exited && p.ppid==1 && p.cred.ruid==geo_uid && p.cred.euid==geo_uid &&
         p.has_cdhash && geo_executable==p.path && std::string_view(p.names.identifier)=="com.apple.geod";
}
template<class Process>
bool geo_broker(const Process& p) {
  return !p.exited && p.ppid==1 && p.cred.ruid==geo_uid && p.cred.euid==geo_uid &&
         p.has_cdhash && std::string_view(p.path)=="/usr/libexec/secinitd";
}

inline bool application_directory(const char* path) {
  constexpr char prefix[]="/Users/mine-test/Library/Containers/";
  if (!path || strncmp(path,prefix,sizeof prefix-1)) return false;
  const auto* name=path+sizeof prefix-1;
  if (!*name || *name=='.' || *name=='/') return false;
  const auto* end=strchr(name,'/');
  return !end || !strcmp(end,"/Data");
}

// A per-user ExtensionKit job can be submitted by the system broker with
// its own home prepended to the container ID. Only normalize the spelling
// for an exact installed Settings pane, running as the desktop user. The
// caller must pin an existing Data directory or defer to the user's
// container manager on first launch.
inline bool pane_directory(std::string_view path, std::string_view executable,
                           std::string_view identifier, unsigned real, unsigned effective,
                           int parent, bool sandboxed, bool mapped, bool registered,
                           char* out, size_t capacity) {
  constexpr std::string_view base="/System/Library/ExtensionKit/Extensions/";
  constexpr std::string_view broker="/private/var/root/Library/Containers/";
  constexpr std::string_view data="/Data";
  if (real!=501 || effective!=501 || parent!=1 || !sandboxed || !mapped || !registered ||
      !identifier.starts_with("com.apple.") || identifier.size()<=10 || identifier.size()>=128 ||
      identifier.find("..")!=identifier.npos ||
      identifier.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-")!=identifier.npos ||
      !executable.starts_with(base) || !path.starts_with(broker) || !path.ends_with(data)) return false;
  executable.remove_prefix(base.size());
  const auto slash=executable.find('/');
  if (slash==executable.npos || slash<=6 || executable.front()=='.' ||
      !executable.substr(0,slash).ends_with(".appex")) return false;
  executable.remove_prefix(slash);
  constexpr std::string_view macos="/Contents/MacOS/";
  if (!executable.starts_with(macos)) return false;
  executable.remove_prefix(macos.size());
  if (executable.empty() || executable.front()=='.' || executable.find('/')!=executable.npos) return false;
  path.remove_prefix(broker.size());
  if (path.size()!=identifier.size()+data.size() || !path.starts_with(identifier)) return false;
  const auto n=snprintf(out,capacity,"/Users/mine-test/Library/Containers/%.*s/Data",
                        int(identifier.size()),identifier.data());
  return n>0 && size_t(n)<capacity;
}

// Called after resolving a candidate outside the process lock. A broker's
// own home is never a usable identity for this user. No directory reference
// until the guest broker assigns one, or an existing inode was verified.
template<class Process>
bool bind_pane_home(Process& p, const char* original, const char* user, Identity existing) {
  if (p.exited || p.cred.ruid!=501 || p.cred.euid!=501 || !p.sandboxed ||
      strcmp(original,p.container) || p.container_source.ino || p.leases[0].handle)
    return false;
  if (existing.ino) {
    if (!application_directory(user) || strlen(user)>=sizeof p.container) return false;
    strcpy(p.container,user);
    p.container_source=existing;
  } else {
    p.container[0]=0;
  }
  return true;
}

// Called with the process table locked. Keep the existing explicit
// spawn/broker path authoritative. Only slot zero can carry secinitd's
// validated application-container directory (never a group or cache).
template<class Process>
bool location(const Process& p, char* out, size_t cap, Identity& id, bool same_user=true,
              bool direct_lookup=false) {
  const char* path=p.container;
  Identity source=p.container_source;
  if (!*path) {
    const auto& lease=p.leases[0];
    if (!lease.app_directory || !lease.consumed || !lease.handle || !lease.ino ||
        (!application_directory(lease.directory) && !geo_directory(lease.directory))) return false;
    path=lease.directory;
    source={lease.dev,lease.ino};
  }
  if (geo_directory(path)) {
    if (!direct_lookup || !source.ino || !same_user || !p.sandboxed || !geo_client(p) ||
        !p.leases[0].consumed || !p.leases[0].handle || !p.leases[0].app_directory ||
        p.leases[0].ino!=source.ino || p.leases[0].dev!=source.dev ||
        strcmp(p.leases[0].directory,path)) return false;
  } else if (source.ino && (!same_user || !p.sandboxed || p.cred.euid!=501)) return false;
  const auto size=strnlen(path,sizeof p.container);
  if (!size || size>=sizeof p.container || size>=cap) return false;
  memcpy(out,path,size+1);
  id=source;
  return true;
}
}  // namespace idroid::mac_container
