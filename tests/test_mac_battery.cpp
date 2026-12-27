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
  int pack = -1;
  int slot = battery::prepare(nodes, pack);
  assert(slot == 2 && nodes[slot].id == 801 && nodes[slot].parent == 1);
  assert(nodes[1].children.size() == 1 && nodes[1].children[0] == slot);
  assert(nodes[slot].cls == "AppleSmartBattery" && nodes[slot].chain.at(1) == "IOPMPowerSource");
  assert(nodes[slot].planes == 1 && nodes[slot].props.t == Value::kNone);
  assert(pack == 3 && nodes[pack].id == 802 && nodes[pack].parent == slot);
  assert(nodes[slot].children == std::vector<int>{pack});
  assert(nodes[pack].cls == "AppleSmartBatteryPack" && nodes[pack].chain.at(1) == "IOService");

  // Imported registry with a template, old metrics and a duplicate.
  nodes[slot].props.dict.emplace_back("Serial", Value{});
  nodes[pack].props.dict.emplace_back("Serial", Value{});
  nodes.push_back(nodes[slot]);
  nodes.push_back(nodes[pack]);
  assert(battery::prepare(nodes, pack) == slot && nodes.size() == 6 && pack == 3);
  assert(nodes.back().planes == 0 && nodes[4].planes == 0 && nodes[slot].id == 801);
  assert(nodes[pack].id == 802 && nodes[pack].props.dict.empty() && nodes[slot].children.size() == 1);
  assert(nodes[slot].props.dict.empty() && nodes[1].children.size() == 1);

  std::vector<Node> root(1);
  assert(battery::prepare(root, pack) == 1 && root[1].parent == 0 && root[0].children[0] == 1);
  assert(pack == 2 && root[pack].parent == 1);
}

static Value reading() {
  hw::drain();
  return battery::properties<Value>(hw::read());
}

static void check_pack(const Value& snapshot, bool normal, hw::Sample sample = hw::read()) {
  const auto child = battery::properties<Value>(sample, true);
  assert(child.get("IOClass")->s == "AppleSmartBatteryPack");
  assert(child.get("ID")->t == Value::kNumber && child.get("ID")->num == 0);
  assert(child.get("BankCount")->num == 0);
  assert(snapshot.get("BatteryPackCount")->num == 1 && !snapshot.get("FeatureFlags"));
  const auto* pack = child.get("BatteryData");
  assert(pack && pack->t == Value::kDict);
  const auto percent = snapshot.get("CurrentCapacity")->num;
  assert(snapshot.get("MaxCapacity")->num == 100 && pack->get("StateOfCharge")->num == percent);
  assert(pack->get("MaxCapacity")->num == 10000);
  assert(pack->get("RemainingCapacity")->num * 100 == percent * pack->get("MaxCapacity")->num);
  assert(pack->get("FullyCharged")->t == Value::kNumber &&
         pack->get("FullyCharged")->num == snapshot.get("FullyCharged")->b);
  for (auto key : {"Serial", "DesignCapacity", "AppleRawMaxCapacity", "NominalChargeCapacity", "CycleCount"}) {
    assert(!snapshot.get(key) && !snapshot.get("BatteryData")->get(key) && bool(pack->get(key)) == normal);
  }
  for (auto key : {"HealthConfidence", "BatteryHealthCondition", "PermanentFailureStatus", "Temperature",
                   "Voltage", "Amperage", "AppleRawCurrentCapacity", "TimeRemaining", "Battery Service State"})
    assert(!snapshot.get(key) && !child.get(key) && !pack->get(key));
  assert(bool(child.get("FeatureFlags")) == normal);
  if (!normal) return;
  assert(snapshot.get("BatteryHealth")->t == Value::kNumber && snapshot.get("BatteryHealth")->num == 3);
  assert(child.get("FeatureFlags")->t == Value::kNumber && child.get("FeatureFlags")->num == (1 << 10));
  assert(pack->get("Serial")->t == Value::kString && pack->get("Serial")->s == "iHarmonyMac-Virtual");
  assert(pack->get("CycleCount")->t == Value::kNumber && pack->get("CycleCount")->num == 0);
  for (auto key : {"DesignCapacity", "AppleRawMaxCapacity", "NominalChargeCapacity"}) {
    const auto* capacity = pack->get(key);
    assert(capacity->t == Value::kNumber && capacity->bits == 32 && capacity->num == pack->get("MaxCapacity")->num);
  }
  // Check both 26B131 estimators. The raw path applies a fixed allowance
  // even to a normalized virtual pack, then rejects values outside 1..150.
  const auto design = pack->get("DesignCapacity")->num;
  const auto ratio = [design](uint64_t value) { return (value * 100 + design - 1) / design; };
  assert(ratio(pack->get("NominalChargeCapacity")->num) == 100);
  const auto raw = ratio(pack->get("AppleRawMaxCapacity")->num) + ratio(200);
  assert(raw >= 80 && raw <= 150);
}

