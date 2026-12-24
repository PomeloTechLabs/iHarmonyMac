// SPDX-License-Identifier: GPL-3.0-or-later

// Darwin Internet sockets and Network.framework's network path queries.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include "mac_tcp_info.h"
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "darwin.h"
#include "gen/trap_names.inc"
#include "kevent.h"
#include "mac_pipe.h"
#include "log.h"
#include "signals.h"
#include "loader.h"
#include "mac_dns.h"
#include "mac_service_script.h"
#include "ipc.h"
#include "proc.h"
#include "mac_link.h"
#include "host_memory.h"
#include "path.h"
#include "shm.h"
#include <iterator>
#include "memobj.h"
#include "trap.h"
#include "vm.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::trap {
namespace {
using namespace idroid::gen;
namespace d = idroid::darwin;

template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }
Sys host(long r) { return r < 0 ? Sys::fail(d::err(errno)) : Sys::ok(static_cast<uint64_t>(r)); }

constexpr uint32_t kLegacyIndex = 4;
constexpr int kIpOutIf = 0x25e0;

// Tracks inert PF_SYSTEM control socketpairs so blocking sends cannot hang if their
// unread peer buffer fills.
constexpr int kInertBits = 1024;
std::atomic<uint64_t> g_inert_ctl[kInertBits / 64];

void set_inert_ctl(int fd, bool v) {
  if (fd < 0 || fd >= kInertBits) return;
  uint64_t bit = 1ull << (fd & 63);
  if (v) g_inert_ctl[fd >> 6].fetch_or(bit, std::memory_order_relaxed);
  else g_inert_ctl[fd >> 6].fetch_and(~bit, std::memory_order_relaxed);
}

bool is_inert_ctl(int fd) {
  return fd >= 0 && fd < kInertBits &&
         (g_inert_ctl[fd >> 6].load(std::memory_order_relaxed) & (1ull << (fd & 63))) != 0;
}

