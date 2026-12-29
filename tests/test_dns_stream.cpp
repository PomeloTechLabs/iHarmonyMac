// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <netdb.h>
#include <pthread.h>
#include <string>
namespace idroid {
int create_host_thread(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
namespace macdns {
// A real libc lookup is allowed only for the loopback literals. Returning a
// negative DNS answer after leaking .local to the host would fail this test.
static unsigned calls;
inline int numeric_lookup(const char* name, const char* service, const addrinfo* hints, addrinfo** out) {
  assert(std::string(name) == "127.0.0.1" || std::string(name) == "::1");
  ++calls;
  auto local = *hints;
  local.ai_flags |= AI_NUMERICHOST;
  return ::getaddrinfo(name, service, &local, out);
}
}
}
#define getaddrinfo numeric_lookup
#include "mac_dns.h"
#undef getaddrinfo

int main() {
  using namespace idroid::macdns;
  int fds[2];
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, fds));
  bool shared = false;
  auto query = [&](uint32_t operation, const char* name, unsigned type, bool expected) {
    std::string body(operation == 8 ? 8 : 12, '\0');
    if (operation == 15) body.back() = type == 1 ? 1 : 2;
    body += name;
    body += '\0';
    if (operation == 8) {
      body += '\0';
      body += char(type);
      body.append("\0\1", 2);
    }
    Header h{htonl(1), htonl(body.size()), 0, htonl(operation), {9}, 0};
    assert(write_all(fds[0], &h, sizeof h) && write_all(fds[0], body.data(), body.size()));
    assert(next_request(fds[1], shared));
    auto read_bytes = [&](void* bytes, size_t size) {
      assert(recv(fds[0], bytes, size, MSG_DONTWAIT) == ssize_t(size));
    };
    uint32_t ack;
    read_bytes(&ack, sizeof ack);
    assert(!ack);
    read_bytes(&h, sizeof h);
    assert(ntohl(h.operation) == (operation == 8 ? 68u : 72u) && h.context[0] == 9);
    uint32_t fields[3];
    read_bytes(fields, sizeof fields);
    assert(ntohl(fields[0]) == 2 && int32_t(ntohl(fields[2])) == (expected ? 0 : -65554));
    std::string fqdn = name;
    if (fqdn.back() != '.') fqdn += '.';
    std::string answer(fqdn.size()+1, '\0');
    read_bytes(answer.data(), answer.size());
    assert(answer == fqdn + '\0');
    uint16_t rr[3];
    read_bytes(rr, sizeof rr);
    assert(ntohs(rr[0]) == type && ntohs(rr[1]) == 1);
    const size_t length = ntohs(rr[2]);
    assert(length == (expected ? (type == 1 ? 4u : 16u) : 0u));
    unsigned char tail[20]{};
    read_bytes(tail, length+4);
    assert(!expected || tail[length-1] == 1);
    assert(ntohl(h.size) == sizeof fields + answer.size() + sizeof rr + length + 4);
  };
  for (auto op : {8u, 15u}) {
    query(op, "printer.LoCaL.", 1, false);
    query(op, "host.local", 28, false);
    query(op, "127.0.0.1", 1, true);
    query(op, "::1", 28, true);
  }
  assert(calls == 4);
  close(fds[0]);
  close(fds[1]);
  puts("PASS DNS-SD stream A/AAAA and getaddrinfo, no multicast forwarded, next request succeeds");
}
