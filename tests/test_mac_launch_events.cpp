// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_launch_events.h"
#include "mac_launch_jobs.h"
#include <cassert>
#include <set>

namespace events = idroid::launch_events;

int main() {
  using namespace std::literals;
  using idroid::pane_dependency::omit_desktop_job;
  std::string_view prior;
  std::set<size_t> offsets;
  unsigned binary = 0, xml = 0;
  for (const auto& e : events::entries) {
    const std::string_view path = e.path;
    assert(path > prior && events::find(path) == &e);
    assert(!events::find(std::string(path) + ".bak"));
    prior = path;
    assert(e.cache.width == 4 && e.cache.end_or_slot < e.cache.count && e.cache.count < 15);
    assert(offsets.insert(e.cache.offset).second);
    assert(std::strlen(e.original) == 64 && std::strlen(e.projected) == 64);
    const auto file = path.substr(path.rfind('/')+1);
    const bool daemon = path.starts_with("/System/Library/LaunchDaemons/");
    assert(!idroid::launch_demand::provider(file,daemon));
    assert(!omit_desktop_job(file,daemon,true));
    if (e.file.width) ++binary;
    else ++xml;
  }
  assert(binary && xml);
  for (auto job : {"LaunchAgents/com.apple.Safari.SafeBrowsing.Service",
                   "LaunchAgents/com.apple.webprivacyd", "LaunchDaemons/com.apple.biometrickitd"})
    assert(events::find("/System/Library/"s + job + ".plist"));
  for (auto job : {"LaunchAgents/com.apple.Finder", "LaunchAgents/com.apple.wifi.WiFiAgent",
                   "LaunchDaemons/com.apple.powerd", "LaunchDaemons/com.apple.apsd",
                   "LaunchAgents/com.apple.accountsd", "LaunchDaemons/com.apple.securityd"})
    assert(!events::find("/System/Library/"s + job + ".plist"));

  for (unsigned width : {1u,2u,4u}) {
    std::string raw = "bplist00\xd3";
    for (char c : "ABCabc"sv) raw.append(width,c);
    raw += "END";
    events::Edit remove{8,1,3,static_cast<uint8_t>(width)};
    std::string data = raw;
    assert(remove.apply(data));
    assert(data == "bplist00\xd2"s + std::string(width,'A') + std::string(width,'C') +
                   std::string(width,'a') + std::string(width,'c') + std::string(2*width,0) + "END");
    assert(!remove.apply(data));
    data = raw.substr(0, raw.size()-4);
    assert(!remove.apply(data));
    data = raw;
    remove.width = 3;
    assert(!remove.apply(data) && data == raw);
  }

  std::string xml_pair = "<key>LaunchEvents</key><dict/> ";
  const std::string source = "xml" + xml_pair + "rest";
  events::Entry test{"fixture","input","output",{3,static_cast<uint32_t>(3+xml_pair.size()),0,0},{}};
  auto verify = [&](const std::string& b, std::string_view hash) {
    return (hash == "input" && b == source) ||
           (hash == "output" && b == "xml" + std::string(xml_pair.size(),' ') + "rest");
  };
  auto buf = source;
  assert(events::project(test,buf,verify));
  assert(!events::project(test,buf,verify));
  buf = source;
  test.file.offset = 4;
  assert(!test.file.apply(buf) && buf == source);

  // Rehearse an entire cache with real, nonoverlapping job locations.
  std::string cache = "bplist00";
  for (const auto& e : events::entries) {
    size_t end = e.cache.offset + 1 + e.cache.count * 8;
    if (end > cache.size()) cache.resize(end, 'x');
    cache[e.cache.offset] = static_cast<char>(0xd0 + e.cache.count);
  }
  const auto before = cache;
  unsigned visits = 0;
  auto stage = [&](const events::Entry&) { ++visits; return true; };
  auto check = [&](const std::string& data, std::string_view digest) {
    if (digest == idroid::launch_demand::cache.projected) return data == before;
    if (digest != events::cache_digest) return false;
    for (const auto& e : events::entries)
      if (data[e.cache.offset] != static_cast<char>(0xd0 + e.cache.count - 1)) return false;
    return true;
  };
  assert(!events::prepare(cache,stage,[](auto&,auto) { return false; }) && !visits);
  assert(!events::prepare(cache,[](auto& e) { return &e != &std::end(events::entries)[-1]; },check));
  assert(cache == before);
  assert(!events::prepare(cache,stage,[&](auto& data, auto) { return data == before; }));
  assert(cache == before && visits == std::size(events::entries));
  assert(events::prepare(cache,stage,check));
  assert(cache.size() == before.size() && cache != before);
}
