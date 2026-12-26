// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "mac_host_devices.h"
#include <cerrno>
#include <cstring>
#include <net/if.h>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/socket.h>

namespace idroid::mac_wifi {
// iDroid kernel/wifi.cpp, Darwin arm64 apple80211req. The host remains
// responsible for association, credentials, power, scanning and roaming.
constexpr uint32_t get = 0xc02869c9u, set = 0x802869c8u;
struct Request {
  char name[16];
  int32_t type, value;
  uint32_t length;
  uint64_t data;
};
static_assert(sizeof(Request) == 40 && __builtin_offsetof(Request, data) == 32);

inline const char* daemon(const char* path) {
  if (!strcmp(path, "/usr/libexec/configd")) return "configd";
  if (!strcmp(path, "/usr/libexec/airportd")) return "airportd";
  return nullptr;
}

constexpr unsigned unit(std::string_view name) {
  unsigned id = name.starts_with("wlan") ? 1 : name.starts_with("wifi") ? 257 : 0;
  if (!id || name.size() <= 4 || name.size() > 7 || (name[4] == '0' && name.size() > 5)) return 0;
  unsigned n = 0;
  for (const char c : name.substr(4)) {
    if (c < '0' || c > '9') return 0;
    n = n * 10 + (c - '0');
  }
  return n > 255 ? 0 : id + n;
}

// NetworkKit supplies a station unit only for a single Wi-Fi default.
// VPNs, handovers and a second interface say nothing about association.
constexpr unsigned station(const mac_hardware::Sample& s) {
  return s.transport == 1 && s.wifi != 0 && s.wifi_unit <= 512 ? s.wifi_unit : 0;
}

constexpr bool running(unsigned flags) {
  return (flags & (IFF_UP | IFF_RUNNING | IFF_LOOPBACK | IFF_POINTOPOINT)) == (IFF_UP | IFF_RUNNING);
}

constexpr bool associated(const mac_hardware::Sample& s, unsigned adapter, unsigned flags) {
  return adapter && station(s) == adapter && running(flags);
}

enum : int32_t { ssid = 1, channel = 4, capabilities = 12, state = 13, op_mode = 15,
                 rssi = 16, power = 19, associate_result = 21,
                 driver_version = 43, link_changed_data = 80, virtual_if_role = 96, current_network = 103 };
constexpr bool scalar(int32_t type) {
  return type == state || type == op_mode || type == associate_result || type == virtual_if_role;
}

constexpr bool writes_request(int32_t type) {
  return type == ssid || scalar(type); // SSID returns the actual byte count in req.length.
}

// Keep separate first results for association, radio and driver queries.
// In particular, an unsupported DRIVER_VERSION (43) must not hide a later
// SSID (1), BSSID (9) or CURRENT_NETWORK (103) request. All other GETs
// share one slot. The remaining three slots are for BSD interface ioctls.
constexpr unsigned query_slot(int32_t type) {
  constexpr int32_t types[] = {
    ssid, 2, channel, 8, 9, 11, capabilities, state, 14, op_mode, rssi, 17, power, associate_result,
    27, 28, 39, driver_version, 44, 50, 51, 57, link_changed_data, virtual_if_role, 97, current_network, 106, 207,
  };
  constexpr unsigned count = sizeof types / sizeof *types;
  static_assert(count + 1 + 3 <= 32);
  for (unsigned i = 0; i < count; ++i) if (type == types[i]) return i;
  return count;
}

struct Channel {
  uint32_t version, channel_version, number, flags;
};
static_assert(sizeof(Channel) == 16);

// Only the reported primary frequency establishes the channel and band.
// Never infer width, DFS, transmission permissions or other capabilities.
constexpr Channel primary_channel(unsigned mhz) {
  if (mhz == 2484) return {1, 1, 14, 0x08};
  if (mhz >= 2412 && mhz <= 2472 && (mhz - 2407) % 5 == 0)
    return {1, 1, (mhz - 2407) / 5, 0x08};
  if (mhz >= 5180 && mhz <= 5885 && mhz % 5 == 0) {
    const unsigned n = (mhz - 5000) / 5;
    if (((n <= 64 || (n >= 100 && n <= 144)) && n % 4 == 0) ||
        (n >= 149 && n % 4 == 1)) return {1, 1, n, 0x10};
  }
  if (mhz == 5935) return {1, 1, 2, 0x2000};
  if (mhz >= 5955 && mhz <= 7115 && (mhz - 5955) % 20 == 0)
    return {1, 1, (mhz - 5950) / 5, 0x2000};
  return {};
}

// iDroid's LINK_CHANGED_EVENT_DATA (80) and the LINK_CHANGED notification
// share the 32-byte payload used by airportd. Leave SNR, noise and reasons
// unset. The host measures only the primary radio's RSSI.
struct LinkChangedData {
  uint32_t down;
  int32_t rssi;
  uint32_t reserved[2], involuntary, reason, subreason, tail;
};
static_assert(sizeof(LinkChangedData) == 32 && __builtin_offsetof(LinkChangedData, rssi) == 4 &&
              __builtin_offsetof(LinkChangedData, involuntary) == 16);

// Check the live interface too. A cached report may race with a handover.
inline int interface_flags(int fd, const char* name, unsigned& flags) {
  int domain = 0;
  socklen_t size = sizeof domain;
  if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &size)) return errno;
  if (domain != AF_INET && domain != AF_INET6) return ENOTSUP;
  ifreq native{};
  const size_t len = strnlen(name, sizeof native.ifr_name);
  if (!len || len == sizeof native.ifr_name) return EINVAL;
  memcpy(native.ifr_name, name, len + 1);
  if (ioctl(fd, SIOCGIFFLAGS, &native)) return errno;
  flags = static_cast<unsigned short>(native.ifr_flags);
  return 0;
}

