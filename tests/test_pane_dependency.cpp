// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_pane_dependency.h"
#include "mac_task_memory.h"
#include <atomic>
#include <cassert>
#include <cstdio>

static constexpr uint64_t tick=20125000000ull;

struct MigrationDemand {
  static constexpr uint64_t interval=20000000000ull;
  struct { int pid,slot; uint64_t time; } recent[1]={{17,0,tick}};
  static bool application_image(std::string_view path) { return path=="/Applications/Test.app/Contents/MacOS/Test"; }
};

static void check_migration() {
  {
    using idroid::pane_dependency::defer_store_update;
    using idroid::pressure::DesktopUsage;
    struct Job {
      bool used=true,exited=false,store_update=true;
      std::atomic<unsigned> execs{1};
    } jobs[2]{};
    DesktopUsage usage{2560ull<<10,148,148,0,tick};
    DesktopUsage::configure_for_ram(24ull<<20);
    auto blocked=[&] { return defer_store_update(jobs,usage,tick,false); };
    assert(blocked() && !defer_store_update(jobs,usage,tick,true));
    assert(!defer_store_update(jobs,usage,tick+2000000000ull,false));
    jobs[0].exited=true; assert(!blocked()); jobs[0].exited=false;
    jobs[0].store_update=false; assert(!blocked()); jobs[0].store_update=true;
    jobs[0].execs=2; assert(!blocked()); jobs[0].execs=0;
    assert(blocked()); // one new xpcproxy and one running instance
    --usage.measured; assert(!blocked()); ++usage.measured;
    --usage.kib; assert(!blocked()); ++usage.kib;
    DesktopUsage::configure_for_ram(32ull<<20);
    assert(!blocked());
    DesktopUsage::reset_runtime_limits();
  }
  using idroid::pane_dependency::omit_container_idle_job;
  static_assert(omit_container_idle_job("com.apple.revisiond.plist",true));
  static_assert(!omit_container_idle_job("com.apple.revisiond.plist",false));
  static_assert(!omit_container_idle_job("com.apple.swcd.plist",false));
  static_assert(!omit_container_idle_job("com.apple.swcd.plist",true));
  static_assert(!omit_container_idle_job("com.apple.swcd.plist.disabled",false));
  for (auto file:{"com.apple.ManagedClient.plist","com.apple.backgroundtaskmanagementd.plist",
                  "com.apple.backgroundtaskmanagement.agent.plist","com.apple.AirPlayXPCHelper.plist",
                  "com.apple.metadata.mds.plist","com.apple.FileProvider.plist"})
    assert(!omit_container_idle_job(file,true) && !omit_container_idle_job(file,false));
  using idroid::pane_dependency::AppWindow;
  idroid::pressure::DesktopUsage::configure_for_ram(32ull<<20);
  assert(AppWindow::task_limit(174)==238 && AppWindow::mem_limit(4608ull<<10)==(8192ull<<10));
  idroid::pressure::DesktopUsage::reset_runtime_limits();
  using idroid::pane_dependency::ContainerLaunch;
  using Ledger=idroid::task_memory::ServiceBudget<3>;
  struct P {
    bool used{},exited{},gui_client{true};
    int pid=17,ppid=1,host_pid=101;
    uint64_t start_ticks=9;
    struct { unsigned euid=501; } cred;
    const char* path="/Applications/Test.app/Contents/MacOS/Test";
    std::atomic<uint32_t> execs{1};
  } p[3]{};
  p[0].used=true;
  Ledger ledger{};
  MigrationDemand demand;
  ContainerLaunch gate;
  idroid::pressure::DesktopUsage usage{4500ull<<10,177,177,108u<<10};
  auto claim=[&](unsigned spare=640,int ordinary=1) {
    return gate.claim(p,demand,ledger,usage,tick,spare,ordinary,2);
  };
  assert(claim()<0); // no identity yet
  ledger.data[0]={Ledger::key(p[0]),tick,32000,false};
  p[0].pid=18; assert(claim()<0); p[0].pid=17;
  p[0].cred.euid=0; assert(claim()<0); p[0].cred.euid=501;
  p[0].exited=true; assert(claim()<0); p[0].exited=false;
  demand.recent[0].time=tick-MigrationDemand::interval-1; assert(claim()<0);
  demand.recent[0].time=tick;
  assert(claim(331)<0 && claim(332)==1 && claim()<0);
  gate={};
  usage.measured=176;
  assert(claim()<0);
  ledger.data[0].time=tick-Ledger::lifetime;
  ledger.data[0].kib=131073; assert(claim()<0);
  ledger.data[0].kib=131072;
  assert(!usage.fits_launch(640,352));
  assert(claim(459)<0 && claim(460,-1)==2);
  gate={};
  usage.kib=(4660ull<<10)+1; assert(claim()<0);
  --usage.kib;
  ++p[0].start_ticks; assert(claim()<0); --p[0].start_ticks;
  p[2].used=true; assert(claim(640,-1)<0); p[2].used=false;
  assert(claim()==1);
  gate={};
  ledger.data[0].time=tick;
  usage={4500ull<<10,179,179,0};
  assert(claim()<0);
  idroid::pressure::DesktopUsage::configure_for_ram(32ull<<20);
  usage={8000ull<<10,243,243,0};
  assert(claim()<0);
  usage.live=usage.measured=242;
  assert(claim()==1);
  idroid::pressure::DesktopUsage::reset_runtime_limits();
}

