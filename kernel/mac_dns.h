// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Darwin libsystem_info uses DNSServiceQueryRecord on a shared connection.
// Implement the address-query subset of mDNSResponder's dnssd_ipc.h v1.
// There's no network listener. Each guest client gets a private socketpair.
#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <strings.h>
#include <fcntl.h>
#include <netdb.h>
#include <initializer_list>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace idroid::macdns {

struct Record {
  uint16_t type, length;
  unsigned char data[16];
};
inline constexpr size_t kAddressesPerFamily = 16;
static_assert(sizeof(Record) == 20);

// Only unicast hostnames reach the host resolver. A multicast .local
// question must never escape onto a different network as a DNS query.
inline bool multicast_name(const char* name, size_t len) {
  while (len && name[len - 1] == '.') --len;
  return len >= 5 && (len == 5 || name[len - 6] == '.') &&
         !strncasecmp(name + len - 5, "local", 5);
}
inline bool unicast_name(const char* name, size_t len) {
  if (!len || len > 254) return false;
  if (name[len - 1] == '.') --len;
  if (!len || len > 253) return false;
  size_t label = 0;
  for (size_t i = 0; i < len; ++i) {
    const unsigned char c = name[i];
    if (c == '.') {
      if (!label) return false;
      label = 0;
    } else {
      if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_') || ++label > 63) return false;
    }
  }
  return label && !multicast_name(name, len);
}

// A dual-stack answer may be sorted entirely by address family. Do not
// report NoSuchRecord for a family just because the other filled the buffer.
inline size_t collect_records(const addrinfo* items, Record* records, size_t cap, size_t per_family) {
  size_t v4 = 0, v6 = 0;
  size_t count = 0;
  for (auto* p = items; p && count < cap; p = p->ai_next) {
    if (!p->ai_addr) continue;
    Record r{};
    if (p->ai_family == AF_INET && p->ai_addrlen >= sizeof(sockaddr_in)) {
      if (v4 >= per_family) continue;
      r.type = 1; r.length = 4;
      memcpy(r.data, &reinterpret_cast<const sockaddr_in*>(p->ai_addr)->sin_addr, 4);
    } else if (p->ai_family == AF_INET6 && p->ai_addrlen >= sizeof(sockaddr_in6)) {
      if (v6 >= per_family) continue;
      r.type = 28; r.length = 16;
      memcpy(r.data, &reinterpret_cast<const sockaddr_in6*>(p->ai_addr)->sin6_addr, 16);
    } else continue;
    size_t i = 0;
    while (i < count && (records[i].type != r.type || memcmp(records[i].data, r.data, r.length))) ++i;
    if (i != count) continue;
    records[count++] = r;
    if (r.type == 1) ++v4;
    else ++v6;
  }
  return count;
}

inline size_t lookup(const char* domain, int family, Record* records, size_t cap) {
  // Legacy stream clients don't use the XPC hostname validator.
  if (multicast_name(domain, strlen(domain))) return 0;
  addrinfo hints{}, *items = nullptr;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_family = family;
  if (getaddrinfo(domain, nullptr, &hints, &items)) return 0;
  const size_t count = collect_records(items, records, cap, kAddressesPerFamily);
  if (items) freeaddrinfo(items);
  return count;
}

struct Header {
  uint32_t version, size, flags, operation;
  uint8_t context[8];
  uint32_t index;
};
static_assert(sizeof(Header) == 28);