static void health_readings(hw::Publisher& publisher) {
  using Health = hw::BatteryHealth;
  static_assert(hw::battery_health(5) == Health::unknown);
  static_assert(hw::battery_health(5 | (1 << 3)) == Health::good);
  static_assert(hw::battery_health(2 << 3) == Health::dead);
  static_assert(hw::battery_health(5 << 3) == Health::warning);
  static_assert(hw::battery_health(6 << 3) == Health::unknown);
  static_assert(hw::battery_health(UINT32_MAX) == Health::unknown);
  hw::Sample sample{73, true, false, false, 1, 3, 1, 7, 512};
  const auto legacy = hw::encode(sample, 5);
  const auto state = hw::battery_state(sample);
  assert(hw::decode(legacy, 5).health == Health::unknown);
  check_pack(battery::properties<Value>(hw::decode(legacy, 5)), true, hw::decode(legacy, 5));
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
  check_pack(good, true);
  assert(good.get("BatteryHealth")->t == Value::kNumber && good.get("BatteryHealth")->bits == 32);
  assert(good.get("BatteryHealth")->num == 3 && !good.get("ChargeStatus"));
  sample.health = Health::dead;
  publisher.publish(sample);
  auto dead = reading();
  check_pack(dead, false);
  assert(dead.get("BatteryHealth")->num == 1 && !dead.get("ChargeStatus"));
  sample.health = Health::warning;
  assert(hw::decode(hw::encode(sample, 5), 5).health == Health::warning);
  publisher.publish(sample);
  auto warning = reading();
  check_pack(warning, false);
  assert(!warning.get("BatteryHealth") && !warning.get("ChargeStatus"));
  // A temperature warning is not a wear estimate. Only report a charge
  // interruption when on external power, paused and not full.
  for (auto health : {Health::hot, Health::cold}) {
    sample.health = health;
    publisher.publish(sample);
    auto paused = reading();
    check_pack(paused, false);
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
  check_pack(unknown, true);
  assert(!unknown.get("ChargeStatus"));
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
  // Low charge on an adapter is independent of the pack's health.
  for (bool active : {false, true}) {
    publisher.publish({10, true, active});
    auto low = reading();
    assert(low.get("ExternalConnected")->b && low.get("IsCharging")->b == active);
    assert(low.get("CurrentCapacity")->num == 10 && !low.get("AtCriticalLevel")->b);
    check_pack(low, true);
  }
  publisher.publish({0, false, false, false});
  auto empty = reading();
  check_pack(empty, true);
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
  check_pack(charging, true);
  publisher.publish({100, true, false, true});
  auto full = reading();
  check_pack(full, true);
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
  assert(battery::properties<Value>(hw::decode(word, 131), true).t == Value::kNone);
  publisher.publish({50});
  assert(reading().get("CurrentCapacity")->num == 50);
  publisher.disconnect();
  assert(reading().t == Value::kNone);
}
