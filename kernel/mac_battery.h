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

template<class Sample>
bool available(const Sample& s) { return s.percent >= 0 && s.percent <= 100; }

// Called once, before the registry is made visible. Reuse a supplied service
// without importing the firmware generator's example capacities or serial.
template<class Nodes>
int prepare(Nodes& nodes) {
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
    n.id = top + 1;
  }
  auto& n = nodes[slot];
  n.name = n.cls = service;
  n.planes = 1;
  n.chain = {service, "IOPMPowerSource", "IOService", "IORegistryEntry", "OSObject"};
  n.props = {};
  return slot;
}

// Build a private dictionary per request. A qualitative health reading
// supplies neither capacity in mAh nor the measurements for powerd's
// separate service recommendation.
template<class Value, class Sample>
Value properties(const Sample& s) {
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
  Value data;
  data.t = Value::kDict;
  data.dict.emplace_back("StateOfCharge", number(s.percent));
  result.dict.reserve(14);
  result.dict.emplace_back("IOClass", text(service));
  result.dict.emplace_back("IOProviderClass", text("IOResources"));
  result.dict.emplace_back("IOMatchCategory", text(service));
  result.dict.emplace_back("BatteryInstalled", flag(true));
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
  using Health = mac_hardware::BatteryHealth;
  if (s.health == Health::good || s.health == Health::dead)
    result.dict.emplace_back("BatteryHealth", number(s.health == Health::good ? 3 : 1));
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
