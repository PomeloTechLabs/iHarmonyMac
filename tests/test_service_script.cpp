// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_service_script.h"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <string>
#include <sys/un.h>

static void check_listener() {
  using namespace idroid::service_script;
  using Usage=idroid::pressure::DesktopUsage;
  Usage::configure_for_ram(32ull<<20);
  assert(fits({8384u<<10,234,234,96u<<10},320,2));
  assert(!fits({8384u<<10,234,234,(96u<<10)+1},640,3));
  assert(fits({7600u<<10,242,242,0},640,3,true));
  assert(!fits({7600u<<10,243,243,0},640,3,true));
  Usage::reset_runtime_limits();
  static_assert(endpoint("/var/run/systemkeychaincheck.socket"));
  static_assert(endpoint("/System/Volumes/Data/private/var/run/systemkeychaincheck.socket"));
  static_assert(!endpoint("/tmp/systemkeychaincheck.socket"));
  static_assert(!endpoint("/var/run/systemkeychaincheck.socket.old"));
  assert(fits({4800u<<10,170,170,96u<<10},320,2));
  assert(!fits({4800u<<10,170,170,96u<<10},319,3));
  assert(!fits({4800u<<10,170,170,(96u<<10)+1},640,3));
  assert(!fits({4800u<<10,169,170,0},640,3));
  assert(!fits({4800u<<10,170,170,0},640,1));
  assert(fits({5012660,171,171,0},640,3));
  // Pro S: a foreground app waiting for secinitd was itself the
  // largest part of pending growth. Include both reservations.
  assert(fits({3866756,173,173,277608},640,3));
  assert(!fits({3866756,173,173,277608},639,3));
  assert(!fits({3866756,173,173,(368u<<10)+1},640,3));
  assert(fits({5013504,174,174,0},640,3));
  assert(!fits({5013505,171,171,0},640,3));
  assert(!fits({5012660,171,171,1},640,3));
  assert(!fits({5012660,171,171,0},639,3));
  assert(!fits({5012660,171,171,0},640,2));
  assert(!fits({5012660,170,171,0},640,3));
  assert(!fits({5012660,175,175,0},640,4));
  Listener probe;
  assert(!probe.pending());
  assert(!probe.recent(0) && !probe.recent(500));
  probe.connected(1000);
  probe.connected(999);
  assert(!probe.recent(999) && probe.recent(1000));
  assert(probe.recent(25000001000ull) && !probe.recent(25000001001ull));
  sockaddr_un sa{};
  sa.sun_family=AF_UNIX;
  // Linux autobind keeps this fixture independent of the build filesystem.
  socklen_t len{};
  auto open_listener=[&] {
    int fd=socket(AF_UNIX,SOCK_STREAM,0);
    assert(fd>=0 && !bind(fd,reinterpret_cast<sockaddr*>(&sa),sizeof(sa.sun_family)));
    len=sizeof(sa);
    assert(!getsockname(fd,reinterpret_cast<sockaddr*>(&sa),&len));
    assert(!listen(fd,4));
    return fd;
  };
  auto connect_client=[&] {
    int fd=socket(AF_UNIX,SOCK_STREAM,0);
    assert(fd>=0 && !connect(fd,reinterpret_cast<sockaddr*>(&sa),len));
    return fd;
  };
  int server=open_listener();
  probe.bound(server);
  assert(!probe.recent(1001));
  assert(!probe.pending());
  int client=connect_client();
  assert(probe.pending() && probe.pending());
  int moved=dup(server);
  assert(moved>server);
  close(server);
  probe.connected(2000);
  assert(probe.demand(2001)==6 && probe.fd.load()==server);
  assert(probe.demand(25000002001ull)==5 && probe.fd.load()==moved);
  assert(dup2(moved,server)==server);
  close(moved);
  int peer=accept(server,nullptr,nullptr);
  assert(peer>=0 && !probe.pending());
  close(peer);
  close(client);
  close(server);
  assert(!probe.pending());
  int replacement=open_listener();
  assert(server==replacement);
  client=connect_client();
  assert(!probe.pending());
  probe.bound(replacement);
  assert(probe.pending());
  close(client);
  close(replacement);
}