bool fill_random(uint8_t* dst, size_t n) {
  uint8_t tmp[16];
  if (n > sizeof tmp) return false;
  size_t got = 0;
  while (got < n) {
    ssize_t r = getrandom(tmp + got, n - got, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    got += static_cast<size_t>(r);
  }
  memcpy(dst, tmp, n);
  return true;
}

// Darwin sockaddr_un contains a two-byte header and a 104-byte path. Keep
// socket names by inode, not fd, so a launchd listener can be handed off.
// This bounded cache is only for returning names. The filesystem determines
// reachability, lifetime and address collisions, even after an eviction.
constexpr uint32_t kLocalSize = 106;
struct LocalName {
  char path[kLocalSize - 1];
};
struct LocalNames {
  shm::Lock lock;
  struct Entry {
    ino_t ino;
    LocalName local, peer;
  } entries[2048];
  maclink::Cache route;
  maclink::Resolver resolver;
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  service_script::Listener check;
#endif
};
LocalNames* locals;
// Only the full socket profile uses a guest DNS daemon and Unix datagrams.
// Desktop launchd needs stream listeners even with the host DNS bridge.
bool local_datagrams;

// Same IPv4 source and link identity for NECP, IP_OUT_IF and connectx.
// Never hold the shared lock across getifaddrs, which can block.
maclink::Link socket_link(int fd, const sockaddr_storage* address = nullptr) {
  if (!loader::macos_profile()) return {"en0", kLegacyIndex, 3, 1500};
  const auto* six = address && address->ss_family == AF_INET6 ?
      reinterpret_cast<const sockaddr_in6*>(address) : nullptr;
  const uint32_t source = !address ? maclink::source_address(fd) :
      address->ss_family == AF_INET ? reinterpret_cast<const sockaddr_in*>(address)->sin_addr.s_addr : 0;
  if (!source && !six) return {};
  const uint64_t now = maclink::now_ns();
  if (locals) {
    shm::Hold hold(locals->lock);
    if (locals->route.valid(source, now)) return locals->route.link;
  }
  ifaddrs* entries = nullptr;
  if (getifaddrs(&entries)) return {};
  auto link = maclink::find(entries, source, six);
  freeifaddrs(entries);
  if (link.index) link.mtu = maclink::interface_mtu(fd, link.name);
  if (source && link.index && locals) {
    shm::Hold hold(locals->lock);
    if (locals->route.stamp <= now) locals->route = {now, source, link};
  }
  return link;
}

// Desktop profile: enable only the service families tested with launchd.
// Check the volume-relative resolved path, including aliases of /var.
bool desktop_listener(std::string_view path) {
  constexpr std::string_view data = "/System/Volumes/Data";
  if (path.starts_with(data)) path.remove_prefix(data.size());
  if (path.starts_with("/private/")) path.remove_prefix(8);
  // Failed bind leaves launchd retrying these on-demand services even
  // when no local client has requested them. Keep exact filesystem names
  // under the guest root, using LocalPath for both bind and connect.
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  if (service_script::endpoint(path) && getenv("MINE_TEST_LOCAL_SERVICES"))
    return true;
#endif
  if (path == "/var/run/filesystemui.socket" || path == "/var/run/vpncontrol.sock" ||
      path == "/var/run/mDNSResponder" || path == "/var/run/portmap.socket" ||
      path == "/var/run/.sim_diagnosticd_socket" || path == "/var/run/cupsd") return true;
  for (std::string_view prefix : {"/var/rpc/ncalrpc/", "/var/rpc/ncacn_np/"}) {
    if (!path.starts_with(prefix)) continue;
    const auto leaf = path.substr(prefix.size());
    return !leaf.empty() && leaf != "." && leaf != ".." && leaf.find('/') == std::string_view::npos;
  }
  return false;
}

LocalName socket_name(int fd, bool peer, const LocalName* assign = nullptr) {
  struct stat st{};
  if (!locals || fstat(fd, &st) || !S_ISSOCK(st.st_mode)) return {};
  shm::Hold hold(locals->lock);
  auto& e = locals->entries[st.st_ino % std::size(locals->entries)];
  if (e.ino != st.st_ino) {
    if (!assign) return {};
    e = {st.st_ino, {}, {}};
  }
  auto& name = peer ? e.peer : e.local;
  if (assign) name = *assign;
  return name;
}

// Like Mine's privateUnixSocket, shorten long sandbox paths with a pinned
// descriptor. Walk from the root with no symlinks after Darwin resolution.
// Pin the endpoint itself for connect/send, so a concurrent replacement
// cannot redirect a lookup through a host symlink. Never use abstract names.
struct LocalPath {
  int pin = -1;
  LocalName name{};
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  bool service_check=false;
#endif
  ~LocalPath() { if (pin >= 0) close(pin); }
  LocalPath() = default;
  LocalPath(const LocalPath&) = delete;
  LocalPath& operator=(const LocalPath&) = delete;

  int resolve(const uint8_t* src, uint32_t size, bool binding, sockaddr_un& un, socklen_t& len) {
    if (size > kLocalSize) return d::ENAMETOOLONG_;
    memcpy(name.path, src + 2, size - 2);
    if (!name.path[0]) return d::EINVAL_;
    char host[path::kMax];
    if (int e = path::resolve(name.path, !binding, host)) return e;
    const size_t root = path::root_len();
    if (root <= 1 || strncmp(host, path::root(), root) || host[root] != '/' || !host[root+1])
      return d::EACCES_;
    if (!local_datagrams && !desktop_listener(host + root)) return d::EAFNOSUPPORT_;
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    service_check=service_script::endpoint(host+root) && getenv("MINE_TEST_LOCAL_SERVICES");
#endif
    constexpr int flags = O_PATH | O_CLOEXEC | O_NOFOLLOW;
    pin = open(path::root(), flags | O_DIRECTORY);
    if (pin < 0) return d::err(errno);
    char* leaf = host + root + 1;
    for (;;) {
      char* slash = strchr(leaf, '/');
      if (slash) *slash = 0;
      if (!*leaf || !strcmp(leaf, ".") || !strcmp(leaf, "..")) return d::EACCES_;
      if (!slash && binding) break;
      int next = openat(pin, leaf, flags | (slash ? O_DIRECTORY : 0));
      if (next < 0) return d::err(errno);
      close(pin);
      pin = next;
      if (!slash) {
        struct stat st{};
        if (fstat(pin, &st)) return d::err(errno);
        if (!S_ISSOCK(st.st_mode)) return d::ECONNREFUSED_;
        break;
      }
      leaf = slash + 1;
    }
    un.sun_family = AF_UNIX;
    int n = snprintf(un.sun_path, sizeof un.sun_path, "/proc/self/fd/%d%s%s",
                     pin, binding ? "/" : "", binding ? leaf : "");
    if (n < 0 || static_cast<size_t>(n) >= sizeof un.sun_path) return d::ENAMETOOLONG_;
    len = offsetof(sockaddr_un, sun_path) + n + 1;
    return 0;
  }
};

// IPv4 and IPv6 have the same layout after Darwin's length and family bytes.
struct Address {
  LocalPath local;
  sockaddr_storage storage{};
  socklen_t len = sizeof storage;

  sockaddr* ptr() { return reinterpret_cast<sockaddr*>(&storage); }

  int read(uint64_t addr, uint32_t size, bool binding = false) {
    if (size < 2) return d::EINVAL_;
    if (!vm::range_in_guest(addr, size)) return d::EFAULT_;
    auto* src = gp<uint8_t>(addr);
    if (src[1] == 1 && locals)
      return local.resolve(src, size, binding, reinterpret_cast<sockaddr_un&>(storage), len);
    int family = src[1] == 2 ? AF_INET : src[1] == 30 ? AF_INET6 : AF_UNSPEC;
    if (!family) return d::EAFNOSUPPORT_;
    len = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    if (size < len) return d::EINVAL_;
    memcpy(&storage, src, len);
    storage.ss_family = family;
    return 0;
  }

  void write(void* dst, uint32_t* size, int fd = -1, bool peer = false) {
    if (locals && storage.ss_family == AF_UNIX) {
      LocalName name = fd < 0 ? LocalName{} : socket_name(fd, peer);
      uint32_t n = strlen(name.path);
      uint8_t result[kLocalSize] = {static_cast<uint8_t>(2 + n), 1};
      memcpy(result + 2, name.path, n);
      memcpy(dst, result, std::min(*size, 2 + n));
      *size = 2 + n;
      return;
    }
    if (storage.ss_family != AF_INET && storage.ss_family != AF_INET6) {
      *size = 0;
      return;
    }
    uint8_t family = storage.ss_family == AF_INET ? 2 : 30;
    auto* bytes = reinterpret_cast<uint8_t*>(&storage);
    bytes[0] = len;
    bytes[1] = family;
    memcpy(dst, bytes, std::min(*size, len));
    *size = len;
  }
};

// XNU's local datagram send fails with ENOBUFS when the receiver queue
// cannot append the record. Waiting here deadlocks early boot if launchd
// owns the log socket but has not yet started the receiving service.
bool local_datagram(int fd, const Address& destination) {
  if (!locals) return false;
  int domain = destination.storage.ss_family, type;
  socklen_t size = sizeof domain;
  if (!domain && getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &size)) return false;
  return domain == AF_UNIX && !getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) &&
         type == SOCK_DGRAM;
}

Sys sent(ssize_t result, bool datagram) {
  if (datagram && result < 0 && errno == EAGAIN) return Sys::fail(d::err(ENOBUFS));
  return host(result);
}

int message_flags(uint32_t flags) {
  return ((flags & 2) ? MSG_PEEK : 0) | ((flags & 0x40) ? MSG_WAITALL : 0) |
         ((flags & 0x80) ? MSG_DONTWAIT : 0);
}

