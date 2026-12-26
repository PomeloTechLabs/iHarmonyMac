// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_battery.h"
#include "mac_hardware.h"
#include <cassert>
#include <string>
#include <vector>

namespace battery = idroid::mac_battery;
namespace hw = idroid::mac_hardware;

// Only the OSObject fields consumed by the registry adapter. No MIG, GPU or
// guest runtime is needed for the host's shared-memory tests.
struct Value {
  enum { kNone, kDict, kBool, kString, kNumber } t = kNone;
  uint32_t bits = 0;
  uint64_t num = 0;
  bool b = false;
  std::string s;
  struct Entry;
  std::vector<Entry> dict;

  const Value* get(const char* key) const;
};

struct Value::Entry {
  std::string name;
  Value value;
  Entry(const char* name, Value v) : name(name), value(std::move(v)) {}
};

const Value* Value::get(const char* key) const {
  for (const auto& kv : dict) if (kv.name == key) return &kv.value;
  return nullptr;
}

struct Node {
  std::string name, cls;
  int planes = 1, parent = -1;
  uint64_t id = 0;
  Value props;
  std::vector<std::string> chain;
  std::vector<int> children;
};

static void registry() {
  std::vector<Node> nodes(2);
  nodes[1].cls = "AppleARMPE";
  nodes[1].id = 800;
  int slot = battery::prepare(nodes);
  assert(slot == 2 && nodes[slot].id == 801 && nodes[slot].parent == 1);
  assert(nodes[1].children.size() == 1 && nodes[1].children[0] == slot);
  assert(nodes[slot].cls == "AppleSmartBattery" && nodes[slot].chain.at(1) == "IOPMPowerSource");
  assert(nodes[slot].planes == 1 && nodes[slot].props.t == Value::kNone);

  // Imported registry with a template, old metrics and a duplicate.
  nodes[slot].props.dict.emplace_back("Serial", Value{});
  nodes.push_back(nodes[slot]);
  assert(battery::prepare(nodes) == slot && nodes.size() == 4);
  assert(nodes.back().planes == 0 && nodes[slot].id == 801);
  assert(nodes[slot].props.dict.empty() && nodes[1].children.size() == 1);

  std::vector<Node> root(1);
  assert(battery::prepare(root) == 1 && root[1].parent == 0 && root[0].children[0] == 1);
}

static Value reading() {
  hw::drain();
  return battery::properties<Value>(hw::read());
}

static void health_readings(hw::Publisher& publisher) {
  using Health = hw::BatteryHealth;
  static_assert(hw::battery_health(5) == Health::unknown);
  static_assert(hw::battery_health(5 | (1 << 3)) == Health::good);
  static_assert(hw::battery_health(2 << 3) == Health::dead);
  static_assert(hw::battery_health(5 << 3) == Health::unknown);
  static_assert(hw::battery_health(UINT32_MAX) == Health::unknown);
  hw::Sample sample{73, true, false, false, 1, 3, 1, 7, 512};
  const auto legacy = hw::encode(sample, 5);
  const auto state = hw::battery_state(sample);
  assert(hw::decode(legacy, 5).health == Health::unknown);
  assert(hw::decode(hw::encode(sample, UINT32_MAX), 0).percent == 73);
  sample.health = Health::good;
  assert(hw::battery_state(sample) != state);
  const auto word = hw::encode(sample, 5);
  assert((word & 0x7fffffff) == (legacy & 0x7fffffff));
  assert(hw::decode(word, 35).health == Health::good && hw::decode(word, 35).wifi_unit == 512);
  assert(hw::decode(word, 4).percent == -1 && hw::decode(word, 36).health == Health::unknown);
  assert(hw::decode(word | (7ULL << 61), 5).percent == -1);
  assert(hw::decode(hw::encode(sample, hw::stamp_mask), hw::stamp_mask + 1).health == Health::good);
  publisher.publish(sample);
  auto good = reading();
  assert(good.get("BatteryHealth")->t == Value::kNumber && good.get("BatteryHealth")->bits == 32);
  assert(good.get("BatteryHealth")->num == 3 && !good.get("ChargeStatus"));
  sample.health = Health::dead;
  publisher.publish(sample);
  auto dead = reading();
  assert(dead.get("BatteryHealth")->num == 1 && !dead.get("ChargeStatus"));
  for (const auto* value : {&good, &dead}) {
    for (auto key : {"Serial", "DesignCapacity", "AppleRawMaxCapacity", "CycleCount",
                     "HealthConfidence", "BatteryHealthCondition", "PermanentFailureStatus"})
      assert(!value->get(key));
  }
  // A temperature warning is not a wear estimate. Only report a charge
  // interruption when on external power, paused and not full.
  for (auto health : {Health::hot, Health::cold}) {
    sample.health = health;
    publisher.publish(sample);
    auto paused = reading();
    assert(!paused.get("BatteryHealth"));
    assert(paused.get("ChargeStatus")->s == (health == Health::hot ? "HighTemperature" : "LowTemperature"));
    for (hw::Sample other : {hw::Sample{73}, hw::Sample{73, true, true}, hw::Sample{100, true, false, true}}) {
      other.health = health;
      publisher.publish(other);
      assert(!reading().get("ChargeStatus"));
    }
  }
  sample.health = Health::unknown;
  publisher.publish(sample);
  auto unknown = reading();
  assert(!unknown.get("BatteryHealth") && !unknown.get("ChargeStatus"));
  sample.percent = -1;
  sample.health = Health::good;
  assert(hw::battery_state(sample) == 0);
  publisher.publish(sample);
  assert(reading().t == Value::kNone);
}

