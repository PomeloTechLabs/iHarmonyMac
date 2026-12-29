// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "mac_wifi.h"
#include <cstdio>
#include <fcntl.h>
#include <sys/stat.h>

namespace idroid::mac_wifi {

// XNU sys/kern_event.h, net/net_kev.h and iDroid kernel/wifi.cpp.
struct Filter {
  uint32_t vendor, group, subclass;
  bool matches(unsigned g, unsigned s) const {
    return (!vendor || vendor == 1) && (!group || group == g) && (!subclass || subclass == s);
  }
};
struct Header { uint32_t size, vendor, group, subclass, id, code; };
struct LinkEvent { Header header; uint32_t family, number; char prefix[16]; };
struct PowerEvent { Header header; char name[16]; };
// airportd accepts LINK_CHANGED only with this exact 32-byte payload.
struct WirelessEvent {
  PowerEvent interface;
  LinkChangedData data;
};
// ASSOC_DONE (event 9): 0x21c-byte payload after 16-byte interface name;
// result at +0x214, given flag at +0x218.
struct AssocDoneEvent {
  PowerEvent interface;
  uint8_t data[0x21c];
};
static_assert(sizeof(Filter) == 12 && sizeof(LinkEvent) == 48 && sizeof(PowerEvent) == 40);
static_assert(sizeof(WirelessEvent) == 72 && __builtin_offsetof(WirelessEvent, data) == 40);
static_assert(sizeof(AssocDoneEvent) == 40 + 0x21c);

// IO80211 RSSI_CHANGED (39), tiann/iDroid 82cf855e.
struct SignalEvent {
  PowerEvent interface;
  uint8_t has_rssi, pad0[3];
  int32_t rssi;
  uint8_t has_core_rssi;
  int8_t core_rssi[2];
  uint8_t has_snr;
  int16_t snr;
  uint8_t has_noise;
  uint8_t pad1;
  int16_t noise;
  uint8_t pad2[0x90 - 0x12];
  uint32_t tx_rate;
  uint32_t tx_fallback_rate;
  uint32_t rx_rate;
  uint8_t pad3[0x250 - 0x9c];
};
static_assert(sizeof(SignalEvent) == 632 && __builtin_offsetof(SignalEvent, rssi) == 44 &&
              __builtin_offsetof(SignalEvent, snr) == 40 + 0x0c &&
              __builtin_offsetof(SignalEvent, noise) == 40 + 0x10 &&
              __builtin_offsetof(SignalEvent, tx_rate) == 40 + 0x90);

enum : uint32_t {
  kEvtPowerChanged = 1,
  kEvtSsidChanged = 2,
  kEvtBssidChanged = 3,
  kEvtLinkChanged = 4,
  kEvtAssocDone = 9,
  kEvtScanDone = 10,
  kEvtRssiChanged = 39,
};

// A switch to Ethernet/VPN does not establish a loss of Wi-Fi. Remember
// the previous station until a positive replacement, a confirmed disconnect
// (transport == 0), or a confirmed power-off.
struct LinkState {
  unsigned active;
  int radio;
  unsigned adapter;

  static PowerEvent identity(unsigned unit, uint32_t code = kEvtPowerChanged) {
    PowerEvent p{{sizeof p, 1, 6, 1, 0, code}, {}};
    snprintf(p.name, sizeof p.name, "%s%u", unit > 256 ? "wifi" : "wlan", (unit - 1) & 255);
    return p;
  }