int main() {
  check_migration();
  using namespace idroid::pane_dependency;
  auto match=[](const char* data,size_t n) {
    return endpoint(reinterpret_cast<const uint8_t*>(data),n);
  };
  const char label[]="com.apple.cache_delete";
  const char service[]="key\0com.apple.cache_delete.public";
  const char both[]="com.apple.cache_delete\0com.apple.cache_delete.public";
  assert(match(label,sizeof label)==Cache && match(service,sizeof service)==Cache);
  auto application=[&](const char* text,size_t size) {
    return endpoint(reinterpret_cast<const uint8_t*>(text),size,true);
  };
  assert(application(service,sizeof service)==Cache && !application(label,sizeof label));
  assert(!application(both,sizeof both) && !application(service,sizeof service-1));
  auto gui=[&](std::string_view image,const char* text,size_t size) {
    return endpoint(reinterpret_cast<const uint8_t*>(text),size,true,image);
  };
  assert(gui(finder,label,sizeof label)==Cache && gui(finder,service,sizeof service)==Cache);
  assert(!gui(finder,both,sizeof both) && !gui(finder,label,sizeof label-1));
  assert(!gui(control_center,label,sizeof label) && gui(control_center,service,sizeof service)==Cache);
  assert(!gui("/Applications/Finder.app/Contents/MacOS/Finder",label,sizeof label));
  assert(matches_client(Cache,true) && matches_client(Cache,false) && desktop_service(Cache));
  assert(!matches_client(Manager,true) && !matches_client(Calendar,false));
  assert(route_to_app(Cache,32,33) && !route_to_app(Cache,33,33) && !route_to_app(Cache,0,33));
  for (unsigned i=1;i<Count;++i) {
    assert(job(catalog[i].label)==i && !catalog[i].endpoints[0].empty());
    for (auto name:catalog[i].endpoints)
      if (!name.empty()) assert(match(name.data(),name.size()+1)==i);
  }
  assert(interface_name("com.apple.aps.remindd")==Unknown);
  assert(interface_name("com.apple.ap.adprivacyd.idmanager")==AdPrivacy);
  assert(interface_name("com.apple.AdSheetPhone.push")==Unknown);
  assert(interface_name("com.apple.synapse.backlink-service")==ContentLinks);
  assert(interface_name("com.apple.geod")==GeoUser);
  assert(interface_name("com.apple.geod.cachedelete")==Unknown);
  {
    auto lookup=[](std::string_view name,std::string_view path,bool app=true) {
      return endpoint(reinterpret_cast<const uint8_t*>(name.data()),name.size()+1,app,path);
    };
    assert(job("com.apple.GamePolicyAgent")==ChessPolicy);
    assert(job("com.apple.gamed")==ChessGame);
    assert(job("com.apple.CallHistoryPluginHelper")==CallHistory);
    for (auto kind:{ChessPolicy,ChessGame,CallHistory}) {
      const auto port=catalog[kind].endpoints[0];
      assert(!desktop_service(kind) && !process_service(kind) && !catalog[kind].restore);
      assert(queued_provider(kind) && !matches_client(kind,false));
      assert(lookup(port,maps_app)==Unknown && lookup(port,finder)==Unknown);
      assert(lookup(port,"/Applications/Chess.app/Contents/MacOS/Chess")==Unknown);
      assert(lookup(port,"/System/Applications/Chess.app/Contents/MacOS/Helper")==Unknown);
      assert(lookup(port,chess_app,false)==Unknown && lookup(port,phone_app,false)==Unknown);
      assert(lookup(port,chess_app)==(kind==CallHistory ? Unknown : kind));
      for (auto app:{facetime_app,phone_app})
        assert(lookup(port,app)==(kind==CallHistory ? kind : Unknown));
    }
    for (auto name:{"com.apple.GamePolicyAgent", "com.apple.gamepolicyd.app",
                   "com.apple.gamed.aps", "com.apple.aps.gamed.CK", "com.apple.gamed.apsdev",
                   "com.apple.usernotifications.delegate.com.apple.gamecenter",
                   "com.apple.CallHistorySyncHelper", "com.apple.callhistoryd.service",
                   "com.apple.videoconference.camera", "com.apple.callkit.service"})
      assert(!interface_name(name));
    const char mixed[]="com.apple.gamed\0com.apple.geod";
    assert(endpoint(reinterpret_cast<const uint8_t*>(mixed),sizeof mixed,true,maps_app)==GeoUser);
    assert(endpoint(reinterpret_cast<const uint8_t*>(mixed),sizeof mixed,true,chess_app)==Unknown);
  }
  assert(job("com.apple.geoanalyticsd")==GeoAnalytics);
  assert(!discover("com.apple.geoanalyticsd.plist") && !desktop_service(GeoAnalytics));
  assert(user_provider(GeoAnalytics) && queued_provider(GeoAnalytics));
  assert(interface_name("com.apple.geoanalyticsd.extra")==Unknown);
  const char geo[]="com.apple.geoanalyticsd";
  assert(gui(maps_app,geo,sizeof geo)==GeoAnalytics && !gui(phone_app,geo,sizeof geo));
  for (auto kind:{MapsSync,GeoAnalytics,Sysmond,ChessPolicy,ChessGame,CallHistory})
    assert(check_first_message(kind) && queued_provider(kind));
  for (auto kind:{Unknown,GeoUser,ContentLinks,SpotlightIndex,AdPrivacy,Notifications,Calendar})
    assert(!check_first_message(kind));
  assert(job("com.apple.Maps.mapssyncd")==MapsSync);
  assert(user_provider(MapsSync) && !desktop_service(MapsSync));
  assert(!interface_name("com.apple.aps.mapssyncd"));
  assert(!interface_name("com.apple.Maps.mapspushd"));
  for (auto ep:{"com.apple.Maps.MapsSync.cache", "com.apple.Maps.MapsSync.service",
                "com.apple.Maps.MapsSync.store", "com.apple.Maps.MapsSync.xpc"}) {
    const auto* ptr=reinterpret_cast<const uint8_t*>(ep);
    const auto count=std::string_view(ep).size()+1;
    assert(endpoint(ptr,count,true,maps_app)==MapsSync);
    assert(endpoint(ptr,count,true,calendar_app)==Unknown);
    assert(!matches_client(MapsSync,false));
  }
  assert(interface_name("com.apple.donotdisturb.service.non-launching")==Unknown);
  assert(interface_name("com.apple.CalendarAgent")==Calendar);
  assert(interface_name("com.apple.MobileTimer.timerserver")==Timers);
  assert(interface_name("com.apple.remindd.userInteractive")==Reminders);
  assert(interface_name("com.apple.quicklook.ThumbnailsAgent")==Thumbnails);
  assert(interface_name("com.apple.quicklook.ThumbnailsAgent.CacheDelete")==Unknown);
  assert(interface_name("com.apple.SafariPlatformSupport.Helper")==SafariPlatform);
  assert(!desktop_service(SafariPlatform) && !discover("com.apple.SafariPlatformSupport.Helper.plist"));
  assert(job("com.apple.sysmond")==Sysmond && interface_name("com.apple.sysmond")==Sysmond);
  assert(!desktop_service(Sysmond) && !process_service(Sysmond) && !discover("com.apple.sysmond.plist"));
  const auto monitor=reinterpret_cast<const uint8_t*>("com.apple.sysmond");
  assert(endpoint(monitor,sizeof("com.apple.sysmond"),true,activity_monitor)==Sysmond);
  assert(!endpoint(monitor,sizeof("com.apple.sysmond"),true,finder));
  assert(!matches_client(Sysmond,false));
  assert(interface_name("com.apple.SetStoreUpdateService")==SetStoreUpdate);
  assert(process_service(SetStoreUpdate) && !desktop_service(SetStoreUpdate));
  assert(!discover("com.apple.SetStoreUpdateService.plist") && SetStoreUpdate==23);
  assert(app_service(AuthenticationAgent) && !desktop_service(AuthenticationAgent));
  assert(interface_name("com.apple.devicecheckd")==DeviceCheck && !process_service(DeviceCheck));
  assert(!desktop_service(DeviceCheck) && !discover("com.apple.devicecheckd.plist"));
  assert(interface_name("com.apple.devicecheckd.extra")==Unknown);
  assert(!app_service(StorageKit) && !desktop_service(StorageKit));
  assert(interface_name("com.apple.LocalAuthentication.ap2")==AuthenticationAgent);
  assert(interface_name("com.apple.CoreAuthentication.daemon")==Unknown);
  assert(interface_name("com.apple.storagekitd.dm")==StorageKit);
  assert(job("com.apple.communicationtrustd")==CommunicationTrust);
  assert(app_service(CommunicationTrust) && !desktop_service(CommunicationTrust));
  assert(!discover("com.apple.communicationtrustd.plist"));
  assert(interface_name("com.apple.communicationtrustd.service")==CommunicationTrust);
  assert(interface_name("com.apple.SensitiveContentAnalysis.analysishistory")==Unknown);
  assert(interface_name("com.apple.spotlight.SearchAgent")==Unknown);
  assert(job("com.apple.corespotlightd")==SpotlightIndex);
  assert(!discover("com.apple.corespotlightd.plist") && !desktop_service(SpotlightIndex));
  assert(interface_name("com.apple.spotlight.IndexAgent")==SpotlightIndex);
  assert(interface_name("com.apple.spotlight.IndexDelegateAgent")==Unknown);
  assert(interface_name("com.apple.corespotlightd.cachedelete")==Unknown);
  assert(!job("com.apple.cache_delete.public"));
  const char accounts[]="com.apple.xpc.amsaccountsd";
  const char ids[]="com.apple.amsprivateidentifiers";
  const char not_endpoint[]="com.apple.amsaccountsd";
  assert(match(accounts,sizeof accounts)==MediaAccounts && match(ids,sizeof ids)==MediaAccounts);
  assert(!match(not_endpoint,sizeof not_endpoint) && !job(accounts) && job(not_endpoint)==MediaAccounts);
  assert(!match(label,sizeof label-1) && !match(both,sizeof both) && !match(nullptr,0));
  assert(!match("xcom.apple.cache_delete",24) && !match(label,1025));
  Lookup request{123,2,3,4};
  assert(!request.consume(123,1,3,4) && request.consume(123,2,3,4));
  assert(!request.consume(123,2,3,4));
  for (unsigned i=0;i<3;++i) {
    request={123,2,3,4};
    assert(!request.consume(123+(i==0),2,3+(i==1),4+(i==2)));
    assert(!request.consume(123,2,3,4));
  }
  {
    PendingLookups q{};
    q.remember(Reminders,{123,5,3,4,false,true});
    q.remember(Reminders,{123,6,1,2});
    auto interactive=q.consume(123,6,1,2);
    auto normal=q.consume(123,5,3,4);
    assert(interactive.kind==Reminders && !interactive.request.desktop_local);
    assert(normal.kind==Reminders && normal.request.desktop_local);
    assert(!q.consume(123,6,1,2).kind);
    q.remember(Calendar,{123,5,3,4});
    q.remember(Reminders,{123,5,3,4});
    assert(!q.consume(123,5,3,4).kind);
    q.remember(Calendar,{123,5,3,4});
    q.remember(Reminders,{123,5,4,1});
    assert(q.consume(123,5,4,1).kind==Reminders);
    for (unsigned i=1;i<=33;++i) q.remember(Timers,{123,i,4,1});
    assert(!q.consume(123,1,4,1).kind && q.consume(123,33,4,1).kind==Timers);
  }
  struct Descriptor { unsigned type=0,right=16,port=2,incarnation=17; } receive;
  struct Message {
    int sender_pid=33;
    unsigned sender_uid=501,sender_asid=81,ndesc=1;
    Descriptor* descs;
    Message* next{};
  } msg{33,501,81,1,&receive};
  struct Table {
    struct Task { bool used=true; uint64_t identity=123; int pid=33; } tasks[3];
    struct Port {
      bool used=true,alive=true;
      int recv_task=-1;
      unsigned incarnation=17,receiver_epoch=5;
      Message* head=nullptr;
    } ports[4];
  } ipc{};
  auto& service_port=ipc.ports[1];
  service_port.recv_task=0;
  service_port.head=&msg;
  Binding edge{123,1,1,17,5,222};
  const auto sender=edge.queued(ipc,0);
  assert(sender.pid==33 && sender.task==1 && sender.session==81 && sender.bound_ns==222);
  {
    // Pro S: launchd sees MapsSync's empty channel less than a
    // millisecond before the message. One observation per binding.
    Binding links[2]{edge};
    Message work{33,501,81,0,nullptr};
    auto begin=[&](uint64_t now=223) { return FirstMessage::snapshot(ipc,0,links,now,true); };
    assert(!begin(221).pid && !begin(223+FirstMessage::fresh_ns).pid);
    assert(!service_client(ipc,0,links,223,GeoAnalytics).pid);
    const auto wait=begin();
    assert(wait.pid==33 && !begin().pid);
    auto finish=[&](uint64_t now=1000223) { return wait.finish(ipc,0,links,now); };
    assert(!finish().pid);
    ipc.ports[2].head=&work;
    const auto ready=finish();
    assert(ready.pid==33 && ready.bound_ns==222 && ready.work==wait.link);
    assert(service_client(ipc,0,links,1000223,GeoAnalytics).work==ready.work);
    assert(!finish(223+FirstMessage::fresh_ns).pid);
    ++work.sender_uid; assert(!finish().pid); --work.sender_uid;
    ++work.sender_asid; assert(!finish().pid); --work.sender_asid;
    ++work.sender_pid; assert(!finish().pid); --work.sender_pid;
    ++ipc.ports[2].receiver_epoch; assert(!finish().pid); --ipc.ports[2].receiver_epoch;
    ++links[0].bound_ns; assert(!finish().pid); --links[0].bound_ns;
    // Even another valid queued message may not replace the old channel.
    ++receive.incarnation; ++ipc.ports[2].incarnation;
    assert(!finish().pid);
    --receive.incarnation; --ipc.ports[2].incarnation;
    ++ipc.tasks[1].identity; ++links[0].identity;
    assert(!finish().pid);
    --ipc.tasks[1].identity; --links[0].identity;
    ++msg.sender_asid; ++work.sender_asid;
    assert(!finish().pid);
    --msg.sender_asid; --work.sender_asid;
    Message other=msg;
    msg.next=&other;
    assert(!finish().pid);
    links[0]=edge;
    ipc.ports[2].head=nullptr;
    assert(!begin().pid);
    msg.next=nullptr;
    ipc.ports[2].head=&work;
    assert(!begin().pid);
    ipc.ports[2].head=nullptr;
    links[1]=edge;
    assert(!begin().pid);
    links[1]={};
    service_port.head=nullptr;
    assert(!begin().pid);
    service_port.head=&msg;
    assert(begin().pid==33);
  }
  {
    // A later lookup of the normal port must not hide a queued
    // interactive request. Both can subsequently have work in flight.
    Binding links[4]{};
    remember_binding(links,edge);
    remember_binding(links,{123,1,3,17,5,224});
    ipc.ports[3].recv_task=0;
    auto queued=[&]{return unique_client(ipc,0,links,1000);};
    assert(queued().pid==33 && queued().bound_ns==222);
    Message other{33,501,81,1,&receive};
    ipc.ports[3].head=&other;
    assert(queued().pid==33 && queued().bound_ns==222);
    ++other.sender_asid; assert(!queued().pid); --other.sender_asid;
    ++service_port.receiver_epoch;
    assert(queued().pid==33 && queued().bound_ns==224);
    --service_port.receiver_epoch;
    remember_binding(links,{123,1,3,17,5,225});
    assert(links[1].bound_ns==225 && !links[2].identity);
    remember_binding(links,{130,5,3,17,5,227});
    assert(links[0].identity==123 && links[2].identity==130);
    remember_binding(links,{131,6,1,17,5,226});
    remember_binding(links,{132,7,1,17,5,228});
    assert(links[0].identity==132 && links[1].identity==123);
    ipc.ports[3].head=nullptr;
  }
  {
    Binding index[]{edge};
    Message work{33,501,81,0,nullptr};
    auto queue=[&](uint64_t now=222){return unique_client(ipc,0,index,now,true).pid;};
    auto sysmond=[&]{return service_client(ipc,0,index,223,Sysmond);};
    assert(!sysmond().pid);
    assert(!queue());
    ipc.ports[2].head=&work;
    assert(sysmond().pid==33 && sysmond().work.identity==123 && sysmond().work.channel==2);
    assert(queue()==33 && !queue(223+desktop_cache_ns));
    auto active=[&]{return service_client(ipc,0,index,223+desktop_cache_ns,Calendar).work;};
    assert((active()==QueuedWork{123,1,17,5,2,17}));
    index[0].desktop_local=true; assert(!active().identity); index[0].desktop_local=false;
    ++work.sender_uid; assert(!active().identity); --work.sender_uid;
    ++work.sender_pid; assert(!queue()); --work.sender_pid;
    ++work.sender_uid; assert(!queue()); --work.sender_uid;
    ++work.sender_asid; assert(!queue()); --work.sender_asid;
    ipc.ports[2].head=nullptr;
    assert(!active().identity);
  }
  {
    ipc.tasks[2]={true,124,34};
    const auto last=edge.bound_ns+desktop_cache_ns;
    Binding pair[]={edge,{124,2,1,17,5,last}};
    Message second{34,501,81,1,&receive};
    msg.next=&second;
    auto candidate=[&](uint64_t now){return unique_client(ipc,0,pair,now).pid;};
    assert(!candidate(last+1)); // Non-desktop policies have independent expiry.
    {
      auto choose=[&](Service kind){return service_client(ipc,0,pair,last,kind).pid;};
      assert(!choose(Reminders) && !choose(AdPrivacy) && !choose(MapsSync));
      Message work{34,501,81,0,nullptr};
      ipc.ports[2].head=&work;
      assert(choose(Reminders)==34 && choose(Calendar)==34 && choose(Timers)==34);
      assert(!choose(AuthenticationAgent) && !choose(SetStoreUpdate));
      assert(choose(MapsSync)==34);
      for (auto kind:{ChessPolicy,ChessGame,CallHistory}) {
        assert(choose(kind)==34);
        ++work.sender_pid; assert(!choose(kind)); --work.sender_pid;
        ++work.sender_asid; assert(!choose(kind)); --work.sender_asid;
        ipc.ports[2].head=nullptr; assert(!choose(kind)); ipc.ports[2].head=&work;
      }
      ++msg.sender_asid; assert(!choose(Reminders)); --msg.sender_asid;
      ++work.sender_pid; assert(!choose(Reminders)); --work.sender_pid;
      Descriptor channel=receive;
      channel.port=3;
      second.descs=&channel;
      Message first_work{33,501,81,0,nullptr};
      ipc.ports[2].head=&first_work;
      ipc.ports[3].recv_task=-1;
      ipc.ports[3].head=&work;
      assert(choose(Reminders)==34 && !choose(GeoUser) && !choose(MapsSync));
      pair[0].bound_ns=last; assert(!choose(Reminders));
      pair[0]=edge;
      ipc.ports[2].head=ipc.ports[3].head=nullptr;
      second.descs=&receive;
    }
    pair[0].desktop_cache=true;
    assert(!candidate(0) && !candidate(221) && !candidate(last));
    assert(candidate(last+1)==34);
    pair[0].desktop_cache=false;
    pair[0].desktop_local=true;
    assert(!candidate(last) && candidate(last+1)==34);
    pair[1].bound_ns=edge.bound_ns;
    assert(!candidate(last+1));
    pair[1].bound_ns=last;
    msg.next=nullptr;
    assert(candidate(last+1)==33); // desktop-only work was not discarded
    msg.next=&second;
    pair[0].desktop_local=false;
    pair[0].desktop_cache=true;
    ++ipc.tasks[2].identity; assert(!candidate(last+1)); --ipc.tasks[2].identity;
    msg.next=nullptr;
    assert(candidate(last)==33 && !candidate(last+1));
    CalendarActivity activity;
    Binding direct[2]{};
    auto route=[&](uint64_t now=222){return trust_client(ipc,0,direct,edge,activity,now);};
    assert(!route().pid);
    activity.sent(124,2,123,82,220);
    activity.sent(124,2,123,81,223);
    assert(!route().pid);
    activity.sent(124,2,123,81,219);
    assert(route().pid==34 && route().via_pid==33 && route().sent_ns==219);
    assert(!route(221).pid && !route(1000000223ull).pid);
    ++ipc.tasks[2].identity; assert(!route().pid); --ipc.tasks[2].identity;
    ++service_port.receiver_epoch; assert(!route().pid); --service_port.receiver_epoch;
    direct[0]=edge;
    assert(route().pid==33 && !route().via_pid);
    direct[1]=pair[1];
    msg.next=&second;
    assert(!route().pid);
    msg.next=nullptr;
  }
  auto absent=[&]{assert(!edge.queued(ipc,0).pid);};
  ++ipc.tasks[1].identity; absent(); --ipc.tasks[1].identity;
  ++service_port.receiver_epoch; absent(); --service_port.receiver_epoch;
  ++service_port.incarnation; absent(); --service_port.incarnation;
  ++msg.sender_pid; absent(); --msg.sender_pid;
  ++receive.incarnation; absent(); --receive.incarnation;
  ++receive.right; absent(); --receive.right;
  ipc.ports[2].recv_task=1; absent(); ipc.ports[2].recv_task=-1;
  service_port.head=nullptr; absent();
  struct Audit { struct { unsigned session=81; } info; } audit;
  struct Proc {
    bool used{},exited{},gui_client{};
    int pid{},ppid=1,host_pid=52,task=1;
    uint64_t start_ticks=42;
    unsigned coalition[2]{1,9};
    struct { unsigned euid=501; } cred;
    std::atomic<Audit*> audit{};
    std::atomic<unsigned> execs{1};
    const char* path="/System/Library/ExtensionKit/Extensions/Pane.appex/Contents/MacOS/Pane";
  } p[12]{};
  struct { struct { int pid=33,slot=1; uint64_t time=1; } pane; int pane_owner=32; } clients;
  struct { unsigned measured=154,live=154,kib=4400000; int gap_pid{}; } usage;
  p[0].used=p[1].used=p[0].gui_client=true;
  p[0].pid=32; p[1].pid=33; p[0].audit=&audit; p[1].audit=&audit;
  Window window;
  {
    DiskWindow disk;
    auto saved=usage;
    const auto path=p[1].path;
    Caller client{33,1,81,100};
    auto request=[&](uint64_t now=tick,int slot=2,bool room=true,unsigned spare=128,uint64_t pending=0) {
      return disk.claim(client,p,&p[1],now,slot,room,usage,spare,pending);
    };
    usage.kib=3300*1024;
    p[1].path=thumbnails.data();
    assert(request()<0); // Finder absent
    p[0].path=finder.data();
    {
      constexpr uint64_t second=1000000000ull;
      UserAgentRetry gate;
      auto u=usage;
      u={163,163,4771836};
      const Audit* supplied=nullptr;
      auto grant=[&](uint64_t now, unsigned spare=640, uint64_t pending=0, unsigned limit=6,
                     Service job=AuthenticationAgent, bool room=true) {
        return gate.claim(job,p,supplied,now*second,2,limit,room,u,spare,pending);
      };
      assert(grant(1,640,0,6,Cache)<0 && grant(1,640,0,6,AuthenticationAgent,false)<0);
      assert(grant(1,640,0,4)<0 && grant(1,640,0,13)<0 && !gate.first);
      Audit other;
      supplied=&other; assert(grant(1)<0 && !gate.first);
      supplied=&audit;
      assert(grant(2)<0 && grant(10)<0 && grant(15)<0);
      ++p[0].pid; assert(grant(25)<0); --p[0].pid;
      assert(grant(35)<0 && grant(45,47)<0 && grant(45,640,UINT64_MAX)<0);
      --u.measured; assert(grant(45)<0); ++u.measured;
      u.kib=(5120-48)*1024+1; assert(grant(45)<0); u.kib=4771836;
      p[1].path=UserAgentRetry::image.data();
      assert(grant(45)<0);
      p[1].cred.euid=0; // The system daemon has the same executable.
      assert(grant(45)==2 && grant(55)<0);
      p[1].cred.euid=501;
      p[1].path=control_center.data();
      // Pro S 10:23:57. A brokered launch fits with helper growth,
      // the agent and the full foreground allowance charged together.
      supplied=nullptr;
      u={164,164,4292204};
      gate={};
      assert(grant(1,640,47308)==2 && grant(11)<0);
      gate={}; assert(grant(1,639)<0 && grant(11,639)==2);
      gate={}; assert(grant(1,640,UINT64_MAX)<0);
      gate={}; --u.measured; assert(grant(1)<0); ++u.measured;
      gate={}; u.live=u.measured=171; assert(grant(1)<0 && grant(11)==2);
      gate={}; u.live=u.measured=170;
      u.kib=AppWindow::group_limit-((128+48)*1024)-47308;
      assert(grant(1,640,47309)<0);
      gate={}; assert(grant(1,640,47308)==2);
      gate={};
      u={182,182,4872560};
      auto busy=[&](unsigned time, unsigned spare=176) {
        return gate.claim(AuthenticationAgent,p,supplied,time*second,-1,6,true,u,spare,0,6,12);
      };
      assert(busy(1)<0 && busy(9)<0 && busy(11,175)<0);
      --u.measured; assert(busy(11)<0); ++u.measured;
      p[10].used=p[11].used=true; assert(busy(11)<0); p[10].used=p[11].used=false;
      assert(busy(11)==11 && busy(12)<0);
      // A demand for the implicit CarbonCore endpoint is independent
      // of the authentication job. Only its own retry may borrow.
      UserAgentRetry named;
      assert(!route_to_app(NamedData,32,33) && named.charge(NamedData)==64);
      assert(job("com.apple.carboncore.csnameddata.extra")==Unknown);
      u={182,182,4122560};
      auto start=[&](unsigned time,unsigned spare=640,uint64_t pending=0) {
        return named.claim(NamedData,p,supplied,time*second,-1,6,true,u,spare,pending,6,12);
      };
      assert(start(1)<0 && start(9)<0 && start(11,639)<0 && start(11,640,UINT64_MAX)<0);
      --u.measured; assert(start(11)<0); ++u.measured;
      p[1].path=UserAgentRetry::named_image.data();
      assert(start(11)<0);
      p[1].path=control_center.data();
      p[10].used=p[11].used=true; assert(start(11)<0); p[10].used=p[11].used=false;
      assert(start(11)==11 && start(21)<0);
    }
    p[1].path="/usr/sbin/diskutil"; assert(request()<0);
    p[1].path=thumbnails.data();
    p[0].exited=true; assert(request()<0); p[0].exited=false;
    Audit other;
    p[1].audit=&other; assert(request()<0); p[1].audit=&audit;
    ++p[1].task; assert(request()<0); --p[1].task;
    ++p[1].execs; assert(request()<0); --p[1].execs;
    ++client.session; assert(request()<0); --client.session;
    p[1].exited=true; assert(request()<0); p[1].exited=false;
    p[1].cred.euid=0; assert(request()<0); p[1].cred.euid=501;
    assert(request(99)<0 && request(20500000101ull)<0);
    assert(request(tick,-1)<0 && request(tick,0)<0 && request(tick,2,false)<0);
    assert(request(tick,2,true,127)<0 && request(tick,2,true,128,1)<0);
    --usage.measured; assert(request()<0); ++usage.measured;
    usage.live=usage.measured=176; assert(request()<0);
    usage.live=usage.measured=175;
    usage.kib=4096*1024; assert(request()<0); --usage.kib;
    assert(request()==2 && request()<0);
    ++p[1].pid; ++client.pid;
    client.bound_ns=tick+59000000000ull;
    assert(request(client.bound_ns)<0 && request(tick+60000000000ull)==2);
    --p[1].pid;
    p[0].path=p[1].path=path;
    usage=saved;
  }
  {
    FilePreview files{33,1,10};
    const auto saved=usage;
    uint64_t groups[]={1,9};
    const auto old=p[1].path;
    auto claim=[&](uint64_t now=20,int slot=2,bool room=true) {
      return files.claim(p,groups,&audit,now,slot,room,usage);
    };
    usage.kib=3700*1024;
    assert(claim()<0);
    p[1].path=FilePreview::image.data();
    assert(claim(9)<0 && claim(5000000010ull)<0);
    assert(claim(20,1)<0 && claim(20,-1)<0 && claim(20,2,false)<0);
    groups[1]=10; assert(claim()<0); groups[1]=9;
    ++p[1].pid; assert(claim()<0); --p[1].pid;
    p[1].exited=true; assert(claim()<0); p[1].exited=false;
    ++p[1].execs; assert(claim()<0); --p[1].execs;
    ++p[1].cred.euid; assert(claim()<0); --p[1].cred.euid;
    Audit other;
    assert(files.claim(p,groups,&other,20,2,true,usage)<0);
    --usage.measured; assert(claim()<0); ++usage.measured;
    usage.live=usage.measured=176; assert(claim()<0);
    usage.live=usage.measured=175;
    usage.kib=4096*1024; assert(claim()<0); --usage.kib;
    assert(claim()==2 && claim()<0);
    p[1].path=old;
    usage=saved;
  }
  {
    DesktopWindow desktop;
    Caller user{33,1,81};
    auto retry=[&](Service kind=Calendar,uint64_t now=1,unsigned spare=64,uint64_t pending=0) {
      return desktop.claim(user,p,now,2,true,usage,&audit,kind,spare,pending);
    };
    auto old=p[1].path;
    p[1].path=control_center.data();
    usage.kib=3300*1024;
    assert(retry()<0);
    p[0].path=finder.data();
    assert(retry(Cache)<0);
    user.bound_ns=3;
    assert(retry(Cache,2)<0 && retry(Cache,20500000004ull)<0);
    assert(retry(Cache,10000000003ull)==2 && retry(Cache,20000000003ull)<0);
    desktop={};
    user.pid=32;
    assert(retry(Cache,4,63)<0 && retry(Cache,4,64,1)<0);
    usage.kib=(3456-64)*1024;
    assert(retry(Cache,4)<0);
    --usage.kib;
    ++user.task; assert(retry(Cache,4)<0); --user.task;
    ++user.session; assert(retry(Cache,4)<0); --user.session;
    assert(retry(Cache,4)==2 && retry(Cache,10000000004ull)<0);
    desktop={};
    usage.kib=3300*1024;
    user.pid=33;
    user.bound_ns=0;
    assert(retry(MediaAccounts)<0 && retry(Recents)<0 && retry(CommunicationTrust)<0 &&
           desktop_service(ServicesMenu));
    p[0].exited=true; assert(retry()<0); p[0].exited=false;
    ++user.task; assert(retry()<0); --user.task;
    ++user.session; assert(retry()<0); --user.session;
    ++usage.live; assert(retry()<0); --usage.live;
    assert(retry()==2 && retry(Calendar,3000000000ull)<0 && retry(Timers,3000)<0);
    assert(retry(Timers,3000000000ull)==2 && retry(Reminders,6000000000ull)==2);
    assert(retry(Notifications,9000000000ull)<0);
    p[1].path=old;
    usage.kib=4400000;
  }
  {
    struct Launches {
      struct { int pid=32,slot=0; uint64_t time=1; } recent[1];
      uint64_t interval=20000000000ull;
      bool application_image(std::string_view s) const { return s.ends_with("MacOS/Test") || s==calendar_app || s==activity_monitor ||
          s==maps_app || s==chess_app || s==phone_app || s==facetime_app; }
    } demand;
    AppWindow apps;
    Caller client{32,1,81};
    auto claim=[&](uint64_t now=2,int slot=2,bool room=true) {
      return apps.claim(client,p,demand,now,slot,room,usage,&audit);
    };
    assert(claim()<0);
    p[0].path="/System/Applications/Test.app/Contents/MacOS/Test";
    {
      AppWindow services;
      constexpr uint64_t now=16000000000ull;
      Caller request{32,1,81,now-500000000ull};
      idroid::pressure::DesktopUsage raw{4872560,182,182,0};
      Interaction input{32,1,now,0,192};
      uint64_t ids[2]={4,9};
      p[0].coalition[0]=4;
      p[0].path="/Applications/Test.app/Contents/MacOS/Test";
      auto retry=[&](Service job=SafariPlatform) {
        return services.client_retry(job,request,p,demand,now,-1,true,raw,&audit,input,6,12,ids);
      };
      assert(retry(Timers)<0);
      ++ids[0]; assert(retry()<0); --ids[0];
      ++ids[1]; assert(retry(SetStoreUpdate)<0); --ids[1];
      --input.front; assert(retry()<0 && retry(AuthenticationAgent)<0); ++input.front;
      input.seen-=1000000001; assert(retry()<0); input.seen=now;
      raw.pending_kib=1; assert(retry()<0); raw.pending_kib=0;
      assert(retry()==11 && retry()<0 && retry(SetStoreUpdate)==11 && retry(AuthenticationAgent)==11);
      assert(services.history[0].hits==2 && retry(SetStoreUpdate)<0);
      services={};
      {
        // Pro S, 20:31:49. A second request 472 ms after the first
        // crossed the ordinary margin while AppEx was still growing.
        auto ledger=raw;
        auto focus=input;
        auto caller=request;
        bool paired=true;
        ledger={4833868,181,181,30620};
        focus.spare_mib=250;
        assert(services.client_retry(SafariPlatform,caller,p,demand,now,-1,true,ledger,
                                     &audit,focus,6,12,ids,312,&paired)==11 && !paired);
        focus.seen=now+472000000;
        caller.bound_ns=focus.seen-1;
        ledger={5053588,182,182,78976};
        auto second=[&](Service kind=AuthenticationAgent,bool room=true) {
          return services.client_retry(kind,caller,p,demand,focus.seen,-1,room,ledger,
                                       &audit,focus,6,12,ids,313,&paired);
        };
        assert(second()<0 && !paired);
        auto& h=p[11];
        h.used=true; h.pid=312; h.audit=&audit; h.coalition[0]=4;
        assert(second(CommunicationTrust)<0 && second(AuthenticationAgent,false)<0);
        ++h.pid; assert(second()<0); --h.pid;
        ++h.coalition[1]; assert(second()<0); --h.coalition[1];
        h.exited=true; assert(second()<0); h.exited=false;
        h.audit=nullptr; assert(second()<0); h.audit=&audit;
        ++h.execs; assert(second()<0); --h.execs;
        ++p[0].start_ticks; assert(second()<0); --p[0].start_ticks;
        ++caller.task; ++p[0].task; assert(second()<0); --p[0].task; --caller.task;
        ++focus.since; assert(second()<0); --focus.since;
        ++focus.front; assert(second()<0); --focus.front;
        --ledger.measured; assert(second()<0); ++ledger.measured;
        ledger.kib=idroid::pressure::DesktopUsage::launch_ceiling - (96ull<<10)-ledger.pending_kib+1;
        assert(second()<0); ledger.kib=5053588;
        focus.spare_mib=173; assert(second()<0); focus.spare_mib=250;
        caller.bound_ns=now-1; assert(second()<0); caller.bound_ns=now;
        focus.seen=now-1; assert(second()<0);
        focus.seen=now+1000000001; assert(second()<0);
        focus.seen=now+472000000;
        p[10].used=true; assert(second()<0); p[10].used=false;
        assert(second()==10 && paired);
        assert(second()<0 && !paired);
        h.used=false; h.pid=0; h.audit=nullptr; h.coalition[0]=1;
        services={};
      }
      assert(services.claim(request,p,demand,now,2,true,usage,&audit,DeviceCheck,ids,input)<0);
      --input.front; assert(retry(DeviceCheck)<0); ++input.front;
      --raw.measured; assert(retry(DeviceCheck)<0); ++raw.measured;
      ++request.session; assert(retry(DeviceCheck)<0); --request.session;
      raw.pending_kib=1; assert(retry(DeviceCheck)<0); raw.pending_kib=0;
      assert(services.client_retry(DeviceCheck,request,p,demand,now,-1,true,raw,&audit,input,6,10)<0);
      input.seen=now+5000000000ull;
      assert(services.client_retry(DeviceCheck,request,p,demand,input.seen,-1,true,raw,&audit,input,6,12)<0);
      input.seen=now;
      assert(services.client_retry(DeviceCheck,request,p,demand,now,-1,true,raw,&audit,input,6,12)==11);
      assert(retry(DeviceCheck)<0 && retry()==11 && retry(AuthenticationAgent)==11);
      assert(services.history[0].hits==3);
      services={};
      const auto old_path=p[1].path;
      input.front=33;
      input.action=1;
      assert(retry(DeviceCheck)<0);
      p[1].path=finder.data();
      input.action+=2000000001ull; assert(retry(DeviceCheck)<0); input.action=1;
      input.since=2; assert(retry(DeviceCheck)<0); input.since=1;
      p[1].audit=nullptr; assert(retry(DeviceCheck)<0); p[1].audit=&audit;
      --input.seen; input.seen-=1000000000ull; assert(retry(DeviceCheck)<0); input.seen=now;
      assert(retry()<0 && retry(AuthenticationAgent)<0 && retry(DeviceCheck)==11 && retry(DeviceCheck)<0);
      input.front=32;
      input.action=0;
      p[1].path=old_path;
      p[0].path="/System/Applications/Test.app/Contents/MacOS/Test";
      services={};
      // Calendar's PID-local helper, then its three shared providers.
      assert(retry(SetStoreUpdate)==11 && retry(CommunicationTrust)==11);
      assert(retry(Calendar)==11 && retry(Reminders)==11 && retry(Timers)<0);
      assert(services.history[0].hits==3 && retry(SetStoreUpdate)<0);
      p[0].coalition[0]=1;
    }
    {
      // A provider requested by a Cryptex app must not depend on which
      // system mount point supplied its main executable.
      AppWindow services;
      constexpr uint64_t now=3000000000ull;
      Caller request{32,1,81,now-1};
      idroid::pressure::DesktopUsage raw{3542260,168,168,0};
      Interaction input{32,1,now,0,640};
      const auto original=p[0].path;
      auto link=[&](const char* image) {
        p[0].path=image;
        services={};
        return services.client_retry(ContentLinks,request,p,demand,now,2,true,raw,&audit,input,6,12);
      };
      assert(link("/System/Cryptexes/App/System/Applications/Test.app/Contents/MacOS/Test")==2);
      assert(link("/System/Volumes/Preboot/Cryptexes/App/System/Applications/Test.app/Contents/MacOS/Test")==2);
      assert(link("/System/Cryptexes/App.old/System/Applications/Test.app/Contents/MacOS/Test")<0);
      assert(link("/System/Cryptexes/App/System/Applications/../Test.app/Contents/MacOS/Test")<0);
      assert(link("/System/Applications/Test.app/Contents/PlugIns/X.appex/Contents/MacOS/Test")<0);
      assert(link("/Applications/Test.app/Contents/MacOS/Test")<0);
      p[0].path=original;
    }
    {
      AppWindow services;
      constexpr uint64_t sec=1000000000ull;
      Caller request{32,1,81,sec};
      idroid::pressure::DesktopUsage raw{3250424,152,152,113900};
      Interaction input{32,sec,2*sec,0,640};
      auto attempt=[&](int ordinary=2,uint64_t at=2000000000ull,bool room=true) {
        return services.client_retry(Sysmond,request,p,demand,at,ordinary,room,raw,&audit,input,6,12);
      };
      const auto old=p[0].path;
      request.work={123,1,17,5,2,17};
      assert(attempt()<0);
      p[0].path=activity_monitor.data();
      assert(attempt(-1)<0 && attempt(2,12*sec)<0 && attempt(2,2*sec,false)<0);
      --raw.measured; assert(attempt()<0); ++raw.measured;
      input.spare_mib=639; assert(attempt()<0); input.spare_mib=640;
      raw.pending_kib=640*1024; assert(attempt()<0); raw.pending_kib=113900;
      request.work={}; assert(attempt()<0);
      request.work={123,1,17,5,2,17};
      ++request.session; assert(attempt()<0); --request.session;
      ++request.task; assert(attempt()<0); --request.task;
      assert(attempt()==2 && attempt()<0);
      p[0].path=old;
    }
    {
      const auto saved=p[0].path;
      constexpr uint64_t sec=1000000000ull;
      for (auto kind:{ChessPolicy,ChessGame,CallHistory}) {
        Caller c{32,1,81,2*sec};
        idroid::pressure::DesktopUsage u{3480284,159,159,158272};
        Interaction input{97,1,sec,0,640};
        AppWindow services;
        auto retry=[&](int slot=2,uint64_t now=3000000000ull) {
          return services.client_retry(kind,c,p,demand,now,slot,true,u,&audit,input,6,12);
        };
        assert(AppWindow::retry_mib(kind)==96);
        p[0].path=(kind==CallHistory ? phone_app : chess_app).data();
        assert(retry()<0);
        c.work={123,1,17,5,2,17};
        assert(services.claim(c,p,demand,3*sec,2,true,usage,&audit,kind)<0);
        assert(retry(-1)<0 && retry(6)<0 && retry(2,13*sec)<0);
        c.work.channel=0; assert(retry()<0); c.work.channel=2;
        c.work.port=0; assert(retry()<0); c.work.port=1;
        ++c.session; assert(retry()<0); --c.session;
        ++c.task; assert(retry()<0); --c.task;
        --u.measured; assert(retry()<0); ++u.measured;
        --input.spare_mib; assert(retry()<0); ++input.spare_mib;
        p[0].path=(kind==CallHistory ? chess_app : phone_app).data();
        assert(retry()<0);
        p[0].path=(kind==CallHistory ? facetime_app : chess_app).data();
        assert(retry()==2 && retry()<0 && services.history[0].hits==1);
        if (kind==CallHistory) {
          p[0].path=phone_app.data();
          services={};
          assert(retry()==2 && retry()<0);
        }
      }
      AppWindow services;
      p[0].path=chess_app.data();
      Caller c{32,1,81,2*sec};
      c.work={123,1,17,5,2,17};
      auto launch=[&](Service kind) {
        return services.client_retry(kind,c,p,demand,3*sec,2,true,
            {3480284,159,159,158272},&audit,{97,1,sec,0,640},6,12);
      };
      assert(launch(GeoUser)==2 && launch(ChessPolicy)==2 && launch(ChessGame)==2);
      assert(services.history[0].hits==3 && launch(AdPrivacy)<0);
      p[0].path=saved;
    }
    {
      // Maps can already have a GeoServices and a notification grant.
      // Only a real request from that app may use the last shared grant.
      AppWindow services;
      constexpr uint64_t sec=1000000000ull;
      Caller c{32,1,81,2*sec};
      idroid::pressure::DesktopUsage u{3480284,159,159,158272};
      Interaction input{97,1,sec,0,640};
      auto retry=[&](Service kind=MapsSync,int slot=2,uint64_t now=12000000000ull) {
        return services.client_retry(kind,c,p,demand,now,slot,true,u,&audit,input,6,12);
      };
      const auto original=p[0].path;
      p[0].path=maps_app.data();
      assert(retry(GeoUser)==2 && retry(Notifications)<0);
      assert(services.claim(c,p,demand,12*sec,2,true,usage,&audit,Notifications)==2);
      assert(retry()<0);
      c.work={123,1,17,5,2,17};
      p[0].path=calendar_app.data();
      assert(retry()<0);
      p[0].path=maps_app.data();
      assert(retry(MapsSync,-1)<0 && retry(MapsSync,2,13*sec)<0);
      --u.measured; assert(retry()<0); ++u.measured;
      --input.spare_mib; assert(retry()<0); ++input.spare_mib;
      assert(retry()==2 && retry()<0 && retry(AdPrivacy)<0);
      assert(retry(GeoAnalytics)<0); // never a fourth grant
      services={};
      p[0].path=phone_app.data();
      assert(retry(GeoAnalytics)<0);
      p[0].path=maps_app.data();
      c.work.channel=0; assert(retry(GeoAnalytics)<0); c.work.channel=2;
      assert(retry(GeoAnalytics,-1)<0 && retry(GeoAnalytics,2,13*sec)<0);
      assert(retry(GeoUser)==2 && retry()==2 && retry(GeoAnalytics)==2);
      assert(retry(GeoAnalytics)<0 && services.history[0].hits==3);
      p[0].path=original;
    }
    {
      // Clock can have a window while the original timer service is
      // still queued behind other work. A UI loan is not another grant.
      AppWindow services;
      constexpr uint64_t sec=1000000000ull;
      Caller request{32,1,81,sec};
      idroid::pressure::DesktopUsage raw{3871680,174,174,0};
      Interaction input{0,0,0,0,192};
      auto attempt=[&](Service kind=Timers,int slot=-1,uint64_t now=11*1000000000ull) {
        return services.client_retry(kind,request,p,demand,now,slot,true,raw,&audit,input,6,12);
      };
      assert(attempt(SpotlightIndex)<0 && attempt(Notifications)<0 && attempt(Count)<0);
      for (auto kind:{GeoUser,ContentLinks,AdPrivacy}) {
        assert(attempt(kind,2)<0);
        input.spare_mib=640;
        assert(attempt(kind)<0 && attempt(kind,2,12*sec)<0);
        ++raw.live; ++raw.measured; assert(attempt(kind,2)<0);
        --raw.live; --raw.measured;
        --raw.measured; assert(attempt(kind,2)<0); ++raw.measured;
        p[0].path="/Applications/Test.app/Contents/MacOS/Test";
        assert(attempt(kind,2)<0);
        p[0].path="/System/Applications/Test.app/Contents/MacOS/Test";
        assert(attempt(kind,2)==2 && attempt(kind,2)<0);
        input.spare_mib=192;
        services={};
      }
      p[10].used=p[11].used=true;
      assert(attempt()<0);
      p[10].used=false;
      ++request.task; assert(attempt()<0); --request.task;
      ++request.session; assert(attempt()<0); --request.session;
      request.via_pid=23; assert(attempt()<0); request.via_pid=0;
      assert(attempt(Timers,-1,22*sec)<0);
      --raw.measured; assert(attempt()<0); ++raw.measured;
      raw.live=raw.measured=185; assert(attempt()<0);
      raw.live=raw.measured=184;
      raw.pending_kib=1; assert(attempt()<0);
      ++input.spare_mib;
      raw.kib=(5120-192)*1024; assert(attempt()<0);
      --raw.kib;
      assert(attempt()==10 && attempt(Timers,2)<0);
      assert(services.claim(request,p,demand,11*sec,2,true,usage,&audit,Timers)<0);
      assert(attempt(Reminders,2)==2 && attempt(Calendar,2)==2 && attempt(CommunicationTrust,2)<0);
      p[11].used=false;
    }
    {
      // Retry the original work while pressure falls, even after the
      // application no longer qualifies for a launch-time grant.
      constexpr uint64_t sec=1000000000ull;
      AppWindow services;
      Caller request{32,1,81,sec};
      request.work={123,1,17,5,2,17};
      idroid::pressure::DesktopUsage raw{5191036,178,178,0};
      Interaction input{0,0,0,0,640};
      auto attempt=[&](Service kind,uint64_t second,int slot=-1) {
        return services.client_retry(kind,request,p,demand,second*sec,slot,true,raw,&audit,input,6,12);
      };
      for (unsigned i=1;i<=191;i+=10) {
        assert(attempt(Calendar,i)<0 && attempt(CommunicationTrust,i)<0);
        assert(attempt(Timers,i)<0 && attempt(Reminders,i)<0);
      }
      raw={4952348,171,171,0};
      ++request.work.generation; assert(attempt(Timers,201)<0); --request.work.generation;
      assert(attempt(Timers,202)<0 && attempt(Reminders,204)<0);
      raw.pending_kib=50000;
      assert(attempt(Calendar,201)<0 && attempt(CommunicationTrust,201)<0);
      raw.pending_kib=0;
      --raw.measured; assert(attempt(Calendar,211)<0); ++raw.measured;
      --input.spare_mib; assert(attempt(CommunicationTrust,211)<0); ++input.spare_mib;
      assert(attempt(CommunicationTrust,221)==11 && attempt(CommunicationTrust,222,2)<0);
      raw.pending_kib=48*1024;
      assert(attempt(Calendar,221,2)==2 && attempt(Calendar,222)<0);
      assert(attempt(DeviceCheck,221)<0 && attempt(ContentLinks,221,2)<0);
      // Replay the intermediate 169-task snapshot. Do not require the
      // owner to exit when its already-charged memory covers the gap.
      services={};
      raw={5242012,176,176,111616};
      for (unsigned i=1;i<=141;i+=10) {
        assert(attempt(Calendar,i)<0 && attempt(CommunicationTrust,i)<0);
      }
      using Ledger=idroid::task_memory::ServiceBudget<12>;
      Ledger ledger{};
      auto& owner=ledger.data[0];
      // Synthetic owner measurements; the device log only has the total.
      owner={Ledger::key(p[0]),150*sec,80u<<10,false};
      owner.anon=48ull<<20;
      input.spare_mib=614;
      raw={5044284,169,169,0};
      bool paired=true;
      unsigned loaded=99;
      auto charged=[&](Service kind=Calendar,int slot=2) {
        return services.client_retry(kind,request,p,demand,151*sec,slot,true,raw,&audit,input,
                                     6,12,nullptr,0,&paired,&ledger,&loaded);
      };
      assert(charged(Calendar,-1)<0 && !paired && !loaded);
      --raw.measured; assert(charged()<0); ++raw.measured;
      owner.time=145*sec; assert(charged()<0); owner.time=150*sec;
      owner.revisit=true; assert(charged()<0); owner.revisit=false;
      ++p[0].execs; assert(charged()<0); --p[0].execs;
      ++owner.key.host; assert(charged()<0); --owner.key.host;
      owner.anon=46ull<<20; assert(charged()<0);
      owner.anon=0; assert(charged()<0);
      owner.anon=72ull<<20; assert(ledger.loaded_window_mib(0,p[0],1,151*sec)==64);
      owner.anon=48ull<<20;
      input.spare_mib=559; assert(charged()<0);
      input.spare_mib=614;
      raw.pending_kib=(5120ull-240+48)*1024-raw.kib+1;
      assert(charged()<0);
      raw.pending_kib=0;
      assert(charged()==2 && !paired && loaded==48 && charged()<0 && !loaded);
      raw.pending_kib=64ull<<10;
      assert(charged(CommunicationTrust,3)==3 && !paired);
      input.spare_mib=640;
      // Repeated errors never renew the ten minute limit. Keep the
      // original four UI positions even on a genuine delayed request.
      services={};
      raw={5191036,178,178,0};
      for (unsigned i=1;i<=591;i+=10) {
        assert(attempt(Timers,i)<0 && attempt(Reminders,i)<0);
      }
      raw={4952348,171,171,0};
      p[10].used=p[11].used=true;
      assert(attempt(Timers,598)<0);
      p[10].used=p[11].used=false;
      assert(attempt(Timers,600)==11 && attempt(Reminders,601)<0);
      for (int invalid=0;invalid<9;++invalid) {
        services={};
        raw={5191036,178,178,0};
        auto saved=request;
        assert(attempt(Calendar,1)<0 && attempt(Calendar,11)<0 && attempt(Calendar,21)<0);
        raw={4952348,171,171,0};
        switch (invalid) {
          case 0: ++request.bound_ns; break;
          case 1: ++request.work.epoch; break;
          case 2: ++request.work.incarnation; break;
          case 3: ++request.work.identity; break;
          case 4: ++request.work.channel; break;
          case 5: ++request.work.port; break;
          case 6: request.work={}; break;
          case 7: ++p[0].start_ticks; break;
          case 8: request.via_pid=3; break;
        }
        assert(attempt(Calendar,31)<0);
        if (invalid==7) --p[0].start_ticks;
        request=saved;
        assert(attempt(Calendar,34)<0);
      }
    }
    {
      // Pro S, 189 tasks with Safari, Terminal and WeChat. Neither
      // spare host RAM nor a launch gesture substitutes for a sample.
      AppWindow services;
      constexpr uint64_t ms=1000000ull, now=22900*ms;
      Caller request{32,1,81,now-9607*ms};
      idroid::pressure::DesktopUsage raw{6066036,188,189,0};
      Interaction input{0,0,0,0,224};
      auto attempt=[&](int ordinary=2,bool room=true,uint64_t t=22900000000ull,unsigned last=12) {
        return services.client_retry(MediaAccounts,request,p,demand,t,ordinary,room,raw,&audit,input,8,last);
      };
      assert(attempt()<0);
      ++raw.measured;
      assert(attempt(2,false)<0 && attempt(8)<0 && attempt(1)<0 && attempt(-1,true,now,13)<0);
      ++request.session; assert(attempt()<0); --request.session;
      ++request.task; assert(attempt()<0); --request.task;
      request.via_pid=33; assert(attempt()<0); request.via_pid=0;
      ++p[0].pid; assert(attempt()<0); --p[0].pid;
      const auto old=p[0].path;
      p[0].path="/Applications/Test.app/Contents/MacOS/Test";
      assert(attempt()<0); p[0].path=old;
      assert(attempt(2,true,request.bound_ns-1)<0 && attempt(2,true,30000*ms+2)<0);
      --input.spare_mib; assert(attempt()<0); ++input.spare_mib;
      raw.pending_kib=1; assert(attempt()<0);
      input.spare_mib=640; raw.pending_kib=UINT64_MAX; assert(attempt()<0);
      raw.pending_kib=0; raw.kib=(6144-96)*1024+1; assert(attempt()<0);
      --raw.kib; assert(attempt()==2 && attempt(-1)<0);
      services={};
      p[11].used=p[10].used=true;
      assert(attempt(-1)<0);
      p[10].used=false;
      assert(attempt(-1)==10 && attempt()<0);
      p[11].used=false;
    }
    {
      // A queued async request during the retry interval. Keep 128 MiB
      // each for the indexer and the foreground even when fully sampled.
      AppWindow indexer;
      constexpr uint64_t now=18000000000ull;
      Caller request{32,1,81,7700000000ull};
      auto sample=usage;
      sample={169,169,4850200};
      Interaction focus{32,2,now,0,640};
      auto start=[&](uint64_t pending=0,unsigned limit=6) {
        return indexer.claim(request,p,demand,now,2,true,sample,&audit,
                             SpotlightIndex,nullptr,focus,310,pending,limit);
      };
      ++focus.front; assert(start()<0); --focus.front;
      --sample.measured; assert(start()<0); ++sample.measured;
      --focus.spare_mib; assert(start()<0); ++focus.spare_mib;
      assert(start(0,4)<0 && start(UINT64_MAX)<0);
      sample.kib=(5120-256)*1024;
      assert(start(1)<0 && start()==2 && start()<0);
    }
    {
      // Pro S: Calendar bound remindd while focused, but WeChat was
      // frontmost before launchd retried. Replay both observed attempts.
      AppWindow services;
      auto sample=usage;
      sample={171,171,5010432};
      constexpr uint64_t ms=1000000ull, bound=1885*ms, first=bound+7116*ms, second=bound+17118*ms;
      Caller request{32,1,81,bound};
      Interaction focus{275,8100*ms,first,0,640,32,800*ms,8000*ms};
      auto attempt=[&](uint64_t stamp=19003000000ull,uint64_t pending=0,Service kind=Reminders) {
        return services.claim(request,p,demand,stamp,2,true,sample,&audit,kind,nullptr,focus,310,pending,6);
      };
      assert(attempt(first,76456)<0);
      sample.kib=5007080;
      focus.seen=second;
      ++focus.previous; assert(attempt()<0); --focus.previous;
      focus.previous_since=bound+1; assert(attempt()<0); focus.previous_since=bound;
      focus.previous_seen=bound-1; assert(attempt()<0); focus.previous_seen=8000*ms;
      focus.since+=1000*ms; assert(attempt()<0); focus.since-=1000*ms;
      ++request.session; assert(attempt()<0); --request.session;
      sample.kib=(5120-128-64)*1024+1; assert(attempt()<0);
      // 08:51:46, same request with Clock still open. The newer
      // window retains 128 MiB after charging the measured agent.
      sample.kib=5033696;
      assert(attempt(second,0,Notifications)<0 && attempt(second,0,Focus)<0);
      for (unsigned k=0;k<Count;++k)
        assert(bool(AppWindow::local_mib(Service(k)))==(catalog[k].restore || k==SpotlightIndex));
      assert(!AppWindow::local_mib(Count));
      assert(attempt(second,1)<0 && attempt(second,0,Help)<0);
      assert(attempt()==2 && attempt()<0 && attempt(second,0,Activity)<0);
      focus.front=32; focus.since=second;
      assert(attempt(second,0,Activity)==2);
    }
    {
      // Pro S with WeChat and Terminal. Clock opened, but both jobs
      // were already throttled by launchd before the window appeared.
      AppWindow services;
      auto sample=usage;
      sample={168,168,4933416};
      constexpr uint64_t ms=1000000ull, now=11000*ms;
      Caller request{32,1,81,now-7351*ms};
      Interaction focus{32,2,now,0,640};
      auto attempt=[&](Service kind=Activity,uint64_t pending=78576,unsigned limit=6,
                       bool room=true,uint64_t stamp=11000000000ull) {
        return services.claim(request,p,demand,stamp,2,room,sample,&audit,kind,nullptr,focus,309,pending,limit);
      };
      assert(attempt(Help)<0 && attempt(Activity,0,6,false)<0);
      assert(attempt(Activity,0,4)<0 && attempt(Activity,0,13)<0);
      assert(attempt(Activity,UINT64_MAX)<0);
      ++request.task; assert(attempt()<0); --request.task;
      ++request.session; assert(attempt()<0); --request.session;
      ++focus.front; assert(attempt()<0); --focus.front;
      --sample.measured; assert(attempt()<0); ++sample.measured;
      sample.live=sample.measured=175; assert(attempt()<0); sample.live=sample.measured=168;
      --focus.spare_mib; assert(attempt()<0); ++focus.spare_mib;
      focus.seen=now-1001*ms; assert(attempt()<0); focus.seen=now;
      const auto bound=request.bound_ns;
      request.bound_ns=now+1; assert(attempt()<0);
      request.bound_ns=0; assert(attempt()<0); request.bound_ns=bound;
      assert(attempt()==2 && attempt()<0);
      sample.kib=4930336;
      const uint64_t cost=AppWindow::local_mib(Timers)*1024ull;
      const auto remaining=(5120ull<<10)-sample.kib-cost;
      assert(attempt(Timers,remaining+1)<0 && attempt(Timers,remaining)==2);
      assert(attempt(Calendar,0)==2 && attempt(Reminders,0)<0);
      services={};
      focus.seen=focus.action=bound+101414*ms;
      assert(attempt(Timers,0,6,true,focus.seen)<0);
      focus.action=0;
      focus.seen=bound+20500*ms+1;
      assert(attempt(Timers,0,6,true,focus.seen)<0);
      focus.seen=bound+17352*ms;
      assert(attempt(Activity,0,6,true,focus.seen)==2);
      request.bound_ns=20000*ms+2;
      assert(attempt(Timers,0,6,true,focus.seen)<0);
      request.bound_ns=20000*ms;
      focus.seen=30000*ms+2;
      assert(attempt(Timers,0,6,true,focus.seen)<0);
    }
    {
      AppWindow services;
      auto sample=usage;
      sample={161,161,4729456};
      constexpr uint64_t now=1100000000ull;
      Caller relay{32,1,81,now-500000,33,3,now-900000};
      Interaction focus{32,2,now,0,640};
      const auto old=p[1].path;
      p[1].task=3;
      auto attempt=[&](uint64_t pending=84824,Service kind=CommunicationTrust) {
        return services.claim(relay,p,demand,now,2,true,sample,&audit,kind,nullptr,focus,0,pending);
      };
      assert(attempt()<0);
      p[0].path=calendar_app.data();
      assert(attempt()<0);
      p[1].path=calendar_agent.data();
      ++relay.via_task; assert(attempt()<0); --relay.via_task;
      p[1].exited=true; assert(attempt()<0); p[1].exited=false;
      p[1].audit=nullptr; assert(attempt()<0); p[1].audit=&audit;
      --sample.measured; assert(attempt()<0); ++sample.measured;
      ++focus.front; assert(attempt()<0); --focus.front;
      assert(attempt(84824,Cache)<0 && attempt((5120ull-160)*1024-sample.kib+1)<0);
      assert(attempt()==2 && attempt()<0);
      relay.via_pid=0;
      assert(attempt()<0); // same launch cannot charge the direct request twice
      p[0].path="/System/Applications/Test.app/Contents/MacOS/Test";
      p[1].path=old;
      p[1].task=1;
    }
    {
      // Calendar on 26B131. A GUI RPC can wait for the next launchd
      // retry. It must still have a matching live client and ordinary slot.
      AppWindow services;
      auto sample=usage;
      sample={150,150,3231400};
      Caller request{32,1,81,1200000000ull};
      Interaction budget{0,0,0,0,64};
      auto next=[&](int slot=2,bool room=true) {
        return services.claim(request,p,demand,11000000000ull,slot,room,sample,&audit,
                              CommunicationTrust,nullptr,budget);
      };
      budget.spare_mib=47; assert(next()<0); budget.spare_mib=64;
      assert(next(-1)<0 && next(2,false)<0);
      ++request.session; assert(next()<0); --request.session;
      --sample.measured; assert(next()<0); ++sample.measured;
      sample.kib=4608*1024; assert(next()<0); sample.kib=3231400;
      assert(next()==2 && next()<0);
    }
    {
      // Pro S with WeChat open. The first retry had 84,824 KiB already
      // committed. No sharing credit or extra slot is needed.
      AppWindow services;
      auto sample=usage;
      sample={161,161,4729456};
      constexpr uint64_t now=11000000000ull;
      Caller request{32,1,81,now-9385000000ull};
      Interaction focus{32,2,now,0,640};
      auto admit=[&](uint64_t pending=84824,Service agent=CommunicationTrust) {
        return services.claim(request,p,demand,now,2,true,sample,&audit,agent,nullptr,focus,0,pending);
      };
      --focus.spare_mib; assert(admit()<0); ++focus.spare_mib;
      --sample.measured; assert(admit()<0); ++sample.measured;
      ++focus.front; assert(admit()<0); --focus.front;
      request.bound_ns=now-10500000001ull; assert(admit()<0);
      request.bound_ns=now-9385000000ull;
      const auto left=(5120ull-160)*1024-sample.kib;
      assert(admit(left+1)<0 && admit()==2 && admit()<0);
      assert(admit(left+1,Cache)<0 && admit(left,Cache)==2);
    }
    {
      // Pro S Safari launch with two WebKit workers still growing. The
      // first request must not consume a slot or a hit. A later request
      // needs both the host and the raw session headroom for translationd.
      static_assert(!AppWindow::local_mib(Translation) && !AppWindow::retry_mib(Translation));
      static_assert(AppWindow::claim_mib(Translation)==96);
      AppWindow services;
      auto u=usage;
      u={179,179,3969188};
      Caller c{32,1,81,2000000000ull};
      Interaction input{32,1,c.bound_ns,0,640};
      auto request=[&](uint64_t pending) {
        return services.claim(c,p,demand,c.bound_ns,2,true,u,&audit,Translation,nullptr,input,300,pending,7);
      };
      constexpr uint64_t left=(640-96)*1024;
      assert(request(678444)<0 && request(UINT64_MAX)<0 && request(left+1)<0);
      --u.measured; assert(request(0)<0); ++u.measured;
      --input.spare_mib; assert(request(left)<0); ++input.spare_mib;
      assert(!services.history[0].hits);
      assert(request(left)==2 && request(0)<0 && services.history[0].hits==1);
    }
    {
      // A live application requests a helper 14s after launch.
      auto saved=usage;
      usage={150,150,4008016};
      auto original=p[0].coalition[0];
      p[0].coalition[0]=202;
      uint64_t ids[2]={202,9};
      client.bound_ns=14000000000ull;
      {
        AppWindow bundle;
        const auto at=client.bound_ns;
        Interaction input{32,at-100,at,1,640};
        auto u=usage;
        u={166,166,4255428};
        auto grant=[&](unsigned limit=7,uint64_t pending=289696,Service job=SetStoreUpdate) {
          return bundle.claim(client,p,demand,at,2,true,u,&audit,job,ids,input,300,pending,limit);
        };
        assert(grant(6)<0 && grant(13)<0 && grant(7,UINT64_MAX)<0);
        ++ids[0]; assert(grant()<0); --ids[0];
        ++ids[1]; assert(grant()<0); --ids[1];
        --u.measured; assert(grant()<0); ++u.measured;
        ++input.front; assert(grant()<0); --input.front;
        ++p[0].cred.euid; assert(grant()<0); --p[0].cred.euid;
        u.live=u.measured=173; assert(grant()<0); u.live=u.measured=166;
        u.kib=AppWindow::group_limit-(224ull<<10); assert(grant(7,0)<0);
        u.kib=4255428;
        assert(grant(7,((640-224)<<10)+1)<0);
        assert(grant()==2 && grant()<0);
        assert(!bundle.history[0].hits && !bundle.history[0].helper);
        assert(grant(7,289696,SafariPlatform)==2);
        assert(bundle.history[0].helper==300 && bundle.history[0].hits==1);
        AppWindow second=bundle;
        second.history[0].seen[SetStoreUpdate]=false;
        second.history[0].hits=3;
        assert(second.claim(client,p,demand,at,3,true,u,&audit,SetStoreUpdate,
                            ids,input,301,289696,7)==3);
        assert(second.history[0].helper==300 && second.history[0].hits==3);
      }
      AppWindow helpers;
      auto helper=[&](uint64_t now=14000000001ull,bool room=true) {
        return helpers.claim(client,p,demand,now,2,room,usage,&audit,SafariPlatform,ids);
      };
      assert(helper(client.bound_ns-1)<0 && helper(client.bound_ns,false)<0);
      ++ids[0]; assert(helper()<0); --ids[0];
      ++ids[1]; assert(helper()<0); --ids[1];
      --usage.measured; assert(helper()<0); ++usage.measured;
      usage.kib=4096*1024; assert(helper()<0); usage.kib=4008016;
      usage.live=usage.measured=176; assert(helper()<0); usage.live=usage.measured=150;
      assert(helper()==2 && helper()<0);
      auto agent=[&] {
        return helpers.claim(client,p,demand,15000000000ull,2,true,usage,&audit,AuthenticationAgent);
      };
      usage.kib=4352*1024; assert(agent()<0); --usage.kib;
      client.bound_ns=0; assert(agent()<0);
      client.bound_ns=14000000000ull;
      assert(agent()==2 && agent()<0);
      {
        // 02:06:07 on Pro S. The second handshake came after 78 ms.
        // At the next launchd retry the app's other workers had grown.
        AppWindow race;
        constexpr uint64_t at=14000000000ull, second=at+78000000ull;
        auto u=usage;
        u={157,157,4159044};
        assert(race.claim(client,p,demand,at,2,true,u,&audit,SafariPlatform,ids,{},288)==2);
        u={157,158,4179524,288};
        p[2].used=true; p[2].pid=288;
        p[2].coalition[0]=202;
        Caller queued{32,1,81,second};
        auto request=[&](unsigned spare=640, uint64_t pending=0, uint64_t now=14078000000ull,
                         Service kind=AuthenticationAgent) {
          return race.claim(queued,p,demand,now,3,true,u,&audit,kind,nullptr,
                            Interaction{0,0,0,0,spare},289,pending);
        };
        assert(request(127)<0 && request(128,1)<0 && request(641)<0);
        assert(request(640,200*1024)<0 && request(640,0,at+250000000ull)<0);
        assert(request(640,0,second,Calendar)<0);
        --u.measured; assert(request()<0); ++u.measured;
        ++u.gap_pid; assert(request()<0); --u.gap_pid;
        ++p[2].pid; assert(request()<0); --p[2].pid;
        ++p[2].execs; assert(request()<0); --p[2].execs;
        ++p[2].coalition[1]; assert(request()<0); --p[2].coalition[1];
        p[2].exited=true; assert(request()<0); p[2].exited=false;
        queued.bound_ns=at-1; assert(request()<0); queued.bound_ns=second;
        ++demand.recent[0].time; assert(request()<0); --demand.recent[0].time;
        assert(request(640,64*1024)==3 && request()<0 && request(640,0,second,Cache)<0);
        p[2].used=false; p[2].pid=0; p[2].coalition[0]=1;
      }
      // Pro S 03:23:28. A PID-scoped helper arrived before the other
      // two requests, with a 287544 KiB worker reservation outstanding.
      {
        constexpr uint64_t at=11000000000ull;
        AppWindow burst;
        auto u=usage;
        u={166,166,4233428};
        Caller caller{32,1,81,at};
        Interaction input{32,at-100,at,1,640};
        auto request=[&](unsigned limit=6,uint64_t pending=287544) {
          return burst.claim(caller,p,demand,at,2,true,u,&audit,SafariPlatform,ids,input,302,pending,limit);
        };
        assert(request(5)<0 && request(13)<0 && request(6,UINT64_MAX)<0);
        --input.spare_mib; assert(request()<0); ++input.spare_mib;
        ++input.front; assert(request()<0); --input.front;
        ++ids[1]; assert(request()<0); --ids[1];
        --u.measured; assert(request()<0); ++u.measured;
        u.live=u.measured=174; assert(request()<0); u.live=u.measured=166;
        // 03:37:30. Budget measured service needs below 4.5 GiB,
        // then all outstanding GUI growth against the joint 5 GiB.
        u.kib=AppWindow::group_limit-(176ull<<10);
        assert(request(6,0)<0);
        u={167,167,4450580};
        const auto full=(640ull-176)<<10;
        assert(request(6,full+1)<0 && request(6,287976)==2 && request()<0);
        u={167,168,4450580+(20<<10),302};
        p[2].used=true; p[2].pid=302; p[2].coalition[0]=202;
        caller.bound_ns=at+78000000ull;
        auto agent=[&](uint64_t pending=287544) {
          return burst.claim(caller,p,demand,caller.bound_ns,3,true,u,&audit,
                             AuthenticationAgent,nullptr,input,303,pending,6);
        };
        ++u.gap_pid; assert(agent()<0); --u.gap_pid;
        assert(agent(full+1)<0 && agent()==3 && agent()<0);
        p[2].used=false; p[2].pid=0; p[2].coalition[0]=1;
      }
      // Pro S after reboot: the first authentication handshake was
      // published about 66 s after launch, while Finder still had focus.
      {
        constexpr uint64_t s=1000000000ull, start=5*s, bind=start+66*s;
        auto cold=demand;
        cold.recent[0].time=start;
        auto sample=usage;
        sample={153,153,4044716};
        Caller request{32,1,81,bind};
        Interaction input{44,s,bind,4*s,64};
        AppWindow window;
        auto retry=[&](uint64_t time,Service kind=AuthenticationAgent) {
          return window.claim(request,p,cold,time,2,true,sample,&audit,kind,ids,input);
        };
        assert(retry(bind,Calendar)<0 && retry(bind,SafariPlatform)<0);
        input.action=start+2*s+1; assert(retry(bind)<0); input.action=4*s;
        input.since=start+1; assert(retry(bind)<0); input.since=s;
        input.seen=bind-s-1; assert(retry(bind)<0); input.seen=bind;
        ++request.session; assert(retry(bind)<0); --request.session;
        --sample.measured; assert(retry(bind)<0); ++sample.measured;
        input.spare_mib=47; assert(retry(bind)<0); input.spare_mib=64;
        assert(retry(bind)==2 && retry(bind)<0);
        input.front=32; input.since=start+60*s;
        input.seen=bind+10500000000ull;
        assert(retry(input.seen+1,Cache)<0 && retry(input.seen,Cache)==2);
        request.bound_ns=start+90*s+1; input.seen=request.bound_ns;
        assert(!input.cold(request,Cache,start,request.bound_ns));
        --request.bound_ns; --input.seen;
        assert(input.cold(request,Cache,start,request.bound_ns));
      }
      // Pro S 03:01:40. Two verified RPCs were still queued at 40 s
      // despite available ordinary slots. Reproduce their actual order.
      {
        constexpr uint64_t s=1000000000ull, start=10*s, bound=start+13*s;
        auto launch=demand;
        launch.recent[0].time=start;
        auto sample=usage;
        sample={168,168,4490348};
        Caller request{32,1,81,bound};
        Interaction focus{44,s,bound,start,640};
        AppWindow window;
        auto attempt=[&](Service kind=AuthenticationAgent,uint64_t pending=0) {
          return window.claim(request,p,launch,focus.seen,2,true,sample,&audit,kind,ids,focus,0,pending);
        };
        assert(attempt(SafariPlatform)<0 && attempt(AuthenticationAgent,UINT64_MAX)<0);
        --focus.spare_mib; assert(attempt()<0); ++focus.spare_mib;
        ++request.task; assert(attempt()<0); --request.task;
        ++request.session; assert(attempt()<0); --request.session;
        --sample.measured; assert(attempt()<0); ++sample.measured;
        focus.since=start+1; assert(attempt()<0); focus.since=s;
        assert(attempt(AuthenticationAgent,320*1024)==2 && attempt()<0);
        sample={170,170,5016472};
        focus={32,bound,bound+5*s,start,640};
        assert(attempt(Calendar)<0 && attempt(Cache,128*1024)<0);
        focus.seen=bound+10500000001ull; assert(attempt(Cache)<0); --focus.seen;
        sample.live=sample.measured=175; assert(attempt(Cache)<0);
        sample.live=sample.measured=174;
        const auto spare=(5120ull-112)*1024-sample.kib;
        assert(attempt(Cache,spare+1)<0 && attempt(Cache,spare)==2 && attempt(Cache)<0);
      }
      // Existing-account UI: only after the user asks to switch accounts
      // does a fresh user agent handshake arrive (Pro S, 75 s after exec).
      {
        auto old=usage;
        constexpr uint64_t second=1000000000ull, now=78*second;
        Caller late{32,1,81,now-2804000000ull};
        Interaction focus{32,10*second,now-100000000,75*second,48};
        AppWindow window;
        usage={160,160,4662460};
        auto request=[&](Service kind=AuthenticationAgent) {
          return window.claim(late,p,demand,now,2,true,usage,&audit,kind,ids,focus);
        };
        assert(request(Cache)<0 && request(Calendar)<0 && request(SafariPlatform)<0);
        --focus.spare_mib; assert(request()<0); ++focus.spare_mib;
        ++focus.front; assert(request()<0); --focus.front;
        ++late.task; assert(request()<0); --late.task;
        ++late.session; assert(request()<0); --late.session;
        --usage.measured; assert(request()<0); ++usage.measured;
        usage.live=usage.measured=176; assert(request()<0); usage.live=usage.measured=160;
        usage.kib=(4608-48)*1024; assert(request()<0); --usage.kib;
        focus.seen=now-second-1; assert(request()<0); focus.seen=now;
        focus.since=76*second; assert(request()<0); focus.since=10*second;
        focus.action=late.bound_ns+1; assert(request()<0);
        focus.action=late.bound_ns-2*second-1; assert(request()<0); ++focus.action;
        assert(request()==2 && request()<0);
        focus.spare_mib=64;
        usage.kib=AppWindow::cache_limit-1;
        late.bound_ns=now-10500000001ull;
        focus.action=late.bound_ns;
        assert(request(Cache)<0); ++late.bound_ns;
        assert(request(Cache)==2 && request(Cache)<0);
        usage=old;
      }
      auto cache=[&](uint64_t now=24000000000ull) {
        return helpers.claim(client,p,demand,now,2,true,usage,&audit,Cache);
      };
      client.bound_ns=0; assert(cache(15000000000ull)<0);
      client.bound_ns=14000000000ull;
      assert(cache(client.bound_ns-1)<0);
      usage.live=usage.measured=176; assert(cache()<0);
      usage.live=usage.measured=150;
      usage.kib=AppWindow::cache_limit; assert(cache()<0);
      usage.kib=4595744;  // Pro S, 156/156, first retry 3250 ms after lookup.
      assert(cache(client.bound_ns+10500000001ull)<0);
      AppWindow first;
      assert(first.claim(client,p,demand,client.bound_ns+3250000000ull,2,true,usage,&audit,Cache)==2);
      --usage.measured; assert(cache()<0); ++usage.measured;
      assert(cache()==2 && cache()<0);
      assert(helpers.claim(client,p,demand,15000000000ull,2,true,usage,&audit,Calendar)<0);
      client.bound_ns=0;
      p[0].coalition[0]=original;
      usage=saved;
    }
    assert(claim(0)<0 && claim(demand.interval+2)<0 && claim(2,1)<0 && claim(2,2,false)<0);
    // The app looked up the service 13s into launch. launchd is already
    // throttled and tries spawning 9s later, past the 20s launch window.
    constexpr uint64_t second=1000000000ull;
    usage.kib=3700*1024;
    client.bound_ns=21*second;
    assert(claim(22*second)<0);
    client.bound_ns=13*second;
    assert(claim(24*second)<0 && claim(22*second,2,false)<0);
    usage.kib=3840*1024;
    assert(claim(22*second)<0);
    usage.kib=3700*1024;
    assert(claim(22*second)==2 && claim(23*second)<0);
    apps={};
    // Pro S, four Safari tabs and Terminal. The first visible
    // Reminders handshake reached launchd 20.125 s after app launch.
    const auto saved=usage;
    usage={182,182,4346740};
    client.bound_ns=tick-19446000000ull;
    auto retry=[&](uint64_t now=tick,Service kind=Reminders,int slot=2,bool room=true) {
      return apps.claim(client,p,demand,now,slot,room,usage,&audit,kind);
    };
    assert(retry(tick,MediaAccounts)<0 && retry(tick,Help)<0);
    assert(retry(tick,Reminders,-1)<0 && retry(tick,Reminders,2,false)<0);
    ++client.task; assert(retry()<0); --client.task;
    ++client.session; assert(retry()<0); --client.session;
    --usage.measured; assert(retry()<0); ++usage.measured;
    usage.live=usage.measured=187; assert(retry()<0);
    usage.live=usage.measured=182;
    usage.kib=4352*1024; assert(retry()<0);
    usage.kib=4346740;
    assert(retry(client.bound_ns+20500000001ull)<0);
    assert(retry()==2 && retry(tick+1)<0);
    assert(retry(client.bound_ns+20500000000ull,Calendar)==2);
    client.bound_ns=20*second;
    assert(retry(30*second+2,Timers)<0);
    client.bound_ns=demand.recent[0].time+demand.interval+1;
    assert(retry(29*second,Timers)<0);
    client.bound_ns=20*second;
    assert(retry(30*second+1,Timers)==2);
    usage=saved;
    apps={};
    client.bound_ns=0;
    usage.kib=4400000;
    ++client.task; assert(claim()<0); --client.task;
    ++client.session; assert(claim()<0); --client.session;
    ++usage.live; assert(claim()<0); --usage.live;
    p[0].gui_client=false; assert(claim()<0); p[0].gui_client=true;
    p[0].exited=true; assert(claim()<0); p[0].exited=false;
    Audit other;
    assert(apps.claim(client,p,demand,2,2,true,usage,&other)<0);
    auto inherited=[&] {
      return apps.claim(client,p,demand,2,2,true,usage,static_cast<Audit*>(nullptr));
    };
    ++client.session; assert(inherited()<0); --client.session;
    p[0].audit=nullptr; assert(inherited()<0); p[0].audit=&audit;
    assert(inherited()==2 && claim()<0);
    apps={};
    assert(claim()==2 && inherited()<0);
    auto another=[&](Service kind) { return apps.claim(client,p,demand,2,2,true,usage,&audit,kind); };
    assert(another(Cache)<0 && another(Unknown)<0 && another(Count)<0);
    assert(another(Calendar)==2 && another(Calendar)<0 && another(Reminders)==2);
    assert(another(Timers)<0);
    ++p[0].pid; ++demand.recent[0].pid; ++client.pid;
    assert(another(Calendar)==2);
    --p[0].pid; --demand.recent[0].pid; --client.pid;
    assert(window.claim(sender,p,clients,p,3,2,true,usage,MediaAccounts,35,&p[1])<0);
  }
  {
    // Pro S: at 185 tasks the storage request had no ordinary slot.
    // At 178 only the manager started. All nine children were denied.
    Window retry;
    const auto path=p[1].path;
    p[1].path=storage_panel.data();
    auto sample=usage;
    constexpr uint64_t second=1000000000ull, later=104*second;
    auto request=sender;
    Proc jobs[14]{};
    for (unsigned i : {0u,1u}) {
      jobs[i].used=true;
      jobs[i].gui_client=p[i].gui_client;
      jobs[i].path=p[i].path;
      jobs[i].pid=p[i].pid;
      jobs[i].audit=&audit;
    }
    auto admit=[&](uint64_t when,int slot=2,unsigned spare=640,uint64_t pending=0,unsigned limit=13) {
      return retry.claim(request,jobs,clients,jobs,when,slot,true,sample,Manager,35,jobs+1,spare,pending,limit);
    };
    sample.live=sample.measured=178;
    sample.kib=4171136;
    assert(admit(later)<0);
    sample.live=sample.measured=185;
    sample.kib=5559932;
    assert(admit(second,-1)<0 && retry.waiting.pid==33);
    sample.live=sample.measured=178;
    sample.kib=4172904;
    assert(admit(10*second)<0 && admit(later)<0 && retry.waiting.pid==33 && !retry.provider);
    sample.live=sample.measured=166;
    sample.kib=3456*1024-1;
    ++request.bound_ns; assert(admit(later)<0); --request.bound_ns;
    ++request.session; assert(admit(later)<0); --request.session;
    ++clients.pane.time; assert(admit(later)<0); --clients.pane.time;
    ++jobs[1].task; assert(admit(later)<0); --jobs[1].task;
    --sample.measured; assert(admit(later)<0); ++sample.measured;
    assert(admit(later,-1)<0 && admit(later,2,639)<0 && admit(later,2,640,1)<0);
    assert(admit(later,2,640,0,12)<0 && admit(later,2,640,0,15)<0);
    assert(admit(later,13)<0); // spare interactive slot outside the ordinary pool
    jobs[12].used=true; assert(admit(later)<0); jobs[12].used=false;
    assert(admit(120*second+1)<0);
    sample.live=sample.measured=167; assert(admit(later)<0);
    sample.live=sample.measured=166;
    ++sample.kib; assert(admit(later)<0); --sample.kib;
    jobs[1].path=path; assert(admit(later)<0);
    jobs[1].path=storage_panel.data();
    assert(admit(later)==2 && retry.recovered && admit(later+1)<0);
    assert(retry.categories.target==Categories::count);
    assert(retry.provider_start(33,later+1) && !retry.provider_start(34,later+1));
    assert(!retry.provider_start(33,later+5*second));
    assert(retry.claim(sender,jobs,clients,jobs,later+1,2,true,sample,Cache,36,jobs+1)<0);
    retry={};
    assert(admit(29*second)==2 && !retry.recovered);
    assert(retry.provider_start(33,31*second) && !retry.provider_start(33,34*second));
    // Pro S 02:46: both GUI apps have quit but per-user services remain.
    // The 169-task desktop fits the core and three extensions, not ten jobs.
    retry={};
    assert(admit(second,-1)<0);
    sample.live=sample.measured=169;
    sample.kib=3767432;
    assert(Categories::capacity(jobs,13,2,sample,640,0)==6);
    assert(!Categories::capacity(jobs,5,2,sample,640,0));
    assert(!Categories::capacity(jobs,13,2,sample,191,0));
    assert(Categories::capacity(jobs,6,2,sample,192,0)==3);
    assert(admit(80*second)<0 && admit(81*second)<0);
    assert(admit(82*second,2,640,1)<0 && admit(83*second)<0);
    assert(admit(88*second)<0); // a gap breaks continuity
    assert(admit(89*second)<0 && admit(90*second)<0);
    --sample.measured; assert(admit(91*second)<0); ++sample.measured;
    assert(admit(92*second)<0 && admit(93*second)<0 && admit(94*second)<0);
    assert(admit(95*second)==2 && retry.recovered && retry.categories.target==3);
    retry={};
    assert(admit(second,-1)<0 && admit(80*second)<0);
    assert(admit(81*second,2,192)<0 && admit(82*second)<0);
    assert(admit(83*second)==2 && retry.categories.target==0);
    retry={};
    assert(admit(second,-1)<0);
    sample.live=sample.measured=174;
    assert(admit(80*second)<0 && admit(84*second)<0);
    sample.live=sample.measured=173;
    sample.kib=3904*1024;
    assert(!Categories::capacity(jobs,13,2,sample,640,0));
    --sample.kib;
    assert(Categories::capacity(jobs,13,2,sample,640,0)==3);
    p[1].path=path;
  }
  auto grant=[&](bool room=true,int slot=2,uint64_t now=3) {
    return window.claim(sender,p,clients,p,now,slot,room,usage,Cache,34,&p[1]);
  };
  assert(grant(false)<0 && grant(true,1)<0 && grant(true,-1)<0 && grant(true,2,30000000001ull)<0);
  ++clients.pane.pid; assert(grant()<0); --clients.pane.pid;
  ++p[1].task; assert(grant()<0); --p[1].task;
  ++p[1].execs; assert(grant()<0); --p[1].execs;
  ++p[1].coalition[1]; assert(grant()<0); --p[1].coalition[1];
  ++audit.info.session; assert(grant()<0); --audit.info.session;
  p[0].exited=true; assert(grant()<0); p[0].exited=false;
  ++usage.live; assert(grant()<0); --usage.live;
  usage.kib=4608*1024; assert(grant()<0); --usage.kib;
  assert(grant()==2 && grant()<0);
  usage.kib=4100000;
  p[3].used=true; p[3].pid=35; p[3].task=6; p[3].audit=&audit; p[3].path=manager.data();
  auto follow=[&](Service service) {
    return window.claim({35,6,81},p,clients,p,4,2,true,usage,service,36,&p[3]);
  };
  assert(follow(Cloud)<0);
  assert(window.claim(sender,p,clients,p,3,2,true,usage,Manager,35,&p[1])==2);
  {
    const auto path=p[1].path;
    auto disk=[&](uint64_t bound=4) {
      return window.claim({35,6,81,bound},p,clients,p,5,2,true,usage,StorageKit,36,&p[3]);
    };
    assert(disk()<0);
    p[1].path=storage_panel.data();
    assert(disk(0)<0 && disk(6)<0);
    ++p[3].task; assert(disk()<0); --p[3].task;
    p[3].exited=true; assert(disk()<0); p[3].exited=false;
    assert(disk()==2 && disk()<0);
    p[1].path=path;
  }
  p[3].exited=true; assert(follow(Cloud)<0); p[3].exited=false;
  p[3].path="other"; assert(follow(Messages)<0); p[3].path=manager.data();
  assert(follow(Messages)==2 && follow(Messages)<0);
  auto second=[&](uint64_t now=100) {
    return window.claim({35,6,81},p,clients,p,now,4,true,usage,Cloud,37,&p[3]);
  };
  ++usage.live;
  usage.gap_pid=36;
  assert(second()<0);
  p[2].used=true; p[2].pid=36;
  assert(second(250000004)<0);
  ++usage.gap_pid; assert(second()<0); --usage.gap_pid;
  --usage.measured; assert(second()<0); ++usage.measured;
  usage.kib=4096*1024; assert(second()<0); --usage.kib;
  assert(second()==4 && second()<0);
  {
    struct Budget {
      enum class Gap { none, empty };
      int missing=-1;
      Gap gap(int slot, const Proc&, uint64_t) const { return slot==missing ? Gap::empty : Gap::none; }
    } budget;
    auto category=[&](unsigned which=0,unsigned limit=12,bool room=true,uint64_t now=101) {
      return window.category(which,p,clients,p,p+3,&audit,9,now,40+which,room,budget,usage,limit);
    };
    usage.kib=3500*1024;
    assert(category()<0);
    usage.measured=usage.live;
    assert(category(0,11)<0 && category(0,13)<0 && category(0,12,false)<0);
    assert(category(0,12,true,5000000003ull)<0);
    ++p[3].coalition[1]; assert(category()<0); --p[3].coalition[1];
    ++p[3].execs; assert(category()<0); --p[3].execs;
    p[1].audit=nullptr; assert(category()<0); p[1].audit=&audit;
    ++p[1].pid; assert(category()<0); --p[1].pid;
    usage.kib=3648*1024;
    assert(category()<0);
    window.categories.target=0;
    assert(category()<0);
    window.categories.target=1;
    assert(category(6,5)<0 && category(6,6)==4 && category(1)<0);
    window.categories={};
    window.categories.started=3;
    // 03:15:43. Four categories were admitted and all tasks sampled.
    // Fresh capacity now fits the entire remaining set, but no fourth.
    {
      Proc pool[5]{};
      Categories partial{};
      partial.started=3;
      partial.target=partial.granted=4;
      auto u=usage;
      u={173,173,3813240};
      auto more=[&](unsigned spare=192,unsigned limit=4) {
        return partial.claim(5,pool,limit,budget,u,101,45,9,spare);
      };
      assert(more(191)<0 && more(192,3)<0 && partial.target==4);
      --u.measured; assert(more()<0); ++u.measured;
      ++u.live; ++u.measured; assert(more()<0); --u.live; --u.measured;
      u.kib=(4096-192)*1024; assert(more()<0); --u.kib;
      assert(more()==0 && partial.target==7 && more()<0);
    }
    usage.kib=3500*1024;
    assert(category(Categories::index("com.apple.STMExtension.Trash.other"))<0);
    for (unsigned i=0;i<Categories::count;++i) {
      assert(Categories::index(Categories::labels[i])==i);
      if (i) {
        ++usage.live;
        budget.missing=1;
        assert(category(i)<0);
        budget.missing=3+i;
      }
      assert(category(i)==int(4+i) && category(i)<0);
      auto& child=p[4+i];
      child.used=true;
      child.pid=40+i;
      usage.measured=usage.live;
      usage.kib+=20*1024;
    }
    assert(!p[11].used);
  }
  puts("Pane service lookup, queue identity, membership, expiry and budget checks passed");
}
