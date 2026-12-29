// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <new>
#include <cerrno>
#include <string_view>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

namespace idroid::mac_hardware {
// MacHostDevices.ets sends hot/cold only for a confirmed charge interruption.
// Keep other transient warnings distinct from an unavailable health reading.
enum class BatteryHealth : uint8_t { unknown, good, dead, hot, cold, warning };
constexpr BatteryHealth battery_health(uint32_t power) {
  return (power >> 3) <= unsigned(BatteryHealth::warning)
      ? BatteryHealth(power >> 3) : BatteryHealth::unknown;
}

// No network names, addresses, device IDs or credentials. -1 means unknown,
// not powered off. The audio category is the preferred media output.
struct Sample {
  int percent = -1;
  bool external = false;
  bool charging = false;
  bool full = false;
  int wifi = -1;
  int bluetooth = -1;
  int transport = 0;
  int audio = 0;
  unsigned wifi_unit = 0;  // 1..256 wlan0..255, 257..512 wifi0..255
  BatteryHealth health = BatteryHealth::unknown;
};

// Optional, current station only. The host controls synchronization. No
// terminator is required for a 32-byte name. Zero means unavailable.
struct WifiInfo {
  uint8_t length;
  char ssid[32];
  int8_t rssi;
  uint16_t frequency;
  uint16_t link_speed;
  uint8_t bssid[6];
  uint8_t security;
  uint8_t reserved[3];
};
static_assert(sizeof(WifiInfo) == 48);

using Word = std::atomic<uint64_t>;
static_assert(Word::is_always_lock_free && sizeof(Word) == 8);
inline Word* source = nullptr;
inline int input = -1;
inline uint32_t now() {
  timespec t{};
  return !clock_gettime(CLOCK_BOOTTIME, &t) ? static_cast<uint32_t>(t.tv_sec) : 0;
}

constexpr uint32_t battery_state(Sample s) {
  if (s.percent < 0 || s.percent > 100) return 0;
  const auto health = s.health <= BatteryHealth::warning ? unsigned(s.health) : 0;
  return uint32_t(s.percent + 1) | (uint32_t(s.external) << 7) |
         (uint32_t(s.external && s.charging && !s.full) << 8) |
         (uint32_t(s.full) << 9) | (health << 10);
}

// Old packets (bit 31 clear) retain all 32 bits of CLOCK_BOOTTIME. For a
// health reading use the upper three timestamp bits, leaving 17 years of
// uptime and the same single atomic snapshot. No interface bits move.
inline constexpr uint32_t health_marker = 1u << 31;
inline constexpr uint32_t stamp_mask = (1u << 29) - 1;
constexpr uint64_t encode(Sample s, uint32_t stamp) {
  const uint32_t battery = battery_state(s);
  const uint32_t health = battery >> 10;
  if (health) stamp = (stamp & stamp_mask) | (health << 29);
  const uint32_t wifi = s.wifi == 0 || s.wifi == 1 ? s.wifi + 1 : 0;
  const uint32_t bt = s.bluetooth >= 0 && s.bluetooth <= 3 ? s.bluetooth + 1 : 0;
  const uint32_t net = s.transport >= 1 && s.transport <= 6 ? s.transport : 0;
  const uint32_t sink = s.audio >= 1 && s.audio <= 7 ? s.audio : 0;
  const uint32_t unit = net == 1 && wifi != 1 && s.wifi_unit <= 512 ? s.wifi_unit : 0;
  return (uint64_t(stamp) << 32) | (health ? health_marker : 0) |
         (battery & 1023) | (wifi << 10) | (bt << 12) |
         (net << 15) | (sink << 18) | (unit << 21);
}

constexpr Sample decode(uint64_t word, uint32_t seconds) {
  const auto mask = word & health_marker ? stamp_mask : UINT32_MAX;
  const auto stamp = static_cast<uint32_t>(word >> 32) & mask;
  if (!stamp || ((seconds - stamp) & mask) > 30) return {};
  Sample s{int(word & 127) - 1, bool(word & 128), bool(word & 256), bool(word & 512),
           int((word >> 10) & 3) - 1, int((word >> 12) & 7) - 1,
           int((word >> 15) & 7), int((word >> 18) & 7), unsigned((word >> 21) & 1023)};
  if (word & health_marker) s.health = BatteryHealth(word >> 61);
  return encode(s, stamp) == word ? s : Sample{};
}

inline Sample read() {
  if (!source) return {};
  const uint64_t snapshot = source->load(std::memory_order_acquire);
  return decode(snapshot, now());
}

inline bool visible_ssid(const WifiInfo& info) {
  if (!info.length || info.length > sizeof info.ssid) return false;
  std::string_view name(info.ssid, info.length);
  if (name.find('\0') != name.npos || name.find_first_not_of("* ") == name.npos) return false;
  for (const char* hidden : {"<unknown ssid>", "unknown ssid", "<unknown>", "<hidden>", "<redacted>", "<private>", "0x"})
    if (name.size() == strlen(hidden) && !strncasecmp(name.data(), hidden, name.size())) return false;
  return true;
}

inline WifiInfo wifi_fields(const Sample& s, const WifiInfo& info) {
  if (s.wifi != 1 || s.transport != 1 || !s.wifi_unit || s.wifi_unit > 512 ||
      info.length > sizeof info.ssid) return {};
  WifiInfo result{};
  if (visible_ssid(info)) {
    result.length = info.length;
    memcpy(result.ssid, info.ssid, info.length);
  }
  if (info.rssi < 0 && info.rssi >= -126) result.rssi = info.rssi;
  const auto f = info.frequency;
  if ((f >= 2400 && f <= 2500) || (f >= 4900 && f <= 7125)) result.frequency = f;
  if (info.link_speed <= 10000) result.link_speed = info.link_speed;
  if (info.security <= 5) result.security = info.security;
  if (!(info.bssid[0] & 1)) {
    bool non_zero = false;
    for (uint8_t b : info.bssid) non_zero |= b != 0;
    if (non_zero) memcpy(result.bssid, info.bssid, sizeof result.bssid);
  }
  return result;
}

// Single writer in the launcher. Atomics keep even overlapping reads
// race-free; a reader observing a handover returns no details. The original
// status word stays first and can still be read with a single load.
struct DevicePage {
  Word sample{}, revision{}, fields[6]{}, wifi_generation{}, signal_generation{};
  WifiInfo load_fields() const {
    uint64_t data[6];
    for (unsigned i = 0; i < 6; ++i) data[i] = fields[i].load();
    WifiInfo result{};
    memcpy(&result, data, sizeof result);
    return result;
  }
  void publish(uint64_t word, const WifiInfo& info, bool interrupted = false) {
    const auto stamp = now();
    const auto current = decode(word, stamp);
    const auto next = wifi_fields(current, info);
    // Compare against the one existing reading before replacing it. Only a
    // counter survives a change of name, visibility or sharing session.
    const auto previous = load_fields();
    const bool changed = next.rssi && (interrupted || !previous.rssi ||
        decode(sample.load(), stamp).wifi_unit != current.wifi_unit ||
        previous.length != next.length || memcmp(previous.ssid, next.ssid, next.length) ||
        memcmp(previous.bssid, next.bssid, sizeof next.bssid) ||
        previous.security != next.security);
    uint64_t data[6]{};
    memcpy(data, &next, sizeof next);
    revision.fetch_add(1);
    if (changed) wifi_generation.fetch_add(1);
    if (next.rssi && (changed || previous.rssi!=next.rssi)) signal_generation.fetch_add(1);
    sample.store(word);
    for (unsigned i = 0; i < 6; ++i) fields[i].store(data[i]);
    revision.fetch_add(1);
  }
};
inline DevicePage* devices = nullptr;

inline WifiInfo read_wifi(unsigned expected_unit = 0, uint64_t* generation = nullptr,
                          uint64_t* signal_generation = nullptr) {
  if (generation) *generation = 0;
  if (signal_generation) *signal_generation = 0;
  if (!source || !devices || source != &devices->sample) return {};
  const auto before = devices->revision.load();
  if (before & 1) return {};
  const auto word = source->load();
  const auto info = devices->load_fields();
  const auto epoch = generation ? devices->wifi_generation.load() : 0;
  const auto signal_epoch = signal_generation ? devices->signal_generation.load() : 0;
  if (devices->revision.load() != before) return {};
  const Sample sample = decode(word, now());
  if (!sample.wifi_unit || (expected_unit && expected_unit != sample.wifi_unit)) return {};
  if (generation && info.rssi) *generation = epoch;
  if (signal_generation && info.rssi) *signal_generation = signal_epoch;
  return info;
}

struct DevicePacket {
  uint64_t word;
  WifiInfo wifi;
};
// Exclude tail padding. An absent extension always clears the old details.
inline constexpr size_t report_size = sizeof(uint64_t) + sizeof(WifiInfo);
static_assert(__builtin_offsetof(DevicePacket, wifi) == sizeof(uint64_t));

// Native child launches on Pro S can transfer a descriptor for a memfd
// without letting the receiver map it. Use the same packet transport as
// audio. The UI thread never waits, even if the child stops draining.
class Publisher {
  int output = -1;
  DevicePacket last{};
  void send_latest() {
    const auto& w = last.wifi;
    const auto size = w.length || w.rssi || w.frequency ? report_size : sizeof last.word;
    if (output >= 0) (void)send(output, &last, size, MSG_DONTWAIT | MSG_NOSIGNAL);
  }
public:
  Publisher() = default;
  Publisher(const Publisher&) = delete;
  Publisher& operator=(const Publisher&) = delete;
  ~Publisher() { disconnect(); }
  void disconnect() {
    if (output >= 0) close(output);
    output = -1;
    last.wifi = {};
  }
  void publish(Sample sample, WifiInfo wifi = {}) {
    last = {encode(sample, now()), wifi_fields(sample, wifi)};
    send_latest();
  }
  int start() {
    if (output >= 0) disconnect();
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair)) return -1;
    output = pair[0];
    send_latest();
    return pair[1];
  }
};