// Darwin's msghdr has 32-bit vector and control lengths. The iovec array
// itself has the native arm64 layout. No Darwin control messages pass to Linux.
Sys socket_message(int fd, uint64_t addr, int flags, bool receive) {
  struct Header {
    uint64_t name;
    uint32_t name_len;
    iovec* iov;
    int32_t count;
    uint64_t control;
    uint32_t control_len, flags;
  };
  if (!vm::range_in_guest(addr, sizeof(Header))) return Sys::fail(d::EFAULT_);
  auto& h = *gp<Header>(addr);
  if (h.count < 0 || h.count > 1024) return Sys::fail(d::EINVAL_);
  if (h.count > 0) {
    uint64_t iov_addr = reinterpret_cast<uint64_t>(h.iov);
    if (!vm::range_in_guest(iov_addr, static_cast<uint64_t>(h.count) * sizeof(iovec)))
      return Sys::fail(d::EFAULT_);
    for (int32_t i = 0; i < h.count; ++i) {
      uint64_t base = reinterpret_cast<uint64_t>(h.iov[i].iov_base);
      if (h.iov[i].iov_len && !vm::range_in_guest(base, h.iov[i].iov_len))
        return Sys::fail(d::EFAULT_);
    }
  }
  msghdr msg{};
  msg.msg_iov = h.iov;
  msg.msg_iovlen = h.count;
  Address peer;
  if (h.name) {
    if (receive) {
      if (!vm::range_in_guest(h.name, std::min(h.name_len, locals ? kLocalSize : 28u))) return Sys::fail(d::EFAULT_);
    } else if (int e = peer.read(h.name, h.name_len)) {
      return Sys::fail(e);
    }
    msg.msg_name = peer.ptr();
    msg.msg_namelen = peer.len;
  }
  if (!receive) {
    if (h.control_len) {
      struct DarwinRights { uint32_t size; int level, type, port; } rights;
      if (!loader::macos_profile() || h.control_len != sizeof rights) return Sys::fail(d::ENOTSUP_);
      if (!vm::range_in_guest(h.control, sizeof rights)) return Sys::fail(d::EFAULT_);
      memcpy(&rights, gp<void>(h.control), sizeof rights);
      if (rights.size != sizeof rights || rights.level != 0xffff || rights.type != 1)
        return Sys::fail(d::ENOTSUP_);
      return host(macdns::send_status_port(fd, rights.port, msg, flags));
    }
    int sflags = flags | MSG_NOSIGNAL | (is_inert_ctl(fd) ? MSG_DONTWAIT : 0);
    const bool local = local_datagram(fd, peer);
    return sent(sendmsg(fd, &msg, sflags | (local ? MSG_DONTWAIT : 0)), local);
  }
  ssize_t r = recvmsg(fd, &msg, flags);
  if (r < 0 && errno == EFAULT) {
    bool prepared = false;
    for (int32_t i = 0; i < h.count; ++i) {
      if (h.iov[i].iov_len &&
          memobj::prepare_write(reinterpret_cast<uint64_t>(h.iov[i].iov_base), h.iov[i].iov_len))
        prepared = true;
    }
    if (prepared) r = recvmsg(fd, &msg, flags);
  }
  if (r < 0) return Sys::fail(d::err(errno));
  if (h.name) {
    peer.len = msg.msg_namelen;
    peer.write(gp<void>(h.name), &h.name_len);
  }
  h.control_len = 0;
  h.flags = ((msg.msg_flags & MSG_OOB) ? 0x1u : 0u) |
            ((msg.msg_flags & MSG_EOR) ? 0x8u : 0u) |
            ((msg.msg_flags & MSG_TRUNC) ? 0x10u : 0u);
  return Sys::ok(r);
}

Sys open_socket(int domain, int type, int protocol) {
  if (domain == 1 && (local_datagrams || (type == SOCK_STREAM && loader::macos_profile()))) {
    if (protocol || (type != SOCK_STREAM && type != SOCK_DGRAM))
      return Sys::fail(d::EPROTONOSUPPORT_);
    int fd = socket(AF_UNIX, type, 0);
    if (fd >= 0 && type == SOCK_DGRAM) {
      // write/writev do not carry MSG_DONTWAIT. Bound the host queue wait
      // for these calls too, leaving the receiving side blocking.
      timeval timeout{0, 1000};
      setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    }
    if (fd >= 0) set_inert_ctl(fd, false);
    return host(fd);
  }
  if (domain == 2 || domain == 30) {
    if ((type != SOCK_STREAM && type != SOCK_DGRAM) ||
        (protocol && protocol != IPPROTO_TCP && protocol != IPPROTO_UDP))
      return Sys::fail(d::EPROTONOSUPPORT_);
    int fd = socket(domain == 2 ? AF_INET : AF_INET6, type, protocol);
    if (fd >= 0) {
      set_inert_ctl(fd, false);
      if (type == SOCK_STREAM && loader::macos_profile()) kevent::socket_opened(fd);
    }
    return host(fd);
  }
  // PF_SYSTEM: configd needs an event socket even when no events arrive.
  if (domain == 32 && protocol == 1) {
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd >= 0) set_inert_ctl(fd, false);
    return host(fd);
  }
  if (domain == 32 && protocol == 2) {
    // Keep the other end of the inert kernel control socket outside the guest's fd range.
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, pair)) return Sys::fail(d::err(errno));
    int keep = fcntl(pair[1], F_DUPFD_CLOEXEC, 900);
    close(pair[1]);
    if (keep < 0) { close(pair[0]); return Sys::fail(d::EMFILE_); }
    set_inert_ctl(pair[0], true);
    return Sys::ok(pair[0]);
  }
  ILOG(kMissing, "socket domain %d type %d protocol %d", domain, type, protocol);
  return Sys::fail(d::EAFNOSUPPORT_);
}

// Whether a connection's peer is this device itself: 127.0.0.0/8, ::1, or the former mapped
// into IPv6.
bool loopback(const sockaddr_storage& ss) {
  if (ss.ss_family == AF_INET)
    return (ntohl(reinterpret_cast<const sockaddr_in&>(ss).sin_addr.s_addr) >> 24) == 127;
  if (ss.ss_family == AF_INET6) {
    const in6_addr& a6 = reinterpret_cast<const sockaddr_in6&>(ss).sin6_addr;
    return IN6_IS_ADDR_LOOPBACK(&a6) || (IN6_IS_ADDR_V4MAPPED(&a6) && a6.s6_addr[12] == 127);
  }
  return true;  // not an Internet socket: nothing arrives from outside
}