inline bool write_all(int fd, const void* data, size_t count) {
  auto* p = static_cast<const char*>(data);
  while (count) {
    ssize_t n = send(fd, p, count, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    p += n;
    count -= n;
  }
  return true;
}

inline bool status(int fd, int code) {
  uint32_t value = htonl(static_cast<uint32_t>(code));
  return write_all(fd, &value, sizeof value);
}

inline bool result(int fd, Header request, const char* name, const Record& rr, bool more) {
  uint8_t packet[sizeof(Header) + 12 + 256 + 6 + 16 + 4];
  uint8_t* p = packet + sizeof(Header);
  auto put32 = [&](uint32_t value) { value = htonl(value); memcpy(p, &value, 4); p += 4; };
  auto put16 = [&](uint16_t value) { value = htons(value); memcpy(p, &value, 2); p += 2; };
  put32(2u | (more ? 1u : 0u)); // Add | MoreComing
  put32(0);
  put32(rr.length ? 0 : -65554);  // kDNSServiceErr_NoSuchRecord
  const size_t len = strlen(name);
  if (!len || len > 254 || rr.length > 16) return false;
  memcpy(p, name, len); p += len;
  if (p[-1] != '.') *p++ = '.';
  *p++ = 0;
  put16(rr.type); put16(1); put16(rr.length);
  memcpy(p, rr.data, rr.length); p += rr.length;
  put32(0);  // getaddrinfo exposes no TTL, let the host manage caching.
  request.size = htonl(static_cast<uint32_t>(p - packet - sizeof(Header)));
  request.flags = request.index = 0;
  request.operation = htonl(ntohl(request.operation) == 8 ? 68 : 72);
  memcpy(packet, &request, sizeof request);
  return write_all(fd, packet, p - packet);
}

// DNS-SD uses an extra socket for synchronous errors on shared connections.
// The client attaches it to the last byte, which can arrive separately.
struct ResponsePort {
  int fd = -1;
  ~ResponsePort() { if (fd >= 0) close(fd); }
  bool receive(int stream, unsigned char* bytes, size_t size) {
    while (size) {
      alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
      iovec iov{bytes, size};
      msghdr msg{};
      msg.msg_iov = &iov;
      msg.msg_iovlen = 1;
      msg.msg_control = control;
      msg.msg_controllen = sizeof control;
      ssize_t n = recvmsg(stream, &msg, MSG_CMSG_CLOEXEC);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) return false;
      if (auto* c = CMSG_FIRSTHDR(&msg)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) return false;
        const size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        const bool valid = count == 1 && fd < 0;
        for (size_t i = 0; i < count; ++i) {
          int item;
          memcpy(&item, CMSG_DATA(c) + i * sizeof(int), sizeof item);
          if (valid) fd = item;
          else close(item);
        }
        if (!valid) return false;
      }
      if (msg.msg_flags & MSG_CTRUNC) return false;
      bytes += n;
      size -= n;
    }
    return true;
  }
};

inline bool next_request(int stream, bool& shared) {
  Header h{};
  ResponsePort port;
  if (!port.receive(stream, reinterpret_cast<unsigned char*>(&h), sizeof h) ||
      ntohl(h.version) != 1) return false;
  unsigned char body[4096];
  size_t size = ntohl(h.size);
  if (size > sizeof body || !port.receive(stream, body, size)) return false;
  const uint32_t op = ntohl(h.operation);
  if (op == 63) return true;  // cancel: results are single-shot
  if (op == 1 && !shared && !size) {
    shared = true;
    return status(stream, 0);
  }
  const bool async = (ntohl(h.flags) & 4u) != 0;
  if (shared && !async && port.fd < 0) return false;
  auto ack = [&](int code) { return async || status(port.fd >= 0 ? port.fd : stream, code); };
  if (op != 8 && op != 15) return ack(-65544); // Unsupported
  size_t offset = shared && !async ? 1 : 0;
  if (offset && (!size || body[0])) return ack(-65540);
  if (size < offset + 13) return ack(-65540);
  uint32_t families = 0;
  if (op == 15) {
    memcpy(&families, body + offset + 8, 4);
    families = ntohl(families);
  }
  offset += op == 8 ? 8 : 12;
  const char* name = reinterpret_cast<const char*>(body + offset);
  size_t len = strnlen(name, size - offset);
  if (!len || len > 254 || len == size - offset) return ack(-65540);
  uint16_t type = 0;
  if (op == 8) {
    offset += len + 1;
    if (size - offset < 4) return ack(-65540);
    type = (body[offset] << 8) | body[offset + 1];
    if (body[offset + 2] || body[offset + 3] != 1) return ack(-65544);
    families = type == 1 ? 1 : type == 28 ? 2 : 0;
  }
  if (!ack(0)) return false;
  if (op == 8 && !families) return result(stream, h, name, Record{type, 0, {}}, false);
  // A missing family contributes a single negative result in its own quota.
  Record records[2 * kAddressesPerFamily]{};
  size_t count = lookup(name, families == 1 ? AF_INET : families == 2 ? AF_INET6 : AF_UNSPEC,
                        records, sizeof records / sizeof *records);
  bool v4 = false, v6 = false;
  for (size_t i = 0; i < count; ++i) {
    v4 |= records[i].type == 1;
    v6 |= records[i].type == 28;
  }
  if (!v4 && families != 2) records[count++].type = 1;
  if (!v6 && families != 1) records[count++].type = 28;
  for (size_t i = 0; i < count; ++i)
    if (!result(stream, h, name, records[i], i + 1 < count)) return false;
  return true;
}

