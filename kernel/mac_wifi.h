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

enum : int32_t { state = 13, op_mode = 15, power = 19, associate_result = 21 };
constexpr bool scalar(int32_t type) {
  return type == state || type == op_mode || type == associate_result;
}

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
int query(Request& req, mac_hardware::Sample sample, Flags flags_for, Copy copy) {
  const size_t len = strnlen(req.name, sizeof req.name);
  const auto current = unit({req.name, len});
  if (!current || (req.type != power && !scalar(req.type))) return ENOTSUP;
  unsigned flags = 0;
  if (int error = flags_for(req.name, flags)) return error;
  if (flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) return ENOTSUP;
  if (req.type == power) { // POWER, one radio, no fabricated capability bits
    if (sample.wifi < 0) return ENOTSUP;
    const uint32_t power[6] = {1, 1, uint32_t(sample.wifi), 0, 0, 0};
    if (req.length < sizeof power) return EINVAL;
    return copy(req.data, power, sizeof power) ? 0 : EFAULT;
  }
  const bool associated = station(sample) == current &&
                          (flags & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING);
  if (req.type == op_mode || req.type == associate_result) {
    // No guest join attempt took place. Only an actively powered, confirmed
    // station can answer these scalar GETs. Never guess a failure code.
    if (sample.wifi != 1 || !associated) return ENOTSUP;
    req.value = 1; // APPLE80211_M_STA or APPLE80211_ASSOC_SUCCESS
    return 0;
  }
  if (sample.wifi != 0 && !associated) return ENOTSUP;
  req.value = sample.wifi == 0 ? 0 : 4;
  if (!req.data && !req.length) return 0;
  const int32_t state[2] = {1, req.value};
  if (req.length < sizeof state) return EINVAL;
  return copy(req.data, state, sizeof state) ? 0 : EFAULT;
}
}  // namespace idroid::mac_wifi