// Listening sockets take connections from inside the device only. The firmware's launchd
// listens for lockdownd (62078) and remote pairing on every interface; on the Android device
// that would put them on its Wi-Fi. Bound to the loopback interface where the host allows it
// (unprivileged since Linux 5.7), so that nothing from outside is even queued; accept_socket
// turns away what arrives where it does not.
Sys listen_socket(int fd, int backlog) {
  int domain = 0;
  socklen_t len = sizeof domain;
  if (!getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len) && (domain == AF_INET || domain == AF_INET6) &&
      setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3) != 0)
    ILOG(kMissing, "listen fd %d: not bound to the loopback interface (%s)", fd, strerror(errno));
  Sys result = host(listen(fd, backlog));
  if (!result.err && (domain == AF_INET || domain == AF_INET6) && loader::macos_profile())
    kevent::socket_listening(fd);
  return result;
}

// (fd, sockaddr* peer, socklen_t* len)
Sys accept_socket(int fd, uint64_t dst, uint64_t len) {
  if (dst && (!vm::range_in_guest(len, 4) || !vm::range_in_guest(dst, std::min(*gp<uint32_t>(len), locals ? kLocalSize : 28u))))
    return Sys::fail(d::EFAULT_);
  Address peer;
  int conn = accept(fd, peer.ptr(), &peer.len);
  if (conn < 0) return Sys::fail(d::err(errno));
  // Through the loopback interface everything is the device's own, whatever address it used.
  char dev[16] = {};
  socklen_t dev_len = sizeof dev;
  bool local = !getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, dev, &dev_len) && !strcmp(dev, "lo");
  if (!local && !loopback(peer.storage)) {
    close(conn);
    return Sys::fail(d::err(ECONNABORTED));
  }
  set_inert_ctl(conn, false);
  if (locals && peer.storage.ss_family == AF_UNIX) {
    auto name = socket_name(fd, false);
    socket_name(conn, false, &name);
  }
  // Darwin's new socket has the listener's O_NONBLOCK; Linux's starts without.
  int flags = fcntl(fd, F_GETFL);
  if (flags >= 0 && (flags & O_NONBLOCK)) fcntl(conn, F_SETFL, fcntl(conn, F_GETFL) | O_NONBLOCK);
  if (dst) peer.write(gp<void>(dst), gp<uint32_t>(len));
  return Sys::ok(static_cast<uint64_t>(conn));
}

Sys connect_socket(int fd, Address& dst) {
  Sys result = host(connect(fd, dst.ptr(), dst.len));
  if (!result.err || result.err == d::EINPROGRESS_) {
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    if (!result.err && dst.storage.ss_family==AF_UNIX && dst.local.service_check && locals) {
      const auto stamp=service_script::Listener::now();
      proc::note_service_connect(stamp);
      locals->check.connected(stamp);
#if defined(MINE_TECH_PREVIEW)
      // The caller may wait here before its first Mach registration.
      // Reuse its normal sampler instead of expiring the exec sample.
      ipc::watch_service_sleep();
#endif
    }
#endif
    if (dst.storage.ss_family == AF_UNIX) socket_name(fd, true, &dst.local.name);
    kevent::socket_connecting(fd);
  }
  return result;
}

