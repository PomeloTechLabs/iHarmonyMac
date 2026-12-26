// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>
#include "mac_pressure.h"

namespace idroid::system_jobs {
inline constexpr std::string_view settings_app=
    "/System/Applications/System Settings.app/Contents/MacOS/System Settings";
inline constexpr std::string_view account_app=
    "/System/Library/ExtensionKit/Extensions/AppleIDSettings.appex/Contents/MacOS/AppleIDSettings";

// Original 26B131 jobs only. These numbers are also the diagnostic ABI.
constexpr unsigned account_job(std::string_view label) {
  return label=="com.apple.akd" ? 1 :
         label=="com.apple.appleaccountd" ? 2 :
         label=="com.apple.ak.auth.authKitUIMacService" ? 3 :
         label=="com.apple.appleidsetupd" ? 4 :
         label=="com.apple.cdpd" ? 5 :
         label=="com.apple.amsaccountsd" ? 6 :
         label=="com.apple.adid" ? 7 :
         label=="com.apple.ctkd" ? 8 :
         label=="com.apple.followupd" ? 9 :
         label=="com.apple.biometrickitd" ? 10 : 0;
}
inline constexpr unsigned last_account_job=10;
// Observe the system biometric service separately. Only the original
// nine helpers may use Settings' foreground launch budget.
inline constexpr unsigned last_settings_helper=9;

// Diagnostic-only launchd requests. These numbers never enter account_room.
// Keep the two CoreAuthentication launch domains distinct even though both
// use the same executable. The list is independent of Mach wait roles.
inline constexpr std::string_view probe_jobs[]={
  "com.apple.SetStoreUpdateService", "com.apple.CoreAuthentication.agent",
  "com.apple.CoreAuthentication.daemon", "com.apple.LocalAuthentication.UIAgent",
  "com.apple.LocalAuthentication.userauthd", "com.apple.mobileactivationd",
  "com.apple.identityservicesd", "com.apple.imagent", "com.apple.apsd",
  "com.apple.applekeystored", "com.apple.appleaccounttransparencyd",
  "com.apple.accountsd", "com.apple.devicecheckd", "com.apple.amsengagementd",
  "com.apple.storeaccountd", "com.apple.AuthenticationServicesCore.AuthenticationServicesAgent",
  "com.apple.AppSSOAgent", "com.apple.secd", "com.apple.cloudd", "com.apple.trustd",
  "com.apple.ViewBridgeAuxiliary", "com.apple.pluginkit.pkd", "com.apple.linkd",
  "com.apple.cfprefsd.xpc.agent", "com.apple.distnoted.xpc.agent", "com.apple.trustd.agent",
  "com.apple.nsurlsessiond", "com.apple.AppSSODaemon", "com.apple.familycircled",
  "com.apple.itunescloudd", "com.apple.storekitagent"
};
inline constexpr unsigned probe_count=last_account_job+std::size(probe_jobs);
constexpr unsigned account_probe(std::string_view label) {
  if (auto n=account_job(label)) return n;
  for (unsigned i=0;i<std::size(probe_jobs);++i)
    if (label==probe_jobs[i]) return last_account_job+1+i;
  return 0;
}

// An XPC helper can have a distinct resource group from its window.
// Report only a matching pair of live groups, regardless of current focus.
// Never infer a caller or grant a slot from this observation.
template<class Process,size_t N>
unsigned settings_owner(const Process (&table)[N],const uint64_t* ids) {
  if (!ids || ids[0]<=2 || ids[1]<=2) return 0;
  unsigned owner=0;
  for (const auto& p:table) {
    if (!p.used || p.exited || p.pid<=1 || p.ppid!=1 || p.host_pid<=0 || !p.start_ticks ||
        p.cred.euid!=501 || p.coalition[0]!=ids[0] || p.coalition[1]!=ids[1]) continue;
    if (p.gui_client && settings_app==p.path) owner|=1;
    if (!p.gui_client && account_app==p.path) owner|=2;
  }
  return owner;
}

template<class Process>
bool settings_front(const Process* app,uint64_t seen,uint64_t now) {
  return app && app->used && !app->exited && app->gui_client && app->pid>1 &&
         app->host_pid>0 && app->start_ticks && app->ppid==1 && app->cred.euid==501 &&
         seen && seen<=now && now-seen<=1000000000ull && settings_app==app->path;
}

// An Aqua extension can wait on a shared service without a queued
// handshake from the Settings GUI itself. Its resource ID is distinct
// but it must belong to this window's jetsam group and the same user.
template<class Process,size_t N>
bool has_account_pane(const Process& app,const Process (&table)[N],uint64_t resource=0) {
  if (app.coalition[1]<=2) return false;
  for (const auto& p:table) {
    if (p.used && !p.exited && !p.gui_client && p.pid>1 && p.ppid==1 && p.host_pid>0 && p.start_ticks &&
        p.cred.euid==app.cred.euid && p.coalition[0]>2 && (!resource || p.coalition[0]==resource) &&
        p.coalition[1]==app.coalition[1] &&
        account_app==p.path) return true;
  }
  return false;
}

// SetStoreUpdateService runs in its client's own resource coalition.
template<class Process,size_t N>
bool settings_group(const Process& app,const Process (&table)[N],const uint64_t* ids) {
  if (!ids || ids[0]<=2 || ids[1]<=2 || ids[1]!=app.coalition[1]) return false;
  return ids[0]==app.coalition[0] || has_account_pane(app,table,ids[0]);
}

// These additional agents can already be retrying in the background.
// Require a live Apple ID extension, an ordinary slot, and enough room
// for another 128 MiB of GUI work in addition to the actual charge.
template<class Process,size_t N,class Fits>
bool account_room(unsigned kind,const Process* app,const Process (&table)[N],Fits fits) {
  if (!kind || kind>last_settings_helper || !app) return false;
  if (kind<=5) return fits(96);
  return has_account_pane(*app,table) && fits(96+128);
}

// On Pro S, a single xpcproxy that never left its first image stopped
// self-reporting after dyld setup. total() still charges it as unknown.
// Match the exact lifetime and charge an additional 128 MiB for it on
// both ledgers. A new image, other missing task or stale desktop fails.
template<class Process,size_t N,class Ledger>
bool settings_budget(const Process (&table)[N],const Ledger& ledger,
                     const typename Ledger::Total& u,uint64_t now,unsigned spare,unsigned cost) {
  if (!u.newest_ns || now<u.newest_ns || now-u.newest_ns>=2000000000ull ||
      !cost || cost>640 || spare>640) return false;
  const pressure::DesktopUsage usage{u.kib,u.measured,u.live,u.pending_kib};
  if (u.live==u.measured) return usage.fits_launch(spare,cost);
  if (u.live!=u.measured+1 || u.gap!=Ledger::Gap::expired || u.gap_pid<=1 || u.gap_host<=0 ||
      !usage.fits_launch(spare,cost+128,1)) return false;
  for (size_t i=0;i<N;++i) {
    const auto& p=table[i];
    if (!p.used || p.exited || p.pid!=u.gap_pid || p.host_pid!=u.gap_host) continue;
    return p.ppid==1 && p.start_ticks && !p.task_gone && !p.gui_client && !p.content_worker &&
           !p.execs.load() && p.proxy_step.load()==4 && std::string_view(p.path)=="/usr/libexec/xpcproxy" &&
           ledger.gap(i,p,now)==Ledger::Gap::expired && ledger.data[i].kib &&
           ledger.data[i].kib<=(32ull<<10);
  }
  return false;
}

// Only the XML plist subset used by system ExtensionKit manifests. No entity
// expansion, external resources or substring matching inside nested metadata.
class SettingsManifest {
  using View = std::string_view;
  View xml, identifier, point, package, executable;
  enum Scope { Root, Attributes, Settings, Other };
  bool attributes = false;
  bool settings = false, ambiguous = false;
  unsigned seen = 0, discovery = 0;

