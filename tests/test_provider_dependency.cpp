// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_provider_dependency.h"
#include <atomic>
#include <cassert>
#include <cstdio>

int main() {
  using namespace idroid::provider_dependency;
  constexpr auto proxy="/usr/libexec/xpcproxy";
  constexpr auto job="com.apple.assetsubscriptiond";
  const auto* edge=find(1,proxy,job);
  assert(edge && !find(2,proxy,job) && !find(1,"/bin/sh",job));
  assert(!find(1,proxy,nullptr) && !find(1,proxy,"com.apple.assetsubscriptiond.extra"));
  struct Process {
    bool used{},exited{},gui_client{},desktop_provider{};
    int pid{},ppid=1,host_pid=45,start_ticks=12;
    struct { unsigned euid=501; } cred;
    std::atomic<unsigned> audit{100003},execs{1};
    const char* path="";
  } table[4];
  auto& owner=table[0];
  owner.used=owner.gui_client=true;
  owner.pid=285;
  auto& service=table[1];
  service.used=service.desktop_provider=true;
  service.pid=288;
  service.path=edge->provider;
  struct { unsigned live=169, measured=169, kib=4023932; } sample;
  Window policy{};
  auto take=[&](int slot=2,bool room=true) {
    return policy.claim(*edge,table,&owner,slot,room,sample);
  };
  assert(take(-1)<0 && take(1)<0 && take(4)<0 && take(2,false)<0);
  --sample.measured; assert(take()<0); ++sample.measured;
  sample.kib=3968*1024; assert(take()<0); --sample.kib;
  service.exited=true; assert(take()<0); service.exited=false;
  ++service.audit; assert(take()<0); --service.audit;
  ++service.execs; assert(take()<0); --service.execs;
  service.path="/bin/sh"; assert(take()<0); service.path=edge->provider;
  service.desktop_provider=false; assert(take()<0); service.desktop_provider=true;
  owner.exited=true; assert(take()<0); owner.exited=false;
  assert(take()==2 && take()<0);
  ++owner.pid; assert(take()==2); --owner.pid; assert(take()<0);
  idroid::pressure::DesktopUsage::configure_for_ram(32ull<<20);
  owner.pid+=2;
  sample.live=sample.measured=233;
  sample.kib=(3968+3584)*1024;
  assert(take()<0);
  --sample.kib;
  assert(take()==2);
  idroid::pressure::DesktopUsage::reset_runtime_limits();
  puts("Provider dependency identity, lifetime, pressure and ordinary slot tests passed");
}