Sys socket_option(int fd, const uint64_t* a, bool get) {
  int level = a[1], opt = a[2];
  if (level == IPPROTO_TCP && opt == 0x106 && loader::macos_profile()) {
    if (!get) return Sys::fail(d::ENOPROTOOPT_);
    if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
    auto* len = gp<socklen_t>(a[4]);
    idroid::mactcp::ConnectionInfo info{};
    const socklen_t copied = a[3] ? std::min(*len, socklen_t(sizeof info)) : 0;
    if (copied && !vm::range_in_guest(a[3], copied)) return Sys::fail(d::EFAULT_);
    if (idroid::mactcp::query(fd, info) < 0) return Sys::fail(d::err(errno));
    if (copied) memcpy(gp<void>(a[3]), &info, copied);
    *len = copied;
    return Sys::ok();
  }
  int domain;
  socklen_t domain_len = sizeof domain;
  if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &domain_len) < 0) {
    if (errno == EBADF) return Sys::fail(d::EBADF_);
    // Non-socket descriptors (e.g. eventfd for PF_SYSTEM): advisory options.
    if (get && a[3] && a[4]) {
      if (!vm::range_in_guest(a[4], sizeof(uint32_t))) return Sys::fail(d::EFAULT_);
      uint32_t n = std::min(*gp<uint32_t>(a[4]), 4096u);
      if (n && !vm::range_in_guest(a[3], n)) return Sys::fail(d::EFAULT_);
      if (n) memset(gp<void>(a[3]), 0, n);
    }
    return Sys::ok();
  }
  const bool local_option = locals && domain == AF_UNIX && level == 0xffff &&
                            (opt == 0x1007 || opt == 0x1008 || opt == 0x1001 || opt == 0x1002 ||
                             opt == 0x1005 || opt == 0x1006);
  if (domain != AF_INET && domain != AF_INET6 && !local_option) {
    // Local socket pairs and inert control sockets have advisory options.
    if (get && a[3] && a[4]) {
      if (!vm::range_in_guest(a[4], sizeof(uint32_t))) return Sys::fail(d::EFAULT_);
      uint32_t n = std::min(*gp<uint32_t>(a[4]), 4096u);
      if (n && !vm::range_in_guest(a[3], n)) return Sys::fail(d::EFAULT_);
      if (n) memset(gp<void>(a[3]), 0, n);
    }
    return Sys::ok();
  }
  const bool out_if = get && opt == kIpOutIf && (level == IPPROTO_IP ||
      (level == IPPROTO_IPV6 && domain == AF_INET6 && loader::macos_profile()));
  bool nread = false;
  bool nosigpipe = false;
  bool is_timeval = false;
  if (level == 0xffff) {
    level = SOL_SOCKET;
    switch (opt) {
      case 4: opt = SO_REUSEADDR; break;
      case 8: opt = SO_KEEPALIVE; break;
      case 0x20: opt = SO_BROADCAST; break;
      case 0x200: opt = SO_REUSEPORT; break;
      case 0x1001: opt = SO_SNDBUF; break;
      case 0x1002: opt = SO_RCVBUF; break;
      case 0x1005: opt = SO_SNDTIMEO; is_timeval = true; break;
      case 0x1006: opt = SO_RCVTIMEO; is_timeval = true; break;
      case 0x1007: opt = SO_ERROR; break;
      case 0x1008: opt = SO_TYPE; break;
      case 0x1020: // SO_NREAD
        if (!get || !loader::macos_profile()) return Sys::fail(d::ENOPROTOOPT_);
        nread = true;
        break;
      case 0x1022:
        if (!get) return Sys::ok();  // send uses MSG_NOSIGNAL
        nosigpipe = true;
        break;
      default: return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (level == IPPROTO_IP && opt == 3) {
    opt = IP_TOS;
  } else if (level == IPPROTO_TCP && opt == 1) {
    opt = TCP_NODELAY;
  } else if (level == IPPROTO_TCP && opt == 2 && loader::macos_profile()) {
    opt = TCP_MAXSEG;
  } else if (level == IPPROTO_TCP && opt == 0x10 && loader::macos_profile()) {
    opt = TCP_KEEPIDLE;  // Darwin TCP_KEEPALIVE, seconds
  } else if (level == IPPROTO_TCP && opt == 0x101 && loader::macos_profile()) {
    opt = TCP_KEEPINTVL;
  } else if (level == IPPROTO_TCP && opt == 0x102 && loader::macos_profile()) {
    opt = TCP_KEEPCNT;
  } else if (level == IPPROTO_IPV6 && opt == 27) {
    opt = IPV6_V6ONLY;
  } else if (level == IPPROTO_IPV6 && opt == 36 && loader::macos_profile()) {
    opt = IPV6_TCLASS;
#ifdef IPV6_DONTFRAG
  } else if (level == IPPROTO_IPV6 && opt == 62 && loader::macos_profile()) {
    opt = IPV6_DONTFRAG;
#endif
#ifdef TCP_NOTSENT_LOWAT
  } else if (level == IPPROTO_TCP && opt == 0x201 && loader::macos_profile()) {
    opt = TCP_NOTSENT_LOWAT;
#endif
  } else if (!out_if) {
    return Sys::fail(d::ENOPROTOOPT_);
  }
  // Darwin arm64 struct timeval has 32-bit tv_usec + 4-byte padding; Linux uses 64-bit tv_usec.
  struct DarwinTimeval { int64_t sec; int32_t usec; int32_t pad; };
  static_assert(sizeof(DarwinTimeval) == 16);
  if (is_timeval) {
    if (!get) {
      if (a[4] != sizeof(DarwinTimeval)) return Sys::fail(d::EINVAL_);
      if (!vm::range_in_guest(a[3], sizeof(DarwinTimeval))) return Sys::fail(d::EFAULT_);
      DarwinTimeval dtv;
      memcpy(&dtv, gp<void>(a[3]), sizeof dtv);
      timeval ltv{dtv.sec, dtv.usec};
      return host(setsockopt(fd, level, opt, &ltv, sizeof ltv));
    }
    if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
    auto* len = gp<socklen_t>(a[4]);
    if (*len < sizeof(DarwinTimeval)) return Sys::fail(d::EINVAL_);
    if (!vm::range_in_guest(a[3], sizeof(DarwinTimeval))) return Sys::fail(d::EFAULT_);
    timeval ltv{};
    socklen_t llen = sizeof ltv;
    if (getsockopt(fd, level, opt, &ltv, &llen) < 0) return Sys::fail(d::err(errno));
    DarwinTimeval dtv{ltv.tv_sec, static_cast<int32_t>(ltv.tv_usec), 0};
    memcpy(gp<void>(a[3]), &dtv, sizeof dtv);
    *len = sizeof dtv;
    return Sys::ok();
  }
  if (!get) {
    if (a[4] && !vm::range_in_guest(a[3], a[4])) return Sys::fail(d::EFAULT_);
    return host(setsockopt(fd, level, opt, gp<void>(a[3]), a[4]));
  }
  if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
  auto* len = gp<socklen_t>(a[4]);
  if (level == SOL_SOCKET && opt == SO_ERROR && loader::macos_profile()) {
    // Darwin consumes the pending error once. Translate the complete errno
    // before truncating for sooptcopyout, even for a zero-length query.
    const socklen_t copied = a[3] ? std::min(*len, socklen_t(sizeof(int))) : 0;
    if (copied && !vm::range_in_guest(a[3], copied)) return Sys::fail(d::EFAULT_);
    int value = 0;
    socklen_t size = sizeof value;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &value, &size) < 0)
      return Sys::fail(d::err(errno));
    if (value) value = d::err(value);
    if (copied) memcpy(gp<void>(a[3]), &value, copied);
    *len = copied;
    return Sys::ok();
  }
  if (out_if || nread || nosigpipe || (level == SOL_SOCKET && opt == SO_ERROR)) {
    if (!vm::range_in_guest(a[3], sizeof(int))) return Sys::fail(d::EFAULT_);
    if (*len < sizeof(int)) return Sys::fail(d::EINVAL_);
    int value = 0;
    if (nread) {
      // For datagrams FIONREAD returns the first datagram's length.
      if (::ioctl(fd, FIONREAD, &value) < 0) return Sys::fail(d::err(errno));
      *len = sizeof value;
      memcpy(gp<void>(a[3]), &value, sizeof value);
      return Sys::ok();
    }
    *len = sizeof value;
    if (nosigpipe) {
      value = 1;
    } else if (out_if) {
      // Network.framework associates a connected socket with its NECP path.
      sockaddr_storage peer{};
      socklen_t size = sizeof peer;
      if (!getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &size)) {
        sockaddr_storage local{};
        size = sizeof local;
        if (getsockname(fd, reinterpret_cast<sockaddr*>(&local), &size)) return Sys::fail(d::err(errno));
        value = socket_link(fd, &local).index;
      } else if (errno != ENOTCONN) return Sys::fail(d::err(errno));
    } else {
      if (getsockopt(fd, level, opt, &value, len) < 0) return Sys::fail(d::err(errno));
      if (value) value = d::err(value);
    }
    *gp<int>(a[3]) = value;
    return Sys::ok();
  }
  if (*len && !vm::range_in_guest(a[3], *len)) return Sys::fail(d::EFAULT_);
  return host(getsockopt(fd, level, opt, gp<void>(a[3]), len));
}

