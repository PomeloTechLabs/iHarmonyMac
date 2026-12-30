// SPDX-License-Identifier: GPL-3.0-or-later

#include "proc.h"
#include "audit_device.h"
#include "sysv_sem.h"
#include "sysv_shm.h"
#include "mac_qos.h"
#include "mac_task_memory.h"
#include "mac_memory_priority.h"
#include "mac_idle_pageout.h"
#include "preview_login.h"
#if defined(MINE_DESKTOP_PROBE)
#include "mac_desktop_probe.h"
#endif

#include "gpu.h"
#include "host_memory.h"
#include "iokit.h"
#include "iosurface.h"

#include <fcntl.h>
#if defined(__OHOS__)
#include <malloc.h>
#endif
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <utility>
#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <cstring>

#include "commpage.h"
#include "darwin.h"
#include "ipc.h"
#include "kevent.h"
#include "loader.h"
#include "mac_inherited_text.h"
#include "mac_service_script.h"
#include "log.h"
#include "path.h"
#include "mac_pipe.h"
#include "mac_orphans.h"
#include "mac_spawn_session.h"
#include "mac_spawn_files.h"
#include "setup_disk.h"
#include "system_jobs.h"
#include "shm.h"
#include "signals.h"
#include "mac_signal.h"
#include "mac_async_signal.h"
#include "threads.h"
#include "vm.h"
#include "mac_reclaim.h"
#include "mac_boot.h"
#include "mac_cache_dir.h"
#include "mac_container_identity.h"
#include "mac_provider_dependency.h"
#include "mac_abi.h"
#include "../sdk/include/mine/kinfo_abi.h"
#include "mac_process_list.h"
#include "mac_task_metrics.h"
#include "mac_proc_identity.h"

namespace idroid {
extern char g_exe_path[1024];
}

namespace idroid::proc {
const char* g_guest_env[16];
int g_nguest_env = 0;
const char* g_panel_env = nullptr;
namespace {

namespace d = idroid::darwin;
constexpr int kMaxProcs = 512;
// Process-local, inherited by fork and exec. launchd must be able to start
// a GUI app even when all background slots are busy and no PTY exists yet.
static preview_login::WindowHandoff window_handoff{};
bool desktop_application = false;
// Enumerate launchd GUI jobs in this login session, including jobs which
// have not yet created a window. Only publish guest process identifiers.
template<class Table>
static unsigned gui_pids(const Table& procs, unsigned uid, int32_t* dst, unsigned cap) {
  unsigned count=0;
  for (const auto& p:procs) {
    if (!p.used || p.exited || !p.gui_client || p.host_pid<=0 || p.pid<=1 ||
        p.cred.euid!=uid || p.cred.ruid!=uid) continue;
    if (count==cap) break;
    dst[count++]=p.pid;
  }
  return count;
}
bool application_request(int parent, const char* path, char* const* args) {
  if (parent != 1 || strcmp(path, "/usr/libexec/xpcproxy") || !args) return false;
  // On 26B131 one on-demand LaunchAgent has ProcessType=App, a Mach
  // endpoint and a Program under /System/Applications, without KeepAlive
  // or RunAtLoad. The Apple menu launches System Information by its label.
  // Match only xpcproxy's job argument, never a later argument or a prefix.
  if (args[0] && args[1] && !strcmp(args[1], "com.apple.systemprofiler")) return true;
  for (; *args; ++args)
    if (!strncmp(*args, "application.", 12) && (*args)[12]) return true;
  return false;
}

// A foreground login request also needs a short-lived XPC process when
// the background pool is full. Only its launch uses the interactive pool.
// Do not classify the service or its child processes as GUI applications.
bool foreground_service_request(int parent, const char* path, char* const* args) {
  if (parent != 1 || strcmp(path, "/usr/libexec/xpcproxy") || !args) return false;
  constexpr char prefix[] = "com.apple.security.authhost.";
  for (; *args; ++args) {
    if (!strcmp(*args, "com.apple.security.authhost") ||
        (!strncmp(*args, prefix, sizeof(prefix) - 1) && (*args)[sizeof(prefix) - 1]))
      return true;
  }
  return false;
}

constexpr int kDesktopBudget = 208;
// Terminal's login and shell can coexist with Safari.History. Leave
// room for the command and its children when a page is loading.
constexpr int kDesktopApps = kDesktopBudget - 6;
constexpr int kDesktopWeb = kDesktopApps - 4;
// The old and new pages can overlap during navigation. Account for
// both input services, per-page audio helpers, GPU and networking.
// Reserve two positions for the per-user network and association
// services even when other jobs start first during Aqua login.
// A reopened browser may need two more workers while prior helpers are
// draining. One position after the text-input pair is for its GPU only:
// otherwise a new page can take the renderer's last place and wait for it.
constexpr int kDesktopServices = kDesktopWeb - 17;
// Login, shell, script and a four-stage pipeline can overlap while
// Safari.History and the AppKit file panel occupy their two low slots.
constexpr int kCommandFirst = kDesktopServices - 3;
constexpr bool command_position(int k) { return k >= kCommandFirst && k < kDesktopServices; }
constexpr int kDesktopRenderer = kDesktopServices + 2;
constexpr int kDesktopSupport = kDesktopApps - 2;
constexpr int kDesktopContent = kDesktopApps - 1;

int slot_limit(bool app_request = false) {
#if defined(__OHOS__)
  if (getenv("MINE_TEST_VIRTUAL_DISPLAY")) {
    // Keep app and PTY headroom inside the compact desktop budget.
    // Only new processes consume a slot. An exec keeps its existing slot.
    if (trap::has_terminal() || (desktop_application && trap::launching_terminal()))
      return kDesktopBudget;
    if (app_request || desktop_application) return kDesktopApps;
    return kDesktopServices;
  }
#else
  (void)app_request;
#endif
  return kMaxProcs;
}
// Launchd names an instance with either the exact XPC service name or
// the service name plus a UUID. Do not give arbitrary suffixes or other
// WebKit services access to interactive slots.
static bool desktop_instance_id(const char* id) {
  if (strlen(id) != 36) return false;
  for (int i = 0; i < 36; ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (id[i] != '-') return false;
    } else if (!strchr("0123456789abcdefABCDEF", id[i])) return false;
  }
  return true;
}

bool desktop_xpc_instance(const char* label, const char* service) {
  const size_t n = strlen(service);
  if (strncmp(label, service, n)) return false;
  return !label[n] || (label[n]=='.' && desktop_instance_id(label+n+1));
}

static bool web_content_job(const char* label) {
  return label && (desktop_xpc_instance(label, "com.apple.WebKit.WebContent") ||
                   desktop_xpc_instance(label, "com.apple.WebKit.WebContent.EnhancedSecurity"));
}

// Only names declared by system Settings UI extensions are candidates.
static const char* settings_pane(const char* label) {
  return ::idroid::system_jobs::settings_panes.find(label);
}

// Foreground XPC jobs prefer ordinary slots, then the low end of the
// GUI reserve. WebContent and per-client audio helpers may share one
// GUI position only after the WebKit and support pools are full.
// The Settings pane may borrow one PTY slot. Never promote children.
int desktop_ui_limit(int base, int parent, const char* path, char* const* args) {
  if (base != kDesktopServices || parent != 1 ||
      strcmp(path, "/usr/libexec/xpcproxy") || !args) return base;
  // WebKit's first media pipeline synchronously waits for PowerLog's
  // client registration. If launchd cannot run the XPC job, its reply
  // right can stay queued until the next 10 s retry. Share the existing
  // web pool only for the registration job itself, never its descendants.
  if (args[0] && args[1] &&
      !strcmp(args[1], "com.apple.PerfPowerTelemetryClientRegistrationService"))
    return kDesktopWeb;
  // A UIKit app can block before its first window while launchd still
  // holds this listener. Reuse the UI helper pool on demand. Do not
  // promote descendants or allocate another slot.
  if (args[0] && args[1] && !strcmp(args[1], "com.apple.uikitsystemapp"))
    return kDesktopWeb;
  // The per-user insertion point view is requested before the menu and
  // switcher. Keep their two narrow slots and the GPU position available.
  // Only the actual launchd XPC label can use the wider helper pool.
  if (args[0] && args[1] &&
      !strcmp(args[1], "com.apple.TextInputUI.xpc.CursorUIViewService"))
    return kDesktopWeb;
  if (args[0] && settings_pane(args[1]))
    return kDesktopApps + 1;
  for (; *args; ++args) {
    // A restored page may ask the per-user network proxy for configuration
    // before the first navigation commits. Keep the app and PTY slots free.
    if (!strcmp(*args, "com.apple.networkserviceproxy") ||
        !strcmp(*args, "com.apple.swcd")) return kDesktopWeb;
    // Local AVSampleBufferAudioRenderer needs a CoreMedia routing context
    // before accepting any samples. launchd selects its provider via the
    // system feature flag. Share the existing web pool, never a PTY slot.
    if (!strcmp(*args, "com.apple.audio.systemsoundserverd") ||
        !strcmp(*args, "com.apple.AirPlayXPCHelper") ||
        !strcmp(*args, "com.apple.audiomxd")) return kDesktopWeb;
    // The per-user media accessibility service supplies caption preferences.
    // Keep the UI server and any per-client helpers at their existing limits.
    if (!strcmp(*args, "com.apple.accessibility.mediaaccessibilityd")) return kDesktopWeb;
    // Safari's per-login launch agent is requested at first navigation.
    // Share the web allowance without promoting sync or notification jobs.
    if (!strcmp(*args, "com.apple.SafariLaunchAgent")) return kDesktopWeb;
    // The loginwindow instance exits on switch to Aqua. IMK needs a
    // new per-login agent even when the ordinary service pool is full.
    // Never allocate the renderer, foreground or shell reservations.
    if (!strcmp(*args, "com.apple.imklaunchagent")) return kDesktopWeb;
    // LaunchServices can wait for the per-user UI agent before opening
    // a desktop app. Do not give its children or a similarly named job
    // any application, terminal or dedicated renderer reservation.
    if (!strcmp(*args, "com.apple.coreservices.uiagent")) return kDesktopWeb;
    // The registrar is shared, but each WebKit client can be blocked
    // waiting for its own SandboxHelper, even after WebContent started.
    // Safari waits for its own file access broker before committing
    // local documents. Keep that job inside the helper pool.
    if (!strcmp(*args, "com.apple.Safari.SandboxBroker") ||
        !strcmp(*args, "com.apple.bsd.dirhelper") ||
        !strcmp(*args, "com.apple.audio.AudioComponentRegistrar") ||
        !strcmp(*args, "com.apple.cvmsServ")) return kDesktopSupport;
    // Navigation can request both services before the previous page
    // relinquishes its content and audio slots.
    if (!strcmp(*args, "com.apple.audio.SandboxHelper") ||
        !strcmp(*args, "com.apple.webprivacyd") ||
        !strcmp(*args, "com.apple.Safari.SafeBrowsing.Service")) return kDesktopContent;
    // The Aqua desktop and its one-shot local WebKit initialization
    // start under launchd. Do not promote their children.
    if (!strcmp(*args, "dev.mine.desktop.backdrop") ||
        !strcmp(*args, "dev.mine.desktop.webstart")) return kDesktopWeb;
    // The menu starts the switcher and remains alive while it runs.
    // Use ordinary slots first, then at most the first two shared slots.
    if (!strcmp(*args, "com.apple.TextInputSwitcher") ||
        !strcmp(*args, "com.apple.TextInputMenuAgent")) return kDesktopServices + 2;
    if (web_content_job(*args)) return kDesktopContent;
    // WebKit's GPU requests its own compiler and video decoder. They
    // can block the page even after WebContent and its GPU are ready.
    // Do not give either the reserved renderer or application positions.
    if (desktop_xpc_instance(*args, "com.apple.WebKit.Networking") ||
        desktop_xpc_instance(*args, "com.apple.WebKit.GPU") ||
        desktop_xpc_instance(*args, "com.apple.MTLCompilerService") ||
        !strcmp(*args, "com.apple.coremedia.videodecoder")) return kDesktopWeb;
  }
  return base;
}

bool renderer_request(int limit, int parent, const char* path, char* const* args) {
  if (limit != kDesktopWeb || parent != 1 || strcmp(path, "/usr/libexec/xpcproxy") || !args)
    return false;
  for (; *args; ++args)
    if (desktop_xpc_instance(*args, "com.apple.WebKit.GPU")) return true;
  return false;
}

// The history service is requested at first navigation, before WebContent.
// It may share the single existing Settings overflow position, but must
// never take one of the WebKit, app or terminal positions.
bool navigation_request(int limit, int parent, const char* path, char* const* args) {
  if (limit != kDesktopServices || parent != 1 || strcmp(path, "/usr/libexec/xpcproxy") || !args)
    return false;
  for (; *args; ++args)
    if (!strcmp(*args, "com.apple.Safari.History")) return true;
  return false;
}

// Finder and the Aqua shell are launchd jobs, not application.* requests.
// Only a direct launch from PID 1 may borrow an existing desktop slot.
// Children retain the ordinary service policy.
bool desktop_shell_request(int limit, int parent, const char* path, char* const* args) {
  if (limit != kDesktopServices || parent != 1 || strcmp(path, "/usr/libexec/xpcproxy") ||
      !args || !args[0] || !args[1]) return false;
  return !strcmp(args[1], "com.apple.Finder") || !strcmp(args[1], "com.apple.SystemUIServer.agent") ||
         !strcmp(args[1], "com.apple.MenuBarAgent") || !strcmp(args[1], "com.apple.Dock.agent");
}

// Leave the high end of the ordinary pool unallocated in the memory
// experiment. Do not evict existing processes or renumber the protected
// app, terminal, renderer and on-demand service positions.
constexpr int kDesktopHeadroom = 16;
static bool reserve_memory() {
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  static const bool enabled = getenv("MINE_TEST_RESERVE_MEMORY") != nullptr;
  return enabled;
#else
  return false;
#endif
}
// Compare a smaller background pool against the normal desktop while
// retaining the same command, navigation and demand admission policies.
static bool background_budget() {
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  static const bool enabled = getenv("MINE_TEST_SERVICE_BUDGET") != nullptr;
  return enabled;
#else
  return false;
#endif
}
constexpr int kBackgroundReserve = 12;
// These launchd services supply desktop resources. They may compete for
// ordinary foreground capacity, never the shell or renderer positions.
static bool desktop_resource(int limit, int parent, const char* path, char* const* argv) {
  if (limit != kDesktopServices || parent != 1 || !path || strcmp(path,"/usr/libexec/xpcproxy") ||
      !argv || !argv[0] || !argv[1]) return false;
  // fontd requests FontWorker. Deferring its parent stalls Finder,
  // the menu bar and Dock icon rendering before the worker is requested.
  // Finder also waits on the user account service before restoring
  // its first window. This is not the separate media account service.
  return !strcmp(argv[1],"com.apple.accountsd") ||
         // Finder restores saved windows through the shared lists and
         // provider services. Keep them in the ordinary desktop pool.
         !strcmp(argv[1],"com.apple.coreservices.sharedfilelistd") ||
         !strcmp(argv[1],"com.apple.FileProvider") ||
         // The Aqua instance hosts cross-process views. The instance
         // in the login domain exits before Settings can use it.
         !strcmp(argv[1],"com.apple.ViewBridgeAuxiliary") ||
         // Safari can stall before committing an ordinary HTTPS page
         // while its session agent repeatedly fails to start.
         !strcmp(argv[1],"com.apple.AppSSOAgent") ||
         // Apps calling DeviceCheck synchronously block on the Aqua
         // on-demand daemon (15 MiB pressured-exit) before showing UI.
         !strcmp(argv[1],"com.apple.devicecheckd") ||
         !strcmp(argv[1],"com.apple.pluginkit.pkd") ||
         !strcmp(argv[1],"com.apple.audio.coreaudiod") ||
         !strcmp(argv[1],"com.apple.audio.DriverHelper") ||
         !strcmp(argv[1],"com.apple.xtyped") ||
         !strcmp(argv[1],"com.apple.FontWorker") ||
         !strcmp(argv[1],"com.apple.iconservices.iconservicesagent") ||
         !strcmp(argv[1],"com.apple.FileCoordination");
}

// Delaying the first user session's trust and UI agents can block
// several clients at once. In the window-reserve trial only, keep
// these requests inside the existing desktop allocation. Never extend
// the slot limit or promote jobs started by their children.
static bool login_dependency(bool trial,int limit,int parent,const char* path,char* const* argv) {
  if (!trial || limit!=kDesktopServices || parent!=1 || !path ||
      strcmp(path,"/usr/libexec/xpcproxy") || !argv || !argv[0] || !argv[1]) return false;
  return !strcmp(argv[1],"com.apple.cfprefsd.xpc.agent") ||
         !strcmp(argv[1],"com.apple.distnoted.xpc.agent") ||
         !strcmp(argv[1],"com.apple.trustd.agent") ||
         !strcmp(argv[1],"com.apple.nsurlsessiond") ||
         // AppSSOAgent can keep its XPC listeners inactive until the
         // system job starts, stalling even a loopback URLSession task.
         !strcmp(argv[1],"com.apple.AppSSODaemon") ||
         !strcmp(argv[1],"com.apple.hiservices-xpcservice") ||
         !strcmp(argv[1],"com.apple.usernoted") ||
         // These two registration jobs need the user LaunchServices
         // daemon. The first also starts the backdrop after registration.
         // Keep the entire chain in the ordinary login pool.
         !strcmp(argv[1],"com.apple.lsd") ||
         !strcmp(argv[1],"com.apple.talagent") ||
         !strcmp(argv[1],"dev.mine.desktop.coretypes") ||
         !strcmp(argv[1],"dev.mine.desktop.applications");
}
// In a debug budget session, let one existing launchd request retry
// against the withheld ordinary pool. No job is created or restarted.
// Reserve a maximum of three loans across the session at a time.
constexpr int kTrialEnd = kCommandFirst-kDesktopHeadroom;
constexpr int kTrialStart = kTrialEnd-3;
static_assert(kTrialStart > kTrialEnd-kBackgroundReserve);
static bool trial_match(const char* label, const char* bytes, size_t size) {
  if (!label || !bytes || size<=10 || size>=128 || strncmp(label,"com.apple.",10) ||
      strnlen(label,128)!=size || memcmp(label,bytes,size)) return false;
  return strspn(label,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-_")==size;
}
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
static bool trial_selected(const char* label) {
  const char* path=getenv("MINE_TEST_SERVICE_TRIAL");
  if (!path || !label) return false;
  const int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
  if (fd<0) return false;
  char request[128];
  struct stat st{};
  bool match=!fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_size>0 &&
      st.st_size<static_cast<off_t>(sizeof(request)) &&
      read(fd,request,sizeof(request))==st.st_size && trial_match(label,request,st.st_size);
  close(fd);
  return match;
}
#endif
template<class Process>
static int trial_loan(const Process* table, bool room) {
  if (room) for (int i=kTrialStart;i<kTrialEnd;++i) if (!table[i].used) return i;
  return -1;
}
// Driver discovery starts a sequence of short-lived instances. One can
// stay resident while the next one runs. Share two existing loan slots,
// with the last one still available to other dependencies.
template<class Process>
static int driver_loan(const Process* table, const char* label, bool room) {
  constexpr char prefix[]="com.apple.audio.Core-Audio-Driver-Service.helper.";
  if (!room || !label) return -1;
  if (strncmp(label,prefix,sizeof(prefix)-1) ||
      !desktop_instance_id(label+sizeof(prefix)-1)) return -1;
  static_assert(kTrialStart+2<kTrialEnd);
  for (int i=kTrialStart;i<kTrialStart+2;++i)
    if (!table[i].used) return i;
  return -1;
}
// A vacant low slot is not evidence of headroom. Account for processes
// already admitted through other pools, including children before fork
// completes. A live, non-default coalition may need a related worker.
// The limits only defer ordinary work and never evict a running task.
template<class Process>
static bool crowded_desktop(const Process* procs, bool scoped, unsigned& live) {
  live=0;
  for (int k=0;k<kMaxProcs;++k)
    live += procs[k].used && !procs[k].exited;
  constexpr unsigned ordinary=kTrialEnd-kBackgroundReserve;
  return live >= ordinary + (scoped ? kBackgroundReserve : 0);
}

// Background requests wait for one launchd retry when headroom is low.
// A duplicate in the same burst cannot promote itself. Keep only bounded
// labels, no paths, arguments or user data. Consult under the process lock.
struct BackgroundWait {
  struct Wait { uint64_t start, scope; char label[128]; } pending[64]{};
  bool retried(const char* name, uint64_t scope, uint64_t now) {
    if (!name || !*name || !now) return false;
    size_t n=strnlen(name,sizeof pending[0].label);
    if (n==sizeof pending[0].label) return false;
    auto* oldest=pending;
    for (auto& w : pending) {
      if (w.start && (now<w.start || now-w.start>15000000000ull)) w.start=0;
      if (w.start<oldest->start) oldest=&w;
      if (w.start && w.scope==scope && !strcmp(w.label,name)) {
        if (now-w.start<9000000000ull) {
          // A noisy one-second poll must not also qualify as a slow
          // retry. Coalesce simultaneous submissions from one burst.
          if (!scope && now-w.start>=400000000ull) w.start=now;
          return false;
        }
        w.start=0;
        return true;
      }
    }
    oldest->start=now;
    oldest->scope=scope;
    memcpy(oldest->label,name,n+1);
    return false;
  }
};

constexpr int kFilePanel = kDesktopApps + 1;
// Prefer the narrowest eligible pool before taking a shared slot.
// In particular, an early GUI launch must not strand its own reserve
// while launchd has already filled all of the slots it can use.
template<class Process>
int free_process_slot(const Process* procs, int limit, bool new_app = false, bool navigation = false,
                      bool renderer = false, bool shell = false, bool reduced = false,
                      bool budget = background_budget(), bool trial = background_budget(),
                      bool throttle = false) {
  if (renderer && limit == kDesktopWeb && !procs[kDesktopRenderer].used)
    return kDesktopRenderer;
  const bool background = budget && !shell && !navigation && limit == kDesktopServices;
  // Under pressure, defer new ordinary work. Keep the existing login,
  // UI, scoped demand and terminal pools, and never evict a running job.
  constexpr int burst = 8;
  static_assert(kTrialEnd-kBackgroundReserve>burst);
  const int first = background ? kTrialEnd-kBackgroundReserve-(throttle ? burst : 0)
                               : (trial ? kTrialStart : kTrialEnd);
  auto free = [&](int k) {
    const bool withheld = reduced && k >= first && k < kCommandFirst;
    return (limit == kMaxProcs || (!withheld && k != kDesktopRenderer && !command_position(k))) &&
           !procs[k].used;
  };
  const bool allow_overflow = (new_app && limit == kDesktopApps) ||
                              (navigation && limit == kDesktopServices);
  if (limit == kDesktopApps || limit == kDesktopBudget) {
    for (int k = limit - 1; k >= kDesktopServices; --k) {
      // Both fork and spawn descend from 207. Beyond the four high
      // positions, avoid stranding AppKit's only panel position while
      // ordinary capacity is still available. Keep one ordinary slot
      // free and preserve the previous terminal fallback at saturation.
      if (limit == kDesktopBudget && reduced && trial && k == kFilePanel && free(k)) {
        int low = -1;
        for (int i = 0; i < kTrialStart; ++i) if (free(i)) {
          if (low >= 0) return low;
          low = i;
        }
      }
      if (free(k)) return k;
    }
    limit = kDesktopServices;
  }
  // Keep room for narrower pools regardless of launch order.
  if (limit == kDesktopWeb || limit == kDesktopSupport || limit == kDesktopContent) {
    // A page and its helpers can use both pools. When only four
    // ordinary positions remain, prefer a free web position above
    // the two input agents and renderer. Fall back to the original
    // search if that pool is busy. Never reduce the eligible set.
    if (reduced && trial) {
      unsigned holes = 0;
      for (int i = 0; i < kTrialStart && holes <= 4; ++i) holes += free(i);
      if (holes && holes <= 4)
        for (int i = kDesktopWeb - 1; i > kDesktopRenderer; --i) if (free(i)) return i;
    }
    for (int k = 0; k < kDesktopServices; ++k)
      if (free(k)) return k;
    const int preferred = limit == kDesktopContent ? kDesktopWeb : limit;
    for (int k = preferred - 1; k >= kDesktopServices; --k)
      if (free(k)) return k;
    for (int k = preferred; k < limit; ++k)
      if (free(k)) return k;
    return -1;
  }
  for (int k = 0; k < limit; ++k)
    if (free(k)) return k;
  if (shell && limit == kDesktopServices) {
    for (int k = kDesktopServices; k < kDesktopApps; ++k)
      if (free(k)) return k;
  }
  return allow_overflow && !procs[kDesktopApps].used ? kDesktopApps : -1;
}

// MemAvailable describes the device, not this application's budget. A
// foreground cross-site load was killed with about 8 GiB still available.
// One new GUI launch and one helper share the old two-slot expansion
// budget. Background retries cannot exhaust the launch floor. Web and
// terminal positions are independent. Never evict or move a live task.
constexpr int kExtraServices = 2;
constexpr int kExtraWeb = 4;
static_assert(kDesktopBudget + kExtraServices + kExtraWeb <= kMaxProcs);

template<class Process>
static int application_extra_slot(const Process* procs, int limit, bool launch, bool room) {
  return launch && limit == kDesktopApps && room && !procs[kDesktopBudget].used
             ? kDesktopBudget : -1;
}

// Budget mode distinguishes capacity for the foreground from headroom
// to expand ordinary services. MemAvailable includes reclaimable files.
// These thresholds are experimental, not an estimate of the OS kill level.
static bool service_capacity(const char* meminfo, bool* expand=nullptr, unsigned* page_mib=nullptr, uint64_t* ram=nullptr) {
  if (expand) *expand=false;
  if (page_mib) *page_mib=0;
  const auto host=pressure::HostSample::parse(meminfo);
  const auto tier=pressure::host_ram_tier(host.total);
  if (ram) *ram=host.total;
  const auto available=host.available, floor_kib=tier.floor_kib;
  const bool room=floor_kib && available>=floor_kib;
  // Split the measured surplus over the tier floor equally between another
  // worker and growth of the existing pair. Never use system swap as headroom.
  if (room && page_mib) {
    const uint64_t half = (available - floor_kib) >> 11;
    *page_mib = half < 640 ? unsigned(half) : 640;
  }
  if (room && expand)
    *expand=host.valid_free && host.free>=tier.expand_free_kib && available>=tier.expand_avail_kib;
  return room;
}

// Read outside the shared process lock. Spawn and fork use the same check.
static bool recent_capacity(uint64_t sample_time, bool* expand=nullptr, unsigned* page_mib=nullptr,
                            uint64_t* sampled_at=nullptr) {
  if (sampled_at) *sampled_at=sample_time;
  bool room = false, growth = false;
  unsigned reserve_mib=0;
  // Two flags and ten bits of budget truncate at most 4095 ns from
  // the sample time, only shortening the 500 ms reuse interval.
  constexpr uint64_t payload=0xfff;
  if (sample_time) {
    // A burst of launch requests shares one recent sample. Keep both
    // result and timestamp in one word. Always recheck pressure at claim.
    static std::atomic<uint64_t> last_sample{0};
    const uint64_t cached = last_sample.load(std::memory_order_relaxed);
    const uint64_t checked = cached & ~payload;
    if (checked && sample_time >= checked && sample_time - checked < 500000000ull) {
      if (sampled_at) *sampled_at=checked;
      room = (cached & 1) != 0;
      growth = (cached & 2) != 0;
      reserve_mib = unsigned((cached & payload) >> 2);
    } else {
      const int fd = open("/proc/meminfo", O_RDONLY | O_CLOEXEC);
      if (fd >= 0) {
        char meminfo[512] = {};
        const ssize_t size = read(fd, meminfo, sizeof(meminfo) - 1);
        close(fd);
        if (size > 0) {
          uint64_t total_kib=0;
          room=service_capacity(meminfo,&growth,&reserve_mib,&total_kib);
          if (pressure::DesktopUsage::configure_first_sample(total_kib))
            ILOG(kLoad, "macOS host RAM tier totalMiB=%llu ceilingMiB=%llu extraSlots=%u",
                 (unsigned long long)(total_kib >> 10),
                 (unsigned long long)(pressure::DesktopUsage::active_ceiling_kib() >> 10),
                 pressure::DesktopUsage::extra_slots());
        }
      }
      last_sample.store((sample_time & ~payload) | uint64_t(room) |
                        (uint64_t(growth)<<1) | (uint64_t(reserve_mib)<<2),
                        std::memory_order_relaxed);
    }
  }
  if (expand) *expand=growth;
  if (page_mib) *page_mib=reserve_mib;
  return room;
}

// Use only the dedicated command positions after ordinary allocation.
// Never lend a WebKit position to a terminal during a navigation.
template<class Process>
static int terminal_extra_slot(const Process* procs, int limit, bool terminal, bool room) {
  if (limit != kDesktopBudget || !terminal || !room) return -1;
  for (int k = kCommandFirst; k < kDesktopServices; ++k)
    if (!procs[k].used) return k;
  return -1;
}

static bool service_request(int limit, int parent, const char* path) {
  return parent == 1 && !strcmp(path, "/usr/libexec/xpcproxy") &&
         (limit == kDesktopServices || limit == kDesktopWeb || limit == kDesktopSupport ||
          limit == kDesktopContent);
}

// The address field requests its own helper after the first page loads.
// On ordinary-pool exhaustion borrow just one low web position. Leave
// two adjacent positions for navigation, both input agents, the GPU,
// the app/PTY slots and all elastic reserves outside this allocation.
template<class Process>
static int address_helper_slot(const Process* procs, int limit, int parent, const char* path,
                               char* const* args, bool room) {
  if (!room || limit != kDesktopServices || !service_request(limit, parent, path)
      || !args || !args[0] || !args[1] || strcmp(args[1], "com.apple.Safari.SearchHelper")) return -1;
  constexpr int slot = kDesktopRenderer + 1;
  static_assert(slot + 2 < kDesktopWeb);
  for (int i = slot; i <= slot + 2; ++i)
    if (procs[i].used) return -1;
  return slot;
}

// At login Dock may still need its tile service after the ordinary pool
// fills. Borrow one low position only while two adjacent positions remain
// free. Keep SearchHelper, both input agents and the renderer independent.
constexpr int kDockExtra = kDesktopRenderer + 4;
static_assert(kDockExtra + 2 < kDesktopWeb);
template<class Process>
static int dock_extra_slot(const Process* procs, int limit, int parent, const char* path,
                           char* const* args, bool room) {
  if (!room || limit != kDesktopServices || !service_request(limit, parent, path) ||
      !args || !args[0] || !args[1] || strcmp(args[1], "com.apple.dock.extra")) return -1;
  for (int i = kDockExtra; i <= kDockExtra + 2; ++i)
    if (procs[i].used) return -1;
  return kDockExtra;
}

// AppKit can prewarm the Open/Save panel before the user opens a file.
// If the ordinary pool is full, lend one position above Safari.History.
// Keep the four high slots for terminal login, shell and child commands.
static_assert(kFilePanel + 5 == kDesktopBudget);
template<class Process>
static int file_panel_slot(const Process* procs, int limit, int parent, const char* path,
                           char* const* args, bool room) {
  if (!room || limit != kDesktopServices || !service_request(limit, parent, path) ||
      !args || !args[0] || !args[1] ||
      strcmp(args[1], "com.apple.appkit.xpc.openAndSavePanelService")) return -1;
  return procs[kFilePanel].used ? -1 : kFilePanel;
}

// The image decoder is a per-client service. Safari can synchronously
// wait for its instance even when the page renderer has its own. Keep
// the ordinary limit, and only borrow from the elastic WebKit reserve.
static bool desktop_image_request(int limit, int parent, const char* path, char* const* args) {
  if (limit != kDesktopServices || !service_request(limit, parent, path) || !args) return false;
  for (; *args; ++args)
    if (!strcmp(*args, "com.apple.ImageIOXPCService")) return true;
  return false;
}

// A client-scoped helper can share its name with another client's
// instance. Use an existing live coalition as the discriminator. A new
// daemon may receive a fresh pair on every attempt, so never key by a
// newly allocated, empty coalition. Called under the process table lock.
template<class Process>
static uint64_t retry_scope(const Process* procs, const uint64_t* ids) {
  for (int type = 0; type != 2; ++type) {
    if (ids[type] <= 2) continue;
    for (int k = 0; k < kMaxProcs; ++k)
      if (procs[k].used && !procs[k].exited && procs[k].coalition[type] == ids[type])
        return ids[type];
  }
  return 0;
}

// Charge a terminal command's out-of-process decoder to the same
// command budget. Require a matching non-default coalition and a live
// PTY descendant. Only one decoder may do this, never a generic XPC
// request, a background job in another group or a second decoder.
template<class Process>
static int command_decoder_slot(const Process* procs, int limit, int parent, const char* path,
                                char* const* args, const uint64_t* ids, bool room) {
  constexpr int slot = kDesktopServices - 1;
  if (!room || limit != kDesktopWeb || !service_request(limit, parent, path) ||
      !args || !args[0] || !args[1] || strcmp(args[1], "com.apple.coremedia.videodecoder") ||
      procs[slot].used) return -1;
  for (int i = 0; i < kMaxProcs; ++i) {
    const auto& client = procs[i];
    if (!client.used || client.exited || !client.tty_inode || client.pid == client.sid) continue;
    for (int type = 0; type < 2; ++type)
      if (ids[type] > 2 && client.coalition[type] == ids[type]) return slot;
  }
  return -1;
}

// Only launchd's common XPC jobs use this queue. Keep a short list of
// recently denied labels so isolated requests cannot strand a service
// that launchd keeps trying to start every second. Never retain argv.
// Test the system allocator's small-footprint policy on launchd helpers.
// Leave the login environment, user apps and existing allocator choices alone.
#if defined(__OHOS__)
static bool compact_service_heap(const char* path, const char* const* env, int parent, bool tty) {
  if (parent!=1 || tty || !path || strstr(path,"/../") || strstr(path,".app/")) return false;
  if (strncmp(path,"/usr/libexec/",13) && strncmp(path,"/usr/sbin/",10) &&
      strncmp(path,"/System/Library/PrivateFrameworks/",34) &&
      strncmp(path,"/System/Library/Frameworks/",27)) return false;
  if (!strcmp(path,"/usr/libexec/xpcproxy")) return false;
  if (env) for (auto it=env; *it; ++it)
    if (!strncmp(*it,"Malloc",6)) return false;
  return true;
}
#endif

// A failed spawn can retry the same UUID. A browser can replace a lost
// worker. Key the brief cooldown by the live client coalition instead.
// Unscoped requests only match an unscoped failure on the same desktop.
struct ContentRestart {
  // Guarded by the process table lock. A second browser's exit must
  // neither cancel this client's backoff nor double its retry duration.
  struct Failure { uint64_t owner, last; unsigned seconds; int live; uint64_t baseline;
                   uint64_t release{}; int32_t releasing_pid{};
                   uint64_t displaced{}; bool replaced{}; };
  Failure history[8];
  // A launchd retry keeps the same instance UUID, whereas a replacement
  // can be a new job in the same coalition. Retain no argv or client data.
  // All operations run under the process lock. Tickets are valid across
  // fork only while the same table entry and process ID are reserved.
  struct Request {
    uint64_t owner, first, last;
    int32_t spawning;
    char label[96];
  } requests[64]{};
  struct Ticket {
    Request* job{};
    uint64_t loss{};
    bool delayed{};
    unsigned recovery_ms{};
  };
  static constexpr uint64_t second = 1000000000ull;
  // During a navigation, a replacement and another WebContent can
  // arrive before any prior page exits. Only stagger a fourth live
  // member of the same known browser. A denial never moves the timer.
  template<class Process, size_t N>
  static unsigned burst(const Process (&table)[N], uint64_t now, uint64_t scope,
                        bool overloaded=false, unsigned minimum=3) {
    if (!now || !scope) return 0;
    unsigned pages=0;
    uint64_t newest=0;
    for (const auto& p : table) {
      if (!p.used || p.exited || !p.content_worker || p.content_owner!=scope) continue;
      ++pages;
      if (p.content_birth>newest) newest=p.content_birth;
    }
    return pages>=minimum && newest && newest<=now && (overloaded || now-newest<3*second) ? pages : 0;
  }
  // On a saturated local desktop, a launchd retry after 10 s can still
  // overlap all three workers. Recheck the live set on every attempt,
  // including a replacement label. Below the normal service budget,
  // preserve the shorter guard for fresh navigations.
  template<class Process, size_t N>
  static unsigned local_pages(const Process (&table)[N], uint64_t now,
                              uint64_t scope, unsigned live) {
    const bool saturated=live>=kDesktopServices+pressure::DesktopUsage::extra_slots();
    return burst(table,now,scope,saturated,saturated ? 2 : 3);
  }
  // A third process can fault in its private pages before the next
  // measurement. At service saturation keep 128 MiB for that growth.
  static uint64_t page_watermark(unsigned live) {
    const bool saturated=live>=kDesktopServices+pressure::DesktopUsage::extra_slots();
    return ((saturated ? 3968ull : 4096ull)<<10) + pressure::DesktopUsage::extra_ceiling_kib();
  }
  static bool local_overlap(unsigned pages, unsigned live, unsigned measured, uint64_t kib) {
    const bool saturated=live>=kDesktopServices+pressure::DesktopUsage::extra_slots();
    return pages>=(saturated ? 2u : 3u) && live && measured<=live &&
           measured*5>=live*4 && kib>=page_watermark(live);
  }
  // Under a low process count, navigation can replace an old, large
  // page and free more than the new page costs. Do not block the first
  // one. Pace only a second overlapping launch during measured pressure,
  // even if the previous worker has already quit. Denials do not renew
  // this short window. The usual launchd retry is later than the bound.
  template<class Workers>
  bool pressure_pair(uint64_t now, uint64_t scope, const Workers& w, unsigned live,
                     unsigned measured, uint64_t kib, bool room) const {
    if (room || scope<=2 || !now || live<3 || live>=kDesktopServices ||
        measured!=live || kib<(5ull<<20) || w.live!=2 || w.measured!=2 ||
        w.largest<=5*margin || w.largest>w.kib || w.kib>kib) return false;
    auto fresh=[&](uint64_t at) { return at && now>=at && now-at<9*second; };
    if (admitted_owner==scope && fresh(admitted_at)) return true;
    for (const auto& r:requests)
      if (r.owner==scope && r.spawning && fresh(r.last)) return true;
    return false;
  }
  // A fourth request rejected with EAGAIN costs a full 10 s in launchd.
  // Keep at most one lightweight proxy before guest entry. It still has
  // to obtain a normal process slot, and is counted in every memory poll.
  int32_t proxy{};
  uint64_t queued{}, release_after{};
  bool paced_proxy{}, predecessor_done{};
  uint64_t predecessor_birth{};
  void park(uint64_t at, int32_t pid, bool paced, uint64_t after=0) {
    proxy=pid;
    queued=at;
    release_after=after;
    paced_proxy=paced;
    predecessor_birth=paced ? admitted_at : 0;
    predecessor_done=false;
  }
  void worker_exit(uint64_t owner, uint64_t birth, int status) {
    if (paced_proxy && !status && birth && birth==predecessor_birth && owner==admitted_owner)
      predecessor_done=true;
  }
  static constexpr uint64_t proxy_limit=10*second;
  // The parked second page has no content_birth yet. A third request
  // would skip second_page_after and run ahead of it. Leave that request
  // with launchd until the proxy is released or its original wait ends.
  template<class Process>
  bool queued_pair_for(const Process* p, uint64_t scope, uint64_t now) const {
    return release_after && proxy && queued && now>=queued && now-queued<proxy_limit &&
           scope>2 && p && p->used && !p->exited && p->pid==proxy &&
           p->content_worker && p->content_owner==scope && !p->content_birth;
  }
  static constexpr uint64_t navigation_limit_kib=4064ull<<10, proxy_limit_kib=4224ull<<10;
  bool can_queue(unsigned fresh, unsigned live, unsigned measured, uint64_t kib, bool room) const {
    return !proxy && room && (fresh==3 || fresh==2) && live<=kDesktopServices+4 &&
           measured==live && local_overlap(fresh,live,measured,kib) && kib<=proxy_limit_kib;
  }
  template<class Process, size_t N>
  bool can_release(const Process (&table)[N], uint64_t now, uint64_t scope, unsigned live,
                   unsigned measured, uint64_t kib, bool room) const {
    if (!proxy || !queued || !scope || !room || now<=queued || now-queued>=proxy_limit ||
        !live || live>kDesktopServices+4 || measured!=live || !kib || kib>(4128ull<<10) ||
        waiting(now,scope) || recovering(now,scope,live,measured,kib)) return false;
    unsigned older=0;
    bool owner=false;
    for (const auto& p:table) {
      if (!p.used || p.exited) continue;
      if (p.gui_client && (p.coalition[0]==scope || p.coalition[1]==scope)) owner=true;
      if (p.pid!=proxy && p.content_worker && p.content_owner==scope) ++older;
    }
    return owner && (!older || now>=release_after) && older<3 &&
           (older<2 || kib<page_watermark(live));
  }
  void forget_proxy(int32_t pid) {
    if (proxy==pid) park(0,0,false);
  }
  // Only retain the original overlap request. A new navigation with
  // another instance ID must not inherit this wait. Let it through if
  // a page goes away, coverage drops or pressure recedes. Only a fresh
  // request can start the timer. Avoid an indefinite retry loop.
  struct Overlap { uint64_t owner, start; char label[96]; } overlap[4]{};
  bool pending(uint64_t scope,uint64_t now,const char* label,bool first,bool pressure) {
    static constexpr char prefix[]="com.apple.WebKit.WebContent.";
    if (!scope || !now || !label || strncmp(label,prefix,sizeof prefix-1) ||
        !web_content_job(label) || strlen(label)>=sizeof(overlap[0].label)) return first;
    auto* slot=overlap;
    for (auto& o:overlap) {
      if (o.start && (now<o.start || now-o.start>=60*second)) o={};
      if (o.start && o.owner==scope && !strcmp(o.label,label)) {
        if (pressure || first) return true;
        o={};
        return false;
      }
      if (o.start<slot->start) slot=&o;
    }
    if (!first) return false;
    slot->owner=scope;
    slot->start=now;
    strcpy(slot->label,label);
    return true;
  }
  // Prefer a fresh request for the first two seconds. A restored tab may
  // only have a pending launchd job, retried every ten seconds. Give the
  // same foreground client one retry period, under the same memory checks.
  static constexpr uint64_t retry_window=12*second+second/2;
  int32_t front_pid{};
  uint64_t front_since{}, front_seen{}, used_action{};
  // Even a transient worker can disappear before the next measurement.
  // Pace retries by successful fork, never by denials or unowned jobs.
  uint64_t admitted_owner{}, admitted_at{};
  int32_t previous_front{};
  uint64_t previous_since{}, previous_seen{};
  void focus(int32_t pid, uint64_t now) {
    const bool gap=now<front_seen || now-front_seen>second;
    if (pid!=front_pid || gap) {
      previous_front=gap ? 0 : front_pid;
      previous_since=gap ? 0 : front_since;
      previous_seen=gap ? 0 : front_seen;
      front_since=now;
    }
    front_pid=pid;
    front_seen=now;
  }
  template<class Process, size_t N, class Workers>
  bool interactive(const Process (&table)[N], const Ticket& t, uint64_t now, uint64_t scope,
                   uint64_t action, const Workers& w, unsigned live, unsigned measured,
                   uint64_t kib, uint64_t unknown, bool room, uint64_t shared=0, unsigned page_mib=0) const {
    // Keep the raw overlap, general service limits and recovery backoff.
    // A foreground retry can reconcile at most 512 MiB of duplicated
    // swap. Budget another page at least as large as the largest worker.
    if (shared>kib) return false;
    const auto credit=shared<4*margin ? shared : 4*margin;
    const auto adjusted=kib-credit;
    const auto extra=w.largest>margin ? w.largest-margin : 0;
    if (!room || !now || scope<=2 || !action || action<=used_action || now<action ||
        now-action>retry_window || front_pid<=1 || !front_since || action<front_since ||
        front_seen>now || now-front_seen>second || !t.job || t.job->owner!=scope ||
        !t.job->first || t.job->last!=now || t.job->spawning || t.loss || t.delayed ||
        proxy || live!=measured || live>kDesktopServices+8 || w.live<2 || w.live>3 ||
        w.live!=w.measured || !w.largest || w.kib<w.largest || !unknown ||
        !local_overlap(w.live,live,measured,kib)) return false;
    // One heavy page can otherwise prevent any navigation in the other
    // window. Keep the original non-web budget and two unknown tasks.
    // Only the measured web pair can use extra physical headroom. Never
    // admit a fourth worker here or discount unverified swap.
    if (w.live==2 && w.kib>2*margin && w.largest<=5*margin && w.largest<=uint64_t(page_mib)*1024 &&
        w.kib-w.largest<=margin && live<=kDesktopServices+4) {
      if (kib<w.kib || kib-w.kib>proxy_limit_kib ||
          unknown>(proxy_limit_kib-(kib-w.kib))/2) return false;
    } else if (w.kib>2*margin || (extra && (extra>credit || w.live!=2 || w.kib+extra>2*margin)) ||
               adjusted<w.kib || adjusted>proxy_limit_kib+margin-extra ||
               adjusted-w.kib>proxy_limit_kib || unknown>(proxy_limit_kib-(adjusted-w.kib))/2) {
      return false;
    }
    if (t.job->first==now) {
      if (now-action>2*second) return false;
    } else {
      if (t.job->first>=action || now-t.job->first<10*second || now-action<=2*second)
        return false;
      // Never spend a restored-tab opportunity while a newer launch from
      // this input is still pending or the same client is spawning.
      for (const auto& r:requests)
        if (&r!=t.job && r.owner==scope && (r.spawning || r.first>=action))
          return false;
    }
    return foreground_owner(table,now,scope,w.live,8*second);
  }
  template<class Process, size_t N>
  bool foreground_owner(const Process (&table)[N], uint64_t now, uint64_t scope,
                        unsigned workers, uint64_t minimum_age, int32_t parked=0) const {
    for (const auto& f:history)
      if (f.last && f.owner==scope && (now<f.last || now-f.last<120*second)) return false;
    return owns_front(table,now,scope,workers,minimum_age,parked);
  }
  template<class Process, size_t N>
  bool owns_front(const Process (&table)[N], uint64_t now, uint64_t scope,
                  unsigned workers, uint64_t minimum_age, int32_t parked=0) const {
    bool owner=false;
    unsigned count=0;
    for (const auto& p:table) {
      if (!p.used || p.exited) continue;
      if (p.pid==front_pid && p.gui_client &&
          (p.coalition[0]==scope || p.coalition[1]==scope)) owner=true;
      if (!p.content_worker) continue;
      if (parked && p.pid==parked && p.content_owner==scope && !p.content_birth) continue;
      if (p.content_owner!=scope || !p.content_birth || p.content_birth>now ||
          now-p.content_birth<minimum_age) return false;
      ++count;
    }
    return owner && count==workers;
  }
  // A navigation can require several launches, including a new instance
  // after a prewarmed one. A click is a priority hint, not a token per job.
  // Re-evaluate outstanding demand while its GUI owner stays foreground.
  // A granted worker joins the table under this lock, serializing the
  // next grant until its post-exec growth has been measured.
  template<class Process, size_t N, class Workers>
  bool foreground_demand(const Process (&table)[N], const Ticket& t, uint64_t now,
                         uint64_t scope, uint64_t action, const Workers& w,
                         unsigned live, unsigned measured, uint64_t kib, uint64_t unknown,
                         bool room, unsigned page_mib, uint64_t shared=0, uint64_t* used=nullptr) const {
    if (used) *used=0;
    if (!room || !now || scope<=2 || proxy || !t.job || t.job->owner!=scope ||
        t.loss || t.delayed || !t.job->first || t.job->first>now || t.job->last!=now ||
        t.job->spawning || front_pid<=1 || !front_since || front_since>now ||
        front_seen>now || now-front_seen>second || !w.largest || w.kib<w.largest ||
        w.live<2 || w.live!=w.measured || w.live!=w.settled || w.live>=live ||
        live!=measured || live>kDesktopServices+5 ||
        kib<w.kib || !unknown || !local_overlap(w.live,live,measured,kib)) return false;
    // A WebContent launch frequently adds a separate audio helper
    // within a second. Count both against the session, including for
    // retries. Keep the projected total below the first observed loss
    // (189 guest tasks on Pro S). This is a policy, not an OS limit.
    if (admitted_owner==scope && admitted_at &&
        (now<admitted_at || now-admitted_at<3*second)) return false;
    const bool fresh=t.job->first==now;
    const bool input=action && action>=front_since && action<=now && now-action<=2*second;
    // Prefer a new request immediately after input. Allow queued launches
    // to progress on their own on the next normal launchd retry.
    if (fresh ? !input : (input || now-t.job->first<9*second || now-front_since<2*second))
      return false;
    for (const auto& r:requests)
      if (r.owner==scope && r.spawning) return false;
    return foreground_owner(table,now,scope,w.live,3*second) &&
           demand_budget(w,live,kib,unknown,page_mib,shared,used);
  }
  template<class Workers>
  static bool demand_budget(const Workers& w, unsigned live, uint64_t kib,
                            uint64_t unknown, unsigned page_mib, uint64_t shared=0,
                            uint64_t* used=nullptr) {
    if (used) *used=0;
    if (!w.live || !w.largest || w.kib<w.largest || kib<w.kib || !unknown) return false;
    // Charge an average worker (at least 128 MiB), leaving the other half
    // of the observed physical surplus to ongoing growth. Count raw swap
    // in full. Bound both the guest total and the non-web service pool.
    const uint64_t spare=uint64_t(page_mib)<<10;
    const uint64_t average=w.kib/w.live;
    const uint64_t charge=average>margin ? average : margin;
    const uint64_t extra_kib=pressure::DesktopUsage::extra_ceiling_kib();
    const uint64_t services=proxy_limit_kib+margin+extra_kib;
    // Several small pages also grow the compositor. Hold back 512 MiB
    // once the original two/three-worker recovery paths no longer fit.
    // These are guest estimates only. Do not add the host RSS to them.
    const uint64_t ceiling=(w.live>3 ? (4608ull<<10) : (5ull<<20))+extra_kib;
    // A settled small pool on Pro S can miss the guest ceiling by
    // 13 MiB even with room for its largest worker. Only use observed
    // size with two extra process slots in hand. Keep the full physical
    // reservation above and at least 96 MiB in the guest estimate.
    const bool small=w.live>=4 && w.live==w.settled && w.largest<margin &&
                     live<=kDesktopServices+3;
    const uint64_t floor=96ull<<10;
    const uint64_t projected=small ? (w.largest>floor ? w.largest : floor) : charge;
    if (page_mib>640 || charge>spare || unknown>spare-charge || w.largest>5*margin ||
        kib-w.kib>services || unknown>(services-(kib-w.kib))/2)
      return false;
    const auto limit=ceiling-projected-unknown;
    if (kib<=limit) return true;
    // Only a settled foreground pool with two extra slots can use
    // the confirmed non-web share. Keep the raw service test, global
    // high-water mark, helper, growth and compositor reserves. Never
    // count swapped bytes as physical space. An extra physical margin
    // must cover the entire difference, even if every page faults back.
    const auto deficit=kib-limit;
    if (w.live<=3 || w.settled!=w.live || live<kDesktopServices ||
        live>kDesktopServices+3 || kib>ceiling ||
        shared>kib-w.kib || deficit>shared/4 || deficit>margin ||
        deficit>spare-charge-unknown) return false;
    if (used) *used=deficit;
    return true;
  }

  // A second launch often follows the first by <1 s. Park one ordinary
  // xpcproxy only for this short measurement gap, never for a capacity
  // denial. The real worker still needs fresh measurements after fork.
  template<class Process, size_t N, class Workers>
  bool park_demand(const Process (&table)[N], const Ticket& t, uint64_t now, uint64_t scope,
                   uint64_t action, const Workers& w, unsigned live, unsigned measured,
                   uint64_t kib, uint64_t unknown, bool room, unsigned page_mib) const {
    if (!room || !now || scope<=2 || proxy || !t.job || t.job->owner!=scope ||
        t.loss || t.delayed || t.job->first!=now || t.job->last!=now || t.job->spawning ||
        front_pid<=1 || !front_since || !action || action<front_since || action>now ||
        // Redirects can follow the first 10 s launchd retry. Never
        // refresh the input timestamp from a retry or a child process.
        now-action>retry_window || front_seen>now || now-front_seen>second ||
        admitted_owner!=scope || !admitted_at || now<admitted_at || now-admitted_at>=3*second ||
        w.live<3 || w.live>=live || w.live!=w.measured || w.largest>margin ||
        live!=measured || live>kDesktopServices+4 || !local_overlap(w.live,live,measured,kib) ||
        !demand_budget(w,live+1,kib+unknown,unknown,page_mib)) return false;
    for (const auto& r:requests)
      if (r.owner==scope && r.spawning) return false;
    return foreground_owner(table,now,scope,w.live,0);
  }

  template<class Process, size_t N, class Workers>
  bool resume_demand(const Process (&table)[N], uint64_t now, uint64_t scope, const Workers& w,
                     unsigned live, unsigned measured, uint64_t kib, uint64_t unknown,
                     bool room, unsigned page_mib) const {
    if (!room || !paced_proxy || proxy<=1 || !queued || now<=queued || now-queued>=proxy_limit ||
        scope<=2 || admitted_owner!=scope || !admitted_at || now<admitted_at ||
        // The process we were waiting to measure can complete before
        // the next poll. Its normal exit ends that wait. Still check all
        // remaining births, owner identity and two samples below.
        now-admitted_at<(predecessor_done ? second/2 : 3*second) ||
        front_pid<=1 || !front_since || front_since>queued ||
        front_seen>now || now-front_seen>second || !w.live || w.live>=live ||
        w.live!=w.measured || w.live!=w.settled || w.largest>margin ||
        live!=measured || live>kDesktopServices+6 ||
        !demand_budget(w,live,kib,unknown,page_mib)) return false;
    // The parked process is already charged in live and kib. Leave one
    // more slot for its own audio helper. Never merge per-client helpers.
    return foreground_owner(table,now,scope,w.live,3*second,proxy);
  }
  // A live pair can block both a retrying launchd instance and a later
  // navigation indefinitely. Only consider the first attempt of a distinct
  // job while the older one is still retrying. Do not infer tab ownership.
  template<class Workers>
  bool light_pair(const Ticket& t, uint64_t now, uint64_t scope, const Workers& w,
                  uint64_t kib, uint64_t unknown) const {
    if (scope<=2 || !t.job || t.delayed || t.loss || t.job->owner!=scope ||
        t.job->first!=now || t.job->last!=now || t.job->spawning ||
        w.live!=2 || w.measured!=2 || !w.largest || w.largest>margin ||
        w.kib<w.largest || w.kib>proxy_limit_kib-navigation_limit_kib ||
        kib<=navigation_limit_kib || kib-navigation_limit_kib>w.kib ||
        kib>proxy_limit_kib || !unknown || unknown>(proxy_limit_kib-kib)/2) return false;
    // Keep two unknown-process charges within the existing proxy ceiling.
    for (const auto& r:requests)
      if (&r!=t.job && r.owner==scope && r.first && !r.spawning &&
          r.first<r.last && r.last<=now && now-r.last<=15*second &&
          now-r.first>=10*second) return true;
    return false;
  }
  // A cold start can leave three idle pages and two launchd jobs retrying
  // every ten seconds. Do not let those jobs consume the first opportunity
  // for a new navigation. Match only this client's initial burst and age
  // entries out after one minute, even under repeated retries.
  template<class Process, size_t N>
  bool navigation(const Process (&table)[N], uint64_t now, uint64_t scope, const char* label,
                  unsigned live, unsigned measured, uint64_t kib, bool room, bool prefer_new=false) {
    if (!now || scope<=2 || !web_content_job(label)) return false;
    const auto len=strlen(label);
    if (len<37 || label[len-37]!='.' || len>=sizeof(overlap[0].label)) return false;
    unsigned pages=0;
    bool owner=false;
    uint64_t newest=0;
    for (const auto& p:table) {
      if (!p.used || p.exited) continue;
      if (p.gui_client && (p.coalition[0]==scope || p.coalition[1]==scope)) owner=true;
      if (prefer_new && p.content_worker && p.content_owner!=scope) return false;
      if (!p.content_worker || p.content_owner!=scope) continue;
      if (!p.content_birth || p.content_birth>now) return false;
      if (p.content_birth>newest) newest=p.content_birth;
      ++pages;
    }
    if (!owner || pages<2) return false;
    if (pending(scope,now,label,now-newest<3*second,true) || pages>3) return false;
    // Wait for post-launch accounting. A successful spawn immediately
    // changes newest under the same lock. Keep the previous loss guards.
    if (now-newest<8*second || proxy || !room || live>kDesktopServices+4 ||
        live!=measured || !local_overlap(pages,live,measured,kib) ||
        (kib>navigation_limit_kib && (!prefer_new || pages!=2 || kib>proxy_limit_kib))) return false;
    for (const auto& f:history)
      if (f.last && f.owner==scope && (now<f.last || now-f.last<60*second)) return false;
    return true;
  }
  // A large page can disappear before all WebKit slots fill. Require a
  // measured footprint and a known owner for the lower-occupancy path.
  static bool memory_full(uint64_t scope, unsigned live, unsigned measured, uint64_t kib) {
    return scope && live && measured<=live && measured*5>=live*4 && kib>=page_watermark(live);
  }
  unsigned note(uint64_t now, uint64_t scope, bool guest, int status, int live,
                unsigned measured=0, uint64_t kib=0, uint64_t worker=0) {
    if (!now || guest || status != 9 || live<=0 ||
        (live<kDesktopWeb && !memory_full(scope,live,measured,kib))) return 0;
    Failure* next = history;
    for (auto& f : history) {
      if (f.last && f.owner==scope) { next=&f; break; }
      if (f.last<next->last) next=&f;
    }
    const bool repeat = next->last && scope==next->owner &&
                        now>=next->last && now-next->last<60*second;
    const unsigned delay = repeat ? (next->seconds<16 ? next->seconds*2 : 16) : 4;
    // Use only a fresh sample from the departing identity. A replacement
    // may quickly grow to the same size, even if usage just fell below
    // the watermark. Do not infer a cost from unknown tasks.
    const bool large=memory_full(scope,live,measured,kib) && worker>=(256ull<<10) && worker<kib;
    const bool isolated=!next->last || next->owner!=scope ||
                        (now>=next->last && now-next->last>=120*second);
    *next = {scope,now,delay,live,large ? kib-worker : 0};
    if (isolated && large && measured==unsigned(live)) next->displaced=worker;
    return delay;
  }
  const Failure* recent(uint64_t now, uint64_t scope) const {
    for (const auto& f : history)
      if (f.last && f.owner==scope && now>=f.last && now-f.last<20*second) return &f;
    return nullptr;
  }
  bool waiting(uint64_t now, uint64_t scope) const {
    const auto* f=recent(now,scope);
    return f && now-f->last < f->seconds*second;
  }
  // Keep old demand from consuming every recovery opportunity. At high
  // pressure only pace requests seen BEFORE a measured large worker loss.
  // Never cancel a job, penalize a new request or change memory admission.
  // Do not carry a reservation into another loss of the same owner.
  Ticket observe(uint64_t now, uint64_t scope, const char* label,
                 unsigned live, unsigned measured, uint64_t kib) {
    if (!now || scope<=2 || !web_content_job(label)) return {};
    const auto n=strlen(label);
    if (n<37 || label[n-37]!='.' || n>=sizeof(requests[0].label)) return {};
    Request* job=nullptr;
    for (auto& r:requests) {
      if (r.owner==scope && !strcmp(r.label,label)) {
        if (r.spawning) return {&r,0,true};
        if (now<r.last) return {};
        job=&r;
        break;
      }
      if (!r.spawning && (!job || r.last<job->last)) job=&r;
    }
    // Three missed launchd retry periods break continuity. A full table
    // evicts only an inactive identity. Unknown jobs keep normal admission.
    if (!job) return {};
    if (job->owner!=scope || strcmp(job->label,label)) {
      if (job->last && (now<job->last || now-job->last<30*second)) return {};
      job->owner=scope;
      job->first=now;
      memcpy(job->label,label,n+1);
    } else if (now-job->last>=30*second) job->first=now;
    job->last=now;
    Ticket t{job,0,false};
    if (!memory_full(scope,live,measured,kib)) return t;
    for (const auto& f:history) {
      if (!f.last || f.owner!=scope || !f.baseline || f.last<=job->first ||
          now<f.last || now-f.last>=120*second) continue;
      t.loss=f.last;
      // One older retry per original cooldown. A refusal does not move
      // either clock. All normal admission gates still apply.
      t.delayed=f.release && now>=f.release && now-f.release<f.seconds*second;
      break;
    }
    return t;
  }
  void reserve(const Ticket& t,int32_t pid) {
    if (!t.job || t.delayed) return;
    t.job->spawning=pid;
    if (t.loss)
      for (auto& f:history)
        if (f.last==t.loss && f.owner==t.job->owner) {
          f.release=t.job->last;
          f.releasing_pid=pid;
          break;
        }
  }
  void finish(const Ticket& t,int32_t pid,bool spawned) {
    if (!t.job || t.job->spawning!=pid) return;
    t.job->spawning=0;
    if (spawned) {
      // Even a successful short-lived page consumes this opportunity.
      // A failed fork, or completion of a pre-loss reservation, does not.
      for (auto& f:history)
        if (f.owner==t.job->owner && f.last && f.last<=t.job->last) f.replaced=true;
      if (t.job->owner!=admitted_owner || admitted_at<t.job->last) {
        admitted_owner=t.job->owner;
        admitted_at=t.job->last;
      }
      *t.job={};
    }
    else if (t.loss)
      for (auto& f:history)
        if (f.owner==t.job->owner && f.last==t.loss && f.releasing_pid==pid) {
          f.release=0;
          f.releasing_pid=0;
        }
  }
  static constexpr uint64_t margin=128ull<<10;
  // Diagnostic only, under the same process lock as observe(). A new
  // interval starts whenever the requesting coalition changes. Never
  // send its actual ID or persist an identifier for any client.
  uint64_t last_client{};
  unsigned interval{};
  unsigned client_interval(uint64_t owner) {
    if (owner<=2 || owner!=last_client)
      interval=interval>=0x7fffffff ? 1 : interval+1;
    last_client=owner;
    return interval;
  }
  // The normal shortfall timer protects all replacements for one minute.
  // Afterwards, an older launchd retry must not spend the same headroom
  // while an original peer is still resident. Its lifetime is bounded by
  // that peer and continuous demand, not renewed by the retry clock.
  uint64_t survivor_gap(const Ticket& t, uint64_t now, uint64_t scope, uint64_t oldest,
                        unsigned live, unsigned measured, uint64_t kib) const {
    if (!t.job || !t.job->first || t.job->owner!=scope || t.job->last!=now ||
        !oldest || live!=measured || !memory_full(scope,live,measured,kib)) return 0;
    for (const auto& f:history) {
      if (f.owner!=scope || !f.last || now<f.last || now-f.last<60*second ||
          t.job->first>=f.last || oldest>=f.last || f.baseline<=margin) continue;
      const uint64_t target=f.baseline-margin;
      return kib>target ? kib-target : 0;
    }
    return 0;
  }
  // Before reusing the lost worker's headroom, allow a 128 MiB margin
  // below the observed pre-loss total, including its estimated replacement.
  // A fresh launch and a different browser are unaffected. No retry can
  // extend the one-minute recovery window.
  uint64_t shortfall(uint64_t now, uint64_t scope, unsigned live, unsigned measured, uint64_t kib) const {
    if (!scope || !live || measured>live || measured*5<live*4) return 0;
    for (const auto& f:history) {
      if (f.owner!=scope || !f.last || now<f.last || now-f.last>=60*second || f.baseline<=margin) continue;
      const uint64_t target=f.baseline-margin;
      return kib>target ? kib-target : 0;
    }
    return 0;
  }
  // Only called on a shortfall. A retry queued before the loss cannot
  // claim the reservation. Serialize with reserve/finish and the live
  // worker table, including forks in flight and a parked xpcproxy.
  template<class Process, size_t N, class Workers>
  unsigned recovery_window(const Process (&table)[N], const Ticket& t, uint64_t now,
                           uint64_t scope, uint64_t action, const Workers& w, unsigned live,
                           unsigned measured, uint64_t kib, uint64_t unknown,
                           bool room, unsigned page_mib) const {
    if (!room || !now || scope<=2 || !action || action>now || action<=used_action ||
        now-action>retry_window || front_pid<=1 || !front_since || action<front_since ||
        front_seen>now || now-front_seen>second || proxy || !t.job || t.delayed || t.loss ||
        t.job->owner!=scope || t.job->last!=now || t.job->spawning || t.job->first>now ||
        !live || live!=measured || live>kDesktopServices+3 || w.live!=1 || w.measured!=1 ||
        w.settled!=1 || !w.oldest || !w.kib || w.kib!=w.largest || w.kib>margin ||
        !demand_budget(w,live,kib,unknown,page_mib)) return 0;
    const auto first=t.job->first;
    if (first==now ? now-action>2*second : now-first<9*second) return 0;
    for (const auto& r:requests)
      if (r.owner==scope && (r.spawning || (r.first>first && r.last<=now &&
                                          now-r.last<retry_window))) return 0;
    if (!owns_front(table,now,scope,1,8*second)) return 0;
    for (const auto& f:history) {
      if (f.owner!=scope || !f.last || now<f.last || now-f.last<20*second ||
          now-f.last>=60*second || f.replaced || f.last>=first || f.last>=action ||
          f.last<=w.oldest || f.displaced<=4*margin || f.baseline<=margin ||
          kib<=f.baseline-margin || kib>f.baseline) continue;
      // Reclaim enough for a 512 MiB launch plus two growth charges
      // (audio and GPU), below the pre-loss estimate by 128 MiB. Also
      // retain two charges if the entire old footprint returns. Use raw
      // accounting, never swap credit. The physical surplus must cover
      // the whole lost page plus both charges and the margin, even if
      // that page eventually exceeds the initial launch estimate.
      const uint64_t spare=uint64_t(page_mib)<<10;
      const uint64_t launch=4*margin+2*unknown;
      if (spare<launch || f.displaced>2*spare-2*unknown-margin ||
          f.baseline-kib<2*unknown || f.baseline-kib+f.displaced<launch+margin ||
          kib>(5ull<<20)-launch-margin) return 0;
      return unsigned((now-f.last)/1000000);
    }
    return 0;
  }
  // Losing a large worker can leave the rest of the desktop above the
  // watermark. Recheck at admission, never renew the failure on a retry.
  bool recovering(uint64_t now, uint64_t scope, unsigned live, unsigned measured, uint64_t kib) const {
    return recent(now,scope) && memory_full(scope,live,measured,kib);
  }
  // A replacement may start at +10 s under the watermark, then grow
  // before launchd retries another request. A recovery under pressure
  // can take two launchd retries. At high occupancy include the first
  // minute of the live replacement, not just the time since the loss.
  template<class Process, size_t N>
  bool replacement_busy(const Process (&table)[N], uint64_t now, uint64_t scope,
                        unsigned live, unsigned measured, uint64_t kib) const {
    if (!memory_full(scope,live,measured,kib)) return false;
    for (const auto& f : history) {
      if (!f.last || f.owner!=scope || now<=f.last || now-f.last>=120*second) continue;
      // Only a worker born in the original recovery interval qualifies.
      // Retrying or opening a later tab cannot restart this interval.
      const bool severe=kib>=page_watermark(live)+(384ull<<10);
      for (const auto& p:table)
        if (p.used && !p.exited && p.content_worker && p.content_owner==scope &&
            p.content_birth>f.last && p.content_birth<=now &&
            p.content_birth-f.last<60*second &&
            (now-f.last<60*second || (severe && now-p.content_birth<60*second))) return true;
      break;
    }
    return false;
  }
  // A launchd retry can arrive around +11 s, while a foreground
  // command still holds the headroom released by the lost page.
  // In budget mode require room for the replacement and its audio
  // helper. This guard expires at +20 s even if occupancy stays high.
  // Do not penalize unrelated jobs or an unidentified browser.
  template<class Process, size_t N>
  int crowded(const Process (&table)[N], uint64_t now, uint64_t scope, bool room) const {
    const auto* f=scope ? recent(now,scope) : nullptr;
    if (!f) return 0;
    int live=0;
    for (const auto& child : table) live+=child.used && !child.exited;
    return !room || live+2>f->live ? live+2 : 0;
  }
};

struct ServiceRetries {
  struct Entry {
    char label[128];
    uint64_t last, scope;
    unsigned count;
  } entries[32];
  bool repeated(const char* label, uint64_t now, uint64_t scope = 0) {
    if (!label || !*label || !now) return false;
    const size_t n = strnlen(label, sizeof(entries[0].label));
    if (n == sizeof(entries[0].label)) return false;
    Entry* oldest = entries;
    for (auto& entry : entries) {
      if (entry.last < oldest->last) oldest = &entry;
      if (!entry.last || entry.scope != scope || strcmp(entry.label, label)) continue;
      // Do not count simultaneous requests as distinct retry intervals.
      if (now >= entry.last && now - entry.last < 400000000ull) return false;
      // For unscoped labels only count sustained one-second retries.
      // Interleaved ten-second requests from different clients can share
      // a name even when no parent coalition was supplied.
      const auto delta = now - entry.last;
      if (now < entry.last || delta > 1800000000ull ||
          (!scope && (delta < 750000000ull || delta > 1250000000ull))) entry.count = 0;
      entry.last = now;
      const unsigned threshold = scope ? 3 : 4;
      if (entry.count < threshold) ++entry.count;
      return entry.count == threshold;
    }
    memcpy(oldest->label, label, n + 1);
    oldest->last = now;
    oldest->scope = scope;
    oldest->count = 1;
    return false;
  }
  void clear() {
    for (auto& entry : entries) entry.last = 0;
  }
};

// A new tab can re-enter launchd on its ten-second retry timer after
// a WebKit worker exits. Match that exact job and its live client scope,
// even when the regular burst reserve was consumed by earlier workers.
// Only the debug desktop reserve can lend these two otherwise idle slots.
struct ContentRetries {
  // A WebKit renderer can time out waiting for its audio helper before
  // launchd retries. Share the second page retry seat on first demand,
  // without expanding the pool or taking a shell or renderer position.
  template<class Process>
  static int audio_slot(const Process* table, int limit, const char* label, bool room) {
    constexpr int slot = kCommandFirst-1;
    if (!room || limit!=kDesktopContent || !label ||
        strcmp(label,"com.apple.audio.SandboxHelper") ||
        !table[kDesktopRenderer].used || table[kDesktopRenderer].exited ||
        table[slot].used) return -1;
    return slot;
  }

  struct Entry { char job[96]; uint64_t owner, first; };
  Entry history[16]{};
  unsigned cursor{};
  uint64_t last{};
  template<class Process>
  int claim(const Process* table, uint64_t now, bool room, const char* label, uint64_t scope) {
    constexpr uint64_t second=1000000000ull;
    if (!room || !now || now<last) {
      for (auto& e:history) e={};
      last=0;
      return -1;
    }
    if (!web_content_job(label)) return -1;
    const size_t len=strlen(label);
    // A bare service name without a live group cannot identify a caller.
    if (len>=sizeof(history[0].job) || (!scope && (len<37 || label[len-37]!='.'))) return -1;
    for (auto& e:history) {
      if (!e.first || e.owner!=scope || strcmp(label,e.job)) continue;
      if (now<e.first || now-e.first>15*second) e.first=now;
      if (now-e.first<2*second || (last && now-last<2*second)) return -1;
      constexpr int first=kCommandFirst-2;
      static_assert(first>=kCommandFirst-kDesktopHeadroom/2+2);
      for (int slot=first;slot<kCommandFirst;++slot) {
        if (table[slot].used) continue;
        e={};
        last=now;
        return slot;
      }
      return -1;
    }
    auto& e=history[cursor++%16];
    memcpy(e.job,label,len+1);
    e.owner=scope;
    e.first=now;
    return -1;
  }
};

// A launchd job denied during login may be retried only after ten
// seconds. Match the full label and group in the same shell generation.
// The shell PID bounds a short burst, it does not establish a dependency.
static bool login_support(const char* label) {
  return label && !strcmp(label,"com.apple.akd");
}

// In the reduced pool, two shared login services can still be waiting
// when a live WebKit renderer is trying to load its first page. Share
// the existing experimental loan pool only on a real launchd retry.
// This is an admission hint, not a claim about the caller's identity.
struct PageDependencies {
  struct Attempt { int32_t renderer; uint64_t since; } pending[2]{};
  template<class Process>
  int retry(const Process* table, const char* label, uint64_t now, bool room) {
    if (!label) return -1;
    const int kind=login_support(label) ? 0 : !strcmp(label,"com.apple.accountsd") ? 1 : -1;
    if (kind<0) return -1;
    auto& attempt=pending[kind];
    const auto& renderer=table[kDesktopRenderer];
    if (!room || !now || !renderer.used || renderer.exited ||
        renderer.host_pid<=0 || renderer.pid<=1) {
      attempt={};
      return -1;
    }
    if (renderer.pid!=attempt.renderer || now<attempt.since ||
        now-attempt.since>13000000000ull) {
      attempt={renderer.pid,now};
      return -1;
    }
    if (now-attempt.since<9000000000ull) return -1;
    attempt={};
    return trial_loan(table,room);
  }
};

// A per-client XPC job can retry every ten seconds while all the normal
// service positions are in use. Require one unambiguous live application
// in a non-default coalition. Never promote the worker to a UI client.
// Called only by launchd, with the process table locked.
struct ClientRetries {
  struct Pending {
    uint64_t first, birth, group;
    int32_t pid, host;
    char label[128];
  } entries[32]{};
  static constexpr uint64_t second = 1000000000ull;
  static constexpr int slot = kTrialEnd - 1;
  uint64_t last{};
  static_assert(slot >= kTrialStart + 2); // keep both audio discovery positions
  struct Launch { int32_t pid; int slot; uint64_t time; bool loaned=false; };

  // Protected by the process lock. The grant is provisional until the host
  // fork succeeds. Neither failure path may spend another client's cooldown
  // or clear a later launch occupying the same history slot.
  struct Ticket {
    uint64_t *clock{}, previous{}, stamp{};
    Launch* launch{};
    Pending* retry{};
    int32_t owner{};
    uint64_t birth{};
    // A pane startup and its host's retry record have different PIDs.
    int32_t retry_owner{};
    uint64_t retry_birth{}, retry_group{};
    void finish(bool success) {
      if (!clock) return;
      if (!success) {
        if (*clock==stamp) *clock=previous;
        if (launch && launch->pid==owner && launch->time==birth) launch->loaned=false;
      } else if (retry && retry->first==stamp && retry->pid==retry_owner &&
                 retry->birth==retry_birth && retry->group==retry_group) {
        retry->first=0;
      }
      clock=nullptr;
    }
  };

  template<class Process>
  static const Process* client(const Process* table, const uint64_t* ids, uint64_t& group) {
    group=0;
    if (!ids || (ids[0]<=2 && ids[1]<=2)) return nullptr;
    const Process* owner=nullptr;
    for (int i=0;i<kMaxProcs;++i) {
      const auto& p=table[i];
      if (!p.used || p.exited || !p.gui_client || p.pid<=1 || p.host_pid<=0 || !p.start_ticks)
        continue;
      for (int j=0;j<2;++j) {
        if (ids[j]<=2 || p.coalition[j]!=ids[j]) continue;
        if (owner) return nullptr;
        owner=&p;
        group=ids[j];
        break;
      }
    }
    return owner;
  }

  // The label alone never qualifies a request for foreground capacity.
  // Accept one live GUI owner in either of the two resource coalitions.
  template<class Process>
  static int pane_limit(const Process* table, const uint64_t* ids, int& pid) {
    uint64_t group=0;
    const auto* owner=client(table,ids,group);
    pid=owner ? owner->pid : 0;
    return owner ? kDesktopApps+1 : kDesktopServices;
  }

  // With the table locked, a pane that runningboardd would remove on
  // first rejection can use the existing per-client loan. No new slots.
  template<class Process, class Usage>
  int pane_slot(const Process* table, const uint64_t* ids, const char* label,
                const Usage& usage, uint64_t now, bool room, Ticket* ticket=nullptr) {
    if (!settings_pane(label) || !now || table[slot].used ||
        (last && (now<last || now-last<10*second))) return -1;
    uint64_t group=0;
    if (!client(table,ids,group)) return -1;
    return claim(usage,now,room,nullptr,ticket);
  }

  struct Observation { uint64_t group{}; int32_t owner{}; Pending* repeated{}; Pending* fresh{}; };
  template<class Process>
  int32_t retry(const Process* table, const uint64_t* ids, const char* label, uint64_t now,
                Pending** candidate=nullptr, Observation* observed=nullptr) {
    if (candidate) *candidate=nullptr;
    if (observed) *observed={};
    if (!now || !ids || (ids[0]<=2 && ids[1]<=2) || !label || !*label ||
        (last && now<last)) return 0;
    // A loan to another GUI client can span several launchd retries.
    // Keep the actual observation times while occupied or cooling down.
    const bool available=!table[slot].used && (!last || now-last>=10*second);
    const size_t n=strnlen(label,sizeof(entries[0].label));
    if (n==sizeof(entries[0].label)) return 0;
    uint64_t group=0;
    const Process* owner=client(table,ids,group);
    if (!owner) return 0;
    // Related extensions often share their GUI owner's jetsam coalition
    // but have separate resource coalitions. Interleaved requests for
    // the same label must not continually reset one another's timer.
    // Only refine a verified owner. Empty groups can change every
    // attempt, so retain the existing match for a fresh allocation.
    if (ids[0]>2 && ids[0]!=owner->coalition[0] && group==ids[1]) {
      bool bound=false;
      for (int i=0;i<kMaxProcs;++i) {
        const auto& member=table[i];
        if (!member.used || member.exited || member.coalition[0]!=ids[0]) continue;
        if (member.coalition[1]!=group) return 0;
        if (member.pid>1 && member.host_pid>0 && member.start_ticks) bound=true;
      }
      if (bound) {
        group=ids[0];
        if (observed) *observed={group,owner->pid,nullptr};
      }
    }
    auto* oldest=entries;
    for (auto& e:entries) {
      if (now<e.first || now-e.first>15*second) e.first=0;
      if (e.first<oldest->first) oldest=&e;
      if (!e.first || e.group!=group || e.birth!=owner->start_ticks ||
          e.pid!=owner->pid || e.host!=owner->host_pid || strcmp(e.label,label)) continue;
      const auto elapsed=now-e.first;
      if (elapsed<9*second) {
        if (elapsed>=400000000ull) e.first=now;
        return 0;
      }
      // If pressure still prevents admission, remember this attempt.
      // The next launchd retry can recheck capacity without a second
      // ten-second delay. A successful loan consumes this history.
      e.first=now;
      if (observed && observed->owner) observed->repeated=&e;
      if (!available) return 0;
      if (candidate) *candidate=&e;
      return owner->pid;
    }
    *oldest={now,owner->start_ticks,group,owner->pid,owner->host_pid,{}};
    memcpy(oldest->label,label,n+1);
    if (observed && observed->owner) observed->fresh=oldest;
    return 0;
  }

  // Carry only the latest UI extension's priority into its first
  // dependency. A shared jetsam group alone cannot claim it. The
  // extension must still own the requesting resource group. Its GUI
  // host's startup job has priority over repeats of that same job.
  Launch pane{};
  int32_t pane_owner{}, helper_pid{};
  int helper_slot=-1;

  // A pane can share a jetsam group with its GUI while belonging to a
  // distinct resource group. Use the publication rule at admission too:
  // only the owner's own request can spend its one-time startup grant.
  template<class Process>
  static bool primary_group(const Process& owner, const uint64_t* ids) {
    return ids && ids[0]>2 && ids[1]>2 &&
           owner.coalition[0]==ids[0] && owner.coalition[1]==ids[1];
  }

  // Only launchd records a binding. Keep the owner captured at admission
  // until the parent has a live host process. A failed fork publishes
  // nothing. Never infer a relationship from a position in the table.
  struct Primary {
    int owner_slot{}, child_slot{};
    int32_t owner{}, child{}, owner_host{}, child_host{};
    uint64_t birth{}, child_birth{}, resource{}, shared{};
    uint32_t session{}, uid{}, image{};
    Launch followup{};
    char label[sizeof(Pending::label)]{};
    template<class Process>
    bool matches(const Process* table, bool starting=false) const {
      if (!session || owner<=1 || child<=1 || owner_slot<0 || owner_slot>=kMaxProcs ||
          child_slot<0 || child_slot>=kCommandFirst) return false;
      const auto& app=table[owner_slot];
      const auto& job=table[child_slot];
      return app.used && !app.exited && app.gui_client && app.pid==owner && app.cred.euid==uid &&
             app.execs.load()==image && app.host_pid==owner_host && app.start_ticks==birth && app.coalition[0]==resource &&
             app.coalition[1]==shared && job.used && !job.exited && !job.gui_client &&
             job.pid==child && job.host_pid>0 && job.start_ticks && job.coalition[0]==resource &&
             job.coalition[1]==shared &&
             (starting || (job.host_pid==child_host && job.start_ticks==child_birth));
    }
  };
  // Four startup positions and one shared recovery loan can be live.
  Primary active[5]{};
  template<class Process>
  static Primary prepare(const Process* table, const uint64_t* ids, int32_t owner,
                         int pos, int32_t child, uint32_t session, const char* label) {
    if (!session || !ids || ids[0]<=2 || ids[1]<=2 || owner<=1 || child<=1 ||
        pos<0 || pos>=kCommandFirst || !label || !*label) return {};
    Primary p{};
    const auto n=strnlen(label,sizeof p.label);
    if (n==sizeof p.label) return {};
    uint64_t group=0;
    const auto* app=client(table,ids,group);
    if (!app || app->pid!=owner || !primary_group(*app,ids)) return {};
    p.owner_slot=int(app-table);
    p.child_slot=pos;
    p.owner=owner;
    p.child=child;
    p.owner_host=app->host_pid;
    p.birth=app->start_ticks;
    p.resource=ids[0];
    p.shared=ids[1];
    p.uid=app->cred.euid;
    p.image=app->execs.load();
    p.session=session;
    memcpy(p.label,label,n+1);
    return p;
  }
  template<class Process>
  bool publish(const Process* table, Primary& p) {
    if (!p.matches(table,true)) return false;
    Primary* free=nullptr;
    for (auto& prev:active) {
      if (!prev.matches(table)) { free=&prev; continue; }
      if (prev.owner==p.owner || prev.child==p.child) return false;
    }
    if (!free) return false;
    p.child_host=table[p.child_slot].host_pid;
    p.child_birth=table[p.child_slot].start_ticks;
    *free=p;
    return true;
  }
  template<class Process>
  const Primary* primary(const Process* table, int32_t owner, uint32_t session) const {
    if (owner>1 && session)
      for (const auto& p:active)
        if (p.owner==owner && p.session==session && p.matches(table)) return &p;
    return nullptr;
  }
  void note_pane(int32_t pid, int pos, int32_t owner, uint64_t now) {
    if (pid<=1 || pos<0 || pos>=kMaxProcs || owner<=1 || !now) return;
    pane={pid,pos,now};
    pane_owner=owner;
    deferred={};
  }
  template<class Process, class Demand>
  static bool competing(const Process* table, const Demand& demand, int32_t owner, uint64_t now) {
    for (const auto& item:demand.recent) {
      if (!item.pid || item.pid==owner || now<item.time || now-item.time>Demand::interval) continue;
      const auto& p=table[item.slot];
      if (p.used && !p.exited && p.pid==item.pid) return true;
    }
    return false;
  }
  // The process lock covers both exit and admission. A reserved child
  // counts even before host_pid is published. Once it exits, the loan
  // ends but the wait status stays in its used slot until the parent
  // reaps it. Only the normal free-slot searches can pick a new slot.
  template<class Process>
  static bool loan_held(const Process* table, int pos, int32_t pid) {
    return pos>=0 && pos<kMaxProcs && pid>1 && table[pos].used &&
           !table[pos].exited && table[pos].pid==pid;
  }
  // A retry in an older pane can occupy the recovery slot just before
  // a different pane opens. Remember which loan started the cooldown.
  // A new pane may use an ordinary hole once, only while that loan is
  // live, measured and in the same verified application and session.
  struct Recovery {
    uint64_t stamp{}, resource{};
    int32_t owner{}, child{};
    uint32_t session{};
  } recovery{};
  // A fully attributed first request can miss the pressure threshold.
  // Keep its identity for one normal launchd retry, not a reservation or
  // a saved credit. Another service or another pane cannot consume it.
  struct DeferredPane {
    Pending request{};
    uint64_t birth{};
    int32_t host{}, primary_child{};
    uint32_t image{}, session{};
  } deferred{};
  struct PaneBudget { int ordinary=-2; uint64_t credit{}; bool sibling{}; };
  template<class Process, class Usage, class Demand>
  int first_dependency(const Process* table, const Observation& seen, const uint64_t* ids,
                       const char* label, uint64_t now, uint64_t login, const Demand& demand,
                       const Usage& usage, bool room, int32_t next_pid, Ticket& ticket, uint32_t session,
                       const idroid::task_memory::ServiceBudget<kMaxProcs>* samples=nullptr,
                       PaneBudget* checked=nullptr) {
    const auto* prior=&deferred.request;
    const bool retry=seen.repeated!=nullptr;
    auto* request=retry ? seen.repeated : seen.fresh;
    if (!room || !login || now<login || now-login<=27*second || next_pid<=1 || ticket.clock ||
        !pane.time || now<pane.time || pane.loaned || (!retry && now-pane.time>=10*second) ||
        !seen.owner || seen.owner!=pane_owner || !ids ||
        ids[0]<=2 || ids[1]<=2 || ids[0]!=seen.group || !label || !*label ||
        strnlen(label,sizeof(Pending::label))==sizeof(Pending::label) ||
        !request || request->first!=now || request->pid!=pane_owner ||
        request->group!=seen.group || strcmp(request->label,label)) return -1;
    if (retry && (seen.fresh || !prior->first || now<prior->first ||
        now-prior->first<9*second || now-prior->first>15*second ||
        prior->pid!=pane_owner || prior->group!=seen.group || strcmp(prior->label,label) ||
        prior->host!=request->host || prior->birth!=request->birth ||
        session!=deferred.session || usage.measured!=usage.live)) return -1;
    if (loan_held(table,helper_slot,helper_pid)) return -1;
    const auto& ext=table[pane.slot];
    if (!ext.used || ext.exited || ext.gui_client || ext.pid!=pane.pid || ext.host_pid<=0 ||
        !ext.start_ticks || ext.coalition[0]!=ids[0] || ext.coalition[1]!=ids[1]) return -1;
    uint64_t group=0;
    const auto* host=client(table,ids,group);
    const auto* main=primary(table,pane_owner,session);
    if (!host || host->pid!=pane_owner || host->start_ticks!=request->birth ||
        host->host_pid!=request->host || host->coalition[0]<=2 ||
        host->coalition[0]==ids[0] || group!=ids[1] ||
        !main || !strcmp(label,main->label) ||
        competing(table,demand,pane_owner,now)) return -1;
    // Reuse an actual hole in the regular desktop pool. Leave the last
    // position available to the shell. No login or trial allocation.
    const int free=ordinary_slot(table);
    // The same locked sample table supplied usage. Give credit only
    // for this verified GUI owner, never for its other panes or workers.
    const auto credit=samples && usage.live==usage.measured
        ? samples->window_credit(main->owner_slot,*host,now) : 0;
    if (retry && (!credit || ext.host_pid!=deferred.host || ext.start_ticks!=deferred.birth ||
        ext.execs.load()!=deferred.image || ext.cred.euid!=host->cred.euid ||
        main->child!=deferred.primary_child)) return -1;
    bool sibling=false;
    if (!retry && last && last==recovery.stamp && last<pane.time && now-last<10*second &&
        credit && borrowed>=0 && borrower==recovery.child &&
        recovery.owner==pane_owner && recovery.session==session &&
        recovery.resource!=ids[0] && recovery.resource!=host->coalition[0]) {
      const auto& job=table[borrowed];
      sibling=job.used && !job.exited && !job.gui_client && job.pid==borrower &&
              job.host_pid>0 && job.start_ticks && job.coalition[0]==recovery.resource &&
              job.coalition[1]==ids[1] && job.cred.euid==host->cred.euid;
    }
    // Do not combine accelerated admission with a smaller memory reserve.
    // Updating the same clock also prevents a second accelerated grant.
    if (checked) *checked={free,credit,sibling};
    if (free<0) return -1;
    if (claim(usage,now,room,request,&ticket,&pane,sibling ? 0 : credit,sibling)<0) {
      // Only a pressure denial can extend the first request. Do not
      // extend a cooldown, a competing launch or a previous extension.
      if (!retry && credit && !sibling && (!last || (now>=last && now-last>=10*second)) &&
          ext.cred.euid==host->cred.euid && !prior->first)
        deferred={*request,ext.start_ticks,ext.host_pid,main->child,ext.execs.load(),session};
      return -1;
    }
    helper_slot=free;
    helper_pid=next_pid;
    return free;
  }

  // Never borrow the sustained, named, app, command or renderer positions.
  int borrowed=-1;
  int32_t borrower=0;
  // If all the normal startup positions are in use, share (do not add
  // to) the one outstanding recovery loan. Only an actual second GUI
  // launch in this login, with both coalitions matching, may use it.
  template<class Process>
  int recovery_slot(const Process* table, bool allow_ordinary=false) const {
    if (loan_held(table,borrowed,borrower)) return -1;
    constexpr int first=kCommandFirst-kDesktopHeadroom;
    for (int i=first;i<first+kDesktopHeadroom/2;++i)
      if (!table[i].used) return i;
    return allow_ordinary ? ordinary_slot(table) : -1;
  }
  template<class Process, class Demand>
  int alternate_slot(const Process* table, const uint64_t* ids, uint32_t session,
                     const Launch& fresh, uint64_t now, uint64_t login, const Demand& demand) const {
    if (!session || !ids || ids[0]<=2 || ids[1]<=2 || !login || now<login || now-login<=27*second ||
        !fresh.time || fresh.loaned || now<fresh.time || now-fresh.time>Demand::interval ||
        (last && (now<last || now-last<10*second)) || fresh.slot<0 || fresh.slot>=kMaxProcs ||
        competing(table,demand,fresh.pid,now)) return -1;
    uint64_t group=0;
    const auto* app=client(table,ids,group);
    if (!app || app!=table+fresh.slot || app->pid!=fresh.pid ||
        !primary_group(*app,ids)) return -1;
    bool another=false;
    for (const auto& p:active) {
      if (!p.matches(table)) continue;
      if (p.owner==fresh.pid) return -1;
      if (p.session==session && p.uid==app->cred.euid) another=true;
    }
    if (!another) return -1;
    // Prefer idle login capacity. If fully occupied, an ordinary
    // position is eligible only with another one left for the shell.
    return recovery_slot(table,true);
  }
  template<class Process>
  static int ordinary_slot(const Process* table) {
    int free=-1;
    for (int i=0;i<kTrialStart;++i) {
      if (table[i].used) continue;
      if (free>=0) return free;
      free=i;
    }
    return -1;
  }
  template<class Process, class Usage, class Demand>
  int recover(const Process* table, const Observation& seen, const uint64_t* ids,
              uint64_t now, uint64_t login, const Demand& demand, const Usage& usage,
              bool room, int32_t next_pid, Ticket& ticket, uint32_t session) {
    if (!room || !login || now<login || now-login<=27*second || next_pid<=1 ||
        !seen.repeated || seen.repeated->first!=now || seen.repeated->pid!=seen.owner ||
        !ids || ids[0]<=2 || ids[1]<=2 || seen.group!=ids[0] ||
        seen.repeated->group!=seen.group) return -1;
    uint64_t parent=0;
    const auto* owner=client(table,ids,parent);
    if (!owner || owner->pid!=seen.owner || owner->start_ticks!=seen.repeated->birth ||
        owner->host_pid!=seen.repeated->host || parent!=ids[1] || owner->coalition[0]<=2 ||
        !primary(table,seen.owner,session) || competing(table,demand,seen.owner,now)) return -1;
    const int free=recovery_slot(table);
    if (free<0 || claim(usage,now,room,seen.repeated,&ticket)<0) return -1;
    borrowed=free;
    borrower=next_pid;
    recovery={now,seen.group,seen.owner,next_pid,session};
    return free;
  }

  // Stay below the measured desktop pressure threshold with room for
  // another window. Normal allocation and launchd's retry timer stay intact.
  template<class Usage>
  int claim(const Usage& usage, uint64_t now, bool room, Pending* candidate=nullptr,
            Ticket* ticket=nullptr, Launch* launch=nullptr, uint64_t credit=0, bool sibling=false) {
    using Budget=idroid::task_memory::ServiceBudget<kMaxProcs>;
    if ((credit || sibling) && (launch!=&pane || !candidate || usage.measured!=usage.live ||
                   credit>Budget::window_kib-2*Budget::unknown || (sibling && credit))) return -1;
    if (!room || !now || (last && (now<last || (!sibling && now-last<10*second))) ||
        !usage.kib || !usage.live || usage.measured>usage.live || usage.measured*5<usage.live*4 ||
        usage.kib>=3800ull*1024-Budget::window_kib+credit) return -1;
    if (ticket) {
      *ticket={&last,last,now,launch,candidate,
               launch ? launch->pid : 0,launch ? launch->time : 0,
               candidate ? candidate->pid : 0,candidate ? candidate->birth : 0,
               candidate ? candidate->group : 0};
    } else if (candidate) candidate->first=0;
    if (launch) launch->loaned=true;
    last=now;
    return slot;
  }
};

struct LoginRetries {
  // The login support job already has an early allocation in ServiceReserve.
  // When that position is kept for a foreground dependency, allow one
  // retry after the named-instance window closes. Never take slot 209.
  uint64_t supportFirst{};
  uint32_t supportSession{};
  template<class Process>
  int support(const Process* table,uint64_t now,uint64_t start,uint32_t session) {
    if (!session || now<start || now-start>27000000000ull) return -1;
    if (!supportFirst) {
      if (now-start<=15000000000ull) {
        supportFirst=now;
        supportSession=session;
      }
      return -1;
    }
    if (session!=supportSession || now<supportFirst || now-supportFirst<9000000000ull)
      return -1;
    supportSession=0;
    if (now-supportFirst>12000000000ull || now-start<15000000000ull) return -1;
    return table[endSlot-2].used ? -1 : endSlot-2;
  }
  struct Entry { char label[128]; uint64_t scope, first; uint32_t session; };
  Entry pending[32]{};
  static constexpr int firstSlot=kCommandFirst-6, endSlot=kCommandFirst-2;
  static_assert(firstSlot>=kCommandFirst-kDesktopHeadroom/2+2);
  template<class Process>
  int claim(const Process* table, uint64_t now, bool initial, uint32_t session,
            const char* label, uint64_t scope) {
    if (!session) return -1;
    const size_t n=strnlen(label,sizeof(pending[0].label));
    if (n==sizeof(pending[0].label)) return -1;
    const bool instance=n>37 && label[n-37]=='.' && desktop_instance_id(label+n-36);
    Entry* free=nullptr;
    for (auto& e:pending) {
      if (!e.first) { if (!free) free=&e; continue; }
      if (e.session!=session || e.scope!=scope || strcmp(e.label,label)) continue;
      if (now<e.first || now-e.first>12000000000ull) { e={}; return -1; }
      if (now-e.first<9000000000ull) return -1;
      e={};
      // A named instance must retain its complete UUID for ten seconds.
      // Do not let ordinary or per-client bursts consume that position.
      const int start=instance ? endSlot-2 : scope ? endSlot-1 : firstSlot;
      const int end=instance || scope ? start+1 : endSlot-2;
      for (int i=start;i<end;++i) if (!table[i].used) return i;
      return -1;
    }
    if (initial && free) {
      memcpy(free->label,label,n+1);
      free->session=session;
      free->scope=scope;
      free->first=now;
    }
    return -1;
  }
};

// The first login wave can borrow half of the ordinary headroom.
// Short retries get two more opportunities. Slow retries are matched
// separately so the client and command positions remain protected.
struct DesktopAdmission {
  uint64_t start{};
  ServiceRetries retry{};
  LoginRetries login{};
  int32_t shellPid{};
  int shellSlot{};
  // Some spawn requests carry no audit port. A distinct explicit audit
  // session must still never borrow from this shell. Check the live
  // generation under the process table lock, including after slot reuse.
  template<class Process, class Audit>
  uint32_t login_key(const Process* table, Audit* supplied) const {
    if (shellPid<=1) return 0;
    const auto& anchor=table[shellSlot];
    if (!anchor.used || anchor.exited || anchor.host_pid<=0 || anchor.pid!=shellPid) return 0;
    const auto* current=anchor.audit.load(std::memory_order_acquire);
    if (!current || (supplied && supplied!=current)) return 0;
    // Keep explicit and inherited requests separate, even for one login.
    return static_cast<uint32_t>(shellPid)*2u+(supplied!=nullptr);
  }
  template<class Process>
  int claim(const Process* table, uint64_t now, bool room, const char* label, uint64_t scope,
            uint32_t session=0, bool throttled=false) {
    if (!room || !now || !label || !*label || now<start) {
      retry.clear();
      login.supportFirst=login.supportSession=0;
      for (auto& e:login.pending) e.first=0;
      return -1;
    }
    if (!start) start=now;
    const bool initial=now-start<3000000000ull;
    // After the login window, a periodic background request without a
    // live client cannot claim the login reserve just by retrying fast.
    const bool eligible=!throttled || scope || now-start<=27000000000ull;
    const bool sustained=eligible && retry.repeated(label,now,scope);
    if (initial || sustained) {
      constexpr int first=kCommandFirst-kDesktopHeadroom;
      const int end=first+kDesktopHeadroom/2+(sustained ? 2 : 0);
      for (int i=first;i<end;++i) if (!table[i].used) return i;
    }
    if (!scope && !initial && login_support(label))
      return login.support(table,now,start,session);
    return login.claim(table,now,initial,session,label,scope);
  }
};

// Experimental admission for the second expansion position. Launchd
// retains every request and owns its own retry clock. This history only
// affects priority: a new shared job retried during a fresh application
// launch is stronger evidence than the number of background retries.
struct LaunchDemand {
  struct Entry { char label[128]; uint64_t scope, since, last; int32_t launch; };
  Entry entries[128]{};
  using Launch=ClientRetries::Launch;
  Launch recent[8]{};
  unsigned cursor{};
  static constexpr uint64_t interval = 20000000000ull;
  void begin(int32_t pid, uint64_t now, int slot) {
    if (pid>1 && slot>=0 && slot<=kDesktopBudget && now)
      recent[cursor++ % 8] = {pid,slot,now};
  }
  // Check the original PID on every use under the process table lock.
  // No free slot, normal or extra, implies an application identity.
  template<class Process>
  int32_t current(const Process* table, uint64_t now, uint64_t* wait = nullptr) const {
    for (unsigned i=0; i<8; ++i) {
      const auto& launch = recent[(cursor-1-i)%8];
      if (!launch.pid || now < launch.time || now-launch.time > interval) continue;
      const auto& p = table[launch.slot];
      if (p.used && !p.exited && p.pid==launch.pid && p.host_pid>0 &&
          idroid::mac_abi::installed_application(p.path)) {
        if (wait) *wait = p.launch_wait_ns.load(std::memory_order_acquire);
        return p.pid;
      }
    }
    return 0;
  }
  // A system application can block on the same per-process XPC startup
  // as a user application. This is a scheduling decision only. Do not
  // extend third-party ABI selection to system frameworks or extensions.
  static bool application_image(std::string_view path) {
    return idroid::mac_abi::installed_application(path) || idroid::mac_apps::system_application(path);
  }
  // Service startup can fail permanently before launchd's first retry.
  // Only a unique owner in the requested coalition is eligible. A launch
  // time or an application-shaped label alone proves nothing. Limit each
  // launch to one early loan from the existing client reserve.
  template<class Process>
  Launch* startup(const Process* table, const uint64_t* ids, uint64_t now) {
    uint64_t group=0;
    const auto* owner=ClientRetries::client(table,ids,group);
    if (!owner || !now || !ClientRetries::primary_group(*owner,ids)) return nullptr;
    for (auto& l:recent) {
      if (!l.pid || l.loaned || now<l.time || now-l.time>interval ||
          l.pid!=owner->pid || owner!=table+l.slot) continue;
      return application_image(owner->path) ? &l : nullptr;
    }
    return nullptr;
  }
  // Login retries can only be recorded for the first three seconds
  // and expire twelve seconds later. Once expired, prefer the scoped
  // position and then unscoped ones. Preserve named and command slots.
  template<class Process>
  static int startup_slot(const Process* table, uint64_t now, uint64_t login,
                          uint64_t last) {
    constexpr auto second=ClientRetries::second;
    if (!now || (last && (now<last || now-last<10*second))) return -1;
    if (!table[ClientRetries::slot].used) return ClientRetries::slot;
    if (!login || now<login || now-login<=15*second) return -1;
    constexpr int scoped=LoginRetries::endSlot-1;
    if (!table[scoped].used) return scoped;
    constexpr int named=LoginRetries::endSlot-2;
    for (int i=LoginRetries::firstSlot;i<named;++i)
      if (!table[i].used) return i;
    return -1;
  }
  bool retry(const char* label, uint64_t scope, int32_t active, uint64_t now, uint64_t wait) {
    if (!label || !*label || !now) return false;
    const size_t size = strnlen(label,sizeof(entries[0].label));
    if (size >= sizeof(entries[0].label)) return false;
    Entry* free = nullptr;
    for (auto& e : entries) {
      // A shared launch request normally retries every ten seconds. Retain
      // active periodic work across launch windows, but recycle idle history
      // after two windows so a long session cannot permanently fill the table.
      if (!e.last || (now>=e.last && now-e.last>2*interval)) {
        if (!free) free=&e;
        continue;
      }
      if (scope != e.scope || strcmp(label,e.label)) continue;
      if (now < e.last || (e.launch && e.launch != active)) {
        e.since = e.last = now;
        e.launch = active;
        return false;
      }
      e.last = now;
      for (const auto& launch : recent)
        if (active && launch.pid == active && e.launch == active && e.since >= launch.time &&
            now-e.since >= 400000000ull && now-launch.time <= interval &&
            // The launchd request can race the receive-only trap. A
            // periodic retry while the main thread is busy gets no boost.
            wait >= launch.time && wait <= now && now-wait >= 400000000ull &&
            (wait > e.since ? wait-e.since : e.since-wait) <= 100000000ull) return true;
      return false;
    }
    // Never evict a recent request to admit a new one.
    if (free) {
      memcpy(free->label,label,size+1);
      free->scope=scope;
      free->since=free->last=now;
      free->launch=active;
    }
    return false;
  }
};

// Aqua starts the desktop itself as launchd jobs, outside application.*.
// Let a genuine second request from such an owner use ordinary idle capacity.
// This scheduling hint does not change GUI status, privileges or ABI policy.
struct DesktopRetries {
  using Budget=idroid::task_memory::ServiceBudget<kMaxProcs>;
  static constexpr auto second=ClientRetries::second;
  static constexpr uint64_t ceiling=3800ull*1024-384ull*1024-Budget::unknown;

  // The Aqua display agent is a shared desktop resource. Only use the
  // normal pool after sampling settles. Its private XPC agent must still
  // establish ownership and retry, like any other service dependency.
  template<class Usage>
  static bool display_agent(int limit,int parent,const char* path,char* const* args,
                            bool local,bool room,Usage&& sample) {
    if (!local || !room || limit!=kDesktopServices || parent!=1 || !path ||
        strcmp(path,"/usr/libexec/xpcproxy") || !args || !args[0] || !args[1] ||
        strcmp(args[1],"com.apple.colorsync.useragent")) return false;
    const auto usage=sample();
    return usage.live && usage.live==usage.measured && usage.kib && usage.kib<=ceiling;
  }

  struct History {
    ClientRetries::Pending request;
    uint64_t shared, granted;
    uint32_t session, image;
    int slot;
    int32_t child;
  } history[8]{};

  template<class Process>
  static const Process* owner(const Process* table, const uint64_t* ids,
                              const DesktopAdmission& login, uint32_t session) {
    if (!session || !ids || ids[0]<=2 || ids[1]<=2 || login.shellPid<=1 ||
        login.shellSlot<0 || login.shellSlot>=kMaxProcs) return nullptr;
    const auto& anchor=table[login.shellSlot];
    const auto* audit=anchor.audit.load(std::memory_order_acquire);
    if (!anchor.used || anchor.exited || anchor.pid!=login.shellPid || !anchor.desktop_shell ||
        !audit || !anchor.cred.euid || anchor.host_pid<=0 || !anchor.start_ticks ||
        session/2!=uint32_t(anchor.pid)) return nullptr;
    // A desktop resource provider may have a private dependency of
    // its own. Only admit a retry for a sole, live owner in BOTH groups.
    // A service already sharing either group makes attribution ambiguous.
    // Keep the original shell rule for existing multi-member groups.
    const Process* found=nullptr;
    unsigned members=0;
    for (int i=0;i<kMaxProcs;++i) {
      const auto& p=table[i];
      if (!p.used || p.exited ||
          (p.coalition[0]!=ids[0] && p.coalition[1]!=ids[1])) continue;
      ++members;
      if (!p.desktop_shell && !p.gui_client && !p.desktop_provider) continue;
      if (found || p.gui_client || p.pid<=1 || p.host_pid<=0 || !p.start_ticks ||
          p.cred.euid!=anchor.cred.euid || p.audit.load(std::memory_order_acquire)!=audit ||
          !ClientRetries::primary_group(p,ids)) return nullptr;
      found=&p;
    }
    if (found && found->desktop_provider && !found->desktop_shell &&
        (members!=1 || found->ppid!=1 || found->execs.load()!=1)) return nullptr;
    return found;
  }

  // Under the process lock, carry observations across temporary pressure.
  // Only a successful fork spends the backoff. Preserve both the per-owner
  // delay and the global rate limit even after an early service exit.
  template<class Process>
  int claim(const Process* table, const Process& app, const char* label, uint32_t session,
            uint64_t now, uint64_t login, const LaunchDemand& demand, const Budget& budget,
            bool room, int32_t next_pid, ClientRetries::Ticket& ticket) {
    if (!login || now<login || now-login<=27*second || !label || !*label || next_pid<=1 ||
        !session || ticket.clock) return -1;
    auto n=strnlen(label,sizeof(history[0].request.label));
    if (n==sizeof(history[0].request.label)) return -1;
    History *match=nullptr,*available=nullptr;
    const auto image=app.execs.load();
    unsigned live=0;
    bool blocked=false, duplicate=false, other_waiting=false;
    for (auto& e:history) {
      auto& r=e.request;
      if (now<e.granted || now<r.first) return -1;
      const bool active=e.granted && ClientRetries::loan_held(table,e.slot,e.child);
      live+=active;
      if ((active && r.pid==app.pid) || (e.granted && now-e.granted<10*second))
        blocked=true;
      // Two long-lived instances for different desktop owners can
      // otherwise take both loans indefinitely. Keep the second available
      // for a different dependency during the first cooldown. After that,
      // allow a duplicate only when no distinct request is still retrying.
      // This only controls extra loans, never normal launchd allocation.
      if (active && !strcmp(r.label,label)) {
        duplicate=true;
        if (now-e.granted<60*second) blocked=true;
      }
      if (!active && r.first && now-r.first<=15*second && strcmp(r.label,label) &&
          e.session==session) other_waiting=true;
      if (r.pid==app.pid && r.host==app.host_pid && r.birth==app.start_ticks &&
          e.session==session && e.image==image && r.group==app.coalition[0] &&
          e.shared==app.coalition[1] && !strcmp(r.label,label)) match=&e;
      if (!active && (!r.first || now-r.first>15*second) &&
          (!e.granted || now-e.granted>=60*second)) available=&e;
    }
    if (!match) {
      if (!available) return -1;
      *available={};
      available->request={now,app.start_ticks,app.coalition[0],app.pid,app.host_pid,{}};
      memcpy(available->request.label,label,n+1);
      available->session=session;
      available->image=image;
      available->shared=app.coalition[1];
      return -1;
    }
    auto& r=match->request;
    const auto elapsed=now-r.first;
    if (r.first && elapsed<400000000ull) return -1;
    const bool repeat=r.first && elapsed>=9*second && elapsed<=15*second;
    r.first=now;
    if (!repeat || blocked || live>=2 || (duplicate && other_waiting) || !room ||
        (match->granted && now-match->granted<60*second) ||
        ClientRetries::competing(table,demand,0,now)) return -1;
    const int slot=ClientRetries::ordinary_slot(table);
    if (slot<0 || !budget.window_credit(unsigned(&app-table),app,now)) return -1;
    const auto usage=budget.total(table,now);
    if (!usage.live || usage.measured!=usage.live || usage.kib>ceiling) return -1;
    ticket={&match->granted,match->granted,now,nullptr,&r,0,0,r.pid,r.birth,r.group};
    match->granted=now;
    match->slot=slot;
    match->child=next_pid;
    return slot;
  }
};

// A second XPC request can arrive before launchd retries the first.
// Bind it to the published pair, not a service name or the startup slot.
// Only spend ordinary desktop capacity, once per launch and one live at
// a time. A new launch, a selected pane or memory pressure takes priority.
struct StartupDependency {
  using Budget=idroid::task_memory::ServiceBudget<kMaxProcs>;
  using Ticket=ClientRetries::Ticket;
  static constexpr auto second=ClientRetries::second;
  uint64_t last{};
  int slot=-1;
  int32_t child{};
  struct Check { int owner{}; uint64_t kib{}, credit{}; unsigned measured{}, live{}; };
  template<class Process>
  int claim(const Process* table, ClientRetries& clients, const uint64_t* ids,
            const char* label, uint32_t session, uint64_t now, uint64_t login,
            const LaunchDemand& demand, const Budget& budget, bool room,
            int32_t next_pid, Ticket& ticket, Check& check) {
    check={};
    if (!session || !login || now<login || now-login<=27*second || next_pid<=1 ||
        !label || !*label || ticket.clock || !ids || ids[0]<=2 || ids[1]<=2 ||
        strnlen(label,sizeof(ClientRetries::Pending::label))==sizeof(ClientRetries::Pending::label))
      return -1;
    // Most elastic jobs have no GUI owner. Do not rescan the process
    // table until both IDs match a published startup.
    for (auto& pair:clients.active) {
      if (pair.session!=session || pair.resource!=ids[0] || pair.shared!=ids[1] ||
          !pair.matches(table) || !strcmp(pair.label,label)) continue;
      const auto& app=table[pair.owner_slot];
      uint64_t group=0;
      if (ClientRetries::client(table,ids,group)!=&app ||
          !LaunchDemand::application_image(app.path)) return -1;
      for (const auto& launch:demand.recent) {
        if (!launch.loaned || launch.slot!=pair.owner_slot || launch.pid!=pair.owner ||
            !launch.time || now<launch.time || now-launch.time>LaunchDemand::interval) continue;
        if (pair.followup.loaned || ClientRetries::loan_held(table,slot,child) ||
            (last && (now<last || now-last<10*second)) ||
            (clients.pane.time && (now<clients.pane.time || now-clients.pane.time<10*second)) ||
            ClientRetries::competing(table,demand,pair.owner,now)) return -1;
        const auto usage=budget.total(table,now);
        const auto credit=usage.measured==usage.live ?
            budget.window_credit(pair.owner_slot,app,now) : 0;
        check={pair.owner,usage.kib,credit,usage.measured,usage.live};
        const int free=ClientRetries::ordinary_slot(table);
        if (!room || free<0 || !usage.kib || !usage.live || usage.measured!=usage.live ||
            usage.kib>=3800ull*1024-Budget::window_kib+credit) return -1;
        pair.followup={pair.owner,free,now,true};
        ticket={&last,last,now,&pair.followup,nullptr,pair.owner,now};
        last=now;
        slot=free;
        child=next_pid;
        return slot;
      }
    }
    return -1;
  }
};

// A GUI domain requests its auxiliary bootstrapper before window restoration
// or registration. Bind one short admission window to the live Aqua agent.
// Each role can borrow an ordinary slot at most once, including in flight.
struct LoginBootstrap {
  // Delayed PendingLogin::reconcile anchors at proxy_start, which on cold
  // shader boots can already be 3-5 s old. Keep a 15 s bounded window for the
  // 10 one-shot GUI domain roles so login handoff cannot expire on arrival.
  static constexpr uint64_t duration=15000000000ull;
  int anchor=-1;
  int32_t pid{}, host{};
  uint64_t birth{}, started{};
  unsigned used{};
  static bool starts(const char* label) {
    return label && !strcmp(label,"com.apple.UserEventAgent-Aqua");
  }
  // Jobs seen between GUI domain creation and Finder's first window.
  // Do not let arbitrary events or speculative workers drain the pool.
  static unsigned role(const char* label) {
    static constexpr const char* names[]={
      "com.apple.xpc.otherbsd", "com.apple.universalaccessd",
      "com.apple.containermanagerd", "com.apple.backgroundtaskmanagement.agent",
      "com.apple.pboard", "com.apple.WindowManager.agent",
      "com.apple.controlcenter", "com.apple.tccd",
      "com.apple.secinitd", "com.apple.SecureBackupDaemon"
    };
    static_assert(sizeof names/sizeof *names<=10);
    if (label) for (unsigned i=0;i<sizeof names/sizeof *names;++i)
      if (!strcmp(label,names[i])) return 1u<<i;
    return 0;
  }
  template<class Process>
  void begin(const Process* table,int pos,int32_t next,uint64_t now) {
    if (pos<0 || pos>=kMaxProcs || next<=1 || !now || started) return;
    const auto& job=table[pos];
    if (!job.used || job.exited || job.pid!=next || job.host_pid<=0 || !job.start_ticks) return;
    anchor=pos;
    pid=next;
    host=job.host_pid;
    birth=job.start_ticks;
    started=now;
  }
  template<class Process,class Usage>
  int claim(const Process* table,const Usage& usage,uint64_t now,bool room,
            const void* supplied,const char* name,unsigned& ticket) {
    if (ticket || !started || !room || now<started || now-started>=duration ||
        !usage.live || !usage.kib || usage.measured>usage.live ||
        usage.measured*2<usage.live || usage.defer(true,true,true)) return -1;
    const auto& job=table[anchor];
    if (!job.used || job.exited || job.pid!=pid || job.host_pid!=host ||
        job.start_ticks!=birth || (supplied && supplied!=job.audit.load())) return -1;
    const unsigned bit=role(name);
    if (!bit || (used&bit)) return -1;
    const int slot=ClientRetries::ordinary_slot(table);
    if (slot<0) return -1;
    ticket=bit;
    used|=bit;
    return slot;
  }
  void rollback(unsigned& ticket) {
    used&=~ticket;
    ticket=0;
  }
};

struct ServiceReserve {
  ServiceRetries retries;
  uint64_t first, last;
  enum class Burst { Idle, Content, Page, Audio, Pair, PageAudio, AudioPage, Third } burst;
  bool prioritizing(int limit, bool image, uint64_t now) const {
    return limit == kDesktopServices && !image && (!first || (now >= first && now - first < 90000000000ull));
  }
  // Called inside the process table lock. Admit one extra worker at a
  // time after login, including after pressure subsides. Never evict.
  template<class Process>
  int claim(const Process* procs, int limit, uint64_t now, bool available,
            bool image = false, const char* job = nullptr, uint64_t scope = 0,
            bool paired = false, bool requested = false) {
    if (!now || !available || now < first || now < last) {
      if (first) retries.clear();
      first = last = 0;
      burst = Burst::Idle;
      return -1;
    }
    if (!first) first = now;
    // For up to 90 s after saturation, hold the last common slot for
    // repeated demand. Web and image jobs retain their original access.
    const bool startup = prioritizing(limit, image, now);
    const bool frequent = startup && retries.repeated(job, now, scope);
    if (now - first < 15000000000ull) {
      // A cold Aqua session can request akd at saturation and retry on
      // a ten-second timer. Give that retry the first common position
      // before the wave of ten-second retries at t+20 s. Leave the last
      // common position and every web position untouched.
      static_assert(kExtraServices == 2);
      if (paired || !startup || last || !login_support(job) ||
          now - first < 10000000000ull || procs[kDesktopBudget].used ||
          procs[kDesktopBudget + 1].used) return -1;
      last = now;
      return kDesktopBudget + 1;
    }
    // After a quiet interval two content jobs can arrive together. On a
    // site change a sequence of WebContent and per-client audio helpers
    // may start in either order. Only an alternating sequence can use
    // a third web position. Charge two seconds per admission afterwards.
    constexpr uint64_t interval = 2000000000ull;
    const uint64_t elapsed = now - last;
    const bool content = limit == kDesktopContent;
    const bool page = content && web_content_job(job);
    const bool audio = content && job && !strcmp(job, "com.apple.audio.SandboxHelper");
    const bool pair = burst == Burst::Pair || burst == Burst::PageAudio || burst == Burst::AudioPage;
    const bool use_pair = content && elapsed < interval &&
                          (burst == Burst::Page || burst == Burst::Audio || burst == Burst::Content);
    const bool third = elapsed < interval &&
                       ((burst == Burst::PageAudio && page) || (burst == Burst::AudioPage && audio));
    const unsigned cost = burst == Burst::Third ? 3 : (pair ? 2 : 1);
    if (!use_pair && !third && elapsed < cost * interval) return -1;
    const bool web = limit == kDesktopWeb || limit == kDesktopSupport || limit == kDesktopContent;
    if (!web && limit != kDesktopServices) return -1;
    // Leave at least two positions for the network, GPU and content workers.
    static_assert(kExtraWeb >= 4);
    const int common = kDesktopBudget + kExtraServices;
    const int end = common + (web ? kExtraWeb : (image ? 2 : 0));
    // The same per-login worker can first be requested when the browser
    // opens. Keep its eligibility beyond the initial 10-15 second window.
    // Use only a free common slot after the ordinary rate/pressure checks.
    const bool login = startup && !scope && login_support(job);
    const bool helper = paired ? (limit == kDesktopServices && !image && requested)
                               : !startup || frequent || login;
    const int bottom = third || !helper ? common : kDesktopBudget + 1;
    for (int slot = end - 1; slot >= bottom; --slot) {
      if (procs[slot].used) continue;
      // Failed claims leave the last successful transition untouched.
      if (third) {
        burst = Burst::Third;
      } else if (use_pair) {
        if (burst == Burst::Page && audio) burst = Burst::PageAudio;
        else if (burst == Burst::Audio && page) burst = Burst::AudioPage;
        else burst = Burst::Pair;
      } else if (content && elapsed >= 2 * interval) {
        burst = page ? Burst::Page : (audio ? Burst::Audio : Burst::Content);
      } else {
        burst = Burst::Idle;
      }
      last = now;
      return slot;
    }
    // A late login dependency can arrive after the common reserve is
    // occupied. Prefer an idle low position. If per-client helpers have
    // already filled this part of the pool, let an active browser share
    // its own reserve while retaining one worker for navigation.
    if (!paired && limit == kDesktopServices && !image && !scope && login_support(job) &&
        procs[kDesktopBudget + 1].used) {
      constexpr int slot = kDesktopRenderer + 2;
      static_assert(slot + 1 < kDockExtra && kDockExtra + 2 < kDesktopWeb);
      if (!procs[slot].used && !procs[slot+1].used) {
        int free = 0;
        for (int k=kDockExtra+1; k<kDesktopWeb; ++k) free += !procs[k].used;
        if (free >= 2) {
          burst = Burst::Idle;
          last = now;
          return slot;
        }
      }
      // The renderer has a dedicated slot. Neither image slot, the
      // final web worker, nor any command or app position is eligible.
      constexpr int overflow = kDesktopBudget + kExtraServices + 2;
      if (procs[kDesktopRenderer].used && procs[slot].used && procs[slot+1].used &&
          !procs[overflow].used && !procs[overflow+1].used) {
        burst = Burst::Idle;
        last = now;
        return overflow;
      }
    }
    return -1;
  }
};

// Per-guest state for proc_info(DIRTYCONTROL), protected by Table::lock.
// Input 0x04 is a deferral. GET reuses that bit for a different purpose.
// A caller outside the process holds a separate shutdown assertion.
static uint64_t service_clock_ns() {
  timespec ts{};
  if (clock_gettime(CLOCK_MONOTONIC, &ts)) return 0;
  return uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

// Guest resource and jetsam groups share the process table lock. IDs
// survive exec and are never reused after reap, even when a slot is reused.
struct SpawnCoalition {
  uint64_t id;
  uint32_t role, reserved;
  uint64_t reserved2;
};
static_assert(sizeof(SpawnCoalition) == 24);

struct Coalitions {
  struct Entry {
    uint64_t id;
    uint32_t type;
    bool terminating, suppressed, notified = false;
  };
  Entry entries[4 * kMaxProcs];
  uint64_t next;
  // Cumulative counts under the process table lock. Termination, the last
  // member leaving and launchd's reap are three distinct transitions.
  uint64_t requested = 0, empty = 0, reaped = 0;
  void init() {
    entries[0] = {1, 0, false, false};
    entries[1] = {2, 1, false, false};
    next = 100;
  }
  Entry* find(uint64_t id) {
    if (!id || id >= next) return nullptr;
    for (auto& e : entries) if (e.id == id) return &e;
    return nullptr;
  }
  int create(uint32_t flags, uint64_t& id) {
    const uint32_t type = (flags >> 4) & 15;
    if (type > 1 || (flags & ~0xff3u)) return d::EINVAL_;
    if (next == UINT64_MAX) return d::ENOSPC_;
    for (auto& e : entries) {
      if (e.id) continue;
      id = next++;
      e = {id, type, false, false};
      return 0;
    }
    return d::ENOSPC_;
  }
  template<class Processes>
  int finish(uint64_t id, bool reap, const Processes& processes) {
    auto* e = find(id);
    if (!e) return d::ESRCH_;
    if (id < 3) return d::EPERM_;
    if (!reap) {
      if (!e->terminating) ++requested;
      e->terminating = true;
      return 0;
    }
    if (!e->terminating) return d::EBUSY_;
    for (const auto& p : processes)
      if (p.used && !p.exited && p.coalition[e->type] == id) return d::EBUSY_;
    ++reaped;
    *e = {};
    return 0;
  }
  // Terminate can arrive before or after the last member exits. Claim the
  // event once under Table::lock, and enqueue it only after unlocking.
  template<class Processes>
  uint64_t take_notification(uint64_t id, const Processes& processes) {
    if (id <= 2) return 0;
    auto* e = find(id);
    if (!e || !e->terminating || e->notified) return 0;
    for (const auto& p : processes)
      if (p.used && !p.exited && p.coalition[e->type] == id) return 0;
    ++empty;
    e->notified = true;
    return id;
  }
  int child(const uint64_t* parent, const SpawnCoalition* spawn, uint64_t* ids) {
    for (unsigned t = 0; t < 2; ++t) {
      ids[t] = parent[t];
      if (!spawn[t].id || spawn[t].id == parent[t]) continue;
      auto* e = find(spawn[t].id);
      if (!e || e->terminating) return d::ESRCH_;
      if (e->type != t) return d::EINVAL_;
      ids[t] = e->id;
    }
    return 0;
  }
  // Store the guest policy only. It must never modify OHOS process QoS.
  int policy(uint64_t id, uint32_t flavor, bool set, uint32_t& value) {
    auto* e = find(id);
    if (!e) return d::ESRCH_;
    if (e->type != 1) return d::ENOTSUP_;
    if (flavor != 1 || (set && value > 1)) return d::EINVAL_;
    if (set) e->suppressed = value != 0;
    else value = e->suppressed;
    return 0;
  }
};

// Collect on the slow path under Table::lock. The caller prints after
// dropping it so a full log pipe cannot block guest process management.
enum class SpawnFailure { Slots, Task, Fork };
struct SpawnFailureReport {
  uint64_t requested = 0, empty = 0, reaped = 0;
  const char* reason = nullptr;
  uint32_t count = 0;
  int tracked = 0, opt_in = 0, busy = 0, idle = 0, quiet = 0, helpers = 0;
  int32_t examples[6]{};
  struct { int task; int32_t pid; } candidates[32];
  int caller = 0, limit = 0, live = 0, pending = 0, exited = 0, error = 0;
  unsigned extra_used = 0, app_failure = 0;
  bool application = false;
  const char* pane = nullptr;
  int pane_owner = 0;
  int capacity = -1;
  int owners[5]{};
  bool inspect_queues = false;
  // Each helper snapshot takes the shared IPC lock and walks port rights.
  // Repeated launchd slot denials can describe the same helpers for minutes.
  // Keep reporting all sampled failures, but limit only this extra work.
  static bool queue_sample(uint64_t& last, uint64_t now, bool ordinary) {
    if (!ordinary) return true;
    if (!now || (last && now >= last && now-last < 30000000000ull)) return false;
    last=now;
    return true;
  }
  template<class Shared>
  void capture(Shared& table, int parent, int ceiling, SpawnFailure stage, int host_error = 0) {
    if (ceiling >= kMaxProcs) return;
    const unsigned category = static_cast<unsigned>(stage);
    const uint32_t record = ++table.spawn_failures[category];
    // A service retry storm must not hide a terminal's first failures.
    // Keep the original per-stage total and sample the interactive pool
    // separately. Both counters are protected by the process table lock.
    const bool interactive = ceiling == kDesktopBudget;
    if (application) app_failure = ++table.application_failures[category];
    const bool initial = (interactive && ++table.terminal_failures[category] <= 4) ||
                         (application && (app_failure <= 12 || !(app_failure % 16)));
    if (!pane && !initial && record > 4 && record % 32 && (record & (record - 1))) return;
    reason = stage == SpawnFailure::Slots ? "slots" : stage == SpawnFailure::Task ? "task" : "fork";
    count = record;
    requested = table.coalitions.requested;
    empty = table.coalitions.empty;
    reaped = table.coalitions.reaped;
    caller = parent;
    limit = ceiling;
    error = host_error;
    if (application) {
      const int positions[] = {kDesktopApps-2,kDesktopApps-1,kDesktopApps,kFilePanel,kDesktopBudget};
      for (int k = 0; k < 5; ++k) {
        const auto& p = table.procs[positions[k]];
        owners[k] = p.used ? p.pid : 0;
      }
    }
    if (interactive || application) {
      for (int k = 0; k < kExtraServices + kExtraWeb; ++k)
        if (table.procs[kDesktopBudget + k].used) extra_used |= 1u << k;
    }
    const uint64_t now = service_clock_ns();
    for (int k = 0; k < ceiling; ++k) {
      const auto& p = table.procs[k];
      if (!p.used) continue;
      if (p.exited) ++exited;
      else if (p.host_pid <= 0) ++pending;
      else {
        ++live;
        const auto& activity = p.activity;
        tracked += (activity.flags & ServiceActivity::Track) != 0;
        opt_in += (activity.flags & ServiceActivity::IdleExit) != 0;
        busy += activity.busy || activity.external;
        idle += activity.idle_after_work();
        if (activity.quiet(now)) {
          ++quiet;
          if (p.ppid == 1 && !p.tty_inode && !p.suspend_count &&
              ServiceActivity::system_helper(p.path)) {
            if (helpers < 6) examples[helpers] = p.pid;
            if (helpers < 32) candidates[helpers] = {p.task, p.pid};
            ++helpers;
          }
        }
      }
    }
    inspect_queues = !pane && helpers && queue_sample(table.last_service_snapshot, now,
        stage==SpawnFailure::Slots && parent==1 && ceiling==kDesktopServices && !application);
  }
  ~SpawnFailureReport() {
    if (!reason) return;
    if (pane)
      ILOG(kLoad, "macOS pane %s owner=%d stage=%s limit=%d unused=%d pending=%d exited=%d capacity=%d normal=%d errno=%d",
           pane,pane_owner,reason,limit,limit-live-pending-exited,pending,exited,
           capacity,int(ipc::host_memory_normal()),error);
    if (application)
      ILOG(kLoad, "macOS spawn pressure application stage=%s count=%u owners200_203_208=%d,%d,%d,%d,%d used208_213=%#x capacity=%d normal=%d errno=%d",
           reason, app_failure, owners[0], owners[1], owners[2], owners[3], owners[4], extra_used,
           capacity, int(ipc::host_memory_normal()), error);
    if (limit == kDesktopBudget)
      ILOG(kLoad, "macOS spawn pressure terminal caller=%d used208_213=%#x normal=%d",
           caller, extra_used, int(ipc::host_memory_normal()));
    ILOG(kLoad, "macOS spawn pressure groups=%u requested=%llu empty=%llu reaped=%llu",
         count, (unsigned long long)requested, (unsigned long long)empty, (unsigned long long)reaped);
    int checked = 0, queued = 0, backed = 0, shared = 0, clear = 0;
    int manager = 0, client = 0, unresolved = 0;
    for (int k = 0; inspect_queues && k < helpers && k < 32; ++k) {
      const auto q = ipc::service_queues(candidates[k].task, candidates[k].pid);
      if (!q.valid) continue;
      ++checked;
      queued += q.pending;
      backed += q.recoverable;
      shared += q.unbacked;
      manager += q.manager;
      client += q.client;
      unresolved += q.unresolved;
      if (!q.pending && q.recoverable && !q.unbacked) ++clear;
    }
    if (inspect_queues)
      ILOG(kLoad, "macOS spawn pressure ipc_snapshot=%u checked=%d queued=%d backed=%d shared=%d clear=%d manager=%d client=%d unresolved=%d",
           count, checked, queued, backed, shared, clear, manager, client, unresolved);
    ILOG(kLoad, "macOS spawn pressure %s count=%u caller=%d limit=%d live=%d pending=%d exited=%d errno=%d tracked=%d opt_in=%d busy=%d idle_after_work=%d quiet60=%d helpers=%d examples=%d,%d,%d,%d,%d,%d",
           reason, count, caller, limit, live, pending, exited, error, tracked, opt_in, busy, idle,
           quiet, helpers, examples[0], examples[1], examples[2], examples[3], examples[4], examples[5]);
  }
};

constexpr uint32_t kBootAuditSession = 100000;
constexpr uint32_t kAssignAuditSession = UINT32_MAX;
constexpr uint64_t kAuditGraphicalAccess = 0x0010;
constexpr uint64_t kAuditConsoleAccess = 0x2000;
constexpr uint64_t kAuditAuthenticated = 0x4000;

struct AuditSession {
  AuditInfo info;
  AuditSession* next;
  unsigned members;
};

struct ContainerLease {
  mac_cache::Identity cache;  // owner zero for normal brokered leases
  char directory[512];
  char key[42];
  dev_t dev;
  ino_t ino;
  uint64_t handle;
  bool consumed, app_directory;
};

struct Proc {
  ContainerLease leases[3];
  mac_container::Identity container_source;
  ServiceActivity activity;
  MemoryPriority memory;
  bool content_worker, guest_kill, gui_client, desktop_shell;
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  bool desktop_provider, store_update; // launchd classifications, never inherited by fork
  task_memory::LaunchReserve launch_reserve;
  task_memory::ServiceBudget<kMaxProcs>::Parent cow_parent;
  std::atomic<uint64_t> cow_text_kib;
#endif
  std::atomic<uint32_t> workqueue_count;
  uint64_t content_owner, content_birth;
  bool used;
  bool exited;
  bool deny_attach;
  int32_t pid;
  int32_t ppid;
  int32_t pgid, sid;
  uint64_t tty_inode, start_ticks;
  int32_t tty_dev, tty_fg;
  std::atomic<uint64_t> launch_wait_ns;
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  // Only launchd's first xpcproxy image. The parent samples the last
  // completed stage without having to interrupt the child or trace IPC.
  uint64_t proxy_since;
  std::atomic<uint64_t> service_connect_ns;
  std::atomic<unsigned> proxy_step;
  unsigned proxy_reported;
#endif
  int32_t host_pid;
  int32_t task;
  int32_t status;
  int32_t suspend_count;          // > 0: held before entering guest code
  std::atomic<uint32_t> suspend_seq;
  std::atomic<uint32_t> execs;    // EVFILT_PROC: images entered (NOTE_EXEC)
  uint32_t forks;                 // children created (NOTE_FORK)
  int first_fork_error;           // initial launchd only, under Table::lock
  uint64_t observers[(kMaxProcs + 63) / 64];  // EVFILT_PROC monitor slots, under Table::lock
  bool monitors_children;
  mine::orphans::State orphan;
  bool login_handoff;             // diagnostic only, set once when spawning
  char path[sizeof(g_exe_path)];
  uint8_t image_uuid[16];
  uint8_t cdhash[20];
  ImageNames names;
  bool has_cdhash;
  Cred cred;                      // inherited by spawned children
  std::atomic<AuditSession*> audit;
  Quarantine quarantine;
  int32_t responsible_pid;  // 0 means this process, otherwise the live or retired guest PID
  uint32_t qos_latency;
  uint32_t qos_throughput;
  uint32_t task_role;  // TASK_UNSPECIFIED on a newly created task
  uint64_t coalition[2];
  uint32_t persona;               // kNoPersona, or the persona it was spawned into (inherited)
  bool task_gone;                 // its task (port space) has been destroyed
  bool sandboxed;                 // a sandbox profile was applied to it (inherited); see set_sandboxed
  char container[512];            // sandbox data container path, if containerized
};

// LaunchServices reads bundle metadata that is already visible on this
// mount. One outstanding reference per issuer, never a container lease.
// Reclaim at either endpoint's exec/exit even if delivery was cancelled.
struct BundleRead {
  int32_t issuer, receiver;
  ContainerLease reference;
};
struct Table {
#if defined(MINE_DESKTOP_PROBE)
  std::atomic<unsigned> memory_calls[desktop_probe::Roles+2][17][2];
#endif
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  task_memory::ServiceBudget<kMaxProcs> service_memory;
#if defined(MINE_TECH_PREVIEW)
  using Reports = TaskReports<task_memory::ServiceBudget<kMaxProcs>>;
  Reports reports;
  Reports::Snapshot report[kMaxProcs];
#endif
#endif
  BundleRead bundle_reads[32];
  shm::Lock lock;
  shm::Lock audit_lock;
  std::atomic<uint32_t> events;  // original shared word outside macOS
  std::atomic<uint32_t> sequences[kMaxProcs];  // never reset while recycling slots
  // Serialize only competing consumers of the same parent's child events.
  // Never hold either lock while sleeping for an event.
  shm::Lock child_wait[kMaxProcs];
  std::atomic<uint32_t> child_changes[kMaxProcs];
  void* slots[8];                // shared kernel objects other modules keep (by name below)
  int32_t next_pid;
  uint32_t next_audit_session;
  AuditSession* audit_sessions;
  int32_t identity_pid;
  std::atomic<uint32_t> identity_epoch;
  uint32_t spawn_failures[3];  // cumulative per boot, under lock
  uint32_t terminal_failures[3], application_failures[3];
  uint64_t last_service_snapshot;  // boot-local monotonic ns, under lock
  // wait4 may beat the process monitor to an exit. Keep bounded history,
  // indexed by full guest PID, independent of recycled process slots.
  struct { int32_t pid, status; uint32_t execs, forks; } recent[kMaxProcs];
  Coalitions coalitions;
  ContentRestart content_restart;
#if defined(MINE_TRIAL_WEB_RECOVERY) || defined(MINE_TECH_PREVIEW)
  std::atomic<uint64_t> action_ns{0};
#endif
#if defined(MINE_TRIAL_WEB_RECOVERY)
  uint64_t swap_probe_ns{}, swap_reported_ns{};
#endif
  bool subreaper;
  Proc procs[kMaxProcs];  // a slot stays taken until the process is reaped
};

Table* g;

// The guard must be declared before the table lock. Both coalition types
// may become empty in the same transition, including a failed host fork.
struct CoalitionNotifications {
  uint64_t ids[2]{};
  uint64_t waiting = 0;
  int members = 0;
  int32_t examples[4]{};
  ~CoalitionNotifications() {
    if (waiting)
      ILOG(kLoad, "macOS coalition waiting id %llu members %d pids %d,%d,%d,%d",
           (unsigned long long)waiting, members, examples[0], examples[1], examples[2], examples[3]);
    for (const auto id : ids)
      if (id) ipc::coalition_empty(id);
  }
};
int g_self = 0;  // process slot, independent of the IPC task index

Proc& self() { return g->procs[g_self]; }
Proc* by_pid(int32_t pid);

void wake_child_waiters(int slot) {
  auto& event = g->child_changes[slot];
  if (event.load(std::memory_order_relaxed)) shm::wake_all(&event);
}

void notify_parent_locked(const Proc& p) {
  if (!loader::macos_profile()) return;
  if (auto* parent = by_pid(mine::orphans::parent(p))) wake_child_waiters(parent - g->procs);
}

// Port rights outlive process membership. END is the last process leaving,
// not the destruction of an audit-session port. Caller holds audit_lock.
void move_session_locked(Proc& p, AuditSession* next) {
  auto* old = p.audit.exchange(next, std::memory_order_acq_rel);
  if (old == next) return;
  if (next) ++next->members;
  if (old && --old->members == 0 && old->info.session != kBootAuditSession)
    audit_device::publish(audit_device::End, old->info, p.pid, p.cred);
}

void move_session(Proc& p, AuditSession* next) {
  shm::Hold guard(g->audit_lock);
  move_session_locked(p, next);
}

// Called with Table::lock held. A monitor obtains both the counters and
// its subscription in event_state(). Consuming the bit coalesces successive
// events until the monitor rescans the counters. A stale bit after detach
// or slot reuse can only request an extra scan, never deliver a note.
void notify_observers_locked(Proc& p) {
  if (!loader::macos_profile()) { shm::wake_all(&g->events); return; }
  for (unsigned i = 0; i < (kMaxProcs + 63) / 64; ++i) {
    auto bits = p.observers[i];
    if (!bits) continue;
    p.observers[i] = 0;
    while (bits) {
      const auto slot = i * 64 + __builtin_ctzll(bits);
      shm::wake_all(&g->sequences[slot]);
      bits &= bits - 1;
    }
  }
}

// Signals can terminate a task without on_exit. Preserve the fallback
// poll for these infrequent events, including signals sent to job groups.
void notify_signal() {
  if (!loader::macos_profile()) { shm::wake_all(&g->events); return; }
  for (auto& seq : g->sequences)
    if (seq.load(std::memory_order_relaxed)) shm::wake_all(&seq);
  for (auto& seq : g->child_changes)
    if (seq.load(std::memory_order_relaxed)) shm::wake_all(&seq);
}

#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
using DesktopBudget=task_memory::ServiceBudget<kMaxProcs>;
static std::atomic<bool> service_memory_ready{false};
#endif

void mark_exited(Proc& p, CoalitionNotifications& notes) {
#if defined(MINE_TRIAL_WEB_RECOVERY)
  if (!p.exited && p.content_worker && p.host_pid>0 && !p.guest_kill)
    g->content_restart.worker_exit(p.content_owner,p.content_birth,p.status);
#endif
  g->content_restart.forget_proxy(p.pid);
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  // Capture before clearing the slot. The rolling estimate is not PSS.
  // No matching guest request does not by itself establish an OOM.
  if (!p.exited && p.gui_client && p.status==9 && service_memory_ready.load(std::memory_order_acquire)) {
    const auto usage=g->service_memory.total(g->procs,service_clock_ns(),&p);
    ILOG(kLoad,"macOS GUI loss pid=%d requested=%d live=%u measured=%u KiB=%llu departingKiB=%llu",
         p.pid,int(p.guest_kill),usage.live,usage.measured,(unsigned long long)usage.kib,
         (unsigned long long)usage.departing_kib);
  }
#endif
  if (!p.exited && p.content_worker && p.status == 9) {
    int live = 0;
    for (const auto& child : g->procs) live += child.used && !child.exited;
    const auto now=service_clock_ns();
    unsigned measured=0;
    uint64_t kib=0, worker=0;
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    if (p.content_owner && !p.guest_kill && service_memory_ready.load(std::memory_order_acquire) &&
        getenv("MINE_TEST_LOCAL_SERVICES")) {
      const auto usage=g->service_memory.total(g->procs,now,&p);
      worker=usage.departing_kib;
      measured=usage.measured;
      kib=usage.kib;
    }
#endif
    if (const auto delay=g->content_restart.note(now,p.content_owner,p.guest_kill,p.status,live,measured,kib,worker))
      ILOG(kLoad,"macOS WebContent cooldown pid=%d live=%d scoped=%d seconds=%u measured=%u KiB=%llu workerKiB=%llu",
           p.pid,live,p.content_owner != 0,delay,measured,(unsigned long long)kib,(unsigned long long)worker);
  }
  if (!p.exited && g->subreaper && mine::orphans::adopt(g->procs, p.pid)) {
    shm::wake_all(&g->sequences[0]);
    wake_child_waiters(0);
  }
  if (!p.exited && loader::macos_profile()) {
    sysv_sem::release(p.pid);
    sysv_shm::release(p.pid);
    notify_parent_locked(p);
    trap::net_process_exit(p.pid);
    notify_observers_locked(p);
  }
  if (!p.exited && p.audit.load()) move_session(p, nullptr);
  for (auto& r : g->bundle_reads) if (r.issuer==p.pid || r.receiver==p.pid) r={};
  for (auto& lease : p.leases) lease = {};
  p.exited = true;
  if (loader::macos_profile())
    for (int i = 0; i < 2; ++i)
      notes.ids[i] = g->coalitions.take_notification(p.coalition[i], g->procs);
}

// An OHOS procfs inode may change on eviction. Check the task birth time
// after opening the pidfd, so a recycled native PID cannot redirect delivery.
uint64_t parse_start_ticks(const char* record) {
  // Field 2 (comm) may itself contain spaces and parentheses.
  const char* p = strrchr(record, ')');
  if (!p || p[1] != ' ') return 0;
  p += 2;
  for (int field = 3; field < 22; ++field) {
    if (!*p || *p == ' ') return 0;
    p = strchr(p, ' ');
    if (!p) return 0;
    ++p;
  }
  if (*p < '0' || *p > '9') return 0;
  char* end;
  errno = 0;
  const uint64_t value = strtoull(p, &end, 10);
  return !errno && *end == ' ' ? value : 0;
}

uint64_t read_host_stat(pid_t pid, char (&record)[1024]) {
  char path[64];
  snprintf(path, sizeof path, "/proc/%d/stat", pid);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  ssize_t n;
  do { n = read(fd, record, sizeof record - 1); } while (n < 0 && errno == EINTR);
  close(fd);
  if (n <= 0) return 0;
  record[n] = 0;
  return parse_start_ticks(record);
}

uint64_t host_start_ticks(pid_t pid) {
  char record[1024];
  return read_host_stat(pid, record);
}

void bind_host_pid(Proc& process, pid_t pid) {
  process.host_pid = pid;
  if ((loader::macos_profile() || process.tty_inode) && !process.start_ticks)
    process.start_ticks = host_start_ticks(pid);
}

// Publish the fork only when the parent has a host pid to poll. This also
// keeps failed forks out of NOTE_FORK.
void child_started_locked(Proc& child, pid_t host, bool pending = false) {
  bind_host_pid(child, host);
  child.orphan.spawn_pending = pending;
  if (!pending) wake_child_waiters(g_self);
  self().forks++;
  notify_observers_locked(self());
  if (self().monitors_children) shm::wake_all(&g->sequences[g_self]);
}

// An exec of a running process (not a spawned child's first image): NOTE_EXEC.
void note_exec(SpawnPriority priority = {}) {
  {
    shm::Hold h(g->lock);
    for (auto& r : g->bundle_reads) if (r.issuer==self().pid || r.receiver==self().pid) r={};
    for (auto& lease : self().leases) lease = {};
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    self().proxy_since = 0;
#endif
    self().cow_text_kib.store(0,std::memory_order_relaxed);
    self().execs++;
    if (loader::macos_profile()) {
      // No reader may associate the old executable with the new version.
      if (priority.flags) self().memory.spawn(priority, self().activity, service_clock_ns());
      self().activity.was_busy = false;
      self().activity.idle_since = 0;
      self().path[0] = 0;
      self().has_cdhash = false;
    }
    notify_observers_locked(self());
  }
}

Proc* by_pid(int32_t pid) {
  for (auto& p : g->procs)
    if (p.used && p.pid == pid) return &p;
  return nullptr;
}

// posix_spawn's persona attributes (_posix_spawn_persona_info: id, flags, uid, gid): the
// process enters the persona, with the ids the flags name (POSIX_SPAWN_PERSONA_UID/GID).
void adopt_persona(Proc& p, const uint32_t* info) {
  p.persona = info[0];
  if (info[1] & 0x10000) p.cred.ruid = p.cred.euid = p.cred.svuid = info[2];
  if (info[1] & 0x20000) p.cred.rgid = p.cred.egid = p.cred.svgid = info[3];
}

Proc* by_host_pid(int32_t hp) {
  for (auto& p : g->procs)
    if (p.used && p.host_pid == hp) return &p;
  return nullptr;
}

// Copies a NULL-terminated guest string array into the host heap.
// True when --only names this program (or is not given).
bool only_matches(const char* gpath) {
  if (!g_log_only[0]) return true;
  const char* base = strrchr(gpath, '/');
  base = base ? base + 1 : gpath;
  size_t n = strlen(base);
  for (const char* p = g_log_only; *p;) {
    const char* e = strchr(p, ',');
    size_t len = e ? static_cast<size_t>(e - p) : strlen(p);
    if (len == n && strncmp(p, base, n) == 0) return true;
    p += len + (e ? 1 : 0);
  }
  return false;
}

// The strings added to a program's environment, into `out` (room for 17): the --guest-env
// ones, or none of them when --only names other programs (some daemons do not survive a
// changed environment), and the panel's, which every program gets. Returns how many.
int guest_env(const char* gpath, const char** out) {
  int n = 0;
  if (only_matches(gpath))
    for (int i = 0; i < g_nguest_env; ++i) {
      // A later --guest-env of the same name replaces this one (ikernel.args, which follows
      // the app's options, overrides them): a guest's getenv finds the first of a name.
      const char* eq = strchr(g_guest_env[i], '=');
      size_t len = eq ? static_cast<size_t>(eq - g_guest_env[i]) + 1 : strlen(g_guest_env[i]) + 1;
      bool replaced = false;
      for (int j = i + 1; j < g_nguest_env && !replaced; ++j)
        replaced = strncmp(g_guest_env[i], g_guest_env[j], len) == 0;
      if (!replaced) out[n++] = g_guest_env[i];
    }
#if defined(__OHOS__) && !defined(NDEBUG)
  if (loader::macos_profile() && log_on(Log::kFrames) && n < 16 &&
      (strstr(gpath, "/Resources/mbsystemadministration") ||
       strstr(gpath, "/MacOS/diskimagescontroller") ||
       strstr(gpath, "/SharedSupport/SetupAssistantSpringboard")))
    out[n++] = "OS_ACTIVITY_DT_MODE=1";
#endif
  if (g_panel_env) {
    out[n++] = g_panel_env;
#if defined(__OHOS__) && !defined(NDEBUG)
    if (strstr(gpath, "/WindowServer"))
      ILOG(kLoad, "macOS panel beat WindowServer %s", g_panel_env);
#endif
  }
  return n;
}

// `extra`: strings appended to the copy (--guest-env, for every program's environment).
char** copy_strings(uint64_t arr, const char* const* extra = nullptr, int nextra = 0) {
  const uint64_t* v = reinterpret_cast<const uint64_t*>(arr);
  size_t n = 0;
  while (v && v[n]) ++n;
  char** r = static_cast<char**>(calloc(n + nextra + 1, sizeof(char*)));
  for (size_t i = 0; i < n; ++i) r[i] = strdup(reinterpret_cast<const char*>(v[i]));
  for (int i = 0; i < nextra; ++i) r[n + i] = strdup(extra[i]);
  return r;
}

const int kSigMap[][2] = {  // Darwin, Linux (those that differ)
    {7, 0} /*SIGEMT*/, {10, SIGBUS}, {12, SIGSYS}, {16, SIGURG}, {17, SIGSTOP}, {18, SIGTSTP},
    {19, SIGCONT}, {20, SIGCHLD}, {23, SIGIO}, {29, 0} /*SIGINFO*/, {30, SIGUSR1}, {31, SIGUSR2},
    {21, SIGTTIN}, {22, SIGTTOU}, {24, SIGXCPU}, {25, SIGXFSZ}, {26, SIGVTALRM}, {27, SIGPROF},
    {28, SIGWINCH}};

int wait_status_to_darwin(int st) {
  if (WIFSIGNALED(st)) return (st & ~0x7f) | (linux_signal_to_darwin(WTERMSIG(st)) & 0x7f);
  if (WIFSTOPPED(st)) return (linux_signal_to_darwin(WSTOPSIG(st)) << 8) | 0x7f;
  return st;
}

}  // namespace

int darwin_signal_to_linux(int sig) {
  for (auto& m : kSigMap)
    if (m[0] == sig) return m[1];
  return sig;
}

int linux_signal_to_darwin(int sig) {
  for (auto& m : kSigMap)
    if (m[1] == sig && m[1]) return m[0];
  return sig;
}

namespace {
const char* const kSlotNames[8] = {"personas", "fileports"};
}

void* shared_slot(const char* name, size_t size) {
  for (int i = 0; i < 8; ++i)
    if (kSlotNames[i] && strcmp(kSlotNames[i], name) == 0) {
      // Made by the first process (before any fork), so every process has the same pointer.
      if (!g->slots[i]) g->slots[i] = shm::alloc(size);
      return g->slots[i];
    }
  return nullptr;
}

void init_first(int32_t pid) {
  g = shm::make<Table>();
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
  if (pid == 1 && loader::macos_profile() && getenv("MINE_TEST_VIRTUAL_DISPLAY")) {
    g->subreaper = mine::orphans::enable() == 0;
    const int error = g->subreaper ? 0 : errno;
    ILOG(kLoad, "macOS subreaper errno=%d", error);
  }
#endif
  g->next_pid = pid + 1;
  shared_slot("personas", 32 * 1024);
  shared_slot("fileports", 64 * 1024);
  Proc& p = g->procs[0];
  p.used = true;
  p.pid = pid;
  p.ppid = 0;
  bind_host_pid(p, getpid());
  p.task = 0;
  p.persona = kNoPersona;
  g->coalitions.init();
  p.coalition[0] = 1;
  p.coalition[1] = 2;
  if (loader::macos_profile()) {
    audit_device::init();
    sysv_sem::init();
    sysv_shm::init();
    cpu_topo::init();
    mac_qos::init();
    g->next_audit_session = kBootAuditSession + 1;
    auto* session = shm::make<AuditSession>();
    session->info.audit_uid = UINT32_MAX;  // AU_DEFAUDITID
    session->info.terminal_address_type = 4;  // AU_IPv4
    session->info.session = kBootAuditSession;
    session->info.flags = 1;  // AU_SESSION_FLAG_IS_INITIAL
    g->audit_sessions = session;
    session->members = 1;
    p.audit.store(session, std::memory_order_relaxed);
  }
  g_self = 0;
}

int32_t self_pid() { return self().pid; }
void note_cow_text_kib(uint64_t kib) {
  if (g && g_self >= 0 && kib) self().cow_text_kib.fetch_add(kib, std::memory_order_relaxed);
}
int32_t child_pid(int host) {
  shm::Hold hold(g->lock);
  Proc* child = by_host_pid(host);
  return child && mine::orphans::parent(*child) == self().pid ? child->pid : 0;
}
int32_t group_of(int32_t pid, bool session) {
  shm::Hold hold(g->lock);
  Proc* p = pid ? by_pid(pid) : &self();
  if (!p || (loader::macos_profile() && p->exited)) return -1;
  int group = session ? p->sid : p->pgid;
  return group ? group : 1;
}
trap::Sys set_group(int32_t pid, int32_t group, bool session) {
  shm::Hold hold(g->lock);
  if (loader::macos_profile() && (pid < 0 || group < 0)) return trap::Sys::fail(d::EINVAL_);
  Proc* p = pid ? by_pid(pid) : &self();
  if (!p || (p != &self() && mine::orphans::parent(*p) != self().pid)) return trap::Sys::fail(d::ESRCH_);
  if (group < 0) return trap::Sys::fail(d::EINVAL_);
  if (session && loader::macos_profile()) {
    if (p != &self()) return trap::Sys::fail(d::EPERM_);
    if (const int error = spawn_session::establish(*p)) return trap::Sys::fail(error);
    notify_parent_locked(*p);
    wake_child_waiters(g_self);
    return trap::Sys::ok(p->sid);
  }
  if (loader::macos_profile()) {
    if (p != &self() && (p->orphan.spawn_pending || p->orphan.failed_spawn))
      return trap::Sys::fail(d::ESRCH_);
    if (const int error = spawn_session::group_error(g->procs, self(), group, p))
      return trap::Sys::fail(error);
    if (p != &self() && p->execs.load()) return trap::Sys::fail(d::EACCES_);
    notify_parent_locked(*p);
    wake_child_waiters(p - g->procs);
  }
  if (session) { p->sid = p->pid; p->tty_inode = 0; }
  p->pgid = group ? group : p->pid;
  return trap::Sys::ok(session ? p->sid : 0);
}

void set_tty_foreground(int session, uint64_t inode, int group) {
  if (!inode || session <= 0) return;
  shm::Hold hold(g->lock);
  for (auto& p : g->procs)
    if (p.used && !p.exited && p.tty_inode == inode && p.sid == session) p.tty_fg = group;
}

void set_controlling_tty(uint64_t inode, int device) {
  shm::Hold hold(g->lock);
  self().tty_inode = inode;
  self().tty_dev = device;
  self().tty_fg = self().pid;
  if (!self().start_ticks) self().start_ticks = host_start_ticks(self().host_pid);
}

// Only launchd may use parenthood to validate its own un-reaped child.
// A successful host wait4 can release the PID before acquiring the process
// table lock. Count that window until the guest table has been updated.
struct LaunchdReap {
  static inline std::atomic<unsigned> pending{0};
  bool active;
  explicit LaunchdReap(bool enabled) : active(enabled) { if (active) ++pending; }
  ~LaunchdReap() { if (active) --pending; }
  LaunchdReap(const LaunchdReap&) = delete;
  LaunchdReap& operator=(const LaunchdReap&) = delete;
};

// Called under the table lock, AFTER pidfd_open. WNOWAIT never consumes an
// exit. A later reap cannot redirect delivery through this pinned handle.
static bool live_child_fd(int fd) {
  if (LaunchdReap::pending.load()) return false;
  siginfo_t info{};
  int result;
  do { result = waitid(P_PIDFD, static_cast<id_t>(fd), &info, WEXITED | WNOHANG | WNOWAIT); }
  while (result < 0 && errno == EINTR);
  return result == 0 && !info.si_pid;
}

static int open_bound_task(const Proc& p, int* reason = nullptr, bool direct_child = false) {
  if (reason) *reason = 3;
  if (p.host_pid <= 1 || !p.start_ticks) {
    errno = ESRCH;
    return -1;
  }
  int fd = static_cast<int>(syscall(SYS_pidfd_open, p.host_pid, 0));
  if (reason) *reason = 4;
  if (fd < 0) return -1;
  const uint64_t observed = host_start_ticks(p.host_pid);
  if (p.start_ticks != observed) {
    // Production OHOS can hide other tasks' stat files. Only accept an
    // independently verified, live child. A differing nonzero birth time
    // is a hard mismatch even if the new process is also a child.
    if (!observed && direct_child && live_child_fd(fd)) {
      if (reason) *reason = 0;
      return fd;
    }
    if (reason) *reason = observed ? 6 : 5;
    close(fd);
    errno = ESRCH;
    return -1;
  }
  return fd;
}

int signal_terminal_job(int32_t session, int32_t group, uint64_t inode, int sig) {
  // The PTY broker lives in Terminal, not the foreground job. Never use
  // a guest process group number as a native process group or PID.
  if ((sig != SIGINT && sig != SIGTSTP && sig != SIGCONT) ||
      session <= 1 || group <= 1 || !inode || group == session) return 0;
  shm::Hold hold(g->lock);
  const Proc* leader = by_pid(session);
  if (!leader || leader->exited || leader->tty_inode != inode) return 0;
  int sent = 0;
  for (const auto& p : g->procs) {
    if (!p.used || p.exited || p.sid != session || p.pgid != group ||
        p.tty_inode != inode || p.pid == session || p.cred.euid != leader->cred.euid) continue;
    int fd = open_bound_task(p);
    if (fd < 0) {
      ILOG(kLoad, "macOS PTY job %d unavailable errno %d", p.pid, errno);
      continue;
    }
    if (syscall(SYS_pidfd_send_signal, fd, sig, nullptr, 0) == 0) ++sent;
    else ILOG(kLoad, "macOS PTY job %d notification errno %d", p.pid, errno);
    close(fd);
  }
  if (sent) notify_signal();
  return sent;
}

#include "mac_memory_control.inc"

#if defined(MINE_DESKTOP_PROBE)
// Index only fixed operation classes. No target PID, supplied priority,
// limits, names or user data in the log. Counters are shared across fork.
void observe_memory(unsigned operation, int error) {
  if (!g) return;
  constexpr unsigned operations[] = {1,2,7,8,14,15,16,17,35,100,101,102,103,104,105,106,107};
  static_assert(std::size(operations) == sizeof(g->memory_calls[0]) / sizeof(g->memory_calls[0][0]));
  const unsigned role = !strcmp(g_exe_path,"/sbin/launchd") ? unsigned(desktop_probe::Roles) :
      !strcmp(g_exe_path,"/usr/libexec/runningboardd") ? unsigned(desktop_probe::Roles)+1 :
      unsigned(desktop_probe::role(g_exe_path));
  for (size_t i=0; i<std::size(operations); ++i) {
    if (operation != operations[i]) continue;
    const auto n = g->memory_calls[role][i][error != 0].fetch_add(1,std::memory_order_relaxed)+1;
    if (desktop_probe::sample(n))
      ILOG(kLoad,"macOS compat memory role=%u op=%u err=%d count=%u",role,operation,error,n);
    return;
  }
}
#endif

#if defined(__OHOS__) && !defined(NDEBUG)
int launch_main_tid = 0;
void main_wait(uint64_t start) {
  self().launch_wait_ns.store(start,std::memory_order_release);
}
#endif
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
void note_service_connect(uint64_t stamp) {
  auto& observed=self().service_connect_ns;
  auto last=observed.load(std::memory_order_relaxed);
  while (last<stamp && !observed.compare_exchange_weak(last,stamp,std::memory_order_release,
                                                        std::memory_order_relaxed)) {}
}
#endif
uint32_t self_pidversion() {
  return loader::macos_profile() ? 1 + self().execs.load() : 1;
}

uint32_t pidversion_of(int32_t pid) {
  shm::Hold hold(g->lock);
  const Proc* target = by_pid(pid);
  if (!target || target->exited) return 0;
  return loader::macos_profile() ? 1 + target->execs.load() : 1;
}

int get_responsible_pid(int32_t pid, int32_t* responsible) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  if (!p || p->exited) return d::ESRCH_;
  if (p != &self() && cred().euid != 0 && cred().euid != p->cred.euid) return d::EPERM_;
  *responsible = p->responsible_pid ? p->responsible_pid : p->pid;
  return 0;
}

int set_responsible_pid(int32_t pid, int32_t responsible) {
  const bool launch_proxy = strcmp(g_exe_path, "/usr/libexec/xpcproxy") == 0;
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  if (!p || p->exited) return d::ESRCH_;
  if (p != &self() && (cred().euid != 0 || p->ppid != self().pid)) return d::EPERM_;
  if (!responsible || responsible == p->pid) {
    p->responsible_pid = 0;
    return 0;
  }
  if (cred().euid != 0 && !launch_proxy) return d::EPERM_;
  Proc* owner = by_pid(responsible);
  if (!owner || owner->exited) return d::ESRCH_;
  p->responsible_pid = responsible;
  return 0;
}

std::atomic<uint32_t>* events_word() {
  if (!g) return nullptr;
  if (!loader::macos_profile()) return &g->events;
  shm::Hold h(g->lock);
  self().monitors_children = true;
  g->sequences[g_self].fetch_add(1, std::memory_order_relaxed);
  return &g->sequences[g_self];
}

bool event_state(int32_t pid, uint32_t* execs, uint32_t* forks, bool* exited, int32_t* status) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) {
    const auto& last = g->recent[uint32_t(pid) % kMaxProcs];
    if (pid > 0 && last.pid == pid) {
      *status = last.status;
      *execs = last.execs;
      *forks = last.forks;
    }
    return false;  // a new registration must still fail with ESRCH
  }
  // A monitor can also subscribe to the subsequent wait4 transition.
  if (loader::macos_profile())
    p->observers[g_self / 64] |= uint64_t(1) << (g_self % 64);
  *execs = p->execs;
  *forks = p->forks;
  *exited = p->exited;
  *status = p->status;
  return true;
}

trap::Sys deny_debug_attach() {
  shm::Hold hold(g->lock);
  if (prctl(PR_SET_DUMPABLE, 0L, 0L, 0L, 0L) != 0)
    return trap::Sys::fail(d::err(errno));
  self().deny_attach = true;
  ILOG(kLoad, "guest pid %d enabled attach protection", self().pid);
  return trap::Sys::ok();
}

int task_for_caller(int32_t pid) {
  shm::Hold hold(g->lock);
  Proc* target = by_pid(pid);
  if (!target || target->exited || (target != &self() && target->deny_attach))
    return -1;
  return target->task;
}

int task_of_pid(int32_t pid) {
  Proc* p = by_pid(pid);
  return p && !p->exited ? p->task : -1;
}

// Opt-in terminal measurements. Record only phase lengths, never arguments or environment.
static bool measure_launch;
static std::atomic<bool> measured_layout{false};
static void measure_fork_layout() {
#if defined(__OHOS__)
  if (!measure_launch || measured_layout.exchange(true, std::memory_order_relaxed)) return;
  FILE* fp = fopen("/proc/self/maps", "re");
  if (!fp) return;
  unsigned total = 0, guest = 0, shared = 0, writable = 0, reserved = 0;
  char line[1024];
  while (fgets(line, sizeof line, fp)) {
    unsigned long long addr, end;
    char flags[5];
    if (sscanf(line, "%llx-%llx %4s", &addr, &end, flags) != 3 || addr >= end) continue;
    ++total;
    if (!vm::in_guest(addr)) continue;
    ++guest;
    if (flags[3] == 's') ++shared;
    if (flags[1] == 'w') ++writable;
    if (!strncmp(flags, "---", 3)) ++reserved;
  }
  fclose(fp);
  ILOG(kLoad, "macOS launch pid %d maps total=%u guest=%u shared=%u writable=%u reserved=%u",
       self().pid, total, guest, shared, writable, reserved);
#endif
}
static uint64_t launch_us() {
  if (!measure_launch) return 0;
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
}

// Match only login jobs. Do not print arguments or environment values.
static const char* login_service(const char* path, const char* const* args) {
  if (!strcmp(path, "/usr/libexec/xpcproxy")) {
    for (auto a = args; a && *a; ++a) {
      if (!strcmp(*a, "com.apple.logind")) return "logind";
      if (!strcmp(*a, "com.apple.loginwindow") ||
          !strncmp(*a, "com.apple.loginwindow.", sizeof("com.apple.loginwindow.") - 1))
        return "loginwindow";
    }
    return nullptr;
  }
  const char* slash = strrchr(path, '/');
  if (slash && !strcmp(slash, "/logind")) return "logind";
  if (slash && !strcmp(slash, "/loginwindow")) return "loginwindow";
  return nullptr;
}

[[noreturn]] static void exec_preferred(const char*, const char* const*, const char* const*,
                                        const mac_arch::Preferences&, bool spawned=false);

// launchd may build a GUI pane's container attribute relative to the
// broker's home. Do not claim the broker's container for a GUI user.
// Let secinitd and the user's container manager handle first launch.
namespace {
bool container_directory(const char* name, struct stat* info);
void pane_home(const char* executable) {
  if (!loader::macos_profile() ||
      !std::string_view(executable).starts_with("/System/Library/ExtensionKit/Extensions/")) return;
  auto& p=self();
  char original[sizeof p.container], directory[sizeof p.container];
  bool candidate=false;
  {
    shm::Hold hold(g->lock);
    const bool known=settings_pane(p.names.identifier)!=nullptr;
    candidate=mac_container::pane_directory(p.container,executable,p.names.identifier,
        p.cred.ruid,p.cred.euid,p.ppid,p.sandboxed,p.has_cdhash,known,directory,sizeof directory);
#if defined(__OHOS__) && !defined(NDEBUG)
    if (macos_settings_io && !candidate)
      ILOG(kLoad,"macOS pane home pid=%d user=%d init=%d sandbox=%d image=%d known=%d root=%d",
           p.pid,int(p.cred.ruid==501 && p.cred.euid==501),int(p.ppid==1),int(p.sandboxed),
           int(p.has_cdhash),int(known),int(std::string_view(p.container).starts_with("/private/var/root/")));
#endif
    if (!candidate || p.container_source.ino) return;
    memcpy(original,p.container,sizeof original);
  }
  struct stat st{};
  const bool valid=container_directory(directory,&st) && st.st_ino;
#if defined(__OHOS__) && !defined(NDEBUG)
  if (macos_settings_io)
    ILOG(kLoad,"macOS pane home pid=%d matched=1 present=%d",p.pid,int(valid));
#endif
  shm::Hold hold(g->lock);
  mac_container::bind_pane_home(p,original,directory,valid ?
      mac_container::Identity{st.st_dev,st.st_ino} : mac_container::Identity{});
}
}  // namespace

void exec_image(const char* path_in, const char* const* argv_in, const char* const* envp_in) {
  exec_preferred(path_in, argv_in, envp_in, {}, inherited_text::slot.consume_forked());
}

static void exec_preferred(const char* path_in, const char* const* argv_in, const char* const* envp_in,
                           const mac_arch::Preferences& prefs,bool spawned) {
  measure_launch = false;
  measured_layout = false;
  if (loader::macos_profile() && trap::has_terminal() && envp_in)
    for (auto e = envp_in; *e; ++e)
      if (!strcmp(*e, "MINE_LAUNCH_STATS=1")) { measure_launch = true; break; }
  vm::trace_reservations(measure_launch);
  const auto start_exec = launch_us();
  sysv_shm::exec();
  reclaim::reset();
  ipc::publish_reclaim_buffer(self_pid());
  trap::net_exec();
  if (loader::macos_profile() || trap::has_terminal()) {
    int sockets=0;
    const int closed=macpipe::on_exec(trap::reserved_endpoint,&sockets);
    if (closed) ILOG(kLoad,"macOS exec endpoints guest=%d parent=%d closed=%d sockets=%d",self().pid,self().ppid,closed,sockets);
  }
  trap::reset_terminal_signals();
  // Copy everything that may live in the old image first.
  char path_buf[sizeof(g_exe_path)];
  snprintf(path_buf, sizeof path_buf, "%s", path_in);
  int argc = 0, nenv = 0;
  while (argv_in && argv_in[argc]) ++argc;
  while (envp_in && envp_in[nenv]) ++nenv;
  char** argv = static_cast<char**>(calloc(argc + 1, sizeof(char*)));
  char** envp = static_cast<char**>(calloc(nenv + 1, sizeof(char*)));
  for (int i = 0; i < argc; ++i) argv[i] = strdup(argv_in[i]);
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  if (loader::macos_profile() && !strcmp(path_buf,service_script::checker) &&
      getenv("MINE_TEST_LOCAL_SERVICES") && !prefs.explicit_request()) {
    bool trusted=false;
    {
      shm::Hold guard(g->lock);
      trusted=service_script::authorized(by_pid(self().ppid),g_exe_path);
    }
    const auto plan=service_script::prepare(trusted,path_buf,path::root(),
        self().cred.ruid,self().cred.euid,[](const char* name,bool follow,char* host) {
          return path::resolve(name,follow,host);
        },path::image_host_path(service_script::shell),
          path::image_host_path(service_script::security));
    ILOG(kLoad,"macOS service script guest=%d parent=%d verified=%d plan=%u",
         self().pid,self().ppid,int(trusted),unsigned(plan));
    if (plan==service_script::Result::Ready) {
      if (!service_script::prepend(argv,argc)) { on_exit(127 << 8); _exit(127); }
      snprintf(path_buf,sizeof path_buf,"%s",service_script::shell);
    } else if (plan==service_script::Result::Verify) {
      if (!service_script::verify(argv,argc)) { on_exit(127 << 8); _exit(127); }
      snprintf(path_buf,sizeof path_buf,"%s",service_script::security);
    }
  }
#endif
  // See compact_service_heap: the variable only goes into the guest's
  // initial stack, never into the HarmonyOS process environment.
  for (int i = 0; i < nenv; ++i) envp[i] = strdup(envp_in[i]);
#if defined(__OHOS__)
  {
    const char* service_heap = getenv("MINE_TEST_SERVICE_HEAP");
    const bool enable_service_heap = !service_heap || strcmp(service_heap, "0") != 0;
    if (loader::macos_profile() && enable_service_heap &&
        compact_service_heap(path_buf,envp_in,self().ppid,trap::has_terminal())) {
      char* option = strdup("MallocSpaceEfficient=1");
      char** extra = option ? static_cast<char**>(realloc(envp,(nenv+2)*sizeof(char*))) : nullptr;
      if (extra) {
        envp = extra;
        envp[nenv] = option;
        envp[nenv+1] = nullptr;
        ++nenv;
#ifndef NDEBUG
        ILOG(kLoad,"macOS service heap request pid=%d",self().pid);
#endif
      } else free(option);
    }
  }
#endif

  const bool same_bundle=spawned && loader::macos_profile() && self().cred.ruid==501 &&
      self().cred.euid==501 && inherited_text::related(g_exe_path,path_buf);
  snprintf(g_exe_path, 1024, "%s", path_buf);
  {
    shm::Hold hold(g->lock);
    snprintf(self().path, sizeof self().path, "%s", path_buf);
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    if (self().proxy_since) self().proxy_step.store(3, std::memory_order_relaxed);
#endif
    memset(self().image_uuid, 0, sizeof self().image_uuid);
    self().has_cdhash = false;
  }
  {
    // The host thread name shows the guest program in ps/top (15 characters).
    const char* base = strrchr(path_buf, '/');
    prctl(PR_SET_NAME, base ? base + 1 : path_buf, 0, 0, 0);
    log_program(base ? base + 1 : path_buf);
  }

  ILOG(kLoad, "exec %s: fd0 %s", path_buf, fcntl(0, F_GETFD) >= 0 ? "open" : "closed");
  gpu::reset();
  iosurface::reset();
#if defined(__OHOS__) && !defined(NDEBUG)
  // Per-exec accounting. RssAnon includes inherited pages. Do not add
  // these measurements across tasks as if they were private PSS.
  const bool profile_exec = loader::macos_profile() && getenv("MINE_TEST_EXEC_MEMORY");
  task_memory::Sample inherited{}, reset{}, entered{};
  const bool have_before = profile_exec && task_memory::read_status(getpid(),inherited);
#endif
  const auto start_vm = launch_us();
  if (spawned) {
    inherited_text::slot.prepare(same_bundle,same_bundle ? inherited_text::now() : 0,[](size_t bytes) {
      ILOG(kLoad,"macOS library pages pid=%d stage=2 sizeKiB=%u sameKiB=0",
           self().pid,unsigned(bytes>>10));
    });
  } else inherited_text::slot.reset_exec();
  loader::reset_and_map_shared_cache(loader::shared_cache_dir());
  const auto start_main = launch_us();
#if defined(__OHOS__) && !defined(NDEBUG)
  const bool have_reset = have_before && task_memory::read_status(getpid(),reset);
#endif
  commpage::install();
  loader::Image exe;
  mac_abi::Policy abi;
#if defined(__OHOS__)
  if (loader::macos_profile() && getenv("MINE_TEST_VIRTUAL_DISPLAY")) {
    abi = mac_abi::select(path_buf, envp, self().cred.ruid, self().cred.euid,
                          trap::has_terminal(), path::has_tlv_runtime(), true);
    if (abi.cxx && !path::has_cxx_runtime()) {
      char lib[path::kMax];
      for (const auto* name : {mac_cxx::arm64_name, "/Library/Mine/libmine_static_key.dylib"})
        if (path::resolve(name, true, lib) || access(lib, R_OK)) abi.cxx = false;
    }
  }
#endif
  if (int e = loader::map_executable(path_buf, &exe, abi, prefs)) {
    logf("ikernel: cannot load %s: errno %d", path_buf, e);
    on_exit(127 << 8);
    _exit(127);
  }
  {
    shm::Hold hold(g->lock);
    memcpy(self().image_uuid, exe.uuid, sizeof exe.uuid);
    memcpy(self().cdhash, exe.cdhash, sizeof exe.cdhash);
    self().names = exe.names;
    self().has_cdhash = exe.has_cdhash;
  }
  // The Sandbox policy puts a program into a sandbox as it is entered when its signature
  // names a profile, or when it is an app (those run in containers). "temporary-sandbox"
  // is the profile of daemons that have none of their own yet: it restricts nothing, and
  // such a process does not count as sandboxed (LaunchServices lets it map its database).
  static const char* const kProfileKeys[] = {"com.apple.private.sandbox.profile:embedded",
                                             "com.apple.private.sandbox.profile", "seatbelt-profiles"};
  bool profile = strstr(path_buf, "/var/containers/Bundle/Application/") != nullptr;
  char value[128];
  for (const char* key : kProfileKeys)
    if (trap::entitlement(path_buf, key, value, sizeof value) && strcmp(value, "temporary-sandbox")) profile = true;
  if (trap::entitlement(path_buf, "com.apple.private.security.container-required", value, sizeof value)) profile = true;
#if defined(__OHOS__) && !defined(NDEBUG)
  // Distinguish the incoming process state from an exec profile and
  // later SDK initialization. Do not log a container path, token or policy.
  if (loader::arm64_application() && getenv("MINE_TEST_UI_WAITS"))
    ILOG(kLoad,"macOS app init pid=%d parent=%d incoming=%d container=%d profile=%d",
         self().pid,self().ppid,int(self().sandboxed),int(self().container[0]!=0),int(profile));
#endif
  if (profile) set_sandboxed();
  pane_home(path_buf);
  const char* login = loader::macos_profile() ? login_service(path_buf, argv) : nullptr;
  const bool login_proxy = login && !strcmp(path_buf, "/usr/libexec/xpcproxy");
  if (login)
    ILOG(kLoad, "macOS login handoff pid %d host %d service=%s proxy=%d mapped CDHash %d",
         self().pid, getpid(), login, login_proxy, exe.has_cdhash);
  if (loader::macos_profile() && (strstr(path_buf, "/SetupAssistantSpringboard") ||
      strstr(path_buf, "/MacOS/loginwindow") || strstr(path_buf, "/MacOS/SecurityAgent") ||
      strstr(path_buf, "/MacOS/authd") || strstr(path_buf, "/MacOS/Finder") ||
      strstr(path_buf, "/CoreServices/UserAccountUpdater") ||
      strstr(path_buf, "/ScreenTimeUAUTool") || strstr(path_buf, "/ScreenTimeAgent") ||
      strstr(path_buf, "/UsageTrackingAgent") ||
      strstr(path_buf, "/libexec/diskimagesiod") || strstr(path_buf, "/MacOS/diskimagescontroller") ||
      strstr(path_buf, "/MacOS/Setup Assistant")))
    ILOG(kLoad, "macOS exec domain pid %d session %u program %s",
         self().pid, audit_info().session, strrchr(path_buf, '/') + 1);
  probes_enable(only_matches(path_buf));
  ThreadHost* th = current_thread();
  if (!th) th = thread_prepare();
  if (loader::macos_profile()) {
    mac_signal::exec(th->signals);
    mac_qos::reset(*th,qos_nice::main_class(self().gui_client));
    th->qos_applied=UINT32_MAX;
    mac_qos::sync_host(*th);
  }
  th->host_tid = static_cast<int32_t>(gettid());
  __atomic_store_n(&th->cancel_flags, 0u, __ATOMIC_RELEASE);
  th->thread_port = ipc::thread_port_create(th->thread_key);
  th->reply_port = 0;
  // An execve's call does not return to the old image: the thread is in no call.
  th->in_call = nullptr;
  th->call_state = 0;
  th->suspend_count = 0;
  th->stopped = 0;

  uint64_t lo, hi;
  const char* launch_path=path_buf;
  if (loader::macos_profile() && self().gui_client && self().ppid==1 &&
      self().cred.ruid==501 && self().cred.euid==501) {
    launch_path=mac_abi::launch_executable(path_buf,path::logical_guest_path(path_buf));
    if (launch_path!=path_buf) {
      // Preserve an explicit argv[0]. Only shorten an exact path copy.
      const bool same=argc && argv[0] && !strcmp(argv[0],path_buf);
      if (same) memmove(argv[0],launch_path,strlen(launch_path)+1);
#ifndef NDEBUG
      ILOG(kLoad,"macOS application firmlink pid=%d argv=%d",self().pid,int(same));
#endif
    }
  }
  uint64_t sp = loader::build_stack(exe, launch_path, argc, argv, envp, &lo, &hi, th->thread_port);
  const auto start_dyld = launch_us();
  loader::Image dyld;
  if (int e = loader::map_dylinker("/usr/lib/dyld", &dyld)) fatal("cannot load dyld: errno %d", e);

  if (measure_launch)
    ILOG(kLoad, "macOS launch pid %d exec_us setup=%llu vm=%llu image=%llu dyld=%llu",
         self().pid, (unsigned long long)(start_vm - start_exec),
         (unsigned long long)(start_main - start_vm), (unsigned long long)(start_dyld - start_main),
         (unsigned long long)(launch_us() - start_dyld));

#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
#if defined(MINE_ACCOUNT_WAITS)
  if (loader::macos_profile()) ipc::account_wait_image(path_buf);
#endif
  // On 26B131 the location service can stay single-threaded past the
  // 12 s sample lifetime, before registering an IPC watch. An expired
  // sample blocks unrelated jobs (including sysmond) on the local desktop.
  // Reuse the ordinary staggered watcher without relaxing admission.
  if ((self().gui_client && strcmp(path_buf,"/usr/libexec/xpcproxy")) ||
      (self().ppid==1 && mac_container::geo_executable==path_buf))
    ipc::watch_service_sleep();
#endif
  // posix_spawn with START_SUSPENDED: hold until task_resume/pid_resume.
  if (login)
    ILOG(kLoad, "macOS login handoff pid %d host %d service=%s proxy=%d dyld ready holds=%d",
         self().pid, getpid(), login, login_proxy, __atomic_load_n(&self().suspend_count, __ATOMIC_ACQUIRE));
  bool warned_suspend = false;
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  if (self().proxy_since) self().proxy_step.store(4, std::memory_order_relaxed);
#endif
  while (true) {
    uint32_t seq = self().suspend_seq.load();
    if (__atomic_load_n(&self().suspend_count, __ATOMIC_ACQUIRE) <= 0) break;
    if (!shm::wait(&self().suspend_seq, seq,
                   !warned_suspend && loader::macos_profile() ? 5000000000LL : -1) &&
        __atomic_load_n(&self().suspend_count, __ATOMIC_ACQUIRE) > 0) {
      warned_suspend = true;
      ILOG(kLoad, "macOS spawn waiting for resume pid %d host %d", self().pid, getpid());
    }
  }
  if (login)
    ILOG(kLoad, "macOS login handoff pid %d host %d service=%s proxy=%d ready to enter",
         self().pid, getpid(), login, login_proxy);

#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
#if defined(MINE_TECH_PREVIEW)
  if (self().gui_client && self().launch_reserve.waiting_window() &&
      !strcmp(path_buf,"/usr/libexec/xpcproxy")) {
    // launchd is already free to serve other clients. Only this child
    // sleeps, before it can execute the GUI image or spawn its helpers.
    using Trim=pressure::SessionTrim;
    const auto since=self().launch_reserve.since;
    for (;;) {
      const auto seq=self().suspend_seq.load();
      // The normal first self-report runs after this loop. Release builds
      // cannot rely on launchd reading this proxy's /proc entry. Report
      // before taking the table lock, including on waits longer than the
      // 12 s sample lifetime. A missing measurement still blocks admission.
      publish_service_memory();
      unsigned spare=0;
      uint64_t checked=0;
      if (!recent_capacity(service_clock_ns(),nullptr,&spare,&checked)) spare=0;
      uint64_t wait=0;
      {
        shm::Hold hold(g->lock);
        const auto now=service_clock_ns();
        if (now>=since && now-since<Trim::window_timeout) {
          const auto u=g->service_memory.total<Proc>(g->procs,now,nullptr,&self());
          const pressure::DesktopUsage usage{u.kib,u.measured,u.live,u.pending_kib,u.newest_ns};
          if (ipc::host_memory_normal() &&
              Trim::resume_window(usage,since,now,checked,spare,ipc::pace_new_window(now))) {
            self().launch_reserve=task_memory::LaunchReserve::begin(now,true,false,false,false,true);
            ILOG(kLoad,"macOS window resumed pid=%d KiB=%llu pendingKiB=%llu waited_ms=%llu",
                 self().pid,(unsigned long long)u.kib,(unsigned long long)u.pending_kib,
                 (unsigned long long)((now-since)/1000000));
            break;
          }
          wait=Trim::window_timeout-(now-since);
        }
      }
      if (!wait) {
        ILOG(kLoad,"macOS window expired pid=%d",self().pid);
        on_exit(75 << 8);
        _exit(75);
      }
      shm::wait(&self().suspend_seq,seq,wait<Trim::second/2 ? wait : Trim::second/2);
    }
  }
#endif
  if (self().content_worker && !strcmp(path_buf,"/usr/libexec/xpcproxy")) {
    // Only the new child waits. Normal resume and exit accounting remain
    // intact. The parent sampler releases it using post-fork measurements.
    for (;;) {
      uint32_t seq=self().suspend_seq.load();
      uint64_t remaining=0;
      {
        shm::Hold hold(g->lock);
        auto& guard=g->content_restart;
        if (guard.proxy!=self().pid) break;
        const uint64_t now=service_clock_ns();
        if (now>=guard.queued && now-guard.queued<ContentRestart::proxy_limit)
          remaining=ContentRestart::proxy_limit-(now-guard.queued);
        else guard.forget_proxy(self().pid);
      }
      if (!remaining) {
        ILOG(kLoad,"macOS WebContent proxy expired pid=%d",self().pid);
        on_exit(75 << 8);
        _exit(75);
      }
#if defined(MINE_TECH_PREVIEW)
      // The release gate requires a complete sample, including the
      // waiting proxy. Some hosts expose only the process's own status.
      publish_service_memory();
#endif
      shm::wait(&self().suspend_seq,seq,remaining);
    }
  }
#endif
#if defined(__OHOS__) && !defined(NDEBUG)
  if (have_reset && task_memory::read_status(getpid(),entered)) {
    auto anon = [](const task_memory::Sample& sample) {
      return static_cast<unsigned>((sample.anon + sample.swap) >> 10);
    };
    ILOG(kLoad,"macOS exec memory guest=%d host=%d beforeKiB=%u resetKiB=%u enteredKiB=%u tableKiB=%u",
         self().pid,getpid(),anon(inherited),anon(reset),anon(entered),unsigned(entered.tables>>10));
  }
#endif
#if defined(__OHOS__) && defined(M_FLUSH_THREAD_CACHE)
  // Only the original desktop boot thread owns the temporary native image
  // and cache builder allocations. Drop its idle allocator pages before
  // launchd creates any children. Never flush on a fork or in a guest trap.
  if (!spawned && self().pid == 1 && !self().execs.load() && loader::macos_profile() &&
      !strcmp(path_buf, "/sbin/launchd") && getenv("MINE_TEST_VIRTUAL_DISPLAY")) {
    const int result = mallopt(M_FLUSH_THREAD_CACHE, 0);
    ILOG(kLoad, "macOS bootstrap heap flush=%d", result);
  }
#endif
  ILOG(kLoad, "exec %s: dyld %#llx sp %#llx", path_buf, (unsigned long long)dyld.entry,
       (unsigned long long)sp);
  threads::GuestRegs r{};
  // A CPU-bound loop may never enter a guest trap. Sample only this
  // process, on a bounded schedule in diagnostic builds.
#if defined(__OHOS__) && !defined(NDEBUG)
  launch_main_tid = loader::macos_profile() && desktop_application &&
      getenv("MINE_TEST_LAUNCH_DEMAND") && mac_abi::installed_application(path_buf) ? getpid() : 0;
  main_wait(0);
  if (self().proxy_since) self().proxy_step.store(5, std::memory_order_relaxed);
  const bool settings_wait = macos_wait_program &&
      (!strcmp(macos_wait_program, "Settings") || !strcmp(macos_wait_program, "GeneralSettings") ||
       !strcmp(macos_wait_program, "Storage") || !strcmp(macos_wait_program, "Accessibility") ||
       !strcmp(macos_wait_program, "AboutExtension"));
  trap::observe_startup(loader::macos_profile() && getenv("MINE_TEST_UI_WAITS") &&
                        (login || settings_wait || (macos_wait_program && !strcmp(macos_wait_program, "Safari")) ||
                         !strcmp(path_buf, "/usr/bin/login") ||
                         !strcmp(path_buf, "/System/Library/PrivateFrameworks/DeviceCheckInternal.framework/devicecheckd") ||
                         !strcmp(path_buf, "/usr/libexec/mobileactivationd") ||
                         (desktop_application && mac_abi::installed_application(path_buf))));
  if (loader::macos_profile() && log_on(Log::kFrames) &&
      macos_sample_program && strcmp(macos_sample_program, "rootless-init")) {
    pthread_t sampler;
    // The native child also contains Harmony IPC workers without a
    // ThreadHost stack. Sample the exec thread directly. A process-wide
    // signal would fan out to those workers through dump_guest_threads.
    if (!create_host_thread(&sampler, nullptr, [](void* arg) -> void* {
          const auto tid = static_cast<int>(reinterpret_cast<intptr_t>(arg));
          // launchWorkspace may begin long after the first 20 s, after the
          // console user is assigned. Sample only this exec thread.
          const bool desktop = macos_sample_program && (!strcmp(macos_sample_program, "loginwindow") ||
                                                        !strcmp(macos_sample_program, "Finder") ||
                                                        !strcmp(macos_sample_program, "ScreenTimeAgent") ||
                                                        !strcmp(macos_sample_program, "UsageTrackingAgent") ||
                                                        !strcmp(macos_sample_program, "MenuBarAgent") ||
                                                        !strcmp(macos_sample_program, "System Settings") ||
                                                        !strcmp(macos_sample_program, "dasd"));
          for (int n = 0; n < (desktop ? 8 : 4); ++n) {
            timespec remaining{n < 4 ? 5 : 12, 0};
            while (nanosleep(&remaining, &remaining) != 0 && errno == EINTR) {}
            if (syscall(SYS_tgkill, getpid(), tid, kDumpSignal) < 0) break;
          }
          return nullptr;
        }, reinterpret_cast<void*>(static_cast<intptr_t>(gettid()))))
      pthread_detach(sampler);
  }
#endif
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
  if (loader::macos_profile() && getenv("MINE_TEST_SERVICE_MEMORY")) publish_service_memory();
#endif
  r.pc = dyld.entry;
  r.sp = sp;
  idroid_enter_guest_regs(&r.x[0]);
}

// Adapted from iDroid c8d62df (#1659). Destroying this task's ports wakes
// threads waiting in libdispatch. They must not resume guest code with a
// dead semaphore while their sibling finishes the process-wide exit.
static std::atomic<int> exit_owner{0};

bool ending() { return exit_owner.load(std::memory_order_acquire)!=0; }

void stay_if_ending() {
  const int owner = exit_owner.load(std::memory_order_acquire);
  if (owner == 0 || owner == gettid()) return;
  while (true) pause();  // The owner calls _exit after releasing the task.
}

void on_exit(int status) {
  if (!g) return;
  int none = 0;
  if (!exit_owner.compare_exchange_strong(none, gettid(), std::memory_order_acq_rel))
    stay_if_ending();
  bool bootstrap_failed = false;
  const auto start = launch_us();
  if (macos_sample_program && !strcmp(macos_sample_program, "rootless-init"))
    trap::report_boot_cost();
  if (self().pid == 1 || (log_on(Log::kLoad) &&
      (status || !loader::macos_profile() || log_on(Log::kMissing) || log_on(Log::kTrap))))
    logf("ikernel: pid %d (%s) exits, status %#x", self().pid, self().path, status);
  {
    CoalitionNotifications notes;
    shm::Hold h(g->lock);
    self().status = status;
    if (self().pid == 1 && boot::exhausted(self().first_fork_error, 1, self().forks, status, self().path)) {
      bootstrap_failed = true;
      for (const auto& p : g->procs)
        if (p.used && &p != &self()) { bootstrap_failed = false; break; }
    }
    mark_exited(self(), notes);  // its task slot may be reused; the entry waits for the reaper
    if (g->identity_pid == self().pid) {
      g->identity_pid = 0;
      shm::wake_all(&g->identity_epoch);
    }
  }
  if (!loader::macos_profile()) shm::wake_all(&g->events);
  if (bootstrap_failed) ipc::report_boot_failure();
  gpu::disconnect_on_exit();
  ipc::task_destroy(self().task, self().pid);
  self().task_gone = true;
  if (measure_launch)
    ILOG(kLoad, "macOS launch pid %d exit_us cleanup=%llu", self().pid,
         (unsigned long long)(launch_us() - start));
}

// Caller has successfully waited for this host child. Preserve NOTE_REAP
// and the exit status for monitors even if the guest slot is reused.
static int reap_locked(Proc& p) {
  g->recent[uint32_t(p.pid) % kMaxProcs] = {
      p.pid, p.status, p.execs.load(), p.forks};
  notify_observers_locked(p);
  notify_parent_locked(p);
  p.used = false;
  if (p.task_gone) return -1;
  p.task_gone = true;
  return p.task;
}

// A process that is killed (SIGKILL from another guest, from Android, a crash inside the
// kernel) never gets to say so. Its parent finds out here: called from time to time in
// every process that has children, it marks those that have died exited (EVFILT_PROC
// then tells the guest, which reaps them) and ends their tasks. Returns whether this
// process has children that run.
bool poll_children() {
  struct Child { int slot; pid_t host; int32_t guest; };
  // Only the process monitor needs this snapshot. Keep it off
  // every worker's TLS block and outside the process table lock.
  Child kids[kMaxProcs];
  int n = 0;
  {
    shm::Hold h(g->lock);
    for (int k = 0; k < kMaxProcs; ++k) {
      Proc& p = g->procs[k];
      if (!mine::orphans::monitor(p, self().pid)) continue;
      kids[n++] = {k, p.host_pid, p.pid};
    }
  }
  bool running = false;
  for (int i = 0; i < n; ++i) {
    siginfo_t si{};
    // WNOWAIT leaves the status available to the guest's wait4.
    if (waitid(P_PID, static_cast<id_t>(kids[i].host), &si, WEXITED | WNOHANG | WNOWAIT) != 0 || si.si_pid == 0) {
      running = true;
      continue;
    }
    shm::note_host_dead(kids[i].host);
    int task = -1;
    bool collected = false;
    {
      CoalitionNotifications notes;
      shm::Hold consume(g->child_wait[g_self]);
      shm::Hold h(g->lock);
      Proc& p = g->procs[kids[i].slot];
      if (!mine::orphans::monitor(p, self().pid) || p.pid != kids[i].guest ||
          p.host_pid != kids[i].host || si.si_pid != kids[i].host) continue;
      if (!p.exited) {
        logf("ikernel: pid %d (%s, host %d) ended without notice: %s %d", p.pid, p.path, kids[i].host,
             si.si_code == CLD_EXITED ? "exit status" : "host signal", si.si_status);
        p.status = si.si_code == CLD_EXITED ? (si.si_status & 0xff) << 8 : linux_signal_to_darwin(si.si_status) & 0x7f;
        mark_exited(p, notes);
        if (g->identity_pid == p.pid) {
          g->identity_pid = 0;
          shm::wake_all(&g->identity_epoch);
        }
      }
      const bool automatic = p.orphan.adopted || p.orphan.failed_spawn;
      if (automatic && mine::orphans::collect(p, self().pid, kids[i].guest,
                                             kids[i].host, service_clock_ns())) {
        collected = !p.orphan.failed_spawn;
        task = reap_locked(p);
      } else {
        if (automatic) running = true;
        if (!p.task_gone) { task = p.task; p.task_gone = true; }
      }
    }
    if (collected)
      ILOG(kLoad, "macOS orphan reaped pid=%d host=%d", kids[i].guest, int(kids[i].host));
    if (task >= 0) ipc::task_destroy(task, kids[i].guest);
    if (!loader::macos_profile()) shm::wake_all(&g->events);
  }
  return running;
}

static pid_t fork_guest_with_monitors() {
#if defined(__OHOS__)
  // When host PageTables approach HongMeng's fixed HKIP MMU pool ceiling
  // (level 3 = >=92% of cap), wake idle daemons to flush lazy_rx/file_ro PTEs.
  // Only pause briefly when this spawn actually triggered a fresh trim wave
  // AND host PageTables have grown materially above pre-launch baseline, so
  // devices with high HarmonyOS baseline PTEs never stall 600 ms on every fork.
  if (ipc::pte_pressure_level() >= 3) {
    const bool triggered = ipc::request_pte_trim();
    if (triggered && pressure::pte_fork_pace_needed(
            pressure::runtime_ram_kib().load(std::memory_order_relaxed),
            ipc::pte_current_kib(), ipc::pte_baseline_kib())) {
      for (unsigned wait = 0; wait < 3 && ipc::pte_pressure_level() >= 3; ++wait) {
        usleep(50000);
      }
    }
  }
#endif
  Hold actions(mac_signal::gate);
  loader::before_fork_lazy_cache();
  const auto pid=trap::fork_with_monitors([] { return path::fork_with_cwd(reclaim::fork_guest); });
  loader::after_fork_lazy_cache(pid == 0);
  if (!pid && loader::macos_profile()) mac_signal::after_fork(current_thread());
  return pid;
}

// Keep the shared-file critical section outside IOSurface and IOKit
// on both fork paths. Only fork(), never spawn, inherits attachments.
static pid_t fork_guest_image(int child=0,int slot=-1) {
  if (!sysv_shm::before_fork(child)) return -1;
  const auto run=[]() { return iokit::fork_clients(fork_guest_with_monitors); };
  const pid_t host=child ? iosurface::fork_clients(slot,run) : run();
  sysv_shm::after_fork(child,host);
  return host;
}

// The first fork already failed with EAGAIN. Pro S can still reject
// launchd's first child after 5118 ms on a fresh install. Only this
// first launch may wait for another seven seconds of transient EAGAIN.
// Ordinary spawns keep the 510 ms limit. Never retry a successful fork.
template<class TryFork, class Pause>
static pid_t retry_launch_fork(TryFork attempt, Pause pause, bool bootstrap = false) {
  int sleep_ms = 0;
  for (int i = 0; i < (bootstrap ? 26 : 8); ++i) {
    const int delay = i < 7 ? 2 << i : i < 12 ? 256 : i < 19 ? 512 : 1000;
    sleep_ms += delay;
    pause(delay);
    pid_t host = attempt();
    int error = host < 0 ? errno : 0;
    if (host != 0) ILOG(kLoad, "macOS spawn retry delay=%d ms error=%d first=%d attempt=%d sleep_ms=%d",
                        delay, error, int(bootstrap), i + 1, sleep_ms);
    if (host >= 0) return host;
    errno = error;
    if (error != EAGAIN) break;
  }
  return -1;
}

// Resolve once against the directory selected by spawn file actions.
// Pass the same guest identity to dyld and the ABI selector.
// argv[0] and a script's interpreter argument keep the original spelling.
static int resolve_program(const char* requested, char* host, char* absolute, const char*& image,
                           const char* base = nullptr) {
  const bool relative = loader::macos_profile() && requested[0] != '/';
  if (int e = path::resolve(requested, true, host, relative ? absolute : nullptr, base)) return e;
  image = relative ? absolute : requested;
  if (const char* alternate = mac_apps::alternate_program(loader::macos_profile(), requested, [&] {
        struct stat st{};
        return path::lstat(host, &st) < 0 && errno == ENOENT;
      })) {
    if (int e = path::resolve(alternate, true, host)) return e;
    image = alternate;
  }
  if (loader::macos_profile() && strlen(image) >= sizeof(g_exe_path)) return d::ENAMETOOLONG_;
  return 0;
}

// posix_spawn(pid_t* pid, const char* path, struct _posix_spawn_args_desc* adesc,
//             char** argv, char** envp)
trap::Sys posix_spawn(trap::Ctx& c, const uint64_t* a) {
  const bool mac = loader::macos_profile();
  const uint32_t owner_uid = self().cred.euid, owner_gid = self().cred.egid;
  uint64_t descriptor[12]{};
  const auto* desc = reinterpret_cast<const uint64_t*>(a[2]);
  spawn_files::Plan files_plan;
  char program[1024], base[path::kMax];
  char hpath[path::kMax];
  const char* gpath = reinterpret_cast<const char*>(a[1]);
  if (mac) {
    if (int e = spawn_files::read_program(a[1], program)) return trap::Sys::fail(e);
    gpath = program;
    if (a[2] && !spawn_files::read_guest(descriptor, a[2], sizeof descriptor))
      return trap::Sys::fail(d::EFAULT_);
    desc = descriptor;
    if (int e = files_plan.snapshot(desc[3], desc[2])) return trap::Sys::fail(e);
    if (int e = files_plan.validate(base)) return trap::Sys::fail(e);
  }
  char absolute[path::kMax];
  const char* image = nullptr;
  if (int e = resolve_program(gpath, hpath, absolute, image, mac && *base ? base : nullptr)) {
    ILOG(kLoad, "posix_spawn %s: resolve errno %d", gpath, e);
    return trap::Sys::fail(e);
  }
  if (access(hpath, X_OK) != 0) {
    const int error = errno;
    ILOG(kLoad, "posix_spawn %s: access errno %d", gpath, error);
    return trap::Sys::fail(d::err(error));
  }
  if (!loader::macos_profile() || log_on(Log::kMissing) || log_on(Log::kTrap))
    ILOG(kLoad, "posix_spawn requested: %s", gpath);

  mac_arch::Preferences prefs;
  SpawnPriority spawn_priority{};
  short flags = 0;
  int32_t spawn_pgroup = 0;
  uint64_t fa = 0, pa = 0;
  AuditSession* spawn_audit = nullptr;
  struct SpawnPortAction {
    int32_t type;
    uint32_t reserved, port, mask, behavior;
    int32_t which;
  };
  static_assert(sizeof(SpawnPortAction) == 24);
  SpawnPortAction actions[64];
  int32_t action_count = 0;
  uint32_t sigmask = 0;
  uint32_t persona[4] = {};
  SpawnCoalition groups[2]{};
  bool have_persona = false;
  bool spawn_sandbox = false;
  char spawn_container[512] = {};
  if (a[2]) {
    uint64_t attr = desc[1];
    if (!mac) fa = desc[3];
    pa = desc[5];
    // Snapshot the port actions before allocating a task. XNU PSPA_AU_SESSION
    // carries a send right in the spawning task, never a numeric session id.
    if (pa) {
      if (desc[4] < 8 || !vm::range_in_guest(pa, 8) ||
          copy_local(&action_count, reinterpret_cast<const void*>(pa + 4), 4) != 4)
        return trap::Sys::fail(d::EFAULT_);
      if (action_count < 0 || action_count > 64) return trap::Sys::fail(d::EINVAL_);
      size_t bytes = size_t(action_count) * sizeof(SpawnPortAction);
      if (bytes > desc[4] - 8) return trap::Sys::fail(d::EINVAL_);
      if (bytes && (!vm::range_in_guest(pa + 8, bytes) ||
          copy_local(actions, reinterpret_cast<const void*>(pa + 8), bytes) != static_cast<ssize_t>(bytes)))
        return trap::Sys::fail(d::EFAULT_);
      for (int i = 0; i < action_count; ++i) {
        if (!loader::macos_profile() || actions[i].type != 2) continue;
        uint64_t object = 0;
        if (ipc::kobject_of(actions[i].port, &object, true) != mig::Kobj::kAuditSession || !object) {
          ILOG(kMissing, "macOS spawn audit: invalid port action");
          return trap::Sys::fail(d::EINVAL_);
        }
        // These objects are kernel-owned for the lifetime of the boot.
        spawn_audit = reinterpret_cast<AuditSession*>(object);
      }
    }
    if (desc[6] >= 8 && desc[7]) {
      // _posix_spawn_mac_policy_extensions: {alloc, count, {policy name[128], data, length}...}.
      // Data for the "Sandbox" policy is sandbox_spawnattrs_t: container length at +0x0c and
      // null-terminated container path at +0x50 (_sandbox_spawnattrs_setcontainer).
      const uint8_t* mx = reinterpret_cast<const uint8_t*>(desc[7]);
      int32_t count;
      if (mac) {
        if (!spawn_files::read_guest(&count, desc[7] + 4, 4)) return trap::Sys::fail(d::EFAULT_);
        if (count < 0 || uint64_t(count) > (desc[6] - 8) / 144) return trap::Sys::fail(d::EINVAL_);
      } else memcpy(&count, mx + 4, 4);
      for (int32_t i = 0; i < count && 8 + (i + 1) * 144ull <= desc[6]; ++i) {
        uint8_t entry[144];
        const uint8_t* ent = entry;
        if (mac) {
          if (!spawn_files::read_guest(entry, desc[7] + 8 + i * 144ull, sizeof entry))
            return trap::Sys::fail(d::EFAULT_);
        } else ent = mx + 8 + i * 144ull;
        if (!strncmp(reinterpret_cast<const char*>(ent), "Sandbox", 128)) {
          spawn_sandbox = true;
          uint64_t sdata = 0, slen = 0;
          memcpy(&sdata, ent + 128, 8);
          memcpy(&slen, ent + 136, 8);
          if (sdata && slen > 0x50 && vm::range_in_guest(sdata, 0x51)) {
            uint32_t clen = 0;
            if (mac) {
              if (!spawn_files::read_guest(&clen, sdata + 0x0c, 4)) return trap::Sys::fail(d::EFAULT_);
            } else memcpy(&clen, reinterpret_cast<const void*>(sdata + 0x0c), 4);
            if (clen > 0 && clen < sizeof(spawn_container) && 0x50ull + clen <= slen &&
                vm::range_in_guest(sdata + 0x50, clen)) {
              if (mac) {
                if (!spawn_files::read_guest(spawn_container, sdata + 0x50, clen))
                  return trap::Sys::fail(d::EFAULT_);
              } else memcpy(spawn_container, reinterpret_cast<const void*>(sdata + 0x50), clen);
              spawn_container[clen] = 0;
            } else {
              const char* cp = reinterpret_cast<const char*>(sdata + 0x50);
              char fallback[sizeof spawn_container];
              uint64_t maxn = slen - 0x50;
              if (maxn >= sizeof(spawn_container)) maxn = sizeof(spawn_container) - 1;
              if (mac) {
                if (!spawn_files::read_guest(fallback, sdata + 0x50, maxn)) return trap::Sys::fail(d::EFAULT_);
                cp = fallback;
              }
              if (cp[0] == '/') {
                size_t n = strnlen(cp, static_cast<size_t>(maxn));
                memcpy(spawn_container, cp, n);
                spawn_container[n] = 0;
              }
            }
          }
        }
      }
    }
    if (loader::macos_profile() && desc[8]) {
      if (desc[8] != sizeof groups) return trap::Sys::fail(d::EINVAL_);
      if (!desc[9] || !vm::range_in_guest(desc[9], sizeof groups) ||
          copy_local(groups, reinterpret_cast<void*>(desc[9]), sizeof groups) != sizeof groups)
        return trap::Sys::fail(d::EFAULT_);
      if (self().pid != 1 && (groups[0].id || groups[1].id))
        return trap::Sys::fail(d::EPERM_);
    }
    if (desc[10] >= 16 && desc[11]) {
      // _posix_spawn_persona_info: id, flags, uid, gid, ...
      if (mac) {
        if (!spawn_files::read_guest(persona, desc[11], 16)) return trap::Sys::fail(d::EFAULT_);
      } else memcpy(persona, reinterpret_cast<void*>(desc[11]), 16);
      have_persona = true;
      ILOG(kLoad, "posix_spawn %s: persona id %u flags %#x uid %u gid %u", gpath, persona[0], persona[1],
           persona[2], persona[3]);
    }
    if (attr) {
      uint8_t snapshot[mac_arch::attr_size];
      size_t bytes = desc[0];
      if (bytes < 12) return trap::Sys::fail(d::EINVAL_);
      if (bytes > sizeof snapshot) bytes = sizeof snapshot;
      if (!vm::range_in_guest(attr, bytes) ||
          copy_local(snapshot, reinterpret_cast<const void*>(attr), bytes) != ssize_t(bytes))
        return trap::Sys::fail(d::EFAULT_);
      memcpy(&flags, snapshot, sizeof flags);
      memcpy(&sigmask, snapshot + 8, sizeof sigmask);
      if (loader::macos_profile()) {
        if (flags & 2) {
          if (bytes < 16) return trap::Sys::fail(d::EINVAL_);
          memcpy(&spawn_pgroup, snapshot + 12, sizeof spawn_pgroup);
        }
        prefs = mac_arch::preferences(snapshot, bytes);
        spawn_priority = SpawnPriority::read(snapshot, bytes);
#if defined(MINE_DESKTOP_PROBE)
        if (spawn_priority.flags & 0x8030) observe_memory(105);
#endif
      }
    }
  }
  // No extra open for an ordinary launch. An explicit mismatch must
  // reach the caller before SETEXEC or task allocation. The actual exec
  // repeats grading on its own descriptor, never reusing a stale offset.
  if (prefs.explicit_request()) {
    int fd = open(hpath, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return trap::Sys::fail(d::err(errno));
    struct stat st;
    uint8_t header[32];
    mac_arch::Slice slice{};
    int error = mac_arch::bad_format;
    if (!fstat(fd, &st) && st.st_size >= 32 && pread(fd, header, 32, 0) == 32)
      error = mac_arch::select_slice(fd, st.st_size, prefs, header, slice);
    close(fd);
    if (error) return trap::Sys::fail(error);
  }
  bool setexec = flags & 0x40;
  if (mac && setexec) {
    if (int error=files_plan.check_exec_targets()) return trap::Sys::fail(error);
  }
  const bool new_session = loader::macos_profile() && (flags & 0x400);
  const bool set_group_only = loader::macos_profile() && (flags & 2) && !new_session;
  const bool await_setup = !setexec && (new_session || !files_plan.empty());
  spawn_session::Completion setup_ready;
  if (new_session) {
    {
      shm::Hold h(g->lock);
      // A valid preceding SETPGROUP is superseded by SETSID. Reject a
      // conflicting request before allocating a task or replacing an image.
      const int error = spawn_session::check(g->procs, self(), setexec, flags & 2, spawn_pgroup);
      if (error) return trap::Sys::fail(error);
    }
  }
  if (await_setup && !setup_ready.prepare()) return trap::Sys::fail(d::err(errno));
  char** argv = copy_strings(a[3]);
  const char* login = loader::macos_profile() ? login_service(gpath, argv) : nullptr;
  const bool login_proxy = login && !strcmp(gpath, "/usr/libexec/xpcproxy");
  const char* added[17];
  const int nadded = guest_env(gpath, added);
  char** envp = copy_strings(a[4], added, nadded);
  // Also release copies on EAGAIN and host fork failure. exec_image never returns.
  struct SpawnCopies {
    char** args;
    char** env;
    static void release(char** strings) {
      for (char** s = strings; *s; ++s) free(*s);
      free(strings);
    }
    ~SpawnCopies() { release(args); release(env); }
  } copies{argv, envp};
#if defined(__OHOS__)
  if (!setexec && self().pid == 1 && getenv("MINE_TEST_VIRTUAL_DISPLAY")) {
    static std::atomic<bool> sampled{false};
    if (!sampled.exchange(true)) {
      if (FILE* st = fopen("/proc/self/status", "r")) {
        char line[256];
        unsigned anon = 0;
        while (fgets(line, sizeof line, st))
          if (sscanf(line, "RssAnon: %u", &anon) == 1) break;
        fclose(st);
        ILOG(kLoad, "macOS desktop cache first spawn anonymous KiB=%u", anon);
        if (anon > 196608) fatal("macOS desktop cache excessive private memory");
      }
    }
  }
#endif
  const bool app_request = !setexec && loader::macos_profile() &&
                           application_request(self().pid, gpath, argv);
  const bool foreground = app_request || (!setexec && loader::macos_profile() &&
                          foreground_service_request(self().pid, gpath, argv));
  int request_limit = setexec ? kMaxProcs :
      desktop_ui_limit(slot_limit(foreground), self().pid, gpath, argv);
  const char* pane = request_limit == kDesktopApps + 1 && argv && argv[0]
                     ? settings_pane(argv[1]) : nullptr;
  int pane_owner=0;
  const bool navigation = navigation_request(request_limit, self().pid, gpath, argv);
  const bool renderer = renderer_request(request_limit, self().pid, gpath, argv);
  const bool shell = desktop_shell_request(request_limit, self().pid, gpath, argv);
  if (!spawn_container[0] && envp) {
    // Fallback when launchd/runningboardd passes the app's Data container via
    // CFFIXED_USER_HOME or HOME without sandbox_spawnattrs_setcontainer.
    auto is_container_home = [](const char* v) {
      return strncmp(v, "/private/var/mobile/Containers/Data/", 36) == 0 ||
             strncmp(v, "/var/mobile/Containers/Data/", 28) == 0 ||
             strncmp(v, "/private/var/containers/Data/", 29) == 0;
    };
    const char* found = nullptr;
    for (char** s = envp; *s; ++s) {
      if (strncmp(*s, "CFFIXED_USER_HOME=", 18) == 0 && is_container_home(*s + 18)) {
        found = *s + 18;
        break;
      }
      if (!found && strncmp(*s, "HOME=", 5) == 0 && is_container_home(*s + 5)) found = *s + 5;
    }
    if (found) snprintf(spawn_container, sizeof spawn_container, "%s", found);
  }

  int32_t pid;
  int slot;   // the child's task
  int pslot;  // its process table slot
  bool third_web = false;
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
  static ClientRetries clients{};
  static LoginBootstrap startup{};
  static preview_login::PendingLogin pending_login{};
  static service_script::SocketRetry socket_retry{};
  uint64_t connection_stamp=0;
  task_memory::LaunchReserve overflow_hold{};
  bool initial_proxy=false;
  uint64_t proxy_start=0;
  unsigned startup_ticket=0;
  ClientRetries::Ticket client_ticket;
  ClientRetries::Primary pending_primary{};
  ContentRestart::Ticket web_ticket{};
#endif
  if (setexec) {
    if (set_group_only) {
      auto result = set_group(0, spawn_pgroup, false);
      if (result.err) return result;
    }
    pid = self().pid;
    slot = self().task;
    pslot = g_self;
    if (spawn_audit) move_session(self(), spawn_audit);
    if (have_persona) {
      shm::Hold h(g->lock);
      adopt_persona(self(), persona);
    }
    if (spawn_sandbox) self().sandboxed = true;
    if (spawn_container[0]) {
      shm::Hold h(g->lock);
      self().container_source={};
      snprintf(self().container, sizeof self().container, "%s", spawn_container);
    }
  } else {
    SpawnFailureReport report;
#if defined(__OHOS__) && defined(MINE_DESKTOP_PROBE)
    desktop_probe::AdmissionSample admission_sample;
#endif
#if defined(__OHOS__)
    // Read host state outside the shared process lock. Missing metrics
    // or loss of the host pressure channel disables extra admissions.
    const bool elastic_request = service_request(request_limit, self().pid, gpath);
    const bool image_request = desktop_image_request(request_limit, self().pid, gpath, argv);
    const bool terminal = request_limit == kDesktopBudget && trap::has_terminal();
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    static const bool local_services=getenv("MINE_TEST_LOCAL_SERVICES")!=nullptr;
#if !defined(NDEBUG) || defined(MINE_TECH_PREVIEW)
    const bool check_job=local_services && background_budget() && elastic_request &&
        request_limit==kDesktopServices && argv && argv[0] && argv[1] &&
        !strcmp(argv[1],"com.apple.systemkeychain");
    const unsigned socket_sources=check_job ? trap::service_socket_demand(connection_stamp) : 0;
    const bool socket_child=self().launch_reserve.role==service_script::Reserve::Role::socket_service &&
        request_limit==kDesktopServices && service_script::helper_image(gpath);
    const auto child_time=socket_child ? service_clock_ns() : 0;
    unsigned child_room=0;
    if (child_time && ipc::host_memory_normal()) recent_capacity(child_time,nullptr,&child_room);
#endif
    const auto pane_job = local_services && background_budget() && elastic_request &&
                          request_limit==kDesktopServices && argv && argv[0] && argv[1] ?
                          pane_dependency::job(argv[1]) : pane_dependency::Unknown;
    const auto sender=pane_job ? ipc::queued_pane_client(pane_job,service_clock_ns()) : pane_dependency::Caller{};
    const bool trial = background_budget() && elastic_request && request_limit==kDesktopServices &&
                       argv && argv[0] && trial_selected(argv[1]);
#endif
    const bool user_child=pressure::DesktopUsage::sample_child(self().pid,self().cred.euid);
    const uint64_t capacity_time = elastic_request || terminal || app_request || pane || user_child
                                      ? service_clock_ns() : 0;
    uint64_t sampled_at=0;
    bool growth=false;
    unsigned page_mib=0;
    const bool capacity = capacity_time && ipc::host_memory_normal() && recent_capacity(capacity_time,&growth,&page_mib,&sampled_at);
#endif
    shm::Hold h(g->lock);
    // Check and join under the same lock as publication. This is guest
    // bookkeeping only. A new group needs no host setpgid or handshake.
    if (set_group_only) {
      const int error = spawn_session::group_error(g->procs, self(), spawn_pgroup);
      if (error) return trap::Sys::fail(error);
    }
#if defined(__OHOS__)
    // Another task can publish its self-sample while we read host capacity.
    // Timestamp the process snapshot after serialization, never before it.
    const uint64_t sample_time = capacity_time ? service_clock_ns() : 0;
#if !defined(NDEBUG) || defined(MINE_TECH_PREVIEW)
    const bool resumed=check_job && socket_retry.active(socket_sources,connection_stamp,sample_time);
    const unsigned socket_demand=resumed ? 6u : socket_sources;
#endif
    const bool room = capacity && sample_time>=capacity_time && sample_time-capacity_time<500000000ull;
    if (!room) growth=false;
#endif
    uint64_t ids[2];
    if (int e = g->coalitions.child(self().coalition, groups, ids)) return trap::Sys::fail(e);
    if (pane) request_limit=ClientRetries::pane_limit(g->procs,ids,pane_owner);
    const int limit = request_limit;
#if defined(__OHOS__)
    // All admission branches below run under the same process lock up
    // to allocation. Don't rescan the table for every fallback or log.
    uint64_t cached_scope=0;
    bool scoped_once=false;
    const auto scope_now=[&] {
      if (!scoped_once) {
        cached_scope=retry_scope(g->procs,ids);
        scoped_once=true;
      }
      return cached_scope;
    };
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    DesktopRetries::Budget::Total cached_usage{};
    bool measured_once=false;
    const auto usage_now=[&] {
      if (!measured_once) {
        cached_usage=g->service_memory.total(g->procs,sample_time);
        static uint64_t next_gap=0;
        if (cached_usage.gap_pid>0 && sample_time>=next_gap) {
          next_gap=sample_time+10000000000ull;
          ILOG(kLoad,"macOS budget gap pid=%d host=%d code=%u missing=%u",
               cached_usage.gap_pid,cached_usage.gap_host,unsigned(cached_usage.gap),
               cached_usage.live-cached_usage.measured);
        }
        measured_once=true;
      }
      return cached_usage;
    };
#endif
    const bool content_request = elastic_request && limit == kDesktopContent && argv && argv[0] &&
                         web_content_job(argv[1]);
    const uint64_t content_owner = content_request ? scope_now() : 0;
#if defined(MINE_TECH_PREVIEW)
    bool queue_window=false;
    if ((app_request || content_request) && local_services && background_budget() &&
        reserve_memory() && service_memory_ready.load(std::memory_order_acquire)) {
      const auto u=usage_now();
      const auto spare=room && ipc::host_memory_normal() ? page_mib : 0;
      const pressure::DesktopUsage raw{u.kib,u.measured,u.live,u.pending_kib,u.newest_ns};
      const bool trim=ipc::trimming_caches();
      const bool tight=trim && ipc::launch_headroom_low(sample_time);
      bool paced=content_request ?
          (trim && pressure::SessionTrim::overlap(g->procs,content_owner,sample_time,raw,tight)) :
          (pressure::SessionTrim::reserve_window(raw,tight) ||
           (raw.measured_kib()>=(3072ull<<10) && ipc::pace_new_window(sample_time)));
      if (content_request && paced && tight) {
        const auto& focus=g->content_restart;
        const auto action=g->action_ns.load(std::memory_order_relaxed);
        const auto workers=g->service_memory.web_workers(g->procs,sample_time,content_owner);
        if (pressure::SessionTrim::navigation(focus,workers,raw,action,sample_time,spare) &&
            focus.foreground_owner(g->procs,sample_time,content_owner,1,3*ContentRestart::second)) {
          paced=false;
          ILOG(kLoad,"macOS WebContent foreground retry live=%u measured=%u KiB=%llu spareMiB=%u",
               u.live,u.measured,(unsigned long long)u.kib,spare);
        }
      }
      if (app_request && !content_request) {
        // A falling pressure signal must not let a second GUI job take
        // the first one's place between two samples.
        if (task_memory::LaunchReserve::window_busy(g->procs)) paced=true;
        else if (tight && paced && !strcmp(gpath,"/usr/libexec/xpcproxy"))
          queue_window=pressure::SessionTrim::queue_window(raw,sample_time,sampled_at,spare);
      }
      if (raw.defer_window(content_request,spare) || (paced && !queue_window)) {
        static uint64_t reported[2]{};
        auto& last=reported[content_request];
        if (!last || sample_time<last || sample_time-last>=(paced ? 9000000000ull : 15000000000ull)) {
          last=sample_time;
          ILOG(kLoad,"macOS launch deferred page=%d live=%u measured=%u KiB=%llu pendingKiB=%llu spareMiB=%u paced=%d tight=%d",
               int(content_request),u.live,u.measured,(unsigned long long)u.kib,
               (unsigned long long)u.pending_kib,spare,int(paced),int(tight));
        }
        return trap::Sys::fail(d::EAGAIN_);
      }
    }
#endif
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    bool queue_proxy=false, pace_proxy=false;
    uint64_t page_after=0;
    bool prefer_new=false, foreground_demand=false;
    uint64_t action_candidate=0;
#if defined(MINE_TRIAL_WEB_RECOVERY)
    DesktopRetries::Budget::WebWorkers workers{};
#endif
    if (content_request && local_services && background_budget() && content_owner>2) {
#if defined(MINE_TECH_PREVIEW)
      const auto& guard=g->content_restart;
      if (guard.release_after && guard.queued_pair_for(by_pid(guard.proxy),content_owner,sample_time)) {
        ILOG(kLoad,"macOS WebContent pair busy waited_ms=%llu",
             (unsigned long long)((sample_time-guard.queued)/1000000));
        return trap::Sys::fail(d::EAGAIN_);
      }
#endif
      const auto usage=usage_now();
      web_ticket=g->content_restart.observe(sample_time,content_owner,argv[1],
                                           usage.live,usage.measured,usage.kib);
#if defined(MINE_TRIAL_WEB_RECOVERY)
      workers=g->service_memory.web_workers(g->procs,sample_time,content_owner);
      const auto residual=g->content_restart.survivor_gap(web_ticket,sample_time,content_owner,
          workers.oldest,usage.live,usage.measured,usage.kib);
      const auto interval=g->content_restart.client_interval(content_owner);
      ILOG(kLoad,"macOS WebContent workers live=%u measured=%u sumKiB=%llu largestKiB=%llu residualKiB=%llu interval=%u",
           workers.live,workers.measured,(unsigned long long)workers.kib,
           (unsigned long long)workers.largest,(unsigned long long)residual,interval);
      if (residual) return trap::Sys::fail(d::EAGAIN_);
      prefer_new=g->content_restart.light_pair(web_ticket,sample_time,content_owner,workers,
                                               usage.kib,g->service_memory.unknown);
      const auto stamp=g->action_ns.load(std::memory_order_relaxed);
      const auto& restart=g->content_restart;
      if (restart.interactive(g->procs,web_ticket,sample_time,content_owner,stamp,workers,
                              usage.live,usage.measured,usage.kib,g->service_memory.unknown,room,
                              usage.shared_swap_kib,page_mib))
        action_candidate=stamp;
      uint64_t used_swap=0;
      if (!action_candidate && restart.foreground_demand(g->procs,web_ticket,sample_time,
            content_owner,stamp,workers,usage.live,usage.measured,usage.kib,
            g->service_memory.unknown,room,page_mib,usage.shared_swap_kib,&used_swap)) {
        foreground_demand=true;
        if (used_swap)
          ILOG(kLoad,"macOS WebContent swap candidate totalKiB=%llu sharedKiB=%llu usedKiB=%llu",
               (unsigned long long)usage.kib,(unsigned long long)usage.shared_swap_kib,
               (unsigned long long)used_swap);
        ILOG(kLoad,"macOS WebContent demand workers=%u reserveMiB=%u retry=%d",
             workers.live,page_mib,web_ticket.job->first!=sample_time);
      }
      if (!foreground_demand && !action_candidate)
        pace_proxy=restart.park_demand(g->procs,web_ticket,sample_time,content_owner,stamp,workers,
            usage.live,usage.measured,usage.kib,g->service_memory.unknown,room,page_mib);
      if (stamp && stamp<=sample_time && sample_time-stamp<=ContentRestart::retry_window) {
        if (workers.live==2 && workers.measured==2 && workers.kib>2*ContentRestart::margin)
          ILOG(kLoad,"macOS WebContent pair reserveMiB=%u largestKiB=%llu candidate=%d",
               page_mib,(unsigned long long)workers.largest,action_candidate!=0);
        // Start the staggered review with the first interactive request.
        // Waiting until the third page exceeds the limit can miss the
        // entire input window. Preserve the prior small-pair fallback.
        const bool pair=!action_candidate && workers.live>=2 && workers.live<=3 &&
            workers.kib<=2*ContentRestart::margin && usage.measured==usage.live &&
            usage.kib>ContentRestart::proxy_limit_kib &&
            (!g->swap_probe_ns || (sample_time>=g->swap_probe_ns &&
                                   sample_time-g->swap_probe_ns>=DesktopBudget::lifetime));
        if (room && !web_ticket.delayed && !web_ticket.loss && usage.live<=kDesktopServices+8 &&
            (pair || usage.review_due(sample_time,g->swap_probe_ns)))
          g->swap_probe_ns=sample_time;
        ILOG(kLoad,"macOS WebContent accounting totalKiB=%llu sharedSwapKiB=%llu",
             (unsigned long long)usage.kib,(unsigned long long)usage.shared_swap_kib);
        ILOG(kLoad,"macOS WebContent interactive focus=%d current=%d new=%d candidate=%d",
             restart.front_pid>1,stamp>=restart.front_since && restart.front_seen<=sample_time &&
             sample_time-restart.front_seen<=ContentRestart::second,
             web_ticket.job && web_ticket.job->first==sample_time,action_candidate!=0);
      }
#elif defined(MINE_TECH_PREVIEW)
      // A restored tab can keep retrying the same launchd job after
      // the other pages settle. Reuse the foreground owner's bounded
      // admission check without enabling swap credits or parked jobs.
      const pressure::DesktopUsage raw{usage.kib,usage.measured,usage.live,usage.pending_kib};
      if (room && web_ticket.job && raw.fits_launch(page_mib,192)) {
        const auto workers=g->service_memory.web_workers(g->procs,sample_time,content_owner);
        const auto action=g->action_ns.load(std::memory_order_relaxed);
        foreground_demand=g->content_restart.foreground_demand(g->procs,web_ticket,sample_time,
            content_owner,action,workers,usage.live,usage.measured,usage.kib+usage.pending_kib,
            g->service_memory.unknown,room,page_mib-unsigned((usage.pending_kib+1023)>>10));
        if (foreground_demand)
          ILOG(kLoad,"macOS WebContent demand workers=%u reserveMiB=%u retry=%d",
               workers.live,page_mib,web_ticket.job->first!=sample_time);
      }
#endif
    }
#endif
    if (content_request && g->content_restart.waiting(sample_time, content_owner)) {
      ILOG(kLoad,"macOS WebContent restart delayed scoped=%d",content_owner != 0);
      return trap::Sys::fail(d::EAGAIN_);
    }
    if (content_request && background_budget()) {
      const bool capacity=room && ipc::host_memory_normal();
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
      const bool local=local_services;
      if (local || getenv("MINE_TEST_SERVICE_BURST")) {
        const auto usage=usage_now();
        if (local) {
          const auto gap=g->content_restart.shortfall(sample_time,content_owner,usage.live,usage.measured,usage.kib);
#if defined(MINE_TRIAL_WEB_RECOVERY)
          if (gap && capacity && web_ticket.job && !web_ticket.loss) {
            web_ticket.recovery_ms=g->content_restart.recovery_window(g->procs,web_ticket,
                sample_time,content_owner,g->action_ns.load(std::memory_order_relaxed),workers,
                usage.live,usage.measured,usage.kib,g->service_memory.unknown,capacity,page_mib);
          }
#endif
          if (gap && !web_ticket.recovery_ms) {
            ILOG(kLoad,"macOS WebContent recovery headroom live=%u measured=%u KiB=%llu shortKiB=%llu",
                 usage.live,usage.measured,(unsigned long long)usage.kib,(unsigned long long)gap);
            return trap::Sys::fail(d::EAGAIN_);
          }
        }
        if (local && g->content_restart.recovering(sample_time,content_owner,usage.live,usage.measured,usage.kib)) {
          ILOG(kLoad,"macOS WebContent memory recovery live=%u measured=%u KiB=%llu",
               usage.live,usage.measured,(unsigned long long)usage.kib);
          return trap::Sys::fail(d::EAGAIN_);
        }
        if (local && g->content_restart.replacement_busy(g->procs,sample_time,content_owner,
                                                        usage.live,usage.measured,usage.kib)) {
          ILOG(kLoad,"macOS WebContent replacement busy live=%u measured=%u KiB=%llu",
               usage.live,usage.measured,(unsigned long long)usage.kib);
          return trap::Sys::fail(d::EAGAIN_);
        }
        if (web_ticket.delayed) {
          if (web_ticket.loss)
            ILOG(kLoad,"macOS WebContent backlog hold ageMs=%llu lossMs=%llu",
               (unsigned long long)((sample_time-web_ticket.job->first)/1000000),
               (unsigned long long)((sample_time-web_ticket.loss)/1000000));
          return trap::Sys::fail(d::EAGAIN_);
        }
        const bool pressure=usage.measured*5>=usage.live*4 && usage.kib>=((4ull<<20)+pressure::DesktopUsage::extra_ceiling_kib());
        bool pair_hold=false;
#if defined(MINE_TRIAL_WEB_RECOVERY)
        if (local && web_ticket.job)
          pair_hold=g->content_restart.pressure_pair(sample_time,content_owner,workers,
              usage.live,usage.measured,usage.kib,capacity);
#endif
        const unsigned pages=pair_hold ? 2 : local
          ? ContentRestart::local_pages(g->procs,sample_time,content_owner,usage.live)
          : ContentRestart::burst(g->procs,sample_time,content_owner);
        const bool delay=local
          ? pair_hold || ContentRestart::local_overlap(pages,usage.live,usage.measured,usage.kib)
          : g->content_restart.pending(content_owner,sample_time,argv[1],pages && usage.defer(true),
              pressure && ContentRestart::burst(g->procs,sample_time,content_owner,true));
        const bool navigation=local && delay && !strcmp(gpath,"/usr/libexec/xpcproxy") &&
            (((action_candidate || foreground_demand) && capacity) ||
             g->content_restart.navigation(g->procs,sample_time,content_owner,argv[1],
                                           usage.live,usage.measured,usage.kib,capacity,prefer_new));
        if (navigation && action_candidate) g->content_restart.used_action=action_candidate;
        ILOG(kLoad,"macOS WebContent burst live=%u scoped=%d KiB=%llu overlap=%u delay=%d measured=%u recheck=%d room=%d navigation=%d",
             usage.live,content_owner!=0,(unsigned long long)usage.kib,pages,delay && !navigation,usage.measured,
             local && pages && !ContentRestart::burst(g->procs,sample_time,content_owner),capacity,navigation);
        if (delay && !navigation) {
          queue_proxy=local && !strcmp(gpath,"/usr/libexec/xpcproxy") &&
#if defined(MINE_TRIAL_WEB_RECOVERY)
              // The original small-pool proxy cannot resume with three
              // prior workers. Larger pools require the checks below.
              pages<3 &&
#endif
              // A stable pair is not a burst. Let launchd retain the request
              // instead of committing an xpcproxy that can only exit EX_TEMPFAIL.
              g->content_restart.can_queue(ContentRestart::burst(g->procs,sample_time,content_owner,false,2),
                                           usage.live,usage.measured,usage.kib,capacity);
          if (pace_proxy && local && capacity && !strcmp(gpath,"/usr/libexec/xpcproxy"))
            queue_proxy=true;
          // A burst can be delayed and still qualify for a waiting proxy.
          // Expose the decision before slot allocation, never the XPC label.
          if (local && !pace_proxy) {
            const auto excess=[&](uint64_t limit) -> unsigned long long {
              return usage.kib>limit ? usage.kib-limit : 0;
            };
            ILOG(kLoad,"macOS WebContent overlap proxyEligible=%d navExcessKiB=%llu queueExcessKiB=%llu",
                 int(queue_proxy),excess(ContentRestart::navigation_limit_kib),excess(ContentRestart::proxy_limit_kib));
          }
          if (!queue_proxy) return trap::Sys::fail(d::EAGAIN_);
        }
      }
#endif
#if defined(MINE_TECH_PREVIEW)
      if (local && capacity && !queue_proxy && !g->content_restart.proxy && content_owner>2 &&
          !strcmp(gpath,"/usr/libexec/xpcproxy")) {
        const auto u=usage_now();
        page_after=pressure::SessionTrim::second_page_after(g->procs,content_owner,sample_time,
            {u.kib,u.measured,u.live,u.pending_kib,u.newest_ns},page_mib);
        queue_proxy=page_after!=0;
      }
#endif
      if (const int projected=g->content_restart.crowded(g->procs,sample_time,content_owner,capacity)) {
        ILOG(kLoad,"macOS WebContent restart delayed projected=%d room=%d",projected,capacity);
        return trap::Sys::fail(d::EAGAIN_);
      }
    }
#endif
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    static const bool window_reserve=getenv("MINE_TEST_WINDOW_RESERVE")!=nullptr;
#else
    constexpr bool window_reserve=false;
#endif
    int login_slot=-1;
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    if (window_reserve && local_services && elastic_request && limit==kDesktopServices &&
        argv && argv[0] && LoginBootstrap::starts(argv[1])) {
      initial_proxy=true;
      proxy_start=sample_time;
    }
    const bool display_agent=DesktopRetries::display_agent(limit,self().pid,gpath,argv,
        window_reserve && local_services && elastic_request && reserve_memory(),
        room && ipc::host_memory_normal(),usage_now) && !scope_now() &&
        ClientRetries::ordinary_slot(g->procs)>=0;
#else
    constexpr bool initial_proxy=false, display_agent=false;
#endif
    const bool provider = background_budget() && !initial_proxy &&
                          (display_agent || desktop_resource(limit,self().pid,gpath,argv));
    static preview_login::RetryWindow<BackgroundWait,ServiceRetries> login_retries;
    if (local_services && window_reserve && elastic_request &&
        pending_login.reconcile(g->procs,startup,sample_time))
      ILOG(kLoad,"macOS GUI domain pid=%d slot=%d anchored=1 delayed=1",startup.pid,startup.anchor);
    const auto login_headroom = [&] {
      if (!ipc::host_memory_normal()) return false;
      if (room) return true;
      const auto tier = pressure::runtime_tier();
      if (!tier.floor_kib || tier.floor_kib > (2048ull << 10)) return false;
      const auto u = usage_now();
      return u.live < 140 && u.kib < (2400ull << 10);
    };
    const bool updating = local_services && window_reserve && elastic_request &&
        limit == kDesktopServices && !image_request && login_headroom() &&
        preview_login::active(g->procs,startup.started,sample_time);
    static preview_login::LoginClients login_clients;
    const bool login_burst = updating && sample_time-startup.started < preview_login::burst_ns &&
        preview_login::fits(usage_now(), kTrialStart - 2);
    const bool dependency = updating && !login_burst && argv && argv[0] &&
        preview_login::retry_fits(usage_now(),g->procs,kTrialStart,true) &&
        login_clients.request(argv[1],sample_time);
    const bool login_retry = updating && !login_burst && !dependency && argv && argv[0] &&
        login_retries.request(argv[1],scope_now(),sample_time,
            preview_login::retry_fits(usage_now(),g->procs,kTrialStart-2,scope_now()!=0));
    const bool account_setup = login_burst || dependency || login_retry;
    const bool account_proxy=local_services && window_reserve && elastic_request &&
        limit==kDesktopServices && self().pid==1 && argv && argv[0] && argv[1] &&
        !strcmp(gpath,"/usr/libexec/xpcproxy");
    const unsigned account_kind=account_proxy ? system_jobs::account_job(argv[1]) : 0;
#if defined(MINE_ACCOUNT_WAITS)
    const unsigned observed=account_proxy ? system_jobs::account_probe(argv[1]) : 0;
#else
    constexpr unsigned observed=0;
#endif
    const Proc* settings=nullptr;
#if defined(MINE_TRIAL_WEB_RECOVERY) || defined(MINE_TECH_PREVIEW)
    if ((account_kind || observed || pane_job==pane_dependency::SetStoreUpdate) && window_reserve) {
      const auto& focus=g->content_restart;
      const auto* app=by_pid(focus.front_pid);
      if (system_jobs::settings_front(app,focus.front_seen,sample_time)) settings=app;
    }
#endif
    // Use the ordinary pool first. Only an active Apple ID pane can
    // share the existing UI helper pool, keeping six helper vacancies.
    int settings_slot=-1;
    const auto settings_room=[&](unsigned cost) {
      if (!settings || !room || !ipc::host_memory_normal()) return false;
      const auto u=usage_now();
      settings_slot=ClientRetries::ordinary_slot(g->procs);
      if (settings_slot<0 && u.live<180 && system_jobs::has_account_pane(*settings,g->procs)) {
        settings_slot=pressure::free_ui_slot(g->procs,kDesktopRenderer+1,kDesktopWeb,6);
        cost+=128;
      }
      return settings_slot>=0 &&
             system_jobs::settings_budget(g->procs,g->service_memory,u,sample_time,page_mib,cost);
    };
#if defined(MINE_ACCOUNT_WAITS)
    // Only fixed, original launchd labels have a diagnostic number. Never
    // emit argv, IPC payloads, identities or paths. Per-job sampling keeps
    // a noisy background job from hiding a single missed foreground retry.
    const auto observe_slot=[&](bool granted) {
      if (!observed) return;
      // Per-client helpers share their label. Count a pane's first attempt
      // even if the same job has been retrying on behalf of a background app.
      const unsigned group=system_jobs::settings_owner(g->procs,ids);
      static unsigned counts[system_jobs::probe_count+1][4][2]{};
      const auto n=++counts[observed][group][granted];
      if (!n || (n&(n-1))) return;
      const auto u=usage_now();
      const bool pane_active=settings && system_jobs::has_account_pane(*settings,g->procs);
      ILOG(kLoad,"macOS account probe job=%u slotOk=%d seen=%u focused=%d pane=%d group=%u live=%u measured=%u spareMiB=%u",
           observed,int(granted),n,int(settings!=nullptr),int(pane_active),group,u.live,u.measured,
           room && ipc::host_memory_normal() ? page_mib : 0);
    };
#endif
    bool settings_store=false;
    if (pane_job==pane_dependency::SetStoreUpdate && !account_setup && !initial_proxy &&
        window_reserve && reserve_memory() && service_memory_ready.load(std::memory_order_acquire)) {
      const auto usage=usage_now();
      settings_store=settings_room(pane_dependency::AppWindow::store_mib) &&
                     system_jobs::settings_group(*settings,g->procs,ids);
      if (!settings_store && pane_dependency::defer_store_update(g->procs,
          {usage.kib,usage.measured,usage.live,usage.pending_kib,usage.newest_ns},sample_time,growth)) {
#if defined(MINE_ACCOUNT_WAITS)
        observe_slot(false);
#endif
        static uint64_t reported=0;
        if (!reported || sample_time-reported>=10000000000ull) {
          reported=sample_time;
          ILOG(kLoad,"macOS store update deferred live=%u measured=%u KiB=%llu bound=%d",
               usage.live,usage.measured,(unsigned long long)usage.kib,int(sender.pid>1));
        }
        return trap::Sys::fail(d::EAGAIN_);
      }
    }
    const bool defer = background_budget() && !initial_proxy && !provider && !account_setup
                       && !login_dependency(window_reserve,limit,self().pid,gpath,argv);
    bool throttle=false;
    bool crowded=false;
#if defined(__OHOS__)
    throttle=defer && elastic_request && limit==kDesktopServices && !shell && !navigation &&
             (!growth || !ipc::host_memory_normal());
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    static const bool cohort=getenv("MINE_TEST_SERVICE_COHORT")!=nullptr;
    static const bool memory=getenv("MINE_TEST_SERVICE_MEMORY")!=nullptr;
    if ((cohort || memory) && defer && elastic_request && limit==kDesktopServices && !shell && !navigation) {
      const bool scoped=scope_now()!=0;
      unsigned live;
      crowded=crowded_desktop(g->procs,scoped,live);
      if (memory) {
        service_memory_ready.store(true,std::memory_order_release);
        const auto usage=usage_now();
        const bool local=local_services;
        static uint64_t first_service = 0;
        if (!first_service && local && window_reserve) first_service = sample_time;
        const auto phase_start = startup.started ? startup.started : first_service;
        const auto phase_limit = startup.started ? 45000000000ull : 120000000000ull;
        static preview_login::BootstrapCredit boot_credit{};
        const bool first_login = local && window_reserve && phase_start && sample_time >= phase_start &&
            sample_time - phase_start < phase_limit && ipc::host_memory_normal() &&
            usage.kib < ((startup.started ? 3200ull : 2700ull) << 10) &&
            boot_credit.allow(g->procs,usage.live,kTrialEnd-kBackgroundReserve,startup.started!=0,scoped);
        const bool pte_crowded = pressure::pte_crowded_admission(
            pressure::runtime_ram_kib().load(std::memory_order_relaxed),
            ipc::pte_current_kib(), ipc::pte_baseline_kib(),
            usage.live, first_login);
        if (ipc::pte_pressure_level() >= 3) (void)ipc::request_pte_trim();
        crowded=crowded || pte_crowded || (!first_login && usage.defer(scoped,window_reserve,local));
        if (crowded && local && window_reserve && !image_request && argv && argv[0])
          login_slot=startup.claim(g->procs,usage,sample_time,login_headroom(),
                                   spawn_audit,argv[1],startup_ticket);
        static unsigned reports=0;
        if (crowded && !(reports++ % 64))
          ILOG(kLoad,"macOS background cohort memory live=%u measured=%u KiB=%llu scoped=%d reserveMiB=%u",
               usage.live,usage.measured,(unsigned long long)usage.kib,scoped,usage.reserve_mib(scoped,window_reserve,local));
      }
      static unsigned skipped=0;
      if (crowded && !(skipped++ % 64))
        ILOG(kLoad,"macOS background cohort live=%u scoped=%d deferred=%u",live,scoped,skipped);
    }
#endif
#endif
    pslot = crowded ? login_slot : free_process_slot(g->procs, limit, app_request, navigation, renderer, shell,
                              reserve_memory(), defer, background_budget(), throttle);
#if defined(__OHOS__) && defined(MINE_DESKTOP_PROBE)
    const int initial_slot = pslot;
#endif
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    if (updating && argv && argv[0] && argv[1] && !strncmp(argv[1],"com.apple.",10)) {
      static unsigned reports=0;
      if (dependency) ILOG(kLoad,"macOS login dependency slot=%d live=%u",pslot,cached_usage.live);
      if (reports++ < 80 || login_retry) {
#ifndef NDEBUG
        ILOG(kLoad,"macOS login phase job=%.96s slot=%d live=%u KiB=%llu retry=%d", argv[1],pslot,
             cached_usage.live,(unsigned long long)cached_usage.kib,int(login_retry));
#else
        if (login_retry) ILOG(kLoad,"macOS login retry slot=%d live=%u",pslot,cached_usage.live);
#endif
      }
    }
    if (defer && elastic_request && limit==kDesktopServices && pslot<0 && argv && argv[0]) {
      pslot=driver_loan(g->procs,argv[1],room && ipc::host_memory_normal());
      if (pslot>=0) ILOG(kLoad,"macOS audio discovery slot=%d",pslot);
    }
    if (throttle && !crowded && pslot<0 && room && ipc::host_memory_normal() && argv && argv[0]) {
      static BackgroundWait pending;
      const auto scope=scope_now();
      if (pending.retried(argv[1],scope,sample_time)) {
        pslot=free_process_slot(g->procs,limit,app_request,navigation,renderer,shell,
                                true,true,true,false);
        if (pslot>=0) ILOG(kLoad,"macOS background retry slot=%d",pslot);
      }
    }
    if (throttle && pslot<0) {
      static unsigned denied=0;
      if (!(denied++ % 128))
        ILOG(kLoad,"macOS background deferred requests=%u foregroundRoom=%d",denied,room);
    }
#endif
#if defined(__OHOS__)
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    if (trial && pslot<0) {
      pslot=trial_loan(g->procs,room && ipc::host_memory_normal());
      ILOG(kLoad,"macOS service trial slot=%d room=%d",pslot,room);
    }
#endif
    static LaunchDemand demand{};
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    if (pane && pane_owner && local_services && window_reserve && background_budget() &&
        reserve_memory() && service_memory_ready.load(std::memory_order_acquire)) {
      static system_jobs::SettingsDiscovery discovery{};
      const auto usage=usage_now();
      const pressure::DesktopUsage raw{usage.kib,usage.measured,usage.live,usage.pending_kib,usage.newest_ns};
      const bool preserve=pressure::SessionTrim::pace_discovery(raw,sample_time,ipc::trimming_caches());
      if (discovery.defer(system_jobs::settings_panes,pane,g->procs,demand,clients,pane_owner,
                          sample_time,usage,preserve)) {
        ILOG(kLoad,"macOS pane discovery deferred job=%s owner=%d live=%u measured=%u KiB=%llu",
             pane,pane_owner,usage.live,usage.measured,(unsigned long long)usage.kib);
        return trap::Sys::fail(d::EAGAIN_);
      }
    }
    unsigned loaded_window_mib=0;
    static pane_dependency::FilePreview files{};
    uint16_t local_agent_mib=0;
    if (settings_store || (pslot<0 && system_jobs::account_room(account_kind,settings,g->procs,settings_room))) {
      if (pslot<0) pslot=settings_slot;
      if (pslot>=0) local_agent_mib=settings_store ? pane_dependency::AppWindow::store_mib : 96;
      if (pslot>=0) {
        const auto u=usage_now();
        ILOG(kLoad,"macOS settings grant kind=%u helper=%d expired=%u",
             account_kind,int(pslot>kDesktopRenderer),u.live-u.measured);
      }
    }
#if !defined(NDEBUG) || defined(MINE_TECH_PREVIEW)
    if (pslot<0 && socket_child && child_time && ipc::host_memory_normal()) {
      const auto now=service_clock_ns();
      const auto u=g->service_memory.total(g->procs,now);
      if (now>=child_time && now-child_time<500000000ull)
        pslot=service_script::child_slot(self(),g->procs,kTrialStart,u,now,child_room,kDesktopRenderer+1,kDesktopWeb);
      if (pslot>=0) local_agent_mib=service_script::child_mib;
      ILOG(kLoad,"macOS socket child spawn parent=%d slot=%d slotOk=%d live=%u measured=%u spareMiB=%u",
           self().pid,pslot,int(pslot>=0),u.live,u.measured,child_room);
    }
    if (pslot<0 && defer && local_services && window_reserve && elastic_request &&
        limit==kDesktopServices && reserve_memory() && !trial && argv && argv[0] && argv[1] &&
        pane_dependency::ContainerLaunch::job==argv[1] &&
        service_memory_ready.load(std::memory_order_acquire)) {
      static pane_dependency::ContainerLaunch migration{};
      const auto usage=usage_now();
      const unsigned spare=room && ipc::host_memory_normal() ? page_mib : 0;
      pslot=migration.claim(g->procs,demand,g->service_memory,
          {usage.kib,usage.measured,usage.live,usage.pending_kib},sample_time,spare,
          ClientRetries::ordinary_slot(g->procs),kTrialEnd-1);
      if (pslot>=0) local_agent_mib=pane_dependency::ContainerLaunch::mib;
      static unsigned reports{};
      if (pslot>=0 || ++reports<=4)
        ILOG(kLoad,"macOS container migration slot=%d live=%u measured=%u spareMiB=%u KiB=%llu pendingKiB=%llu",
             pslot,usage.live,usage.measured,spare,(unsigned long long)usage.kib,(unsigned long long)usage.pending_kib);
    }
    if (pslot<0 && check_job && defer && window_reserve && reserve_memory() &&
        !navigation && !shell && !image_request && !trial &&
        service_memory_ready.load(std::memory_order_acquire)) {
      const auto usage=usage_now();
      const auto spare=room && ipc::host_memory_normal() ? page_mib : 0;
      const auto vacancies=pane_dependency::Categories::vacancies(g->procs,kTrialStart);
      const bool launching=socket_sources==6 && usage.live>174 &&
          service_script::launching_client(g->procs,demand,connection_stamp,sample_time);
      if ((socket_demand&3) && service_script::fits(
              {usage.kib,usage.measured,usage.live,usage.pending_kib},spare,vacancies,launching,resumed)) {
        pslot=ClientRetries::ordinary_slot(g->procs);
        if (pslot>=0) local_agent_mib=service_script::launch_mib;
      } else if (resumed) {
        pslot=service_script::retry_slot(g->procs,{usage.kib,usage.measured,usage.live,usage.pending_kib},
            spare,vacancies,resumed,kDesktopRenderer+1,kDesktopWeb);
        if (pslot>=0) local_agent_mib=service_script::launch_mib;
      }
      if (pslot<0) socket_retry.denied(socket_sources,connection_stamp,sample_time);
      ILOG(kLoad,"macOS socket dependency sources=%u slot=%d slotOk=%d live=%u measured=%u KiB=%llu spareMiB=%u pendingKiB=%llu vacancies=%u resumed=%u",
           socket_sources,pslot,int(pslot>=0),usage.live,usage.measured,(unsigned long long)usage.kib,spare,
           (unsigned long long)usage.pending_kib,vacancies,unsigned(resumed));
    }
#endif
    if (pslot<0 && (defer || (provider && pane_job==pane_dependency::DeviceCheck && sender.pid>1)) && elastic_request && limit==kDesktopServices && !image_request &&
        local_services && window_reserve && reserve_memory() && !navigation && !shell &&
        service_memory_ready.load(std::memory_order_acquire) && argv && argv[0]) {
      static pane_dependency::Window panes{};
      // Only adjust one queued GUI dependency. Never give the discount to
      // desktop agents, background work, category bursts or sibling jobs.
      const auto foreground_usage=[&](const auto& raw,int ordinary) {
        auto view=raw;
#if defined(MINE_WEB_RESIDENT_REVIEW)
        if (sender.pid>1 && ordinary>=0) {
          const bool swap=raw.probe_swap();
          const auto& probe=swap ? g->swap_probe_ns : g->resident_probe_ns;
          const auto prior=probe;
          const auto saving=raw.dependency_overlap(sample_time,sender.bound_ns,
              room && ipc::host_memory_normal(),g->swap_probe_ns,g->resident_probe_ns);
          if (saving || prior!=probe)
            ILOG(kLoad,"macOS dependency review sender=%d job=%u totalKiB=%llu swap=%d sharing=%u sharedKiB=%llu savingKiB=%llu",
                 sender.pid,unsigned(pane_job),(unsigned long long)raw.kib,int(swap),swap ? raw.sharing : raw.resident_sharing,
                 (unsigned long long)(swap ? raw.shared_swap_kib : raw.shared_anon_kib),(unsigned long long)saving);
          view.kib-=saving;
        }
#endif
        return view;
      };
      using Categories=pane_dependency::Categories;
      const unsigned which=panes.provider>1 && argv[1] ? Categories::index(argv[1]) : Categories::count;
      if (argv[1] && pane_dependency::FilePreview::preview==argv[1]) {
        const auto usage=usage_now();
        const int ordinary=ClientRetries::ordinary_slot(g->procs);
        {
          shm::Hold audit_hold(g->audit_lock);
          pslot=files.claim(g->procs,ids,spawn_audit,sample_time,ordinary,
                            room && ipc::host_memory_normal(),usage);
        }
        ILOG(kLoad,"macOS file preview panel=%d slot=%d ordinary=%d live=%u measured=%u KiB=%llu",
             files.pid,pslot,ordinary,usage.live,usage.measured,(unsigned long long)usage.kib);
      } else if (which<Categories::count) {
        const auto usage=usage_now();
        {
          shm::Hold audit_hold(g->audit_lock);
          pslot=panes.category(which,g->procs,clients,by_pid(clients.pane_owner),by_pid(panes.provider),
              spawn_audit,ids[1],sample_time,g->next_pid,room && ipc::host_memory_normal(),
              g->service_memory,usage,kTrialStart,usage.pending_kib ? 0 : page_mib);
        }
        static unsigned traces=0;
        if (++traces<=28 || pslot>=0)
          ILOG(kLoad,"macOS category manager=%d index=%u slot=%d live=%u measured=%u KiB=%llu",
               panes.provider,which,pslot,usage.live,usage.measured,(unsigned long long)usage.kib);
      } else if (pane_dependency::route_to_app(pane_job,sender.pid,clients.pane.pid)) {
        static pane_dependency::AppWindow apps{};
        const int ordinary=ClientRetries::ordinary_slot(g->procs);
        const auto usage=usage_now();
        pane_dependency::Interaction input{};
#if defined(MINE_TRIAL_WEB_RECOVERY) || defined(MINE_TECH_PREVIEW)
        const auto& focus=g->content_restart;
        input={focus.front_pid,focus.front_since,focus.front_seen,g->action_ns.load(std::memory_order_relaxed),page_mib,
               focus.previous_front,focus.previous_since,focus.previous_seen};
#endif
        // Reserve the full provider cost. No shared-page credit for interactive agents.
        bool paired=false;
        const auto local=pane_dependency::AppWindow::claim_mib(pane_job);
        const auto app_usage=(local || pane_job==pane_dependency::DeviceCheck || pane_dependency::Interaction::cost(pane_job) || pane_dependency::process_service(pane_job)) ? usage : foreground_usage(usage,ordinary);
        {
          shm::Hold audit_hold(g->audit_lock);
          pslot=apps.claim(sender,g->procs,demand,sample_time,ordinary,room && ipc::host_memory_normal(),app_usage,spawn_audit,pane_job,ids,input,g->next_pid,usage.pending_kib,kTrialStart);
          if (pslot>=0) local_agent_mib=local ? local : apps.retry_mib(pane_job);
          if (pslot<0 && apps.retry_mib(pane_job)) {
            pslot=apps.client_retry(pane_job,sender,g->procs,demand,sample_time,ordinary,room && ipc::host_memory_normal(),
                {usage.kib,usage.measured,usage.live,usage.pending_kib},spawn_audit,input,
                kDesktopRenderer+1,kDesktopWeb,ids,g->next_pid,&paired,&g->service_memory,&loaded_window_mib);
            if (pslot>=0) local_agent_mib=apps.retry_mib(pane_job);
          }
          static pane_dependency::DesktopWindow desktop{};
          if (pslot<0 && usage.live<kTrialEnd-kBackgroundReserve)
            pslot=desktop.claim(sender,g->procs,sample_time,ordinary,
                                room && ipc::host_memory_normal(),usage,spawn_audit,pane_job,page_mib,usage.pending_kib);
        }
        static unsigned misses[pane_dependency::Count]{};
        const unsigned n=pslot<0 ? ++misses[pane_job] : 0;
        if ((pane_job==pane_dependency::AuthenticationAgent || pane_job==pane_dependency::SafariPlatform) && !(n & (n-1)))
          ILOG(kLoad,"macOS family budget slotOk=%d focused=%d uiRoom=%d KiB=%llu pendingKiB=%llu paired=%d",
               int(pslot>=0),int(input.front==sender.pid),
               int(ordinary>=0 || apps.ui_slot(g->procs,kDesktopRenderer+1,kDesktopWeb)>=0),
               (unsigned long long)usage.kib,(unsigned long long)usage.pending_kib,int(paired));
        if (pane_job==pane_dependency::DeviceCheck && !(n & (n-1))) {
          ILOG(kLoad,"macOS provider loan slotOk=%d focused=%d uiRoom=%d budget=%d",
               int(pslot>=0),int(input.front==sender.pid),
               int(ordinary>=0 || apps.ui_slot(g->procs,kDesktopRenderer+1,kDesktopWeb)>=0),
               int(pressure::DesktopUsage{usage.kib,usage.measured,usage.live,usage.pending_kib}.fits_launch(page_mib,apps.retry_mib(pane_job)+128)));
        }
        if (!(n & (n-1)))
          ILOG(kLoad,"macOS app dependency job=%u sender=%d slot=%d ordinary=%d room=%d audit=%d live=%u measured=%u KiB=%llu boundMs=%llu spareMiB=%u pendingKiB=%llu front=%d",
               unsigned(pane_job),sender.pid,pslot,ordinary,int(room),int(spawn_audit!=nullptr),usage.live,usage.measured,
               (unsigned long long)usage.kib,(unsigned long long)(sender.bound_ns && sample_time>=sender.bound_ns ? (sample_time-sender.bound_ns)/1000000 : 0),
               input.spare_mib,(unsigned long long)usage.pending_kib,input.front);
      } else if ((pane_job==pane_dependency::AuthenticationAgent && !sender.pid) ||
                 pane_job==pane_dependency::NamedData) {
        static pane_dependency::UserAgentRetry auth{}, named{};
        auto& agent=pane_job==pane_dependency::NamedData ? named : auth;
        const int ordinary=ClientRetries::ordinary_slot(g->procs);
        const auto usage=usage_now();
        {
          shm::Hold audit_hold(g->audit_lock);
          pslot=agent.claim(pane_job,g->procs,spawn_audit,sample_time,ordinary,kTrialStart,
                            room && ipc::host_memory_normal(),usage,page_mib,usage.pending_kib,kDesktopRenderer+1,kDesktopWeb);
          if (pslot>=0) local_agent_mib=agent.charge(pane_job);
        }
        static unsigned retries{};
        const unsigned n=++retries;
        if (pslot>=0 || !(n & (n-1)))
          ILOG(kLoad,"macOS app dependency job=%u sender=%d slot=%d ordinary=%d desktop=%d live=%u measured=%u KiB=%llu spareMiB=%u pendingKiB=%llu",
               unsigned(pane_job),sender.pid,pslot,ordinary,agent.desktop,usage.live,usage.measured,(unsigned long long)usage.kib,page_mib,(unsigned long long)usage.pending_kib);
      } else if (pane_job && !pane_dependency::app_service(pane_job) && (sender.pid || getenv("MINE_TEST_UI_WAITS"))) {
        const int ordinary=ClientRetries::ordinary_slot(g->procs);
        const auto usage=usage_now();
        const bool queued=pane_job==pane_dependency::Manager && panes.waiting.pid==sender.pid;
        const auto pane_usage=pane_job<=pane_dependency::Manager && !queued ? foreground_usage(usage,ordinary) : usage;
        {
          shm::Hold audit_hold(g->audit_lock);
          pslot=panes.claim(sender,g->procs,clients,by_pid(clients.pane_owner),sample_time,
                             ordinary,room && ipc::host_memory_normal(),pane_usage,pane_job,
                             g->next_pid,by_pid(sender.pid),page_mib,usage.pending_kib,kTrialStart);
          static pane_dependency::DiskWindow disk{};
          if (pslot<0 && pane_job==pane_dependency::StorageKit)
            pslot=disk.claim(sender,g->procs,by_pid(sender.pid),sample_time,ordinary,
                             room && ipc::host_memory_normal(),usage,page_mib,usage.pending_kib);
        }
        ILOG(kLoad,"macOS pane dependency job=%u sender=%d pane=%d owner=%d slot=%d ordinary=%d room=%d live=%u measured=%u KiB=%llu resumed=%d free=%u spareMiB=%u pendingKiB=%llu target=%d",
             unsigned(pane_job),sender.pid,clients.pane.pid,clients.pane_owner,pslot,ordinary,int(room),usage.live,
             usage.measured,(unsigned long long)usage.kib,int(pslot>=0 && pane_job==pane_dependency::Manager && panes.recovered),
             Categories::vacancies(g->procs,kTrialStart),page_mib,(unsigned long long)usage.pending_kib,
             pslot>=0 && pane_job==pane_dependency::Manager ? int(panes.categories.target) : -1);
      }
      if (const auto* edge=provider_dependency::find(self().pid,gpath,argv[1])) {
        static provider_dependency::Window window{};
        if (const int owner=demand.current(g->procs,sample_time)) {
          const auto usage=usage_now();
          const int ordinary=ClientRetries::ordinary_slot(g->procs);
          pslot=window.claim(*edge,g->procs,by_pid(owner),ordinary,room && ipc::host_memory_normal(),usage);
          ILOG(kLoad,"macOS provider dependency owner=%d job=%s slot=%d ordinary=%d live=%u measured=%u KiB=%llu",
               owner,edge->job,pslot,ordinary,usage.live,usage.measured,(unsigned long long)usage.kib);
        }
      }
    }
    static const bool paired = getenv("MINE_TEST_LAUNCH_DEMAND") != nullptr;
#else
    constexpr bool paired = false;
#endif
    report.application = app_request;
    report.capacity = room && ipc::host_memory_normal();
    if (pane) {
      report.pane=pane;
      report.pane_owner=pane_owner;
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
      if (pslot<0 && pane_owner && background_budget() && reserve_memory() &&
          service_memory_ready.load(std::memory_order_acquire))
        pslot=clients.pane_slot(g->procs,ids,pane,usage_now(),
                                sample_time,report.capacity,&client_ticket);
#endif
    }
    if (pslot < 0 && app_request)
      pslot = application_extra_slot(g->procs, limit, app_request, report.capacity);
    if (pslot < 0 && terminal)
      pslot = terminal_extra_slot(g->procs, limit, terminal, room && ipc::host_memory_normal());
    if (pslot < 0 && elastic_request) {
      const bool borrow = room && ipc::host_memory_normal();
      pslot = address_helper_slot(g->procs, limit, self().pid, gpath, argv, borrow);
      if (pslot < 0) pslot = dock_extra_slot(g->procs, limit, self().pid, gpath, argv, borrow);
      if (pslot < 0) pslot = file_panel_slot(g->procs, limit, self().pid, gpath, argv, borrow);
    }
    static DesktopAdmission admission{};
    if (pslot < 0 && elastic_request && reserve_memory() && limit==kDesktopServices) {
      const auto session=admission.login_key(g->procs,spawn_audit);
      const auto scope=scope_now();
      pslot=admission.claim(g->procs,sample_time,report.capacity,
                            argv && argv[0] ? argv[1] : nullptr,scope,session,throttle);
      if (pslot>=0)
        ILOG(kLoad,"macOS service reserve memory slot=%d shell=%d audit=%d scoped=%d",
             pslot,session!=0,spawn_audit!=nullptr,scope!=0);
    }
    if (pslot < 0 && elastic_request) {
      static ServiceReserve reserve{};
      const bool observe = paired && limit == kDesktopServices && !image_request;
      const char* label = argv && argv[0] ? argv[1] : nullptr;
      const auto scope = observe || login_support(label) || reserve.prioritizing(limit,image_request,sample_time)
                         ? scope_now() : 0;
      uint64_t wait = 0;
      const int32_t active = observe ? demand.current(g->procs,sample_time,&wait) : 0;
      const bool requested = observe && demand.retry(label,scope,active,sample_time,wait);
      pslot = reserve.claim(g->procs, limit, sample_time, room && ipc::host_memory_normal(),
                            image_request, label, scope, paired, requested);
      third_web = pslot >= 0 && reserve.burst == ServiceReserve::Burst::Third;
      if (pslot<0 && limit==kDesktopContent && reserve_memory()) {
        pslot=ContentRetries::audio_slot(g->procs,limit,label,room && ipc::host_memory_normal());
        if (pslot>=0) ILOG(kLoad,"macOS audio helper retry seat=%d renderer=%d",
                           pslot,g->procs[kDesktopRenderer].pid);
      }
      if (pslot<0 && limit==kDesktopContent && reserve_memory() && web_content_job(label)) {
        static ContentRetries content{};
        const auto owner=scope_now();
        pslot=content.claim(g->procs,sample_time,room && ipc::host_memory_normal(),label,owner);
        if (pslot>=0)
          ILOG(kLoad,"macOS service reserve memory slot=%d content retry scoped=%d",pslot,owner!=0);
      }
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
      if (pslot<0 && background_budget() && limit==kDesktopServices) {
        static PageDependencies dependencies{};
        pslot=dependencies.retry(g->procs,label,sample_time,room && ipc::host_memory_normal());
        if (pslot>=0) ILOG(kLoad,"macOS page dependency slot=%d renderer=%d kind=%d",
                           pslot,g->procs[kDesktopRenderer].pid,int(login_support(label)));
        if (pslot<0 && !image_request && !navigation && !shell &&
            service_memory_ready.load(std::memory_order_acquire)) {
          ClientRetries::Pending* candidate=nullptr;
          auto* fresh=label && *label && strnlen(label,128)<128 ?
              demand.startup(g->procs,ids,sample_time) : nullptr;
          const auto session=admission.login_key(g->procs,spawn_audit);
          const int normal=fresh ? demand.startup_slot(g->procs,sample_time,admission.start,
                                                       clients.last) : -1;
          const int loan=fresh && normal<0 && reserve_memory() && room ?
              clients.alternate_slot(g->procs,ids,session,*fresh,sample_time,admission.start,demand) : normal;
          const bool available=loan>=0;
          if (fresh && getenv("MINE_TEST_UI_WAITS")) {
            const auto* login=g->procs+LoginRetries::firstSlot;
            const auto age=sample_time>=admission.start?(sample_time-admission.start)/1000000:0;
            static unsigned notes=0;
            if (++notes<=160) ILOG(kLoad,
                "macOS service check owner=%d occupant=%d login=%d,%d,%d,%d age=%llu loan=%d room=%d",
                fresh->pid,g->procs[ClientRetries::slot].pid,login[0].pid,login[1].pid,login[2].pid,
                login[3].pid,(unsigned long long)age,loan,int(room));
          }
          if (fresh && available) {
            const auto usage=usage_now();
            pslot=clients.claim(usage,sample_time,room && ipc::host_memory_normal(),
                                nullptr,&client_ticket,fresh)>=0 ? loan : -1;
            if (pslot>=0) {
              pending_primary=clients.prepare(g->procs,ids,fresh->pid,pslot,g->next_pid,session,label);
              if (normal<0) {
                clients.borrowed=pslot;
                clients.borrower=g->next_pid;
              }
            }
            if (pslot>=0 || getenv("MINE_TEST_UI_WAITS"))
              ILOG(kLoad,"macOS startup loan owner=%d slot=%d measured=%u live=%u KiB=%llu",
                   fresh->pid,pslot,usage.measured,usage.live,(unsigned long long)usage.kib);
          }

          if (pslot<0 && !fresh && session && reserve_memory()) {
            static StartupDependency dependency{};
            StartupDependency::Check check{};
            pslot=dependency.claim(g->procs,clients,ids,label,session,sample_time,admission.start,
                                  demand,g->service_memory,room && ipc::host_memory_normal(),
                                  g->next_pid,client_ticket,check);
            static unsigned notes=0;
            if (check.owner && (pslot>=0 || notes<24)) {
              ++notes;
              ILOG(kLoad,"macOS startup dependency owner=%d slot=%d next=%d room=%d live=%u measured=%u KiB=%llu creditKiB=%llu",
                   check.owner,pslot,g->next_pid,int(room),check.live,check.measured,
                   (unsigned long long)check.kib,(unsigned long long)check.credit);
            }
          }
          ClientRetries::Observation observed{};
          const int32_t owner=pslot<0 ? clients.retry(g->procs,ids,label,sample_time,&candidate,&observed) : 0;
          if ((observed.repeated || observed.fresh) && !owner && reserve_memory() &&
              room && ipc::host_memory_normal() && session) {
            const auto usage=usage_now();
            ClientRetries::PaneBudget checked{};
            pslot=clients.first_dependency(g->procs,observed,ids,label,sample_time,admission.start,
                                           demand,usage,ipc::host_memory_normal(),g->next_pid,client_ticket,session,
                                           &g->service_memory,&checked);
            const bool resumed=pslot>=0 && observed.repeated;
            static unsigned reports=0;
            if (checked.ordinary!=-2 && reports<24) {
              ++reports;
              ILOG(kLoad,"macOS pane budget owner=%d resource=%llu ordinary=%d measured=%u live=%u KiB=%llu creditKiB=%llu admitted=%d sibling=%d retry=%d",
                   observed.owner,(unsigned long long)observed.group,checked.ordinary,usage.measured,
                   usage.live,(unsigned long long)usage.kib,(unsigned long long)checked.credit,int(pslot>=0),
                   int(checked.sibling),int(observed.repeated!=nullptr));
            }
            if (pslot<0 && observed.repeated)
              pslot=clients.recover(g->procs,observed,ids,sample_time,admission.start,demand,
                                    usage,ipc::host_memory_normal(),g->next_pid,client_ticket,session);
            if (pslot>=0)
              ILOG(kLoad,"macOS %s loan owner=%d resource=%llu child=%d slot=%d KiB=%llu",
                   resumed ? "resumed pane" : observed.repeated ? "scoped" : "pane",observed.owner,
                   (unsigned long long)observed.group,g->next_pid,pslot,(unsigned long long)usage.kib);
          }
          if (observed.owner) {
            // Bounded debug evidence. No service names, paths or request contents.
            static unsigned notes=0;
            if (notes<48) {
              ++notes;
              ILOG(kLoad,"macOS scoped retry owner=%d resource=%llu shared=%llu repeat=%d free=%d eligible=%d",
                   observed.owner,(unsigned long long)observed.group,(unsigned long long)ids[1],
                   int(observed.repeated!=nullptr),int(!g->procs[ClientRetries::slot].used),int(owner!=0 || pslot>=0));
            }
          }
          if (!owner && !fresh && !observed.owner && pslot<0 && session && reserve_memory()) {
            static DesktopRetries desktop{};
            if (const auto* source=desktop.owner(g->procs,ids,admission,session)) {
              pslot=desktop.claim(g->procs,*source,label,session,sample_time,admission.start,
                                  demand,g->service_memory,room && ipc::host_memory_normal(),
                                  g->next_pid,client_ticket);
              static unsigned reports=0;
              static unsigned providers=0;
              auto& samples=source->desktop_provider ? providers : reports;
              if (pslot>=0 || samples<12) {
                ++samples;
                const auto usage=usage_now();
                ILOG(kLoad,"macOS desktop retry owner=%d slot=%d next=%d room=%d live=%u measured=%u KiB=%llu provider=%d",
                     source->pid,pslot,g->next_pid,int(room),usage.live,usage.measured,
                     (unsigned long long)usage.kib,int(source->desktop_provider));
              }
            }
          }
          if (owner) {
            const auto usage=usage_now();
            pslot=clients.claim(usage,sample_time,room && ipc::host_memory_normal(),candidate,&client_ticket);
            if (pslot>=0)
              pending_primary=clients.prepare(g->procs,ids,owner,pslot,g->next_pid,session,label);
            static uint64_t reported=0;
            if (pslot>=0 || !reported || sample_time-reported>=30000000000ull) {
              reported=sample_time;
              ILOG(kLoad,"macOS client retry owner=%d slot=%d measured=%u live=%u KiB=%llu",
                   owner,pslot,usage.measured,usage.live,(unsigned long long)usage.kib);
            }
          }
        }
      }
#endif
      if (pslot < 0)
        pslot = command_decoder_slot(g->procs, limit, self().pid, gpath, argv, ids,
                                     room && ipc::host_memory_normal());
    }
#endif
    if (pslot<0 && updating && reserve_memory() && ipc::host_memory_normal() &&
        argv && argv[0] && argv[1] && preview_login::handoff_job(argv[1])) {
      static_assert(kTrialEnd+kDesktopHeadroom/2+2 <= LoginRetries::firstSlot);
      pslot=preview_login::aqua_slot(g->procs,startup,usage_now(),spawn_audit,sample_time,
                                    kTrialEnd,kDesktopHeadroom/2+2);
      ILOG(kLoad,"macOS login handoff slot=%d live=%u audit=%d",pslot,cached_usage.live,spawn_audit!=nullptr);
    }
    if (pslot<0 && provider && local_services && window_reserve && elastic_request &&
        limit==kDesktopServices && !image_request && login_headroom() && reserve_memory() &&
        ipc::host_memory_normal() && !getenv("MINE_TEST_SERVICE_TRIAL") &&
        argv && argv[0] && argv[1] && preview_login::rendering_job(argv[1])) {
      pslot=preview_login::aqua_slot(g->procs,startup,usage_now(),spawn_audit,sample_time,
                                    kTrialStart,kTrialEnd-kTrialStart,true);
      if (pslot>=0) ILOG(kLoad,"macOS login rendering slot=%d live=%u",pslot,cached_usage.live);
    }
    if (pslot<0 && local_services && window_reserve && limit==kDesktopServices &&
        ipc::host_memory_normal() &&
        preview_login::desktop_request(self().cred.euid,self().path,gpath,argv)) {
      pslot=free_process_slot(g->procs,limit,false,false,false,true,true,false,true);
      ILOG(kLoad,"macOS desktop bootstrap slot=%d",pslot);
    }
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
    static preview_login::DesktopRetry desktop_retry{};
    bool desktop_grant=false;
    // Only genuine PID 1 xpcproxy retries that missed all normal paths.
    // Do not promote scoped, socket, panel or account jobs by timing.
    if (pslot<0 && account_proxy && crowded && reserve_memory() && !image_request &&
        !account_kind && !check_job && !pane_job && !scope_now() &&
        desktop_retry.retry(argv[1],sample_time,g->action_ns.load(std::memory_order_relaxed)) &&
        room && ipc::host_memory_normal() && !ipc::trimming_caches() &&
        !ipc::launch_headroom_low(sample_time) && !ipc::pace_new_window(sample_time) &&
        desktop_retry.fits(g->procs,usage_now(),kTrialEnd,sample_time,sampled_at,page_mib)) {
      pslot=ClientRetries::ordinary_slot(g->procs);
      if (pslot>=0) {
        desktop_grant=true;
        local_agent_mib=preview_login::DesktopRetry::cost_mib;
      }
    }
#endif
    if (pslot<0 && pressure::DesktopUsage::extra_slots() && room && ipc::host_memory_normal() &&
        !queue_proxy && !socket_child) {
      // Socket jobs have their own single-child and demand checks. Never
      // bypass those or release a parked WebContent proxy as a side effect.
      const bool web=elastic_request && (limit==kDesktopWeb || limit==kDesktopContent);
      const bool bound=pane_job!=pane_dependency::Unknown && sender.pid>1;
      const bool direct=user_child && self().pid>1 && self().cred.euid==501;
      if (app_request || web || terminal || direct || bound || (pane && pane_owner>1)) {
        const auto now=service_clock_ns();
        const auto u=usage_now();
        const pressure::DesktopUsage usage{u.kib,u.measured,u.live,u.pending_kib};
        const bool proxy=self().pid==1 && !strcmp(gpath,"/usr/libexec/xpcproxy");
        using Reserve=task_memory::LaunchReserve;
        auto hold=Reserve::begin(now,app_request,web,pane!=nullptr,false,proxy);
        if (!hold.mib && bound) {
          const auto cost=pane_dependency::AppWindow::retry_mib(pane_job);
          hold=Reserve::agent(now,cost ? cost : 96,proxy);
        }
        if (!hold.mib)
          hold=self().launch_reserve.overflow_worker(now,self().execs.load(),self().gui_client,terminal,false);
        pslot=usage.overflow_slot(g->procs,kDesktopBudget+kExtraServices+kExtraWeb,
                                  sampled_at,now,page_mib,hold.mib);
        if (pslot>=0) overflow_hold=hold;
      }
    }
    // A slot is only a scheduling decision. Correlate it with the
    // separate exec events. Never export arbitrary labels or arguments.
#if defined(MINE_ACCOUNT_WAITS)
    observe_slot(pslot>=0);
#endif
    if (account_kind) {
      static unsigned misses[system_jobs::last_account_job+1]{};
      const auto n=pslot<0 ? ++misses[account_kind] : 0;
      if (!(n & (n-1)))
        ILOG(kLoad,"macOS account gate kind=%u slotOk=%d focused=%d live=%u",
             account_kind,int(pslot>=0),int(settings!=nullptr),usage_now().live);
    }
    if (local_services && elastic_request && argv && argv[0] && argv[1]) {
      const unsigned kind = !strcmp(argv[1],"com.apple.uikitsystemapp") ? 1 :
                            pane_job==pane_dependency::MediaAccounts ? 2 :
                            pane_job==pane_dependency::Timers ? 3 :
                            pane_job==pane_dependency::Calendar ? 4 :
                            pane_job==pane_dependency::Reminders ? 5 :
                            pane_job==pane_dependency::CommunicationTrust ? 6 :
                            pane_job==pane_dependency::AuthenticationAgent ? 7 :
                            pane_job==pane_dependency::SafariPlatform ? 8 :
                            pane_job==pane_dependency::SetStoreUpdate ? 9 :
                            pane_job==pane_dependency::DeviceCheck ? 10 :
                            pane_job==pane_dependency::ContentLinks ? 11 :
                            pane_job==pane_dependency::AdPrivacy ? 12 :
                            pane_job==pane_dependency::GeoUser ? 13 :
                            pane_job==pane_dependency::NamedData ? 14 : 0;
      if (kind) {
        static unsigned denials[15]{};
        static int32_t last_sender[15]{};
        const bool newly_bound=sender.pid>1 && sender.pid!=last_sender[kind];
        last_sender[kind]=sender.pid;
        const unsigned n=denials[kind]+=(pslot<0);
        if (pslot>=0 || newly_bound || !(n & (n-1))) {
          const auto usage=usage_now();
          const auto spare=room && ipc::host_memory_normal() ? page_mib : 0;
          ILOG(kLoad,"macOS UI service kind=%u slotOk=%d denied=%u bound=%d live=%u measured=%u spareMiB=%u",
               kind,int(pslot>=0),n,int(sender.pid>1),usage.live,usage.measured,spare);
          if (pane_dependency::retry_local(pane_job) && sender.bound_ns && sample_time>=sender.bound_ns) {
            const auto age=(sample_time-sender.bound_ns)/1000000;
            if (age<=3600000)
              ILOG(kLoad,"macOS queued agent kind=%u work=%d ageMs=%u slotOk=%d KiB=%llu pendingKiB=%llu loadedMiB=%u",
                   kind,int(sender.work.identity!=0),unsigned(age),int(pslot>=0),
                   (unsigned long long)usage.kib,(unsigned long long)usage.pending_kib,loaded_window_mib);
          }
        }
      }
    }
#if defined(__OHOS__) && defined(MINE_DESKTOP_PROBE)
    auto record_admission = [&](bool task_failed) {
      using Kind = desktop_probe::Request;
      const auto type = pane ? Kind::Pane : app_request ? Kind::App :
          (shell || terminal) ? Kind::Terminal :
          (navigation || renderer || limit == kDesktopWeb || limit == kDesktopContent ||
           limit == kDesktopSupport) ? Kind::Web : Kind::Service;
      const unsigned headroom = !capacity_time ? 0 : !capacity ? 1 : !room ? 2 : 3;
      admission_sample.record(g->procs, limit, type, initial_slot, pslot, task_failed,
                              crowded, throttle, headroom);
    };
#endif
    if (pslot < 0) {
#if defined(__OHOS__) && defined(MINE_DESKTOP_PROBE)
      record_admission(false);
#endif
      static preview_login::LoginStall login_stall;
      if (updating && self().pid==1 && login_stall.observe(g->procs,startup.started,sample_time))
        login_stall.sent = ipc::report_login_stall();
      report.capture(*g, self().pid, limit, SpawnFailure::Slots);
      return trap::Sys::fail(d::EAGAIN_);
    }
    pid = g->next_pid++;
    slot = ipc::task_create_for_spawn(pid, self().task);
#if defined(__OHOS__) && defined(MINE_DESKTOP_PROBE)
    record_admission(slot < 0);
#endif
    if (slot < 0) {
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
      startup.rollback(startup_ticket);
      client_ticket.finish(false);
#endif
      report.capture(*g, self().pid, limit, SpawnFailure::Task);
      return trap::Sys::fail(d::EAGAIN_);
    }
#if defined(__OHOS__)
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    // The task has a unique PID now. If host fork fails, the unused
    // entry or its next occupant cannot validate the failed generation.
    if (pane && pane_owner) clients.note_pane(pid,pslot,pane_owner,sample_time);
    if (local_services && window_reserve && elastic_request && limit==kDesktopServices &&
        argv && argv[0] && argv[1] && pane_dependency::FilePreview::panel==argv[1])
      files={pid,pslot,sample_time};
#endif
    if (app_request && (paired || background_budget())) {
      demand.begin(pid,sample_time,pslot);
      if (getenv("MINE_TEST_UI_WAITS"))
        ILOG(kLoad,"macOS scheduled app pid=%d slot=%d group=%d",pid,pslot,int(ids[0]>2 || ids[1]>2));
    }
    if (shell && reserve_memory()) {
      admission.shellPid=pid;
      admission.shellSlot=pslot;
    }
#endif
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    // Only the explicitly scheduled root can sponsor a retry. A request
    // within an existing group, a fork or a later occupant cannot.
    const bool provider_root = local_services && window_reserve && !app_request && !shell &&
                               !content_request && elastic_request && limit==kDesktopServices &&
                               provider && ids[0]>2 && ids[1]>2 && !scope_now();
#endif
    Proc& p = g->procs[pslot];
    memset(static_cast<void*>(&p), 0, sizeof p);
    p.used = true;
    p.pid = pid;
    p.ppid = self().pid;
    p.orphan.spawn_pending = loader::macos_profile();
    p.pgid = set_group_only ? (spawn_pgroup ? spawn_pgroup : pid) : self().pgid;
    p.cow_parent={DesktopBudget::key(self()),unsigned(g_self)};
    p.sid = self().sid;
    p.tty_inode = self().tty_inode;
    p.tty_dev = self().tty_dev;
    p.tty_fg = self().tty_fg;
    p.cred = self().cred;
    p.deny_attach = self().deny_attach;
    {
      shm::Hold guard(g->audit_lock);
      move_session_locked(p, spawn_audit ? spawn_audit : self().audit.load());
    }
    p.quarantine = self().quarantine;
    if (self().pid != 1)
      p.responsible_pid = self().responsible_pid ? self().responsible_pid : self().pid;
    p.qos_latency = self().qos_latency;
    p.qos_throughput = self().qos_throughput;
    p.persona = self().persona;
    memcpy(p.coalition, ids, sizeof ids);
#if defined(__OHOS__)
    p.content_worker = content_request;
    p.gui_client = app_request;
    p.desktop_shell = shell;
    p.content_owner = content_owner;
    p.content_birth = content_request ? sample_time : 0;
#if (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    p.desktop_provider = provider_root;
    p.store_update = pane_job==pane_dependency::SetStoreUpdate;
#if defined(MINE_TECH_PREVIEW)
    if (desktop_grant) {
      desktop_retry.slot=pslot;
      desktop_retry.pid=pid;
      desktop_retry.last_grant=sample_time;
      ILOG(kLoad,"macOS desktop prelaunch retry slot=%d live=%u measured=%u",
           pslot,cached_usage.live,cached_usage.measured);
    }
    if (queue_window) {
      p.launch_reserve=task_memory::LaunchReserve::queued_window(sample_time);
      ILOG(kLoad,"macOS window queued pid=%d KiB=%llu pendingKiB=%llu",pid,
           (unsigned long long)cached_usage.kib,(unsigned long long)cached_usage.pending_kib);
    } else
#endif
    if (overflow_hold.mib) p.launch_reserve=overflow_hold;
    else if (local_services && window_reserve) {
      const bool proxy=self().pid==1 && !strcmp(gpath,"/usr/libexec/xpcproxy");
      if (queue_proxy) p.launch_reserve=task_memory::LaunchReserve::parked();
      else if (proxy && check_job && (socket_demand&3))
        p.launch_reserve=service_script::socket_service(sample_time);
      else if (socket_child && local_agent_mib)
        p.launch_reserve=task_memory::LaunchReserve::agent(child_time,local_agent_mib,false);
      else if (local_agent_mib)
        p.launch_reserve=task_memory::LaunchReserve::agent(sample_time,local_agent_mib,proxy);
      else if (app_request || content_request || pane)
        p.launch_reserve=task_memory::LaunchReserve::begin(sample_time,app_request,content_request,
            pane!=nullptr,false,proxy);
      else if (self().pid!=1)
        // Direct posix_spawn does not request elastic capacity. Its
        // sample_time can be zero. Start the hold at allocation as in fork.
        p.launch_reserve=self().launch_reserve.worker(service_clock_ns(),self().execs.load(),
            self().gui_client,terminal,false);
    }
    g->content_restart.reserve(web_ticket,pid);
    if (queue_proxy) {
      g->content_restart.park(sample_time,pid,pace_proxy,page_after);
      p.content_birth=0;  // not yet a page for the browser's trim watermark
      ILOG(kLoad,"macOS WebContent proxy queued pid=%d slot=%d",pid,pslot);
    }
#endif
#endif
    p.sandboxed = self().sandboxed || spawn_sandbox;
    if (spawn_container[0]) snprintf(p.container, sizeof p.container, "%s", spawn_container);
    else mac_container::location(self(),p.container,sizeof p.container,p.container_source,!have_persona);
    if (have_persona) adopt_persona(p, persona);
    p.task = slot;
    p.login_handoff = login != nullptr;
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    p.proxy_since = self().pid == 1 && !strcmp(gpath, "/usr/libexec/xpcproxy") &&
                    loader::macos_profile() && !p.content_worker ? service_clock_ns() : 0;
    p.proxy_step.store(p.proxy_since ? 1 : 0, std::memory_order_relaxed);
    p.proxy_reported = 0;
    if (p.proxy_since && argv && argv[0])
      window_handoff.arm(argv[1],pslot,pid,p.proxy_since);
#endif
    p.suspend_count = (flags & 0x80) ? 1 : 0;  // POSIX_SPAWN_START_SUSPENDED
    if (spawn_priority.flags) p.memory.spawn(spawn_priority, p.activity, service_clock_ns());
    snprintf(p.path, sizeof p.path, "%s", gpath);
  }

  // Port actions: special ports for the child (TASK_BOOTSTRAP_PORT, ...).
  if (pa) {
    for (int i = 0; i < action_count; ++i) {
      const int type = actions[i].type, which = actions[i].which;
      const uint32_t port = actions[i].port;
      if (type == 2 && spawn_audit) {
        if (strstr(gpath, "SetupAssistantSpringboard") || login)
          ILOG(kLoad, "macOS spawn audit: pid %d setexec %d inherited via port", pid, setexec);
        continue;
      }
      ILOG(kLoad, "posix_spawn %s: port action type %d port %#x which %d", gpath, type, port, which);
      if (type == 0) ipc::special_port_set(slot, which, port);          // PSPA_SPECIAL
      else if (type == 4) ipc::registered_set(slot, which, port);       // PSPA_REGISTERED_PORTS
      else ILOG(kMissing, "posix_spawn port action type %d", type);
    }
  }

  if (login)
    ILOG(kLoad, "macOS login handoff pid %d service=%s proxy=%d caller=%d task=%d setexec=%d suspended=%d",
         pid, login, login_proxy, self().pid, slot, setexec, !!(flags & 0x80));
  if (!setexec) measure_fork_layout();
  const auto before_fork = launch_us();
  pid_t host = setexec ? 0 : fork_guest_image();
#if defined(__OHOS__)
  // A short burst of process creation can fail even before the first boot
  // task. Retry only a failed host fork, never a started or exec'd child.
  if (host < 0 && errno == EAGAIN && self().pid == 1 && loader::macos_profile()) {
    bool bootstrap;
    {
      shm::Hold h(g->lock);
      bootstrap = self().forks == 0;
    }
    host = retry_launch_fork([] { return fork_guest_image(); }, [](int delay) {
      timespec wait{delay / 1000, (delay % 1000) * 1000000L};
      while (nanosleep(&wait, &wait) < 0 && errno == EINTR) {}
    }, bootstrap);
  }
#endif
  if (host < 0) {
    const int error = errno;
    SpawnFailureReport report;
    {
      CoalitionNotifications notes;
      shm::Hold h(g->lock);
      mark_exited(g->procs[pslot], notes);
      g->procs[pslot].used = false;
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
      startup.rollback(startup_ticket);
      client_ticket.finish(false);
      g->content_restart.finish(web_ticket,pid,false);
#endif
      report.application = app_request;
      report.pane=pane;
      report.pane_owner=pane_owner;
      report.capture(*g, self().pid, request_limit, SpawnFailure::Fork, error);
      if (self().pid == 1 && !self().forks && loader::macos_profile())
        self().first_fork_error = error;
    }
    ipc::task_destroy(slot, pid);
    return trap::Sys::fail(d::err(error));
  }
  if (host > 0) {
    {
      shm::Hold h(g->lock);
      child_started_locked(g->procs[pslot], host, await_setup);
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
      if (overflow_hold.mib) ILOG(kLoad,"macOS overflow pid=%d slot=%d fork=0",pid,pslot);
      if (connection_stamp) socket_retry.started(connection_stamp);
      if (initial_proxy) {
        startup.begin(g->procs,pslot,pid,proxy_start);
        if (!startup.started && pending_login.slot < 0)
          pending_login = {pslot,pid,host,proxy_start};
        ILOG(kLoad,"macOS GUI domain pid=%d slot=%d anchored=%d",pid,pslot,startup.pid==pid);
      }
      if (startup_ticket) ILOG(kLoad,"macOS registration dependency pid=%d slot=%d role=%u",pid,pslot,startup_ticket);
      if (pending_primary.owner && clients.publish(g->procs,pending_primary))
        ILOG(kLoad,"macOS primary owner=%d child=%d slot=%d shared=%llu",
             pending_primary.owner,pid,pslot,(unsigned long long)pending_primary.shared);
      g->content_restart.finish(web_ticket,pid,true);
      if (web_ticket.recovery_ms)
        ILOG(kLoad,"macOS WebContent recovery fork lossMs=%u",web_ticket.recovery_ms);
      if (web_ticket.loss)
        ILOG(kLoad,"macOS WebContent backlog release pid=%d",pid);
      client_ticket.finish(true);
#endif
    }
    if (await_setup) {
      // Wait outside all process and PTY locks. Do not expose the child
      // pid to the caller until the file actions and session are complete.
      const int error = setup_ready.await(host);
      {
        shm::Hold h(g->lock);
        auto& child = g->procs[pslot];
        if (child.used && child.pid == pid && child.host_pid == host) {
          child.orphan.failed_spawn = error != 0;
          child.orphan.spawn_pending = false;
          wake_child_waiters(g_self);
        }
      }
      if (error) {
        if (!kevent::watch_failed_spawn()) poll_children();
        shm::wake_all(&g->sequences[g_self]);
        return trap::Sys::fail(error);
      }
    }
    if (login)
      ILOG(kLoad, "macOS login handoff pid %d host %d service=%s spawned", pid, host, login);
    if (a[0] && mac) {
      // The child is live. An invalid return address cannot undo the launch.
      if (vm::range_in_guest(a[0], sizeof pid))
        (void)copy_local(reinterpret_cast<void*>(a[0]), &pid, sizeof pid);
    } else if (a[0]) memcpy(reinterpret_cast<void*>(a[0]), &pid, 4);
    if (shell)
      ILOG(kLoad, "macOS desktop shell pid %d slot %d", pid, pslot);
    if (pane)
      ILOG(kLoad,"macOS pane %s owner=%d pid=%d slot=%d limit=%d loan=%d",
           pane,pane_owner,pid,pslot,request_limit,pslot==ClientRetries::slot);
    if (request_limit == kDesktopServices && pslot == kDockExtra)
      ILOG(kLoad, "macOS Dock extra pid=%d slot=%d", pid, pslot);
    if (request_limit == kDesktopServices && pslot == kFilePanel)
      ILOG(kLoad, "macOS file panel pid=%d slot=%d", pid, pslot);
    if (request_limit == kDesktopServices && pslot == kDesktopRenderer + 1)
      ILOG(kLoad, "macOS address helper pid=%d slot=%d", pid, pslot);
    if (request_limit == kDesktopWeb && command_position(pslot))
      ILOG(kLoad, "macOS terminal decoder pid=%d slot=%d", pid, pslot);
    if (request_limit == kDesktopBudget && command_position(pslot))
      ILOG(kLoad, "macOS terminal reserve pid=%d slot=%d mode=spawn", pid, pslot);
    if (!app_request && request_limit < kDesktopBudget && pslot >= kDesktopBudget)
      ILOG(kLoad, "macOS service reserve pid=%d slot=%d limit=%d third_web=%d", pid, pslot, request_limit, third_web);
    if (app_request)
      ILOG(kLoad, "macOS desktop application pid %d slot %d", pid, pslot);
    if (request_limit > kDesktopServices && request_limit != kDesktopApps &&
        request_limit < kDesktopBudget && pslot >= kDesktopServices)
      ILOG(kLoad, "macOS desktop UI service pid %d slot %d limit %d", pid, pslot, request_limit);
    ILOG(kTrap, "  posix_spawn %s -> pid %d (host %d, task %d)", gpath, pid, host, slot);
    return trap::Sys::ok();
  }

  // Child (or exec in place).
  if (!setexec) {
    exit_owner.store(0, std::memory_order_relaxed);
    shm::reset_after_fork();
    if (loader::macos_profile()) discard_inherited_thread_stacks();
    inherited_text::slot.after_fork();
    const auto after_fork = launch_us();
    if (app_request) desktop_application = true;
    g_self = pslot;
    {
      shm::Hold h(g->lock);
      bind_host_pid(g->procs[pslot], getpid());
    }
    ipc::become_task(slot);
#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
    if (self().proxy_since) self().proxy_step.store(2, std::memory_order_relaxed);
#endif
    threads::reset_after_fork();
    kevent::reset_after_fork();
    gpu::reset_after_fork();
    iosurface::reset_after_fork();
    iokit::reset_after_fork();
    trap::reset_sync_after_image(true);
    macpipe::on_fork(trap::reserved_endpoint);
    if (measure_launch)
      ILOG(kLoad, "macOS launch pid %d spawn_us host=%llu reset=%llu", pid,
           (unsigned long long)(after_fork - before_fork), (unsigned long long)(launch_us() - after_fork));
  } else {
    stay_if_ending();
    threads::kill_others();
    path::adopt_exec_cwd();
    trap::reset_sync_after_image(false);
    kevent::reset_after_exec();
    gpu::reset_after_fork();
    iosurface::reset_after_fork();
    iokit::reset_after_fork();
  }
  // File actions.
  bool keep[1025] = {};
  int setup_error = 0;
  if (mac) {
    setup_error = files_plan.apply(keep, owner_uid, owner_gid, setexec);
    files_plan.clear();  // exec_preferred does not unwind C++ locals
  } else if (fa) {
    int count;
    memcpy(&count, reinterpret_cast<uint8_t*>(fa) + 4, 4);
    for (int i = 0; i < count && i < 256; ++i) {
      const uint8_t* act = reinterpret_cast<const uint8_t*>(fa) + 8 + i * 1040;
      int type, fd;
      memcpy(&type, act, 4);
      memcpy(&fd, act + 4, 4);
      if (loader::cache_descriptor(fd)) continue;
      if (type == 2) {
        int nfd;
        memcpy(&nfd, act + 8, 4);
        if (loader::cache_descriptor(nfd)) continue;
        if (nfd >= 0 && nfd < 1024) keep[nfd] = true;
      }
      else if (fd >= 0 && fd < 1024 && type != 1) keep[fd] = true;
      switch (type) {
        case 0: {  // OPEN
          int oflag;
          uint16_t mode;
          memcpy(&oflag, act + 8, 4);
          memcpy(&mode, act + 12, 2);
          char hp[path::kMax];
          if (path::resolve(reinterpret_cast<const char*>(act + 14), !(oflag & d::O_NOFOLLOW_), hp) == 0) {
            int nfd = open(hp, d::open_flags_to_linux(oflag), mode);
            if (nfd >= 0 && nfd != fd) {
              trap::net_duplicate_fd(nfd, fd, -1);
              trap::net_close_fd(nfd);
            }
          }
          break;
        }
        case 1: trap::net_close_fd(fd); break;  // CLOSE
        case 2: {  // DUP2, or explicit inheritance of the same descriptor.
          int nfd;
          memcpy(&nfd, act + 8, 4);
          if (fd == nfd) macpipe::inherit(fd);
          else trap::net_duplicate_fd(fd, nfd, -1);
          break;
        }
        case 3: macpipe::inherit(fd); break;                            // INHERIT
        case 5: path::chdir(reinterpret_cast<const char*>(act + 8)); break;  // CHDIR
        default: ILOG(kMissing, "posix_spawn file action %d", type); break;
      }
    }
  }
  if (!setup_error && (flags & 0x4000)) {  // CLOEXEC_DEFAULT
    for (int fd = 0; fd < 1024; ++fd)
      if (!keep[fd] && fd != kLogFd && !system_jobs::is_backing_fd(fd) && !setup_disk::reserved(fd) &&
          (!mac || (fcntl(fd, F_GETFD) >= 0 && !trap::reserved_endpoint(fd))))
        trap::net_close_fd(fd);
  }
  if (new_session && !setup_error) setup_error = trap::create_session().err;
  else if (!mac && (flags & 0x400)) ::setsid();
  const bool accepted = !await_setup || setup_ready.publish(setup_error);
  if (!accepted || setup_error) {
    // SETEXEC has already retired the previous image's other threads.
    on_exit(127 << 8);
    _exit(127);
  }
  if (login)
    ILOG(kLoad, "macOS login handoff pid %d host %d service=%s proxy=%d file actions complete",
         pid, getpid(), login, login_proxy);
  if (setexec) note_exec(spawn_priority);
  if (mac && (flags & 8)) // POSIX_SPAWN_SETSIGMASK
    if (auto* caller=current_thread()) caller->signals.mask=sigmask & mac_signal::allowed;
  exec_preferred(image, argv, envp, prefs, !setexec);
}

// fork(): the child is a copy of this process (the host's fork) with only the calling
// thread, as a new task with an empty port space that inherits the special ports.
// Returns the child's pid and 0 to the parent, and (anything, 1) to the child.
trap::Sys fork() {
  unsigned* mask=nullptr;
#if defined(__OHOS__) && !defined(NDEBUG)
  unsigned inherited=0;
  if (getenv("MINE_TEST_PORT_LIFECYCLE")) mask=&inherited;
#endif
  measure_fork_layout();
  const auto start = launch_us();
  int32_t pid;
  int slot, pslot = -1;
  // TIOCSCTTY obtains the process lock while holding the PTY locks.
  // Resolve the PTY owner before taking the process lock here.
  const int limit = slot_limit();
#if defined(__OHOS__)
  const bool terminal = limit == kDesktopBudget && trap::has_terminal();
  const bool reserve_worker=!terminal && background_budget() && reserve_memory() &&
                            getenv("MINE_TEST_LOCAL_SERVICES") && getenv("MINE_TEST_WINDOW_RESERVE");
  const bool user_child=pressure::DesktopUsage::sample_child(self().pid,self().cred.euid);
  const auto capacity_time=(terminal || user_child) ? service_clock_ns() : 0;
  uint64_t sampled_at=0;
  unsigned page_mib=0;
  const bool capacity=capacity_time && ipc::host_memory_normal() &&
                      recent_capacity(capacity_time,nullptr,&page_mib,&sampled_at);
  const bool room=terminal && capacity;
  task_memory::LaunchReserve overflow_hold{};
#endif
  {
    SpawnFailureReport report;
    shm::Hold h(g->lock);
    pslot = free_process_slot(g->procs, limit, false, false, false, false, reserve_memory());
#if defined(__OHOS__)
    if (pslot < 0 && terminal)
      pslot = terminal_extra_slot(g->procs, limit, terminal, room && ipc::host_memory_normal());
    if (pslot<0 && pressure::DesktopUsage::extra_slots() && capacity && ipc::host_memory_normal() &&
        (terminal || (user_child && self().pid>1 && self().cred.euid==501))) {
      const auto now=service_clock_ns();
      const auto u=g->service_memory.total(g->procs,now);
      const pressure::DesktopUsage usage{u.kib,u.measured,u.live,u.pending_kib};
      const auto hold=self().launch_reserve.overflow_worker(now,self().execs.load(),self().gui_client,terminal,true);
      pslot=usage.overflow_slot(g->procs,kDesktopBudget+kExtraServices+kExtraWeb,
                                sampled_at,now,page_mib,hold.mib);
      if (pslot>=0) overflow_hold=hold;
    }
#endif
    if (pslot < 0) {
      report.capture(*g, self().pid, limit, SpawnFailure::Slots);
      return trap::Sys::fail(d::EAGAIN_);
    }
    pid = g->next_pid++;
    slot = ipc::task_create_for_spawn(pid, self().task, mask);
    if (slot < 0) {
      report.capture(*g, self().pid, limit, SpawnFailure::Task);
      return trap::Sys::fail(d::EAGAIN_);
    }
    Proc& p = g->procs[pslot];
    memset(static_cast<void*>(&p), 0, sizeof p);
    p.used = true;
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
    if (overflow_hold.mib) p.launch_reserve=overflow_hold;
    else if (reserve_worker) p.launch_reserve=self().launch_reserve.worker(
        service_clock_ns(),self().execs.load(),self().gui_client,terminal,true);
#endif
    p.pid = pid;
    p.ppid = self().pid;
    p.orphan.spawn_pending = loader::macos_profile();
    p.pgid = self().pgid;
    p.cow_parent={DesktopBudget::key(self()),unsigned(g_self)};
    p.sid = self().sid;
    p.tty_inode = self().tty_inode;
    p.tty_dev = self().tty_dev;
    p.tty_fg = self().tty_fg;
    p.cred = self().cred;
    p.deny_attach = self().deny_attach;
    {
      shm::Hold guard(g->audit_lock);
      move_session_locked(p, self().audit.load());
    }
    p.quarantine = self().quarantine;
    if (self().pid != 1)
      p.responsible_pid = self().responsible_pid ? self().responsible_pid : self().pid;
    p.qos_latency = self().qos_latency;
    p.qos_throughput = self().qos_throughput;
    p.persona = self().persona;
    memcpy(p.coalition, self().coalition, sizeof p.coalition);
    p.sandboxed = self().sandboxed;
    mac_container::location(self(),p.container,sizeof p.container,p.container_source);
    p.task = slot;
    snprintf(p.path, sizeof p.path, "%s", self().path);
    memcpy(p.image_uuid, self().image_uuid, sizeof p.image_uuid);
    p.names = self().names;
    p.has_cdhash = self().has_cdhash;
    memcpy(p.cdhash, self().cdhash, sizeof p.cdhash);
  }
  const auto before_fork = launch_us();
#if defined(__OHOS__) && !defined(NDEBUG)
  if (mask) ILOG(kLoad,"macOS port fork pid=%d child=%d inherited=%u",self().pid,pid,inherited);
#endif
  pid_t host = fork_guest_image(pid,slot);
  if (host < 0) {
    int e = errno;
    SpawnFailureReport report;
    {
      CoalitionNotifications notes;
      shm::Hold h(g->lock);
      mark_exited(g->procs[pslot], notes);
      g->procs[pslot].used = false;
      report.capture(*g, self().pid, limit, SpawnFailure::Fork, e);
    }
    ipc::task_destroy(slot, pid);
    return trap::Sys::fail(d::err(e));
  }
  if (host > 0) {
    shm::Hold h(g->lock);
    child_started_locked(g->procs[pslot], host);
#if defined(__OHOS__)
    if (overflow_hold.mib) ILOG(kLoad,"macOS overflow pid=%d slot=%d fork=1",pid,pslot);
#endif
    if (limit == kDesktopBudget && command_position(pslot))
      ILOG(kLoad, "macOS terminal reserve pid=%d slot=%d mode=fork", pid, pslot);
    ILOG(kTrap, "  fork -> pid %d (host %d, task %d)", pid, host, slot);
    return trap::Sys::ok(static_cast<uint64_t>(pid), 0);
  }
  const auto after_fork = launch_us();
  exit_owner.store(0, std::memory_order_relaxed);
  shm::reset_after_fork();
  if (loader::macos_profile()) discard_inherited_thread_stacks();
  inherited_text::slot.after_fork();
  loader::application_images_after_fork();
  g_self = pslot;
  {
    shm::Hold h(g->lock);
    bind_host_pid(g->procs[pslot], getpid());
  }
  ipc::become_task(slot);
  // A plain fork inherits the actual private ring copied by fork_guest.
  // A spawn starts empty, even if its parent had a registration.
  ipc::publish_reclaim_buffer(self_pid());
  threads::reset_after_fork();
  kevent::reset_after_fork();
  gpu::reset_after_fork();
  iosurface::reset_after_fork();
  iokit::reset_after_fork();
  trap::reset_sync_after_image(true);
  macpipe::on_fork(trap::reserved_endpoint);
  if (ThreadHost* th = current_thread()) {
    th->host_tid = static_cast<int32_t>(gettid());
    __atomic_store_n(&th->cancel_flags, 0u, __ATOMIC_RELEASE);
    th->thread_port = ipc::thread_port_create(th->thread_key);
    th->reply_port = 0;
  }
  if (measure_launch)
    ILOG(kLoad, "macOS launch pid %d fork_us ipc=%llu host=%llu reset=%llu", pid,
         (unsigned long long)(before_fork - start), (unsigned long long)(after_fork - before_fork),
         (unsigned long long)(launch_us() - after_fork));
  return trap::Sys::ok(static_cast<uint64_t>(pid), 1);
}

// execve(path, argv, envp)
trap::Sys execve(trap::Ctx& c, const uint64_t* a) {
  char hpath[path::kMax];
  const char* gpath = reinterpret_cast<const char*>(a[0]);
  char absolute[path::kMax];
  const char* image = nullptr;
  if (int e = resolve_program(gpath, hpath, absolute, image)) {
    ILOG(kLoad, "execve %s: resolve errno %d", gpath, e);
    return trap::Sys::fail(e);
  }
  if (access(hpath, X_OK) != 0) {
    const int error = errno;
    ILOG(kLoad, "execve %s: access errno %d", gpath, error);
    return trap::Sys::fail(d::err(error));
  }
  char path_copy[1024];
  snprintf(path_copy, sizeof path_copy, "%s", image);
  char** argv = copy_strings(a[1]);
  // Resolve a script interpreter through the guest namespace, never the
  // host path. Preserve the optional interpreter argument and script name.
  if (loader::macos_profile() && trap::has_terminal()) {
    char line[512];
    int script = open(hpath, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    ssize_t count = script < 0 ? -1 : pread(script, line, sizeof(line)-1, 0);
    if (script >= 0) close(script);
    if (count >= 3 && line[0] == '#' && line[1] == '!') {
      line[count] = 0;
      auto* end = strchr(line, '\n');
      if (!end) return trap::Sys::fail(8);
      while (end > line+2 && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r')) --end;
      *end = 0;
      char* program = line + 2 + strspn(line+2, " \t");
      char* option = program + strcspn(program, " \t");
      if (*option) { *option++ = 0; option += strspn(option, " \t"); }
      if (*program != '/') return trap::Sys::fail(8);
      if (int e = path::resolve(program, true, hpath)) return trap::Sys::fail(e);
      if (access(hpath, X_OK)) return trap::Sys::fail(d::err(errno));
      size_t argc = 0;
      while (argv[argc]) ++argc;
      char** next = static_cast<char**>(calloc(argc+4, sizeof(char*)));
      int pos = 0;
      next[pos++] = strdup(program);
      if (*option) next[pos++] = strdup(option);
      next[pos++] = strdup(gpath);
      for (size_t i = 1; i < argc; ++i) next[pos++] = argv[i];
      free(argv[0]);
      free(argv);
      argv = next;
      snprintf(path_copy, sizeof path_copy, "%s", program);
    }
  }
  const char* added[17];
  const int nadded = guest_env(gpath, added);
  char** envp = copy_strings(a[2], added, nadded);
  // Other threads of the old image end with it (exec keeps only the calling thread).
  stay_if_ending();
  threads::kill_others();
  path::adopt_exec_cwd();
  trap::reset_sync_after_image(false);
  kevent::reset_after_exec();
  gpu::reset_after_fork();
  iosurface::reset_after_fork();
  iokit::reset_after_fork();
  note_exec();
  exec_image(path_copy, argv, envp);
}

// The identity the calling thread has assumed (settid), if any: that of the process whose
// pid is t_assumed_by. A fork's child (another pid) acts as its process again: XNU takes
// the child's credentials from the process, not from the forking thread.
static thread_local int32_t t_assumed_by;  // 0: none
static thread_local Cred t_cred;

static bool assumed() { return t_assumed_by && t_assumed_by == self().pid; }

Cred& cred() { return assumed() ? t_cred : self().cred; }

#include "mac_audit_identity.inc"

static AuditSession* find_audit_session(uint32_t asid) {
  for (auto* session = g->audit_sessions; session; session = session->next)
    if (session->info.session == asid) return session;
  return nullptr;
}

void sample_directory_service(int32_t pid) {
  shm::Hold hold(g->lock);
  const auto* process = by_pid(pid);
  if (process && !process->exited && process->host_pid > 0 &&
      strcmp(process->path, "/usr/libexec/opendirectoryd") == 0)
    ::kill(process->host_pid, kDumpSignal);
}

int audit_info_for_session(uint32_t asid, AuditInfo* info) {
  shm::Hold hold(g->audit_lock);
  const auto* session = find_audit_session(asid);
  if (!session) return d::EINVAL_;
  *info = session->info;
  if (cred().euid != 0) info->masks[0] = info->masks[1] = UINT32_MAX;
  return 0;
}

int set_audit_flags(uint64_t flags) {
  shm::Hold hold(g->audit_lock);
  auto* session = self().audit.load(std::memory_order_relaxed);
  if (!session) return d::EINVAL_;
  const uint64_t current = session->info.flags;
  const uint64_t privileged = kAuditGraphicalAccess | kAuditConsoleAccess | kAuditAuthenticated;
  const bool root = cred().euid == 0;
  const uint64_t settable = root ? privileged : 0;
  const uint64_t clearable = root ? privileged : kAuditAuthenticated;
  if ((flags & ~current & ~settable) || (current & ~flags & ~clearable)) return d::EINVAL_;
  if (flags != current) {
    session->info.flags = flags;
    audit_device::publish(audit_device::Update, session->info, self().pid, self().cred);
  }
  return 0;
}

int set_audit_info(const AuditInfo& info) {
  if (cred().euid != 0) return d::EPERM_;
  if (info.terminal_address_type != 4 && info.terminal_address_type != 16) return d::EINVAL_;
  shm::Hold hold(g->audit_lock);
  auto* session = self().audit.load(std::memory_order_relaxed);
  if (!session) return d::EINVAL_;
  if (info.session == kAssignAuditSession) {
    if (g->next_audit_session == kAssignAuditSession) return d::ENOSPC_;
    // Session ports can retain the record after the last current member exits.
    auto* created = shm::make<AuditSession>();
    created->info = info;
    created->info.session = g->next_audit_session++;
    created->next = g->audit_sessions;
    g->audit_sessions = created;
    move_session_locked(self(), created);
    audit_device::publish(audit_device::Start, created->info, self().pid, self().cred);
    ILOG(kLoad, "macOS audit session %u created by pid %d", created->info.session, self().pid);
    return 0;
  }
  if (info.session != session->info.session) return d::EINVAL_;
  if (session->info.audit_uid != UINT32_MAX && session->info.audit_uid != info.audit_uid)
    return d::EINVAL_;
  if (memcmp(&session->info, &info, sizeof(info))) {
    session->info = info;
    audit_device::publish(audit_device::Update, info, self().pid, self().cred);
  }
  return 0;
}

uint64_t audit_session_object() {
  return reinterpret_cast<uint64_t>(self().audit.load(std::memory_order_acquire));
}

int audit_session_object(uint32_t asid, uint64_t* object) {
  shm::Hold hold(g->audit_lock);
  const auto* session = self().audit.load(std::memory_order_relaxed);
  if (asid != kAssignAuditSession && (!session || session->info.session != asid)) {
    if (cred().euid != 0) return d::EPERM_;
    session = find_audit_session(asid);
  }
  if (!session) return d::EINVAL_;
  *object = reinterpret_cast<uint64_t>(session);
  return 0;
}

uint32_t join_audit_session(uint64_t object) {
  shm::Hold hold(g->audit_lock);
  auto* session = reinterpret_cast<AuditSession*>(object);
  move_session_locked(self(), session);
  return session->info.session;
}

// Darwin application role is task state, independent of the host scheduler.
// Only ordinary foreground, background and default application roles are
// supported. No privileged control/graphics roles are assigned here.
bool task_category(int task, uint32_t* role, bool set) {
  if (set && *role != 1 && *role != 2 && *role != 7) return false;
  shm::Hold hold(g->lock);
  for (auto& p : g->procs) {
    if (!p.used || p.exited || p.task_gone || p.task != task) continue;
    if (set) p.task_role = *role;
    else *role = p.task_role;
    return true;
  }
  return false;
}

void set_task_qos(uint32_t latency, uint32_t throughput) {
  // Keep the Darwin policy on the guest task across exec.
  shm::Hold hold(g->lock);
  self().qos_latency = latency;
  self().qos_throughput = throughput;
}

Quarantine quarantine() {
  shm::Hold hold(g->lock);
  return self().quarantine;
}

void set_quarantine(const Quarantine& record) {
  shm::Hold hold(g->lock);
  self().quarantine = record;
}

trap::Sys identity_service(uint32_t operation) {
  using trap::Sys;
  char value[8];
  if (cred().euid != 0 ||
      !trap::entitlement(self().path, "com.apple.private.identitysvc", value, sizeof value) ||
      strcmp(value, "true"))
    return Sys::fail(d::EPERM_);

  constexpr uint32_t kRegister = 0, kWorker = 2, kDeregister = 4;
  uint32_t epoch;
  {
    shm::Hold hold(g->lock);
    const auto pid = self().pid;
    if (operation == kRegister) {
      if (g->identity_pid != pid) {
        g->identity_pid = pid;
        shm::wake_all(&g->identity_epoch);
        ILOG(kLoad, "guest identity resolver registered pid %d", pid);
      }
      return Sys::ok();
    }
    if (g->identity_pid != pid) return Sys::fail(d::EPERM_);
    if (operation == kDeregister) {
      g->identity_pid = 0;
      shm::wake_all(&g->identity_epoch);
      return Sys::ok();
    }
    if (operation != kWorker) return Sys::fail(d::EINVAL_);
    epoch = g->identity_epoch.load(std::memory_order_relaxed);
  }
  // Guest lookups go through userspace Mach services. The kernel currently
  // generates no identity work, so idle resolver threads wait for deregistration.
  while (g->identity_epoch.load(std::memory_order_acquire) == epoch)
    shm::wait(&g->identity_epoch, epoch, -1);
  return Sys::fail(d::EIO_);
}

int assume_identity(uint32_t uid, uint32_t gid) {
  if (self().cred.euid != 0) return d::EPERM_;
  if (uid == kAuthIdNone) {
    if (!assumed()) return d::EPERM_;
    t_assumed_by = 0;
    return 0;
  }
  if (assumed()) return d::EPERM_;
  t_cred = {uid, uid, uid, gid, gid, gid};
  t_assumed_by = self().pid;
  return 0;
}

// The Sandbox policy. Profiles are not evaluated here, so nothing is ever denied; what is
// kept is whether a process has had one applied, which programs ask about themselves
// (sandbox_check with no operation) and some insist on.
void set_sandboxed() {
#if defined(__OHOS__) && !defined(NDEBUG)
  if (!self().sandboxed && loader::arm64_application() && getenv("MINE_TEST_UI_WAITS"))
    ILOG(kLoad,"macOS app init pid=%d profile_applied=1",self().pid);
#endif
  self().sandboxed = true;
}

bool sandboxed(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p && p->sandboxed;
}

// Single-use data directory reference in the test guest. secinitd selects
// the container, and only the intended process image can open the reference.
// It never contains a host path or changes any host permissions.
namespace {
// The first launch asks for this leaf before it exists. Pin its parent
// until the guest creates it. The client may only refer to the named leaf.
bool activity_directory(const char* name) {
  constexpr char prefix[] = "/var/folders/";
  if (strncmp(name, prefix, sizeof prefix-1)) return false;
  const char* key = name + sizeof prefix-1;
  constexpr char allowed[] = "0123456789abcdefghijklmnopqrstuvwxyz_";
  return strspn(key, allowed) == 2 && key[2] == '/' && strspn(key+3, allowed) == 30 &&
         !strcmp(key+33, "/0/com.apple.ScreenTimeAgent/Store/Library/com.apple.DeviceActivity");
}

bool container_directory(const char* name, struct stat* info) {
  if (mac_container::geo_directory(name)) return mac_cache::geo_identity(name,*info);
  if (activity_directory(name)) {
    char host[path::kMax], resolved[path::kMax], expected[path::kMax];
    snprintf(expected, sizeof expected, "/private%s", name);
    if (path::resolve(name, false, host, resolved)) return false;
    const char* physical = resolved;
    if (!strncmp(physical, path::kMacDataMount, sizeof(path::kMacDataMount)-1))
      physical += sizeof(path::kMacDataMount)-1;
    if (strcmp(physical, expected)) return false;
    struct stat leaf{};
    if (!lstat(host, &leaf) ? !S_ISDIR(leaf.st_mode) : errno != ENOENT) return false;
    char* slash = strrchr(host, '/');
    if (!slash) return false;
    *slash = 0;
    return !lstat(host, info) && S_ISDIR(info->st_mode);
  }
  // The system broker returns either the firmlink or the canonical spelling.
  constexpr char system_data[] = "/private/var/containers/Data/ProtectedSystem/";
  char absolute[path::kMax];
  if (!strncmp(name, system_data + 8, sizeof system_data - 9)) {
    snprintf(absolute, sizeof absolute, "/private%s", name);
    name = absolute;
  }
  const bool system = !strncmp(name, system_data, sizeof system_data - 1);
  constexpr char prefix[] = "/Users/mine-test/Library/Containers/";
  constexpr char family[] = "/Users/mine-test/Library/Group Containers/";
  constexpr char daemons[] = "/Users/mine-test/Library/Daemon Containers/";
  const bool group = !strncmp(name, family, sizeof family-1);
  const bool daemon = !strncmp(name, daemons, sizeof daemons-1);
  if (!system && !group && !daemon && strncmp(name, prefix, sizeof prefix - 1)) return false;
  const char* id = name + (system ? sizeof system_data : group ? sizeof family : daemon ? sizeof daemons : sizeof prefix) - 1;
  if (daemon || system) {
    // Accept only an existing UUID directory selected by the guest container manager.
    if (strcspn(id, "/") != 36) return false;
    for (int i = 0; i < 36; ++i) {
      const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
      if (dash ? id[i] != '-' : !strchr("0123456789abcdefABCDEF", id[i])) return false;
    }
  }
  if (group && strcmp(id, "group.com.apple.DeviceActivity")) return false;
  if (!*id || *id == '.') return false;
  const char* suffix = strchr(id, '/');
  if (suffix && strcmp(suffix, "/Data")) return false;
  char host[path::kMax], canonical[path::kMax];
  if (path::resolve(name, false, host, canonical)) return false;
  const char* relative = canonical;
  if (!strncmp(relative, path::kMacDataMount, sizeof(path::kMacDataMount)-1))
    relative += sizeof(path::kMacDataMount)-1;
  return !strcmp(relative, name) && !lstat(host, info) && S_ISDIR(info->st_mode);
}

bool bundle_directory(const char* name, struct stat* info) {
  char host[path::kMax], resolved[path::kMax];
  return !path::resolve(name,false,host,resolved) &&
         mac_container::logical(resolved)==mac_container::logical(name) &&
         !lstat(host,info) && S_ISDIR(info->st_mode) && !access(host,R_OK|X_OK);
}
bool bundle_reader(const Proc& p) {
  return !p.exited && p.cred.ruid==0 && mac_container::launch_services(p.path,p.cred.euid,p.ppid);
}
bool extension_copy(void* local, uint64_t addr, size_t size, bool output = false) {
  if (!addr || !vm::range_in_guest(addr, size)) return false;
  auto* remote = reinterpret_cast<void*>(addr);
  return (output ? copy_local(remote, local, size) : copy_local(local, remote, size)) == ssize_t(size);
}
}

int container_extension(uint32_t call, uint64_t args) {
  uint64_t a[7]{};
  if (!extension_copy(a, args, call == 5 ? sizeof a : 24)) return d::EFAULT_;
  if (call == 5) {
#if defined(__OHOS__) && !defined(NDEBUG)
    // Observe SDK directory requests only. No path, extension, identity
    // string or other user data is logged. Do not affect the decision.
    if (getenv("MINE_TEST_UI_WAITS") && !a[1] && a[5] && a[5]<=INT32_MAX) {
      char application[512];
      const auto n=vm::range_in_guest(a[2],sizeof application) ?
          copy_local(application,reinterpret_cast<void*>(a[2]),sizeof application) : 0;
      if (n>0 && memchr(application,0,n) &&
          std::string_view(application).ends_with(".app")) {
        static std::atomic<unsigned> rows{0};
        if (rows.fetch_add(1,std::memory_order_relaxed)<16) {
          char cls[sizeof("com.apple.app-sandbox.read")]{};
          const bool read=extension_copy(cls,a[0],sizeof cls) &&
                          !memcmp(cls,"com.apple.app-sandbox.read",sizeof cls);
          ILOG(kLoad,"macOS bundle lookup caller=%d target=%d self=%d read=%d flags=%#x",
               self_pid(),int(a[5]),int(a[5]==uint32_t(self_pid())),int(read),unsigned(a[3]));
        }
      }
    }
#endif
    // 26B131 services use their own mds directory. This records the
    // identity of an already accessible cache. No file permissions change.
    const bool metadata = !a[1] && a[3] == 0x10000u && a[5] == unsigned(self_pid()) && !a[6];
    // Directory requests from the three guest brokers seen on 26B131.
    if (a[1] || !a[5] || a[5] > INT32_MAX) return d::ENOTSUP_;
    const bool bundle = a[3]==0x30002u && self().cred.euid==501 && self().cred.ruid==501 &&
                        mac_abi::installed_application(self().path);
    const bool manager = !strcmp(self().path, "/usr/libexec/containermanagerd");
    const bool sys_manager = !strcmp(self().path, "/usr/libexec/containermanagerd_system");
    const bool activity = !strcmp(self().path,
        "/System/Library/Frameworks/ManagedSettings.framework/Versions/A/ManagedSettingsAgent");
    if (!bundle && !metadata && !activity && !manager && !sys_manager && strcmp(self().path, "/usr/libexec/secinitd")) return d::ENOTSUP_;
    if (!bundle && !metadata && a[3] != (manager || sys_manager || activity ? 0x30000u : 0x30020u)) return d::ENOTSUP_;
    ContainerLease lease{};
    if (!vm::range_in_guest(a[2], sizeof lease.directory)) return d::EFAULT_;
    const auto n = copy_local(lease.directory, reinterpret_cast<void*>(a[2]), sizeof lease.directory);
    if (n < 1 || !memchr(lease.directory, 0, n)) return d::EFAULT_;
    struct stat st{};
    const bool geo = mac_container::geo_directory(lease.directory);
#if defined(__OHOS__) && !defined(NDEBUG)
    if (geo || (self().cred.euid==mac_container::geo_uid && !strcmp(self().path,"/usr/libexec/secinitd"))) {
      shm::Hold hold(g->lock);
      auto* client=by_pid(int32_t(a[5]));
      ILOG(kLoad,"macOS service home broker=%d target=%d directory=%d issuer=%d client=%d image=%d identifier=%d",
           self_pid(),int(a[5]),int(geo),int(mac_container::geo_broker(self())),
           int(client && mac_container::geo_client(*client)),int(client && client->has_cdhash),
           int(client && !strcmp(client->names.identifier,"com.apple.geod")));
    }
#endif
    if (geo && (metadata || !mac_container::geo_broker(self()))) return d::EACCES_;
    const bool group = strstr(lease.directory, "/Library/Group Containers/");
    const bool daemon = strstr(lease.directory, "/Library/Daemon Containers/");
    if (manager != (group || daemon)) return d::ENOTSUP_;
    if (sys_manager != bool(strstr(lease.directory, "/var/containers/Data/ProtectedSystem/"))) return d::ENOTSUP_;
    const char* expected = bundle ? "com.apple.app-sandbox.read" :
                           metadata ? mac_cache::metadata_class(self().path, lease.directory) :
                           activity || sys_manager ? "com.apple.app-sandbox.read-write" :
                           group ? "com.apple.sandbox.application-group" : "com.apple.sandbox.container";
    if (!expected) return d::ENOTSUP_;
    char cls[64];
    if (!extension_copy(cls, a[0], strlen(expected)+1)) return d::EFAULT_;
    if (memcmp(cls, expected, strlen(expected)+1)) return d::ENOTSUP_;
    if (daemon) ILOG(kLoad, "macOS fs lease daemon directory target %d", int(a[5]));
    if (group && !strstr(lease.directory, "/group.com.apple.DeviceActivity")) return d::ENOTSUP_;
    if (activity != activity_directory(lease.directory)) return d::ENOTSUP_;
    const auto generation = self().execs.load();
    if (metadata) {
      if (!mac_cache::identify(self().path, lease.directory, self().cred.euid, lease.cache))
        return d::EACCES_;
    } else {
      if (bundle) {
        if (!mac_container::own_bundle(lease.directory,self().path)) return d::ENOTSUP_;
        if (!bundle_directory(lease.directory,&st)) return d::ENOENT_;
      } else if (!container_directory(lease.directory, &st)) {
#if defined(__OHOS__) && !defined(NDEBUG)
        if (geo) ILOG(kLoad,"macOS service home target=%d verified=0",int(a[5]));
#endif
        return d::ENOENT_;
      }
      lease.app_directory = !manager && !sys_manager && !activity &&
          !strcmp(self().path,"/usr/libexec/secinitd") && (geo || mac_container::application_directory(lease.directory));
      lease.dev = st.st_dev;
      lease.ino = st.st_ino;
    }
    uint64_t nonce[3];
    if (syscall(SYS_getrandom, nonce, sizeof nonce, 0) != sizeof nonce) return d::EIO_;
    snprintf(lease.key, sizeof lease.key, "mine-dir-%016llx%016llx",
             (unsigned long long)nonce[0], (unsigned long long)nonce[1]);
    lease.handle = (nonce[2] & INT64_MAX) | 1;
    shm::Hold h(g->lock);
    auto* p = by_pid(int32_t(a[5]));
    if (!p || p->exited) return d::ESRCH_;
    if (bundle) {
      if (generation!=self().execs.load() || a[6]!=1+p->execs.load() || !bundle_reader(*p))
        return d::EACCES_;
      BundleRead *empty=nullptr;
      for (auto& r:g->bundle_reads) {
        if (r.issuer==self_pid()) return d::EBUSY_;
        if (!r.issuer && !empty) empty=&r;
      }
      if (!empty) return d::EBUSY_;
      if (!extension_copy(lease.key,a[4],sizeof lease.key,true)) return d::EFAULT_;
      *empty={self_pid(),p->pid,lease};
      ILOG(kLoad,"macOS bundle reference issuer=%d reader=%d",self_pid(),p->pid);
      return 0;
    }
    if (metadata) {
      if (p != &self() || generation != p->execs.load() || p->cred.euid != lease.cache.owner)
        return d::EACCES_;
    } else {
      if (a[6] != 1 + p->execs.load()) return d::ESRCH_;
      if (geo) {
        if (!lease.app_directory || generation!=self().execs.load() ||
            !mac_container::geo_broker(self()) || !mac_container::geo_client(*p)) return d::EACCES_;
      } else if (p->cred.euid != 501 || (self().cred.euid && self().cred.euid != p->cred.euid)) return d::EACCES_;
    }
    if (sys_manager && (self().cred.euid != 0 || strcmp(p->path,
        "/System/Library/PrivateFrameworks/TCC.framework/Support/tccd"))) return d::EACCES_;
    if (group && strcmp(p->path, "/System/Library/PrivateFrameworks/UsageTracking.framework/Versions/A/UsageTrackingAgent") &&
        strcmp(p->path, "/System/Library/PrivateFrameworks/ScreenTimeCore.framework/Versions/A/ScreenTimeAgent"))
      return d::EACCES_;
    if (activity && strcmp(p->path,
        "/System/Library/PrivateFrameworks/UsageTracking.framework/Versions/A/UsageTrackingAgent"))
      return d::EACCES_;
    // These service paths and UsageTrackingAgent are mutually exclusive.
    auto& slot = p->leases[metadata || activity ? 2 : group ? 1 : 0];
    if (slot.handle) return d::EBUSY_;
    if (!extension_copy(lease.key, a[4], sizeof lease.key, true)) return d::EFAULT_;
    slot = lease;
    return 0;
  }
  if (call == 6) {
    // consume: revalidate the inode outside the process-table lock.
    ContainerLease snapshot;
    unsigned index = 0;
    BundleRead* bundle=nullptr;
    char key[sizeof snapshot.key];
    if (a[1] != sizeof key) return d::EINVAL_;
    if (!extension_copy(key, a[0], sizeof key)) return d::EFAULT_;
    {
      shm::Hold h(g->lock);
      for (const auto& lease : self().leases) {
        if (lease.handle && !lease.consumed && !memcmp(key, lease.key, sizeof key)) break;
        ++index;
      }
      if (index==3) {
        if (!bundle_reader(self())) return d::EACCES_;
        for (auto& r:g->bundle_reads) {
          if (r.receiver==self_pid() && !r.reference.consumed &&
              !memcmp(key,r.reference.key,sizeof key)) { bundle=&r; break; }
        }
        if (!bundle) return d::EACCES_;
        snapshot=bundle->reference;
      } else snapshot = self().leases[index];
    }
    if (!snapshot.handle || snapshot.consumed || memcmp(key, snapshot.key, sizeof key)) return d::EACCES_;
    struct stat st{};
    if (bundle) {
      if (!bundle_directory(snapshot.directory,&st) || st.st_dev!=snapshot.dev ||
          st.st_ino!=snapshot.ino) return d::ENOENT_;
    } else if (snapshot.cache.owner) {
      if (!mac_cache::unchanged(snapshot.cache, self().path, snapshot.directory, self().cred.euid))
        return d::EACCES_;
    } else if (!container_directory(snapshot.directory, &st) || snapshot.dev != st.st_dev ||
               snapshot.ino != st.st_ino) return d::ENOENT_;
    shm::Hold h(g->lock);
    if (bundle && (bundle->receiver!=self_pid() || !bundle_reader(self()))) return d::EACCES_;
    auto& live = bundle ? bundle->reference : self().leases[index];
    const bool geo = mac_container::geo_directory(snapshot.directory);
    if (geo && (index || !live.app_directory || !mac_container::geo_client(self()) ||
                live.ino!=snapshot.ino || live.dev!=snapshot.dev)) return d::EACCES_;
    const uid_t owner = bundle ? 0 : snapshot.cache.owner ? snapshot.cache.owner :
                        geo ? mac_container::geo_uid : 501;
    if (live.consumed || live.handle != snapshot.handle || self().cred.euid != owner ||
        memcmp(key, live.key, sizeof key)) return d::EACCES_;
    if (!extension_copy(&snapshot.handle, a[2], sizeof snapshot.handle, true)) return d::EFAULT_;
    live.consumed = true;
#if defined(__OHOS__) && !defined(NDEBUG)
    if (geo) ILOG(kLoad,"macOS service home target=%d consumed=1",self_pid());
#endif
    if (bundle) ILOG(kLoad,"macOS bundle consumed issuer=%d reader=%d",bundle->issuer,self_pid());
    memset(live.key, 0, sizeof live.key);
    return 0;
  }
  if (call == 7) {
    shm::Hold h(g->lock);
    if (bundle_reader(self())) {
      for (auto& r:g->bundle_reads) {
        if (r.receiver==self_pid() && r.reference.consumed && r.reference.handle==a[0]) {
          r={};
          return 0;
        }
      }
    }
    for (auto& live : self().leases) {
      if (live.consumed && a[0] == live.handle) {
        live = {};
        return 0;
      }
    }
    return d::EINVAL_;
  }
  return d::ENOTSUP_;
}

void set_container(int32_t pid, const char* path) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid ? pid : self().pid);
  if (!p) return;
  p->container_source={};
  if (path && path[0]) snprintf(p->container, sizeof p->container, "%s", path);
  else p->container[0] = 0;
}

bool container_of_pid(int32_t pid, char* out, size_t cap) {
  mac_container::Identity source{};
  {
    shm::Hold h(g->lock);
    Proc* p = by_pid(pid ? pid : self().pid);
    if (!p || !mac_container::location(*p,out,cap,source,true,true)) return false;
  }
  // Revalidate outside the process lock, including for descendants.
  if (!source.ino) return true;
  struct stat st{};
  const bool valid=container_directory(out,&st) && source.matches(st);
#if defined(__OHOS__) && !defined(NDEBUG)
  if (getenv("MINE_TEST_UI_WAITS"))
    ILOG(kLoad,"macOS app directory caller=%d target=%d valid=%d",self().pid,pid,int(valid));
#endif
  return valid;
}

bool coalitions_of_pid(int32_t pid, uint64_t* ids) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (p) memcpy(ids, p->coalition, sizeof p->coalition);
  return p != nullptr;
}

int coalition_change(unsigned op, uint64_t& id, uint32_t flags) {
  CoalitionNotifications notes;
  shm::Hold h(g->lock);
  if (self().pid != 1) return d::EPERM_;
  if (op == 1) return g->coalitions.create(flags, id);
  if ((op != 2 && op != 3) || flags) return d::EINVAL_;
  const int err = g->coalitions.finish(id, op == 3, g->procs);
  if (!err && op == 2) {
    notes.ids[0] = g->coalitions.take_notification(id, g->procs);
    const auto* group = g->coalitions.find(id);
    if (group && !group->notified && log_on(Log::kLoad)) {
      notes.waiting = id;
      for (const auto& p : g->procs) {
        if (!p.used || p.exited || p.coalition[group->type] != id) continue;
        if (notes.members < 4) notes.examples[notes.members] = p.pid;
        ++notes.members;
      }
    }
  }
  return err;
}

int coalition_policy(uint64_t id, uint32_t flavor, bool set, uint32_t& value) {
  char allowed[16];
  if (!trap::entitlement(g_exe_path, "com.apple.private.coalition-policy", allowed, sizeof allowed) ||
      strcmp(allowed, "true")) return d::EPERM_;
  shm::Hold h(g->lock);
  return g->coalitions.policy(id, flavor, set, value);
}

// Assigned at spawn or exec. No proc table lock in the IPC copyout path.
uint32_t self_persona() { return self().persona; }

uint32_t persona_of_pid(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p ? p->persona : kNoPersona;
}

bool cred_of_pid(int32_t pid, Cred* out) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  *out = p->cred;
  return true;
}

// Input delivery can hold the HID lock. Never take the process lock here.
// Retain only a monotonic instant, never key codes, text or coordinates.
void desktop_action() {
#if defined(MINE_TRIAL_WEB_RECOVERY) || defined(MINE_TECH_PREVIEW)
  if (g) g->action_ns.store(service_clock_ns(),std::memory_order_relaxed);
#endif
}

unsigned desktop_gui_pids(int32_t* dst, unsigned cap, int32_t front) {
  shm::Hold hold(g->lock);
#if defined(MINE_TRIAL_WEB_RECOVERY) || defined(MINE_TECH_PREVIEW)
  g->content_restart.focus(front,service_clock_ns());
#else
  (void)front;
#endif
  return gui_pids(g->procs,self().cred.euid,dst,cap);
}

bool bsd_state(int32_t pid, BsdState& result) {
  uint64_t ticks;
  {
    shm::Hold hold(g->lock);
    const Proc* p = by_pid(pid);
    if (!p) return false;
    result.pgid = mac_process::group(*p);
    result.status = mac_process::state(*p);
    result.flags = 0x10 | (p->pid == mac_process::session(*p) ? 0x20 : 0) |
                   (p->tty_inode ? 0xc0 : 0);
    result.tty = mac_process::device(*p);
    result.foreground = p->tty_inode ? p->tty_fg : -1;
    ticks = p->start_ticks;
  }
  const auto us = mac_process::Clock::sample().start_us(ticks);
  result.seconds = us / 1000000;
  result.microseconds = us % 1000000;
  return true;
}

trap::Sys kern_procargs2(int32_t pid, uint64_t buffer, uint64_t length) {
  mac_process::ProcArgs<sizeof(g_exe_path)> args{};
  auto snapshot = [](auto& record, int32_t target) {
    shm::Hold hold(g->lock);
    return record.capture(by_pid(target), cred().euid);
  };
  const int error = args.query(pid, buffer, length, snapshot, extension_copy);
  return error ? trap::Sys::fail(error) : trap::Sys::ok();
}

trap::Sys kern_proc(unsigned n, int selector, int id, uint64_t buffer, uint64_t length) {
  using namespace mac_process;
  if (!valid(n, selector)) return trap::Sys::fail(d::EINVAL_);
  uint64_t available = 0;
  if (!length || (buffer && !extension_copy(&available, length, sizeof available)))
    return trap::Sys::fail(d::EFAULT_);
  const uint64_t limit = selector == Pid ? 1 : kMaxProcs;
  const size_t capacity = available / sizeof(kinfo_proc) < limit ?
                          available / sizeof(kinfo_proc) : limit;
  Row one;
  Row* rows = capacity > 1 ? static_cast<Row*>(malloc(capacity * sizeof(Row))) : &one;
  if (!rows) return trap::Sys::fail(d::ENOMEM_);
  size_t total = 0, saved = 0;
  {
    shm::Hold hold(g->lock);
    if (selector == Session) {
      const Proc* leader = by_pid(id);
      id = leader ? mac_process::session(*leader) : -1;
    }
    for (const auto& p : g->procs) {
      if (!matches(p, selector, id)) continue;
      ++total;
      if (saved < capacity) rows[saved++].capture(p, mine::orphans::parent(p));
      if (selector == Pid) break;
    }
  }
  // No procfs, allocation or user copies under the table lock. A sizing
  // query leaves room for forks. A short read returns only whole records.
  int error = 0;
  uint64_t bytes = 0;
  if (!buffer) {
    if (selector != Pid && total < limit)
      total += limit - total > 5 ? 5 : limit - total;
    bytes = total * sizeof(kinfo_proc);
  } else if (saved && !vm::range_in_guest(buffer, saved * sizeof(kinfo_proc))) {
    error = d::EFAULT_;
  } else {
    const Clock clock = Clock::sample();
    kinfo_proc info;
    for (size_t i = 0; i < saved; ++i) {
      rows[i].pack(info, clock);
      if (copy_local(reinterpret_cast<void*>(buffer + bytes), &info, sizeof info) != sizeof info) {
        error = d::EFAULT_;
        break;
      }
      bytes += sizeof info;
    }
    if (!error && total > saved) error = d::ENOMEM_;
  }
  if (rows != &one) free(rows);
  if (!extension_copy(&bytes, length, sizeof bytes, true)) return trap::Sys::fail(d::EFAULT_);
  return error ? trap::Sys::fail(error) : trap::Sys::ok();
}

trap::Sys list_guest_pids(int type, uint32_t id, uint64_t buffer, uint32_t bytes) {
  if (type < 1 || type > 7) return trap::Sys::fail(d::EINVAL_);
  if (buffer && bytes < sizeof(int32_t)) return trap::Sys::fail(d::ENOMEM_);
  int32_t pids[kMaxProcs];
  size_t count = 0;
  {
    shm::Hold hold(g->lock);
    for (const auto& p : g->procs) {
      if (!p.used) continue;
      if (!buffer) { ++count; continue; }
      if ((type == 2 && !mac_process::matches(p, mac_process::Group, int(id))) ||
          (type == 3 && !mac_process::matches(p, mac_process::Terminal, int(id))) ||
          (type == 4 && p.cred.euid != id) || (type == 5 && p.cred.ruid != id) ||
          (type == 6 && static_cast<uint32_t>(mine::orphans::parent(p)) != id) || type == 7) continue;
      pids[count++] = p.pid;
      if (count == bytes / sizeof(int32_t)) break;
    }
  }
  if (!buffer) return trap::Sys::ok((count + 20) * sizeof(int32_t));
  const size_t size = count * sizeof(int32_t);
  if (size && (!vm::range_in_guest(buffer, size) ||
               copy_local(reinterpret_cast<void*>(buffer), pids, size) != static_cast<ssize_t>(size)))
    return trap::Sys::fail(d::EFAULT_);
  return trap::Sys::ok(size);
}

int host_pids(int32_t* out, int cap) {
  shm::Hold h(g->lock);
  int n = 0;
  for (auto& p : g->procs)
    if (p.used && !p.exited && p.host_pid > 0 && n < cap) out[n++] = p.host_pid;
  return n;
}

int32_t guest_pid_of(int32_t host) {
  if (host <= 0) return -1;
  shm::Hold h(g->lock);
  for (auto& p : g->procs)
    if (p.used && !p.exited && p.host_pid == host && p.pid > 0) return p.pid;
  return -1;
}

int32_t host_pid_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p ? p->host_pid : -1;
}

#if defined(__OHOS__) && (!defined(NDEBUG) || defined(MINE_TECH_PREVIEW))
#if defined(MINE_TECH_PREVIEW)
// Release builds may see only their own procfs counters. Publish a bounded
// estimate under the existing table lock, never held over file I/O.
void publish_service_memory() {
  if (!g) return;
  const int host=getpid();
  DesktopBudget::Key key{};
  const auto now=service_clock_ns();
  bool probe=false, counters=false;
  {
    shm::Hold h(g->lock);
    const auto& p=self();
    if (!p.used || p.exited || p.host_pid!=host || !p.start_ticks) return;
    key=DesktopBudget::key(p);
    counters=g->reports.active(now);
#if defined(MINE_TRIAL_WEB_RECOVERY)
    // Use the existing staggered self-reports. Never scan other processes
    // or read smaps while holding a shared lock or on the input path.
    const auto& last=g->service_memory.data[g_self];
    const auto request=g->swap_probe_ns;
    probe=request && request<=now && now-request<DesktopBudget::lifetime/2 &&
          !p.content_worker && last.key==key && last.time<now &&
          now-last.time<DesktopBudget::lifetime && last.checked<request && last.swap>=(1ull<<20);
#endif
  }
  task_memory::Sample sample{};
  if (!task_memory::read_status(host,sample)) return;
  probe=probe && sample.swap>=(1ull<<20);
  const auto shared=probe ? task_memory::self_shared_swap(sample.swap) : 0;
  TaskMetrics metrics{sample.size, sample.rss, sample.footprint()};
  if (counters) {
    char stat[1024];
    if (read_host_stat(host, stat) == key.start)
      metrics.counters(stat, sysconf(_SC_CLK_TCK), commpage::frequency());
  }
  shm::Hold h(g->lock);
  if (g->service_memory.record(g_self,self(),key,now,sample,probe,shared))
    g->report[g_self] = {key, now, sample, metrics};
}
#endif

#if defined(MINE_TECH_PREVIEW)
// Called only by the existing, staggered watch thread before sleeping.
// The admission ledger keeps charging all swapped pages at full cost.
void pageout_idle_service(idle_pageout::Gate& gate,const std::atomic<uint32_t>& events,uint32_t seq) {
#if defined(MADV_PAGEOUT)
  if (!g || !reuse::enabled) return;
  const auto now=service_clock_ns();
  const auto host=getpid();
  static thread_local DesktopBudget::Key owner{};
  static thread_local idle_pageout::Watch watch;
  int task=-1;
  uint64_t swap=0;
  auto eligible=[&](const auto& p) {
    return p.used && !p.exited && !p.task_gone && p.pid>1 && p.ppid==1 &&
        p.host_pid==host && p.start_ticks && !p.gui_client && !p.content_worker &&
        !p.tty_inode && !p.suspend_count && !p.desktop_shell &&
        idle_pageout::service(p.path);
  };
  auto inactive=[](const auto& p, uint64_t stamp) {
    return p.memory.permits_idle_trim(stamp) && !p.activity.busy && !p.activity.external &&
        (!p.activity.flags || p.activity.idle_after_work());
  };
  bool idle=false;
  {
    shm::Hold lock(g->lock);
    const auto& p=self();
    if (!eligible(p)) return;
    const auto key=DesktopBudget::key(p);
    if (!(key==owner)) { owner=key; watch={}; }
    if (watch.done) return;
    const auto& r=g->report[g_self];
    if (!(r.key==key) || !r.stamp || r.stamp>now || now-r.stamp>=idle_pageout::second) return;
    // Observe CPU and launchd inactivity in parallel. Both must cover
    // a full minute before the final check, including any brief wakeup.
    idle=inactive(p,now) && r.memory.anon>=(8ull<<20);
    swap=r.memory.swap;
    task=p.task;
  }
  timespec ts{};
  if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID,&ts)) return;
  const auto cpu=uint64_t(ts.tv_sec)*idle_pageout::second+ts.tv_nsec;
  gate.samples.fetch_add(1,std::memory_order_relaxed);
  if (!watch.observe(now,cpu,swap,idle)) return;
  gate.idle.fetch_add(1,std::memory_order_relaxed);
  if (!gate.open(now) || !ipc::host_memory_normal()) return;
  const auto action=g->action_ns.load(std::memory_order_relaxed);
  if (action && (now<action || now-action<2*idle_pageout::second)) return;

  gate.allowed.fetch_add(1,std::memory_order_relaxed);
  const auto q=ipc::service_queues(task,owner.pid,1024);
  if (!watch.drained(now,q.valid && !q.pending)) return;
  gate.drained.fetch_add(1,std::memory_order_relaxed);
  uint64_t lo,end;
  if (!vm::try_pointer_heap(lo,end)) return;
  idle_pageout::Candidate c;
  if (!c.find(watch,lo,end) || !c.resident(watch,sysconf(_SC_PAGESIZE))) return;
  gate.resident.fetch_add(1,std::memory_order_relaxed);
  {
    shm::Hold lock(g->lock);
    const auto& p=self();
    if (!eligible(p) || p.task!=task || !(owner==DesktopBudget::key(p)) || !inactive(p,now) ||
        (p.activity.flags && !p.activity.quiet(now))) return;
  }
  const auto start=service_clock_ns();
  if (!ipc::host_memory_normal() || g->action_ns.load(std::memory_order_relaxed)!=action ||
      !gate.claim(start)) return;
  bool attempted=false;
  const bool ok=c.submit([&](void* addr,size_t bytes) {
    if (events.load(std::memory_order_acquire)!=seq) return false;
    attempted=true;
    return madvise(addr,bytes,MADV_PAGEOUT)==0;
  });
  if (attempted) watch.result(gate,c.bytes,swap,ok,service_clock_ns()-start);
#else
  (void)gate; (void)events; (void)seq;
#endif
}

// Caller holds no IPC lock. Fetch the batch under one process-table lock.
// No /proc I/O here, and no anonymous sample from a recycled task or exec.
void pressure_samples(pressure::ResidentProbe* probes, unsigned count) {
  if (!count || !service_memory_ready.load(std::memory_order_acquire)) return;
  shm::Hold h(g->lock);
  const auto now=service_clock_ns();
  for (unsigned j=0;j<count;++j) {
    auto& probe=probes[j];
    if (const auto* p=by_pid(probe.pid);
        p && g->service_memory.resident_sample(unsigned(p-g->procs),*p,now,probe)) {
      probe.idle_service=p->ppid==1 && !p->gui_client && !p->content_worker && !p->tty_inode &&
          !p->suspend_count && p->activity.quiet(now) && probe.stamp>=p->activity.idle_since &&
          p->memory.permits_idle_trim(now) && probe.stamp>=p->memory.idle_since &&
          (!strncmp(p->path,"/usr/libexec/",13) || !strncmp(p->path,"/usr/sbin/",10) ||
           ServiceActivity::system_helper(p->path));
    }
  }
}
#endif

// Only launchd runs the fallback sweep. Workers publish to the shared
// budget independently. All accesses use the same process table lock.
pressure::PoolOwner sample_service_memory(pressure::DesktopUsage& footprint,bool pretrim) {
  if (!service_memory_ready.load(std::memory_order_acquire)) return {};
  struct Request { unsigned slot; DesktopBudget::Key key; task_memory::Sample sample; bool fresh; };
  static unsigned cursor=0;
  Request batch[16]{};
  unsigned count=0;
  struct Delay { int pid, host, holds; unsigned step; uint64_t ms; };
  Delay delays[16]{};
  bool window_stalled=false;
  unsigned delayed=0;
#if defined(MINE_TRIAL_WEB_RECOVERY)
  bool parked=false;
#endif
  const auto sample_time=service_clock_ns();
  {
    shm::Hold lock(g->lock);
    unsigned slots[16];
    count=g->service_memory.select_batch(g->procs,cursor,slots,sample_time);
#if defined(MINE_TRIAL_WEB_RECOVERY)
    parked=g->content_restart.paced_proxy;
#endif
    for (unsigned n=0;n<count;++n) {
      const auto i=slots[n];
      const auto& last=g->service_memory.data[i];
      const auto key=DesktopBudget::key(g->procs[i]);
      const bool fresh=last.time && !last.revisit && last.key==key && sample_time>=last.time &&
                       sample_time-last.time<DesktopBudget::lifetime/2;
      batch[n]={i,key,{},fresh};
      auto& p=g->procs[i];
      if (!p.proxy_since || sample_time<p.proxy_since ||
          sample_time-p.proxy_since<3000000000ull || p.exited || p.execs.load()) continue;
      const auto step=p.proxy_step.load(std::memory_order_relaxed);
      if (!step || p.proxy_reported==step) continue;
      p.proxy_reported=step;
      delays[delayed++]={p.pid,p.host_pid,p.suspend_count,step,(sample_time-p.proxy_since)/1000000};
    }
    if (self().pid==1 && window_handoff.observe(g->procs,sample_time)) {
      window_handoff.closed=true;
      window_stalled=true;
    }
  }
  if (window_stalled) ipc::report_login_stall(true);
  // Report only transitions beyond the threshold, outside the process lock.
  for (unsigned i=0;i<delayed;++i) {
    const auto& d=delays[i];
    ILOG(kLoad,"macOS proxy delay pid=%d host=%d step=%u holds=%d ms=%llu",
         d.pid,d.host,d.step,d.holds,(unsigned long long)d.ms);
  }
  const auto now=service_clock_ns();
  for (unsigned i=0;i<count;++i) {
    auto& q=batch[i];
    if (q.fresh) continue;
    if (host_start_ticks(q.key.host)!=q.key.start ||
        !task_memory::read_status(q.key.host,q.sample) ||
        host_start_ticks(q.key.host)!=q.key.start) q.sample={};
  }
#if defined(MINE_TRIAL_WEB_RECOVERY)
  unsigned page_mib=0;
  const bool capacity=parked && recent_capacity(now,nullptr,&page_mib);
#endif
  shm::Hold lock(g->lock);
  for (unsigned i=0;i<count;++i) {
    auto& q=batch[i];
    g->service_memory.record(q.slot,g->procs[q.slot],q.key,now,q.sample);
  }
  const auto usage=g->service_memory.total(g->procs,now);
  footprint={usage.kib,usage.measured,usage.live,usage.pending_kib,usage.newest_ns};
#if defined(MINE_TRIAL_WEB_RECOVERY)
  // Report once, after the 3.5-4.5 s watcher cycle. "checked" includes
  // failed reads. Only a positive, validated difference counts as sharing.
  if (g->swap_probe_ns && g->swap_reported_ns!=g->swap_probe_ns &&
      now>=g->swap_probe_ns && now-g->swap_probe_ns>=DesktopBudget::lifetime/2) {
    g->swap_reported_ns=g->swap_probe_ns;
    ILOG(kLoad,"macOS swap review live=%u measured=%u checked=%u sharing=%u swapKiB=%llu sharedKiB=%llu",
         usage.live,usage.measured,usage.checked,usage.sharing,
         (unsigned long long)usage.swap_kib,(unsigned long long)usage.shared_swap_kib);
  }
#endif
  auto& guard=g->content_restart;
  if (guard.proxy) {
    auto* p=by_pid(guard.proxy);
    const auto ready=[&] {
#if defined(MINE_TRIAL_WEB_RECOVERY)
      if (guard.paced_proxy) {
        const auto workers=g->service_memory.web_workers(g->procs,now,p->content_owner);
        return guard.resume_demand(g->procs,now,p->content_owner,workers,usage.live,usage.measured,
            usage.kib,g->service_memory.unknown,capacity && ipc::host_memory_normal(),page_mib);
      }
#endif
      return guard.can_release(g->procs,now,p->content_owner,usage.live,usage.measured,usage.kib,
                               ipc::host_memory_normal());
    };
    if (p && p->used && !p->exited && p->host_pid>0 && p->content_worker && ready()) {
      ILOG(kLoad,"macOS WebContent proxy release pid=%d live=%u KiB=%llu waited_ms=%llu",
           p->pid,usage.live,(unsigned long long)usage.kib,(unsigned long long)((now-guard.queued)/1000000));
      if (guard.paced_proxy) guard.admitted_at=now;
      p->content_birth=now;
      p->launch_reserve.release_page(now);
      guard.forget_proxy(p->pid);
      shm::wake_all(&p->suspend_seq);
    }
  }
  return pressure::pool_owner(g->procs,usage.kib,usage.measured,usage.live,now,pretrim,
                              pretrim && pressure::SessionTrim::pool_candidate(footprint,now),
                              g->service_memory);
}
#endif

// Keep the stat record already used to check the native PID when BSD also
// needs CPU and thread totals. No extra remote procfs reads or shared cache.
static bool task_sample(int32_t pid, task_memory::Sample& sample, char (*stat)[1024]) {
  if (pid == self_pid()) {
    if (!task_memory::read_status(getpid(), sample)) return false;
    if (stat && !read_host_stat(getpid(), *stat)) (*stat)[0] = 0;
  } else {
    // Avoid holding the shared table lock over procfs I/O. Reject exit,
    // exec or native PID reuse while the snapshot was in flight.
    int host;
    uint64_t start;
    uint32_t execs;
    {
      shm::Hold h(g->lock);
      auto* p = by_pid(pid);
      if (!p || p->exited || !p->start_ticks || p->host_pid <= 0) return false;
      host = p->host_pid;
      start = p->start_ticks;
      execs = p->execs.load();
    }
    if (host_start_ticks(host) != start || !task_memory::read_status(host, sample)) return false;
    if ((stat ? read_host_stat(host, *stat) : host_start_ticks(host)) != start) return false;
    shm::Hold h(g->lock);
    auto* p = by_pid(pid);
    if (!p || p->exited || p->host_pid != host || p->start_ticks != start ||
        p->execs.load() != execs) return false;
  }
  return true;
}

uint32_t task_memory_info(int32_t pid, int flavor, int32_t* out, uint32_t cap) {
  if (pid <= 0 || !task_memory::count(flavor, cap)) return 0;
  task_memory::Sample sample{};
  if (!task_sample(pid, sample, nullptr)) return 0;
  const int32_t caller = self_pid();
  // A fork inherits static variables. Key the first-use trace by caller.
  static std::atomic<int32_t> last[4]{};
  if (log_on(Log::kLoad) && last[flavor-20].load() != caller &&
      last[flavor-20].exchange(caller) != caller)
    ILOG(kLoad, "macOS task memory caller=%d target=%d flavor=%d cap=%u resident=%llu footprint=%llu",
         caller, pid, flavor, cap, (unsigned long long)sample.rss, (unsigned long long)sample.footprint());
  if (pid == caller && (flavor == 22 || flavor == 23) && cap >= 42) {
    uint64_t lo = UINT64_MAX, heap = 0, end = vm::kGuestHi;
    // The pointer arena belongs to this process only. A failed lock
    // attempt leaves lo untouched. Return the earlier complete revision
    // in that case, without waiting in a task_info query.
    if (vm::try_pointer_heap(lo, heap) || lo == 0) {
      if (heap > end) end = heap;
      const uint64_t wide = vm::wide_base();
      if (wide && wide + vm::wide_size > end) end = wide + vm::wide_size;
      const auto remaining = cap >= 86 ? ipc::memory_available_bytes(sample.rss) : 0;
      return task_memory::pack_local_vm(sample, flavor, out, cap, vm::kGuestLo, end, remaining);
    }
  }
  return task_memory::pack(sample, flavor, out, cap);
}

uint64_t stats_ticket(int32_t pid) {
  shm::Hold hold(g->lock);
  const auto* p = by_pid(pid);
  return p ? mac_process::ticket(self(), *p, cred().euid) : 0;
}

// Called under the local worker lock on successful registration, retirement
// or reset. Never take the shared process lock in the worker creation path.
void publish_workqueue_count(uint32_t count) {
  if (g && g_self >= 0) self().workqueue_count.store(count, std::memory_order_relaxed);
}

bool read_workqueue_info(uint64_t ticket, WorkqueueInfo& out) {
  if (!ticket) return false;
  shm::Hold hold(g->lock);
  const auto* p = by_pid(int32_t(ticket));
  if (!p || ticket != mac_process::ticket(self(), *p, cred().euid)) return false;
  out = {p->workqueue_count.load(std::memory_order_relaxed)};
  return true;
}

// Some OHOS releases expose procfs only to the process itself. Preserve
// the original authorization for every read, including a transferred task
// name. Never use a cached sample for self or after exit, exec or slot reuse.
static bool reported_metrics(uint64_t ticket, TaskMetrics& out, task_memory::Sample* memory) {
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
  const auto pid = int32_t(ticket);
  if (!ticket || pid == self_pid()) return false;
  shm::Hold hold(g->lock);
  const auto* p = by_pid(pid);
  if (!p || ticket != mac_process::ticket(self(), *p, cred().euid)) return false;
  const auto* report = g->reports.read(g->report[p - g->procs], *p, service_clock_ns());
  if (!report) return false;
  out = report->metrics;
  if (memory) *memory = report->memory;
  return true;
#else
  return false;
#endif
}

bool read_task_metrics(uint64_t ticket, TaskMetrics& out) {
  if (reported_metrics(ticket, out, nullptr)) return true;
  const int32_t pid = int32_t(ticket);
  if (!ticket || ticket != stats_ticket(pid)) return false;
  task_memory::Sample sample{};
  char stat[1024];
  if (!task_sample(pid, sample, &stat)) return false;
  TaskMetrics m{sample.size, sample.rss, sample.footprint()};
  m.counters(stat, sysconf(_SC_CLK_TCK), commpage::frequency());
  if (ticket != stats_ticket(pid)) return false;
  out = m;
  return true;
}

unsigned read_stats(uint64_t ticket, int flavor, int32_t* out, unsigned cap) {
  const int pid = int32_t(ticket);
  if (!ticket || ticket != stats_ticket(pid)) return 0;
  unsigned count = 0;
  TaskMetrics metrics{};
  task_memory::Sample memory{};
  const bool reported = reported_metrics(ticket, metrics, &memory);
  if (reported && metrics.threads && flavor == 3)
    return metrics.times(commpage::frequency(), out, cap);
  if (reported && metrics.threads && flavor == 21) return metrics.power(out, cap);
  if (flavor == 18 || flavor == 20) {
    int32_t basic[12]{};
    if (reported) task_memory::pack(memory, 20, basic, 12);
    else if (task_memory_info(pid, 20, basic, 12) != 12) return 0;
    if (flavor == 18) count = mac_process::basic(basic, out, cap);
    else if (cap >= 12) {
      memcpy(out, basic, sizeof basic);
      count = 12;
    }
  } else if (flavor == 23) {  // TASK_VM_INFO_PURGEABLE via task_read_for_pid
    count = reported && pid != self_pid() ? task_memory::pack(memory, flavor, out, cap)
                                         : task_memory_info(pid, flavor, out, cap);
  } else if (flavor == 3 || flavor == 21) {
    if (flavor == 21 && cap < 12) return 0;
    int host;
    uint64_t start;
    {
      shm::Hold hold(g->lock);
      const auto* p = by_pid(pid);
      if (!p || p->exited || !p->start_ticks || p->host_pid <= 0) return 0;
      host = p->host_pid;
      start = p->start_ticks;
    }
    char stat[1024];
    if (read_host_stat(host, stat) != start) return 0;
    if (flavor == 3) {
      count = mac_process::times(stat, sysconf(_SC_CLK_TCK), out, cap);
    } else {
      TaskMetrics m{};
      if (!m.counters(stat, sysconf(_SC_CLK_TCK), commpage::frequency())) return 0;
      count = m.power(out, cap);
    }
  }
  return count && ticket == stats_ticket(pid) ? count : 0;
}

#include "mac_wait.inc"

trap::Sys resource_usage(int who, uint64_t dest) {
  if (who != 0 && who != -1) return trap::Sys::fail(d::EINVAL_);
  struct rusage usage{};
  if (getrusage(who == 0 ? RUSAGE_SELF : RUSAGE_CHILDREN, &usage))
    return trap::Sys::fail(d::err(errno));
  return copy_usage(dest, usage) ? trap::Sys::ok() : trap::Sys::fail(d::EFAULT_);
}

// wait4(pid, status*, options, rusage*)
trap::Sys wait4(trap::Ctx& c, const uint64_t* a) {
  if (loader::macos_profile()) return wait_children(a, false);
  int32_t gpid = static_cast<int32_t>(a[0]);
  pid_t hpid = -1;
  if (gpid > 0) {
    shm::Hold h(g->lock);
    Proc* p = by_pid(gpid);
    if (!p || mine::orphans::parent(*p) != self().pid || p->host_pid <= 0) return trap::Sys::fail(d::ECHILD_);
    hpid = p->host_pid;
  }
  int options = static_cast<int>(a[2]) & (WNOHANG | WUNTRACED);
  int st = 0;
  pid_t r;
  LaunchdReap reaping(self_pid() == 1);
  do {
    r = waitpid(hpid, &st, options);
  } while (r < 0 && errno == EINTR);
  if (r < 0) return trap::Sys::fail(d::err(errno));
  if (r == 0) return trap::Sys::ok(0);
  if (WIFEXITED(st) || WIFSIGNALED(st)) shm::note_host_dead(r);
  int32_t out_pid = 0;
  int reap_task = -1;
  {
    CoalitionNotifications notes;
    shm::Hold h(g->lock);
    Proc* p = by_host_pid(r);
    if (p) {
      out_pid = p->pid;
      if (p->tty_inode && !WIFEXITED(st))
        ILOG(kLoad, "macOS PTY wait pid %d status %#x stopped %d signaled %d", p->pid, st,
             int(WIFSTOPPED(st)), int(WIFSIGNALED(st)));
      if (WIFEXITED(st) || WIFSIGNALED(st)) {
        if (!p->exited) p->status = wait_status_to_darwin(st);
        mark_exited(*p, notes);
        reap_task = reap_locked(*p);
      }
    }
  }
  if (reap_task >= 0) ipc::task_destroy(reap_task, out_pid);  // when the child could not (killed)
  int dst = wait_status_to_darwin(st);
  if (a[1]) memcpy(reinterpret_cast<void*>(a[1]), &dst, 4);
  if (a[3]) memset(reinterpret_cast<void*>(a[3]), 0, 144);
  return trap::Sys::ok(static_cast<uint64_t>(out_pid));
}

// Bind launchd delivery to the same host lifetime as terminal delivery.
trap::Sys signal_by_token(int32_t pid, uint32_t version, int signum, bool terminate,
                          const uint32_t* instigator) {
  using trap::Sys;
  if (signum <= 0 || signum >= 32) return Sys::fail(d::EINVAL_);
  int target_host = -1;
  auto failed = [&](int reason, int error) {
    if (self_pid() == 1) {
      static std::atomic<unsigned> reports{0};
      if (reports.fetch_add(1, std::memory_order_relaxed) < 48)
        ILOG(kLoad, "macOS child signal pid=%d code=%d errno=%d", pid, reason, error);
    }
    return Sys::fail(error);
  };
  auto deliver = [&](int fd) {
    const int result = syscall(SYS_pidfd_send_signal, fd, signum, nullptr, 0);
    const int error = result < 0 ? d::err(errno) : 0;
    close(fd);
    if (error) return failed(7, error);
    ILOG(kLoad, "macOS guest termination sent route=token from=%d target=%d host=%d signal=%d",
         self_pid(), pid, target_host, signum);
    notify_signal();
    return Sys::ok(terminate ? signum : 0);
  };
  int fd;
  {
    shm::Hold hold(g->lock);
    Proc* target = by_pid(pid);
    if (!target || target->exited || version != 1 + target->execs.load() || target->host_pid <= 1) {
      ILOG(kLoad, "macOS signal target %d generation %u expected %u", pid,
           target && !target->exited ? 1 + target->execs.load() : 0, version);
      return failed(1, d::ESRCH_);
    }
    auto may_signal = [&](const Proc& sender, const Cred& caller) {
      if (target == &sender) return true;
      if (pid == 1 || (sender.sandboxed && target->ppid != sender.pid)) return false;
      return !caller.euid || caller.euid == target->cred.ruid || caller.euid == target->cred.svuid ||
             caller.ruid == target->cred.ruid || caller.ruid == target->cred.svuid;
    };
    if (!may_signal(self(), cred())) return Sys::fail(d::EPERM_);
    if (instigator) {
      const Proc* sender = by_pid(static_cast<int32_t>(instigator[5]));
      if (!sender || sender->exited || instigator[7] != 1 + sender->execs.load())
        return failed(2, d::ESRCH_);
      Cred request_cred = sender->cred;
      request_cred.euid = instigator[1];
      request_cred.ruid = instigator[3];
      if (!may_signal(*sender, sender->cred) || !may_signal(*sender, request_cred))
        return Sys::fail(d::EPERM_);
    }
    // The guest signal dispatcher currently supports native default termination.
    // Other Darwin signals may be reserved by iKernel's own handlers.
    if (signum != SIGKILL && signum != SIGTERM) return Sys::fail(d::ENOTSUP_);
    target_host = target->host_pid;
    int reason = 0;
    bool direct = false;
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
    direct = self_pid() == 1 && target->ppid == 1 && !instigator && loader::macos_profile();
#endif
    fd = open_bound_task(*target, &reason, direct);
    if (fd < 0) return failed(reason, d::err(errno));
    if (target != &self()) {
      // Keep the version check synchronized with NOTE_EXEC until delivery.
      auto result = deliver(fd);
      if (signum == SIGKILL && !result.err) target->guest_kill = true;
      return result;
    }
    if (signum == SIGKILL) target->guest_kill = true;
  }
  return deliver(fd);
}

// A child can be visible before its host process starts or after it
// has exited. Never submit a host signal for either lifetime boundary.
static bool active_signal_target(const Proc* p) {
  return p && p->used && !p->exited && p->host_pid > 1;
}

// All writers hold the process table lock. The entering thread reads
// atomically outside it. Never retain a slot pointer after unlocking.
enum class HoldAction { Suspend, Resume, Continue };
static int change_hold_locked(Proc& p, HoldAction action) {
  const int count = __atomic_load_n(&p.suspend_count, __ATOMIC_RELAXED);
  if (action == HoldAction::Suspend)
    return __atomic_add_fetch(&p.suspend_count, 1, __ATOMIC_RELEASE);
  if (count <= 0) return count;
  const int next = action == HoldAction::Continue ? 0 : count - 1;
  __atomic_store_n(&p.suspend_count, next, __ATOMIC_RELEASE);
  if (!next) shm::wake_all(&p.suspend_seq);
  return next;
}

// kill(pid, signum, posix)
trap::Sys kill(trap::Ctx& c, const uint64_t* a) {
  int32_t gpid = static_cast<int32_t>(a[0]);
  if (uint32_t(a[1])>31) return trap::Sys::fail(d::EINVAL_);
  if (loader::macos_profile() && gpid==self().pid && uint32_t(a[1]) &&
      a[1]!=9 && a[1]!=17 && a[1]!=19) {
    const int e=mac_signal::post(uint32_t(a[1]),nullptr,c.th);
    return e ? trap::Sys::fail(e) : trap::Sys::ok();
  }
  int sig = darwin_signal_to_linux(static_cast<int>(a[1]));
  if (gpid < -1 && gpid != INT32_MIN && sig == SIGCONT && trap::has_terminal()) {
    int32_t sid;
    uint64_t tty;
    {
      shm::Hold h(g->lock);
      sid = self().sid;
      tty = self().tty_inode;
      const Proc* owner = by_pid(sid);
      if (!owner || self().cred.euid != owner->cred.euid) return trap::Sys::fail(d::EPERM_);
    }
    int sent = signal_terminal_job(sid, -gpid, tty, sig);
    ILOG(kLoad, "macOS PTY continue session %d group %d delivered %d", sid, -gpid, sent);
    return sent ? trap::Sys::ok() : trap::Sys::fail(d::ESRCH_);
  }
  pid_t hpid;
  bool traced_continue = false;
  {
    shm::Hold h(g->lock);
    if (gpid <= 0) {
      ILOG(kMissing, "kill to group %d", gpid);
      return trap::Sys::ok();
    }
    Proc* p = by_pid(gpid);
    if (!active_signal_target(p)) {
      if (p && !p->exited)
        ILOG(kLoad, "macOS pending process signal pid %d sig %d", gpid, sig);
      return trap::Sys::fail(d::ESRCH_);
    }
    // Only a live, bound host process can receive the signal.
    if (sig == SIGKILL && (p->content_worker || p->gui_client)) p->guest_kill = true;
    hpid = p->host_pid;
    if (sig == SIGCONT) {
      change_hold_locked(*p, HoldAction::Continue);
      traced_continue = p->login_handoff;
    }
  }
  if (sig == 0) return trap::Sys::ok();
  if (traced_continue)
    ILOG(kLoad, "macOS login handoff pid %d caller=%d SIGCONT holds=0", gpid, self_pid());
  if (gpid == self().pid && sig != SIGKILL && sig != SIGSTOP && sig != SIGCONT) {
    ILOG(kMissing, "kill(self, %d): guest signal delivery not implemented", static_cast<int>(a[1]));
    return trap::Sys::ok();
  }
  if (::kill(hpid, sig) != 0) {
    int error = d::err(errno);
    if (sig == SIGKILL) {
      shm::Hold h(g->lock);
      if (Proc* p = by_pid(gpid); p && p->host_pid == hpid && !p->exited) p->guest_kill = false;
    }
    return trap::Sys::fail(error);
  }
  if (sig == SIGKILL || sig == SIGTERM)
    ILOG(kLoad, "macOS guest termination sent route=pid from=%d target=%d host=%d signal=%d",
         self_pid(), gpid, int(hpid), sig);
  if (sig == SIGKILL) {
    // Its parent looks for dead children when the process events change: tell it once
    // the process is gone (a moment; not waited for longer).
    for (int i = 0; i < 50; ++i) {
      char path[40], buf[128];
      snprintf(path, sizeof path, "/proc/%d/stat", hpid);
      int fd = open(path, O_RDONLY | O_CLOEXEC);
      if (fd < 0) break;
      ssize_t n = read(fd, buf, sizeof buf - 1);
      close(fd);
      if (n <= 0) break;
      buf[n] = 0;
      const char* paren = strrchr(buf, ')');
      if (paren && (paren[2] == 'Z' || paren[2] == 'X')) break;
      usleep(2000);
    }
    notify_signal();
  }
  return trap::Sys::ok();
}

// XNU csops_internal checks the audit PID and image version together.
bool process_image(int32_t pid, const uint32_t* token, ProcessImage* image) {
  shm::Hold h(g->lock);
  const Proc* p = by_pid(pid);
  if (!p || p->exited || !p->path[0]) return false;
  if (token && (token[5] != static_cast<uint32_t>(pid) || token[7] != 1 + p->execs.load()))
    return false;
  static_assert(sizeof image->path == sizeof p->path);
  memcpy(image->path, p->path, sizeof image->path);
  image->has_cdhash = p->has_cdhash;
  if (p->has_cdhash) {
    memcpy(image->cdhash, p->cdhash, sizeof image->cdhash);
    image->names = p->names;
  }
  return true;
}

bool path_of(int32_t pid, char* out, size_t cap, uint8_t* image_uuid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  if (!p) return false;
  if (out && cap) snprintf(out, cap, "%s", p->path);
  if (image_uuid) memcpy(image_uuid, p->image_uuid, sizeof p->image_uuid);
  return true;
}

int32_t ppid_of(int32_t pid) {
  shm::Hold h(g->lock);
  Proc* p = by_pid(pid);
  return p ? mine::orphans::parent(*p) : -1;
}

trap::Sys getppid() {
  shm::Hold hold(g->lock);
  return trap::Sys::ok(static_cast<uint64_t>(mine::orphans::parent(self())));
}

// Resolve the task and update the matching process under the same lock.
// A child may be resumed before its host PID has been published.
static bool change_hold(int id, bool by_task, bool suspend) {
  int pid, remaining;
  bool traced;
  {
    shm::Hold h(g->lock);
    Proc* p = nullptr;
    if (by_task) {
      for (auto& candidate : g->procs)
        if (candidate.used && !candidate.exited && candidate.task == id) {
          p = &candidate;
          break;
        }
    } else p = by_pid(id);
    if (!p || p->exited) return false;
    pid = p->pid;
    traced = p->login_handoff;
    remaining = change_hold_locked(*p, suspend ? HoldAction::Suspend : HoldAction::Resume);
  }
  if (traced)
    ILOG(kLoad, "macOS login handoff pid %d caller=%d via=%s action=%s holds=%d",
         pid, self_pid(), by_task ? "task" : "pid", suspend ? "suspend" : "resume", remaining);
  return true;
}

trap::Sys suspend_resume(int32_t pid, bool suspend) {
  return change_hold(pid, false, suspend) ? trap::Sys::ok() : trap::Sys::fail(d::ESRCH_);
}

int task_suspend_resume(int task, bool suspend) {
  return change_hold(task, true, suspend) ? 0 : 4;
}

}  // namespace idroid::proc