static void check_retry() {
  using idroid::service_script::SocketRetry;
  constexpr uint64_t s=1000000000ull, connection=800*s;
  SocketRetry retry;
  retry.denied(4,connection,connection+2*s);
  assert(!retry.active(4,connection,connection+5*s));
  retry.denied(6,connection,connection+5*s);
  retry.denied(6,connection,connection+15*s);
  retry.denied(6,connection,connection+25*s);
  for (unsigned i=35;i<350;i+=10) {
    const auto time=connection+i*s;
    assert(retry.active(4,connection,time));
    assert(!retry.active(0,connection,time));
    assert(!retry.active(4,0,time));
    assert(!retry.active(4,connection+1,time));
    retry.denied(4,connection,time);
  }
  assert(!retry.active(4,connection,connection+361*s));
  assert(!retry.active(4,connection,connection+335*s));
  auto expired=retry;
  expired.denied(4,connection,connection+361*s);
  assert(!expired.active(4,connection,connection+362*s));
  for (unsigned i=355;i<=595;i+=10) retry.denied(4,connection,connection+i*s);
  assert(retry.active(4,connection,connection+600*s));
  assert(!retry.active(4,connection,connection+601*s));
  retry.started(connection);
  assert(!retry.active(4,connection,connection+600*s));
  retry.denied(6,connection,connection+2*s);
  assert(!retry.active(4,connection,connection+3*s));
  retry.denied(6,connection+700*s,connection+705*s);
  retry.started(connection);
  assert(retry.active(4,connection+700*s,connection+715*s));
}

static void check_blocked_launch() {
  using namespace idroid::service_script;
  struct P {
    bool used=true,exited=false,gui_client=true;
    int pid=311,ppid=1,host_pid=11169;
    uint64_t start_ticks=1;
    struct { int euid=501; } cred;
    std::atomic<unsigned> execs{1};
    std::atomic<uint64_t> service_connect_ns{105};
    std::string_view path="app";
  } table[1]{};
  struct Demand {
    struct {int pid=311,slot=0; uint64_t time=100;} recent[1];
    uint64_t interval=20;
    bool application_image(std::string_view image) const {return image=="app";}
  } demand;
  auto& p=table[0];
  auto match=[&] { return launching_client(table,demand,105,120); };
  assert(match() && !launching_client(table,demand,105,121));
  assert(!launching_client(table,demand,105,104) && !launching_client(table,demand,106,120));
  p.service_connect_ns=99; assert(!launching_client(table,demand,99,120)); p.service_connect_ns=105;
  ++p.pid; assert(!match()); --p.pid;
  ++p.execs; assert(!match()); --p.execs;
  ++p.cred.euid; assert(!match()); --p.cred.euid;
  p.exited=true; assert(!match()); p.exited=false;
  p.gui_client=false; assert(!match()); p.gui_client=true;
  p.path="helper"; assert(!match()); p.path="app";
  demand.recent[0].slot=-1; assert(!match()); demand.recent[0].slot=0;
  // Reproduce the 177-task Pro S cold launch with the same outstanding
  // growth. Retain the 320 MiB direct worker cost on both ledgers.
  idroid::pressure::DesktopUsage actual{4213060,177,177,114252};
  idroid::pressure::DesktopUsage waiting{3944044,175,175,0};
  assert(fits(waiting,640,5,false,true));
  assert(!fits(waiting,640,5) && !fits(waiting,640,3,false,true));
  assert(!fits(waiting,639,5,false,true));
  waiting.pending_kib=1; assert(!fits(waiting,640,5,false,true)); waiting.pending_kib=0;
  --waiting.measured; assert(!fits(waiting,640,5,false,true));
  waiting.live=waiting.measured=178;
  waiting.kib=4096ull<<10; assert(fits(waiting,640,4,false,true));
  ++waiting.kib; assert(!fits(waiting,640,4,false,true)); --waiting.kib;
  waiting.live=waiting.measured=179; assert(!fits(waiting,640,4,false,true));
  assert(fits(actual,640,3,match()) && !fits(actual,640,3));
  assert(!fits(actual,639,3,true) && !fits(actual,640,2,true));
  --actual.measured; assert(!fits(actual,640,3,true));
  actual.measured=actual.live=179; assert(!fits(actual,640,3,true));
  actual.measured=actual.live=178;
  actual.pending_kib=176ull<<10;
  assert(fits(actual,640,3,true));
  ++actual.pending_kib; assert(!fits(actual,640,3,true));
  actual.pending_kib=0; actual.kib=(5120-464)<<10;
  assert(fits(actual,640,3,true));
  ++actual.kib; assert(!fits(actual,640,3,true));
}

