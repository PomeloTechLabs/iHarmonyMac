// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include "darwin.h"
#include "host_memory.h"
#include "ipc.h"
#include "mac_pipe.h"
#include "path.h"
#include "proc.h"
#include "trap.h"
#include "vm.h"

namespace idroid::spawn_files {
namespace d = darwin;

inline bool read_guest(void* out, uint64_t address, size_t n) {
  return vm::range_in_guest(address, n) &&
         copy_local(out, reinterpret_cast<const void*>(address), n) == ssize_t(n);
}

inline int read_program(uint64_t address, char (&name)[1024]) {
  // Do not probe the page following a valid terminating NUL.
  for (size_t at = 0; at < sizeof name;) {
    size_t n = 4096 - ((address + at) & 4095);
    if (n > sizeof name - at) n = sizeof name - at;
    if (!vm::range_in_guest(address + at, n)) return d::EFAULT_;
    auto got = copy_local(name + at, reinterpret_cast<const void*>(address + at), n);
    if (got <= 0) return d::EFAULT_;
    if (memchr(name + at, 0, got)) return 0;
    if (got != ssize_t(n)) return d::EFAULT_;
    at += n;
  }
  return d::ENAMETOOLONG_;
}

enum : int { Open = 0, Close = 1, Dup2 = 2, Inherit = 3, FileportDup2 = 4, Chdir = 5, Fchdir = 6 };
struct Action {
  int32_t type, fd;
  char data[1032];
  int32_t arg() const { int32_t v; memcpy(&v, data, 4); return v; }
  uint64_t fileport() const { uint64_t v; memcpy(&v,data+8,sizeof v); return v; }
  uint16_t mode() const { uint16_t v; memcpy(&v, data + 4, 2); return v; }
  const char* name() const { return data + (type == Open ? 6 : 0); }
};
static_assert(sizeof(Action) == 1040);

class Plan {
  std::unique_ptr<Action[]> actions;
  int count{};
  // Find the original descriptor underlying this action. For a prior
  // OPEN the result does not exist yet. Never perform the open in the
  // parent just to validate a descriptor (it might truncate or block).
  int source(int index, int& fd, int& opened) const {
    opened = -1;
    while (index) {
      const auto& prev = actions[--index];
      if (prev.type == Dup2 && prev.arg() == fd) fd = prev.fd;
      else if (prev.type==FileportDup2 && prev.arg()==fd) { opened=index; return 0; }
      else if (prev.fd == fd && prev.type == Close) return d::EBADF_;
      else if (prev.fd == fd && prev.type == Open) { opened = index; return 0; }
    }
    if (fcntl(fd, F_GETFD) < 0) return d::err(errno);
    return 0;
  }

 public:
  bool empty() const { return !count; }
  void clear() { actions.reset(); count = 0; }
  int snapshot(uint64_t address, uint64_t size) {
    clear();
    if (!size) return 0;
    if (size < 8) return d::EINVAL_;
    int32_t header[2];
    if (!read_guest(header, address, 8)) return d::EFAULT_;
    const int n = header[1];
    if (n < 0 || n > 256 || uint64_t(n) > (size - 8) / sizeof(Action)) return d::EINVAL_;
    if (!n) return 0;
    auto copy = std::unique_ptr<Action[]>(new (std::nothrow) Action[n]);
    if (!copy) return d::ENOMEM_;
    if (!read_guest(copy.get(), address + 8, sizeof(Action) * n)) return d::EFAULT_;
    for (int i = 0; i < n; ++i) {
      auto& a = copy[i];
      if (a.type==FileportDup2) {
        // The Mach name at +4 is unsigned, independent of the fd at +8.
        // Overwrite the opaque bytes at +16 in our private snapshot only.
        if (unsigned(a.arg())>=macpipe::limit) return d::EBADF_;
        uint64_t token;
        if (int e=ipc::fileport_for_spawn(uint32_t(a.fd),token)) return e;
        memcpy(a.data+8,&token,sizeof token);
        continue;
      }
      if (a.type == Open || a.type == Chdir) {
        if (!memchr(a.name(), 0, 1024)) return d::ENAMETOOLONG_;
        if (!*a.name()) return d::ENOENT_;
      }
      if (a.type == Chdir) continue;
      if (a.type < Open || (a.type > Inherit && a.type != Fchdir)) return d::ENOTSUP_;
      if (a.fd < 0 || (a.type != Close && trap::reserved_endpoint(a.fd))) return d::EBADF_;
      if (a.type == Dup2 && (a.arg() < 0 || trap::reserved_endpoint(a.arg()))) return d::EBADF_;
    }
    actions = std::move(copy);
    count = n;
    return 0;
  }