struct Channel {
  std::atomic<int> worker{-1};
  std::atomic<ino_t> client{0};
};
inline Channel channels[16];

inline void* serve(void* arg) {
  Channel& c = *static_cast<Channel*>(arg);
  int fd = c.worker.load();
  bool shared = false;
  while (next_request(fd, shared)) {}
  c.client.store(0);
  close(fd);
  c.worker.store(-1);
  return nullptr;
}

inline void after_fork() {
  for (auto& c : channels) {
    int fd = c.worker.exchange(-1);
    if (fd >= 0) close(fd);
    c.client.store(0);
  }
}

inline bool client(int fd) {
  struct stat st{};
  if (fstat(fd, &st) || !S_ISSOCK(st.st_mode)) return false;
  for (auto& c : channels)
    if (st.st_ino && c.client.load() == st.st_ino) return true;
  return false;
}

inline bool local_stream(int fd) {
  int value = 0;
  socklen_t len = sizeof value;
  return !getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &value, &len) && value == AF_UNIX &&
         !getsockopt(fd, SOL_SOCKET, SO_TYPE, &value, &len) && value == SOCK_STREAM;
}

// Restrict the status descriptor to a local stream and only send to our own
// worker. Other guest sockets still cannot pass descriptors.
inline ssize_t send_status_port(int fd, int port, msghdr msg, int flags) {
  if (!client(fd) || port < 0 || port >= 1024 || !local_stream(port) || msg.msg_name ||
      msg.msg_iovlen != 1 || msg.msg_iov[0].iov_len != 1) {
    errno = ENOTSUP;
    return -1;
  }
  alignas(cmsghdr) char bytes[CMSG_SPACE(sizeof port)]{};
  msg.msg_control = bytes;
  msg.msg_controllen = sizeof bytes;
  auto* c = CMSG_FIRSTHDR(&msg);
  c->cmsg_len = CMSG_LEN(sizeof port);
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_level = SOL_SOCKET;
  memcpy(CMSG_DATA(c), &port, sizeof port);
  return sendmsg(fd, &msg, flags | MSG_NOSIGNAL);
}

inline bool endpoint(const unsigned char* address, size_t len) {
  if (len < 3 || len > 106 || address[1] != 1) return false;
  const auto* path = reinterpret_cast<const char*>(address + 2);
  const size_t n = strnlen(path, len - 2);
  for (auto* s : {"/var/run/mDNSResponder", "/private/var/run/mDNSResponder"})
    if (strlen(s) == n && !memcmp(path, s, n)) return true;
  return false;
}

inline int attach(int fd) {
  if (!local_stream(fd)) { errno = EINVAL; return -1; }
  Channel* slot = nullptr;
  for (auto& c : channels) {
    int empty = -1;
    if (c.worker.compare_exchange_strong(empty, -2)) { slot = &c; break; }
  }
  if (!slot) { errno = EMFILE; return -1; }
  int pair[2] = {-1, -1};
  int error = 0, worker = -1;
  struct stat st{};
  const int flags = fcntl(fd, F_GETFD);
  const int opts = fcntl(fd, F_GETFL);
  if (flags < 0 || opts < 0 || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) ||
      (worker = fcntl(pair[0], F_DUPFD_CLOEXEC, 1024)) < 0 ||
      fstat(pair[1], &st) || fcntl(pair[1], F_SETFL, opts & O_NONBLOCK) < 0) {
    error = errno;
  } else {
    slot->worker.store(worker);
    slot->client.store(st.st_ino);
    pthread_t thread;
    error = create_host_thread(&thread, nullptr, serve, slot);
    if (!error) {
      pthread_detach(thread);
      worker = -1; // serve owns slot and worker even if dup3 fails
      slot = nullptr;
      if (dup3(pair[1], fd, (flags & FD_CLOEXEC) ? O_CLOEXEC : 0) < 0) error = errno;
    }
  }
  for (int item : pair) if (item >= 0) close(item);
  if (worker >= 0) close(worker);
  if (slot) {
    slot->client.store(0);
    slot->worker.store(-1);
  }
  if (error) { errno = error; return -1; }
  return 0;
}
}  // namespace idroid::macdns
