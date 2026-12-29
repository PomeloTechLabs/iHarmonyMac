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

namespace idroid::vm { uint64_t g_heap_start, g_heap_end; }
namespace idroid::iokit {
static void attachment_output() {
  uint64_t written = 0;
  uint32_t len = 32;
  std::vector<uint8_t> bytes(len), value;
  assert(!surface_output(10, value, 0, 0, written, bytes, len) && !len && bytes.empty());
  value.resize(5000, 0xa5);
  len = 4096;
  assert(surface_output(10, value, 0, 0, written, bytes, len) == kIOReturnNoSpace);
  assert(surface_output(10, value, 1, 4096, written, bytes, len) == kIOReturnNoSpace);
  assert(surface_output(10, value, 1, 5000, written, bytes, len) == kIOReturnBadArgument);
  auto* page = static_cast<uint8_t*>(mmap(nullptr, 8192, PROT_READ | PROT_WRITE,
                                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  assert(page != MAP_FAILED);
  vm::g_heap_start = reinterpret_cast<uint64_t>(page);
  vm::g_heap_end = vm::g_heap_start + 8192;
  assert(!surface_output(10, value, vm::g_heap_start, 8192, written, bytes, len));
  assert(!len && written == 5000 && !memcmp(page, value.data(), written) && !page[5000]);
  assert(!mprotect(page, 8192, PROT_NONE));
  assert(surface_output(10, value, vm::g_heap_start, 8192, written, bytes, len) == kIOReturnBadArgument);
  assert(!munmap(page, 8192));
  vm::g_heap_start = vm::g_heap_end = 0;
}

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

static void device_tree_options() {
  constexpr char path[] = "IODeviceTree:/options";
  // A registry.bin can have a separate device tree and non-sequential IDs.
  add_node(parsed("<dict><key>children</key><array><dict>"
                  "<key>name</key><string>device-tree</string>"
                  "<key>planes</key><integer>2</integer><key>id</key><integer>77</integer>"
                  "</dict></array></dict>"), -1);
  assert(g_dt_root == 1 && from_path(path) < 0);
  add_macos_options();
  const int empty = from_path(path);
  assert(empty == 2 && g_nodes[empty].id == 78 && path_of(empty, "IODeviceTree") == path);
  assert(g_nodes[empty].planes == 2 && g_nodes[empty].parent == g_dt_root);
  Value snapshot;
  const auto& props = properties(empty, snapshot);
  assert(props.t == Value::kDict && props.dict.empty());
  round_trip(props);
  for (int id : {2828, 2821, 2862}) {
    assert(reject_registry_write(empty, id));
    assert(!reject_registry_write(g_dt_root, id) && !reject_registry_write(-1, id));
  }
  assert(!reject_registry_write(empty, 2889));
  add_macos_options();
  assert(g_nodes.size() == 3 && from_path(path) == empty);
  g_nodes.clear();
  g_dt_root = g_empty_options = -1;

  add_node(parsed("<dict><key>name</key><string>device-tree</string><key>planes</key><integer>2</integer>"
                  "<key>children</key><array><dict><key>name</key><string>options</string>"
                  "<key>planes</key><integer>2</integer><key>id</key><integer>80</integer>"
                  "<key>props</key><dict><key>fixture</key><true/></dict></dict></array></dict>"), -1);
  add_macos_options();
  assert(g_nodes.size() == 2 && from_path(path) == 1 && g_empty_options < 0);
  assert(g_nodes[1].id == 80 && g_nodes[1].props.get("fixture")->b);
  g_nodes.clear();
  g_dt_root = -1;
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
  const auto controllers = match_all(parsed(
      "<dict><key>IOProviderClass</key><string>IO80211Controller</string>"
      "<key>IOMatchLaunchStream</key><true/></dict>"));
  assert(controllers.size() == 1 && controllers.front() == g_nodes[wireless.front()].parent);
  assert(!g_nodes[controllers.front()].props.get("IOMatchLaunchStream"));
  assert(match_all(parsed(
      "<dict><key>IOProviderClass</key><string>IO80211Controller</string>"
      "<key>IOMatchLaunchStream</key><false/></dict>")).empty());
  assert(match_all(parsed(
      "<dict><key>IOProviderClass</key><string>IOEthernetController</string>"
      "<key>IOMatchLaunchStream</key><true/></dict>")).empty());
  assert(match_all(parsed(
      "<dict><key>IOProviderClass</key><string>IO80211Controller</string>"
      "<key>IOMatchLaunchStream</key><true/><key>OtherProperty</key><true/></dict>")).empty());
  assert(match_all(parsed(
      "<dict><key>IOProviderClass</key><string>IOEthernetInterface</string>"
      "<key>IOPropertyMatch</key><dict><key>IOInterfaceName</key><string>wlan0</string></dict></dict>")) == wireless);
  const auto by_name = parsed(
      "<dict><key>IOPropertyMatch</key><dict><key>IOInterfaceName</key><string>wlan0</string></dict></dict>");
  round_trip(by_name);
  assert(match_all(by_name) == wireless);
  assert(match_all(parsed(
      "<dict><key>IOPropertyMatch</key><dict><key>IOInterfaceName</key><string>eth1</string></dict></dict>")).empty());
  const auto& props = g_nodes[wireless.front()].props;
  assert(props.get("IOInterfaceName")->s == props.get("BSD Name")->s);
  const auto* role = props.get("IO80211InterfaceRole");
  assert(role && role->t == Value::kString && role->s == "Infrastructure");
  assert(!props.get("IO80211VirtualInterfaceRole"));
  assert(props.get("IOInterfaceNamePrefix")->s == "wlan");
  assert(props.get("IOInterfaceUnit")->num == 0 && props.get("IOInterfaceType")->num == 6);
  assert(props.get("IOInterfaceState")->num==1);
  assert(!props.get("IOMACAddress") && !props.get("SSID"));
  round_trip(props);
}

static void interest_requests() {
  for (unsigned id : {2850u,2869u}) {
    mig::ReplySpec bytes;
    bytes.payload.resize(24);  // body, port descriptor and NDR
    bytes.cstr("IOGeneralInterest",sizeof "IOGeneralInterest");
    const auto count_offset=bytes.payload.size();
    bytes.u32(2);
    bytes.u32(7);
    if (id==2869) bytes.u32(1);
    bytes.u32(99);
    if (id==2869) bytes.u32(0);
    mig::Request rq{};
    rq.id=id;
    rq.body=bytes.payload.data();
    rq.data=rq.body+24;
    rq.nports=1;
    rq.size=24+bytes.payload.size();
    uint64_t refs[8]{};
    assert(Reader(rq).general_interest(rq,refs));
    assert(refs[0]==(id==2869 ? 0x100000007ull : 7) && refs[1]==99 && refs[2]==0);
    --rq.size;
    assert(!Reader(rq).general_interest(rq,refs));
    ++rq.size;
    rq.nports=0;
    assert(!Reader(rq).general_interest(rq,refs));
    rq.nports=1;
    bytes.payload[count_offset]=9;
    assert(!Reader(rq).general_interest(rq,refs));
    bytes.payload[count_offset]=2;
    bytes.payload[32]='X';
    assert(!Reader(rq).general_interest(rq,refs));
  }
}

static void battery() {
  mac_hardware::Publisher host;
  assert(mac_hardware::attach(host.start()));
  const auto iface=match_all(parsed("<dict><key>IOBSDName</key><string>wlan0</string></dict>")).at(0);
  const int controller=g_nodes[iface].parent;
  const auto status=[&]() {
    mac_hardware::drain();
    Value snapshot;
    const auto* value=properties(controller,snapshot).get("IOLinkStatus");
    return value ? int(value->num) : -1;
  };
  assert(status()==-1);
  host.publish({-1,false,false,false,1,-1,1,0,1});
  assert(status()==3);
  host.publish({-1,false,false,false,1,-1,1,0,2});
  assert(status()==-1);
  host.publish({-1,false,false,false,1,-1,4,0,0});
  assert(status()==-1);
  host.publish({-1,false,false,false,0});
  assert(status()==1);
  g_battery = mac_battery::prepare(g_nodes, g_battery_pack);
  assert(g_battery > 0 && g_battery_pack > 0);
  const auto power = parsed("<dict><key>IOProviderClass</key><string>IOPMPowerSource</string></dict>");
  const auto packs = parsed("<dict><key>IOProviderClass</key><string>AppleSmartBatteryPack</string></dict>");
  const auto charging = parsed(
      "<dict><key>IOClass</key><string>AppleSmartBattery</string>"
      "<key>IOPropertyMatch</key><dict><key>IsCharging</key><true/>"
      "<key>CurrentCapacity</key><integer>38</integer></dict></dict>");
  const auto service = path_of(g_battery, "IOService");
  const auto pack_path = path_of(g_battery_pack, "IOService");
  constexpr char path[] = "IOPower:/IOPowerConnection/AppleSmartBattery";
  assert(match_all(power).empty() && from_path(path) == -1 && from_path(service) == -1);
  assert(match_all(packs).empty() && from_path(pack_path) == -1);
  mac_hardware::Sample sample{38, true, true, false};
  sample.health = mac_hardware::BatteryHealth::good;
  host.publish(sample);
  mac_hardware::drain();
  assert(match_all(power) == std::vector<int>{g_battery} && match_all(charging) == match_all(power));
  assert(from_path(path) == g_battery && from_path(service) == g_battery);
  assert(match_all(packs) == std::vector<int>{g_battery_pack} && from_path(pack_path) == g_battery_pack);
  assert(children_in(g_battery, 1) == std::vector<int>{g_battery_pack});
  Value first, second;
  const auto& snapshot = properties(g_battery, first);
  host.publish({67, false, false, false});
  mac_hardware::drain();
  assert(match_all(charging).empty() && match_all(power) == std::vector<int>{g_battery});
  const auto& next = properties(g_battery, second);
  assert(next.get("CurrentCapacity")->num == 67 && !next.get("IsCharging")->b);
  assert(next.get("BatteryHealth")->num == 3 && !next.get("ChargeStatus"));
  Value child;
  const auto& pack = properties(g_battery_pack, child);
  assert(pack.get("ID")->num == 0 && pack.get("FeatureFlags")->num == (1 << 10));
  assert(pack.get("BatteryData")->get("NominalChargeCapacity")->num == 10000);
  assert(pack.get("BatteryData")->get("StateOfCharge")->num == 67);
  assert(next.get("BatteryData")->get("StateOfCharge")->num == 67);
  assert(snapshot.get("BatteryData")->get("StateOfCharge")->num == 38);
  std::string bytes;
  assert(prop_bytes(*snapshot.get("IsCharging"), &bytes) && bytes == std::string("Yes\0", 4));
  assert(prop_bytes(*snapshot.get("CurrentCapacity"), &bytes) && bytes == std::string("\x26\0\0\0", 4));
  assert(prop_bytes(*snapshot.get("BatteryHealth"), &bytes) && bytes == std::string("\x03\0\0\0", 4));
  round_trip(snapshot);
  round_trip(next);
  round_trip(pack);
  sample.charging = false;
  sample.health = mac_hardware::BatteryHealth::hot;
  host.publish(sample);
  mac_hardware::drain();
  Value third;
  const auto& paused = properties(g_battery, third);
  assert(!paused.get("BatteryHealth") && paused.get("ChargeStatus")->s == "HighTemperature");
  Value paused_child;
  const auto& paused_pack = properties(g_battery_pack, paused_child);
  assert(!paused_pack.get("FeatureFlags") && !paused_pack.get("BatteryData")->get("DesignCapacity"));
  assert(pack.get("BatteryData")->get("StateOfCharge")->num == 67);
  round_trip(paused);
  host.disconnect();
  mac_hardware::drain();
  assert(match_all(power).empty() && from_path(path) == -1 && from_path(service) == -1);
  assert(match_all(packs).empty() && from_path(pack_path) == -1);
  assert(properties(g_battery, second).t == Value::kNone);
  assert(properties(g_battery_pack, child).t == Value::kNone);
}
}  // namespace idroid::iokit

int main() {
  using namespace idroid::iokit;
  attachment_output();
  device_tree_options();
  auto& root = g_nodes.emplace_back();
  root.name = "Root";
  root.cls = "IORegistryEntry";
  root.planes = 3;
  g_dt_root = 0;
  add_macos_options();
  assert(from_path("IODeviceTree:/options") == 1 && from_path("IOService:/options") < 0);
  network();
  interest_requests();
  battery();
}
