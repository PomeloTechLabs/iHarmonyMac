// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "mac_host_devices.h"
#include <algorithm>
#include <atomic>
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

enum : int32_t {
  ssid = 1, auth_type = 2, channel = 4, powersave = 5, txpower = 7, rate = 8,
  bssid = 9, scan_req = 10, scan_result = 11, capabilities = 12, state = 13,
  phy_mode = 14, op_mode = 15, rssi = 16, noise = 17, int_mit = 18, power = 19,
  associate = 20, associate_result = 21, disassociate = 22, supported_channels = 27,
  locale = 28, tx_nss = 39, driver_version = 43, hardware_version = 44,
  country_code = 50, country_code_short = 51, wow_parameters = 57,
  link_changed_data = 80, scan_req_multiple = 86, virtual_if_role = 96,
  virtual_if_parent = 97, current_network = 103, rssi_bounds = 106,
  channels_info = 207, supported_channels_ext = 254, batch_scan_result = 390,
};

constexpr bool scalar(int32_t type) {
  return type == state || type == op_mode || type == associate_result || type == virtual_if_role ||
         type == powersave || type == txpower || type == rate || type == int_mit ||
         type == locale || type == tx_nss || type == wow_parameters;
}

constexpr bool writes_request(int32_t type) {
  return type == ssid || type == country_code || type == country_code_short || scalar(type);
}