static void check_child() {
  using namespace idroid::service_script;
  using Budget=idroid::task_memory::ServiceBudget<5>;
  static_assert(helper_image(shell) && helper_image("/bin/sh") && helper_image(checker));
  static_assert(!helper_image("/tmp/bash") && !helper_image("/bin/bash.x"));
  struct P {
    bool used{}, exited{};
    int pid{}, ppid{}, host_pid{};
    const char* path=owner;
    struct { int ruid=0,euid=0; } cred;
    Reserve launch_reserve{};
    std::atomic<unsigned> execs{};
    unsigned forks{};
  } table[5]{};
  auto& p=table[0];
  p.used=true; p.pid=296; p.ppid=1; p.host_pid=9; p.execs=1;
  Budget::Total t{};
  t.live=t.measured=174; t.kib=3900000; t.pending_kib=277608;
  auto claim=[&](unsigned spare=640,uint64_t now=1000) {
    return child_slot(p,table,4,t,now,spare);
  };
  assert(claim()<0);
  p.launch_reserve=socket_service(100);
  assert(claim()==1 && claim(0)<0 && claim(640,100+Reserve::lifetime)<0);
  t.live=175; assert(claim()<0);
  t.gap_pid=p.pid; t.gap_host=p.host_pid;
  assert(claim()==1);
  t.gap_host++; assert(claim()<0); t.gap_host--;
  t.pending_kib=0; assert(claim()<0);
  t.measured=t.live;
  assert(claim(175)<0 && claim(176)==1);
  t.kib=(5120-176)<<10; assert(claim()==1);
  t.kib++; assert(claim()<0); t.kib--;
  t.live=t.measured=176; assert(claim()<0);
  t.live=t.measured=179; t.kib=4213060; t.pending_kib=114252;
  assert(claim()==1 && claim(639)<0);
  --t.measured; assert(claim()==1);
  ++t.gap_pid; assert(claim()<0); --t.gap_pid;
  t.live=t.measured=180; assert(claim()<0);
  t.pending_kib=0;
  t.live=t.measured=174;
  p.forks=1; assert(claim()<0); p.forks=0;
  p.execs=2; assert(claim()<0); p.execs=1;
  p.cred.euid=501; assert(claim()<0); p.cred.euid=0;
  table[4].used=true; table[4].ppid=p.pid;
  assert(claim()<0); table[4].ppid=1;
  table[1].used=true; assert(claim()==2);
  table[2].used=true; assert(claim()<0);
  // 21:13:34 on Pro S. One ordinary vacancy, one continuous
  // listener request. Neither position is available to siblings.
  P busy[12]{};
  idroid::pressure::DesktopUsage raw{4148604,182,182,0};
  auto retry=[&](unsigned spare=640,unsigned free=1,bool resumed=true) {
    return retry_slot(busy,raw,spare,free,resumed,6,12);
  };
  assert(retry()==11 && retry(639)<0 && retry(640,0)<0 && retry(640,1,false)<0);
  --raw.measured; assert(retry()<0); ++raw.measured;
  ++raw.pending_kib; assert(retry()<0); --raw.pending_kib;
  raw.live=raw.measured=184; assert(retry()<0); raw.live=raw.measured=182;
  raw.kib=(4224ull<<10)+1; assert(retry()<0); raw.kib=4148604;
  busy[7].used=true; busy[7].path="/usr/libexec/xpcproxy";
  assert(retry()<0); busy[7].used=false;
  auto& service=busy[11];
  service.pid=296; service.ppid=1; service.host_pid=9; service.used=true;
  service.execs=1; service.launch_reserve=socket_service(100);
  assert(retry()<0);
  t.live=t.measured=183; t.kib=4195800; t.pending_kib=65536;
  auto child=[&](unsigned spare=640) {
    return child_slot(service,busy,4,t,1000,spare,6,12);
  };
  assert(child()==10 && child(639)<0);
  busy[9].used=true; assert(child()<0); busy[9].used=false;
  busy[1].used=true; busy[1].ppid=service.pid; assert(child()<0); busy[1].used=false;
  ++service.execs; assert(child()<0); --service.execs;
  --t.measured; assert(child()<0);
  t.pending_kib=76ull<<10; t.gap_pid=service.pid; t.gap_host=service.host_pid;
  assert(child()==10); ++t.gap_host; assert(child()<0);
  ++t.measured; t.pending_kib=(96ull<<10)+1; assert(child()<0);
}

