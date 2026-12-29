// SPDX-License-Identifier: GPL-3.0-or-later
// g++ -std=c++20 -I. tests/test_mac_necp.cpp -o /tmp/test_mac_necp && /tmp/test_mac_necp
#include "kernel/mac_link.h"

#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <new>
#include <poll.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace idroid::maclink;

static uint32_t read32(const uint8_t* p) {
  uint32_t x;
  memcpy(&x, p, 4);
  return x;
}

static void test_inheritance() {
  PathMonitors files;
  auto create = [&]() {
    void* p = mmap(nullptr, sizeof(PathClients), PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(p != MAP_FAILED);
    int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
    assert(fd >= 0 && static_cast<unsigned>(fd) < files.limit);
    files.install(fd, new (p) PathClients, true);
    return fd;
  };
  const int original = create();
  int plain = files.duplicate(original, 0, F_DUPFD);
  int flagged = files.duplicate(original, 0, F_DUPFD_CLOEXEC);
  int inherit = files.duplicate(original, 0, F_DUPFD_CLOEXEC);
  assert(plain >= 0 && flagged >= 0 && inherit >= 0);
  assert(files.get(original) == files.get(plain));
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    files.reset(false);
    assert(!files.get(original) && fcntl(original, F_GETFD) < 0 && errno == EBADF);
    assert(files.get(plain) && files.get(flagged) && files.get(inherit));
    // Posix_spawn DUP2 clears close-on-exec; INHERIT preserves the source.
    int target = open("/dev/null", O_RDONLY | O_CLOEXEC);
    assert(target == original && files.duplicate(flagged, target, -1) == target);
    assert(files.get(target) == files.get(plain));
    assert(fcntl(inherit, F_SETFD, 0) == 0);
    files.reset(true);
    assert(!files.get(flagged) && fcntl(flagged, F_GETFD) < 0);
    assert(files.live(plain) && files.live(inherit) && files.live(target));
    assert(!files.close_fd(plain) && !files.close_fd(inherit));
    assert(files.live(target) && !files.close_fd(target));
    _exit(0);
  }
  int status = 0;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  assert(files.live(original) && files.live(flagged) && files.live(plain));
  files.reset(true);  // exec in place without a preceding fork
  assert(!files.get(original) && !files.get(flagged) && !files.get(inherit) && files.live(plain));
  int file = open("/dev/null", O_RDONLY | O_CLOEXEC);
  assert(file >= 0 && files.duplicate(file, plain, -1) == plain);
  assert(!files.get(plain) && fcntl(plain, F_GETFD) >= 0);
  close(plain);
  close(file);

  // Even a raw close outside the tracking hooks must not let a later fork
  // or exec mistake an ordinary descriptor reusing this number for NECP.
  for (bool exec : {false, true}) {
    int stale = create();
    close(stale);
    int reused = open("/dev/null", O_RDONLY | O_CLOEXEC);
    assert(reused == stale);
    files.reset(exec);
    assert(!files.get(reused) && fcntl(reused, F_GETFD) >= 0);
    close(reused);
  }
}

static void test_interface_copy() {
  uint8_t prefix[48] = {'l', 'o', '0'}, data[650];
  memset(data, 0xff, sizeof data);
  size_t accessible = 0;
  auto copy = [&](uint8_t* out, const void* src, size_t size) {
    if (size > accessible) return false;
    memcpy(out, src, size);
    accessible -= size;
    return true;
  };
  assert(!write_interface(data, sizeof data, prefix, sizeof prefix, copy));
  accessible = sizeof prefix;
  assert(!write_interface(data, sizeof data, prefix, sizeof prefix, copy));
  accessible = sizeof data;
  assert(write_interface(data, sizeof data, prefix, sizeof prefix, copy));
  assert(!memcmp(data, prefix, sizeof prefix) && !accessible);
  for (size_t i = sizeof prefix; i < sizeof data; ++i) assert(data[i] == 0);
}

