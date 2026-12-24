// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <string_view>

// Developer web trial only. These are aggregate observations of Mach messages,
// not HTTP requests, completed RPCs or a source of scheduling decisions.
namespace idroid::web_flow {
enum Role : uint8_t {
  Other, Manager, Browser, ViewTest, SessionTest, Content, Network, GPU, SSO,
  Proxy, URLSession, Trust, NetworkHelper, Count
};
static_assert(Count<=16);
constexpr Role role(std::string_view name) {
  constexpr std::string_view names[]={"","launchd","Safari","webcheck","minecheck",
    "com.apple.WebKit.WebContent","com.apple.WebKit.Networking","com.apple.WebKit.GPU",
    "AppSSOAgent","networkserviceproxy","nsurlsessiond","trustd","nehelper"};
  static_assert(sizeof(names)/sizeof(*names)==Count);
  for (unsigned i=1;i<Count;++i) if (name==names[i]) return Role(i);
  return Other;
}
struct Edge {
  uint16_t queued, taken;
  static void add(uint16_t& count) { if (count!=UINT16_MAX) ++count; }
};
struct Sample {
  Edge edges[Count][Count];
  unsigned run, interval;
  Role origin;
};
struct Traffic {
  // Protected by the existing IPC lock. No clocks, heap or logging in the
  // send/receive path. The tag occupies one padding byte of the host Msg.
  Sample data;
  unsigned remaining;
  void start(Role origin) {
    if (origin!=Browser && origin!=ViewTest && origin!=SessionTest && origin!=SSO) return;
    if (data.run>=15) { remaining=0; return; }
    const auto next=data.run+1;
    data={};
    data.run=next;
    data.origin=origin;
    remaining=origin==Browser ? 24 : 8;
  }
  static bool tracked(Role from,Role to) {
    return from<Count && to<Count &&
           ((from>=Browser && from<=SSO) || (to>=Browser && to<=SSO));
  }
  uint8_t push(Role from,Role to) {
    if (!remaining || from>=Count || to>=Count) return 0;
    if (tracked(from,to)) Edge::add(data.edges[from][to].queued);
    // A receive right can move from launchd to a service before dequeue.
    // Keep the original sender role, record the actual receiver at take.
    return uint8_t((data.run<<4)|unsigned(from));
  }
  void take(uint8_t tag,Role to) {
    if (!remaining || unsigned(tag>>4)!=data.run) return;
    const auto from=Role(tag&15);
    if (tracked(from,to)) Edge::add(data.edges[from][to].taken);
  }
  bool drain(Sample& out) {
    if (!remaining) return false;
    --remaining;
    ++data.interval;
    out=data;
    for (auto& row:data.edges) for (auto& edge:row) edge={};
    return true;
  }
};
static_assert(sizeof(Traffic)<1024);
}
