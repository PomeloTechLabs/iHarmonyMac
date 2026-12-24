// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "mac_pressure.h"
#include <cstdint>
#include <cstring>

namespace idroid::provider_dependency {
// A system-domain job can be a prerequisite of a user-domain provider.
// They don't share a coalition. Only use a measured edge from the guest
// MachServices catalog. This never starts a service or supplies a reply.
struct Edge { const char *job, *provider; };
inline constexpr Edge edges[]={
  {"com.apple.assetsubscriptiond",
   "/System/Library/PrivateFrameworks/DeviceCheckInternal.framework/devicecheckd"},
};
inline const Edge* find(int parent,const char* path,const char* label) {
  if (parent!=1 || !path || strcmp(path,"/usr/libexec/xpcproxy") || !label) return nullptr;
  for (const auto& edge:edges) if (!strcmp(label,edge.job)) return &edge;
  return nullptr;
}

// Use a free ordinary slot only. Keep 128 MiB below the 4 GiB desktop
// pressure boundary, require complete sampling and keep the shell's last
// hole. A failed fork or repeated launch cannot extend the owner's window.
struct Window {
  int32_t last_owner{};
  template<class Process, class Usage, unsigned N>
  int claim(const Edge& edge,const Process (&table)[N],const Process* app,
            int ordinary,bool room,const Usage& usage) {
    if (!app || !app->used || app->exited || !app->gui_client || app->pid<=1 ||
        app->pid<=last_owner || app->host_pid<=0 || !app->start_ticks ||
        app->cred.euid!=501 || !room || ordinary<0 || unsigned(ordinary)>=N ||
        table[ordinary].used || !usage.live || usage.measured!=usage.live ||
        !usage.kib || usage.kib>=(4096ull-128)*1024 + pressure::DesktopUsage::extra_ceiling_kib()) return -1;
    const auto audit=app->audit.load();
    if (!audit) return -1;
    for (const auto& p:table) {
      if (!p.used || p.exited || p.ppid!=1 || !p.desktop_provider || p.gui_client ||
          p.pid<=1 || p.pid==app->pid || p.host_pid<=0 || !p.start_ticks ||
          p.cred.euid!=app->cred.euid || p.audit.load()!=audit ||
          p.execs.load()!=1 || strcmp(p.path,edge.provider)) continue;
      last_owner=app->pid;
      return ordinary;
    }
    return -1;
  }
};
} // namespace idroid::provider_dependency