int main() {
  registry();
  hw::Publisher publisher;
  assert(!battery::available(hw::read()));
  assert(reading().t == Value::kNone);
  const int fd = publisher.start();
  assert(fd >= 0 && hw::attach(fd));
  assert(reading().t == Value::kNone);  // registry precedes first host reading
  health_readings(publisher);
  publisher.publish({0, false, false, false});
  auto empty = reading();
  assert(empty.get("BatteryInstalled")->b && empty.get("AtCriticalLevel")->b);
  assert(empty.get("CurrentCapacity")->num == 0 && empty.get("MaxCapacity")->num == 100);
  // Adapter transitions can precede a change in the displayed percentage.
  publisher.publish({1, false, false, false});
  auto critical = reading();
  assert(critical.get("AtCriticalLevel")->b && !critical.get("ExternalChargeCapable")->b);
  publisher.publish({1, true, true, false});
  auto recovering = reading();
  assert(!recovering.get("AtCriticalLevel")->b && recovering.get("IsCharging")->b);
  assert(recovering.get("ExternalChargeCapable")->t == Value::kBool &&
         recovering.get("ExternalChargeCapable")->b);
  publisher.publish({1, true, false, false});
  auto paused = reading();
  assert(paused.get("ExternalConnected")->b && !paused.get("IsCharging")->b);
  assert(!paused.get("AtCriticalLevel")->b && !paused.get("ExternalChargeCapable"));
  publisher.publish({1, false, false, false});
  assert(reading().get("AtCriticalLevel")->b);
  publisher.publish({2, false, false, false});
  assert(!reading().get("AtCriticalLevel")->b);
  publisher.publish({38, true, true, false});
  auto charging = reading();
  assert(charging.get("CurrentCapacity")->t == Value::kNumber);
  assert(charging.get("CurrentCapacity")->bits == 32 && charging.get("CurrentCapacity")->num == 38);
  assert(charging.get("BatteryData")->get("StateOfCharge")->num == 38);
  assert(charging.get("IsCharging")->t == Value::kBool && charging.get("IsCharging")->b);
  assert(charging.get("ExternalConnected")->b && charging.get("AppleRawExternalConnected")->b);
  assert(!charging.get("FullyCharged")->b && !charging.get("AtCriticalLevel")->b);
  for (const char* key : {"Serial", "DesignCapacity", "NominalChargeCapacity", "CycleCount",
                          "BatteryHealth", "BatteryHealthCondition", "Temperature", "Voltage",
                          "Amperage", "AppleRawCurrentCapacity", "AppleRawMaxCapacity", "TimeRemaining"})
    assert(!charging.get(key) && !charging.get("BatteryData")->get(key));
  publisher.publish({100, true, false, true});
  auto full = reading();
  assert(full.get("FullyCharged")->b && !full.get("IsCharging")->b && !full.get("ExternalChargeCapable"));
  publisher.publish({87, false, false, false});
  auto unplugged = reading();
  assert(!unplugged.get("IsCharging")->b && !unplugged.get("ExternalConnected")->b);
  assert(unplugged.get("CurrentCapacity")->num == 87);
  assert(charging.get("IsCharging")->b && charging.get("CurrentCapacity")->num == 38);

  publisher.publish({-1});
  assert(reading().t == Value::kNone);
  publisher.publish({101});
  assert(reading().t == Value::kNone);
  const auto word = hw::encode({93}, 100);
  assert(battery::available(hw::decode(word, 130)));
  assert(battery::properties<Value>(hw::decode(word, 131)).t == Value::kNone);
  publisher.publish({50});
  assert(reading().get("CurrentCapacity")->num == 50);
  publisher.disconnect();
  assert(reading().t == Value::kNone);
}