// A UDP connect selects a route without sending any packets.
maclink::Link ipv4_route(uint32_t* source=nullptr) {
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return {};
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(80);
  dst.sin_addr.s_addr = htonl(0xc0000201);
  maclink::Link link{};
  if (!connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof dst)) link = socket_link(fd);
  if (source && link.index) *source=maclink::source_address(fd);
  close(fd);
  return link;
}

maclink::PathInfo path_info(uint32_t index, uint32_t source) {
  if (!locals || !index || !source) return {};
  shm::Hold hold(locals->lock);
  return locals->resolver.for_route(index,source,maclink::now_ns());
}

Sys necp_action(const uint64_t* a) {
  if (fcntl(static_cast<int>(a[0]), F_GETFD) < 0) return Sys::fail(d::EBADF_);
  auto* id = gp<uint8_t>(a[2]);
  auto* buf = gp<uint8_t>(a[4]);
  size_t size = a[5];
  if (a[3] && !vm::range_in_guest(a[2], a[3])) return Sys::fail(d::EFAULT_);
  if (size && !vm::range_in_guest(a[4], size)) return Sys::fail(d::EFAULT_);
  if (a[1] == 9) {  // COPY_INTERFACE
    // Darwin necp_interface_details uses IFXNAMSIZ (IFNAMSIZ + 8).
    // This is a guest wire layout, independent of the host's ifreq.
    struct Interface {
      char name[24];
      uint32_t index, generation, type, delegate, flags, mtu;
    };
    static_assert(sizeof(Interface) == 48 && __builtin_offsetof(Interface, flags) == 40);
    if (a[3] != 4 || size < sizeof(Interface)) return Sys::fail(d::EINVAL_);
    uint32_t req_index = 0;
    memcpy(&req_index, id, sizeof req_index);
    Interface iface{};
    if (req_index == 1) iface = {"lo0", 1, 1, 1, 0, 0, 16384};
    else {
      uint32_t source=0;
      const auto link = ipv4_route(&source);
      if (!req_index || req_index != link.index) return Sys::fail(d::ENOENT_);
      const bool dns=!loader::macos_profile() || !getenv("MINE_DESKTOP_NET") ||
                     path_info(link.index,source).generation;
      iface = {{}, link.index, 1, link.type, 0, dns ? 0x1400u : 0x1000u, link.mtu ? link.mtu : 1500u};
      static_assert(sizeof link.name <= sizeof iface.name);
      memcpy(iface.name, link.name, sizeof link.name);
    }
    memset(buf, 0, size);
    memcpy(buf, &iface, sizeof iface);
    return Sys::ok();
  }
  if (a[3] != 16) return Sys::fail(d::EINVAL_);
  switch (a[1]) {
    case 1:  // ADD
      if (!fill_random(id, 16)) return Sys::fail(d::EIO_);
      id[9] &= ~1;
      return Sys::ok();
    case 2: case 18: return Sys::ok();
    case 4: case 16: case 26: {
      static constexpr uint8_t empty[16]{};
      if (!memcmp(id, empty, 16)) return Sys::fail(d::ENOENT_);
      uint32_t source=0;
      const auto link=ipv4_route(&source);
      const auto length = maclink::path_result(buf, size, link, loader::macos_profile(),path_info(link.index,source));
      return length ? Sys::ok(length) : Sys::fail(d::ERANGE_);
    }
    case 8: { // NECP_CLIENT_ACTION_COPY_AGENT
      if (!locals || !loader::macos_profile()) return Sys::fail(d::ENOTSUP_);
      if (!size) return Sys::fail(d::EINVAL_);
      uint32_t source=0;
      const auto link=ipv4_route(&source);
      maclink::Resolver resolver;
      {
        shm::Hold hold(locals->lock);
        resolver=locals->resolver;
      }
      uint8_t uuid[16], reply[sizeof(maclink::AgentHeader)+sizeof resolver.state.data];
      if (copy_local(uuid,id,sizeof uuid)!=sizeof uuid) return Sys::fail(d::EFAULT_);
      const auto path=resolver.for_route(link.index,source,maclink::now_ns());
      const int error=resolver.copy_agent(uuid,reply,std::min(size,sizeof reply),path);
      if (error) return Sys::fail(d::err(error));
      const auto length=sizeof(maclink::AgentHeader)+resolver.bytes;
      return copy_local(buf,reply,length)==ssize_t(length) ? Sys::ok() : Sys::fail(d::EFAULT_);
    }
    case 17:  // ADD_FLOW
      if (size < 36) return Sys::fail(d::EINVAL_);
      if (!fill_random(buf + 16, 16)) return Sys::fail(d::EIO_);
      buf[25] |= 1;
      return Sys::ok();
    default: return Sys::fail(d::ENOTSUP_);
  }
}
}  // namespace

Sys net_publish_resolver(const uint64_t* a) {
  maclink::PathState state{};
  if (!locals || !a[4] || a[2] || a[5]<12 || a[5]>sizeof state) return Sys::fail(d::EINVAL_);
  if (!vm::range_in_guest(a[4],a[5]) ||
      copy_local(&state,gp<const void>(a[4]),a[5])!=ssize_t(a[5])) return Sys::fail(d::EFAULT_);
  if (state.internet>1 || state.index>UINT16_MAX) return Sys::fail(d::EINVAL_);
  shm::Hold hold(locals->lock);
  locals->resolver.update(state,uint32_t(a[5]-12),maclink::now_ns());
  return Sys::ok();
}

