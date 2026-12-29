// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <poll.h>
#include <sys/wait.h>
#include "guest_context.h"
#include "ipc.cpp"
#include "bsd_net.cpp"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

// Run a real IPC watcher in the subscriber. The publisher uses a distinct
// task and file table. No actual connection or external DNS query is needed.
namespace idroid {
char g_exe_path[1024]{};
int create_host_thread(pthread_t* thread, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(thread, attr, fn, arg);
}
namespace loader { bool macos_profile() { return true; } }
namespace proc {
int32_t self_pid() { return ipc::g->tasks[ipc::current_task()].pid; }
Cred& cred() { static Cred current{}; return current; }
}
namespace trap {
bool entitlement(const char*, const char*, char*, size_t) { std::abort(); }
}
namespace gpu { void event_port_gone(uint64_t) { std::abort(); } }
namespace iosurface {
void port_gone(uint32_t) { std::abort(); }
void ClientExit::take(int, bool) { std::abort(); }
ClientExit::~ClientExit() = default;
}
namespace iokit { void reap_clients() { std::abort(); } }
namespace memobj {
void port_gone(uint64_t) { std::abort(); }
int map_entry(uint64_t, uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int, int) { std::abort(); }
}
namespace vm {
uint64_t g_heap_start{}, g_heap_end{};
size_t purge_volatile(size_t, unsigned) { std::abort(); }
}
}

static void send_step(int fd) { assert(write(fd, "x", 1) == 1); }
static void wait_step(int fd) {
  char b;
  assert(read(fd, &b, 1) == 1 && b == 'x');
}

// Select a source with a UDP connect, without sending a packet. Exercise
// the real descriptor and the same four client actions as Network.framework.
enum class Step { checking, online, duplicate, dns, offline, restored, wrong_index,
                  wrong_source, no_dns, dns_back, expired, renewed };
static constexpr Step steps[]{Step::checking, Step::online, Step::duplicate, Step::dns,
    Step::offline, Step::restored, Step::wrong_index, Step::wrong_source,
    Step::no_dns, Step::dns_back, Step::expired, Step::renewed};

static void publish_steps(int control, idroid::maclink::PathState* next, uint32_t index, uint32_t ip) {
  using namespace idroid;
  using namespace idroid::trap;
  for (auto step : steps) {
    wait_step(control);
    if (step == Step::expired) {
      // Age the shared sample without waiting 15 seconds or sending an IPC event.
      shm::Hold hold(locals->lock);
      auto& stamp = locals->resolver.stamp;
      stamp = stamp > maclink::Resolver::lifetime ? stamp - maclink::Resolver::lifetime : 0;
    } else {
      *next = {index, ip, unsigned(step != Step::checking), {1, 2, 3}};
      if (step == Step::dns) ++next->data[0];
      if (step == Step::offline) *next = {};
      if (step == Step::wrong_index) next->index = 1;
      if (step == Step::wrong_source) next->source = htonl(INADDR_LOOPBACK);
      uint64_t args[]{0, 0, 0, 0, uintptr_t(next), step == Step::no_dns || step == Step::offline ? 12u : 15u};
      assert(!net_publish_resolver(args).err);
    }
    send_step(control);
  }
}

static void read_steps(int control, int fd, const uint8_t* client, uint8_t* page, uint32_t index) {
  using namespace idroid;
  using namespace idroid::trap;
  auto* out = page + 64;
  auto action = [&](unsigned op, unsigned key = 16) {
    uint64_t args[]{unsigned(fd), op, uintptr_t(page), key, uintptr_t(out), 512};
    memset(out, 0xff, 512);
    return necp_action(args);
  };
  auto field = [&](size_t offset) {
    uint32_t value;
    memcpy(&value, out + offset, 4);
    return value;
  };
  uint32_t previous = 0;
  for (auto step : steps) {
    pollfd p{fd, POLLIN, 0};
    assert(!poll(&p, 1, 0));
    send_step(control);
    wait_step(control);
    const bool changed = step != Step::duplicate && step != Step::expired;
    assert(poll(&p, 1, changed ? 250 : 10) == int(changed));
    const bool match = step != Step::offline && step != Step::expired &&
                       step != Step::wrong_index && step != Step::wrong_source;
    const bool dns = match && step != Step::no_dns;
    const bool internet = match && step != Step::checking;
    memcpy(page, client, 16);
    auto update = action(16);
    const bool new_result = step != Step::duplicate && step != Step::wrong_source;
    assert(!update.err && update.v0 == (new_result ? (dns ? 95 : 70) : 0));
    uint8_t saved[95];
    memcpy(saved, out, update.v0);
    auto result = action(4);
    assert(!result.err && result.v0 == (dns ? 95 : 70) && !memcmp(saved, out, update.v0));
    assert(out[0] == 7 && field(5) == (internet ? 0x100024 : 0x24));
    assert(out[39] == 5 && field(44) == index && out[result.v0 - 13] == 8 && field(result.v0 - 4) == index);
    const uint32_t generation = field(result.v0 - 8);
    const uint32_t agent = dns ? field(62) : 0;
    if (dns) assert(out[57] == 6 && agent && !memcmp(out + 66, maclink::dns_agent.uuid, 16));
    memcpy(page, &index, 4);
    assert(!action(9, 4).err && field(24) == index && field(28) == generation);
    assert(field(40) == (dns ? 0x1400u : 0x1000u) && field(44) && !field(48));
    if (step == Step::online)
      fprintf(stderr, "NECP checking to online, interface %u -> %u, DNS %u\n", previous, generation, agent);
    if (previous) assert((previous != generation) == new_result);
    if (dns) assert(generation == agent);
    previous = generation;
    memcpy(page, maclink::dns_agent.uuid, 16);
    auto copy = action(8);
    assert(copy.err == (dns ? 0 : darwin::ENOENT_));
    if (dns) {
      assert(!memcmp(out, page, 16) && field(212) == 3);
      assert(out[216] == (step == Step::dns ? 2 : 1) && out[217] == 2 && out[218] == 3);
    }
    assert(!poll(&p, 1, 0));
  }
}