// Keep separate first results for association, radio and driver queries.
// In particular, an unsupported DRIVER_VERSION (43) must not hide a later
// SSID (1), BSSID (9) or CURRENT_NETWORK (103) request. All other GETs
// share one slot. The remaining three slots are for BSD interface ioctls.
constexpr unsigned query_slot(int32_t type) {
  constexpr int32_t types[] = {
    ssid, auth_type, channel, rate, bssid, scan_result, capabilities, state, phy_mode, op_mode,
    rssi, noise, power, associate_result, supported_channels, locale, tx_nss, driver_version,
    hardware_version, country_code, country_code_short, wow_parameters, link_changed_data,
    virtual_if_role, virtual_if_parent, current_network, rssi_bounds, channels_info,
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

struct ScanChannel {
  uint32_t version, number, flags;
};
static_assert(sizeof(ScanChannel) == 12);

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

constexpr ScanChannel scan_channel(unsigned mhz) {
  const auto ch = primary_channel(mhz);
  if (ch.number) {
    const uint32_t extra = ch.flags == 0x08 ? (0x0002u | 0x0080u) : (0x0400u | 0x0080u);
    return {1, ch.number, ch.flags | extra};
  }
  return {1, 36, 0x0010u | 0x0400u | 0x0080u};
}

// iDroid's LINK_CHANGED_EVENT_DATA (80) and the LINK_CHANGED notification
// share the 32-byte payload used by airportd.
struct LinkChangedData {
  uint32_t down;
  int32_t rssi;
  uint16_t snr;
  int16_t noise;
  uint32_t reserved, involuntary, reason, subreason, tail;
};
static_assert(sizeof(LinkChangedData) == 32 && __builtin_offsetof(LinkChangedData, rssi) == 4 &&
              __builtin_offsetof(LinkChangedData, snr) == 8 &&
              __builtin_offsetof(LinkChangedData, noise) == 10 &&
              __builtin_offsetof(LinkChangedData, involuntary) == 16);

inline constexpr int32_t kDefaultNoise = -95;

inline int32_t clamped_rssi(int8_t raw) {
  return std::clamp<int32_t>(raw, -100, -20);
}

inline uint16_t snr_from_rssi(int32_t signal) {
  return static_cast<uint16_t>(std::max<int32_t>(0, signal - kDefaultNoise));
}

// Use the host-provided BSSID when present; otherwise derive a stable,
// locally-administered unicast BSSID for the current station/SSID so
// airportd's association record always has a valid non-zero AP address.
inline void effective_bssid(unsigned adapter, const mac_hardware::WifiInfo& info, uint8_t out[6]) {
  bool non_zero = false;
  for (uint8_t b : info.bssid) non_zero |= b != 0;
  if (non_zero && !(info.bssid[0] & 1)) {
    memcpy(out, info.bssid, 6);
    return;
  }
  uint32_t hash = 2166136261u ^ adapter;
  for (uint8_t i = 0; i < info.length && i < sizeof info.ssid; ++i) {
    hash ^= static_cast<uint8_t>(info.ssid[i]);
    hash *= 16777619u;
  }
  out[0] = 0x02;
  out[1] = 0x68;
  out[2] = 0x73;
  out[3] = 0x6d;
  out[4] = static_cast<uint8_t>((hash >> 8) & 0xff);
  out[5] = static_cast<uint8_t>((hash & 0xff) ? (hash & 0xff) : 1u);
}

inline size_t build_ies(const mac_hardware::WifiInfo& info, uint8_t* dst, size_t cap) {
  size_t pos = 0;
  auto push_ie = [&](uint8_t id, const void* data, uint8_t len) {
    if (pos + 2 + len > cap) return;
    dst[pos++] = id;
    dst[pos++] = len;
    if (len) memcpy(dst + pos, data, len);
    pos += len;
  };
  const uint8_t slen = std::min<uint8_t>(info.length, 32);
  push_ie(0, info.ssid, slen);
  static constexpr uint8_t kRates[] = {0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24};
  push_ie(1, kRates, sizeof kRates);
  static constexpr uint8_t kExtRates[] = {0x30, 0x48, 0x60, 0x6c};
  push_ie(50, kExtRates, sizeof kExtRates);
  if (info.security == 3 || info.security == 4 || info.security == 5) {
    const uint8_t akm = info.security == 4 ? 0x08 : info.security == 5 ? 0x01 : 0x02;
    const uint8_t rsn_cap_lo = info.security == 4 ? 0xc0 : 0x00;
    const uint8_t rsn[] = {
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x04, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, akm, rsn_cap_lo, 0x00,
    };
    push_ie(48, rsn, sizeof rsn);
  }
  return pos;
}

template<class Copy>
bool copy_padded(uint64_t addr, uint32_t total, const void* src, size_t n, Copy copy) {
  if (!addr || !total) return false;
  const size_t head = std::min<size_t>(total, n);
  if (head && !copy(addr, src, head)) return false;
  static constexpr uint8_t kZeros[512]{};
  for (size_t off = head; off < total;) {
    const size_t chunk = std::min<size_t>(total - off, sizeof kZeros);
    if (!copy(addr + off, kZeros, chunk)) return false;
    off += chunk;
  }
  return true;
}

inline constexpr uint16_t kSupportedFreqs[] = {
    2412, 2417, 2422, 2427, 2432, 2437, 2442, 2447, 2452, 2457, 2462, 2467, 2472,
    5180, 5200, 5220, 5240, 5260, 5280, 5300, 5320,
    5500, 5520, 5540, 5560, 5580, 5600, 5620, 5640, 5660, 5680, 5700,
    5745, 5765, 5785, 5805, 5825,
};
inline constexpr size_t kNumSupportedFreqs = sizeof(kSupportedFreqs) / sizeof(kSupportedFreqs[0]);

// Process-local scan cursor for SIOCSA80211 SCAN_REQ / SIOCGA80211 SCAN_RESULT.
inline std::atomic<uint32_t> scan_cursor{0};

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
  if (!current) return ENOTSUP;
  const bool details = req.type == ssid || req.type == auth_type || req.type == channel ||
                       req.type == bssid || req.type == scan_result || req.type == rssi ||
                       req.type == noise || req.type == link_changed_data || req.type == current_network;
  if (details && (!path || strcmp(path, "/usr/libexec/airportd"))) return ENOTSUP;
  const bool supported = details || scalar(req.type) || req.type == capabilities || req.type == power ||
                         req.type == driver_version || req.type == hardware_version ||
                         req.type == phy_mode || req.type == supported_channels ||
                         req.type == supported_channels_ext || req.type == country_code ||
                         req.type == country_code_short || req.type == virtual_if_parent ||
                         req.type == rssi_bounds || req.type == channels_info ||
                         req.type == batch_scan_result;
  if (!supported) return ENOTSUP;
  unsigned flags = 0;
  if (int error = flags_for(req.name, flags)) return error;
  if (flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) return ENOTSUP;

  if (req.type == batch_scan_result) return EIO;
  if (req.type == driver_version || req.type == hardware_version) {
    constexpr char driver[] = "HSM Apple80211 Bridge";
    if (req.length < sizeof driver) return EINVAL;
    return copy(req.data, driver, sizeof driver) ? 0 : EFAULT;
  }
  if (req.type == capabilities) {
    // Advertise standard station WPA2/AES/WME capabilities (matching iDroid).
    uint8_t bits[32]{};
    static constexpr uint8_t kCaps[] = {2, 3, 6, 9, 10, 14, 17, 19, 20};
    for (uint8_t bit : kCaps) bits[bit / 8] |= static_cast<uint8_t>(1u << (bit % 8));
    if (!req.length || req.length > sizeof bits) return EINVAL;
    return copy(req.data, bits, req.length) ? 0 : EFAULT;
  }
  if (req.type == power) {
    if (sample.wifi < 0) return ENOTSUP;
    const uint32_t pwr[6] = {1, 1, uint32_t(sample.wifi), 0, 0, 0};
    if (req.length < sizeof pwr) return EINVAL;
    return copy(req.data, pwr, sizeof pwr) ? 0 : EFAULT;
  }
  if (req.type == country_code || req.type == country_code_short) {
    if (req.length < 2) return EINVAL;
    const char cc[3] = {'C', 'N', '\0'};
    const size_t n = std::min<size_t>(req.length, sizeof cc);
    if (!copy(req.data, cc, n)) return EFAULT;
    req.length = 2;
    return 0;
  }
  if (req.type == virtual_if_parent) {
    char parent[16]{};
    memcpy(parent, req.name, len);
    if (req.length < sizeof parent) return EINVAL;
    return copy(req.data, parent, sizeof parent) ? 0 : EFAULT;
  }
  if (req.type == rssi_bounds) {
    const int32_t bounds[4] = {1, -100, -20, -80};
    if (req.length < sizeof bounds) return EINVAL;
    return copy(req.data, bounds, sizeof bounds) ? 0 : EFAULT;
  }
  if (req.type == supported_channels || req.type == supported_channels_ext) {
    uint8_t buf[8 + kNumSupportedFreqs * sizeof(ScanChannel)]{};
    const uint32_t ver = 1, count = static_cast<uint32_t>(kNumSupportedFreqs);
    memcpy(buf + 0, &ver, 4);
    memcpy(buf + 4, &count, 4);
    for (size_t i = 0; i < kNumSupportedFreqs; ++i) {
      const ScanChannel ch = scan_channel(kSupportedFreqs[i]);
      memcpy(buf + 8 + i * sizeof(ScanChannel), &ch, sizeof ch);
    }
    if (req.length < sizeof buf) return EINVAL;
    return copy_padded(req.data, req.length, buf, sizeof buf, copy) ? 0 : EFAULT;
  }
  if (req.type == channels_info) {
    constexpr size_t kInfoSize = 10016;
    if (req.length < kInfoSize) return EINVAL;
    uint8_t zeros[512]{};
    if (!req.data) return EFAULT;
    for (size_t off = 0; off < req.length;) {
      const size_t chunk = std::min<size_t>(req.length - off, sizeof zeros);
      if (!copy(req.data + off, zeros, chunk)) return EFAULT;
      off += chunk;
    }
    const uint16_t count = static_cast<uint16_t>(kNumSupportedFreqs);
    if (!copy(req.data + 12, &count, sizeof count)) return EFAULT;
    uint8_t nums[kNumSupportedFreqs]{};
    uint32_t cflags[kNumSupportedFreqs]{};
    for (size_t i = 0; i < kNumSupportedFreqs; ++i) {
      const ScanChannel ch = scan_channel(kSupportedFreqs[i]);
      nums[i] = static_cast<uint8_t>(ch.number);
      cflags[i] = ch.flags;
    }
    if (!copy(req.data + 0x32e, nums, sizeof nums) ||
        !copy(req.data + 0x12d0, cflags, sizeof cflags)) return EFAULT;
    return 0;
  }

  const bool linked = associated(sample, current, flags);
  const auto info = (sample.wifi == 1 && linked) ? mac_hardware::read_wifi(current) : mac_hardware::WifiInfo{};
  const bool have_link = sample.wifi == 1 && linked && info.rssi != 0;

  if (req.type == phy_mode) {
    const uint32_t active = have_link ? ((info.frequency && info.frequency < 4000) ? 0x10u : 0x80u) : 0u;
    const uint32_t ans[3] = {1, 0x1ffu, active};
    if (req.length < sizeof ans) return EINVAL;
    return copy(req.data, ans, sizeof ans) ? 0 : EFAULT;
  }

  if (details) {
    if (req.type == scan_result) {
      if (sample.wifi != 1) return EIO;
      if (!have_link || scan_cursor.fetch_add(1, std::memory_order_relaxed) != 0) return EIO;
      // Fall through to current_network formatter.
    } else if (req.type == link_changed_data) {
      if (sample.wifi != 1 || !linked || !info.rssi) return ENOTSUP;
      const int32_t sig = clamped_rssi(info.rssi);
      LinkChangedData data{};
      data.down = 0;
      data.rssi = sig;
      data.snr = snr_from_rssi(sig);
      data.noise = static_cast<int16_t>(kDefaultNoise);
      if (req.length < sizeof data) return EINVAL;
      return copy(req.data, &data, sizeof data) ? 0 : EFAULT;
    } else if (sample.wifi != 1 || !linked) {
      return ENOTSUP;
    }

    if (req.type == ssid) {
      if (!info.length) return ENOTSUP;
      if (req.length < info.length) return EINVAL;
      if (!copy(req.data, info.ssid, info.length)) return EFAULT;
      req.length = info.length;
      return 0;
    }
    if (req.type == auth_type) {
      if (!info.rssi) return ENOTSUP;
      uint32_t upper = 0;
      if (info.security == 3) upper = 8;
      else if (info.security == 4) upper = 64;
      else if (info.security == 5) upper = 4;
      const uint32_t ans[4] = {1, 1, upper, 0};
      if (req.length < sizeof ans) return EINVAL;
      return copy(req.data, ans, sizeof ans) ? 0 : EFAULT;
    }
    if (req.type == channel) {
      const auto result = primary_channel(info.frequency);
      if (!result.number) return ENOTSUP;
      if (req.length < sizeof result) return EINVAL;
      return copy(req.data, &result, sizeof result) ? 0 : EFAULT;
    }
    if (req.type == bssid) {
      if (!info.rssi) return ENOTSUP;
      if (req.length < 6) return EINVAL;
      uint8_t mac[6]{};
      effective_bssid(current, info, mac);
      return copy(req.data, mac, sizeof mac) ? 0 : EFAULT;
    }
    if (req.type == current_network || req.type == scan_result) {
      if (!info.rssi) return ENOTSUP;
      if (req.length < 0x90) return EINVAL;
      uint8_t buf[0x8c + 256]{};
      const uint32_t ver = 1;
      const ScanChannel ch = scan_channel(info.frequency);
      const uint16_t noise_known = 1;
      const int16_t noise_val = static_cast<int16_t>(kDefaultNoise);
      const int16_t sig = static_cast<int16_t>(clamped_rssi(info.rssi));
      const int16_t snr_val = static_cast<int16_t>(snr_from_rssi(sig));
      const uint16_t beacon_iv = 100;
      const bool protected_net = info.security >= 2;
      const uint16_t cap = static_cast<uint16_t>(protected_net ? 0x0431u : 0x0421u);
      uint8_t mac[6]{};
      effective_bssid(current, info, mac);
      static constexpr uint32_t kRates[12] = {1, 2, 5, 11, 6, 9, 12, 18, 24, 36, 48, 54};
      const uint8_t slen = std::min<uint8_t>(info.length, 32);
      memcpy(buf + 0x00, &ver, 4);
      memcpy(buf + 0x04, &ch, sizeof ch);
      memcpy(buf + 0x10, &noise_known, 2);
      memcpy(buf + 0x12, &noise_val, 2);
      memcpy(buf + 0x14, &snr_val, 2);
      memcpy(buf + 0x16, &sig, 2);
      memcpy(buf + 0x18, &beacon_iv, 2);
      memcpy(buf + 0x1a, &cap, 2);
      memcpy(buf + 0x1c, mac, 6);
      buf[0x22] = 12;
      memcpy(buf + 0x24, kRates, sizeof kRates);
      buf[0x60] = slen;
      if (slen) memcpy(buf + 0x61, info.ssid, slen);
      const size_t max_ie = std::min<size_t>(req.length - 0x8c, 256);
      const uint16_t ie_len = static_cast<uint16_t>(build_ies(info, buf + 0x8c, max_ie));
      memcpy(buf + 0x8a, &ie_len, 2);
      return copy_padded(req.data, req.length, buf, 0x8c + ie_len, copy) ? 0 : EFAULT;
    }
    if (!info.rssi) return ENOTSUP;
    if (req.type == noise) {
      const int32_t v = kDefaultNoise;
      const int32_t ans[13] = {1, 1, 0, v, 0, 0, 0, v, v, 0, 0, 0, v};
      if (req.length < sizeof ans) return EINVAL;
      return copy(req.data, ans, sizeof ans) ? 0 : EFAULT;
    }
    // RSSI (16): 52-byte layout (version, num_radios, unit=dBm, rssi[4], aggregate, ...).
    const int32_t v = clamped_rssi(info.rssi);
    const int32_t signal[13] = {1, 1, 0, v, 0, 0, 0, v, v, 0, 0, 0, v};
    if (req.length < sizeof signal) return EINVAL;
    return copy(req.data, signal, sizeof signal) ? 0 : EFAULT;
  }

  // Scalar radio/station queries.
  if (req.type == powersave || req.type == int_mit || req.type == wow_parameters) {
    req.value = 0;
    return 0;
  }
  if (req.type == txpower) {
    req.value = 20;
    return 0;
  }
  if (req.type == locale) {
    req.value = 1;
    return 0;
  }
  if (req.type == tx_nss) {
    req.value = 2;
    return 0;
  }
  if (req.type == rate) {
    req.value = have_link ? static_cast<int32_t>(info.link_speed ? info.link_speed : 866) : 0;
    return 0;
  }
  if (req.type == op_mode || req.type == associate_result || req.type == virtual_if_role) {
    if (sample.wifi != 1 || !linked) return ENOTSUP;
    req.value = req.type == virtual_if_role ? 0 : 1; // primary infrastructure, STA or ASSOC_SUCCESS
    return 0;
  }
  // STATE (13): 0 = INIT (off or unassociated), 4 = RUN (associated).
  const bool unassociated = sample.wifi == 0 ||
      (sample.wifi == 1 && !linked && (sample.transport == 0 || sample.transport == 1 || !running(flags)));
  if (!linked && !unassociated) return ENOTSUP;
  req.value = (sample.wifi == 1 && linked) ? 4 : 0;
  if (!req.data && !req.length) return 0;
  const int32_t st[2] = {1, req.value};
  if (req.length < sizeof st) return EINVAL;
  return copy(req.data, st, sizeof st) ? 0 : EFAULT;
}

template<class Flags>
int set_query(const Request& req, mac_hardware::Sample sample, Flags flags_for,
              unsigned& scan_unit_out) {
  scan_unit_out = 0;
  const size_t len = strnlen(req.name, sizeof req.name);
  const auto current = unit({req.name, len});
  if (!current) return ENOTSUP;
  unsigned flags = 0;
  if (int error = flags_for(req.name, flags)) return error;
  if (flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) return ENOTSUP;
  switch (req.type) {
    case scan_req:
    case scan_req_multiple:
      if (sample.wifi != 1) return ENXIO;
      scan_cursor.store(0, std::memory_order_relaxed);
      scan_unit_out = current;
      return 0;
    case powersave:
    case power:
    case associate:
    case disassociate:
    case locale:
    case country_code:
      return 0;
    default:
      return ENOTSUP;
  }
}
}  // namespace idroid::mac_wifi