// Only the initial native child drains the queue. Publish only the newest
// packet seen. While a backlog remains, suppress any superseded details.
inline void drain() {
  if (!source || !devices || input < 0) return;
  DevicePacket latest{};
  bool interrupted = false;
  unsigned n = 0;
  for (; n < 16; ++n) {
    DevicePacket packet{};
    const auto size = recv(input, &packet, report_size, MSG_DONTWAIT | MSG_TRUNC);
    if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
      if (!n) return;
      if (errno == EINTR) latest.wifi = {};
      break;
    }
    latest = size == sizeof packet.word || size == report_size ? packet : DevicePacket{};
    // A short revocation and a new authorized reading can arrive in the
    // same batch, even with an identical network name and radio.
    if (!latest.wifi.rssi) interrupted = true;
    if (size <= 0) break;
  }
  if (n == 16) {
    char b;
    if (recv(input, &b, 1, MSG_DONTWAIT | MSG_PEEK) >= 0 ||
        (errno != EAGAIN && errno != EWOULDBLOCK)) latest.wifi = {};
  }
  devices->publish(latest.word, latest.wifi, interrupted);
}

inline void after_fork() {
  if (input < 0) return;
  close(input);
  input = -1;
  if (devices && mprotect(devices,sizeof(DevicePage),PROT_READ)) {
    munmap(devices,sizeof(DevicePage));
    source=nullptr;
    devices=nullptr;
  }
}

inline bool attach(int fd) {
  int type = 0;
  socklen_t len = sizeof type;
  if (source || getsockopt(fd,SOL_SOCKET,SO_TYPE,&type,&len) || type != SOCK_SEQPACKET) {
    close(fd);
    return false;
  }
  void* page = mmap(nullptr,sizeof(DevicePage),PROT_READ | PROT_WRITE,MAP_SHARED | MAP_ANONYMOUS,-1,0);
  if (page == MAP_FAILED) { close(fd); return false; }
#ifdef MADV_DONTDUMP
  (void)madvise(page, sizeof(DevicePage), MADV_DONTDUMP);
#endif
  devices = new(page) DevicePage{};
  source = &devices->sample;
  input = fd;
  drain();
  return true;
}
}  // namespace idroid::mac_hardware