static void test_destinations(PathClients& state) {
  const Link wifi{"wlan0", 13, 3, 1420};
  uint8_t key[16]{}, data[128]{};
  size_t length = 0;
  auto call = [&](int op, size_t n) {
    return state.action(op, key, sizeof key, data, n, length,
        [](void* to, const void* from, size_t count) { memcpy(to, from, count); return true; },
        [](uint8_t* bytes, size_t count) { memset(bytes, 17, count); return true; });
  };
  auto check = [&](const uint8_t* params, size_t size, bool local, bool listener = false) {
    memcpy(data, params, size);
    assert(!call(1, size));
    for (int step : {0,1,2,3}) {
      const bool up = step == 1 || step == 2;
      const bool internet = step == 1;
      state.refresh(up ? wifi : Link{}, up ? 42 : 0, internet ? PathInfo{9,true} : PathInfo{});
      assert(!call(4, sizeof data) && data[0] == 7 && !memcmp(key, data + 14, 16));
      const auto flags = read32(data+5);
      if (local) {
        assert(flags == 0x23 && length == 61);
        assert(data[39] == 5 && read32(data+44) == 1);
        assert(data[48] == 8 && read32(data+53) == 1 && read32(data+57) == 1);
      } else if (up) {
        assert(flags == (internet ? 0x100024u : 0x24u) && read32(data+44) == 13);
        assert(length == (internet ? 95 : 70) && read32(data+53) == 1420);
        if (internet) assert(data[57] == 6 && read32(data+62) == 9);
      } else assert(flags == (listener ? 0x20u : 0u) && length == 39);
    }
    assert(!call(3, sizeof data) && length == size && !memcmp(params, data, size));
    assert(!call(2, 0) && !state.count && !state.unread);
  };
  uint8_t address[34] = {13,29,0,0,0,0,16,2,0,80,127,1,2,3};
  check(address,sizeof address,true);
  address[0]=12;
  check(address,sizeof address,true);
  address[10]=10;
  check(address,sizeof address,false);
  address[0]=13;
  memset(address+10,0,24);
  check(address,sizeof address,false);
  address[6]=28; address[7]=30; address[29]=1;
  check(address,sizeof address,true);
  address[24]=address[25]=255; address[26]=127;
  check(address,sizeof address,true);
  address[26]=192;
  check(address,sizeof address,false);
  uint8_t options[] = {250,4,0,0,0,8,0,0,0,9,4,0,0,0,'l','o','0',0};
  check(options,9,false,true);
  check(options+9,9,true);
  check(options,sizeof options,true,true);
  options[17]='x';
  check(options,sizeof options,false,true);
  options[10]=255;
  check(options,sizeof options,false);
  for (size_t i=1;i<sizeof address;++i) check(address,i,false);
  puts("PASS NECP loopback, local listeners, external routes, link loss, stale DNS and truncated TLVs");
}

