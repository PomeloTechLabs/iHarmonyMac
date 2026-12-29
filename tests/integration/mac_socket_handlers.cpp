// SPDX-License-Identifier: GPL-3.0-or-later
// Linux host integration: actual Darwin network dispatcher, path resolver,
// guest memory copies and Unix sockets. Only process identity and unrelated
// notification/VM hooks are supplied by the test.
#include <cassert>
#include <barrier>
#include <filesystem>
#include <poll.h>
#include <sys/wait.h>
#include <thread>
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
// The cross-process IPC wake and watcher run in mac_resolver_events.
namespace ipc { void watch_network() {} void network_changed() { std::abort(); } }
namespace trap {
bool delegate_allowed = false;
bool entitlement(const char*, const char* key, char* out, size_t cap) {
  assert(!strcmp(key, "com.apple.private.network.socket-delegate"));
  snprintf(out, cap, "%s", delegate_allowed ? "true" : "");
  return delegate_allowed;
}
}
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
  // IO80211 expects exactly 0x250 bytes after the interface. Assert the
  // wire format independently of the producer, including every absent field.
  auto signal_event = [&](int fd, int signal, const char* name = "wifi12", uint32_t tx_rate = 0) {
    struct { PowerEvent p; uint8_t payload[0x250]; } event{};
    static_assert(sizeof(event)==632);
    assert(recv(fd,&event,sizeof event,MSG_TRUNC)==sizeof event);
    const auto& h=event.p.header;
    assert(h.size==632 && h.vendor==1 && h.group==6 && h.subclass==1 && h.code==39);
    assert(!strcmp(event.p.name,name));
    uint8_t expected[0x250]={1};
    memcpy(expected+4,&signal,4);
    const int16_t snr = signal + 95, noise = -95;
    expected[0x0b] = expected[0x0e] = 1;
    memcpy(expected+0x0c, &snr, 2);
    memcpy(expected+0x10, &noise, 2);
    memcpy(expected+0x90, &tx_rate, 4);
    assert(!memcmp(expected,event.payload,sizeof expected));
    return h.id;
  };
  auto wireless = [&](int fd, bool down, const char* expected = "wifi12", int signal = -61) {
    WirelessEvent e{};
    assert(recv(fd, &e, sizeof e, MSG_TRUNC) == sizeof e);
    auto& h = e.interface.header;
    assert(h.size == 72 && h.vendor == 1 && h.group == 6 && h.subclass == 1 && h.code == 4);
    assert(!strcmp(e.interface.name, expected) && e.data.down == unsigned(down));
    assert(e.data.rssi == (down ? 0 : signal) && e.data.snr == (down ? 0 : signal + 95));
    assert(e.data.noise == (down ? 0 : -95) && !e.data.reserved);
    assert(!e.data.involuntary && !e.data.reason && !e.data.subreason && !e.data.tail);
    // Both link directions invalidate airportd's SSID and BSSID. Only
    // a successful association carries ASSOC_DONE and a signal report.
    auto last = h.id;
    auto companion = [&](const PowerEvent& msg, unsigned code, unsigned size) {
      const auto& header = msg.header;
      assert(header.size == size && header.vendor == 1 && header.group == 6 &&
             header.subclass == 1 && header.code == code && header.id > last);
      assert(!strcmp(msg.name, expected));
      last = header.id;
    };
    for (auto code : {2u, 3u}) {
      PowerEvent msg{};
      assert(recv(fd, &msg, sizeof msg, MSG_TRUNC) == sizeof msg);
      companion(msg, code, 40);
    }
    if (!down) {
      AssocDoneEvent assoc{};
      assert(recv(fd, &assoc, sizeof assoc, MSG_TRUNC) == sizeof assoc);
      companion(assoc.interface, 9, 40 + 0x21c);
      uint8_t payload[0x21c]{};
      payload[0x214] = payload[0x218] = 1;
      assert(!memcmp(payload, assoc.data, sizeof payload));
      assert(signal_event(fd,signal,expected)>last);
    }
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
  const mac_hardware::WifiInfo slower{4, "test", -73, 5180, 144, {}, 0, {}};
  host.publish(online, slower);
  poll();
  assert(signal_event(wifi,-73,"wifi12",144)==signal_event(later,-73,"wifi12",144));
  host.publish(online, slower);
  poll();
  empty(wifi);
  empty(later);
  empty(initial);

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
  signal_event(later,-64);
  empty(later);
  queued = block(wifi);
  host.publish(online, {4, "next", -69, 5180});
  poll();
  signal_event(later,-69);
  unblock(wifi,queued);
  host.publish(online, {4, "next", -70, 5180});
  poll();
  assert(signal_event(wifi,-70)==signal_event(later,-70));
  queued=block(wifi);
  host.publish(online, {4, "next", -71, 5180});
  poll();
  signal_event(later,-71);
  unblock(wifi,queued);
  host.publish(online); // a blocked signal must not be retried after revocation
  poll();
  empty(wifi);
  empty(later);
  empty(initial);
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
  puts("PASS Wi-Fi RSSI event 39, exact fields, late listeners, backpressure, revocation and handover");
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

// Exercise the Darwin 64-bit ABI independently of the dispatcher's C++ types.
// Network.framework can leave more receive slots than there are packets.
static void batch_datagrams(uint64_t page, uint64_t inaccessible) {
  using namespace idroid;
  using namespace idroid::gen;
  using namespace idroid::trap;
  struct Message {
    uint64_t address;
    uint32_t address_size, pad;
    uint64_t vectors;
    int32_t count, pad2;
    uint64_t control;
    uint32_t control_size, flags;
    uint64_t bytes;
  };
  static_assert(sizeof(Message) == 56);
  const auto p = page + 1024;
  auto msg = gp<Message>(p);
  auto vec = gp<iovec>(p + 256);
  auto src = gp<char>(p + 768);
  auto dst = gp<char>(p + 864);
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  assert(fd >= 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t size = sizeof addr;
  assert(!bind(fd, reinterpret_cast<sockaddr*>(&addr), size));
  assert(!getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &size));
  auto peer = gp<uint8_t>(p + 512);
  memcpy(peer, &addr, sizeof addr);
  peer[0] = sizeof addr;
  peer[1] = 2;
  auto run = [&](int op, uint64_t ptr, uint64_t count, unsigned flags = 0) {
    const uint64_t args[8]{uint64_t(fd), ptr, count, flags};
    Sys result{};
    assert(net_call(op, args, &result));
    return result;
  };
  assert(run(B_sendmsg_x, p, 0).err == darwin::EINVAL_);
  assert(run(B_recvmsg_x, vm::kGuestHi - 48, 1).err == darwin::EFAULT_);
  assert(run(B_sendmsg_x, inaccessible, 1).err == darwin::EFAULT_);
  memset(msg, 0, 3 * sizeof(*msg));
  msg[0].vectors = inaccessible;
  msg[0].count = 1;
  assert(run(B_sendmsg_x, p, 1).err == darwin::EFAULT_);
  memcpy(src, "alphabeta", 9);
  vec[0] = {src, 2};
  vec[1] = {src + 2, 3};
  vec[2] = {src + 5, 4};
  for (unsigned i = 0; i < 2; ++i) {
    msg[i].address = p + 512;
    msg[i].address_size = sizeof addr;
    msg[i].vectors = p + 256 + i * 2 * sizeof(iovec);
    msg[i].count = 2 - i;
  }
  msg[2].count = -1;
  msg[2].bytes = 999;
  auto r = run(B_sendmsg_x, p, 3);
  assert(!r.err && r.v0 == 2 && msg[0].bytes == 5 && msg[1].bytes == 4 && msg[2].bytes == 999);
  assert(run(B_sendmsg_x, p + 2 * sizeof(*msg), 1).err == darwin::EINVAL_);
  for (unsigned i = 0; i < 3; ++i) {
    msg[i].address = p + 576 + i * 32;
    msg[i].address_size = sizeof addr;
    msg[i].vectors = p + 256 + i * sizeof(iovec);
    msg[i].count = 1;
    vec[i] = {dst + 16 * i, i == 1 ? 2u : 16u};
  }
  r = run(B_recvmsg_x, p, 3); // blocking fd, third receive must never block
  assert(!r.err && r.v0 == 2 && msg[0].bytes == 5 && msg[1].bytes == 2 && msg[2].bytes == 999);
  assert(!memcmp(dst, "alpha", 5) && !memcmp(dst + 16, "be", 2));
  assert(!msg[0].flags && msg[1].flags == 0x10 && msg[0].address_size == sizeof addr);
  assert(!memcmp(peer, gp<void>(p + 576), sizeof addr));
  assert(run(B_recvmsg_x, p, 1, 0x80).err == darwin::EAGAIN_);
  // A successful empty packet is one message, even with a zero byte count.
  assert(sendto(fd, nullptr, 0, 0, reinterpret_cast<sockaddr*>(&addr), size) == 0);
  r = run(B_recvmsg_x, p, 2);
  assert(!r.err && r.v0 == 1 && !msg[0].bytes);
  // The fixed header fits here but the extended length field isn't writable.
  memcpy(gp<void>(inaccessible - 48), msg, 48);
  assert(sendto(fd, src, 5, 0, reinterpret_cast<sockaddr*>(&addr), size) == 5);
  assert(run(B_recvmsg_x, inaccessible - 48, 1).err == darwin::EFAULT_);
  // Ordinary calls share the marshalling path but return bytes rather
  // than packets. Exercise the larger vector fallback and MSG_PEEK.
  for (unsigned i = 0; i < 9; ++i) vec[i] = {src + i, 1};
  msg[0].count = 9;
  msg[0].address = p + 512;
  msg[0].bytes = 987;
  r = run(B_sendmsg, p, 0);
  assert(!r.err && r.v0 == 9 && msg[0].bytes == 987);
  msg[0].count = 1;
  vec[0] = {dst, 16};
  r = run(B_recvmsg, p, 2);
  assert(!r.err && r.v0 == 9 && !memcmp(dst, src, 9) && msg[0].bytes == 987);
  r = run(B_recvmsg_x, p, 1);
  assert(!r.err && r.v0 == 1 && msg[0].bytes == 9 && !memcmp(dst, src, 9));
  msg[0].control = inaccessible;
  msg[0].control_size = 16;
  assert(run(B_sendmsg, p, 0).err == darwin::EFAULT_);
  assert(!close(fd));
  puts("PASS Darwin UDP batches, partial progress, truncation, zero length, bad guest memory");
}

static void descriptor_inheritance() {
  using namespace idroid;
  using namespace idroid::gen;
  using namespace idroid::trap;
  namespace d = idroid::darwin;
  static_assert(B_pipe2 == 148 && kBsd[148].nargs == 2 && B_dup3 == 149 && kBsd[149].nargs == 3);
  static_assert(d::O_CLOFORK_ == 0x08000000 && d::FD_CLOFORK_ == 2);
  assert(guest_pipe(d::O_APPEND_, false).err == d::EINVAL_);
  auto checked = [](pid_t pid) {
    int status;
    assert(pid > 0 && waitpid(pid, &status, 0) == pid && status == 0);
  };
  for (unsigned bits = 0; bits < 16; ++bits) {
    const bool exec = bits & 1, drop = bits & 2, nonblock = bits & 4, terminal = bits & 8;
    const int flags = (exec ? d::O_CLOEXEC_ : 0) | (drop ? d::O_CLOFORK_ : 0);
    const auto pair = guest_pipe(flags | (nonblock ? d::O_NONBLOCK_ : 0), terminal);
    assert(!pair.err);
    const int r = int(pair.v0), w = int(pair.v1);
    assert(!terminal || (r >= 64 && w >= 64));
    for (int fd : {r, w}) {
      assert(guest_get_fd_flags(fd) == int(bits & 3));
      assert(fcntl(fd, F_GETFD) == int(exec));
      assert(bool(fcntl(fd, F_GETFL) & O_NONBLOCK) == nonblock);
    }
    const int copied = net_duplicate_fd(w, 0, F_DUPFD);
    assert(copied >= 0 && !guest_get_fd_flags(copied));
    int target = open("/dev/null", O_RDONLY | O_CLOEXEC);
    assert(target >= 0 && net_duplicate_fd(w, target, -1, flags) == target);
    assert(guest_get_fd_flags(target) == int(bits & 3));
    errno = 0;
    assert(net_duplicate_fd(-1, target, -1, flags) < 0 && errno == EBADF);
    assert(guest_get_fd_flags(target) == int(bits & 3));
    auto child = fork_with_monitors(fork);
    if (!child) {
      assert(macpipe::on_fork() == (drop ? 3 : 0));
      assert(!guest_get_fd_flags(copied));
      for (int fd : {r, w, target})
        assert(drop ? guest_get_fd_flags(fd) < 0 : guest_get_fd_flags(fd) == int(exec));
      assert(macpipe::on_exec() == (exec && !drop ? 3 : 0));
      assert(write(copied, "x", 1) == 1);
      _exit(0);
    }
    checked(child);
    char byte;
    assert(read(r, &byte, 1) == 1 && byte == 'x');
    assert(guest_get_fd_flags(w) == int(bits & 3));
    assert(net_duplicate_fd(w, target, -1) == target && !guest_get_fd_flags(target));
    assert(!net_close_fd(target) && !net_close_fd(copied));
    assert(!net_close_fd(w) && !net_close_fd(r));
  }
  auto first = open_monitor();
  assert(!first.err);
  int fd = int(first.v0);
  assert(guest_get_fd_flags(fd) == 3);
  int second = net_duplicate_fd(fd, 0, F_DUPFD);
  int third = net_duplicate_fd(fd, 0, F_DUPFD_CLOEXEC);
  assert(second >= 0 && third >= 0 && guest_get_fd_flags(second) == 0 && guest_get_fd_flags(third) == 1);
  assert(!guest_set_fd_flags(fd, FD_CLOEXEC));
  assert(net_duplicate_fd(fd, second, -1, d::O_CLOFORK_) == second);
  assert(net_duplicate_fd(fd, third, -1, d::O_CLOFORK_ | d::O_CLOEXEC_) == third);
  assert(guest_get_fd_flags(second) == 2 && guest_get_fd_flags(third) == 3);
  auto child = fork_with_monitors(fork);
  if (!child) {
    assert(guest_get_fd_flags(fd) == 1 && monitors.live(fd));
    assert(guest_get_fd_flags(second) < 0 && guest_get_fd_flags(third) < 0);
    net_exec();
    assert(!monitors.get(fd) && guest_get_fd_flags(fd) < 0);
    _exit(0);
  }
  checked(child);
  assert(guest_get_fd_flags(fd) == 1 && guest_get_fd_flags(second) == 2 && guest_get_fd_flags(third) == 3);
  net_exec();
  assert(guest_get_fd_flags(fd) < 0 && guest_get_fd_flags(third) < 0 && monitors.live(second));
  assert(!net_close_fd(second));
  const auto p = guest_pipe(d::O_CLOFORK_, false);
  assert(!p.err && !guest_set_fd_flags(p.v0, 0));
  assert(!macpipe::set_flags(p.v1, FD_CLOEXEC) && guest_get_fd_flags(p.v1) == 3);
  assert(!macpipe::inherit(p.v1) && guest_get_fd_flags(p.v1) == 2);
  assert(!macpipe::on_exec() && guest_get_fd_flags(p.v1) == 2);
  assert(macpipe::on_fork() == 1 && !guest_get_fd_flags(p.v0));
  assert(!net_close_fd(p.v0));
  const auto stale = guest_pipe(d::O_CLOFORK_, false);
  assert(!stale.err && !close(stale.v0));
  int replacement = open("/dev/null", O_RDONLY | O_CLOEXEC);
  assert(replacement == int(stale.v0) && macpipe::on_fork() == 1 && fcntl(replacement, F_GETFD) == FD_CLOEXEC);
  assert(!close(replacement));
  puts("PASS pipe2 and dup3, 16 fork combinations, terminal high slots, reused descriptors, NECP flags 3 and child retention");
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
  void* shared = mmap(nullptr, sizeof(LocalNames), PROT_READ | PROT_WRITE,
                      MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  assert(shared != MAP_FAILED);
  locals = new (shared) LocalNames{};
  descriptor_inheritance();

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
  assert(base!=UINT64_MAX);
  // The x86-64 sanitizer shadow can occupy the guest address hint. Register
  // just this fixture in the alternate heap, keeping the fault page intact.
  if (!vm::range_in_guest(base,8192)) {
    vm::g_heap_start=base;
    vm::g_heap_end=base+8192;
  }
  assert(vm::range_in_guest(base, 8192));
  const uint64_t bad = base + 4096, value = base + 256, len = value + 16, name = base + 512;
  assert(!mprotect(gp<void>(bad), 4096, PROT_NONE));
  {
    // The kernel resolver adapter only receives unicast names. Use an
    // address literal to exercise copyin/copyout without live DNS.
    assert(macdns::unicast_name("example.org.", 12));
    assert(macdns::unicast_name("notlocal", 8));
    assert(macdns::unicast_name("local.example", 13));
    assert(macdns::multicast_name("printer.LoCaL.", 14));
    assert(macdns::multicast_name("local", 5));
    assert(!macdns::multicast_name("localhost", 9));
    assert(!macdns::unicast_name("test.LoCaL.", 11));
    assert(!macdns::unicast_name("a..b", 4));
    assert(!macdns::unicast_name("a b", 3));
    assert(!macdns::unicast_name("a\0b", 3));
    assert(!macdns::unicast_name(std::string(64, 'a').c_str(), 64));
    const uint64_t answer = base + 1024;
    uint64_t query[] = {0, 0, answer, len, name, 9};
    *gp<size_t>(len) = 640;
    memcpy(gp<char>(name), "127.0.0.1", 9);
    assert(!resolve_desktop(query).err && *gp<size_t>(len) == sizeof(macdns::Record));
    auto* record = gp<macdns::Record>(answer);
    assert(record->type == 1 && record->length == 4 && record->data[0] == 127 && record->data[3] == 1);
    assert(resolve_desktop(query).err == d::ENOMEM_);
    *gp<size_t>(len) = 640;
    query[2] = bad;
    assert(resolve_desktop(query).err == d::EFAULT_);
    query[2] = answer;
    query[4] = bad;
    assert(resolve_desktop(query).err == d::EFAULT_);
    puts("PASS desktop DNS record, unicast boundary, truncated and faulting buffers");
  }
  batch_datagrams(base, bad);
  interface_details();
  configd_events(value, bad);
  auto call = [](int op, std::initializer_list<uint64_t> args) {
    uint64_t a[8]{};
    std::copy(args.begin(), args.end(), a);
    Sys result{};
    assert(net_call(op, a, &result));
    return result;
  };
  auto fds = []() { return std::distance(fs::directory_iterator("/proc/self/fd"), fs::directory_iterator{}); };
  {
    const auto before=fds();
    assert(call(B_socket,{17,SOCK_DGRAM,0}).err==41);
    auto opened=call(B_socket,{17,SOCK_RAW,0});
    assert(!opened.err && mac_route::identity(opened.v0));
    const uint64_t fd=opened.v0;
    assert(fds()==before+1);
    *gp<uint32_t>(len)=4;
    assert(!call(B_getsockopt,{fd,0xffff,0x1008,value,len}).err && *gp<int>(value)==SOCK_RAW);
    assert(call(B_connect,{fd,0,0}).err==darwin::ENOTSUP_);
    uint8_t* p=gp<uint8_t>(name);
    memset(p,0,96);
    p[0]=96; p[2]=5; p[3]=1; p[8]=3; p[20]=88; p[24]=42;
    auto send_request=[&](uint64_t dest,uint64_t bytes=96) {
      return call(B_sendto,{dest,name,bytes,0,0,0});
    };
    assert(send_request(fd,91).err==darwin::EINVAL_);
    assert(send_request(fd,95).err==darwin::EINVAL_);
    assert(send_request(fd,65536).err==darwin::EINVAL_);
    assert(call(B_sendto,{fd,bad,96,0,0,0}).err==darwin::EFAULT_);
    assert(call(B_sendto,{fd,name,96,0,value,16}).err==darwin::ENOTSUP_);
    p[2]=4;
    assert(send_request(fd).err==darwin::EINVAL_);
    p[2]=5;
    uint8_t reply[96]{};
    assert(recv(fd,reply,sizeof reply,MSG_DONTWAIT)<0 && errno==EAGAIN);
    const int alias=net_duplicate_fd(fd,0,F_DUPFD);
    assert(alias>=0 && mac_route::identity(alias)==mac_route::identity(fd));
    assert(send_request(alias).v0==96 && p[8]==3 && p[24]==42);
    assert(recv(fd,reply,sizeof reply,MSG_DONTWAIT)==96);
    int32_t pid;
    memcpy(&pid,reply+16,4);
    assert(pid==proc::self_pid() && reply[8]==0x43 && !reply[24] && reply[20]==88);
    auto* vec=gp<iovec>(base+1024);
    vec[0]={p,24}; vec[1]={p+24,72};
    auto* h=gp<MessageHeader>(base+1152);
    *h={}; h->iov=base+1024; h->count=2;
    assert(call(B_sendmsg,{fd,base+1152,0}).v0==96);
    assert(recv(alias,reply,sizeof reply,MSG_DONTWAIT)==96 && reply[8]==0x43 && reply[20]==88);
    // Replacing a route alias during a write may reject it or acknowledge
    // the original socket. No reply may land on the new local endpoint.
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, pair));
    std::barrier rendezvous(2);
    const auto route_id = mac_route::identity(alias);
    std::thread writer([&] {
      for (int i = 0; i < 256; ++i) {
        rendezvous.arrive_and_wait();
        const auto r = mac_route::acknowledge(alias, route_id, name, 96);
        assert(r.err == darwin::EBADF_ || (!r.err && r.v0 == 96));
        rendezvous.arrive_and_wait();
      }
    });
    for (int i = 0; i < 256; ++i) {
      rendezvous.arrive_and_wait();
      assert(net_duplicate_fd(pair[0], alias, -1) == alias);
      rendezvous.arrive_and_wait();
      assert(recv(pair[1], reply, sizeof reply, MSG_DONTWAIT) < 0 && errno == EAGAIN);
      const auto n = recv(fd, reply, sizeof reply, MSG_DONTWAIT);
      assert((n == 96 && reply[8] == 0x43) || (n < 0 && errno == EAGAIN));
      assert(net_duplicate_fd(fd, alias, -1) == alias);
    }
    writer.join();
    assert(!net_close_fd(pair[0]) && !net_close_fd(pair[1]));
    puts("PASS PF_ROUTE 256 competing dup2 replacements, no misdirected ACK");
    assert(!net_close_fd(fd) && !mac_route::identity(fd) && mac_route::identity(alias));
    int cap=4096;
    assert(!setsockopt(alias,SOL_SOCKET,SO_SNDBUF,&cap,sizeof cap));
    int full=0;
    for (int i=0;i<4096;++i) {
      auto r=send_request(alias);
      if (r.err) { full=r.err; break; }
      assert(r.v0==96);
    }
    assert(full==darwin::EAGAIN_ || full==darwin::err(ENOBUFS));
    assert(!(fcntl(alias,F_GETFL)&O_NONBLOCK));
    while (recv(alias,reply,sizeof reply,MSG_DONTWAIT)==96) {}
    assert(send_request(alias).v0==96);
    const int other=open("/dev/null",O_RDONLY);
    assert(other>=0 && net_duplicate_fd(other,alias,-1)==alias && !mac_route::identity(alias));
    assert(!net_close_fd(alias) && !net_close_fd(other));
    assert(fds()==before);
    puts("PASS PF_ROUTE private ACK, PID and sequence, vectors, full queue, errors, alias replacement and release");
  }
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
    for (size_t n = 0; n < sizeof params; ++n) assert(!maclink::delegated_upid(params, n));
    assert(maclink::delegated_upid(params, sizeof params) == 1);
    memcpy(gp<void>(name), params, sizeof params);
    const auto offer = call(B_necp_open, {}), claim = call(B_necp_open, {});
    assert(!offer.err && !claim.err && monitors.get(offer.v0) && monitors.get(claim.v0));
    assert(call(B_necp_client_action, {offer.v0, 1, value, 16, name, sizeof params}).err ==
           darwin::EPERM_);
    assert(!locals->offers.active && !monitors.get(offer.v0)->count);
    delegate_allowed = true;
    assert(!call(B_necp_client_action, {offer.v0, 1, value, 16, name, sizeof params}).err);
    delegate_allowed = false;
    assert(delegated_adds[Safari] == 2 && desktop_network.counts[Safari][0][0] == 1);
    assert(call(B_necp_client_action, {claim.v0, 19, value, 16}).err == darwin::ENOENT_);
    assert(actions[6] == 19 && desktop_network.counts[Safari][6][1] == 1);
    assert(!desktop_network.counts[Safari][6][0]);
    assert(!call(B_necp_client_action, {offer.v0, 3, value, 16, name, sizeof params}).err);
    assert(!memcmp(gp<void>(name), params, sizeof params));
    assert(call(B_necp_client_action, {claim.v0, 3, value, 16, name, sizeof params}).err ==
           darwin::ENOENT_);
    assert(call(B_necp_client_action, {offer.v0, 1, value, 16, bad, sizeof params}).err ==
           darwin::EFAULT_);
    assert(delegated_adds[Safari] == 2 && desktop_network.counts[Safari][0][1] == 2);
    assert(!net_close_fd(offer.v0) && !net_close_fd(claim.v0));
    assert(!locals->offers.active);
    g_exe_path[0] = 0;
    puts("PASS NECP entitlement, wrong receiver and copy fault");
  }
  {
    auto open_path = [&]() {
      auto fd = call(B_necp_open, {});
      assert(!fd.err && monitors.get(fd.v0));
      return fd.v0;
    };
    auto action = [&](uint64_t fd, uint64_t op, uint64_t key) {
      return call(B_necp_client_action, {fd, op, key, 16, name, 2048});
    };
    auto make = [&](uint64_t fd, uint64_t key, uint64_t receiver, bool local = false) {
      uint8_t params[22] = {250, 4,0,0,0, 0,0,0,0, 210, 8,0,0,0};
      if (local) { params[0] = 9; memcpy(params + 5, "lo0", 4); }
      memcpy(params + 14, &receiver, 8);
      memcpy(gp<void>(name), params, sizeof params);
      return call(B_necp_client_action, {fd, 1, key, 16, name, sizeof params});
    };
    auto readable = [](int fd, int wait = 0) {
      pollfd p{fd, POLLIN, 0};
      return poll(&p, 1, wait) == 1 && (p.revents & POLLIN);
    };
    const uint64_t a = open_path(), b = open_path();
    // A loopback client remains local after transfer to another monitor.
    // Use the actual BSD copy and timer paths, including a failed output.
    {
      uint8_t params[] = {9,4,0,0,0,'l','o','0',0,210,8,0,0,0};
      uint8_t input[sizeof params+8]{};
      memcpy(input,params,sizeof params);
      uint64_t upid=401;
      memcpy(input+sizeof params,&upid,sizeof upid);
      memcpy(gp<void>(name),input,sizeof input);
      assert(!call(B_necp_client_action,{a,1,value,16,name,sizeof input}).err);
      assert(!action(b,19,value).err && readable(b,100));
      assert(call(B_necp_client_action,{b,16,value,16,bad,128}).err==darwin::EFAULT_);
      assert(readable(b,100));
      auto reply=action(b,16,value);
      assert(!reply.err && reply.v0==61 && !readable(b));
      auto field=[&](size_t offset) {
        uint32_t v; memcpy(&v,gp<void>(name+offset),sizeof v); return v;
      };
      assert(field(5)==0x23 && field(44)==1 && field(53)==1 && field(57)==1);
      assert(!action(b,2,value).err);
      uint32_t index=1;
      memcpy(gp<void>(value),&index,4);
      assert(!call(B_necp_client_action,{b,9,value,4,name,64}).err);
      assert(!memcmp(gp<void>(name),"lo0",4) && field(24)==1 && field(28)==1 && field(40)==0);
      puts("PASS NECP loopback CLAIM, bad output retry, readiness and lo0 details");
    }
    assert(net_duplicate_fd(a, maclink::PathMonitors::limit, F_DUPFD) == -1 && errno == EMFILE);
    assert(!make(a, value, 401).err && !locals->offers.active);
    assert(!action(a, 4, value).err && !readable(a));
    assert(!action(a, 17, value).err);
    memcpy(gp<void>(len), gp<void>(name + 16), 16);
    assert(action(b, 19, len).err == darwin::ENOENT_);
    assert(!action(b, 19, value).err && !readable(b));
    assert(!action(b, 19, value).err && action(b, 16, value).v0 == 0);
    assert(action(a, 3, value).err == darwin::ENOENT_);
    assert(action(b, 3, len).v0 == 22);
    assert(!action(b, 2, value).err && action(b, 19, value).err == darwin::ENOENT_);
    // The sender has read the old route. A changed path must survive
    // transfer to a descriptor that has already sampled the new one.
    assert(!make(a, value, 401).err && !action(a, 4, value).err);
    monitors.get(a)->path.internet = !monitors.get(a)->path.internet;
    assert(!action(b, 19, value).err);
    const bool changed = readable(b,100);
    fprintf(stderr, "CLAIM after path change readable %d\n", int(changed));
    assert(changed && action(b, 16, value).v0 && !readable(b));
    assert(!action(b, 2, value).err);
    assert(call(B_necp_client_action, {a, 19, value, 15}).err == darwin::EINVAL_);
    assert(action(a, 19, bad).err == darwin::EFAULT_);
    assert(!net_close_fd(b));

    // Offers made before fork survive the child's CLOFORK cleanup. A
    // plain dup instead leaves both processes with one shared mapping.
    proc::cred().euid = 0;
    const auto x = open_path();
    const int alias = net_duplicate_fd(x, 0, F_DUPFD);
    assert(alias >= 0 && !net_close_fd(x));
    const uint64_t inherited = value + 32, stale = value + 48, orphan = value + 64;
    assert(!make(alias, inherited, 402).err);
    auto cancelled = open_path();
    assert(!make(cancelled, stale, 402).err);
    assert(net_duplicate_fd(a, cancelled, -1) == int(cancelled));
    assert(!net_close_fd(cancelled) && locals->offers.active == 1);
    assert(make(a, bad, 402).err == darwin::EFAULT_ && locals->offers.active == 1);
    assert(!make(a, value, 402, true).err && !action(a, 17, value).err);
    memcpy(gp<void>(len), gp<void>(name + 16), 16);
    assert(readable(a,100) && locals->offers.active == 2 && locals->offers.nflows == 1);
    // Reading in the creator does not consume another process's first
    // result when it acquires the client through the detached offer.
    assert(action(a, 4, value).v0 == 61 && !readable(a));
    const pid_t receiver = fork_with_monitors(fork);
    assert(receiver >= 0);
    if (!receiver) {
      proc::guest = 402;
      proc::cred().euid = 501;
      assert(!monitors.get(a) && monitors.get(alias));
      const auto dest = open_path();
      assert(action(dest, 19, stale).err == darwin::ENOENT_);
      assert(!action(dest, 19, value).err);
      const bool initial = readable(dest,100);
      fprintf(stderr, "CLAIM after remote read readable %d\n", int(initial));
      assert(initial);
      assert(!action(dest, 19, value).err);
      const auto local = action(dest, 16, value);
      assert(!local.err && local.v0 == 61 && !readable(dest));
      uint32_t flags, index;
      memcpy(&flags, gp<void>(name + 5), 4);
      memcpy(&index, gp<void>(name + 44), 4);
      assert(flags == 0x23 && index == 1);
      assert(action(dest, 4, len).v0 == 61);
      assert(action(dest, 3, len).v0 == 22);
      uint64_t upid = 0;
      memcpy(&upid, gp<void>(name + 14), sizeof upid);
      assert(upid == 402);
      assert(!action(dest, 19, inherited).err);
      assert(action(alias, 3, inherited).err == darwin::ENOENT_);
      assert(!action(dest, 2, inherited).err && !action(dest, 2, value).err);
      assert(action(dest, 19, inherited).err == darwin::ENOENT_);
      assert(!net_close_fd(alias) && !net_close_fd(dest));
      _exit(0);
    }
    int status = 0;
    assert(waitpid(receiver, &status, 0) == receiver && WIFEXITED(status) && !WEXITSTATUS(status));
    net_poll_link();
    assert(!readable(a) && !readable(alias) && !locals->offers.active && !locals->offers.nflows);
    assert(action(a, 4, value).err == darwin::ENOENT_);
    assert(action(a, 3, len).err == darwin::ENOENT_);
    assert(action(a, 2, value).err == darwin::ENOENT_);
    assert(!net_close_fd(alias));
    // A full receiver must leave the offer and its unread state intact.
    const auto full = open_path();
    assert(!make(a, value, 402).err);
    proc::guest = 402;
    for (size_t i = 0; i < maclink::PathClients::max_clients; ++i)
      assert(!make(full, len, 402).err);
    assert(action(full, 19, value).err == darwin::ENOMEM_);
    assert(!action(full, 2, len).err);
    assert(locals->offers.active == 1 && readable(a,100));
    assert(!action(full, 19, value).err);
    assert(monitors.get(full)->count == maclink::PathClients::max_clients);
    assert(readable(full,100));
    assert(!readable(a));
    assert(!net_close_fd(full));
    proc::guest = 401;
    // An exit without a close has to retire the offer in the shared table.
    assert(!make(a, orphan, 402).err);
    net_process_exit(401);
    proc::guest = 402;
    assert(action(a, 19, orphan).err == darwin::ENOENT_);
    proc::guest = 401;
    const auto keys = base + 3072;
    for (size_t i = 0; i < maclink::PathOffers::limit; ++i)
      assert(!make(a, keys + 16*i, 402).err);
    assert(make(a, value, 402).err == darwin::ENOMEM_);
    assert(monitors.get(a)->count == maclink::PathOffers::limit);
    for (size_t i = 0; i < maclink::PathOffers::limit; ++i)
      assert(!action(a, 2, keys + 16*i).err);
    for (unsigned i = 0; i < 200; ++i) {
      assert(!make(a, value, 402).err && !action(a, 2, value).err);
    }
    assert(!make(a, value, 402).err && locals->offers.active == 1);
    net_exec();
    assert(!locals->offers.active && !monitors.get(a));
    proc::cred().euid = 501;
    puts("PASS NECP CLAIM across fork, aliases, timers, flows, exit, saturation and 200 reuses");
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
  assert(!munmap(shared, sizeof(LocalNames)));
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
  vm::g_heap_start=vm::g_heap_end=0;
  fs::remove_all(root);
  puts("Darwin Unix socket integration passed");
}