template<class Flags, class Copy>
int query(Request& req, mac_hardware::Sample sample, Flags flags_for, Copy copy, const char* path = nullptr) {
  const size_t len = strnlen(req.name, sizeof req.name);
  const auto current = unit({req.name, len});
  // CURRENT_NETWORK requires a full scan record. macOS always publishes
  // its beacon interval (+24), capabilities (+26) and BSSID (+28). Zero
  // denotes actual values, not omitted fields. Expose only separate GETs.
  const bool details = req.type == ssid || req.type == channel || req.type == rssi ||
                       req.type == link_changed_data;
  if (details && (!path || strcmp(path, "/usr/libexec/airportd"))) return ENOTSUP;
  if (!current || (!details && req.type != capabilities && req.type != power &&
                   req.type != driver_version && !scalar(req.type))) return ENOTSUP;
  unsigned flags = 0;
  if (int error = flags_for(req.name, flags)) return error;
  if (flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) return ENOTSUP;
  if (req.type == driver_version) {
    // macOS reads a UTF-8 C string from a 384-byte buffer. Identify the
    // guest-facing driver only. HARDWARE_VERSION (44) remains unsupported.
    constexpr char driver[] = "HSM Apple80211 Bridge";
    if (req.length < sizeof driver) return EINVAL;
    return copy(req.data, driver, sizeof driver) ? 0 : EFAULT;
  }
  if (req.type == capabilities) {
    // Apple80211BindToInterfaceWithIOCTL first requests the raw capability
    // mask (23 bytes on macOS). The read-only bridge supports none of the
    // optional radio operations. Negotiation does not imply association.
    constexpr uint8_t bits[32]{};
    if (!req.length || req.length > sizeof bits) return EINVAL;
    return copy(req.data, bits, req.length) ? 0 : EFAULT;
  }
  if (req.type == power) { // POWER, one radio, no fabricated capability bits
    if (sample.wifi < 0) return ENOTSUP;
    const uint32_t power[6] = {1, 1, uint32_t(sample.wifi), 0, 0, 0};
    if (req.length < sizeof power) return EINVAL;
    return copy(req.data, power, sizeof power) ? 0 : EFAULT;
  }
  const bool linked = associated(sample, current, flags);
  if (details) {
    if (sample.wifi != 1 || !linked) return ENOTSUP;
    const auto info = mac_hardware::read_wifi(current);
    if (req.type == ssid) {
      if (!info.length) return ENOTSUP;
      if (req.length < info.length) return EINVAL;
      if (!copy(req.data, info.ssid, info.length)) return EFAULT;
      req.length = info.length;
      return 0;
    }
    if (req.type == channel) {
      const auto result = primary_channel(info.frequency);
      if (!result.number) return ENOTSUP;
      if (req.length < sizeof result) return EINVAL;
      return copy(req.data, &result, sizeof result) ? 0 : EFAULT;
    }
    if (!info.rssi) return ENOTSUP;
    if (req.type == link_changed_data) {
      LinkChangedData data{};
      data.rssi = info.rssi;
      if (req.length < sizeof data) return EINVAL;
      return copy(req.data, &data, sizeof data) ? 0 : EFAULT;
    }
    // macOS Apple80211 reads the sole radio's dBm sample at byte 12.
    // There is no host measurement for any extension channel.
    const int32_t signal[13] = {1, 1, 0, info.rssi, 0, 0, 0, info.rssi};
    if (req.length < sizeof signal) return EINVAL;
    return copy(req.data, signal, sizeof signal) ? 0 : EFAULT;
  }
  if (req.type == op_mode || req.type == associate_result || req.type == virtual_if_role) {
    // No guest join attempt took place. Only an actively powered, confirmed
    // station can answer these scalar GETs. Never guess a failure code.
    if (sample.wifi != 1 || !linked) return ENOTSUP;
    req.value = req.type == virtual_if_role ? 0 : 1; // primary infrastructure, STA or ASSOC_SUCCESS
    return 0;
  }
  if (sample.wifi != 0 && !linked) return ENOTSUP;
  req.value = sample.wifi == 0 ? 0 : 4;
  if (!req.data && !req.length) return 0;
  const int32_t state[2] = {1, req.value};
  if (req.length < sizeof state) return EINVAL;
  return copy(req.data, state, sizeof state) ? 0 : EFAULT;
}
}  // namespace idroid::mac_wifi