  struct Carrier { unsigned down{}, up{}; bool removed{}; };
  template<class Flags, class Emit>
  Carrier update(const mac_hardware::Sample& s, Flags get_flags, Emit emit) {
    Carrier verified{};
    const unsigned selected = station(s);
    if (!selected && !active && (s.wifi != 0 || radio == 0)) return {};
    const unsigned id = selected ? selected : adapter;
    if (!id || id > 512) { radio = s.wifi; return {}; }
    auto p = identity(id);
    unsigned flags = 0;
    if (!get_flags(p.name, flags) || (flags & (IFF_LOOPBACK | IFF_POINTOPOINT))) {
      // The driver may remove the BSD adapter when switching off. Do not
      // notify a missing interface, or suppress its next genuine link-up.
      if (!s.wifi) { verified.down = active; verified.removed = true; active = 0; radio = 0; }
      return verified;
    }
    // Preserve active Wi-Fi only while sample is unknown (wifi < 0) or another
    // active transport (e.g. VPN/Ethernet) is selected and carrier is RUNNING.
    // A confirmed disconnect (wifi == 1, transport == 0) drops active immediately.
    if (!selected && (s.wifi < 0 || (s.wifi != 0 && s.transport != 0)) && running(flags)) return {};
    const bool up = associated(s, id, flags);
    if (selected && !up && selected != active) return {};
    if (s.wifi >= 0 && radio >= 0 && radio != s.wifi) emit(p);
    if (!up && active) {
      verified.down = active;
    } else if (up && selected != active) {
      // A new default alone does not prove that the previous adapter is down.
      if (active && get_flags(identity(active).name, flags) &&
          !(flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) && !running(flags))
        verified.down = active;
    }
    active = up ? selected : 0;
    adapter = id;
    radio = s.wifi;
    // A late subscriber needs a fresh carrier check, even when DLIL
    // delivered the transition to another socket on a previous poll.
    if (up) verified.up = selected;
    return verified;
  }
};

// Process local to configd or airportd. All mutation is serialized by the
// existing network monitor gate, including close, dup2, fork and exec.
struct LinkEvents {
  struct Socket {
    int writer;
    ino_t inode;
    unsigned refs;
    bool configured;
    Filter filter;
    bool wireless{};
    unsigned reported{}, pending_down{};
    uint64_t generation{}, signal_generation{};
    unsigned network_unit{}, network_down{};
    void subscribe(Filter next, bool airport) {
      if (!next.matches(1, 2)) network_unit = network_down = 0;
      wireless = airport && next.matches(6, 1);
      if (!wireless) {
        reported = pending_down = 0;
        generation = signal_generation = 0;
      }
      filter = next;
      configured = true;
    }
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
        // A default selected before registration is not yet a verified
        // carrier. Reconcile it once after the first filter is installed.
        last = {0, sample.wifi, station(sample)};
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

  void reset() {
    if (!live.load()) return;
    for (auto& s : slots) {
      if (s.owns_writer()) close(s.writer);
      s = {};
    }
    memset(readers, 0, sizeof readers);
    live.store(false);
  }

  void emit_scan_done(unsigned unit) {
    if (!live.load() || !unit || unit > 512) return;
    auto ev = LinkState::identity(unit, kEvtScanDone);
    ev.header.id = ++serial;
    for (auto& s : slots) {
      if (s.refs && s.wireless && s.owns_writer())
        (void)send(s.writer, &ev, sizeof ev, MSG_DONTWAIT | MSG_NOSIGNAL);
    }
  }

  // configd and airportd can install a DLIL filter after a different socket
  // already observed the carrier. Acknowledge each socket only on delivery.
  // Retry an arrival only while both the default and the flags confirm it.
  void network_events(LinkState::Carrier carrier) {
    LinkEvent event{};
    unsigned prepared = 0;
    auto send_link = [&](Socket& s, unsigned unit, unsigned code) {
      if (prepared != unit || event.header.code != code) {
        // configd joins if_name with if_unit itself.
        event = {{sizeof event, 1, 1, 2, ++serial, code}, 2, (unit - 1) & 255, {}};
        memcpy(event.prefix, unit > 256 ? "wifi" : "wlan", 4);
        prepared = unit;
      }
      return send(s.writer, &event, sizeof event, MSG_DONTWAIT | MSG_NOSIGNAL) == sizeof event;
    };
    for (auto& s : slots) {
      if (!s.refs || !s.configured || !s.filter.matches(1, 2)) continue;
      if (carrier.down && carrier.down == s.network_unit) {
        if (carrier.removed) s.network_unit = s.network_down = 0;
        else s.network_down = carrier.down;
      }
      if (s.network_down && (s.network_down == carrier.up ||
          (s.owns_writer() && send_link(s, s.network_down, 12))))
        s.network_unit = s.network_down = 0;
    }
    if (!carrier.up) return;
    for (auto& s : slots) {
      if (s.configured && s.filter.matches(1, 2) && !s.network_down &&
          s.network_unit != carrier.up && s.owns_writer() && send_link(s, carrier.up, 13))
        s.network_unit = carrier.up;
    }
  }