// SIOCGCONNINFO for one established Internet flow. A probe must not
// consume SO_ERROR, initiate a connection or report speculative endpoints.
Sys net_connection_info(int fd, uint64_t addr) {
  maclink::ConnectionInfo info;
  if (!addr || !vm::range_in_guest(addr, sizeof info) ||
      copy_local(&info, gp<const void>(addr), sizeof info) != sizeof info)
    return Sys::fail(d::EFAULT_);
  if (info.cid > 1 || info.aux || info.aux_len) return Sys::fail(d::ENOTSUP_);
  sockaddr_storage local{}, peer{};
  socklen_t size = sizeof local;
  if (getsockname(fd, reinterpret_cast<sockaddr*>(&local), &size)) return Sys::fail(d::err(errno));
  if (local.ss_family != AF_INET && local.ss_family != AF_INET6) return Sys::fail(d::EAFNOSUPPORT_);
  size = sizeof peer;
  if (getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &size)) return Sys::fail(d::err(errno));
  if (peer.ss_family != local.ss_family) return Sys::fail(d::EAFNOSUPPORT_);
  uint8_t src[sizeof(sockaddr_in6)], dst[sizeof(sockaddr_in6)];
  const size_t src_cap = info.src ? info.src_len : 0, dst_cap = info.dst ? info.dst_len : 0;
  info.src_len = maclink::endpoint(local, src, src_cap);
  info.dst_len = maclink::endpoint(peer, dst, dst_cap);
  const size_t ns = std::min<size_t>(info.src_len, src_cap);
  const size_t nd = std::min<size_t>(info.dst_len, dst_cap);
  if ((ns && !vm::range_in_guest(info.src, ns)) || (nd && !vm::range_in_guest(info.dst, nd)))
    return Sys::fail(d::EFAULT_);
  info.flags = 2; // CIF_CONNECTED
  info.index = socket_link(fd, &local).index;
  info.error = 0;
  info.aux_type = 0;
  if ((ns && copy_local(gp<void>(info.src), src, ns) != ssize_t(ns)) ||
      (nd && copy_local(gp<void>(info.dst), dst, nd) != ssize_t(nd)) ||
      copy_local(gp<void>(addr), &info, sizeof info) != sizeof info)
    return Sys::fail(d::EFAULT_);
  return Sys::ok();
}

void net_fd_closed(int fd) { set_inert_ctl(fd, false); }

// The static NDK resolver cannot query this phone's DNS. Use Android's resolver
// socket for AF_INET / SOCK_STREAM results, with the app's default network.
Sys resolve4(const uint64_t* a) {
  if (!a[5] || a[5] > 254) return Sys::fail(d::EINVAL_);
  if (!vm::range_in_guest(a[4], a[5]) || !vm::range_in_guest(a[3], sizeof(size_t)))
    return Sys::fail(d::EFAULT_);
  const char* name = gp<char>(a[4]);
  for (size_t i = 0; i < a[5]; ++i)
    if (static_cast<unsigned char>(name[i]) <= ' ') return Sys::fail(d::EINVAL_);
  auto* len = gp<size_t>(a[3]);
  size_t cap = *len;
  *len = 0;
  if (!cap) return Sys::ok();
  if (!vm::range_in_guest(a[2], cap)) return Sys::fail(d::EFAULT_);
#ifdef __OHOS__
  char host_name[255]{};
  memcpy(host_name, name, a[5]);
  macdns::Record records[16];
  size_t count = macdns::lookup(host_name, AF_INET, records, 16);
  for (size_t i = 0; i < count && *len + 4 <= cap; ++i) {
    memcpy(gp<uint8_t>(a[2]) + *len, records[i].data, 4);
    *len += 4;
  }
#else
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return Sys::fail(d::err(errno));
  timeval tv{5, 0};
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  sockaddr_un server{AF_UNIX, "/dev/socket/dnsproxyd"};
  char query[320];
  int n = snprintf(query, sizeof query, "getaddrinfo %.*s ^ 0 2 1 6 0", int(a[5]), name) + 1;
  char status[4];
  if (connect(fd, reinterpret_cast<sockaddr*>(&server), sizeof server) == 0 &&
      send(fd, query, n, MSG_NOSIGNAL) == n && recv(fd, status, 4, MSG_WAITALL) == 4 &&
      !memcmp(status, "222", 4)) {
    // Presence, flags, family, type, protocol and address length are big-endian.
    // The sockaddr itself is native. No canonical name was requested.
    uint32_t present;
    struct Result { uint32_t header[5]; sockaddr_in addr; uint32_t canon_len; } result;
    static_assert(sizeof(Result) == 40);
    while (*len + 4 <= cap && recv(fd, &present, sizeof present, MSG_WAITALL) == sizeof present && present &&
           recv(fd, &result, sizeof result, MSG_WAITALL) == sizeof result &&
           ntohl(result.header[4]) == sizeof(sockaddr_in) &&
           result.addr.sin_family == AF_INET && !result.canon_len) {
      memcpy(gp<uint8_t>(a[2]) + *len, &result.addr.sin_addr, 4);
      *len += 4;
    }
  }
  close(fd);
#endif
  return Sys::ok();
}

#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
unsigned service_socket_demand(uint64_t& stamp) {
  return locals ? locals->check.demand(service_script::Listener::now(),&stamp) : 0;
}
#endif

void init_local_sockets(bool datagrams) {
  locals = shm::make<LocalNames>();
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  new (&locals->check) service_script::Listener{};
#endif
  local_datagrams = datagrams;
  ILOG(kLoad, "macOS path sockets stream=1 datagram=%d hostDNS=%d", datagrams, !datagrams);
}

