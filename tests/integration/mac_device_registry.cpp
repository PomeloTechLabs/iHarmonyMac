// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <cstdlib>
#include "guest_context.h"
#include "iokit.cpp"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

// No accelerator or setup disk belongs to this in-memory registry.
namespace idroid::gpu { bool kept_from_here() { std::abort(); } }
namespace idroid::setup_disk { bool active() { std::abort(); } }

namespace idroid::iokit {
static Value parsed(const std::string& data) {
  Value result;
  assert(parse_matching(data, &result));
  return result;
}

static void round_trip(const Value& value) {
  std::string text;
  xml(text, value);
  assert(equal(parsed(text), value));
  auto bytes = serialize(value);
  assert(equal(parsed(std::string(bytes.begin(), bytes.end())), value));
}

static void network() {
  // Use Linux's packet records without consulting the machine's adapters.
  char names[][IFNAMSIZ] = {"wlan0", "eth1", "wlan0", "wlan01", "wifi2"};
  sockaddr_ll packets[5]{};
  ifaddrs list[5]{};
  for (int i = 0; i < 5; ++i) {
    packets[i].sll_family = AF_PACKET;
    packets[i].sll_ifindex = i + 1;
    packets[i].sll_hatype = 1;  // ARPHRD_ETHER
    list[i].ifa_name = names[i];
    list[i].ifa_addr = reinterpret_cast<sockaddr*>(&packets[i]);
    if (i) list[i - 1].ifa_next = &list[i];
  }
  list[4].ifa_flags = IFF_POINTOPOINT;
  add_macos_network_stack();
  add_macos_network_devices(list);
  assert(match_all(parsed("<dict><key>IOProviderClass</key><string>IONetworkInterface</string></dict>")).size() == 2);
  auto wireless = match_all(parsed(
      "<dict><key>IOProviderClass</key><string>IO80211Interface</string>"
      "<key>IOParentMatch</key><dict><key>IOClass</key><string>IO80211Controller</string></dict></dict>"));
  assert(wireless.size() == 1);
  assert(match_all(parsed("<dict><key>IOBSDName</key><string>wlan0</string></dict>")) == wireless);
  const auto& props = g_nodes[wireless.front()].props;
  assert(props.get("IOInterfaceNamePrefix")->s == "wlan");
  assert(props.get("IOInterfaceUnit")->num == 0 && props.get("IOInterfaceType")->num == 6);
  assert(!props.get("IOMACAddress") && !props.get("SSID"));
  round_trip(props);
}

static void battery() {
  mac_hardware::Publisher host;
  assert(mac_hardware::attach(host.start()));
  g_battery = mac_battery::prepare(g_nodes);
  assert(g_battery > 0);
  const auto power = parsed("<dict><key>IOProviderClass</key><string>IOPMPowerSource</string></dict>");
  const auto charging = parsed(
      "<dict><key>IOClass</key><string>AppleSmartBattery</string>"
      "<key>IOPropertyMatch</key><dict><key>IsCharging</key><true/>"
      "<key>CurrentCapacity</key><integer>38</integer></dict></dict>");
  const auto service = path_of(g_battery, "IOService");
  constexpr char path[] = "IOPower:/IOPowerConnection/AppleSmartBattery";
  assert(match_all(power).empty() && from_path(path) == -1 && from_path(service) == -1);
  host.publish({38, true, true, false});
  assert(match_all(power) == std::vector<int>{g_battery} && match_all(charging) == match_all(power));
  assert(from_path(path) == g_battery && from_path(service) == g_battery);
  Value first, second;
  const auto& snapshot = properties(g_battery, first);
  host.publish({67, false, false, false});
  assert(match_all(charging).empty() && match_all(power) == std::vector<int>{g_battery});
  const auto& next = properties(g_battery, second);
  assert(next.get("CurrentCapacity")->num == 67 && !next.get("IsCharging")->b);
  assert(snapshot.get("BatteryData")->get("StateOfCharge")->num == 38);
  std::string bytes;
  assert(prop_bytes(*snapshot.get("IsCharging"), &bytes) && bytes == std::string("Yes\0", 4));
  assert(prop_bytes(*snapshot.get("CurrentCapacity"), &bytes) && bytes == std::string("\x26\0\0\0", 4));
  round_trip(snapshot);
  round_trip(next);
  host.disconnect();
  assert(match_all(power).empty() && from_path(path) == -1 && from_path(service) == -1);
  assert(properties(g_battery, second).t == Value::kNone);
}
}  // namespace idroid::iokit

int main() {
  using namespace idroid::iokit;
  auto& root = g_nodes.emplace_back();
  root.name = "Root";
  root.cls = "IORegistryEntry";
  root.planes = 3;
  network();
  battery();
}
