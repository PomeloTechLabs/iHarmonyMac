// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstdint>
#include <ctime>
#include <new>
#include <cerrno>
#include <sys/mman.h>
#include <sys/socket.h>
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
inline Word* source = nullptr;
inline int input = -1;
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

// Native child launches on Pro S can transfer a descriptor for a memfd
// without letting the receiver map it. Use the same packet transport as
// audio. The UI thread never waits, even if the child stops draining.
class Publisher {
  int output = -1;
  uint64_t last = 0;
  void send_latest() {
    if (output >= 0) (void)send(output, &last, sizeof last, MSG_DONTWAIT | MSG_NOSIGNAL);
  }
public:
  Publisher() = default;
  Publisher(const Publisher&) = delete;
  Publisher& operator=(const Publisher&) = delete;
  ~Publisher() { disconnect(); }
  void disconnect() {
    if (output >= 0) close(output);
    output = -1;
  }
  void publish(Sample sample) {
    last = encode(sample, now());
    send_latest();
  }
  int start() {
    disconnect();
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair)) return -1;
    output = pair[0];
    send_latest();
    return pair[1];
  }
};

// Only the initial native child drains the queue. Use a single lock-free
// word in a local mapping inherited by fork. One packet is one snapshot.
inline void drain() {
  if (!source || input < 0) return;
  for (unsigned n = 0; n < 16; ++n) {
    uint64_t word = 0;
    const auto size = recv(input, &word, sizeof word, MSG_DONTWAIT | MSG_TRUNC);
    if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
    source->store(size == sizeof word ? word : 0, std::memory_order_release);
    if (size <= 0) return;
  }
}

inline void after_fork() {
  if (input < 0) return;
  close(input);
  input = -1;
  if (source && mprotect(source,sizeof(Word),PROT_READ)) {
    munmap(source,sizeof(Word));
    source=nullptr;
  }
}

inline bool attach(int fd) {
  int type = 0;
  socklen_t len = sizeof type;
  if (source || getsockopt(fd,SOL_SOCKET,SO_TYPE,&type,&len) || type != SOCK_SEQPACKET) {
    close(fd);
    return false;
  }
  void* page = mmap(nullptr,sizeof(Word),PROT_READ | PROT_WRITE,MAP_SHARED | MAP_ANONYMOUS,-1,0);
  if (page == MAP_FAILED) { close(fd); return false; }
  source = new(page) Word(0);
  input = fd;
  drain();
  return true;
}
}  // namespace idroid::mac_hardware
