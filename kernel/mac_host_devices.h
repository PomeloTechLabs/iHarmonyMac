// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstdint>
#include <ctime>
#include <new>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace idroid::mac_hardware {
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
};

using Word = std::atomic<uint64_t>;
static_assert(Word::is_always_lock_free && sizeof(Word) == 8);
inline const Word* source = nullptr;
inline uint32_t now() {
  timespec t{};
  return !clock_gettime(CLOCK_BOOTTIME, &t) ? static_cast<uint32_t>(t.tv_sec) : 0;
}

constexpr uint64_t encode(Sample s, uint32_t stamp) {
  const bool battery = s.percent >= 0 && s.percent <= 100;
  const bool external = battery && s.external;
  const uint32_t wifi = s.wifi == 0 || s.wifi == 1 ? s.wifi + 1 : 0;
  const uint32_t bt = s.bluetooth >= 0 && s.bluetooth <= 3 ? s.bluetooth + 1 : 0;
  const uint32_t net = s.transport >= 1 && s.transport <= 6 ? s.transport : 0;
  const uint32_t sink = s.audio >= 1 && s.audio <= 7 ? s.audio : 0;
  const uint32_t unit = net == 1 && wifi != 1 && s.wifi_unit <= 512 ? s.wifi_unit : 0;
  return (uint64_t(stamp) << 32) | (battery ? s.percent + 1 : 0) |
         (uint32_t(external) << 7) | (uint32_t(external && s.charging && !s.full) << 8) |
         (uint32_t(battery && s.full) << 9) | (wifi << 10) | (bt << 12) |
         (net << 15) | (sink << 18) | (unit << 21);
}

constexpr Sample decode(uint64_t word, uint32_t seconds) {
  const auto stamp = static_cast<uint32_t>(word >> 32);
  if (!stamp || seconds - stamp > 30) return {};
  Sample s{int(word & 127) - 1, bool(word & 128), bool(word & 256), bool(word & 512),
           int((word >> 10) & 3) - 1, int((word >> 12) & 7) - 1,
           int((word >> 15) & 7), int((word >> 18) & 7), unsigned((word >> 21) & 1023)};
  return encode(s, stamp) == word ? s : Sample{};
}

inline Sample read() {
  if (!source) return {};
  const uint64_t snapshot = source->load(std::memory_order_acquire);
  return decode(snapshot, now());
}

// Created once per desktop launch by the UI. The slot is a single lock-free
// word so a reader never combines two samples across a network handoff.
class Publisher {
  Word* destination = nullptr;
  uint64_t last = 0;
public:
  Publisher() = default;
  Publisher(const Publisher&) = delete;
  Publisher& operator=(const Publisher&) = delete;
  ~Publisher() { disconnect(); }
  void disconnect() {
    if (destination) {
      destination->store(0, std::memory_order_release);
      munmap(destination, sizeof(Word));
      destination = nullptr;
    }
  }
  void publish(Sample sample) {
    last = encode(sample, now());
    if (destination) destination->store(last, std::memory_order_release);
  }
  int start() {
    disconnect();
    const int fd = int(syscall(SYS_memfd_create, "mac-host-devices", 1 /* MFD_CLOEXEC */));
    if (fd < 0) return -1;
    void* page = MAP_FAILED;
    if (!ftruncate(fd, sizeof(Word)))
      page = mmap(nullptr, sizeof(Word), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (page == MAP_FAILED) { close(fd); return -1; }
    destination = new(page) Word(last);
    return fd;
  }
};

// Before launchd starts, map read-only and close the descriptor. Forked guest
// processes inherit no writer and need no HarmonyOS service or UI libraries.
inline bool attach(int fd) {
  struct stat st{};
  void* page = MAP_FAILED;
  if (!source && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size == sizeof(Word))
    page = mmap(nullptr, sizeof(Word), PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  if (page == MAP_FAILED) return false;
  source = static_cast<const Word*>(page);
  return true;
}
}  // namespace idroid::mac_hardware