int main() {
  using namespace idroid;
  using namespace idroid::trap;
  shm::init();
  ipc::init(25);
  init_local_sockets(false);
  auto* next = static_cast<maclink::PathState*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE,
                                                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  assert(next != MAP_FAILED);
  vm::g_heap_start = uintptr_t(next);
  vm::g_heap_end = uintptr_t(next) + 4096;
  assert(!setenv("MINE_DESKTOP_NET", "test", 1));
  uint32_t source = 0;
  const auto link = ipv4_route(&source);
  const bool routed = link.index > 1 && source && source != htonl(INADDR_LOOPBACK);
  *next = {13, htonl(0xc0000201), 1, {1,2,3}};
  uint64_t args[6]{0,0,0,0,uintptr_t(next),15};
  const int task = ipc::task_create_for_spawn(26, ipc::current_task());
  int step[2];
  assert(task >= 0 && !socketpair(AF_UNIX, SOCK_STREAM, 0, step));
  const pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    close(step[0]);
    shm::reset_after_fork();
    ipc::become_task(task);
    const int fd = int(open_monitor().v0), quiet = int(open_monitor().v0);
    const int by_id = int(open_monitor().v0);
    const int alias = net_duplicate_fd(fd, 0, F_DUPFD);
    auto* state = monitors.get(fd);
    assert(state && alias >= 0 && monitors.get(alias) == state && monitors.get(quiet));
    uint8_t id[16]{}, buf[128]{1};
    uint8_t other[16]{};
    assert(!monitor_action(by_id, 1, other, 16, buf, 1).err);
    assert(!monitor_action(by_id, 4, other, 16, buf, sizeof buf).err);
    assert(!monitor_action(fd, 1, id, 16, buf, 1).err);
    assert(!monitor_action(fd, 16, id, 16, buf, sizeof buf).err);
    assert(state->observing && !state->unread);
    // Model the 15-second wait of an already resolved but unvalidated path.
    state->path = {1, false};
    sync_monitor(fd, *state);
    assert(ipc::watch_pressure(nullptr));  // same watcher as a normal task
    pollfd fds[2]{{alias, POLLIN, 0}, {quiet, POLLIN, 0}};
    pollfd named{by_id, POLLIN, 0};
    for (int i = 0; i < 6; ++i) {
      assert(!poll(fds, 2, 0) && !poll(&named, 1, 0));
      send_step(step[1]);
      wait_step(step[1]);
      const bool changed = i != 1 && i != 5;
      const int ready = poll(fds, 2, changed ? 250 : 25);
      assert(ready == int(changed) && !fds[1].revents);
      const int notified = poll(&named, 1, changed ? 250 : 0);
      if (!i) fprintf(stderr, "COPY_RESULT by ID notified within 250 ms %d\n", notified);
      assert(notified == int(changed));
      if (changed) {
        assert(named.revents & POLLIN);
        assert(!monitor_action(by_id, 4, other, 16, buf, sizeof buf).err);
        assert(fds[0].revents & POLLIN);
        {
          shm::Hold hold(locals->monitor_lock);
          assert(state->recheck && !state->unread);
          // Waking cannot assert route validation or insert new records.
          if (!i) assert(!state->path.internet && state->path.generation == 1);
        }
        assert(!monitor_action(alias, 16, id, 16, buf, sizeof buf).err);
        assert(!state->recheck && !state->unread);
      }
    }
    if (routed) read_steps(step[1], alias, id, reinterpret_cast<uint8_t*>(next), link.index);
    assert(!net_close_fd(fd) && !net_close_fd(alias) && !net_close_fd(quiet) && !net_close_fd(by_id));
    _exit(0);
  }
  close(step[1]);
  auto& publisher = ipc::g->tasks[ipc::current_task()];
  const auto original = publisher.events.load();
  for (int i = 0; i < 6; ++i) {
    wait_step(step[0]);
    if (i == 2) next->internet = 0;
    if (i == 3) ++next->data[0];
    if (i == 4) *next = {};
    assert(!net_publish_resolver(args).err);
    send_step(step[0]);
  }
  assert(locals->resolver_epoch.load() == 4);
  if (routed) publish_steps(step[0], next, link.index, source);
  int status;
  assert(waitpid(child, &status, 0) == child && status == 0);
  assert(publisher.events.load() == original && locals->resolver_epoch.load() == (routed ? 14 : 4));
  close(step[0]);
  assert(!munmap(next, 4096));
  puts("PASS resolver IPC wake, 4 changes within 250 ms each, 2 duplicate snapshots, quiet monitor, aliases and COPY_RESULT by ID");
  puts(routed ? "PASS NECP 12 path states, result, updated result, interface, DNS agent and expiry"
              : "SKIP NECP live route checks: no default IPv4 source");
}
