// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

namespace idroid::preview_login {

constexpr uint64_t burst_ns = 90000000000ull;
constexpr uint64_t retry_ns = 150000000000ull;

// The backdrop's short-lived launchctl may otherwise be refused before
// launchd can even use Dock's existing GUI capacity. No -k, no additional
// arguments, and no inherited foreground status for the helper.
inline bool desktop_request(unsigned uid, std::string_view caller, std::string_view path,
                            const char* const* args) {
  if (uid != 501 || caller != "/Library/mine-desktop-backdrop" || path != "/bin/launchctl" ||
      !args || !args[0] || path != args[0] || !args[1] || std::strcmp(args[1],"kickstart") ||
      !args[2] || args[3]) return false;
  return !std::strcmp(args[2],"gui/501/com.apple.Dock.agent");
}

// On 26B131 these two requests straddle launchd registering the active
// UserAccountUpdater. They can arrive without an explicit audit port and
// retry every 10 s, after DesktopAdmission's three-second burst has ended.
// Share its existing initial/retry positions only for the login handoff.
constexpr bool handoff_job(std::string_view label) {
  return label == "com.apple.systemsettingsagent" || label == "com.apple.mbbackgrounduseragent";
}

// These are already classified as desktop resources. Even an empty Dock
// window can appear before fontd (xtyped), its worker or the icon agent
// can obtain an ordinary position. Let them use the shared loan pool only
// during Aqua startup, before an interactive application has been launched.
constexpr bool rendering_job(std::string_view label) {
  return label == "com.apple.xtyped" || label == "com.apple.FontWorker" ||
         label == "com.apple.iconservices.iconservicesagent";
}

template<class Process, std::size_t N, class Bootstrap, class Usage>
int aqua_slot(const Process (&table)[N], const Bootstrap& start, const Usage& usage,
              const void* audit, uint64_t now, unsigned first, unsigned count, bool rendering = false) {
  if (!start.started || now < start.started || now - start.started >= burst_ns ||
      start.anchor < 0 || std::size_t(start.anchor) >= N ||
      first >= N || count > N-first || !usage.live || usage.live > N ||
      usage.measured > usage.live || usage.measured * 10 < usage.live * 9 ||
      !usage.kib || usage.kib > ((4096ull-20) << 10)) return -1;
  const auto& owner = table[start.anchor];
  if (!owner.used || owner.exited || owner.pid != start.pid || owner.host_pid != start.host ||
      !start.birth || owner.start_ticks != start.birth || (audit && owner.audit.load() != audit)) return -1;
  for (const auto& p : table)
    if (p.used && !p.exited && (p.gui_client ||
        (!rendering && !std::strcmp(p.path,"/System/Library/CoreServices/Dock.app/Contents/MacOS/Dock")))) return -1;
  for (unsigned i=first; i<first+count; ++i) if (!table[i].used) return int(i);
  return -1;
}

// launchd may publish a fork before its child has read its own start ticks.
// Revisit only this fork under the process table lock. Never slide the login
// clock forward on retry or attach to a replacement in the same slot.
struct PendingLogin {
  int slot = -1;
  int32_t pid = 0;
  int32_t host = 0;
  uint64_t at = 0;

  template<class Process, std::size_t N, class Bootstrap>
  bool reconcile(const Process (&table)[N], Bootstrap& startup, uint64_t now) {
    if (slot < 0 || !now || now < at) return false;
    if (startup.started || !at || now - at >= retry_ns || std::size_t(slot) >= N ||
        pid <= 1 || host <= 0) {
      slot = -1;
      return false;
    }
    const auto& child = table[slot];
    if (!child.used || child.exited || child.pid != pid || child.host_pid != host) {
      slot = -1;
      return false;
    }
    if (!child.start_ticks) return false;
    startup.begin(table,slot,pid,at);
    slot = -1;
    return startup.started != 0;
  }
};

constexpr auto finder_path = "/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder";

// LaunchServices may need an unscoped XPC job before launchd has created
// application.*. At that point there is no application PID to sponsor a
// retry. Observe only final refusals, including those before any input.
// A periodic job must not become interactive just because someone clicked.
struct DesktopRetry {
  static constexpr uint64_t second = 1000000000ull;
  static constexpr unsigned cost_mib = 96;
  struct Request {
    uint64_t first{}, last{}, action{};
    char label[128]{};
  } pending[64]{};
  uint64_t last_grant{};
  int slot = -1, pid{};