int main(int argc,char** argv) {
  using namespace idroid::service_script;
  namespace fs=std::filesystem;
  assert(argc==2);
  const std::string root=std::string(argv[1])+"/service-script";
  assert(fs::create_directory(root));
  check_listener();
  check_retry();
  check_blocked_launch();
  check_child();
  const std::string data=root+"/System/Volumes/Data";
  const auto kc=data+"/Library/Keychains/System.keychain", key=data+"/private/var/db/SystemKey";
  for (const auto& path:{root+shell,root+checker,root+security,kc,key})
    fs::create_directories(fs::path(path).parent_path());
  for (const auto* path:{shell,checker,security}) {
    std::ofstream(root+path)<<"#!/bin/bash\nexit 0\n";
    assert(!chmod((root+path).c_str(),0755));
  }
  auto resolve=[&](std::string_view path,bool follow,char* dest) {
    auto host=(follow ? root : data)+std::string(path);
    assert(host.size()<4096);
    strcpy(dest,host.c_str());
    return 0;
  };
  struct Parent {
    bool used=true,exited=false;
    int ppid=1;
    struct { int ruid=0,euid=0; } cred;
    const char* path=owner;
  } parent;
  assert(authorized(&parent,shell) && authorized(&parent,"/bin/sh") && authorized(&parent,owner));
  assert(!authorized(&parent,"/tmp/bash"));
  parent.exited=true;
  assert(!authorized(&parent,shell));
  parent.exited=false;
  parent.cred.euid=501;
  assert(!authorized(&parent,shell));
  parent.cred.euid=0;
  parent.ppid=42;
  assert(!authorized(&parent,shell));
  parent.ppid=1;
  parent.path="/tmp/systemkeychain";
  assert(!authorized(&parent,shell));
  auto plan=[&] { return prepare(true,checker,root,0,0,resolve); };
  assert(plan()==Result::Ready);
  const std::string native=root+"/images/image7";
  fs::create_directory(root+"/images");
  fs::copy_file(root+shell,native);
  auto mapped=[&](std::string_view path,bool follow,char* dest) {
    if (path!=shell) return resolve(path,follow,dest);
    strcpy(dest,native.c_str());
    return 0;
  };
  assert(prepare(true,checker,root,0,0,mapped,native.c_str())==Result::Ready);
  assert(prepare(true,checker,root,0,0,mapped)==Result::Unverified);
  assert(prepare(true,checker,root,0,0,mapped,"/other")==Result::Unverified);
  assert(prepare(true,checker,root,0,501,resolve)==Result::Skip);
  assert(prepare(true,checker,root,501,0,resolve)==Result::Skip);
  assert(prepare(true,"/tmp/a",root,0,0,resolve)==Result::Skip);
  assert(prepare(false,checker,root,0,0,resolve)==Result::Skip);
  assert(prepare(true,checker,root,0,0,[](const char*,bool,char*){return 1;})==Result::Unverified);
  for (auto& path:{kc,key}) {
    std::ofstream(path)<<"preserve";
    assert(plan()==Result::Existing && fs::file_size(path)==8);
    fs::remove(path);
    fs::create_symlink("missing",path);
    assert(plan()==Result::Existing);
    fs::remove(path);
  }
  assert(!interpreter("#!/bin/bash -c\n") && !interpreter("#!/bin/bash") && !interpreter("#!/bin/sh\n"));
  std::ofstream(kc)<<"store";
  std::ofstream(key)<<"key";
  assert(plan()==Result::Verify);
  assert(prepare(true,checker,root,0,0,resolve,nullptr,"/different")==Result::Unverified);
  int count=1;
  auto** args=static_cast<char**>(calloc(2,sizeof(char*)));
  args[0]=strdup("old");
  assert(verify(args,count) && count==4 && !args[4]);
  assert(!strcmp(args[0],security) && !strcmp(args[1],"-R"));
  assert(!strcmp(args[2],"show-keychain-info") && !strcmp(args[3],store));
  for (int i=0;i<count;++i) free(args[i]);
  free(args);
  fs::remove(kc);
  fs::remove(key);
  assert(!chmod((root+shell).c_str(),0644) && plan()==Result::Unverified);
  for (int n:{0,1,2}) {
    int count=n;
    auto** args=static_cast<char**>(calloc(n+1,sizeof(char*)));
    if (n) args[0]=strdup("old");
    if (n>1) args[1]=strdup("two words");
    assert(prepend(args,count) && count==(n==2 ? 3 : 2));
    assert(!strcmp(args[0],shell) && !strcmp(args[1],checker) && !args[count]);
    if (n>1) assert(!strcmp(args[2],"two words"));
    for (int i=0;i<count;++i) free(args[i]);
    free(args);
  }
  fs::remove_all(root);
  puts("Guest service retry, interpreter, argument boundaries and empty-volume guards passed");
}