bool net_call(int n, const uint64_t* a, Sys* out) {
  int fd = a[0];
  switch (n) {
    case B_socket: *out = open_socket(a[0], a[1], a[2]); return true;
    case B_socketpair: {
      if (!vm::range_in_guest(a[3], sizeof(int[2]))) { *out = Sys::fail(d::EFAULT_); return true; }
      int pair[2];
      int domain = a[0] == 1 ? AF_UNIX : int(a[0]);
      *out = host(socketpair(domain, a[1], a[2], pair));
      if (!out->err) {
        set_inert_ctl(pair[0], false);
        set_inert_ctl(pair[1], false);
        memcpy(gp<void>(a[3]), pair, sizeof pair);
      }
      return true;
    }
    case B_connectx: {
      struct Endpoints {
        uint32_t srcif;
        uint64_t src;
        uint32_t src_len;
        uint64_t dst;
        uint32_t dst_len;
      };
      if (!vm::range_in_guest(a[1], sizeof(Endpoints))) { *out = Sys::fail(d::EFAULT_); return true; }
      if (a[6] && !vm::range_in_guest(a[6], sizeof(size_t))) { *out = Sys::fail(d::EFAULT_); return true; }
      if (a[7] && !vm::range_in_guest(a[7], sizeof(uint32_t))) { *out = Sys::fail(d::EFAULT_); return true; }
      Endpoints ep;
      memcpy(&ep, gp<void>(a[1]), sizeof ep);
      if (a[5] || (ep.srcif && ep.srcif != (loader::macos_profile() ? ipv4_route().index : kLegacyIndex))) { *out = Sys::fail(d::ENOTSUP_); return true; }
      Address dst, src;
      int e = dst.read(ep.dst, ep.dst_len);
      // WebKit retries QUIC path migration indefinitely without NECP flow
      // registrations. Let its TCP candidate win before it starts migrating.
      if (!e && dst.storage.ss_family == AF_INET &&
          reinterpret_cast<sockaddr_in*>(dst.ptr())->sin_port == htons(443) &&
          std::string_view(g_exe_path).ends_with("/com.apple.WebKit.Networking")) {
        int type;
        socklen_t length = sizeof type;
        if (!getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) && type == SOCK_DGRAM)
          e = d::err(ENETUNREACH);
      }
      if (!e && ep.src) {
        e = src.read(ep.src, ep.src_len, true);
        if (!e && bind(fd, src.ptr(), src.len) < 0) e = d::err(errno);
      }
      *out = e ? Sys::fail(e) : connect_socket(fd, dst);
      if (!out->err || out->err == d::EINPROGRESS_) {
        if (a[6]) *gp<size_t>(a[6]) = 0;
        if (a[7]) *gp<uint32_t>(a[7]) = 1;
      }
      return true;
    }
    case B_bind: case B_connect: case B_connect_nocancel: {
      if (n != B_bind && !local_datagrams && loader::macos_profile() && a[2] <= kLocalSize &&
          vm::range_in_guest(a[1], a[2]) && macdns::endpoint(gp<uint8_t>(a[1]), a[2])) {
        *out = host(macdns::attach(fd));
        // attach() replaces the client socket while retaining its flags.
        if (!out->err) macpipe::remember(fd);
        ILOG(kLoad, "macOS DNS client %s status %d", g_exe_path, int(out->err));
        return true;
      }
      Address addr;
      int e = addr.read(a[1], a[2], n == B_bind);
      if (e == d::EAFNOSUPPORT_ && n != B_bind && gp<uint8_t>(a[1])[1] == 32)
        *out = Sys::ok();  // PF_SYSTEM control socket
      else if (e) *out = Sys::fail(e);
      else if (n == B_bind) {
        *out = host(bind(fd, addr.ptr(), addr.len));
        if (!out->err && addr.storage.ss_family == AF_UNIX) {
          socket_name(fd, false, &addr.local.name);
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
          if (addr.local.service_check && locals) locals->check.bound(fd);
#endif
        }
      } else *out = connect_socket(fd, addr);
      return true;
    }
    case B_getsockname: case B_getpeername: case B_recvfrom: case B_recvfrom_nocancel: {
      bool recv = n == B_recvfrom || n == B_recvfrom_nocancel;
      uint64_t dst = a[recv ? 4 : 1], len = a[recv ? 5 : 2];
      if ((!recv || dst) && (!vm::range_in_guest(len, 4) ||
          !vm::range_in_guest(dst, std::min(*gp<uint32_t>(len), locals ? kLocalSize : 28u)))) {
        *out = Sys::fail(d::EFAULT_);
        return true;
      }
      Address addr;
      ssize_t r;
      if (recv) {
        auto receive = [&] {
          return recvfrom(fd, gp<void>(a[1]), a[2], message_flags(a[3]),
                          dst ? addr.ptr() : nullptr, dst ? &addr.len : nullptr);
        };
        r = receive();
        if (r < 0 && errno == EFAULT && memobj::prepare_write(a[1], a[2])) r = receive();
      } else {
        r = n == B_getpeername ? getpeername(fd, addr.ptr(), &addr.len)
                              : getsockname(fd, addr.ptr(), &addr.len);
      }
      if (r >= 0 && dst) addr.write(gp<void>(dst), gp<uint32_t>(len), recv ? -1 : fd, n == B_getpeername);
      *out = host(r);
      return true;
    }
    case B_sendto: case B_sendto_nocancel: {
      Address addr;
      int e = a[4] ? addr.read(a[4], a[5]) : 0;
      int sflags = MSG_NOSIGNAL | message_flags(a[3]) | (is_inert_ctl(fd) ? MSG_DONTWAIT : 0);
      const bool local = !e && local_datagram(fd, addr);
      if (local) sflags |= MSG_DONTWAIT;
      *out = e ? Sys::fail(e) : sent(sendto(fd, gp<void>(a[1]), a[2], sflags,
                                             a[4] ? addr.ptr() : nullptr, a[4] ? addr.len : 0), local);
      return true;
    }
    case B_sendmsg: case B_sendmsg_nocancel: case B_recvmsg: case B_recvmsg_nocancel:
      *out = socket_message(fd, a[1], message_flags(a[2]), n == B_recvmsg || n == B_recvmsg_nocancel);
      return true;
    case B_listen: *out = listen_socket(fd, static_cast<int>(a[1])); return true;
    case B_accept: case B_accept_nocancel: *out = accept_socket(fd, a[1], a[2]); return true;
    case B_shutdown: *out = host(shutdown(fd, a[1])); return true;
    case B_getsockopt: case B_setsockopt:
      *out = socket_option(fd, a, n == B_getsockopt);
      return true;
    case B_necp_open: *out = host(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)); return true;
    case B_necp_client_action: *out = necp_action(a); return true;
    default: return false;
  }
}
}  // namespace idroid::trap