  void trim() {
    const auto n = xml.find_first_not_of(" \t\n\r");
    xml.remove_prefix(n == View::npos ? xml.size() : n);
  }
  bool take(View tag) {
    trim();
    if (!xml.starts_with(tag)) return false;
    xml.remove_prefix(tag.size());
    return true;
  }
  bool text(View close, View& value) {
    const auto n = xml.find('<');
    if (n == View::npos || !xml.substr(n).starts_with(close)) return false;
    value = xml.substr(0, n);
    xml.remove_prefix(n + close.size());
    return true;
  }
  bool value(unsigned depth) {
    if (depth > 24) return false;
    if (take("<dict>")) return dictionary(Other, depth);
    if (take("<array>")) {
      while (!take("</array>")) if (!value(depth + 1)) return false;
      return true;
    }
    if (take("<true/>") || take("<false/>") || take("<dict/>") || take("<array/>") ||
        take("<string/>") || take("<data/>")) return true;
    View ignored;
    if (take("<string>")) return text("</string>", ignored);
    if (take("<integer>")) return text("</integer>", ignored);
    if (take("<real>")) return text("</real>", ignored);
    if (take("<data>")) return text("</data>", ignored);
    if (take("<date>")) return text("</date>", ignored);
    return false;
  }
  bool dictionary(Scope scope, unsigned depth) {
    while (!take("</dict>")) {
      View key;
      if (!take("<key>") || !text("</key>", key)) return false;
      View* field = nullptr;
      if (scope == Root && key == "CFBundleIdentifier") field = &identifier;
      if (scope == Root && key == "CFBundlePackageType") field = &package;
      if (scope == Root && key == "CFBundleExecutable") field = &executable;
      if (scope == Attributes && key == "EXExtensionPointIdentifier") field = &point;
      if (field) {
        if (field->data() || !take("<string>") || !text("</string>", *field)) return false;
      } else if (scope == Root && key == "EXAppExtensionAttributes") {
        if (attributes || !take("<dict>") || !dictionary(Attributes, depth+1)) return false;
        attributes = true;
      } else if (scope == Attributes && key == "SettingsExtensionAttributes") {
        if (settings) ambiguous = true;
        settings = true;
        if (take("<dict>")) {
          if (!dictionary(Settings, depth+1)) return false;
        } else if (!value(depth+1)) return false;
      } else if (scope == Settings && (key == "hasPersonalities" || key == "providesAvailabilityCheck")) {
        const unsigned bit = key == "hasPersonalities" ? 1 : 2;
        if (seen & bit) ambiguous = true;
        seen |= bit;
        if (take("<true/>")) discovery |= bit;
        else if (!take("<false/>")) {
          ambiguous = true;
          if (!value(depth+1)) return false;
        }
      } else if (!value(depth+1)) return false;
    }
    return true;
  }
public:
  explicit SettingsManifest(View bytes) : xml(bytes) {}
  bool advertises_discovery() const { return !ambiguous && discovery; }
  template<class CheckDefault> View parse(CheckDefault check_default) {
    if (xml.size() > 65536 || xml.find('\0') != View::npos) return {};
    if (take("<?xml ")) {
      const auto end = xml.find("?>");
      if (end == View::npos || xml.find('<') < end) return {};
      xml.remove_prefix(end+2);
    }
    if (take("<!DOCTYPE plist ")) {
      const auto end = xml.find('>');
      if (end == View::npos || xml.find_first_of("<[") < end) return {};
      xml.remove_prefix(end+1);
    }
    if (!take("<plist version=\"1.0\">") || !take("<dict>") || !dictionary(Root,0) ||
        !take("</plist>") || xml.find_first_not_of(" \t\n\r") != View::npos ||
        point != "com.apple.Settings.extension.ui" || !identifier.starts_with("com.apple.") ||
        identifier.size() <= 10 || identifier.back() == '.' || identifier.find("..") != View::npos ||
        identifier.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-")
            != View::npos) return {};
    // Only a bundle omitting both fields may use the conventional executable.
    // In particular, an empty or contradictory explicit type is not a default.
    if (package != "XPC!" && (package.data() || executable.data() || !check_default())) return {};
    return identifier;
  }
};

// Populated once before the first fork. No file I/O, heap allocation or
// temporary guest pointers in the process-table critical section.
struct SettingsPanes {
  static constexpr size_t capacity = 96;
  std::array<std::array<char,128>,capacity> labels{};
  std::array<bool,capacity> discovery{};
  size_t count = 0;
  const char* find(const char* label) const {
    if (!label) return nullptr;
    for (size_t i=0; i<count; ++i)
      if (!std::strcmp(labels[i].data(),label)) return labels[i].data();
    return nullptr;
  }
  bool add(std::string_view xml) {
    return add(xml, [] { return false; });
  }
  template<class CheckDefault> bool add(std::string_view xml, CheckDefault check_default) {
    SettingsManifest manifest(xml);
    const auto label = manifest.parse(check_default);
    if (label.empty() || label.size() >= labels[0].size() || count == labels.size()) return false;
    for (size_t i=0; i<count; ++i) if (label == labels[i].data()) return false;
    discovery[count] = manifest.advertises_discovery();
    std::memcpy(labels[count++].data(),label.data(),label.size());
    return true;
  }
};
inline SettingsPanes settings_panes;

// launchd holds the process lock. Keep the first pane interactive. Only
// pace the *initial* fan-out of availability/personality queries once a
// pane of this same Settings launch is running. A capability alone does
// not establish that a request is speculative. Never renew on a retry.
struct SettingsDiscovery {
  int32_t owner{};
  uint64_t birth{};
  std::array<bool,SettingsPanes::capacity> requested{};
  unsigned delayed{};

