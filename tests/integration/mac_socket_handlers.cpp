// SPDX-License-Identifier: GPL-3.0-or-later
// Linux host integration: actual Darwin network dispatcher, path resolver,
// guest memory copies and Unix sockets. Only process identity and unrelated
// notification/VM hooks are supplied by the test.
#include <cassert>
#include <filesystem>
#include <sys/wait.h>
#include "guest_context.h"
#define MINE_DESKTOP_PROBE 1
#include "bsd_net.cpp"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace idroid {
char g_exe_path[1024];
int create_host_thread(pthread_t* thread, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(thread, attr, fn, arg);
}
namespace vm { uint64_t g_heap_start, g_heap_end; }
namespace loader { bool macos_profile() { return true; } }
namespace memobj { bool prepare_write(uint64_t, uint64_t) { return false; } }
namespace kevent {
void socket_opened(int) {}
void socket_listening(int) {}
void socket_connecting(int) {}
}
namespace proc {
int guest = 401;
bool confined = false;
int child = -1;
int parent = getpid();
Cred& cred() { static Cred current{501,501,501,20,20,20}; return current; }
int32_t self_pid() { return guest; }
bool sandboxed(int32_t) { return confined; }
bool container_of_pid(int32_t, char* out, size_t cap) {
  const char* home = "/Users/mine-test/Library/Containers/org.example/Data";
  if (!confined || cap <= strlen(home)) return false;
  strcpy(out, home);
  return true;
}
int32_t guest_pid_of(int32_t host) {
  return host == parent ? 401 : host == child ? 402 : -1;
}
}
}

static void interface_details() {
  using namespace idroid;
  using namespace idroid::maclink;
  InterfaceRequest req{};
  static_assert(sizeof req.data == 16);
  assert(interface_query(0xc020699fu) && !interface_query(0x8020699fu));
  auto check = [&](const char* name, unsigned flags, unsigned functional,
                   uint32_t type, uint32_t family, uint32_t subfamily) {
    strcpy(req.name, name);
    memset(req.data, 0xab, sizeof req.data);
    assert(functional_type(name, flags) == functional);
    assert(!describe_type(req, flags));
    const uint32_t expected[4] = {type, family, subfamily, 0xababababu};
    assert(!memcmp(req.data, expected, sizeof expected));
  };
  check("lo0", IFF_LOOPBACK, 1, 24, 1, 0);
  check("eth0", IFF_UP, 2, 6, 2, 0);
  check("wlan0", 0, 3, 6, 2, 3); // radio off does not reclassify an adapter
  check("wifi255", IFF_UP | IFF_RUNNING, 3, 6, 2, 3);
  assert(describe_type(req, IFF_POINTOPOINT) == ENOTSUP);
  for (auto name : {"wlan00", "wlan256", "wifi-p2p", "eth", "utun0"}) {
    strcpy(req.name, name);
    assert(describe_type(req, IFF_UP | IFF_RUNNING) == ENOTSUP);
  }

  // Use the host's actual loopback interface and check that no Linux
  // sockaddr padding or native family field survives the conversion.
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  assert(fd >= 0);
  strcpy(req.name, "lo0");
  assert(!read_interface(fd, kType, req));
  const uint32_t loop[] = {24, 1, 0};
  assert(!memcmp(req.data, loop, sizeof loop));
  assert(read_interface(fd, kBroadcast, req) == EADDRNOTAVAIL);
  for (auto op : {kAddress, kNetmask}) {
    memset(req.data, 0xab, sizeof req.data);
    assert(!read_interface(fd, op, req));
    ifreq native{};
    strcpy(native.ifr_name, "lo");
    assert(!ioctl(fd, op == kAddress ? SIOCGIFADDR : SIOCGIFNETMASK, &native));
    uint8_t expected[16] = {16, 2};
    memcpy(expected+4, &reinterpret_cast<const sockaddr_in&>(native.ifr_addr).sin_addr, 4);
    assert(!memcmp(expected, req.data, sizeof expected));
  }
  strcpy(req.name, "wlan-not-real");
  assert(read_interface(fd, kType, req) != 0);
  memset(req.name, 'a', sizeof req.name);
  assert(read_interface(fd, kType, req) == EINVAL);
  close(fd);

  assert(!adapter_by_index(0).index && !adapter_by_index(UINT32_MAX).index);
  assert(!adapter_by_index(if_nametoindex("lo")).index);
  ifaddrs* list = nullptr;
  assert(!getifaddrs(&list));
  for (const auto* p = list; p; p = p->ifa_next) {
    if (!p->ifa_addr || p->ifa_addr->sa_family != AF_PACKET) continue;
    const auto type = functional_type(p->ifa_name, p->ifa_flags);
    if (type != 2 && type != 3) continue;
    const auto index = if_nametoindex(p->ifa_name);
    const auto link = adapter_by_index(index);
    assert(index && link.index == index && link.type == type && link.mtu);
    assert(!strcmp(link.name, p->ifa_name));
  }
  freeifaddrs(list);
}

