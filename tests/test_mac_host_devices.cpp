// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_host_devices.h"
#include "mac_wifi.h"
#include <cassert>
#include <fcntl.h>
#include <sys/wait.h>
#include <thread>

using namespace idroid;
using namespace mac_hardware;

static void shared_device_status() {
  constexpr Sample first{0, true, true, false, 1, 2, 1, 7, 512};
  constexpr auto value = encode(first, 10);
  static_assert(decode(value, 40).percent == 0);
  static_assert(decode(value, 41).percent == -1);
  static_assert(decode(value, 9).wifi == -1);
  static_assert(decode(value | (1ULL << 31), 11).percent == -1);
  static_assert(decode(value | 127, 11).transport == 0);
  static_assert(decode(value, 11).wifi_unit == 512);
  constexpr auto bad = decode(encode({101, true, true, true, -2, 4, 7, 8, 513}, 1), 2);
  static_assert(!bad.external && !bad.charging && !bad.full && bad.percent == -1 &&
                bad.wifi == -1 && bad.bluetooth == -1 && !bad.transport && !bad.audio && !bad.wifi_unit);
  static_assert(!decode(encode({100, true, true, true}, 10), 11).charging);
  static_assert(!decode(encode({0, false, false, false, 0, 0, 1, 0, 1}, 1), 2).wifi_unit);
  int sync[2];
  assert(pipe(sync) == 0);
  assert(!attach(dup(sync[0])));
  Publisher pub;
  pub.publish(first);
  const int fd = pub.start();
  assert(fd >= 0 && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
  const int reader = dup(fd);
  close(fd);
  assert(attach(reader) && input==reader);
  const auto s = mac_hardware::read();
  assert(s.percent == 0 && s.external && s.charging && !s.full && s.wifi == 1 &&
         s.bluetooth == 2 && s.audio == 7 && s.transport == 1 && s.wifi_unit == 512);

  // The real UI owns the only writer. Close the fixture's duplicate in
  // the child so that peer shutdown is observable by the launcher.
  int ack[2];
  assert(pipe(ack) == 0);
  pid_t child = fork();
  assert(child >= 0);
  char b = 1;
  if (!child) {
    pub.disconnect();
    after_fork();
    assert(input<0 && fcntl(reader, F_GETFD)<0 && errno==EBADF);
    close(sync[1]); close(ack[0]);
    assert(read(sync[0], &b, 1) == 1);
    const auto next = mac_hardware::read();
    assert(next.percent == 100 && next.full && !next.charging && next.bluetooth == 0 &&
           next.audio == 1 && next.transport == 2 && !next.wifi_unit);
    assert(write(ack[1], &b, 1) == 1);
    assert(read(sync[0], &b, 1) == 1);
    assert(mac_hardware::read().percent == -1 && mac_hardware::read().wifi == -1);
    _exit(0);
  }
  close(sync[0]); close(ack[1]);
  pub.publish({100, true, false, true, 0, 0, 2, 1, 1});
  drain();
  assert(write(sync[1], &b, 1) == 1 && read(ack[0], &b, 1) == 1);
  pub.disconnect();
  drain();
  int other = pub.start();
  assert(other >= 0);
  pub.publish(first);
  close(other);
  assert(write(sync[1], &b, 1) == 1);
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  close(sync[1]); close(ack[0]);
  close(input);
  input=-1;
  assert(!munmap(source, sizeof(Word)));
  source = nullptr;
}

static void wifi_status() {
  using namespace mac_wifi;
  static_assert(query_slot(43) != query_slot(1) && query_slot(43) != query_slot(9));
  static_assert(query_slot(43) != query_slot(103) && query_slot(43) != query_slot(op_mode));
  static_assert(query_slot(-1) == query_slot(INT32_MAX) && query_slot(-1) < 29);
  static_assert(unit("wlan0") == 1 && unit("wifi255") == 512 && unit("wlan255") == 256);
  static_assert(!unit("wlan") && !unit("wlan01") && !unit("wifi256") && !unit("en0"));
  Sample s{64, false, false, false, 1, 0, 1, 1, 1};
  Request req{"wlan0", 19, -1, 24, 0x1000};
  unsigned flags = IFF_UP | IFF_RUNNING;
  uint32_t data[6]{};
  size_t size = 0;
  int error = 0;
  auto run = [&] {
    size = 0;
    return query(req, s, [&](const char*, unsigned& f) { f = flags; return error; },
                 [&](uint64_t addr, const void* src, size_t n) {
      if (addr != 0x1000 || n > sizeof data) return false;
      memcpy(data, src, n);
      size = n;
      return true;
    });
  };
  assert(!run() && size == 24 && data[0] == 1 && data[1] == 1 && data[2] == 1);
  req.type = capabilities;
  req.length = 23;
  memset(data, 0xff, sizeof data);
  assert(!run() && size == 23);
  const uint8_t caps[23]{0x4c, 0x46, 0x1a};
  assert(!memcmp(data, caps, sizeof caps) && reinterpret_cast<uint8_t*>(data)[23] == 0xff);
  req.data = 0;
  assert(run() == EFAULT && !size);
  req.data = 0x1000;
  req.length = 0;
  assert(run() == EINVAL && !size);
  req.length = 33;
  assert(run() == EINVAL && !size);
  constexpr char driver[] = "HSM Apple80211 Bridge";
  req.type = driver_version;
  req.length = 384;
  memset(data, 0xff, sizeof data);
  assert(!run() && size == sizeof driver && !memcmp(data, driver, sizeof driver));
  assert(reinterpret_cast<uint8_t*>(data)[sizeof driver] == 0xff);
  req.length = sizeof driver - 1;
  assert(run() == EINVAL && !size);
  req.length = sizeof driver;
  assert(!run() && size == sizeof driver);
  req.data = 0;
  assert(run() == EFAULT && !size);
  req.data = 0x1000;
  req.type = hardware_version;
  req.length = 384;
  assert(!run() && size == sizeof driver && !memcmp(data, driver, sizeof driver));
  req.type = INT32_MAX;
  assert(run() == ENOTSUP && !size);
  req.type = power;
  req.length = 23;
  assert(run() == EINVAL && !size);
  req.length = 24;
  s.wifi = -1;
  assert(run() == ENOTSUP);
  s.wifi = 0;
  assert(!run() && !data[2]);
  req.type = 13;
  assert(!run() && req.value == 0 && data[1] == 0);
  s.wifi = 1;
  assert(!run() && req.value == 4 && data[1] == 4 && size == 8);
  req.data = 0;
  req.length = 0;
  for (auto type : {op_mode, associate_result, virtual_if_role}) {
    assert(scalar(type));
    req.type = type;
    req.value = -1;
    assert(!run() && req.value == (type == virtual_if_role ? 0 : 1) && !size);
    req.value = -1;
    s.wifi = -1;
    assert(run() == ENOTSUP && req.value == -1);
    s.wifi = 0;
    assert(run() == ENOTSUP && req.value == -1);
    s.wifi = 1;
    s.transport = 4;
    assert(run() == ENOTSUP);
    s.transport = 1;
    s.wifi_unit = 2;
    assert(run() == ENOTSUP);
    s.wifi_unit = 1;
    flags = IFF_UP;
    assert(run() == ENOTSUP);
    flags |= IFF_RUNNING;
    flags |= IFF_POINTOPOINT;
    assert(run() == ENOTSUP);
    flags &= ~IFF_POINTOPOINT;
  }
  req.type = state;
  req.length = 8;
  req.data = 0x1000;
  flags = IFF_UP;
  assert(!run() && req.value == 0 && size == 8 && !data[1]);
  flags |= IFF_RUNNING;
  s.transport = 4;
  assert(run() == ENOTSUP);
  s.transport = 1;
  s.wifi_unit = 257;
  assert(!run() && req.value == 0 && size == 8 && !data[1]);
  strcpy(req.name, "wifi0");
  req.data = 0;
  assert(run() == EFAULT);
  req.length = 0;
  assert(!run() && req.value == 4 && !size);
  error = ENODEV;
  assert(run() == ENODEV);
  error = 0;
  flags |= IFF_LOOPBACK;
  assert(run() == ENOTSUP);
  flags &= ~IFF_LOOPBACK;
  req.type = 1;  // no SSID
  assert(run() == ENOTSUP);
  req.type = 19;
  memset(req.name, 'w', sizeof req.name);
  assert(run() == ENOTSUP);
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  assert(fd >= 0 && !interface_flags(fd, "lo", flags) && (flags & IFF_LOOPBACK));
  close(fd);
}

static void wifi_generations() {
  DevicePage page{};
  source = &page.sample;
  devices = &page;
  const Sample s{64, false, false, false, 1, 0, 1, 1, 1};
  const auto word = encode(s, now());
  const WifiInfo a{4, "test", -61, 5180, 1200, {}, 0, {}};
  const WifiInfo b{4, "next", -59, 2412, 144, {2, 1, 2, 3, 4, 5}, 3, {}};
  page.publish(word, a);
  uint64_t generation;
  assert(read_wifi(1, &generation).rssi == -61 && generation == 1);
  assert(!read_wifi(2, &generation).rssi && !generation);
  page.publish(word, {4, "testignored", -55, 2412, 0, {}, 0, {}});
  assert(read_wifi(1, &generation).rssi == -55 && generation == 1);
  // Overlapping reads must never pair a new generation with an old name or
  // signal. The first and all subsequent odd generations carry "test".
  page.publish(word, a);
  std::thread writer([&] {
    for (int i = 0; i < 10000; ++i) {
      page.publish(word, b);
      page.publish(word, a);
    }
  });
  for (int i = 0; i < 10000; ++i) {
    const auto info = read_wifi(1, &generation);
    if (!generation) assert(!info.rssi && !info.length);
    else {
      const auto& expected = generation % 2 ? a : b;
      assert(!memcmp(&info, &expected, sizeof info));
    }
  }
  writer.join();
  assert(read_wifi(1, &generation).rssi == -61 && generation == 20001);
  page.publish(word, {4, "****", -61, 5180, 0, {}, 0, {}});
  assert(!read_wifi(1, &generation).length && generation == 20002);
  page.publish(word, {9, "<private>", -60, 5180, 0, {}, 0, {}});
  assert(!read_wifi(1, &generation).length && generation == 20002);
  page.publish(word, {});
  assert(!read_wifi(1, &generation).rssi && generation == 0);
  page.publish(word, a);
  assert(read_wifi(1, &generation).rssi == -61 && generation == 20003);
  page.sample.store(encode(s, now() - 31));
  assert(!read_wifi(1, &generation).rssi && generation == 0);
  page.publish(word, a);
  assert(read_wifi(1, &generation).rssi == -61 && generation == 20004);
  source = nullptr;
  devices = nullptr;
}

static void wifi_details() {
  using namespace mac_wifi;
  static_assert(writes_request(ssid) && !writes_request(channel) && !writes_request(rssi));
  static_assert(link_changed_data == 80 && !writes_request(link_changed_data));
  static_assert(primary_channel(2412).number == 1 && primary_channel(2484).number == 14);
  static_assert(primary_channel(2472).flags == 8 && primary_channel(5180).number == 36);
  static_assert(primary_channel(5745).number == 149 && primary_channel(5885).number == 177);
  static_assert(primary_channel(5935).number == 2 && primary_channel(5955).number == 1);
  static_assert(primary_channel(7115).number == 233 && primary_channel(5975).flags == 0x2000);
  static_assert(!primary_channel(2413).number && !primary_channel(5190).number &&
                !primary_channel(5571).number && !primary_channel(5950).number);
  DevicePage page{};
  source = &page.sample;
  devices = &page;
  Sample s{64, false, false, false, 1, 0, 1, 1, 1};
  WifiInfo info{4, "test", -61, 5180, 1200, {2, 1, 2, 3, 4, 5}, 3, {}};
  auto publish = [&] { page.publish(encode(s, now()), info); };
  publish();
  unsigned flags = IFF_UP | IFF_RUNNING;
  Request req{"wlan0", ssid, -1, 32, 0x1000};
  int32_t data[571]{};  // 2280-byte CURRENT_NETWORK reply and a canary.
  auto* bytes = reinterpret_cast<uint8_t*>(data);
  size_t size = 0;
  auto run = [&](const char* path = "/usr/libexec/airportd") {
    size = 0;
    memset(data, 0x7f, sizeof data);
    return query(req, s, [&](const char*, unsigned& f) { f = flags; return 0; },
                 [&](uint64_t addr, const void* src, size_t n) {
      if (addr != 0x1000 + size || n > sizeof data - size) return false;
      memcpy(bytes + size, src, n);
      size += n;
      return true;
    }, path);
  };
  assert(run(nullptr) == ENOTSUP && !size);
  assert(run("/usr/libexec/configd") == ENOTSUP && !size);
  assert(run("/tmp/airportd") == ENOTSUP && !size);
  assert(run("/usr/libexec/airportd.other") == ENOTSUP && !size);
  assert(!run() && req.length == 4 && size == 4 && !memcmp(data, info.ssid, 4));
  assert(data[1] == 0x7f7f7f7f);
  req.length = 3;
  assert(run() == EINVAL && !size && req.length == 3);
  req.length = 32;
  req.data = 0;
  assert(run() == EFAULT && !size && req.length == 32);
  req.data = 0x1000;
  memset(info.ssid, 'A', 32);
  info.length = 32;
  publish();
  assert(!run() && size == 32 && !memcmp(data, info.ssid, 32) && data[8] == 0x7f7f7f7f);
  req.type = current_network;
  req.length = 2280;
  assert(!run() && size == 2280 && req.length == 2280 && data[0] == 1 &&
         !memcmp(bytes + 0x1c, info.bssid, 6) && bytes[0x60] == 32 &&
         !memcmp(bytes + 0x61, info.ssid, 32) && !bytes[2279] && bytes[2280] == 0x7f);
  req.type = rate;
  assert(!run() && req.value == 1200 && !size);
  req.type = bssid;
  assert(!run() && size == 6 && !memcmp(bytes, info.bssid, 6));
  req.type = ssid;
  req.length = 32;
  for (const char* hidden : {"", "****", "<unknown SSID>", "unknown SSID", "<private>", "0x"}) {
    info.length = strlen(hidden);
    memcpy(info.ssid, hidden, info.length);
    publish();
    assert(run() == ENOTSUP && !size);
  }
  info.length = 0;
  memset(info.bssid, 0, sizeof info.bssid);
  publish();
  req.type = current_network;
  req.length = 2280;
  assert(!run() && size == 2280 && !bytes[0x60] && (bytes[0x1c] & 3) == 2);
  uint8_t fallback[6];
  memcpy(fallback, bytes + 0x1c, sizeof fallback);
  req.type = bssid;
  assert(!run() && size == 6 && !memcmp(bytes, fallback, sizeof fallback));
  req.type = rssi;
  req.length = 51;
  assert(run() == EINVAL && !size);
  req.length = 52;
  assert(!run() && size == 52 && data[0] == 1 && data[1] == 1 && data[2] == 0 &&
         data[3] == -61 && data[7] == -61 && data[13] == 0x7f7f7f7f);
  req.type = link_changed_data;
  req.length = 31;
  assert(run() == EINVAL && !size);
  req.length = 32;
  req.data = 0;
  assert(run() == EFAULT && !size);
  req.data = 0x1000;
  const LinkChangedData link{0, -61, 34, -95, 0, 0, 0, 0, 0};
  assert(!run() && size == sizeof link && !memcmp(data, &link, sizeof link) &&
         data[8] == 0x7f7f7f7f);
  info = {4, "test", 0, 5180, 0, {}, 0, {}};
  publish();
  assert(run() == ENOTSUP && !size);
  info.rssi = -61;
  publish();
  req.type = channel;
  req.length = 15;
  assert(run() == EINVAL && !size);
  req.length = 16;
  assert(!run() && size == 16 && data[0] == 1 && data[1] == 1 &&
         data[2] == 36 && data[3] == 0x10 && data[4] == 0x7f7f7f7f);
  req.length = 52;
  for (auto type : {ssid, rssi, channel, link_changed_data, bssid, current_network}) {
    req.type = type;
    assert(run(nullptr) == ENOTSUP && !size);
    assert(run("/usr/libexec/configd") == ENOTSUP && !size);
    assert(run("/tmp/airportd") == ENOTSUP && !size);
    info = {};
    publish();
    assert(run() == ENOTSUP && !size);
    info = {4, "test", -61, 5180, 0, {}, 0, {}};
    s.wifi_unit = 2;
    publish();
    s.wifi_unit = 1;
    assert(run() == ENOTSUP && !size);
    publish();
    flags = IFF_UP;
    assert(run() == ENOTSUP && !size);
    flags |= IFF_RUNNING;
    s.transport = 4;
    assert(run() == ENOTSUP && !size);
    s.transport = 1;
    s.wifi = -1;
    assert(run() == ENOTSUP && !size);
    s.wifi = 1;
  }
  source = nullptr;
  devices = nullptr;
}

int main() {
  shared_device_status();
  wifi_status();
  wifi_generations();
  wifi_details();
}