  template<class Process, size_t N, class Demand, class Clients, class Usage>
  bool defer(const SettingsPanes& catalog, const char* label, const Process (&table)[N],
             const Demand& demand, const Clients& clients, int32_t pid, uint64_t now,
             const Usage& usage,bool preserve_window=false) {
    if (pid<=1 || pid<owner || !now || !label) return false;
    size_t i=0;
    while (i<catalog.count && label!=catalog.labels[i].data()) ++i;
    if (i==catalog.count || !catalog.discovery[i]) return false;
    // Settings presents sign-in from the sidebar during the initial
    // availability sweep. ExtensionKit can drop the presentation on
    // EAGAIN. Leave the normal slot and pressure checks in charge.
    if (std::string_view(label)=="com.apple.systempreferences.AppleIDSettings") return false;
    for (const auto& launch:demand.recent) {
      if (launch.pid!=pid || size_t(launch.slot)>=N || !launch.time || now<launch.time ||
          now-launch.time>=5000000000ull) continue;
      const auto& app=table[launch.slot];
      if (!app.used || app.exited || !app.gui_client || app.pid!=pid ||
          app.host_pid<=0 || !app.start_ticks || app.cred.euid!=501 ||
          settings_app!=app.path)
        return false;
      if (owner!=pid) {
        owner=pid;
        birth=app.start_ticks;
        requested={};
        delayed=0;
      }
      if (app.start_ticks!=birth || requested[i]) return false;
      requested[i]=true;
      const auto& pane=clients.pane;
      if (delayed>=6 || clients.pane_owner!=pid || pane.pid<=1 || size_t(pane.slot)>=N ||
          pane.time<launch.time ||
          now<pane.time || !usage.live || usage.measured>usage.live ||
          usage.measured*5<usage.live*4 || (!preserve_window && usage.kib<(4096ull<<10))) return false;
      const auto& previous=table[pane.slot];
      if (!previous.used || previous.exited || previous.pid!=pane.pid ||
          previous.host_pid<=0 || !previous.start_ticks || previous.cred.euid!=app.cred.euid ||
          previous.execs.load()!=1 || previous.gui_client || previous.ppid!=1) return false;
      ++delayed;
      return true;
    }
    return false;
  }
};
}  // namespace idroid::system_jobs