  // All aliases share one subscription. Retry a full socket without replaying
  // to an existing subscriber that already received this transition.
  unsigned wireless_events(LinkState::Carrier carrier) {
    WirelessEvent event{};
    unsigned prepared = 0;
    unsigned delivered = 0;
    auto send_simple = [&](Socket& s, unsigned unit, uint32_t code) {
      auto p = LinkState::identity(unit, code);
      p.header.id = ++serial;
      (void)send(s.writer, &p, sizeof p, MSG_DONTWAIT | MSG_NOSIGNAL);
    };
    auto send_assoc = [&](Socket& s, unsigned unit) {
      AssocDoneEvent a{};
      a.interface = LinkState::identity(unit, kEvtAssocDone);
      a.interface.header.size = sizeof a;
      a.interface.header.id = ++serial;
      const int32_t result = 1;
      const uint32_t given = 1;
      memcpy(a.data + 0x214, &result, 4);
      memcpy(a.data + 0x218, &given, 4);
      (void)send(s.writer, &a, sizeof a, MSG_DONTWAIT | MSG_NOSIGNAL);
    };
    auto send_link = [&](Socket& s, unsigned unit, bool lost, int32_t signal) {
      if (!s.owns_writer()) return false;
      if (unit != prepared || event.data.down != unsigned(lost)) {
        event = {};
        event.interface = LinkState::identity(unit, kEvtLinkChanged);
        event.interface.header.size = sizeof event;
        event.interface.header.id = ++serial;
        event.data.down = lost;
        if (!lost) {
          const int32_t clamped = clamped_rssi(static_cast<int8_t>(signal));
          event.data.rssi = clamped;
          event.data.snr = snr_from_rssi(clamped);
          event.data.noise = static_cast<int16_t>(kDefaultNoise);
        }
        prepared = unit;
      }
      if (send(s.writer, &event, sizeof event, MSG_DONTWAIT | MSG_NOSIGNAL) != sizeof event)
        return false;
      // Deliver companion SSID/BSSID/ASSOC_DONE notifications alongside LINK_CHANGED
      // so airportd immediately refreshes its current network & AirPort dynamic store.
      send_simple(s, unit, kEvtSsidChanged);
      send_simple(s, unit, kEvtBssidChanged);
      if (!lost) send_assoc(s, unit);
      delivered |= lost ? 2u : 1u;
      return true;
    };
    // Finish departures before assigning the arrival ID. A reused socket
    // slot may precede the older subscriber that observed the former link.
    bool subscribed = false;
    for (auto& s : slots) {
      if (!s.refs || !s.wireless) continue;
      subscribed = true;
      if (carrier.down && carrier.down == s.reported) s.pending_down = carrier.down;
      if (carrier.up == s.pending_down) s.pending_down = 0;
      if (s.pending_down && send_link(s, s.pending_down, true, 0))
        s.reported = s.pending_down = 0;
    }
    if (!subscribed || !carrier.up) return delivered;
    uint64_t generation, signal_epoch;
    const auto info = mac_hardware::read_wifi(carrier.up, &generation, &signal_epoch);
    const auto signal = info.rssi;
    if (!signal) return delivered;
    for (auto& s : slots) {
      if (s.refs && s.wireless && !s.pending_down &&
          (carrier.up != s.reported || generation != s.generation) &&
          send_link(s, carrier.up, false, signal)) {
        s.reported = carrier.up;
        s.generation = generation;
        s.signal_generation = 0;
      }
    }
    // One ID per observation. An RSSI change alone is not a reconnect.
    SignalEvent strength{};
    for (auto& s : slots) {
      if (!s.refs || !s.wireless || s.pending_down || s.reported != carrier.up ||
          s.generation != generation || s.signal_generation == signal_epoch || !s.owns_writer()) continue;
      if (!strength.has_rssi) {
        const int32_t clamped = clamped_rssi(signal);
        strength.interface = LinkState::identity(carrier.up, kEvtRssiChanged);
        auto& h = strength.interface.header;
        h.size = sizeof strength;
        h.id = ++serial;
        strength.has_rssi = 1;
        strength.rssi = clamped;
        strength.has_snr = 1;
        strength.snr = static_cast<int16_t>(snr_from_rssi(clamped));
        strength.has_noise = 1;
        strength.noise = static_cast<int16_t>(kDefaultNoise);
        strength.tx_rate = info.link_speed;
      }
      if (send(s.writer, &strength, sizeof strength, MSG_DONTWAIT | MSG_NOSIGNAL) == sizeof strength)
        s.signal_generation = signal_epoch;
    }
    return delivered;
  }

  template<class Flags>
  unsigned poll(const mac_hardware::Sample& sample, Flags flags) {
    bool subscribed = false;
    for (const auto& s : slots) if (s.refs && s.configured) subscribed = true;
    if (!subscribed) return 0;
    auto carrier = last.update(sample, flags, [&](PowerEvent& event) {
      event.header.id = ++serial;
      for (auto& s : slots)
        if (s.configured && s.filter.matches(event.header.group, event.header.subclass) && s.owns_writer())
          (void)send(s.writer, &event, sizeof event, MSG_DONTWAIT | MSG_NOSIGNAL);
    });
    network_events(carrier);
    if (sample.wifi != 1) carrier.up = 0;
    return wireless_events(carrier);
  }
};
} // namespace idroid::mac_wifi
