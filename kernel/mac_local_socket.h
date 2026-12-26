// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string_view>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>

namespace idroid::macsocket {
using std::string_view;

// Input is relative to the *verified guest root* after path::resolve.
// Never match a host path, an abstract name or an arbitrary /var/run job.
constexpr string_view logical(string_view path) {
  constexpr string_view data = "/System/Volumes/Data/";
  if (path.starts_with(data)) path.remove_prefix(data.size() - 1);
  if (path.starts_with("/private/var/") || path.starts_with("/private/tmp/")) path.remove_prefix(8);
  return path;
}

constexpr bool components(string_view path) {
  for (;;) {
    const auto slash = path.find('/');
    const auto part = path.substr(0, slash);
    if (part.empty() || part == "." || part == ".." || part.find(char(0)) != part.npos) return false;
    if (slash == path.npos) return true;
    path.remove_prefix(slash + 1);
  }
}

constexpr bool temporary(string_view path) {
  for (string_view prefix : {"/tmp/", "/var/tmp/"})
    if (path.starts_with(prefix)) return components(path.substr(prefix.size()));
  constexpr string_view folders = "/var/folders/";
  if (!path.starts_with(folders)) return false;
  path.remove_prefix(folders.size());
  constexpr string_view key = "0123456789abcdefghijklmnopqrstuvwxyz_";
  return path.size() > 36 && path[2] == '/' && path.substr(33, 3) == "/T/" &&
         path.substr(0, 2).find_first_not_of(key) == path.npos &&
         path.substr(3, 30).find_first_not_of(key) == path.npos && components(path.substr(36));
}

constexpr string_view containers = "/Users/mine-test/Library/Containers/";
constexpr bool own_data(string_view path, string_view home) {
  if (!home.starts_with(containers)) return false;
  home.remove_prefix(containers.size());
  if (home.ends_with("/Data")) home.remove_suffix(5);
  if (home.empty() || home.front() == '.' || home.find('/') != home.npos ||
      !path.starts_with(containers)) return false;
  path.remove_prefix(containers.size());
  if (!path.starts_with(home)) return false;
  path.remove_prefix(home.size());
  return path.starts_with("/Data/") && components(path.substr(6));
}

constexpr bool application_support(string_view path) {
  constexpr string_view support = "/Users/mine-test/Library/Application Support/";
  if (!path.starts_with(support)) return false;
  path.remove_prefix(support.size());
  return path.find('/') != path.npos && components(path);
}

// 26B131 com.openssh.ssh-agent uses SecureSocketWithKey = SSH_AUTH_SOCK.
// Only PID 1 can bind this listener. Clients also need its private directory.
constexpr bool launch_listener(string_view path) {
  constexpr string_view prefix = "/var/run/com.apple.launchd.";
  if (!path.starts_with(prefix)) return false;
  path.remove_prefix(prefix.size());
  return path.size() == 20 && path.substr(10) == "/Listeners" &&
         path.substr(0, 10).find_first_not_of(
             "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") == path.npos;
}

// Some Linux AF_UNIX implementations count the whole head skb even after
// a partial stream read. Peek without consuming it. Reuse a bounded scratch
// page across iovecs so a peer cannot force an allocation. Large queues keep
// the kernel estimate. Datagram FIONREAD already describes the first record.
inline int readable(int fd, int& bytes) {
  if (ioctl(fd, FIONREAD, &bytes) < 0) return -1;
  if (bytes <= 0 || bytes > 64 * 4096) return 0;
  int type = 0;
  socklen_t size = sizeof type;
  if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) < 0) return -1;
  if (type != SOCK_STREAM) return 0;
  char scratch[4096];
  iovec pages[64];
  msghdr msg{};
  msg.msg_iov = pages;
  for (int remaining = bytes; remaining > 0; remaining -= 4096)
    pages[msg.msg_iovlen++] = {scratch, remaining < 4096 ? size_t(remaining) : sizeof scratch};
  const auto n = recvmsg(fd, &msg, MSG_PEEK | MSG_DONTWAIT);
  if (n >= 0) bytes = static_cast<int>(n);
  return 0;
}
}  // namespace idroid::macsocket