  // Derive the executable lookup base without touching the caller's
  // process or pthread cwd. Each action sees the preceding actions.
  int validate(char* base) const {
    *base = 0;
    if (!count) return 0;
    // Only a directory that is used by a later FCHDIR needs an extra
    // path. Resolve it at OPEN time, before an intervening CHDIR.
    std::unique_ptr<char[]> directories[256];
    for (int i = 0; i < count; ++i) {
      if (actions[i].type != Fchdir) continue;
      int fd = actions[i].fd, opened;
      if (int e = source(i, fd, opened)) return e;
      if (opened >= 0 && !directories[opened]) {
        // No guest directory path is carried by a fileport. Never treat
        // its token as a pathname or open it in the parent to find out.
        if (actions[opened].type==FileportDup2) return d::ENOTSUP_;
        directories[opened].reset(new (std::nothrow) char[path::kMax]);
        if (!directories[opened]) return d::ENOMEM_;
      }
    }
    for (int i = 0; i < count; ++i) {
      const auto& a = actions[i];
      if (a.type == Dup2 || a.type == Inherit || a.type == Fchdir) {
        int fd = a.fd, opened;
        if (int error = source(i, fd, opened)) return error;
        if (a.type != Fchdir) continue;
        if (opened >= 0) strcpy(base, directories[opened].get());
        else if (int error = trap::spawn_directory(fd, base)) return error;
      } else if (a.type == Chdir || directories[i]) {
        char host[path::kMax], dir[path::kMax];
        bool follow = a.type == Chdir || !(a.arg() & (d::O_NOFOLLOW_ | d::O_SYMLINK_));
        if (int e = path::resolve(a.name(), follow, host, dir, *base ? base : nullptr)) return e;
        struct stat st{};
        if ((follow ? stat(host, &st) : path::lstat(host, &st))) return d::err(errno);
        if (!S_ISDIR(st.st_mode)) return d::ENOTDIR_;
        strcpy(a.type == Chdir ? base : directories[i].get(), dir);
      }
    }
    return 0;
  }

  int check_exec_targets() const {
    for (int i=0;i<count;++i)
      if (actions[i].type==FileportDup2 && trap::reserved_endpoint(actions[i].arg()))
        return d::EBADF_;
    return 0;
  }

  int apply(bool* keep, uint32_t uid, uint32_t gid, bool setexec=false) const {
    auto retain = [&](int fd, bool value) { if (unsigned(fd) < 1024) keep[fd] = value; };
    for (int i = 0; i < count; ++i) {
      const auto& a = actions[i];
      if (a.type==FileportDup2) {
        const int to=a.arg();
        if (trap::reserved_endpoint(to)) return d::EBADF_;
        if (int e=ipc::install_spawn_fileport(a.fileport(),to,setexec)) return e;
        retain(to,true);
        continue;
      }
      int fd = a.fd;
      if (a.type != Chdir && trap::reserved_endpoint(fd)) {
        if (a.type == Close) continue;
        return d::EBADF_;
      }
      switch (a.type) {
        case Open: {
          const auto opened = trap::spawn_open(a.name(), a.arg(), a.mode(), uid, gid);
          if (opened.err) return opened.err;
          const int from = int(opened.v0);
          if (from != fd) {
            int rc = trap::net_duplicate_fd(from, fd, -1);
            int error = rc < 0 ? d::err(errno) : 0;
            trap::net_close_fd(from);
            if (error) return error;
          }
          retain(fd, true);
          break;
        }
        case Close:
          // CLOFORK or a reset kqueue may already have removed this fd.
          if (trap::net_close_fd(fd) < 0 && errno != EBADF) return d::err(errno);
          retain(fd, false);
          break;
        case Dup2: {
          const int to = a.arg();
          if (trap::reserved_endpoint(to)) return d::EBADF_;
          if ((fd == to ? macpipe::inherit(fd) : trap::net_duplicate_fd(fd, to, -1)) < 0)
            return d::err(errno);
          retain(to, true);
          break;
        }
        case Inherit:
          if (macpipe::inherit(fd) < 0) return d::err(errno);
          retain(fd, true);
          break;
        case Chdir:
          if (int e = path::chdir(a.name())) return e;
          break;
        case Fchdir: {
          char dir[path::kMax];
          if (int e = trap::spawn_directory(fd, dir)) return e;
          if (int e = path::chdir_fd(fd, dir)) return e;
          break;
        }
        default: return d::ENOTSUP_;
      }
    }
    return 0;
  }
};
}  // namespace idroid::spawn_files