  bool retry(const char* label, uint64_t now, uint64_t action) {
    if (!now || !label || std::strncmp(label,"com.apple.",10)) return false;
    const auto n = strnlen(label,sizeof pending[0].label);
    if (n<=10 || n==sizeof pending[0].label) return false;
    Request* free = nullptr;
    for (auto& r : pending) {
      if (r.last>now) return false;
      if (!r.last || now-r.last>40*second) {
        if (!free) free=&r;
        continue;
      }
      if (std::strcmp(r.label,label)) continue;
      r.last=now;
      if (!r.action || now-r.first<400000000ull) return false;
      // Consume the first distinct retry. Do not turn a one-second poll
      // or a later click on the desktop into a ten-second launchd retry.
      r.action=0;
      return now-r.first>=9*second && now-r.first<=15*second;
    }
    if (free) {
      const bool recent = action && action<=now && now-action<2*second &&
                          action>last_grant;
      free->first=free->last=now;
      free->action=recent ? action : 0;
      std::memcpy(free->label,label,n+1);
    }
    return false;
  }

  // Only a spare ordinary position, never a web, GUI, or terminal slot.
  // Preserve the launch burst, one free ordinary position and the full
  // host margin. An executing proxy carries the normal agent reservation.
  template<class Process, std::size_t N, class Usage>
  bool fits(const Process (&table)[N], const Usage& u, unsigned ordinary,
            uint64_t now, uint64_t checked, unsigned spare) const {
    if (!checked || checked>now || now-checked>=500000000ull || spare!=640 ||
        !u.newest_ns || now<u.newest_ns || now-u.newest_ns>=2*second ||
        !u.live || u.live!=u.measured || ordinary<=8 || u.live>=ordinary-8 ||
        u.pending_kib || !u.kib || u.kib>((3072ull-cost_mib)<<10) ||
        (last_grant && (now<last_grant || now-last_grant<15*second))) return false;
    if (std::size_t(slot)<N && table[slot].used && !table[slot].exited &&
        table[slot].pid==pid) return false;
    bool finder=false, dock=false;
    for (const auto& p : table) {
      if (!p.used || p.exited) continue;
      if (p.gui_client || p.content_worker) return false;
      if (!p.desktop_shell || p.host_pid<=1 || !p.start_ticks || p.cred.euid!=501) continue;
      if (!std::strcmp(p.path,finder_path)) finder=true;
      if (!std::strcmp(p.path,"/System/Library/CoreServices/Dock.app/Contents/MacOS/Dock")) dock=true;
    }
    return finder && dock;
  }
};

// Finder can be running while the first WindowManager job is still the
// original xpcproxy. Observe this one launchd child under the process lock.
// A later launch, exec, client or desktop permanently closes the window.
struct WindowHandoff {
  int slot=-1, pid{}, host{};
  uint64_t since{}, birth{}, unchanged{};
  unsigned step{};
  bool closed{};
  void arm(const char* job,int pos,int child,uint64_t stamp) {
    if (!job || std::strcmp(job,"com.apple.WindowManager.agent") || !stamp || closed) return;
    if (slot>=0 || pos<0 || child<=1) { closed=true; return; }
    slot=pos;
    pid=child;
    since=stamp;
  }
  template<class Process,std::size_t N>
  bool observe(const Process (&table)[N],uint64_t now) {
    if (closed || std::size_t(slot)>=N || now<since) return false;
    auto stop=[&] { closed=true; return false; };
    const auto& p=table[slot];
    if (now-since>=retry_ns || !p.used || p.exited || p.ppid!=1 || p.pid!=pid ||
        p.proxy_since!=since || p.execs.load() || std::strcmp(p.path,"/usr/libexec/xpcproxy"))
      return stop();
    if (!host && p.host_pid>1 && p.start_ticks) { host=p.host_pid; birth=p.start_ticks; }
    if (!host) return false;
    if (host!=p.host_pid || birth!=p.start_ticks) return stop();
    const auto phase=p.proxy_step.load();
    if (phase!=step) { step=phase; unchanged=now; }
    if (step<3 || step>5 || now<unchanged || now-unchanged<45000000000ull) return false;
    bool finder=false;
    for (const auto& other:table) {
      if (!other.used || other.exited) continue;
      if (!std::strcmp(other.path,finder_path)) {
        finder=other.host_pid>1 && other.start_ticks;
      } else if (other.gui_client ||
                 !std::strcmp(other.path,"/System/Library/CoreServices/Dock.app/Contents/MacOS/Dock") ||
                 !std::strcmp(other.path,"/System/Library/CoreServices/WindowManager.app/Contents/MacOS/WindowManager"))
        return stop();
    }
    return finder;
  }
};

// Owned by launchd under the process table lock. Keep the initial
// LaunchServices registration window even without an Aqua domain. Once
// Finder is live, restarting it must not reopen the background allowance.
struct BootstrapCredit {
  bool closed = false;
  template<class Process, std::size_t N>
  bool allow(const Process (&table)[N], unsigned live, unsigned ordinary,
             bool anchored, bool scoped) {
    if (closed) return false;
    for (const auto& p : table)
      if (p.used && !p.exited && p.host_pid > 0 && p.start_ticks &&
          !std::strcmp(p.path, finder_path)) {
        closed = true;
        return false;
      }
    if (!anchored) return live < ordinary;
    // Retain one launch burst for the incoming interactive jobs.
    constexpr unsigned burst = 8;
    return scoped && ordinary > burst && live < ordinary - burst;
  }
};

// Called under the process table lock, only for launchd XPC requests on
// the local desktop. Never carry startup credit into an interactive session.
template<class Process, std::size_t N>
bool active(const Process (&table)[N], uint64_t anchor, uint64_t now) {
  if (!anchor || now < anchor || now - anchor >= retry_ns) return false;
  bool updating = false;
  for (const auto& p : table) {
    if (!p.used || p.exited || p.host_pid <= 0 || !p.start_ticks) continue;
    if (!std::strcmp(p.path, finder_path)) return false;
    if (!std::strcmp(p.path, "/System/Library/CoreServices/UserAccountUpdater")) updating = true;
  }
  return updating;
}

// A fresh Aqua session can stay in on-demand-only mode, despite services
// getting slots. Require repeated denials while account setup is still live.
// Never interrupt an application, the shell or a completed desktop.
struct LoginStall {
  uint64_t since = 0;
  unsigned denied = 0;
  bool sent = false;
  template<class Process, std::size_t N>
  bool observe(const Process (&table)[N], uint64_t anchor, uint64_t now) {
    if (sent || !active(table,anchor,now)) return false;
    for (const auto& p : table) {
      if (!p.used || p.exited) continue;
      if (p.gui_client || !std::strcmp(p.path,"/System/Library/CoreServices/Dock.app/Contents/MacOS/Dock") ||
          !std::strcmp(p.path,"/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder")) return false;
    }
    if (!since) since = now;
    ++denied;
    return denied >= 16 && now >= since && now - since >= 45000000000ull &&
           now - anchor >= 60000000000ull;
  }
};

template<class Usage>
bool fits(const Usage& usage, unsigned limit) {
  // The normal estimator also charges 20 MiB to a newly allocated slot.
  // Leave the trial, foreground, WebKit and terminal reserves intact.
  return usage.live && usage.live < limit && usage.measured <= usage.live &&
         usage.measured * 2 >= usage.live && usage.kib &&
         usage.kib <= (3564ull << 10);
}

struct LoginClients {
  // The account agent polls at 3 s (neither the 1 s nor 10 s timer).
  // Its previous session and the loginwindow instance of the menu helper
  // are not available to the newly created user session.
  uint64_t last[2]{};
  bool request(const char* label, uint64_t now) {
    if (!label || !now) return false;
    unsigned i;
    if (!std::strcmp(label,"com.apple.appleaccountd")) i = 0;
    else if (!std::strcmp(label,"com.apple.SetStoreUpdateService")) i = 1;
    else return false;
    if (last[i] && (now < last[i] || now - last[i] < 9000000000ull)) return false;
    last[i] = now;
    return true;
  }
};

// live includes processes outside the ordinary pool. Under the same lock as
// allocation, count actual vacancies instead of treating live as a slot index.
// Above the original retry budget require good samples and leave a vacancy
// for a request from a running client. Never borrow from the reserved pools.
template<class Usage, class Process, std::size_t N>
bool retry_fits(const Usage& usage, const Process (&table)[N], unsigned limit, bool scoped) {
  if (!usage.live || usage.live > N || !usage.kib || usage.measured > usage.live ||
      usage.measured * 2 < usage.live || limit > N) return false;
  const bool extra = usage.live >= limit || usage.kib > (3820ull << 10);
  if (extra && (usage.measured * 10 < usage.live * 9 ||
                usage.kib > ((4096ull - 20) << 10))) return false;
  unsigned needed = extra && !scoped ? 2 : 1;
  for (unsigned i = 0; i < limit; ++i)
    if (!table[i].used && !--needed) return true;
  return false;
}

template<class Slow, class Fast>
struct RetryWindow {
  Slow slow{};
  Fast fast{};
  uint64_t last = 0;
  bool request(const char* label, uint64_t scope, uint64_t now, bool eligible) {
    if (!label || std::strncmp(label, "com.apple.", 10) || !now || now < last) return false;
    const bool waited = slow.retried(label, scope, now);
    const bool frequent = fast.repeated(label, now, scope);
    if (!eligible || (!waited && !frequent) || (last && now - last < 1000000000ull)) return false;
    last = now;
    return true;
  }
};
// Only affects the splash screen. The user can reveal scanout at any
// time. Finder, the background and Dock may start in any order, and a
// missing helper log must never keep a usable desktop hidden forever.
struct Splash {
  int64_t finder_ms = 0;
  int64_t backdrop_ms = 0;
  int64_t dock_ms = 0;
  int64_t overlay_ms = 0;
  uint64_t initial_swap = 0;
  uint32_t initial_readback = 0;
  bool sampled_fallback = false;
  bool revealed = false;
  bool custom = false;
  bool server_seen = false;
  bool server_down = false;
  // launchd can replace WindowServer without changing the host child.
  // Discard the old GUI's readiness, but leave the new login screen usable.
  void observe_server(std::string_view line) {
    if (line.starts_with("ikernel: pid ") &&
        line.find(" (/System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer) exits, status ") != line.npos) {
      *this = {};
      server_down = true;
    } else if (line.starts_with("exec /System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer: dyld ")) {
      if (server_seen || server_down) *this = {};
      server_seen = true;
    }
  }
  void observe(std::string_view line, int64_t now) {
    if (server_down) return;
    if (!finder_ms && line.find("exec /System/Library/CoreServices/Finder.app/Contents/MacOS/Finder: dyld ") != std::string_view::npos)
      finder_ms = now;
    // desktop_text first runs from the timer installed after [window display].
    // An exec event alone can precede the first AppKit run-loop turn by 30 s.
    if (!backdrop_ms && line.find("macOS PTY input method ready /Library/mine-desktop-backdrop uid 501") != std::string_view::npos)
      backdrop_ms = now;
    // The process can start long before its compositor window is on screen.
    if (line == "macOS desktop dock custom") custom = true;
    if (!overlay_ms && line == "macOS desktop dock overlay") overlay_ms = now;
    if (!dock_ms && (line == "macOS desktop dock window" || line == "macOS desktop dock overlay"))
      dock_ms = now;
  }
  bool pending() const { return !finder_ms || !backdrop_ms || (!overlay_ms && !custom); }
  bool before_desktop(int64_t now,uint64_t swaps,uint32_t readbacks) const {
    return server_seen && !server_down && !revealed && !custom && !dock_ms && !overlay_ms &&
           !backdrop_ms && finder_ms>0 && now>=finder_ms && now-finder_ms<75000 &&
           swaps<=2 && readbacks<=2;
  }
  // One successful swap can be followed by a stalled readback while a
  // desktop pipeline compiles. Only credit the currently visible path.
  // Once revealed, ordinary panel switches must not bring back the splash.
  bool waiting(int64_t now, uint64_t swap = 0, bool direct = true,
               uint32_t readback = 0, uint64_t failed_at = 0, bool compiling = false) {
    if (revealed || !finder_ms || now < finder_ms) return false;
    auto latest = finder_ms > backdrop_ms ? finder_ms : backdrop_ms;
    if (overlay_ms > latest) latest = overlay_ms;
    if (now - finder_ms < 75000) {
      if (pending() || now - latest < 1500) return true;
      if (compiling) {
        // Hold the boot overlay while first-run graphics pipelines are still
        // compiling or prewarming so the desktop is interactive once revealed.
        initial_swap = swap;
        initial_readback = readback;
        sampled_fallback = false;
        return true;
      }
      // No native swap in a readback-only session. The view itself waits
      // for its first PixelMap. Preserve the deadline for static desktops.
      if ((initial_swap || swap) && now - latest < 30000) {
        if (direct && swap != failed_at) {
          if (swap <= initial_swap) return true;
        } else if (!sampled_fallback || swap != initial_swap) {
          sampled_fallback = true;
          initial_swap = swap;
          initial_readback = readback;
          return true;
        } else if (readback == initial_readback) {
          return true;
        }
      }
    }
    revealed = true;
    return false;
  }
};
}  // namespace idroid::preview_login