static void configd_events(uint64_t buffer, uint64_t bad) {
  using namespace idroid;
  using namespace idroid::trap;
  using namespace idroid::mac_wifi;
  auto open_event = [] {
    auto fd = open_socket(32, SOCK_RAW, 1);
    assert(!fd.err);
    return int(fd.v0);
  };
  mac_hardware::Publisher host;
  host.publish({-1,false,false,false,0});
  assert(mac_hardware::attach(host.start()));
  assert(!setenv("MINE_TEST_SERVICE_MEMORY", "1", 1));
  auto inert = open_event();
  assert(!link_events.live.load() && !net_close_fd(inert));
  strcpy(g_exe_path, "/usr/libexec/configd");
  const int network = open_event(), radio = open_event();
  assert(link_events.lookup(network) && link_events.lookup(radio));
  assert(net_event_id(network, bad).err == darwin::EFAULT_);
  assert(!net_event_id(network, buffer).err && !*gp<uint32_t>(buffer));
  assert(net_event_filter(network, bad, false).err == darwin::EFAULT_);
  assert(net_event_filter(network, bad, true).err == darwin::EFAULT_);
  auto* filter = gp<Filter>(buffer);
  *filter = {1,1,2};
  assert(!net_event_filter(network, buffer, false).err);
  *filter = {1,6,1};
  assert(!net_event_filter(radio, buffer, false).err);
  *filter = {};
  assert(!net_event_filter(network, buffer, true).err);
  assert(filter->vendor==1 && filter->group==1 && filter->subclass==2);
  const unsigned running = IFF_UP | IFF_RUNNING;
  unsigned flags = IFF_UP, queries = 0;
  auto poll = [&] {
    mac_hardware::drain();
    link_events.poll(mac_hardware::read(), [&](const char* name, unsigned& f) {
      assert(!strcmp(name, "wifi12"));
      ++queries;
      f = flags;
      return true;
    });
  };
  auto empty = [](int fd) {
    char b;
    assert(recv(fd, &b, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN);
  };
  host.publish({-1,false,false,false,1,-1,1,0,269});
  poll();
  empty(network);
  empty(radio);
  flags = running;
  poll();
  PowerEvent p{};
  LinkEvent l{};
  assert(read(radio,&p,sizeof p) == sizeof p && p.header.size == 40 &&
         p.header.group == 6 && p.header.code == 1 && !strcmp(p.name,"wifi12"));
  assert(read(network,&l,sizeof l) == sizeof l && l.header.size == 48 &&
         l.header.group == 1 && l.header.subclass == 2 && l.header.code == 13 &&
         l.family == 2 && l.number == 12 && !strcmp(l.prefix,"wifi") && l.header.id > p.header.id);
  assert(!net_event_id(radio, buffer).err && *gp<uint32_t>(buffer) == l.header.id);
  poll();
  assert(queries == 3);
  empty(network);
  // A second DLIL subscription can appear after the radio or another
  // network listener has already consumed the initial carrier change.
  const int late_network = open_event();
  *filter = {1,1,2};
  assert(!net_event_filter(late_network, buffer, false).err);
  poll();
  assert(read(late_network,&l,sizeof l) == sizeof l && l.header.code == 13 && l.number == 12);
  empty(network);
  empty(radio);
  assert(!net_event_filter(late_network, buffer, false).err);
  poll();
  empty(late_network);
  // A full queue on just one subscriber must not suppress the change
  // forever, or cause repeated notifications on the other socket.
  auto block = [&](int reader) {
    const int fd = link_events.lookup(reader)->writer;
    unsigned count = 0;
    while (send(fd,"x",1,MSG_DONTWAIT | MSG_NOSIGNAL) == 1) ++count;
    assert(count && errno == EAGAIN);
    return count;
  };
  auto unblock = [&](int reader, unsigned count) {
    char marker;
    while (count--) assert(recv(reader,&marker,1,MSG_TRUNC) == 1 && marker == 'x');
    empty(reader);
  };
  auto filled = block(late_network);
  flags = IFF_UP;
  poll();
  assert(read(network,&l,sizeof l) == sizeof l && l.header.code == 12);
  unblock(late_network,filled);
  poll();
  assert(read(late_network,&l,sizeof l) == sizeof l && l.header.code == 12);
  empty(network);
  filled = block(late_network);
  flags = running;
  poll();
  assert(read(network,&l,sizeof l) == sizeof l && l.header.code == 13);
  unblock(late_network,filled);
  empty(radio);
  host.publish({-1,false,false,false,1,-1,4}); // VPN hides association.
  poll();
  empty(network);
  empty(late_network);
  host.publish({-1,false,false,false,1,-1,1,0,269});
  poll();
  assert(read(late_network,&l,sizeof l) == sizeof l && l.header.code == 13 && l.number == 12);
  empty(network);
  poll();
  empty(late_network);
  assert(!net_close_fd(late_network));
  host.publish({-1,false,false,false,1,-1,4});
  poll();
  flags = IFF_UP; // A verified carrier loss still matters while behind a VPN.
  poll();
  assert(read(network,&l,sizeof l) == sizeof l && l.header.code == 12);
  flags = running;
  poll();
  empty(network);
  host.publish({-1,false,false,false,1,-1,1,0,269});
  poll();
  assert(read(network,&l,sizeof l) == sizeof l && l.header.code == 13);
  host.publish({});
  poll();
  empty(network);
  empty(radio);

  const auto alias = macpipe::remember(net_duplicate_fd(network, 0, F_DUPFD_CLOEXEC));
  assert(alias >= 0 && !net_close_fd(network));
  const int writer = link_events.lookup(alias)->writer;
  assert(fcntl(writer,F_GETFD) & FD_CLOEXEC);
  assert(net_close_fd(writer) < 0 && errno == EBADF);
  assert(net_duplicate_fd(writer, 0, F_DUPFD) < 0 && errno == EBADF);
  assert(net_duplicate_fd(writer, radio, -1) < 0 && errno == EBADF);
  assert(net_duplicate_fd(radio, writer, -1) < 0 && errno == EBADF);
  assert(net_duplicate_fd(alias, 1024, -1) < 0 && errno == EMFILE);
  assert(net_duplicate_fd(alias, 1024, F_DUPFD) < 0 && errno == EMFILE);
  host.publish({-1,false,false,false,0});
  poll();
  assert(read(alias,&l,sizeof l) == sizeof l && l.header.code == 12);
  assert(read(radio,&p,sizeof p) == sizeof p && p.header.code == 1);
  for (unsigned i = 0; i < 16; ++i) assert(!proxy_retries.defer(i+1));
  assert(proxy_retries.defer(17));
  auto child = fork_with_monitors(fork);
  assert(child >= 0);
  if (!child) {
    assert(!proxy_retries.attempts && !proxy_retries.retry_at);
    assert(!link_events.live.load() && fcntl(writer,F_GETFD) < 0 && errno == EBADF);
    assert(macpipe::on_exec() == 2 && fcntl(radio,F_GETFD) < 0 && errno == EBADF);
    assert(fcntl(alias,F_GETFD) < 0 && errno == EBADF);
    _exit(0);
  }
  int status;
  assert(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
  assert(proxy_retries.defer(18));
  assert(net_duplicate_fd(radio, alias, -1)==alias);
  assert(fcntl(writer,F_GETFD) < 0 && errno == EBADF);
  assert(!net_close_fd(alias));
  net_exec();
  assert(macpipe::on_exec() == 1);
  assert(!link_events.live.load() && fcntl(radio,F_GETFD) < 0 && errno == EBADF);
  for (unsigned i=0; i<32; ++i) {
    auto fd = open_event();
    assert(link_events.lookup(fd));
    int peer = link_events.lookup(fd)->writer;
    assert(!net_close_fd(fd) && fcntl(peer,F_GETFD) < 0 && errno == EBADF);
  }
  // A raw host replacement bypasses the guest's writer protections.
  // Stale cleanup must never close the new owner.
  auto fd = open_event();
  int peer = link_events.lookup(fd)->writer;
  assert(dup2(fd,peer)==peer && !net_close_fd(fd));
  assert(!net_close_fd(peer) && !link_events.live.load());

  // A changed default is not itself a disconnect. Only report the old
  // station down if its native carrier is gone. A removed interface during
  // radio-off must not suppress a later reconnect using the same unit.
  const int changes = open_event();
  *filter = {1,1,2};
  assert(!net_event_filter(changes, buffer, false).err);
  auto change = [&](unsigned unit, unsigned old_flags, bool exists = true) {
    mac_hardware::Sample sample{};
    sample.wifi = unit ? 1 : 0;
    sample.transport = unit ? 1 : 0;
    sample.wifi_unit = unit;
    link_events.poll(sample, [&](const char* name, unsigned& f) {
      f = mac_wifi::unit(name) == unit ? running : old_flags;
      return exists;
    });
  };
  change(1, running);
  assert(read(changes,&l,sizeof l) == sizeof l && l.header.code == 13 && !l.number &&
         !strcmp(l.prefix,"wlan"));
  change(2, running);
  assert(read(changes,&l,sizeof l) == sizeof l && l.header.code == 13 && l.number == 1);
  change(258, IFF_UP);
  assert(read(changes,&l,sizeof l) == sizeof l && l.header.code == 12 && l.number == 1 &&
         !strcmp(l.prefix,"wlan"));
  assert(read(changes,&l,sizeof l) == sizeof l && l.header.code == 13 && l.number == 1 &&
         !strcmp(l.prefix,"wifi"));
  change(0, 0, false);
  empty(changes);
  change(258, running);
  assert(read(changes,&l,sizeof l) == sizeof l && l.header.code == 13 && l.number == 1);
  empty(changes);
  assert(!net_close_fd(changes) && !link_events.live.load());
  // A station that already existed before daemon registration is confirmed
  // against the carrier after filter installation and delivered only once.
  strcpy(g_exe_path, "/usr/libexec/airportd");
  host.publish({-1,false,false,false,1,-1,1,0,269});
  mac_hardware::drain();
  const int initial = open_event();
  assert(link_events.lookup(initial));
  poll();
  empty(initial);
  *filter = {1,1,2};
  assert(!net_event_filter(initial, buffer, false).err);
  poll();
  assert(read(initial,&l,sizeof l) == sizeof l && l.header.code == 13 && l.number == 12);
  poll();
  empty(initial);
  // Apple80211 subscribes after DLIL has already received link up. A
  // missing measurement must not turn into a fabricated signal sample.
  const int wifi = open_event(), later = open_event();
  *filter = {1,6,1};
  assert(!net_event_filter(wifi, buffer, false).err);
  poll();
  empty(wifi);
  const mac_hardware::Sample online{-1,false,false,false,1,-1,1,0,269};
  host.publish(online, {4, "test", -61, 5180});
  auto wireless = [&](int fd, bool down, const char* expected = "wifi12", int signal = -61) {
    WirelessEvent e{};
    assert(recv(fd, &e, sizeof e, MSG_TRUNC) == sizeof e);
    auto& h = e.interface.header;
    assert(h.size == 72 && h.vendor == 1 && h.group == 6 && h.subclass == 1 && h.code == 4);
    assert(!strcmp(e.interface.name, expected) && e.data.down == unsigned(down));
    assert(e.data.rssi == (down ? 0 : signal) && !e.data.reserved[0] && !e.data.reserved[1]);
    assert(!e.data.involuntary && !e.data.reason && !e.data.subreason && !e.data.tail);
    return h.id;
  };
  poll();
  const unsigned first_up = wireless(wifi, false);
  assert(first_up > l.header.id);
  empty(initial);
  empty(later);
  assert(!net_event_filter(wifi, buffer, false).err); // same filter
  assert(!net_event_filter(later, buffer, false).err);
  poll();
  assert(wireless(later, false) > first_up);
  empty(wifi);
  empty(initial);
  poll();
  empty(later);
  // Two subscriptions to the same carrier may never see a short packet
  // between grants, either due to the poll interval or packet coalescing.
  auto both = [&] {
    poll();
    assert(wireless(wifi, false) == wireless(later, false));
    poll();
    empty(wifi);
    empty(later);
    empty(initial);
  };
  host.publish(online);
  host.publish(online, {4, "test", -61, 5180});
  both();
  host.publish(online);
  mac_hardware::drain(); // launcher sees revocation before airportd polls
  host.publish(online, {4, "test", -61, 5180});
  both();
  host.publish(online, {4, "next", -61, 5180});
  both();
  host.publish(online, {0, {}, -61, 5180});
  both();
  host.publish(online, {4, "test", -61, 5180});
  both();
  host.publish(online, {4, "test", -73, 5180});
  poll();
  empty(wifi);
  empty(later);

  // Fill one real datagram queue. Only the blocked subscriber should
  // retry, using the latest authorized signal at the time of retry.
  auto queued = block(wifi);
  host.publish(online, {4, "next", -61, 5180});
  poll();
  wireless(later, false);
  unblock(wifi,queued);
  host.publish(online, {4, "next", -64, 5180});
  poll();
  wireless(wifi, false, "wifi12", -64);
  empty(later);
  queued = block(wifi);
  host.publish(online, {4, "test", -61, 5180});
  poll();
  wireless(later, false);
  unblock(wifi,queued);
  host.publish(online); // stop sharing, still physically connected
  poll();
  empty(initial);
  empty(wifi);
  empty(later);
  host.publish(online, {4, "next", -61, 5180});
  poll();
  assert(wireless(wifi, false) == wireless(later, false));
  poll();
  empty(initial);
  empty(wifi);
  empty(later);
  host.publish({-1,false,false,false,1,-1,4}); // hidden by VPN, carrier unchanged
  poll();
  empty(wifi);
  empty(later);
  flags = IFF_UP;
  poll();
  assert(read(initial,&l,sizeof l) == sizeof l && l.header.code == 12);
  assert(wireless(wifi, true) == wireless(later, true));
  poll();
  empty(wifi);
  empty(later);
  *filter = {1,1,2};
  assert(!net_event_filter(later, buffer, false).err);
  flags = running;
  host.publish(online, {0, {}, -61, 5180});
  poll();
  assert(read(initial,&l,sizeof l) == sizeof l && l.header.code == 13);
  assert(read(later,&l,sizeof l) == sizeof l && l.header.code == 13);
  assert(wireless(wifi, false) > l.header.id);
  empty(later);
  *filter = {1,6,1};
  assert(!net_event_filter(later, buffer, false).err);
  poll();
  assert(wireless(later, false) > l.header.id);
  empty(wifi);
  // A subscriber reusing an earlier slot learns only about the new device.
  // The older listener must see the old carrier drop before the same up ID.
  assert(!net_close_fd(wifi));
  const int reused = open_event();
  assert(!net_event_filter(reused, buffer, false).err);
  auto handover = online;
  handover.wifi_unit = 270;
  host.publish(handover, {0, {}, -61, 5180});
  mac_hardware::drain();
  link_events.poll(mac_hardware::read(), [&](const char* name, unsigned& f) {
    f = !strcmp(name, "wifi13") ? running : IFF_UP;
    return true;
  });
  const unsigned departure = wireless(later, true);
  const unsigned arrival = wireless(later, false, "wifi13");
  assert(arrival > departure && arrival == wireless(reused, false, "wifi13"));
  empty(reused);
  assert(!net_close_fd(reused) && !net_close_fd(later));
  assert(!net_close_fd(initial) && !link_events.live.load());
  host.publish(online);
  mac_hardware::drain();
  maclink::MediaRequest req{};
  strcpy(req.name, "wifi12");
  mac_hardware::Sample off{};
  off.wifi = 0;
  assert(!maclink::describe_media(req, running, off) && req.status == 1 && req.active == 0x82);
  auto sample = mac_hardware::read();
  assert(!maclink::describe_media(req, running, sample) && req.status == 3 && req.active == 0x80);
  assert(!maclink::describe_media(req, IFF_UP, sample) && req.status == 1);
  sample.transport = 4;
  assert(!maclink::describe_media(req, running, sample) && req.status == 0);
  strcpy(req.name, "wifi11");
  assert(!maclink::describe_media(req, running, mac_hardware::read()) && req.status == 0);
  assert(!maclink::describe_media(req, running, {}) && req.status == 0);
  strcpy(req.name, "eth0");
  assert(!maclink::describe_media(req, running, off) && req.status == 3 && req.active == 0x20);
  g_exe_path[0] = 0;
  unsetenv("MINE_TEST_SERVICE_MEMORY");
  host.disconnect();
  mac_hardware::after_fork();
  assert(!munmap(mac_hardware::source, sizeof(mac_hardware::Word)));
  mac_hardware::source = nullptr;
}

int main() {
  using namespace idroid;
  using namespace idroid::gen;
  using namespace idroid::trap;
  namespace fs = std::filesystem;
  char tmp[] = "/tmp/ihmac-paths-XXXXXX";
  assert(mkdtemp(tmp));
  const fs::path root(tmp);
  fs::create_directories(root/"private/var/tmp/mine-local-000001");
  fs::create_directory_symlink("private/var", root/"var");
  fs::create_directory_symlink("/var/run", root/"private/var/tmp/redirect");
  fs::create_directories(root/"private/var/run");
  path::set_root(tmp);
  LocalNames registry{};
  locals = &registry;

  // A host reopen can reuse the number, device and inode of a guest
  // file. Closing or replacing the guest slot must retire its mark.
  {
    const auto file = root / "exec-identity";
    int guest = macpipe::remember(open(file.c_str(), O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC, 0600));
    assert(guest >= 0 && !net_close_fd(guest));
    int host_fd = open(file.c_str(), O_RDONLY|O_CLOEXEC);
    assert(host_fd == guest && !macpipe::on_exec() && fcntl(host_fd, F_GETFD) == FD_CLOEXEC);
    guest = macpipe::remember(open(file.c_str(), O_RDONLY|O_CLOEXEC));
    assert(guest >= 0 && net_duplicate_fd(host_fd, guest, -1) == guest);
    assert(!fcntl(guest, F_SETFD, FD_CLOEXEC));
    assert(!macpipe::on_exec() && fcntl(guest, F_GETFD) == FD_CLOEXEC);
    assert(!macpipe::set_flags(guest, FD_CLOEXEC));
    assert(net_duplicate_fd(-1, guest, -1) < 0 && macpipe::on_exec() == 1);
    assert(fcntl(host_fd, F_GETFD) == FD_CLOEXEC && !close(host_fd));
  }

  auto base = reinterpret_cast<uint64_t>(mmap(reinterpret_cast<void*>(vm::kGuestLo),
      8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  assert(vm::range_in_guest(base, 8192));
  const uint64_t bad = base + 4096, value = base + 256, len = value + 16, name = base + 512;
  assert(!mprotect(gp<void>(bad), 4096, PROT_NONE));
  interface_details();
  configd_events(value, bad);
  auto call = [](int op, std::initializer_list<uint64_t> args) {
    uint64_t a[8]{};
    std::copy(args.begin(), args.end(), a);
    Sys result{};
    assert(net_call(op, a, &result));
    return result;
  };
  {
    using namespace desktop_probe;
    static_assert(role("/System/Cryptexes/OS/System/Library/Frameworks/WebKit.framework/"
                       "Versions/A/XPCServices/com.apple.WebKit.Networking.xpc/Contents/MacOS/"
                       "com.apple.WebKit.Networking") == Networking);
    static_assert(role("/Users/test/Safari.app/Contents/MacOS/Safari") == Other);
    static_assert(role(system_jobs::account_app) == Other);
    static_assert(sample(1) && sample(4) && !sample(5) && sample(8));
    strcpy(g_exe_path, "/System/Cryptexes/App/System/Applications/Safari.app/Contents/MacOS/Safari");
    const uint8_t params[] = {250, 4,0,0,0, 0,0,0,0, 210, 8,0,0,0, 1,0,0,0,0,0,0,0};
    for (size_t n = 0; n < sizeof params; ++n) assert(!delegated(params, n));
    assert(delegated(params, sizeof params));
    memcpy(gp<void>(name), params, sizeof params);
    const auto offer = call(B_necp_open, {}), claim = call(B_necp_open, {});
    assert(!offer.err && !claim.err && monitors.get(offer.v0) && monitors.get(claim.v0));
    assert(!call(B_necp_client_action, {offer.v0, 1, value, 16, name, sizeof params}).err);
    assert(delegated_adds[Safari] == 1 && desktop_network.counts[Safari][0][0] == 1);
    // Observation must not transfer ownership or synthesize a successful claim.
    assert(call(B_necp_client_action, {claim.v0, 19, value, 16}).err == darwin::err(ENOTSUP));
    assert(actions[6] == 19 && desktop_network.counts[Safari][6][1] == 1);
    assert(!desktop_network.counts[Safari][6][0]);
    assert(!call(B_necp_client_action, {offer.v0, 3, value, 16, name, sizeof params}).err);
    assert(!memcmp(gp<void>(name), params, sizeof params));
    assert(call(B_necp_client_action, {claim.v0, 3, value, 16, name, sizeof params}).err ==
           darwin::ENOENT_);
    assert(call(B_necp_client_action, {offer.v0, 1, value, 16, bad, sizeof params}).err ==
           darwin::EFAULT_);
    assert(delegated_adds[Safari] == 1 && desktop_network.counts[Safari][0][1] == 1);
    assert(!net_close_fd(offer.v0) && !net_close_fd(claim.v0));
    g_exe_path[0] = 0;
    puts("PASS NECP staged delegation, failed CLAIM, copy fault and unchanged client ownership");
  }
  ProxyRetries retries;
  for (unsigned i = 0; i < 16; ++i) assert(!retries.defer(1 + i));
  assert(!retries.defer(1 + ProxyRetries::window));
  for (unsigned i = 1; i < 16; ++i) assert(!retries.defer(1 + ProxyRetries::window + i));
  const auto trip = 2 * ProxyRetries::window;
  assert(retries.defer(trip) && !retries.defer(0));
  assert(retries.defer(trip + ProxyRetries::cooldown - 1));
  assert(!retries.defer(trip + ProxyRetries::cooldown));

  // Dispatch Darwin connectx with real loopback UDP sockets. No packets
  // are sent, and rejected calls must not bind or update either output.
  auto datagram = [&](const char* program, bool v6, unsigned port, bool fallback) {
    strcpy(g_exe_path, program);
    const auto fd = call(B_socket, {v6 ? 30u : 2u, SOCK_DGRAM, 0});
    assert(!fd.err);
    const uint32_t size = v6 ? 28 : 16;
    auto dst = gp<uint8_t>(name);
    memset(dst, 0, size);
    dst[0] = size;
    dst[1] = v6 ? 30 : 2;
    dst[2] = port >> 8;
    dst[3] = port;
    if (v6) dst[23] = 1;
    else { dst[4] = 127; dst[7] = 1; }
    uint64_t endpoints[] = {0, 0, 0, name, size};
    memcpy(gp<void>(base), endpoints, sizeof endpoints);
    *gp<size_t>(value) = 77;
    *gp<uint32_t>(len) = 99;
    auto result = call(B_connectx, {fd.v0, base, 0, 0, 0, 0, value, len});
    assert(result.err == (fallback ? darwin::err(ENETUNREACH) : 0));
    assert(*gp<size_t>(value) == (fallback ? 77u : 0u));
    assert(*gp<uint32_t>(len) == (fallback ? 99u : 1u));
    sockaddr_storage peer{};
    socklen_t length = sizeof peer;
    int rc = getpeername(fd.v0, reinterpret_cast<sockaddr*>(&peer), &length);
    if (fallback) assert(rc == -1 && errno == ENOTCONN);
    else assert(!rc && peer.ss_family == (v6 ? AF_INET6 : AF_INET));
    assert(!net_close_fd(fd.v0));
  };
  constexpr char proxy[] = "/usr/libexec/networkserviceproxy";
  constexpr char web[] = "/test/com.apple.WebKit.Networking";
  assert(!setenv("MINE_DESKTOP_NET", "test", 1));
  datagram(proxy, false, 443, false);
  assert(proxy_retries.attempts == 1);
  proxy_retries.attempts = 16;
  proxy_retries.start = maclink::now_ns();
  datagram(proxy, false, 443, true);
  datagram(proxy, false, 444, false);
  datagram("/test/networkserviceproxy", false, 443, false);
  datagram(web, false, 443, true);
  int six = socket(AF_INET6, SOCK_DGRAM, 0);
  if (six >= 0) {
    sockaddr_in6 loop{};
    loop.sin6_family = AF_INET6;
    loop.sin6_addr = in6addr_loopback;
    if (!bind(six, reinterpret_cast<sockaddr*>(&loop), sizeof loop)) {
      datagram(proxy, true, 443, true);
      datagram(proxy, true, 444, false);
      datagram(web, true, 443, false);
    }
    close(six);
  }
  strcpy(g_exe_path, proxy);
  sockaddr_storage remote{};
  auto& v4 = reinterpret_cast<sockaddr_in&>(remote);
  v4.sin_family = AF_INET;
  v4.sin_port = htons(443);
  const int stream = socket(AF_INET, SOCK_STREAM, 0);
  assert(stream >= 0 && !defer_quic(stream, remote));
  close(stream);
  unsetenv("MINE_DESKTOP_NET");
  datagram(proxy, false, 443, false);
  assert(proxy_retries.retry_at);
  net_exec();
  assert(!proxy_retries.attempts && !proxy_retries.retry_at);
  g_exe_path[0] = 0;

  auto address = [&](const std::string& text) -> uint64_t {
    assert(text.size() <= 104);
    auto p = gp<uint8_t>(base);
    p[0] = text.size() + 2;
    p[1] = 1;
    memcpy(p + 2, text.data(), text.size());
    return p[0];
  };
  auto option = [&](uint64_t fd, bool pid, uint32_t cap = 4) {
    *gp<uint32_t>(len) = cap;
    return call(B_getsockopt, {fd, pid ? 0u : 0xffffu, pid ? 2u : 0x1020u, value, len});
  };
  auto socket_fd = [&]() {
    auto fd = call(B_socket, {1, SOCK_STREAM, 0});
    assert(!fd.err);
    return fd.v0;
  };
  uint64_t server = socket_fd();
  assert(option(server, true).err == darwin::err(ENOTCONN));
  assert(call(B_bind, {server, bad, 8}).err == darwin::EFAULT_);
  assert(call(B_connect, {server, bad, 8}).err == darwin::EFAULT_);
  assert(call(B_bind, {server, base, address("")}).err == darwin::EINVAL_);
  for (auto path : {"/var/tmp/redirect/service", "/var/run/unknown", "/var/tmp/../run/service",
                    "/var/run/com.apple.launchd.FnbLlcxuFo/Listeners", "/Volumes/Host/tmp/ipc"})
    assert(call(B_bind, {server, base, address(path)}).err == darwin::EAFNOSUPPORT_);
  proc::confined = true;
  assert(!application_listener("/Users/mine-test/Library/Containers/other/Data/ipc", true));
  assert(application_listener("/Users/mine-test/Library/Containers/org.example/Data/ipc", true));
  assert(!application_listener("/tmp/ipc", false));
  proc::confined = false;

  const std::string target = "/var/tmp/mine-local-000001/" + std::string(76, 'x');
  assert(target.size() == 103);
  const auto length = address(target);
  assert(!call(B_bind, {server, base, length}).err);
  assert(!call(B_listen, {server, 4}).err);
  *gp<uint32_t>(len) = 106;
  assert(!call(B_getsockname, {server, name, len}).err);
  assert(*gp<uint32_t>(len) == length && !memcmp(gp<void>(base), gp<void>(name), length));
  assert(call(B_getsockname, {server, name, bad}).err == darwin::EFAULT_);
  assert(call(B_getsockname, {server, bad, len}).err == darwin::EFAULT_);
  *gp<uint32_t>(len) = 3;
  memset(gp<void>(name), 0xab, 106);
  assert(!call(B_getsockname, {server, name, len}).err);
  assert(*gp<uint32_t>(len) == length && !memcmp(gp<void>(base), gp<void>(name), 3));
  assert(*gp<uint8_t>(name + 3) == 0xab);
  uint64_t other = socket_fd();
  assert(call(B_bind, {other, base, length}).err == darwin::err(EADDRINUSE));
  close(other);
  proc::child = fork();
  assert(proc::child >= 0);
  if (!proc::child) {
    close(server);
    proc::guest = 402;
    uint64_t client = socket_fd();
    assert(!call(B_connect, {client, base, length}).err);
    *gp<uint32_t>(len) = 106;
    assert(!call(B_getpeername, {client, name, len}).err);
    assert(*gp<uint32_t>(len) == length && !memcmp(gp<void>(base), gp<void>(name), length));
    assert(!option(client, true).err && *gp<int>(value) == 401);
    memcpy(gp<void>(name), "hello", 5);
    assert(call(B_sendto, {client, name, 5}).v0 == 5);
    close(client);
    _exit(0);
  }
  auto accepted = call(B_accept, {server});
  assert(!accepted.err);
  uint64_t conn = accepted.v0;
  int status;
  assert(waitpid(proc::child, &status, 0) == proc::child && !status);
  assert(!option(conn, true).err && *gp<int>(value) == 402);
  proc::child = -1;
  assert(option(conn, true).err == darwin::ESRCH_);
  assert(option(conn, true, 1).err == darwin::EINVAL_);
  assert(option(conn, false, 2).err == darwin::EINVAL_);
  assert(call(B_getsockopt, {conn, 0, 2, value, bad}).err == darwin::EFAULT_);
  *gp<uint32_t>(len) = 4;
  assert(call(B_getsockopt, {conn, 0xffff, 0x1020, bad, len}).err == darwin::EFAULT_);
  assert(!option(conn, false).err && *gp<int>(value) == 5);
  assert(call(B_recvfrom, {conn, name, 2}).v0 == 2);
  assert(!option(conn, false).err && *gp<int>(value) == 3);
  assert(call(B_recvfrom, {conn, name+2, 3}).v0 == 3);
  assert(!option(conn, false).err && *gp<int>(value) == 0 && !memcmp(gp<void>(name), "hello", 5));
  close(conn);
  close(server);

  const std::string ssh = "/var/run/com.apple.launchd.FnbLlcxuFo";
  const auto dir = root / ssh.substr(1);
  fs::create_directories(dir);
  darwin::set_owner(dir.c_str(), -1, 501, 20);
  proc::guest = 1;
  server = socket_fd();
  auto size = address(ssh + "/Listeners");
  assert(!call(B_bind, {server, base, size}).err && !call(B_listen, {server, 1}).err);
  proc::guest = 401;
  other = socket_fd();
  assert(!chmod(dir.c_str(), 0755));
  assert(call(B_connect, {other, base, size}).err == darwin::EACCES_);
  assert(!chmod(dir.c_str(), 0700));
  assert(!call(B_connect, {other, base, size}).err);
  close(other);
  close(server);

  locals = nullptr;
  auto fds = []() { return std::distance(fs::directory_iterator("/proc/self/fd"), fs::directory_iterator{}); };
  const auto before = fds();
  for (int prot : {PROT_NONE, PROT_READ}) {
    assert(!mprotect(gp<void>(bad), 4096, prot));
    assert(call(B_socketpair, {1, SOCK_STREAM, 0, bad}).err == darwin::EFAULT_ && fds() == before);
  }
  assert(!call(B_socketpair, {1, SOCK_STREAM, 0, name}).err);
  auto pair = gp<int>(name);
  assert(!option(pair[0], true).err && *gp<int>(value) == 401);
  assert(!call(B_getsockopt, {uint64_t(pair[0]), 0xffff, 0x1008, value, len}).err && *gp<int>(value) == SOCK_STREAM);
  assert(!call(B_getsockopt, {uint64_t(pair[0]), 0xffff, 0x1001, value, len}).err && *gp<int>(value) > 0);
  assert(write(pair[1], "hello", 5) == 5);
  assert(!option(pair[0], false).err && *gp<int>(value) == 5);
  close(pair[0]);
  close(pair[1]);
  assert(!munmap(gp<void>(base), 8192));
  fs::remove_all(root);
  puts("Darwin Unix socket integration passed");
}
