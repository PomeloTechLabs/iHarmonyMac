// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <map>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace idroid::macshare {
inline constexpr std::string_view mount = "/Volumes/Host";
inline bool inside(std::string_view name, std::string_view base) {
  return !base.empty() && name.starts_with(base) &&
         (name.size() == base.size() || name[base.size()] == '/');
}
inline bool safe_name(std::string_view name) {
  if (name.empty() || name.size() > 240 || name[0] == '.') return false;
  for (unsigned char ch : name)
    if (ch < 32 || ch == 127 || ch == '/' || ch == '\\') return false;
  return true;
}
inline bool directory(const std::string& path, bool create) {
  if (create && mkdir(path.c_str(),0700) && errno != EEXIST) return false;
  struct stat st{};
  return !lstat(path.c_str(), &st) && S_ISDIR(st.st_mode);
}
inline bool empty(const std::string& path) {
  DIR* d = opendir(path.c_str());
  if (!d) return false;
  errno = 0;
  while (auto* item = readdir(d)) {
    if (strcmp(item->d_name,".") && strcmp(item->d_name,"..")) { closedir(d); return false; }
  }
  const bool ok = errno == 0;
  closedir(d);
  return ok;
}

// Immutable after launch. Only the app writes the activation list, outside
// the guest. No alias is taken from the imported image or from a guest file.
struct Table {
  std::string root;
  std::map<std::string,std::string,std::less<>> folders;
  bool add(const std::string& name, const std::string& path, std::string_view allowed) {
    if (root.empty() || !safe_name(name) || folders.size() >= 32 || !inside(path, allowed) ||
        path.size() <= allowed.size()+1 || path.size() >= 4096 || path.find('\0') != path.npos) return false;
    char resolved[4096];
    if (!realpath(path.c_str(),resolved) || path != resolved || !directory(path,false) ||
        access(path.c_str(), R_OK|W_OK)) return false;
    if (folders.contains(std::string(mount)+"/"+name)) return false;
    for (const auto& entry : folders)
      if (inside(path,entry.second) || inside(entry.second,path)) return false;
    const auto stub = root + "/" + name;
    if (!directory(stub,true) || !empty(stub)) return false;
    return folders.emplace(std::string(mount)+"/"+name,path).second;
  }
  void configure(const std::string& guest, const std::string& volumes) {
    folders.clear();
    root.clear();
    if (!guest.ends_with("/macos-full-import") && !guest.ends_with("/macos-root")) return;
    const auto files = guest.substr(0,guest.rfind('/'));
    const auto stub = volumes + "/Host";
    char canonical[4096];
    if (!inside(volumes,guest) || !realpath(volumes.c_str(),canonical) || volumes != canonical ||
        !directory(volumes,false) || !directory(stub,true) || !empty(stub) ||
        !directory(files + "/Host",true)) return;
    root = files + "/Host";
    std::ifstream list(files + "/macos-shares");
    std::string line;
    while (std::getline(list,line)) {
      auto sep = line.find('\t');
      if (sep != line.npos) add(line.substr(0,sep),line.substr(sep+1),"/storage/Users/currentUser");
    }
  }
  static bool join(char* out, size_t capacity, std::string_view base, std::string_view suffix) {
    if (base.size()+suffix.size() >= capacity) return false;
    memcpy(out,base.data(),base.size());
    if (!suffix.empty()) memcpy(out+base.size(),suffix.data(),suffix.size());
    out[base.size()+suffix.size()] = 0;
    return true;
  }
  bool map(std::string_view name, char* out, size_t capacity) const {
    if (root.empty() || !inside(name,mount)) return false;
    // This is called after component traversal. Do not allow an unchecked
    // suffix from any other caller to walk above the granted directory.
    for (size_t i=mount.size(); i<name.size();) {
      const auto next=name.find('/',i+1);
      const auto part=name.substr(i+1,next-i-1);
      if (part=="." || part==".." || part.empty()) return false;
      i=next;
    }
    if (name.size()>mount.size()) {
      const auto prefix=name.substr(0,name.find('/',mount.size()+1));
      const auto it=folders.find(prefix);
      if (it!=folders.end()) return join(out,capacity,it->second,name.substr(prefix.size()));
    }
    return join(out,capacity,root,name.substr(mount.size()));
  }
  bool reverse(std::string_view path, char* out, size_t capacity) const {
    if (inside(path,root)) return join(out,capacity,mount,path.substr(root.size()));
    for (const auto& [name,target]:folders)
      if (inside(path,target)) return join(out,capacity,name,path.substr(target.size()));
    return false;
  }
  bool anchor(std::string_view path) const {
    if (!root.empty() && path==root) return true;
    for (const auto& entry:folders) if (path==entry.second) return true;
    return false;
  }
};
} // namespace idroid::macshare