int main() {
  test_inheritance();
  test_interface_copy();
  void* mem = mmap(nullptr, sizeof(PathClients), PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  assert(mem != MAP_FAILED);
  auto& state = *new (mem) PathClients;
  test_destinations(state);
  const int fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
  assert(fd >= 0);
  auto ready = [&](int ms = 0) {
    pollfd p{fd, POLLIN, 0};
    return poll(&p, 1, ms) == 1 && (p.revents & POLLIN);
  };

  uint8_t first[16]{}, second[16]{}, wildcard[16]{}, out[128]{};
  size_t length = 0;
  bool fault = false;
  unsigned serial = 0;
  auto copy = [&](void* dst, const void* src, size_t n) {
    if (fault && dst == out) return false;
    memcpy(dst, src, n);
    return true;
  };
  auto random = [&](uint8_t* dst, size_t n) {
    memset(dst, ++serial, n);
    return true;
  };
  auto call = [&](int op, uint8_t* id, size_t cap = sizeof out) {
    const int error = state.action(op, id, id ? 16 : 0, out, cap, length, copy, random);
    auto timer = state.wakeup();
    assert(!timerfd_settime(fd, 0, &timer, nullptr));
    return error;
  };

  // Match a live desktop network, including the real interface index, MTU
  // and resolver generation. No DNS agent before the first heartbeat.
  const Link link{"wlan0", 13, 3, 1420};
  const uint32_t source = htonl(0xc0000201);
  state.refresh(link, source, {});
  assert(call(16, nullptr) == ENOENT && !ready());
  assert(call(1, first, PathClients::max_params + 1) == EINVAL);
  memcpy(out, "abc", 3);
  assert(!call(1, first, 3) && ready(100));
  assert(!call(1, second, 3) && memcmp(first, second, 16));
  assert(!call(3, first) && length == 3 && !memcmp(out, "abc", 3));
  assert(call(16, wildcard, 12) == EINVAL && ready(100));
  fault = true;
  assert(call(16, nullptr) == EFAULT && state.unread == 2);
  fault = false;
  assert(!call(16, nullptr) && length == 70 && ready(100));
  assert(out[0] == 7 && read32(out + 5) == 0x24);
  assert(out[9] == 1 && read32(out + 10) == 16 && !memcmp(out + 14, first, 16));
  assert(out[39] == 5 && read32(out + 44) == 13);
  assert(out[48] == 10 && read32(out + 53) == 1420);
  assert(out[57] == 8 && read32(out + 66) == 13);

  // A fork inherits pending results and the same readable descriptor. The
  // child consuming the last update drains the parent's readiness too.
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    assert(!call(26, wildcard) && !memcmp(out + 14, second, 16));
    assert(!munmap(mem, sizeof state));
    close(fd);
    _exit(0);
  }
  int status = 0;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
  assert(!ready() && state.unread == 0);
  assert(call(16, wildcard) == ENOENT && !ready());
  assert(!call(16, first) && !length);
  assert(!call(4, first) && length == 70);

  Resolver resolver{};
  PathState snapshot{link.index, source, 1, {1, 2, 3}};
  assert(resolver.update(snapshot, 3, 1));
  state.refresh(link, source, resolver.for_route(link.index, source, 2));
  assert(!call(16, first) && length == 95 && read32(out + 5) == 0x100024);
  assert(out[57] == 6 && read32(out + 58) == 20 && read32(out + 62) == resolver.generation);
  assert(!memcmp(out + 66, dns_agent.uuid, 16) && out[82] == 8 && read32(out + 91) == 13);
  assert(read32(out + 87) == resolver.generation && resolver.generation > 1);
  uint8_t legacy[95]{};
  assert(path_result(legacy, sizeof legacy, link, true, state.path) == 74);
  assert(read32(legacy + 41) == resolver.generation && read32(legacy + 54) == resolver.generation);
  assert(call(26, wildcard, 8) == EINVAL && !ready());
  assert(!resolver.update(snapshot, 3, 3));
  state.refresh(link, source, resolver.for_route(link.index, source, 4));
  assert(call(16, nullptr) == ENOENT);  // duplicate heartbeat
  ++snapshot.data[0];
  assert(resolver.update(snapshot, 3, 5));
  state.refresh(link, source, resolver.for_route(link.index, source, 6));
  assert(state.unread == 2 && !call(16, nullptr) && read32(out + 62) == resolver.generation);
  state.refresh(link, source, resolver.for_route(link.index, source, 15000000005ull));
  assert(!call(16, first) && length == 70 && read32(out + 5) == 0x24);
  assert(read32(out + 62) == 1);
  const auto previous = resolver.generation;
  assert(resolver.update(snapshot, 3, 15000000005ull) && resolver.generation != previous);
  assert(resolver.update({}, 0, 15000000006ull) && !resolver.update({}, 0, 15000000007ull));
  resolver.generation = UINT32_MAX;
  assert(resolver.update(snapshot, 0, 15000000008ull));
  const auto no_dns = resolver.for_route(link.index, source, 15000000009ull);
  assert(no_dns.internet && !no_dns.generation && no_dns.interface_generation == 2);
  assert(resolver.for_route(link.index, source + 1, 15000000009ull).interface_generation == 1);
  state.refresh(link, source + 1, {});
  assert(state.unread == 2);
  state.refresh({}, 0, {});
  assert(!call(16, first) && length == 39 && !read32(out + 5));
  assert(!call(17, first, 36));
  uint8_t flow[16];
  memcpy(flow, out + 16, 16);
  assert((flow[9] & 1) && !call(4, flow) && !memcmp(out + 14, first, 16));
  assert(!call(2, first) && call(4, flow) == ENOENT && state.flows == 0);
  assert(!call(3, second) && length == 3 && !memcmp(out, "abc", 3));
  assert(!call(2, second) && !state.observing && !state.unread && !ready());
  assert(call(2, second) == ENOENT);
  // Staged copies can fail outside the shared lock. Roll back only the
  // registered UUID, including when it was picked by a wildcard.
  PathRequest add;
  assert(add.run(state, 1, true, 16, 0, random) == EINVAL);
  add.data[0] = 1;
  assert(!add.run(state, 1, true, 16, 1, random));
  assert(state.unread == 1);
  PathRequest cancel;
  assert(!cancel.run(state, 16, false, 0, sizeof out, random));
  assert(cancel.length == 39 && state.unread == 0);
  cancel.undo(state, 16);
  assert(state.unread == 1);
  PathRequest flow_request;
  flow_request.key = add.key;
  assert(!flow_request.run(state, 17, true, 16, 36, random) && state.flows == 1);
  flow_request.undo(state, 17);
  assert(!state.flows);
  add.undo(state, 1);
  assert(!state.count && !state.unread);

  // Only a registered monitor can give a zero-FIONREAD kevent data=1.
  // Exercise normal dup, dup2 replacing a different timer, original close
  // and final close. An ordinary timer reusing the slot stays unregistered.
  PathMonitors monitors;
  assert(!monitors.replace(fd, &state));
  const int alias = dup(fd);
  const int ordinary = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
  assert(alias >= 0 && ordinary >= 0 && !monitors.get(ordinary));
  assert(!monitors.replace(alias, monitors.get(fd)));
  assert(dup2(alias, ordinary) == ordinary);
  assert(!monitors.replace(ordinary, monitors.get(alias)));
  assert(!monitors.replace(fd, nullptr) && monitors.get(alias) == &state);
  close(fd);
  const int timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
  assert(timer == fd && !monitors.get(timer));
  assert(!monitors.replace(alias, nullptr) && monitors.get(ordinary) == &state);
  close(alias);
  assert(dup2(timer, ordinary) == ordinary);
  assert(monitors.replace(ordinary, monitors.get(timer)) == &state);
  assert(!monitors.get(ordinary) && !monitors.get(-1) && !monitors.get(PathMonitors::limit));
  close(ordinary);
  close(timer);
  assert(!munmap(mem, sizeof state));
  puts("macOS NECP clients and route updates passed");
}
