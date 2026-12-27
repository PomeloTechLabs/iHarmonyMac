// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "mac_host_devices.h"
#include <cstddef>
#include <cstdint>
#include <utility>

// AppleSmartBattery follows iDroid #1256. Only a valid host sample publishes
// the service. Keep the registry ID stable if the first sample arrives late.
namespace idroid::mac_battery {
inline constexpr char service[] = "AppleSmartBattery";
inline constexpr char pack_service[] = "AppleSmartBatteryPack";

template<class Sample>
bool available(const Sample& s) { return s.percent >= 0 && s.percent <= 100; }

// Called once, before the registry is made visible. Reuse a supplied service
// without importing the firmware generator's example capacities or serial.
template<class Nodes>
int prepare(Nodes& nodes, int& pack) {
  pack = -1;
  if (nodes.empty()) return -1;
  uint64_t top = 0;
  int platform = 0, slot = -1;
  for (size_t i = 0; i < nodes.size(); ++i) {
    auto& n = nodes[i];
    if (n.id > top) top = n.id;
    if (n.cls == "AppleARMPE") platform = static_cast<int>(i);
    if (!i || n.cls != service) continue;
    if (slot < 0) slot = static_cast<int>(i);
    else n.planes = 0;  // Don't invalidate existing child indices.
  }
  if (slot < 0) {
    if (top == UINT64_MAX) return -1;
    slot = static_cast<int>(nodes.size());
    nodes[platform].children.push_back(slot);
    auto& n = nodes.emplace_back();
    n.parent = platform;
    n.id = ++top;
  }
  auto& n = nodes[slot];
  n.name = n.cls = service;
  n.planes = 1;
  n.chain = {service, "IOPMPowerSource", "IOService", "IORegistryEntry", "OSObject"};
  n.props = {};
  // powerd enumerates packs by class and numeric ID, even for one battery.
  // A pack is a child of the only power source, never another power source.
  for (size_t i = 1; i < nodes.size(); ++i) {
    auto& candidate = nodes[i];
    if (candidate.cls != pack_service) continue;
    if (pack < 0 && candidate.parent == slot) pack = static_cast<int>(i);
    else candidate.planes = 0;
  }
  if (pack < 0) {
    if (top == UINT64_MAX) return slot;
    pack = static_cast<int>(nodes.size());
    n.children.push_back(pack);
    auto& child = nodes.emplace_back();
    child.id = top + 1;
    child.parent = slot;
  }
  auto& child = nodes[pack];
  child.name = child.cls = pack_service;
  child.planes = 1;
  child.chain = {pack_service, "IOService", "IORegistryEntry", "OSObject"};
  child.props = {};
  return slot;
}

// Build a private dictionary per request. The source reports percentages.
// Raw pack capacities use basis points, independent of physical mAh.
template<class Value, class Sample>
Value properties(const Sample& s, bool pack = false) {
  Value result;
  if (!available(s)) return result;
  result.t = Value::kDict;
  auto text = [](const char* str) {
    Value v;
    v.t = Value::kString;
    v.s = str;
    return v;
  };
  auto flag = [](bool b) {
    Value v;
    v.t = Value::kBool;
    v.b = b;
    return v;
  };
  auto number = [](int n) {
    Value v;
    v.t = Value::kNumber;
    v.bits = 32;
    v.num = static_cast<uint64_t>(n);
    return v;
  };
  using Health = mac_hardware::BatteryHealth;
  const bool normal = s.health == Health::unknown || s.health == Health::good;
  Value data;
  data.t = Value::kDict;
  data.dict.reserve(pack ? (normal ? 9 : 4) : 1);
  data.dict.emplace_back("StateOfCharge", number(s.percent));
  if (pack) {
    // 26B131 powerd's raw estimator adds ceil(200 * 100 / design)
    // percentage points, including on first use when the Mac-specific
    // nominal estimator is unavailable. A 100-unit pack thus yields 300%
    // and trips its 150% limit. Keep all raw fields on the same scale.
    constexpr int units_per_percent = 100;
    constexpr int capacity = 100 * units_per_percent;
    result.dict.reserve(7);
    result.dict.emplace_back("IOClass", text(pack_service));
    result.dict.emplace_back("IOProviderClass", text(service));
    result.dict.emplace_back("ID", number(0));
    result.dict.emplace_back("BankCount", number(0));
    data.dict.emplace_back("RemainingCapacity", number(s.percent * units_per_percent));
    data.dict.emplace_back("MaxCapacity", number(capacity));
    data.dict.emplace_back("FullyCharged", number(s.full));
    if (normal) {
      // 26B131 powerd computes Battery Service State from this pack. It
      // rejects missing IDs, capacity ratios or cycle counts. Use a
      // non-identifying virtual pack with no simulated wear. FeatureFlags
      // bit 10 selects nominal/design capacity on Mac.
      result.dict.emplace_back("FeatureFlags", number(1 << 10));
      data.dict.emplace_back("Serial", text("iHarmonyMac-Virtual"));
      data.dict.emplace_back("DesignCapacity", number(capacity));
      data.dict.emplace_back("AppleRawMaxCapacity", number(capacity));
      data.dict.emplace_back("NominalChargeCapacity", number(capacity));
      data.dict.emplace_back("CycleCount", number(0));
    }
    result.dict.emplace_back("BatteryData", std::move(data));
    return result;
  }
  result.dict.reserve(15);
  result.dict.emplace_back("IOClass", text(service));
  result.dict.emplace_back("IOProviderClass", text("IOResources"));
  result.dict.emplace_back("IOMatchCategory", text(service));
  result.dict.emplace_back("BatteryInstalled", flag(true));
  result.dict.emplace_back("BatteryPackCount", number(1));
  result.dict.emplace_back("ExternalConnected", flag(s.external));
  result.dict.emplace_back("AppleRawExternalConnected", flag(s.external));
  const bool charging = s.external && s.charging && !s.full;
  // IOPMPowerSource distinguishes a connected adapter from one capable of
  // charging. A paused or full battery alone cannot establish that capability.
  if (!s.external || charging)
    result.dict.emplace_back("ExternalChargeCapable", flag(charging));
  result.dict.emplace_back("IsCharging", flag(charging));
  result.dict.emplace_back("FullyCharged", flag(s.full));
  // XNU IOPM.h defines BatteryHealth in the registry as kIOPMGoodValue
  // (3) or kIOPMPoorValue (1). Strings belong to IOPS user-space output.
  // Temporary temperature limits describe charging, not permanent failure.
  if (normal || s.health == Health::dead)
    result.dict.emplace_back("BatteryHealth", number(normal ? 3 : 1));
  if (s.external && !s.full && !charging && (s.health == Health::hot || s.health == Health::cold))
    result.dict.emplace_back("ChargeStatus", text(s.health == Health::hot ? "HighTemperature" : "LowTemperature"));
  // The critical-level bit is a discharge warning. Clear it on AC even
  // when the first charging sample still reports the old low percentage.
  result.dict.emplace_back("AtCriticalLevel", flag(!s.external && s.percent <= 1));
  result.dict.emplace_back("CurrentCapacity", number(s.percent));
  result.dict.emplace_back("MaxCapacity", number(100));
  result.dict.emplace_back("BatteryData", std::move(data));
  return result;
}
}  // namespace idroid::mac_battery
