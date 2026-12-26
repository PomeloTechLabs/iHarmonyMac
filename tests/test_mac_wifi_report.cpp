// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_host_devices.h"
#include <cassert>
#include <sys/wait.h>
#include <thread>

namespace hw = idroid::mac_hardware;

static constexpr hw::Sample station{57, true, true, false, 1, 2, 1, 7, 1, hw::BatteryHealth::good};

static hw::WifiInfo report(char fill, uint8_t length, int8_t rssi, uint16_t frequency) {
  hw::WifiInfo data{};
  data.length = length;
  memset(data.ssid, fill, sizeof data.ssid);
  data.rssi = rssi;
  data.frequency = frequency;
  return data;
}

static bool equal(hw::WifiInfo actual, hw::WifiInfo wanted = {}) {
  return !memcmp(&actual, &wanted, sizeof actual);
}

static void detach() {
  hw::after_fork();
  assert(!munmap(hw::devices, sizeof(hw::DevicePage)));
  hw::devices = nullptr;
  hw::source = nullptr;
}

static void session() {
  hw::Publisher host;
  const auto first = report('A', 32, -48, 2412);
  host.publish(station, first);
  assert(hw::attach(host.start()) && equal(hw::read_wifi(), first));
  assert(equal(hw::read_wifi(1), first) && equal(hw::read_wifi(257)));
  assert(hw::read().percent == 57 && hw::read().health == hw::BatteryHealth::good);
  const auto publish = [&](hw::Sample s, hw::WifiInfo w) {
    host.publish(s, w);
    hw::drain();
    return hw::read_wifi();
  };
  auto other = station;
  other.wifi_unit = 512;
  const auto next = report('B', 2, -60, 5180);
  auto expected = next;
  memset(expected.ssid + 2, 0, 30);
  assert(equal(publish(other, next), expected) && equal(hw::read_wifi(1)));
  assert(equal(hw::read_wifi(512), expected));
  host.publish(other);  // legacy short packet, same station
  hw::drain();
  assert(equal(hw::read_wifi()) && hw::read().wifi_unit == 512);
  for (int i = 0; i < 16; ++i) host.publish(station, first);
  host.publish(other);
  hw::drain();
  assert(equal(hw::read_wifi()));
  hw::drain();
  assert(equal(hw::read_wifi()) && hw::read().wifi_unit == 512);
  assert(equal(publish(station, report('Z', 0, -55, 6005)), report(0, 0, -55, 6005)));
  assert(equal(publish(station, report('Z', 33, -55, 6005))));
  assert(equal(publish(station, report('Z', 0, -128, 65535))));
  assert(equal(publish(station, report('Z', 0, -127, 0))));
  assert(equal(publish(station, report('Z', 0, -126, 0)), report(0, 0, -126, 0)));
  assert(equal(publish(station, report('Z', 0, 92, 1))));
  for (auto inactive : {hw::Sample{42, false, false, false, 0, 0, 1, 0, 1},
                        hw::Sample{42, false, false, false, -1, 0, 1, 0, 1},
                        hw::Sample{42, false, false, false, 1, 0, 4, 0, 1},
                        hw::Sample{42, false, false, false, 1, 0, 1, 0, 0},
                        hw::Sample{42, false, false, false, 1, 0, 1, 0, 513}}) {
    assert(equal(publish(station, first), first));
    assert(equal(publish(inactive, next)) && hw::read().percent == 42);
  }

  // The copied descriptor closes in the child. Updates still arrive
  // through its read-only mapping, including the publisher's shutdown.
  assert(equal(publish(station, first), first));
  int sync[2], ack[2];
  assert(!pipe(sync) && !pipe(ack));
  pid_t pid = fork();
  assert(pid >= 0);
  char b = 1;
  if (!pid) {
    host.disconnect();
    hw::after_fork();
    assert(hw::input == -1);
    close(sync[1]);
    close(ack[0]);
    assert(read(sync[0], &b, 1) == 1);
    assert(equal(hw::read_wifi(512), expected) && equal(hw::read_wifi(1)));
    assert(write(ack[1], &b, 1) == 1 && read(sync[0], &b, 1) == 1);
    assert(equal(hw::read_wifi()) && hw::read().percent == -1);
    _exit(0);
  }
  close(sync[0]);
  close(ack[1]);
  assert(equal(publish(other, next), expected));
  assert(write(sync[1], &b, 1) == 1 && read(ack[0], &b, 1) == 1);
  host.disconnect();
  hw::drain();
  assert(equal(hw::read_wifi()));
  assert(write(sync[1], &b, 1) == 1);
  int status;
  assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  close(sync[1]);
  close(ack[0]);
  detach();
  assert(hw::attach(host.start()) && equal(hw::read_wifi()));
  detach();
}

static void packets() {
  int pair[2];
  assert(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair));
  assert(hw::attach(pair[0]));
  const auto info = report('A', 32, -48, 2412);
  hw::DevicePacket packet{hw::encode(station, hw::now()), info};
  const auto send_packet = [&](size_t size) {
    assert(send(pair[1], &packet, size, 0) == ssize_t(size));
    hw::drain();
  };
  for (size_t size : {sizeof(uint64_t), hw::report_size - 1, hw::report_size + 1}) {
    send_packet(hw::report_size);
    assert(equal(hw::read_wifi(), info));
    send_packet(size);
    assert(equal(hw::read_wifi()));
  }
  packet.word = hw::encode(station, hw::now() - 31);
  send_packet(hw::report_size);
  assert(equal(hw::read_wifi()));
  hw::devices->publish(packet.word, info);
  assert(equal(hw::read_wifi())); // also re-check age without a new packet
  close(pair[1]);
  detach();
}

static void concurrent_reports() {
  hw::Publisher host;
  assert(hw::attach(host.start()));
  const auto a = report('A', 32, -48, 2412);
  const auto b = report('B', 32, -90, 5180);
  auto other = station;
  other.wifi_unit = 2;
  const auto first = hw::encode(station, hw::now()), second = hw::encode(other, hw::now());
  std::thread writer([&] {
    for (int i = 0; i < 20000; ++i) {
      hw::devices->publish(first, a);
      hw::devices->publish(second, b);
    }
  });
  for (int i = 0; i < 20000; ++i) {
    auto one = hw::read_wifi(1), two = hw::read_wifi(2);
    assert(equal(one) || equal(one, a));
    assert(equal(two) || equal(two, b));
  }
  writer.join();
  assert(equal(hw::read_wifi(2), b));
  detach();
}

int main() {
  assert(equal(hw::read_wifi()));
  session();
  packets();
  concurrent_reports();
}
