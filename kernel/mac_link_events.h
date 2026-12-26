// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "mac_wifi.h"
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>

namespace idroid::mac_wifi {

// XNU sys/kern_event.h, net/net_kev.h and iDroid kernel/wifi.cpp.
// No synthetic address, signal strength, scan or association notifications.
struct Filter {
  uint32_t vendor, group, subclass;
  bool matches(unsigned g, unsigned s) const {
    return (!vendor || vendor == 1) && (!group || group == g) && (!subclass || subclass == s);
  }
};
struct Header { uint32_t size, vendor, group, subclass, id, code; };
struct LinkEvent { Header header; uint32_t family, number; char prefix[16]; };
struct PowerEvent { Header header; char name[16]; };
static_assert(sizeof(Filter) == 12 && sizeof(LinkEvent) == 48 && sizeof(PowerEvent) == 40);

// A switch to Ethernet/VPN does not establish a loss of Wi-Fi. Remember
// the previous station until a positive replacement or a confirmed power-off.
struct LinkState {
  unsigned active;
  int radio;

  static PowerEvent identity(unsigned unit) {
    PowerEvent p{{sizeof p, 1, 6, 1, 0, 1}, {}};
    snprintf(p.name, sizeof p.name, "%s%u", unit > 256 ? "wifi" : "wlan", (unit - 1) & 255);
    return p;
  }

  template<class Flags, class Emit>
  void update(const mac_hardware::Sample& s, Flags get_flags, Emit emit) {
    const unsigned selected = station(s);
    if (s.wifi < 0 || (!selected && s.wifi) || (active == selected && radio == s.wifi)) return;
    const unsigned id = selected ? selected : active;
    if (!id || id > 512) { radio = s.wifi; return; }
    auto p = identity(id);
    unsigned flags = 0;
    if (!get_flags(p.name, flags) || (flags & (IFF_LOOPBACK | IFF_POINTOPOINT))) {
      // The driver may remove the BSD adapter when switching off. Do not
      // notify a missing interface, or suppress its next genuine link-up.
      if (!s.wifi) { active = 0; radio = 0; }
      return;
    }
    constexpr unsigned running = IFF_UP | IFF_RUNNING;
    if (s.wifi && (flags & running) != running) return;
    if (radio >= 0 && radio != s.wifi) emit(p);
    auto link_event = [&](unsigned unit, bool up) {
      // configd uses net_event_data and joins if_name with if_unit itself.
      LinkEvent link{{sizeof link, 1, 1, 2, 0, up ? 13u : 12u}, 2, (unit - 1) & 255, {}};
      memcpy(link.prefix, unit > 256 ? "wifi" : "wlan", 4);
      emit(link);
    };
    if (selected != active) {
      // A new default alone does not prove that the previous adapter is down.
      if (selected && active && get_flags(identity(active).name, flags) &&
          !(flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) && (flags & running) != running)
        link_event(active, false);
      link_event(id, selected != 0);
    }
    active = selected;
    radio = s.wifi;
  }
};

// Process local, only for configd. All mutation is serialized by the
// existing network monitor gate, including close, dup2, fork and exec.
struct LinkEvents {
  struct Socket {
    int writer;
    ino_t inode;
    unsigned refs;
    bool configured;
    Filter filter;
    bool owns_writer() const {
      struct stat st{};
      return refs && !fstat(writer, &st) && S_ISSOCK(st.st_mode) && st.st_ino == inode;
    }
  } slots[4]{};
  static constexpr unsigned limit = 1024;
  uint8_t readers[limit]{};
  uint32_t serial{};
  LinkState last{};
  std::atomic<bool> live{};

  Socket* lookup(int fd) {
    return unsigned(fd) < sizeof readers && readers[fd] ? &slots[readers[fd]-1] : nullptr;
  }

  bool internal(int fd) const {
    if (fd >= 900)
      for (const auto& s : slots) if (s.writer == fd && s.owns_writer()) return true;
    return false;
  }

  int create() {
    for (auto& s : slots) {
      if (s.refs) continue;
      int pair[2];
      if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair)) return -1;
      const int writer = fcntl(pair[1], F_DUPFD_CLOEXEC, 900);
      close(pair[1]);
      struct stat st{};
      if (writer < 0 || unsigned(pair[0]) >= sizeof readers || fstat(writer, &st) ||
          shutdown(pair[0], SHUT_WR)) {
        if (writer >= 0) close(writer);
        close(pair[0]);
        return -1;
      }
      s = {writer, st.st_ino, 1, false, {}};
      readers[pair[0]] = uint8_t(&s - slots + 1);
      if (!live.load()) {
        const auto sample = mac_hardware::read();
        last = {sample.wifi == 1 ? station(sample) : 0, sample.wifi};
        live.store(true);
      }
      return pair[0];
    }
    return -1;
  }

  void replace(int to, int from = -1) {
    if (to == from || unsigned(to) >= sizeof readers) return;
    auto* next = lookup(from);
    if (next) ++next->refs;
    if (auto* old = lookup(to)) {
      if (old->refs == 1 && old->owns_writer()) close(old->writer);
      --old->refs;
    }
    readers[to] = next ? readers[from] : 0;
    for (auto& s : slots) if (s.refs) return;
    live.store(false);
  }

  // The existing macpipe endpoint tracker handles F_SETFD and applies
  // close-on-exec only after checking the guest reader's current inode.
  void reset() {
    if (!live.load()) return;
    for (auto& s : slots) {
      if (s.owns_writer()) close(s.writer);
      s = {};
    }
    memset(readers, 0, sizeof readers);
    live.store(false);
  }

  template<class Flags>
  void poll(const mac_hardware::Sample& sample, Flags flags) {
    last.update(sample, flags, [&](auto& event) {
      event.header.id = ++serial;
      for (auto& s : slots)
        if (s.configured && s.filter.matches(event.header.group, event.header.subclass) && s.owns_writer())
          (void)send(s.writer, &event, sizeof event, MSG_DONTWAIT | MSG_NOSIGNAL);
    });
  }
};
} // namespace idroid::mac_wifi
