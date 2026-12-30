// SPDX-License-Identifier: GPL-3.0-or-later
#include "preview_login.h"
#include "mac_boot.h"
#include "mac_task_memory.h"
#include <atomic>
#include <cassert>
#include <unistd.h>

int main() {
  using namespace idroid::preview_login;
  using idroid::boot::Display;
  {
    DesktopRetry jobs{};
    const auto s=DesktopRetry::second, start=100*s;
    auto request=[&](const char* job, uint64_t dt, uint64_t input) {
      return jobs.retry(job,start+dt,input ? start+input : 0);
    };
    assert(!request("com.apple.periodic",0,0));
    assert(!request("com.apple.periodic",10*s,10*s));
    assert(!request("com.apple.poll",10*s,10*s));
    assert(!request("com.apple.late",10*s,8*s));
    assert(!request("org.example",10*s,10*s));
    assert(!request("com.apple.new",10*s,10*s));
    assert(!request("com.apple.new",10*s+123,10*s));
    assert(!request("com.apple.poll",11*s,10*s));
    assert(!request("com.apple.poll",20*s,20*s));
    assert(!request("com.apple.late",20*s,20*s));
    assert(!request("com.apple.periodic",20*s,20*s));
    assert(request("com.apple.new",20*s,20*s));
    assert(!request("com.apple.new",20*s,20*s));
    assert(!request("com.apple.new",30*s,30*s));
    struct P {
      bool used=true, exited=false, gui_client=false, content_worker=false, desktop_shell=true;
      int host_pid=42, pid=12;
      uint64_t start_ticks=100;
      struct { unsigned euid=501; } cred;
      const char* path=finder_path;
    } table[3];
    table[1].path="/System/Library/CoreServices/Dock.app/Contents/MacOS/Dock";
    table[2].used=false;
    using Ledger=idroid::task_memory::ServiceBudget<512>;
    Ledger::Total u{};
    u.live=u.measured=150;
    u.kib=2715148;
    u.newest_ns=start;
    auto fits=[&] { return jobs.fits(table,u,162,start,start-1,640); };
    assert(u.defer(false,true,true) && fits());
    assert(!jobs.fits(table,u,162,start,start,639));
    assert(!jobs.fits(table,u,162,start,start-500000000ull,640));
    u.measured--; assert(!fits()); u.measured++;
    u.pending_kib=1; assert(!fits()); u.pending_kib=0;
    u.newest_ns-=2*s; assert(!fits()); u.newest_ns=start;
    u.live=u.measured=154; assert(!fits()); u.live=u.measured=151;
    u.kib=2976ull<<10; assert(fits()); u.kib++; assert(!fits()); u.kib--;
    table[1].exited=true; assert(!fits()); table[1].exited=false;
    table[0].start_ticks=0; assert(!fits()); table[0].start_ticks=1;
    table[2].used=true; table[2].gui_client=true; assert(!fits());
    table[2].gui_client=false; table[2].content_worker=true; assert(!fits());
    table[2].content_worker=false;
    jobs.last_grant=start-14*s; assert(!fits());
    jobs.last_grant=start-15*s; jobs.slot=2; jobs.pid=table[2].pid; assert(!fits());
    table[2].pid++; assert(fits());
  }
  for (bool compatible : {false, true}) for (bool small : {false, true})
    for (bool readback : {false, true}) for (bool legacy : {false, true}) {
      const auto display = Display::select(compatible, small, readback);
      const char token = display.worker_profile(legacy);
      const std::string_view profile(&token, 1);
      assert(display.readback == (readback || compatible));
      assert(Display::worker_small(profile) == (small || compatible));
      assert(Display::defer_web(profile) == (legacy || compatible));
      assert((display == Display::select(true, false, false)) == compatible);
    }
  assert(!Display::worker_small("30") && !Display::defer_web("1\n"));
  const char* cmd[] = {"/bin/launchctl", "kickstart", "gui/501/com.apple.Finder", nullptr};
  const char* caller = "/Library/mine-desktop-backdrop";
  assert(!desktop_request(501,caller,cmd[0],cmd));
  cmd[2] = "gui/501/com.apple.Dock.agent";
  assert(desktop_request(501,caller,cmd[0],cmd));
  assert(!desktop_request(0,caller,cmd[0],cmd));
  assert(!desktop_request(501,"/bin/sh",cmd[0],cmd));
  assert(!desktop_request(501,caller,cmd[0],nullptr));
  cmd[3] = "-k";
  assert(!desktop_request(501,caller,cmd[0],cmd));
  cmd[3] = nullptr;
  cmd[2] = "gui/501/com.apple.Dock.agent.foo";
  assert(!desktop_request(501,caller,cmd[0],cmd));
  struct Child { bool used, exited; int pid, host_pid; uint64_t start_ticks; };
  struct Bootstrap {
    uint64_t started = 0;
    void begin(const Child* children, int slot, int pid, uint64_t now) {
      assert(slot == 0 && children[slot].pid == pid && children[slot].start_ticks);
      assert(!started);
      started = now;
    }
  } startup;
  Child children[] = {{true, false, 218, 400, 0}};
  PendingLogin fork{0,218,400,100};
  assert(!fork.reconcile(children,startup,101));
  children[0].start_ticks = 2;
  for (auto stale : {PendingLogin{0,217,400,100}, PendingLogin{0,218,399,100},
                     PendingLogin{1,218,400,100}}) {
    assert(!stale.reconcile(children,startup,102) && stale.slot == -1);
  }
  auto expired = fork;
  assert(!expired.reconcile(children,startup,100 + retry_ns) && expired.slot == -1);
  auto dead = fork;
  children[0].exited = true;
  assert(!dead.reconcile(children,startup,103) && dead.slot == -1);
  children[0].exited = false;
  assert(!fork.reconcile(children,startup,99));
  assert(fork.reconcile(children,startup,104) && startup.started == 100);
  assert(!fork.reconcile(children,startup,105));
  assert(!(PendingLogin{0,218,400,106}.reconcile(children,startup,107)));
  Splash screen;
  const char* finder = "exec /System/Library/CoreServices/Finder.app/Contents/MacOS/Finder: dyld 0x10";
  const char* backdrop = "macOS PTY input method ready /Library/mine-desktop-backdrop uid 501";
  const char* dock = "macOS desktop dock overlay";
  {
    Splash gui;
    const auto* server = "exec /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer: dyld 0x10";
    gui.observe_server(server);
    gui.observe(finder, 50);
    gui.observe(backdrop, 70);
    gui.observe(dock, 80);
    gui.initial_swap = 13;
    gui.observe_server("ikernel: pid 12 (/tmp/WindowServer) exits, status 0x6");
    assert(!gui.pending());
    gui.observe_server("ikernel: pid 102 (/System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer) exits, status 0x6");
    gui.observe(dock, 90);
    assert(gui.server_down && gui.pending() && !gui.waiting(100,13) && !gui.initial_swap && !gui.dock_ms);
    gui.observe_server(server);
    assert(!gui.server_down && gui.server_seen && !gui.waiting(110));
    gui.observe(finder, 120);
    assert(gui.waiting(121));
    gui.observe_server(server);
    assert(gui.pending() && !gui.finder_ms);
  }
  screen.observe("panel first frame", 1);
  assert(!screen.finder_ms && !screen.backdrop_ms);
  screen.observe(finder, 100);
  screen.observe("exec /Library/mine-desktop-backdrop: dyld 0x10", 105);
  screen.observe("macOS PTY input method ready /Library/mine-desktop-backdrop uid 502", 110);
  assert(!screen.backdrop_ms);
  assert(screen.waiting(60000) && !Splash(screen).waiting(75100));
  screen.observe(backdrop, 60100);
  screen.observe("exec /System/Library/CoreServices/Dock.app/Contents/MacOS/Dock: dyld 0x10", 61000);
  screen.observe("macOS desktop dock accepted", 61010);
  screen.observe("macOS desktop dock window", 61020);
  assert(screen.dock_ms == 61020 && screen.pending() && screen.waiting(71000, 30));
  assert(screen.pending() && screen.waiting(61600) && !Splash(screen).waiting(75100));
  screen.observe(dock, 62000);
  assert(!screen.pending() && screen.waiting(63499) && !Splash(screen).waiting(63500, 0, false));
  screen.initial_swap = 6;
  assert(!Splash(screen).waiting(75100, 6)); // absolute deadline still wins
  assert(screen.waiting(64000, 6) && !screen.waiting(64000, 9));
  assert(!screen.waiting(64500, 9, false)); // ordinary fallback after reveal
  screen = {};
  screen.observe(dock, 5);
  screen.observe(backdrop, 10);
  screen.observe(finder, 5000);
  screen.observe(finder, 6000);
  assert(screen.waiting(5000) && !Splash(screen).waiting(6500));
  // Pro S: three swaps before a long blocked readback. The early swaps
  // must not expose a black desktop. Either path can subsequently recover.
  screen.initial_swap = 5;
  assert(screen.waiting(5300, 8, true, 10));
  // ArkUI still has its last Vulkan image while the first readback waits.
  auto stale_direct = screen;
  assert(stale_direct.waiting(6500, 9, true, 10, 9));
  assert(stale_direct.waiting(17500, 9, true, 10, 9));
  assert(!Splash(stale_direct).waiting(24500, 12, true, 10, 9));
  assert(!stale_direct.waiting(24500, 9, false, 11, 9));
  assert(screen.waiting(6500, 8, false, 11));
  assert(screen.waiting(17500, 8, false, 11));
  assert(!Splash(screen).waiting(24500, 36, true, 11));
  assert(!Splash(screen).waiting(24500, 8, false, 12));
  assert(!Splash(screen).waiting(35000, 8, false, 11));
  assert(screen.waiting(24500, 10, false, 12));
  assert(!screen.waiting(25000, 10, false, 13));
  screen = {};
  screen.observe(dock, 5);
  screen.observe(backdrop, 10);
  screen.observe(finder, 5000);
  screen.initial_swap = 6;
  assert(screen.waiting(34999, 6) && !screen.waiting(35000, 6));
  screen = {};
  screen.observe(finder, 1);
  screen.observe(backdrop, 5);
  screen.observe("macOS desktop dock custom", 30);
  assert(!screen.pending() && !screen.waiting(1505));
  // Active boot shader compilation / alternate prewarm holds the splash screen
  // until compilation finishes and a fresh frame lands, within the 75 s cap.
  screen = {};
  screen.observe(finder, 1000);
  screen.observe(backdrop, 1200);
  screen.observe(dock, 1500);
  screen.initial_swap = 4;
  assert(screen.waiting(3500, 8, true, 0, 0, true));
  assert(screen.waiting(42000, 9, true, 0, 0, true));
  assert(!Splash(screen).waiting(76000, 9, true, 0, 0, true));  // 75 s cap wins
  assert(!Splash(screen).waiting(42500, 9, true, 0, 0, false)); // >30 s past latest reveals immediately
  screen = {};
  screen.observe(finder, 1000);
  screen.observe(backdrop, 1200);
  screen.observe(dock, 1500);
  screen.initial_swap = 4;
  assert(screen.waiting(5000, 8, true, 0, 0, true));
  assert(screen.waiting(5500, 8, true, 0, 0, false));   // waits for one post-compile swap
  assert(!screen.waiting(5600, 9, true, 0, 0, false));  // fresh swap reveals desktop
  assert(!screen.waiting(5700, 9, true, 0, 0, true));   // never brings splash back after reveal
  screen = {};
  assert(screen.pending() && !screen.dock_ms && !screen.custom);
  struct Process { bool used, exited; int host_pid; uint64_t start_ticks; const char* path; };
  Process p[] = {
    {true, false, 80, 10, "/System/Library/CoreServices/UserAccountUpdater"},
    {false, false, 99, 11, "/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder"}
  };
  assert(active(p, 1, 90000000000ull));
  assert(active(p, 1, 1 + burst_ns));
  assert(active(p, 1, retry_ns));
  assert(!active(p, 1, 1 + retry_ns));
  assert(!active(p, 0, 20));
  assert(!active(p, 20, 19));
  BootstrapCredit credit{};
  assert(credit.allow(p, 149, 150, false, false));
  assert(!credit.allow(p, 150, 150, false, false));
  assert(!credit.allow(p, 111, 150, true, false));
  assert(credit.allow(p, 141, 150, true, true));
  assert(!credit.allow(p, 142, 150, true, true) && !credit.allow(p, 0, 7, true, true));
  p[1].used = true;
  p[1].start_ticks = 0;
  assert(credit.allow(p, 111, 150, true, true));
  p[1].start_ticks = 11;
  assert(!credit.allow(p, 111, 150, true, false));
  assert(credit.closed && !credit.allow(p, 111, 150, true, true));
  BootstrapCredit late{};
  assert(!late.allow(p, 111, 150, false, false));
  assert(!active(p, 1, 2));
  p[1].exited = true;
  assert(!credit.allow(p, 111, 150, true, true));
  assert(!late.allow(p, 111, 150, true, true));
  assert(BootstrapCredit{}.allow(p, 111, 150, true, true));
  assert(active(p, 1, 2));
  p[0].exited = true;
  assert(!active(p, 1, 2));
  p[0].exited = false;
  p[0].start_ticks = 0;
  assert(!active(p, 1, 2));
  struct Live { bool used, exited; int host_pid; uint64_t start_ticks; const char* path; bool gui_client; };
  Live live[] = {{true,false,2,1,p[0].path,false},{true,false,3,2,"/bin/sh",false}};
  LoginStall stall;
  for (int i=0; i<16; ++i) assert(!stall.observe(live,1,10000000000ull+i));
  assert(!stall.observe(live,1,60000000000ull));
  live[1].gui_client = true;
  assert(!stall.observe(live,1,61000000000ull));
  live[1].gui_client = false;
  live[1].path = p[1].path;
  assert(!stall.observe(live,1,62000000000ull));
  live[1].path = "/System/Library/CoreServices/Dock.app/Contents/MacOS/Dock";
  assert(!stall.observe(live,1,63000000000ull));
  live[1].exited = true;
  assert(stall.observe(live,1,64000000000ull));
  stall.sent = true;
  assert(!stall.observe(live,1,65000000000ull));
  int fd[2];
  assert(!socketpair(AF_UNIX,SOCK_STREAM,0,fd));
  idroid::boot::Session session;
  assert(session.reserve());
  session.pid = 12;
  const char* mode = "macos-native-full-desktop";
  const auto eligible = [&] {return session.needs_login_restart(fd[0],mode,3);};
  assert(!eligible());
  assert(idroid::boot::notify_login_stall(fd[1]));
  assert(!eligible());
  session.fresh_login = true;
  assert(!session.needs_login_restart(fd[0],mode,4));
  assert(!session.needs_login_restart(fd[0],"other",3));
  assert(eligible());
  auto cancelled = session;
  assert(cancelled.stop()==12 && !cancelled.needs_login_restart(fd[0],mode,3));
  session.login_restart = true;
  assert(!eligible() && session.finish(SIGTERM,false,mode,3));
  session.pid = 13;
  assert(!eligible() && !session.finish(SIGTERM,false,mode,3));
  assert(session.reserve() && !session.fresh_login && !session.login_restart);
  close(fd[0]);
  close(fd[1]);
  {
    struct Proxy {
      bool used=true,exited=false,gui_client=false;
      int pid=201,ppid=1,host_pid=10720;
      uint64_t start_ticks=5640405,proxy_since=1;
      const char* path="/usr/libexec/xpcproxy";
      std::atomic<unsigned> proxy_step{3},execs{0};
    } jobs[3]{};
    jobs[1].path=finder_path;
    jobs[1].pid=247;
    jobs[2].used=false;
    WindowHandoff wm;
    wm.arm("com.apple.WindowManager.agent.helper",0,201,1);
    assert(wm.slot==-1);
    wm.arm("com.apple.WindowManager.agent",0,201,1);
    constexpr uint64_t deadline=45000000002ull;
    assert(!wm.observe(jobs,2) && !wm.observe(jobs,deadline-1));
    assert(wm.observe(jobs,deadline));
    auto retry=[&]{auto copy=wm; return copy.observe(jobs,deadline);};
    ++jobs[0].start_ticks; assert(!retry()); --jobs[0].start_ticks;
    ++jobs[0].execs; assert(!retry()); --jobs[0].execs;
    ++jobs[0].pid; assert(!retry()); --jobs[0].pid;
    ++jobs[0].proxy_step; assert(!retry()); --jobs[0].proxy_step;
    jobs[1].exited=true; assert(!retry()); jobs[1].exited=false;
    jobs[2].used=true; jobs[2].gui_client=true; assert(!retry());
    jobs[2].gui_client=false;
    jobs[2].path="/System/Library/CoreServices/Dock.app/Contents/MacOS/Dock";
    assert(!wm.observe(jobs,deadline+1) && wm.closed);
    Splash state;
    state.server_seen=true;
    state.finder_ms=10;
    assert(state.before_desktop(60000,2,0) && !state.before_desktop(75010,2,0));
    assert(!state.before_desktop(60000,3,0) && !state.before_desktop(60000,0,3));
    state.backdrop_ms=15; assert(!state.before_desktop(60000,2,0));
    state.backdrop_ms=0; state.revealed=true; assert(!state.before_desktop(60000,2,0));
    assert(!socketpair(AF_UNIX,SOCK_STREAM,0,fd));
    session.pid=17;
    assert(idroid::boot::notify_login_stall(fd[1],true));
    assert(!session.needs_login_restart(fd[0],mode,3,true));
    assert(!session.needs_login_restart(fd[0],mode,4));
    assert(session.needs_login_restart(fd[0],mode,4,true));
    auto stopped=session;
    stopped.stop();
    assert(!stopped.needs_login_restart(fd[0],mode,4,true));
    session.window_restart=true;
    assert(session.finish(SIGTERM,false,mode,4));
    session.pid=18;
    assert(!session.needs_login_restart(fd[0],mode,4,true) && !session.finish(SIGTERM,false,mode,4));
    close(fd[0]);
    close(fd[1]);
  }
  struct Total { unsigned live, measured; uint64_t kib; };
  struct Worker {
    bool used, exited, gui_client;
    int pid,host_pid;
    uint64_t start_ticks;
    const char* path;
    std::atomic<const void*> audit;
  };
  struct Login { int anchor,pid,host; uint64_t birth,started; } aqua{1,222,499,8,100};
  Worker jobs[208]{};
  auto& agent=jobs[1];
  agent.used=true;
  agent.path="/System/Library/CoreServices/UserEventAgent";
  agent.pid=222; agent.host_pid=499; agent.start_ticks=8; agent.audit=&aqua;
  auto claim=[&](Total t, uint64_t now=101) {
    return aqua_slot(jobs,aqua,t,&aqua,now,162,8);
  };
  Total measured{161,159,3869756};
  static_assert(handoff_job("com.apple.systemsettingsagent"));
  static_assert(handoff_job("com.apple.mbbackgrounduseragent"));
  static_assert(!handoff_job("com.apple.systemsettingsagent.instance"));
  static_assert(!handoff_job("com.apple.AppSSODaemon"));
  static_assert(rendering_job("com.apple.xtyped") && rendering_job("com.apple.FontWorker"));
  static_assert(rendering_job("com.apple.iconservices.iconservicesagent"));
  static_assert(!rendering_job("com.apple.xtyped.extra") && !rendering_job("com.apple.iconservices.iconservicesd"));
  jobs[2].used=true; jobs[2].path="/System/Library/CoreServices/Dock.app/Contents/MacOS/Dock";
  assert(claim(measured)==-1);
  auto render=[&](uint64_t now=101) {
    return aqua_slot(jobs,aqua,measured,nullptr,now,159,3,true);
  };
  assert(render()==159 && render(100+burst_ns)==-1);
  jobs[2].gui_client=true; assert(render()==-1); jobs[2].gui_client=false;
  for (int i=159;i<162;++i) {
    assert(render()==i);
    jobs[i].used=true; jobs[i].path="/usr/libexec/xpcproxy";
  }
  assert(render()==-1);
  jobs[2].used=false;
  assert(claim(measured)==162);
  assert(claim(measured,99)==-1 && claim(measured,burst_ns+100)==-1);
  assert(claim({161,144,3869756})==-1 && claim({161,161,4077ull<<10})==-1);
  assert(aqua_slot(jobs,aqua,measured,nullptr,101,162,8)==162);
  assert(aqua_slot(jobs,aqua,measured,&aqua,101,207,8)==-1);
  agent.audit=&measured; assert(claim(measured)==-1); agent.audit=&aqua;
  agent.start_ticks++; assert(claim(measured)==-1); agent.start_ticks--;
  agent.exited=true; assert(claim(measured)==-1); agent.exited=false;
  agent.gui_client=true; assert(claim(measured)==-1); agent.gui_client=false;
  for (int i=162;i<170;++i) {
    assert(claim(measured)==i);
    jobs[i].used=true; jobs[i].path="/usr/libexec/xpcproxy";
  }
  assert(claim(measured)==-1);
  assert(aqua_slot(jobs,aqua,measured,nullptr,101,162,10)==170);
  jobs[170].used=true; jobs[170].path="/usr/libexec/xpcproxy";
  assert(aqua_slot(jobs,aqua,measured,nullptr,101,162,10)==171);
  jobs[171].used=true; jobs[171].path="/usr/libexec/xpcproxy";
  assert(aqua_slot(jobs,aqua,measured,nullptr,101,162,10)==-1);
  LoginClients clients;
  assert(clients.request("com.apple.appleaccountd",1));
  assert(clients.request("com.apple.SetStoreUpdateService",1));
  assert(!clients.request("com.apple.appleaccountd",3000000001ull));
  assert(clients.request("com.apple.appleaccountd",9000000001ull));
  assert(!clients.request("com.apple.appleaccountd.other",1) && !clients.request(nullptr,1));
  // Two samples from a fresh Pro S boot with a blocked account updater.
  assert(fits(Total{140,140,3370048},159));
  assert(fits(Total{136,136,3281352},159));
  assert(fits(Total{158,79,3564ull << 10},159));
  assert(!fits(Total{158,79,(3564ull << 10) + 1},159));
  assert(!fits(Total{159,159,1},159));
  assert(!fits(Total{140,69,1},159));
  assert(!fits(Total{140,141,1},159));
  assert(!fits(Total{140,140,0},159));
  assert(!fits(Total{157,157,3805428},159));
  Process table[208]{};
  for (unsigned i = 0; i < 157; ++i) table[i].used = true;
  const auto retry = [&](Total t, bool scoped = false) { return retry_fits(t,table,159,scoped); };
  assert(retry({157,157,3805428}));
  assert(retry({157,79,3820ull << 10}));
  assert(!retry({157,79,3821ull << 10}));
  // First import on a 24 GB Pro S. The three other live processes
  // occupy reserved slots, not the two remaining ordinary positions.
  table[162].used = table[179].used = table[181].used = true;
  assert(!retry_fits(Total{160,160,3940796},table,157,true));
  assert(retry({159,159,3916796}));
  assert(retry({160,160,3940796}));
  assert(retry({160,144,4076ull << 10}));
  assert(!retry({160,143,3940796}));
  assert(!retry({160,160,(4076ull << 10) + 1},true));
  assert(!retry({160,161,3940796}));
  assert(!retry({160,160,0}));
  table[157].used = true;
  assert(!retry({161,161,3940796}));
  assert(retry({161,161,3940796},true));
  table[158].used = true;
  assert(!retry({162,162,3940796},true));
  struct Slow { bool retried(const char*, uint64_t group, uint64_t) { return group == 1; } };
  struct Fast { bool repeated(const char*, uint64_t, uint64_t group) { return group == 2; } };
  RetryWindow<Slow, Fast> retries;
  assert(!retries.request(nullptr,1,1,true));
  assert(!retries.request("org.example",1,1,true));
  assert(!retries.request("com.apple.example",3,1,true));
  assert(!retries.request("com.apple.example",1,1,false));
  assert(retries.request("com.apple.example",1,1,true));
  assert(!retries.request("com.apple.example",2,1000000000ull,true));
  assert(retries.request("com.apple.example",2,1000000001ull,true));
  assert(!retries.request("com.apple.example",1,2,true));
}
