// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <iterator>
#include <type_traits>
#include <string_view>
#include "mac_local_services.h"
#include "mac_apps.h"
#include "mac_pressure.h"
#include "mac_task_memory.h"

namespace idroid::pane_dependency {
// SetStoreUpdateService is a separate XPC job in every client's domain.
// Do not consume the last ordinary positions with copies while the 24 GiB
// desktop lacks expansion room. Existing instances and other jobs keep
// running. A normal launchd retry rechecks both pressure and live owners.
template<class Process, size_t N>
bool defer_store_update(const Process (&table)[N], const pressure::DesktopUsage& u,
                        uint64_t now, bool expand) {
  if (expand || pressure::runtime_tier().floor_kib!=(3584ull<<10) ||
      !u.newest_ns || now<u.newest_ns || now-u.newest_ns>=2000000000ull ||
      u.measured<148 || u.measured_kib()<(2560ull<<10)) return false;
  unsigned copies=0;
  for (const auto& p:table)
    if (p.used && !p.exited && p.store_update && p.execs.load()<=1 && ++copies==2) return true;
  return false;
}

// On 26B131 the first use of an app data container can synchronously
// require the per-user migration daemon before AppKit or WebKit starts.
// Only pace an existing PID 1 request. The original job owns the migration.
struct ContainerLaunch {
  static constexpr std::string_view job="com.apple.ContainerMigrationService";
  static constexpr unsigned mib=96;
  uint64_t last{};
  template<class Process, size_t N, class Demand, class Ledger>
  int claim(const Process (&table)[N], const Demand& demand, const Ledger& ledger,
            pressure::DesktopUsage usage, uint64_t now, unsigned spare,
            int ordinary, int loan) {
    if (!now || (last && (now<last || now-last<Demand::interval)) ||
        !spare || spare>640 || !usage.live || usage.live>178+pressure::DesktopUsage::extra_slots() ||
        usage.measured>usage.live ||
        usage.live-usage.measured>2) return -1;
    bool launching=false;
    for (const auto& entry:demand.recent) {
      if (!entry.time || entry.time>now || now-entry.time>Demand::interval ||
          entry.pid<=1 || size_t(entry.slot)>=N) continue;
      const auto& p=table[entry.slot];
      if (p.used && !p.exited && p.gui_client && p.pid==entry.pid && p.ppid==1 &&
          p.host_pid>0 && p.start_ticks && p.cred.euid==501 &&
          Demand::application_image(p.path)) { launching=true; break; }
    }
    if (!launching) return -1;
    // An idle shell or a GUI waiting inside XPC can stop self-reporting.
    // Only tolerate an expired sample from the same small task. Retain
    // the unknown charge and budget a further 128 MiB for each gap.
    unsigned expired=0;
    for (size_t i=0;i<N;++i) {
      const auto& p=table[i];
      if (!p.used || p.exited) continue;
      if (std::string_view(p.path)=="/usr/libexec/ContainerMigrationService") return -1;
      const auto gap=ledger.gap(i,p,now);
      if (gap==Ledger::Gap::none) continue;
      if (gap!=Ledger::Gap::expired || ledger.data[i].kib>(128ull<<10)) return -1;
      ++expired;
    }
    if (expired!=usage.live-usage.measured ||
        !usage.fits_launch(spare,mib+128+128*expired,expired)) return -1;
    const int slot=ordinary>=0 ? ordinary : loan;
    if (size_t(slot)>=N || table[slot].used) return -1;
    last=now;
    return slot;
  }
};
inline constexpr std::string_view system_apps="/System/Applications/";
inline constexpr std::string_view control_center=
    "/System/Library/CoreServices/ControlCenter.app/Contents/MacOS/ControlCenter";
inline constexpr std::string_view finder=
    "/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder";
inline constexpr std::string_view activity_monitor=
    "/System/Applications/Utilities/Activity Monitor.app/Contents/MacOS/Activity Monitor";
inline constexpr std::string_view maps_app="/System/Applications/Maps.app/Contents/MacOS/Maps";
inline constexpr std::string_view chess_app="/System/Applications/Chess.app/Contents/MacOS/Chess";
inline constexpr std::string_view phone_app="/System/Applications/Phone.app/Contents/MacOS/Phone";
inline constexpr std::string_view facetime_app="/System/Applications/FaceTime.app/Contents/MacOS/FaceTime";
constexpr bool game_or_call_client(Service kind, std::string_view image) {
  return kind==CallHistory ? (image==phone_app || image==facetime_app) :
         (kind==ChessPolicy || kind==ChessGame) && image==chess_app;
}
inline constexpr std::string_view calendar_app="/System/Applications/Calendar.app/Contents/MacOS/Calendar";
inline constexpr std::string_view calendar_agent=
    "/System/Library/PrivateFrameworks/CalendarDaemon.framework/Support/calaccessd";
inline bool desktop_path(std::string_view image) {
  return image==control_center || image==finder;
}
inline bool app_path(std::string_view image) {
  return desktop_path(image) || image.starts_with(system_apps) || image.starts_with("/Applications/") ||
         image.starts_with("/System/Volumes/Data/Applications/") || image.starts_with("/Users/") ||
         image.starts_with("/System/Volumes/Data/Users/") ||
         image.starts_with("/System/Cryptexes/App/System/Applications/") ||
         image.starts_with("/System/Volumes/Preboot/Cryptexes/App/System/Applications/");
}
inline constexpr std::string_view extensions = "/System/Library/ExtensionKit/Extensions/";
inline constexpr std::string_view storage_panel =
    "/System/Library/ExtensionKit/Extensions/Storage.appex/Contents/MacOS/Storage";
inline constexpr std::string_view manager =
    "/System/Library/PrivateFrameworks/StorageManagement.framework/PlugIns/StorageManagementService";
inline constexpr std::string_view thumbnails =
    "/System/Library/Frameworks/QuickLookThumbnailing.framework/Support/com.apple.quicklook.ThumbnailsAgent";
inline Service endpoint(const uint8_t* bytes, size_t n, bool application=false,
                        std::string_view image={}) {
  if (!bytes || !n || n > 1024) return Unknown;
  std::string_view body(reinterpret_cast<const char*>(bytes), n);
  Service result = Unknown;
  while (!body.empty()) {
    auto end = body.find('\0');
    if (end == body.npos) break;
    auto name = body.substr(0,end);
    auto hit = interface_name(name);
    // Preserve the original lookup result for every other client.
    if (game_or_call(hit) && (application || !image.empty()) &&
        (!application || !game_or_call_client(hit,image))) hit=Unknown;
    if ((hit==MapsSync || hit==GeoAnalytics) && application && image!=maps_app) return Unknown;
    // Finder uses the same agent as the Storage pane at login. Only
    // Finder can sponsor its non-public lookup from a GUI process.
    // This observes the original request. No port or right is created.
    if (application && hit==Cache && name!="com.apple.cache_delete.public" && image!=finder)
      return Unknown;
    if (hit==Sysmond && application && image!=activity_monitor) return Unknown;
    if (hit && result) return Unknown;
    if (hit) result = hit;
    body.remove_prefix(end+1);
  }
  return result;
}
constexpr bool matches_client(Service kind, bool application) {
  return kind>Unknown && kind<Count && (kind==Cache || app_service(kind)==application);
}
constexpr bool route_to_app(Service kind, int32_t sender, int32_t pane) {
  return sender>1 && kind!=NamedData && (app_service(kind) || (kind==Cache && sender!=pane));
}

struct QueuedWork {
  uint64_t identity{};
  uint32_t port{}, incarnation{}, epoch{}, channel{}, generation{};
  bool operator==(const QueuedWork&) const = default;
};
struct Caller {
  int32_t pid;
  int task;
  uint32_t session;
  uint64_t bound_ns{};
  int32_t via_pid{};
  int via_task{};
  uint64_t sent_ns{};
  QueuedWork work{};
};

// Calendar contacts its local agent before opening its own connection
// to CommunicationTrust. Keep just the task identities and send time.
// Under the IPC lock, correlate one live hop with the queued handshake.
struct CalendarActivity {
  struct Hop {
    uint64_t source, target, stamp;
    int task;
    uint32_t session;
  } recent[16]{};
  unsigned cursor{};
  void sent(uint64_t source,int task,uint64_t target,uint32_t session,uint64_t now) {
    if (!source || !target || source==target || !session || !now) return;
    recent[cursor++%std::size(recent)]={source,target,now,task,session};
  }
  template<class Table>
  Caller resolve(const Table& table,Caller agent,uint64_t now) const {
    constexpr uint64_t second=1000000000ull;
    if (agent.pid<=1 || size_t(agent.task)>=std::size(table.tasks) || !agent.bound_ns ||
        now<agent.bound_ns || now-agent.bound_ns>second) return {};
    const auto& peer=table.tasks[agent.task];
    if (!peer.used || peer.pid!=agent.pid) return {};
    Caller found{};
    for (const auto& h:recent) {
      if (!h.stamp || h.target!=peer.identity || h.session!=agent.session ||
          h.stamp>agent.bound_ns || agent.bound_ns-h.stamp>2*second ||
          size_t(h.task)>=std::size(table.tasks)) continue;
      const auto& client=table.tasks[h.task];
      if (!client.used || client.identity!=h.source || client.pid<=1) continue;
      if (found.pid && found.task!=h.task) return {};
      if (h.stamp>found.sent_ns)
        found={client.pid,h.task,h.session,agent.bound_ns,agent.pid,agent.task,h.stamp};
    }
    return found;
  }
};

// Per-sender, protected by the IPC lock. A fork, another delivery or a
// moved receiver invalidates the association. No request data retained.
struct Lookup {
  uint64_t task{};
  uint32_t reply{}, epoch{}, sequence{};
  bool desktop_cache{}, desktop_local{};
  bool consume(uint64_t identity, uint32_t port, uint32_t generation, uint32_t seq) {
    if (!reply || port != reply) return false;
    reply = 0;
    return task == identity && epoch == generation && sequence == seq;
  }
};

// A process can resolve more than one interface of the same job before
// either reply arrives. Key pending requests by their one-shot reply
// ports. A collision on the same delivery has no unambiguous owner.
struct PendingLookups {
  struct Item { Service kind{}; Lookup request{}; };
  Item items[32]{};
  unsigned cursor{};
  void remember(Service kind, Lookup request) {
    if (!request.reply || !kind || kind>=Count) return;
    Item* empty=nullptr;
    for (auto& item:items) {
      const auto& prev=item.request;
      if (!prev.reply && !empty) empty=&item;
      if (prev.reply!=request.reply) continue;
      if (prev.task==request.task && prev.epoch==request.epoch && prev.sequence==request.sequence)
        kind=Unknown;
      item={kind,request};
      return;
    }
    if (!empty) empty=&items[cursor++%std::size(items)];
    *empty={kind,request};
  }
  Item consume(uint64_t task,uint32_t port,uint32_t epoch,uint32_t sequence) {
    for (auto& item:items) {
      if (!item.request.consume(task,port,epoch,sequence)) continue;
      return item;
    }
    return {};
  }
};

// Shared, under the IPC lock. Require a send right from launchd and an
// actual queued XPC handshake from the same live task on that endpoint.
inline constexpr uint64_t desktop_cache_ns=20500000000ull;
struct Binding {
  uint64_t identity;
  int task;
  uint32_t port, incarnation, epoch;
  uint64_t bound_ns;
  bool desktop_cache{}, desktop_local{}, rechecked{};
  // Called under the IPC lock. A false return means the visitor stopped
  // early or the bounded scan could not establish uniqueness.
  template<class Table,class Visit>
  bool handshakes(const Table& table, int launchd, Visit visit) const {
    if (!identity || task < 0 || size_t(task) >= std::size(table.tasks) ||
        !port || port >= std::size(table.ports)) return true;
    const auto& client = table.tasks[task];
    const auto& service = table.ports[port];
    if (!client.used || client.identity != identity || client.pid <= 1 ||
        !service.used || !service.alive || service.recv_task != launchd ||
        service.incarnation != incarnation || service.receiver_epoch != epoch) return true;
    unsigned visited = 0;
    auto* m = service.head;
    for (; m && visited++ < 32; m = m->next) {
      if (m->sender_pid != client.pid || m->sender_uid != 501 || !m->sender_asid) continue;
      for (unsigned i = 0; i < m->ndesc && i < 8; ++i) {
        const auto& d = m->descs[i];
        if ((d.type != 0 && d.type != 4) || d.right != 16 || !d.port ||
            d.port >= std::size(table.ports)) continue;
        const auto& channel = table.ports[d.port];
        if (channel.used && channel.alive && channel.recv_task == -1 &&
            channel.incarnation == d.incarnation &&
            !visit(client.pid,m->sender_asid,d,channel)) return false;
      }
    }
    return !m;
  }
  template<class Table>
  Caller queued(const Table& table, int launchd, bool require_work=false) const {
    Caller result{};
    handshakes(table,launchd,[&](int pid,uint32_t session,const auto& d,const auto& channel) {
      if (require_work && (!channel.head || channel.head->sender_pid!=pid ||
          channel.head->sender_uid!=501 || channel.head->sender_asid!=session)) return true;
      result={pid,task,session,bound_ns,0,0,0,
              require_work ? QueuedWork{identity,port,incarnation,epoch,d.port,d.incarnation}
                           : QueuedWork{}};
      return false;
    });
    return result;
  }
};

// Preserve distinct service ports (e.g. normal and interactive) for one
// task. Use free entries before evicting the oldest observation. A hash
// of the task alone also loses requests from unrelated GUI processes.
template<size_t N>
void remember_binding(Binding (&bindings)[N],Binding next) {
  auto* slot=&bindings[0];
  for (auto& item:bindings) {
    if (item.identity==next.identity && item.task==next.task && item.port==next.port) {
      slot=&item;
      break;
    }
    if (slot->identity && (!item.identity || item.bound_ns<slot->bound_ns)) slot=&item;
  }
  *slot=next;
}

// A desktop request may stay in launchd's queue after both retry ticks.
// It cannot sponsor the agent any more. Do not let that stale hint veto
// a newer GUI request for the same job. Never dequeue anything here.
template<class Table, size_t N>
Caller unique_client(const Table& table, int launchd, const Binding (&bindings)[N], uint64_t now,
                     bool require_work=false) {
  Caller result{}, deferred{};
  unsigned old_local=0;
  for (const auto& item:bindings) {
    const bool stale=item.bound_ns && now>=item.bound_ns && now-item.bound_ns>desktop_cache_ns;
    if ((item.desktop_cache || require_work) && stale) continue;
    const auto client=item.queued(table,launchd,require_work);
    if (!client.pid) continue;
    // Unlike a Cache lookup, a local desktop request can still be
    // serviced later. Yield only to a more recent, unique request.
    if (item.desktop_local && stale) {
      if (client.bound_ns>deferred.bound_ns) deferred=client;
      ++old_local;
      continue;
    }
    if (result.pid) {
      // Multiple interfaces do not represent multiple callers. Keep
      // the first deadline and never combine tasks or audit sessions.
      if (result.pid!=client.pid || result.task!=client.task || result.session!=client.session)
        return {};
      if (client.bound_ns>=result.bound_ns) continue;
    }
    result=client;
  }
  if (!result.pid) return old_local==1 ? deferred : Caller{};
  if (old_local && result.bound_ns<=deferred.bound_ns) return {};
  return result;
}

// launchd may try to spawn between a move-receive handshake and the
// first application message. Only these exact-client jobs get one
// observation of that gap. An empty channel never authorizes a launch.
constexpr bool check_first_message(Service kind) {
  return kind==MapsSync || kind==GeoAnalytics || kind==Sysmond || game_or_call(kind);
}
struct FirstMessage {
  int pid{}, task{};
  uint32_t session{}, channel_epoch{};
  uint64_t bound_ns{};
  QueuedWork link{};
  bool operator==(const FirstMessage&) const = default;
  static constexpr uint64_t fresh_ns=5000000ull;
  template<class Table,size_t N>
  static FirstMessage snapshot(const Table& table,int launchd,Binding (&bindings)[N],
                               uint64_t now,bool initial) {
    FirstMessage only{};
    Binding* owner=nullptr;
    for (auto& b:bindings) {
      if (!b.identity) continue;
      const bool complete=b.handshakes(table,launchd,[&](int pid,uint32_t session,
                                                       const auto& d,const auto& channel) {
        if (owner || b.desktop_cache || b.desktop_local || !b.bound_ns ||
            now<b.bound_ns || now-b.bound_ns>fresh_ns ||
            (initial && (b.rechecked || channel.head))) return false;
        owner=&b;
        only={pid,b.task,session,channel.receiver_epoch,b.bound_ns,
              {b.identity,b.port,b.incarnation,b.epoch,d.port,d.incarnation}};
        return true;
      });
      if (!complete) return {};
    }
    if (owner && initial) owner->rechecked=true;
    return only;
  }
  template<class Table,size_t N>
  Caller finish(const Table& table,int launchd,Binding (&bindings)[N],uint64_t now) const {
    if (!pid || snapshot(table,launchd,bindings,now,false)!=*this) return {};
    // Keep the original work check, including uid, audit session and
    // both port generations. Never transfer a wait to a new binding.
    const auto client=unique_client(table,launchd,bindings,now,true);
    if (client.pid!=pid || client.task!=task || client.session!=session ||
        client.bound_ns!=bound_ns || client.work!=link) return {};
    return client;
  }
};

constexpr bool retry_local(Service kind) {
  return kind==Calendar || kind==Timers || kind==Reminders || kind==CommunicationTrust;
}
// A name lookup or a bare handshake is not pending client work. Capture
// the exact channel only for the selected direct application request.
template<class Table, size_t N>
Caller queued_work(const Table& table,int launchd,const Binding (&bindings)[N],Caller selected) {
  if (selected.pid<=1 || selected.via_pid) return selected;
  for (const auto& b:bindings) {
    if (b.desktop_local || b.task!=selected.task || b.bound_ns!=selected.bound_ns) continue;
    const auto active=b.queued(table,launchd,true);
    if (active.pid==selected.pid && active.session==selected.session) return active;
  }
  return selected;
}

// Calendar and Reminders can be waiting on the same per-user job.
// Keep ordinary lookup rules for a single caller. When callers overlap,
// only actual queued work from a single session can sponsor that job.
// The caller is a budgeting hint, never a recipient for another reply.
template<class Table, size_t N>
Caller service_client(const Table& table,int launchd,const Binding (&bindings)[N],uint64_t now,Service kind) {
  const auto unique=unique_client(table,launchd,bindings,now,kind==SpotlightIndex || queued_provider(kind));
  if (kind!=Reminders && kind!=Calendar && kind!=Timers) return unique;
  if (unique.pid) return queued_work(table,launchd,bindings,unique);
  Caller best{};
  uint32_t session=0;
  bool tie=false;
  for (const auto& b:bindings) {
    const auto client=b.queued(table,launchd);
    if (!client.pid) continue;
    if (session && session!=client.session) return {};
    session=client.session;
    if (!client.bound_ns || client.bound_ns>now || now-client.bound_ns>desktop_cache_ns ||
        b.desktop_local || !b.queued(table,launchd,true).pid) continue;
    if (client.bound_ns>best.bound_ns) { best=client; tie=false; }
    else if (client.bound_ns==best.bound_ns && client.task!=best.task) tie=true;
  }
  return tie ? Caller{} : queued_work(table,launchd,bindings,best);
}

// A direct app request takes precedence, including an ambiguous pair
// which must fall back to launchd. Keep the agent out of the direct slots.
template<class Table, size_t N>
Caller trust_client(const Table& table,int launchd,const Binding (&bindings)[N],
                    const Binding& agent,const CalendarActivity& activity,uint64_t now) {
  for (const auto& b:bindings)
    if (b.queued(table,launchd).pid)
      return queued_work(table,launchd,bindings,unique_client(table,launchd,bindings,now));
  return activity.resolve(table,agent.queued(table,launchd),now);
}

// Direct GUI requests for a per-user agent have no common resource
// coalition with the agent. Match PID, task, launch slot and audit session
// instead. Never lend a reserved slot. A verified lookup inside the
// launch interval may reach PID 1's 10 s retries after it expires.
// A live GUI request may follow a user action long after launch. Input is
// only a scheduling hint. Require continuous focus, a subsequent binding and
// a fresh launchd handshake. Never extend an old request with a later tap.
struct Interaction {
  int32_t front{};
  uint64_t since{}, seen{}, action{};
  unsigned spare_mib{};
  int32_t previous{};
  uint64_t previous_since{}, previous_seen{};
  // A delayed launchd spawn can follow a switch to a different app.
  // Require actual focus samples bracketing the original port binding.
  bool previously_focused(Caller sender,uint64_t launched,uint64_t now) const {
    constexpr uint64_t second=1000000000ull;
    return front>1 && front!=sender.pid && previous==sender.pid &&
           previous_since>=launched && previous_since<=sender.bound_ns &&
           sender.bound_ns<=previous_seen && previous_seen<since && since-previous_seen<=second &&
           since<=seen && seen<=now && now-seen<=second;
  }
  static constexpr unsigned cost(Service kind) {
    // Pro S PSS: coreauthd and communicationtrustd 32-33 MiB,
    // cache deletion agent 33-37 MiB.
    return kind==AuthenticationAgent || kind==CommunicationTrust ? 48 : kind==Cache ? 64 : 0;
  }
  bool current(Caller sender, Service kind, uint64_t launched, uint64_t now) const {
    constexpr uint64_t second=1000000000ull;
    return cost(kind) && spare_mib>=cost(kind) && front==sender.pid &&
           launched && since>=launched && action>=since && action<=sender.bound_ns &&
           sender.bound_ns-action<=2*second && sender.bound_ns<=now &&
           now-sender.bound_ns<=10500000000ull && seen>=since && seen<=now && now-seen<=second;
  }
  // A cold GUI launch can spend the entire launch interval loading
  // frameworks before its first user-agent handshake. The last action
  // must still be the launch gesture (including a slightly later button
  // release). A later click must use current(), never revive this path.
  bool launch_gesture(Caller sender,uint64_t launched,uint64_t now) const {
    constexpr uint64_t second=1000000000ull;
    if (!launched || !action ||
        action>sender.bound_ns || sender.bound_ns<launched || sender.bound_ns>now ||
        sender.bound_ns-launched>90*second || now-sender.bound_ns>10500000000ull)
      return false;
    const uint64_t distance=action>launched ? action-launched : launched-action;
    // The launcher may still own the desktop until the first window.
    return distance<=2*second && front>1 && since && seen>=since && seen<=now &&
           now-seen<=second && (front==sender.pid || since<=launched);
  }
  bool cold(Caller sender,Service kind,uint64_t launched,uint64_t now) const {
    return cost(kind) && spare_mib>=cost(kind) && launch_gesture(sender,launched,now);
  }
  // A synchronous request can precede the first application window.
  // Require the original Finder gesture and uninterrupted launcher focus.
  template<class Process, size_t N, class Demand, class Audit>
  bool finder_launch(Caller sender,uint64_t launched,uint64_t now,
                     const Process (&table)[N],const Demand& demand,const Audit* user) const {
    if (!user || front==sender.pid || since>action || !launch_gesture(sender,launched,now)) return false;
    for (const auto& other:demand.recent)
      if (other.pid>1 && other.pid!=sender.pid && other.time>=launched) return false;
    for (const auto& p:table)
      if (p.used && !p.exited && p.pid==front && p.ppid==1 && p.cred.euid==501 &&
          p.audit.load()==user && p.host_pid>0 && p.start_ticks && std::string_view(p.path)==finder)
        return true;
    return false;
  }
};

struct AppWindow {
  // Reserve both shared services even if the per-client helper wins
  // the race. Count actual ordinary vacancies, not the task count.
  static constexpr unsigned pair_mib=Interaction::cost(AuthenticationAgent)+Interaction::cost(Cache);
  static constexpr unsigned helper_mib=64, group_mib=pair_mib+helper_mib;
  // Two active CascadeSets instances measured 30 MiB PSS each on Pro S.
  static constexpr unsigned store_mib=48;
  // One local launchd agent. Charge the unsampled part in the process
  // ledger until it reaches its working set or the launch hold expires.
  static constexpr uint16_t local_mib(Service kind) {
    // Pro S: 31-36 MiB for activity, timers and calendar, 49-54
    // for reminders. Keep the larger allowance for unmeasured jobs.
    switch (kind) {
      case Activity: case Timers: case Calendar: case Reminders: return 64;
      case SpotlightIndex: return 128;
      default: return kind<Count && catalog[kind].restore ? 96 : 0;
    }
  }
  // translationd is not a restored agent. Charge it like an unmeasured
  // job without admitting it through the local-agent fallback or extending
  // the original handshake. Keep this amount for the spawn ledger too.
  static constexpr uint16_t claim_mib(Service kind) {
    return kind==Translation ? 96 : local_mib(kind);
  }
  static uint64_t mem_limit(uint64_t base_kib) {
    return base_kib + pressure::DesktopUsage::extra_ceiling_kib();
  }
  static unsigned task_limit(unsigned base_live) {
    return base_live + pressure::DesktopUsage::extra_slots();
  }
  static constexpr uint64_t group_limit=4608ull<<10;
  // One shared provider, 33-37 MiB PSS on Pro S. Budget 64 MiB
  // before dispatch, using the raw ledger (no overlap discount).
  static constexpr uint64_t cache_limit=(4608ull-64)*1024;
  // Each verified launch gets a bounded number of distinct requests.
  // Use the same ring positions as LaunchDemand. An interleaved launch
  // cannot consume another application's history or reset its allowance.
  struct Record {
    int32_t pid{};
    uint64_t time{};
    unsigned hits{};
    bool seen[Count]{};
    int32_t helper{};
    int slot{-1};
    uint64_t granted{};
    bool group{}, completed_after_switch{};
    // A retry grant has its own accounting. It cannot sponsor a
    // missing sample through pending_helper().
    struct {
      int32_t pid{}, task{};
      int slot{-1};
      uint64_t at{}, owner_start{}, focus{};
    } retry{};
  } history[8]{};
  // One outstanding launchd retry per shared job. A different binding,
  // missing client work or a missed retry cannot inherit an old wait.
  struct Wait {
    Caller sender{};
    uint64_t launch{}, start{}, last{};
    bool observe(Caller c,uint64_t launched,uint64_t started,uint64_t now,bool late) {
      constexpr uint64_t second=1000000000ull;
      const bool same=last && last<=now && now-last<=12*second &&
          launch==launched && start==started && sender.pid==c.pid &&
          sender.task==c.task && sender.session==c.session &&
          sender.bound_ns==c.bound_ns && sender.work==c.work;
      if (!c.work.identity || !c.work.port || !c.work.channel ||
          (late && (!same || now-launched>600*second))) {
        *this={};
        return false;
      }
      *this={c,launched,started,now};
      return same;
    }
  } waiting[Count]{};
  // Shared agents may be throttled before the app has a window.
  // Only a fresh, queued launchd handshake can use this fallback.
  static constexpr uint16_t media_mib=96;
  static constexpr uint16_t retry_mib(Service kind) {
    switch (kind) {
      case ChessPolicy: case ChessGame: case CallHistory:
      case Sysmond: return 96;
      case MediaAccounts: return media_mib;
      case ContentLinks: case AdPrivacy: case GeoUser: case MapsSync: case GeoAnalytics: return 96;
      case Timers: case Calendar: case Reminders: return local_mib(kind);
      case CommunicationTrust: case AuthenticationAgent: return Interaction::cost(kind);
      case SetStoreUpdate: return store_mib;
      case SafariPlatform: return helper_mib;
      // Pro S measured 30 MiB PSS. Charge the full allowance on both ledgers.
      case DeviceCheck: return 64;
      default: return 0;
    }
  }
  template<class Process, size_t N>
  static int ui_slot(const Process (&table)[N],unsigned first,unsigned end,unsigned keep=4) {
    return pressure::free_ui_slot(table,first,end,keep);
  }
  template<class Process, size_t N, class Demand, class Audit>
  int client_retry(Service kind,Caller caller,const Process (&table)[N],const Demand& demand,
                  uint64_t now,int ordinary,bool room,pressure::DesktopUsage usage,
                  const Audit* session,Interaction input,unsigned first_ui,unsigned end_ui,
                  const uint64_t* groups=nullptr,int32_t next_pid=0,bool* paired=nullptr,
                  const task_memory::ServiceBudget<unsigned(N)>* ledger=nullptr,
                  unsigned* reused_mib=nullptr) {
    if (paired) *paired=false;
    if (reused_mib) *reused_mib=0;
    const unsigned mib=retry_mib(kind), reserve=mib+128;
    const bool media=kind==MediaAccounts;
    // These shared agents have no UI slots of their own. Require work
    // from a launching system app and leave all UI positions untouched.
    if (queued_provider(kind) && (ordinary<0 || usage.live>task_limit(174) ||
        input.spare_mib!=640 || now<caller.bound_ns || now-caller.bound_ns>10500000000ull))
      return -1;
    // A new job leaves a window reserve. Only the second half of an
    // already admitted pair can share it. Recheck both raw ledgers and
    // all in-flight growth, leaving another full agent's cost unused.
    const bool share=!media && !usage.fits_launch(input.spare_mib,reserve);
    if (!mib) return -1;
    const bool local=retry_local(kind);
    const bool blocked=!media && (usage.live>task_limit(184) ||
        (share && (kind!=AuthenticationAgent || !usage.fits_launch(input.spare_mib,2*mib))));
    if (blocked && !local) return -1;
    const uint64_t media_limit=mem_limit((6144ull-media_mib)<<10);
    if (media && (!usage.live || usage.live>task_limit(190) || usage.measured!=usage.live ||
        !usage.kib || usage.kib>media_limit || usage.pending_kib>media_limit-usage.kib ||
        input.spare_mib<reserve || usage.pending_kib>(uint64_t(input.spare_mib-reserve)<<10))) return -1;
    if (!room || input.spare_mib>640 ||
        caller.pid<=1 || caller.task<0 || !caller.session || caller.via_pid ||
        !caller.bound_ns || now<caller.bound_ns || (!local && now-caller.bound_ns>desktop_cache_ns) ||
        first_ui>=end_ui || end_ui>N) return -1;
    static_assert(std::extent_v<decltype(demand.recent)> <= std::extent_v<decltype(history)>);
    for (size_t i=0;i<std::size(demand.recent);++i) {
      const auto& launch=demand.recent[i];
      if (launch.pid!=caller.pid || size_t(launch.slot)>=N || !launch.time ||
          caller.bound_ns<launch.time || caller.bound_ns-launch.time>demand.interval ||
          (!local && now-launch.time>30000000000ull)) continue;
      const auto& app=table[launch.slot];
      if (kind==Sysmond && (!caller.work.identity || !caller.work.channel || !app.used || app.exited ||
                            std::string_view(app.path)!=activity_monitor)) return -1;
      const bool interactive=process_service(kind) || kind==AuthenticationAgent || kind==DeviceCheck;
      if (kind==DeviceCheck && now-launch.time>demand.interval) return -1;
      // The first window can be waiting for its store before Finder
      // gives up focus. Require the same live Maps client and queued work.
      // Recheck the owner at grant time. Never charge an unrelated
      // app or a lookup without a queued XPC message. Use the existing
      // ordinary slot, launch headroom and shared three-grant limit.
      if (game_or_call(kind) && (!app.used || app.exited || !game_or_call_client(kind,app.path) ||
          !caller.work.identity || !caller.work.port || !caller.work.channel)) return -1;
      if ((kind==MapsSync || kind==GeoAnalytics) && (!app.used || app.exited || std::string_view(app.path)!=maps_app ||
          !caller.work.identity || !caller.work.port || !caller.work.channel)) return -1;
      if (!app.used || app.exited || !app.gui_client || app.ppid!=1 || app.pid!=caller.pid ||
          app.host_pid<=0 || !app.start_ticks || app.task!=caller.task || app.cred.euid!=501 ||
          (!interactive && !mac_apps::system_application(app.path)) ||
          !demand.application_image(app.path))
        return -1;
      const auto* audit=app.audit.load();
      if (!audit || audit->info.session!=caller.session || (session && session!=audit)) return -1;
      if (interactive) {
        const bool focused=input.front==caller.pid && input.since>=launch.time &&
            input.since<=input.seen && input.seen<=now && now-input.seen<=1000000000ull;
        if (now-caller.bound_ns>10500000000ull || (!focused &&
            !(kind==DeviceCheck && input.finder_launch(caller,launch.time,now,table,demand,audit))))
          return -1;
      }
      // PID-scoped XPC jobs must have both coalitions of this exact
      // foreground client. Never lend to an unrelated prewarm request.
      if (process_service(kind) && (!groups || groups[0]<=2 || groups[1]<=2 ||
          groups[0]!=app.coalition[0] || groups[1]!=app.coalition[1])) return -1;
      auto& rec=history[i];
      if (share && !local) {
        const auto& r=rec.retry;
        if (rec.pid!=caller.pid || rec.time!=launch.time || !rec.seen[SafariPlatform] ||
            r.pid<=1 || size_t(r.slot)>=N || !r.at || caller.bound_ns<r.at ||
            now-r.at>1000000000ull || r.focus!=input.since ||
            r.task!=caller.task || r.owner_start!=uint64_t(app.start_ticks)) return -1;
        const auto& h=table[r.slot];
        if (!h.used || h.exited || h.pid!=r.pid || h.ppid!=1 || h.gui_client ||
            h.host_pid<=0 || !h.start_ticks || h.execs.load()>1 || h.cred.euid!=501 ||
            h.audit.load()!=audit || app.coalition[0]<=2 || app.coalition[1]<=2 ||
            h.coalition[0]!=app.coalition[0] || h.coalition[1]!=app.coalition[1]) return -1;
      }
      // Keep the same per-launch accounting as claim(). The single
      // PID-scoped update job must not consume a shared agent grant.
      if (rec.pid==caller.pid && rec.time==launch.time &&
          ((kind!=SetStoreUpdate && rec.hits>=3) || rec.seen[kind]))
        return -1;
      unsigned loaded=0;
      if (local) {
        const bool late=now-caller.bound_ns>desktop_cache_ns || now-launch.time>30000000000ull;
        const bool continuous=waiting[kind].observe(caller,launch.time,app.start_ticks,now,late);
        if (blocked && !late) return -1;
        // Always recheck the entire launch cost after pressure subsides.
        // Keep room for the other half of the Calendar/Trust pair and
        // another window, even when the originating app lost focus.
        if (late) {
          const auto other=kind==Calendar ? CommunicationTrust : kind==CommunicationTrust ? Calendar : Unknown;
          const unsigned extra=rec.pid==caller.pid && rec.time==launch.time && rec.seen[other]
              ? 0 : retry_mib(other);
          if (!continuous || usage.live>task_limit(174)) return -1;
          const unsigned full=reserve+extra;
          if (input.spare_mib!=640 || !usage.fits_launch(input.spare_mib,full)) {
            // At 150 s on Pro S, 614 MiB of host headroom remained
            // while Calendar was still waiting for both jobs.
            // Only reuse the owner's measured portion in ordinary slots.
            // Retain both service costs, >=64 MiB of window growth and a
            // full direct worker beyond the original host allowance.
            const auto host=full+task_memory::LaunchReserve::direct_mib;
            if (!ledger || ordinary<0 || now-launch.time<30000000000ull ||
                input.spare_mib<host || usage.pending_kib>(uint64_t(input.spare_mib-host)<<10))
              return -1;
            loaded=ledger->loaded_window_mib(launch.slot,app,launch.time,now);
            if (!loaded || !usage.fits_launch(input.spare_mib,full-loaded)) return -1;
          }
        }
      }
      // ordinary_slot leaves another vacancy. If saturated, share the
      // existing UI range, leaving the GPU and at least two helpers.
      int slot=ordinary;
      if (slot<0) {
        slot=ui_slot(table,first_ui,end_ui,media ? 2 : 4);
        if (slot<0) return -1;
      } else if (unsigned(slot)>=first_ui || table[slot].used) return -1;
      if (rec.pid!=caller.pid || rec.time!=launch.time) rec=Record{caller.pid,launch.time};
      if (kind==SafariPlatform && next_pid>1)
        rec.retry={next_pid,caller.task,slot,now,uint64_t(app.start_ticks),input.since};
      if (paired) *paired=share && !local;
      if (reused_mib) *reused_mib=loaded;
      if (local) waiting[kind]={};
      rec.seen[kind]=true;
      if (kind!=SetStoreUpdate) ++rec.hits;
      return slot;
    }
    return -1;
  }
  // A second handshake can race the first sample of this app's own
  // PID-scoped helper. Keep the unknown-task charge in the raw ledger
  // and budget a further 64 MiB for that helper and 64 for the provider.
  // Only bridge this one gap before launchd's first 10 s retry.
  template<class Process, size_t N, class Usage>
  static bool pending_helper(const Record& rec, const Process (&table)[N], const Process& owner,
                             const Usage& usage, Caller caller, uint64_t launched, uint64_t now,
                             unsigned spare, uint64_t pending) {
    constexpr uint64_t pair=128ull<<10;
    const uint64_t limit=mem_limit(4352ull<<10);
    if (usage.measured!=usage.live-1 || usage.live>=task_limit(176) || rec.pid!=caller.pid ||
        rec.time!=launched || rec.helper<=1 || usage.gap_pid!=rec.helper ||
        size_t(rec.slot)>=N || !rec.granted || now<rec.granted || now-rec.granted>=250000000ull ||
        caller.bound_ns<rec.granted || spare<128 || spare>640) return false;
    // Only a helper already admitted with the three-service reservation
    // may carry that budget across its own first sample.
    const bool group=rec.group && spare==640 && usage.live<=task_limit(174);
    if (group) {
      // The only missing measurement must be this helper, already
      // charged 20 MiB. Top it up, retaining both shared agents.
      constexpr uint64_t cost=uint64_t(group_mib-20)<<10;
      if (pending>(uint64_t(spare-group_mib)<<10) || usage.kib>=mem_limit(group_limit)-cost ||
          usage.kib+pending+cost>pressure::DesktopUsage::active_ceiling_kib()) return false;
    } else if (pending>(uint64_t(spare)<<10)-pair || usage.kib>=limit-pair-pending) return false;
    const auto& helper=table[rec.slot];
    return helper.used && !helper.exited && helper.pid==rec.helper && helper.ppid==1 &&
           !helper.gui_client && helper.execs.load()<=1 && owner.coalition[0]>2 &&
           owner.coalition[1]>2 && helper.coalition[0]==owner.coalition[0] &&
           helper.coalition[1]==owner.coalition[1];
  }
  template<class Process, size_t N, class Demand, class Usage, class Audit>
  int claim(Caller caller, const Process (&table)[N], const Demand& demand,
            uint64_t now, int ordinary, bool room, const Usage& usage, const Audit* session,
            Service kind=MediaAccounts, const uint64_t* groups=nullptr, Interaction input={},
            int32_t next_pid=0, uint64_t pending=0, unsigned ordinary_limit=0) {
    // An ordinary desktop provider may only borrow through client_retry().
    if (kind==DeviceCheck || queued_provider(kind) || !matches_client(kind,true) || !room || size_t(ordinary)>=N || table[ordinary].used ||
        caller.pid<=1 || caller.task<0 || !caller.session ||
        (session && session->info.session!=caller.session) ||
        !usage.live || !usage.kib || usage.kib>=pressure::DesktopUsage::active_ceiling_kib())
      return -1;
    static_assert(std::extent_v<decltype(demand.recent)> <= std::extent_v<decltype(history)>);
    for (size_t index=0; index<std::size(demand.recent); ++index) {
      const auto& launch=demand.recent[index];
      if (launch.pid!=caller.pid || size_t(launch.slot)>=N || !launch.time || now<launch.time) continue;
      // Keep the existing helper pair charged. An additional synchronous
      // provider must fit too, including on subsequent grants in this same
      // launch. A recycled record cannot carry that charge into a new app.
      auto& rec=history[index];
      const bool trust=kind==CommunicationTrust ||
          (rec.pid==caller.pid && rec.time==launch.time && rec.seen[CommunicationTrust]);
      const unsigned providers=pair_mib+(trust ? Interaction::cost(CommunicationTrust) : 0);
      const bool recent=input.spare_mib==640 && usage.live<=task_limit(174) &&
          caller.bound_ns>=launch.time && caller.bound_ns<=now &&
          caller.bound_ns-launch.time<=demand.interval && now-caller.bound_ns<=10500000000ull;
      const bool focused=input.front==caller.pid && input.since>=launch.time && input.seen>=input.since &&
          input.seen<=now && now-input.seen<=1000000000ull;
      const pressure::DesktopUsage raw{usage.kib,usage.measured,usage.live,pending};
      if (kind==Translation && !raw.fits_launch(input.spare_mib,claim_mib(kind))) continue;
      if (kind==CommunicationTrust && !raw.fits_launch(input.spare_mib,Interaction::cost(kind))) continue;
      const bool launch_fits=Interaction::cost(kind) && recent &&
          (input.cold(caller,kind,launch.time,now) || focused) && raw.fits_launch(input.spare_mib,providers);
      if (caller.via_pid) {
        // A relay is only a hint for this fresh GUI launch. No separate
        // allowance, slot, deadline extension or change of credentials.
        if (kind!=CommunicationTrust || !launch_fits || caller.sent_ns<launch.time ||
            caller.sent_ns>caller.bound_ns || now-caller.sent_ns>3000000000ull ||
            now-launch.time>5000000000ull) continue;
        const auto& owner=table[launch.slot];
        if (!owner.used || owner.exited || std::string_view(owner.path)!=calendar_app) continue;
        const auto* user=owner.audit.load();
        bool live=false;
        for (const auto& agent:table) {
          if (agent.used && !agent.exited && agent.pid==caller.via_pid && agent.task==caller.via_task &&
              agent.ppid==1 && !agent.gui_client && agent.host_pid>0 && agent.start_ticks &&
              agent.execs.load()==1 && agent.cred.euid==501 && agent.audit.load()==user &&
              std::string_view(agent.path)==calendar_agent) { live=true; break; }
        }
        if (!live) continue;
      }
      // A local job (e.g. MobileTimer) can already be throttled before
      // the app starts. Allow two native retry ticks of this binding.
      // No user action can renew either deadline. No helper gap, relay
      // or shared-page credit can extend the foreground budget.
      const auto local=local_mib(kind);
      // After a focus change only finish one already queued dependency.
      // Let the new window finish growing and keep another GUI allowance
      // available for it. Do not change the WebKit foreground identity.
      const bool switched=local && usage.live<=task_limit(172) && !pending &&
          !(rec.pid==caller.pid && rec.time==launch.time && rec.completed_after_switch) &&
          input.previously_focused(caller,launch.time,now) &&
          raw.fits_launch(input.spare_mib,local+128);
      const bool local_launch=local && (focused || switched) && input.spare_mib==640 && usage.live<=task_limit(174) &&
          caller.bound_ns>=launch.time && caller.bound_ns<=now &&
          caller.bound_ns-launch.time<=demand.interval && now-launch.time<=30000000000ull &&
          now-caller.bound_ns<=20500000000ull && ordinary_limit<=N &&
          unsigned(ordinary)<ordinary_limit && raw.fits_launch(input.spare_mib,local);
      // Indexing is asynchronous. Only let actual work from the current
      // GUI launch trigger the original job. Never borrow a helper gap,
      // consume the next GUI allowance or use the general fallback.
      if (kind==SpotlightIndex && (!local_launch || !focused || usage.live>task_limit(170) ||
          !raw.fits_launch(input.spare_mib,local+128))) continue;
      if (local_launch) {
        unsigned free=0;
        for (unsigned i=0;i<ordinary_limit && free<3;++i) free+=!table[i].used;
        if (free<3) continue;
      }
      if (!launch_fits && !local_launch && usage.kib>=mem_limit(group_limit)) continue;
      if (local && pending && !raw.fits_launch(input.spare_mib,local)) continue;
      const bool interactive=launch_fits || local_launch || input.current(caller,kind,launch.time,now) ||
          (caller.bound_ns>=launch.time && caller.bound_ns-launch.time>demand.interval &&
           input.cold(caller,kind,launch.time,now));
      if (!interactive && now-launch.time>demand.interval) {
        // Port binding is stamped once, when the verified launchd reply
        // arrives. Retrying a spawn must never refresh this deadline.
        if (caller.bound_ns<launch.time || caller.bound_ns>now ||
            caller.bound_ns-launch.time>demand.interval) continue;
        const auto waited=now-caller.bound_ns;
        const bool next_retry=kind!=Cache && waited<=10500000000ull && usage.kib<mem_limit(3840ull*1024);
        // A restored agent may already be throttled when its GUI
        // client binds. The handshake can first be visible on the
        // second tick. Bound both clocks and leave 256 MiB headroom.
        const bool local_retry=catalog[kind].restore && waited<=20500000000ull &&
            now-launch.time<=30000000000ull && usage.live<task_limit(187) && usage.kib<mem_limit(4352ull*1024);
        // Cache queries can race a pre-existing 10 s launchd throttle.
        // A single retry of the original handshake is sufficient.
        const bool cache_retry=kind==Cache && waited<=10500000000ull &&
            now-launch.time<=30000000000ull;
        if (!next_retry && !local_retry && !cache_retry) continue;
      }
      const auto& p=table[launch.slot];
      const bool missing=usage.live!=usage.measured;
      if (missing && (trust || !Interaction::cost(kind) ||
          !pending_helper(rec,table,p,usage,caller,launch.time,now,input.spare_mib,pending))) continue;
      const bool reserved=missing && rec.group && recent && focused;
      const auto limit=mem_limit(interactive ? (4608ull-Interaction::cost(kind))*1024 :
                       kind==Cache ? cache_limit : 4352ull*1024);
      if (Interaction::cost(kind) &&
          (!caller.bound_ns || caller.bound_ns<launch.time || caller.bound_ns>now ||
           usage.live>=task_limit(176) || (!launch_fits && !reserved && usage.kib>=limit))) continue;
      // PID-scoped helpers are not shared agents. In addition to the
      // queued handshake, require the spawn to carry both of this GUI
      // client's coalitions and a binding made during this launch.
      bool group=false;
      if (kind==SetStoreUpdate) {
        // Only the original request on an active GUI launch. Leave capacity
        // for SafariPlatform, both shared agents and an ordinary vacancy.
        // Never use the one-missing-helper exception for this extra job.
        constexpr unsigned total=group_mib+store_mib;
        if (trust || !recent || !focused || usage.live>task_limit(172) || next_pid<=1 ||
            ordinary_limit>N || unsigned(ordinary)>=ordinary_limit ||
            usage.kib+(uint64_t(total)<<10)>=mem_limit(group_limit) ||
            !raw.fits_launch(input.spare_mib,total)) continue;
        unsigned free=0;
        for (unsigned i=0;i<ordinary_limit && free<5;++i) free+=!table[i].used;
        if (free<5) continue;
        group=true;
      } else if (kind==SafariPlatform && !trust && usage.kib>=mem_limit(4096ull*1024) && recent && focused &&
          usage.live<=task_limit(173) && next_pid>1 && ordinary_limit<=N && unsigned(ordinary)<ordinary_limit &&
          usage.kib+(uint64_t(group_mib)<<10)<mem_limit(group_limit) &&
          raw.fits_launch(input.spare_mib,group_mib)) {
        unsigned free=0;
        for (unsigned i=0;i<ordinary_limit && free<4;++i) free+=!table[i].used;
        group=free>=4; // Three requests plus an unrelated ordinary slot.
      }
      if (process_service(kind) &&
          (!groups || groups[0]<=2 || groups[1]<=2 || p.coalition[0]!=groups[0] ||
           p.coalition[1]!=groups[1] || !caller.bound_ns || caller.bound_ns<launch.time ||
           caller.bound_ns>now || usage.live>=task_limit(176) || (!group && usage.kib>=mem_limit(4096ull*1024)))) continue;
      // A job can inherit launchd's audit context and join the user's
      // session later. Always check the request against the live origin.
      const auto* audit=p.audit.load();
      if (!p.used || p.exited || !p.gui_client || p.ppid!=1 || p.pid!=caller.pid ||
          p.host_pid<=0 || !p.start_ticks || p.task!=caller.task || p.cred.euid!=501 ||
          !audit || audit->info.session!=caller.session || (session && session!=audit) ||
          (kind==MediaAccounts && !mac_apps::system_application(p.path)) ||
          !demand.application_image(p.path)) continue;
      if (rec.pid!=caller.pid || rec.time!=launch.time) rec=Record{caller.pid,launch.time};
      if (rec.seen[kind]) return -1;
      if (kind==SetStoreUpdate) {
        // Independent, single grant. It cannot replace the recorded
        // SafariPlatform helper or spend one of the three existing grants.
        rec.seen[kind]=true;
        return ordinary;
      }
      if (rec.hits>=3) return -1;
      if (local_launch && switched) rec.completed_after_switch=true;
      if (kind==SafariPlatform && next_pid>1) {
        rec.group=group;
        rec.helper=next_pid;
        rec.slot=ordinary;
        rec.granted=now;
      } else rec.helper=0;
      rec.seen[kind]=true;
      ++rec.hits;
      return ordinary;
    }
    return -1;
  }
};

// On 26B131 the per-user CoreAuthentication agent advertises only Mach
// services, with no RunAtLoad or KeepAlive. A brokered request or a CLI
// caller may never have a GUI binding. Charge the shared service to its
// own demand, without attributing it to an unrelated foreground app.
struct UserAgentRetry {
  static constexpr std::string_view image=
      "/System/Library/Frameworks/LocalAuthentication.framework/Support/coreauthd";
  static constexpr std::string_view named_image=
      "/System/Library/Frameworks/CoreServices.framework/Versions/A/Frameworks/"
      "CarbonCore.framework/Versions/A/XPCServices/csnameddatad.xpc/Contents/MacOS/csnameddatad";
  static constexpr unsigned charge(Service kind) {
    return kind==NamedData ? 64 : kind==AuthenticationAgent ? Interaction::cost(kind) : 0;
  }
  int32_t desktop{};
  uint64_t first{};
  bool granted{};
  template<class Process, size_t N, class Usage, class Audit>
  int claim(Service kind, const Process (&table)[N], const Audit* supplied,
            uint64_t now, int ordinary, unsigned limit, bool room, const Usage& usage,
            unsigned spare, uint64_t pending,unsigned first_ui=0,unsigned end_ui=0) {
    const auto cost=charge(kind);
    const bool named=kind==NamedData;
    if (!cost || granted || !now || !room || limit>N ||
        usage.live>AppWindow::task_limit(184) || spare>640) return -1;
    int32_t shell=0;
    unsigned free=0;
    for (size_t i=0;i<N;++i) {
      const auto& p=table[i];
      if (!p.used) { free+=i<limit; continue; }
      if (p.exited || p.pid<=1 || p.ppid!=1 || p.cred.euid!=501) continue;
      if (std::string_view(p.path)==(named ? named_image : image)) return -1;
      if (std::string_view(p.path)!=finder || p.host_pid<=0 || !p.start_ticks) continue;
      const auto* session=p.audit.load();
      if (shell || !session || !session->info.session || (supplied && session!=supplied)) return -1;
      shell=p.pid;
    }
    if (!shell) return -1;
    const pressure::DesktopUsage raw{usage.kib,usage.measured,usage.live,pending};
    // Shared named data is not a GUI grant. Require a complete
    // low-pressure sample and preserve an additional window reserve,
    // even on the original launchd job's second tick.
    if (named && (spare!=640 || !raw.fits_launch(spare,cost+128) ||
        raw.kib+pending+(uint64_t(cost+128)<<10)>AppWindow::mem_limit(AppWindow::group_limit))) return -1;
    const bool heavy=usage.live>=AppWindow::task_limit(176) || free<3 || ordinary<0;
    if (heavy) {
      // Brokered requests lack a GUI owner. Require two native ticks
      // from the same desktop and the full foreground margin.
      if (first_ui<limit || end_ui<=first_ui || end_ui>N) return -1;
      if (ordinary<0 || free<3) {
        ordinary=AppWindow::ui_slot(table,first_ui,end_ui);
        if (ordinary<0) return -1;
      } else if (unsigned(ordinary)>=limit || table[ordinary].used) return -1;
    } else if (unsigned(ordinary)>=limit || table[ordinary].used) return -1;
    if (desktop!=shell || !first || now<first || now-first>12000000000ull) {
      const bool fresh=!desktop && !first;
      desktop=shell;
      first=now;
      // Never impose launchd's 10 s retry on the first verified job
      // when the entire cold launch fits below the smaller group cap.
      // Retain the frontend margin even with in-flight helper growth.
      constexpr unsigned front=128;
      if (heavy || !fresh || spare!=640 || usage.live>AppWindow::task_limit(170) || !raw.fits_launch(spare,cost+front) ||
          usage.kib+pending+(uint64_t(cost+front)<<10)>AppWindow::mem_limit(AppWindow::group_limit)) return -1;
    } else if (now-first<9000000000ull || !raw.fits_launch(spare,cost+(heavy ? 128 : 0))) return -1;
    // One grant per PID 1 lifetime, even on failure. No
    // changes to the job's identity, credentials or evaluation results.
    granted=true;
    return ordinary;
  }
};

// Finder and Control Center request shared local data before any app
// window exists. Admit only actual queued requests, after Finder is
// running in the same Aqua session. Pace them separately from app
// launches. A speculative launch or a crash loop cannot use this path.
struct DesktopWindow {
  uint64_t previous{};
  bool seen[Count]{};
  unsigned grants{};
  template<class Process, size_t N, class Usage, class Audit>
  int claim(Caller caller, const Process (&table)[N], uint64_t now, int ordinary,
            bool room, const Usage& usage, const Audit* supplied, Service kind,
            unsigned spare_mib, uint64_t pending_kib) {
    if (!desktop_service(kind) || seen[kind] || grants>=3 ||
        (kind==Cache && (!caller.bound_ns || caller.bound_ns>now || now-caller.bound_ns>desktop_cache_ns ||
                         spare_mib<Interaction::cost(Cache) || pending_kib ||
                         usage.kib>=AppWindow::mem_limit((3456ull-Interaction::cost(Cache))<<10))) ||
        !now || (previous && (now<previous || now-previous<2000000000ull)) ||
        !room || size_t(ordinary)>=N || table[ordinary].used || caller.pid<=1 ||
        caller.task<0 || !caller.session || !usage.live || usage.measured!=usage.live ||
        !usage.kib || usage.kib>=AppWindow::mem_limit(3456ull<<10)) return -1;
    const Audit *source=nullptr, *desktop=nullptr;
    for (const auto& p:table) {
      if (!p.used || p.exited || p.pid<=1 || p.ppid!=1 || p.cred.euid!=501 ||
          p.host_pid<=0 || !p.start_ticks || !desktop_path(p.path)) continue;
      const auto* audit=p.audit.load();
      if (!audit || audit->info.session!=caller.session || (supplied && supplied!=audit)) continue;
      if (p.pid==caller.pid && p.task==caller.task) source=audit;
      if (std::string_view(p.path)==finder) desktop=audit;
    }
    if (!source || source!=desktop) return -1;
    seen[kind]=true;
    previous=now;
    ++grants;
    return ordinary;
  }
};

// Quick Look can be the first StorageKit client, well before the Storage
// pane exists. Follow its queued Mach handshake, never a speculative job.
// No additional retry clock, slot pool or memory discount.
struct DiskWindow {
  int32_t granted{};
  uint64_t previous{};
  template<class Process, size_t N, class Usage>
  int claim(Caller caller, const Process (&table)[N], const Process* source,
            uint64_t now, int ordinary, bool room, const Usage& usage,
            unsigned spare_mib, uint64_t pending_kib) {
    if (!room || size_t(ordinary)>=N || table[ordinary].used || spare_mib<128 || pending_kib ||
        !usage.live || usage.live>=AppWindow::task_limit(176) || usage.measured!=usage.live ||
        !usage.kib || usage.kib>=AppWindow::mem_limit(4096ull*1024) || !caller.bound_ns || now<caller.bound_ns ||
        now-caller.bound_ns>20500000000ull || caller.pid<=1 || caller.pid<=granted ||
        (previous && (now<previous || now-previous<60000000000ull)) ||
        caller.task<0 || !caller.session || !source || !source->used || source->exited ||
        source->pid!=caller.pid || source->task!=caller.task || source->ppid!=1 ||
        source->host_pid<=0 || !source->start_ticks || source->gui_client ||
        source->execs.load()!=1 || source->cred.euid!=501 ||
        std::string_view(source->path)!=thumbnails) return -1;
    const auto* audit=source->audit.load();
    if (!audit || audit->info.session!=caller.session) return -1;
    for (const auto& p:table) {
      if (!p.used || p.exited || p.pid<=1 || p.ppid!=1 || p.cred.euid!=501 ||
          p.host_pid<=0 || !p.start_ticks || p.audit.load()!=audit ||
          std::string_view(p.path)!=finder) continue;
      granted=caller.pid;
      previous=now;
      return ordinary;
    }
    return -1;
  }
};

// The file panel and its preview worker are both pid-scoped. They
// share the application coalition, not the PID of their launchd parent.
// Only the first preview request in a new panel's startup can qualify.
struct FilePreview {
  static constexpr std::string_view panel="com.apple.appkit.xpc.openAndSavePanelService";
  static constexpr std::string_view preview="com.apple.quicklook.QuickLookUIService";
  static constexpr std::string_view image=
      "/System/Library/Frameworks/AppKit.framework/Versions/C/XPCServices/"
      "com.apple.appkit.xpc.openAndSavePanelService.xpc/Contents/MacOS/"
      "com.apple.appkit.xpc.openAndSavePanelService";
  int32_t pid{};
  int slot{-1};
  uint64_t started{};
  bool granted{};

  template<class Process, size_t N, class Usage, class Audit>
  int claim(const Process (&table)[N], const uint64_t* groups, const Audit* supplied,
            uint64_t now, int ordinary, bool room, const Usage& usage) {
    if (!room || granted || !groups || pid<=1 || size_t(slot)>=N || !started ||
        now<started || now-started>=5000000000ull || size_t(ordinary)>=N ||
        table[ordinary].used || !usage.live || usage.live>=AppWindow::task_limit(176) ||
        usage.measured!=usage.live || !usage.kib || usage.kib>=AppWindow::mem_limit(4096ull*1024)) return -1;
    const auto& p=table[slot];
    if (!p.used || p.exited || p.pid!=pid || p.ppid!=1 || p.gui_client ||
        p.cred.euid!=501 || p.host_pid<=0 || !p.start_ticks || p.execs.load()!=1 ||
        std::string_view(p.path)!=image ||
        !((groups[0]>2 && p.coalition[0]==groups[0]) ||
          (groups[1]>2 && p.coalition[1]==groups[1]))) return -1;
    const auto* audit=p.audit.load();
    if (!audit || !audit->info.session || (supplied && supplied!=audit)) return -1;
    granted=true;
    return ordinary;
  }
};

// These launch-job-demand extensions are removed by runningboardd on
// the first failed spawn. Unlike the two XPC helpers, they do not send a
// Mach handshake. Validate the manager's shared coalition instead.
struct Categories {
  static constexpr std::string_view labels[] = {
    "com.apple.STMExtension.OtherUsers", "com.apple.STMExtension.Applications",
    "com.apple.STMExtension.iOSFiles", "com.apple.STMExtension.GarageBand",
    "com.apple.CloudDocsDaemon.StorageManagement", "com.apple.STMExtension.Trash",
    "com.apple.STMExtension.Developer"
  };
  static constexpr unsigned count=std::size(labels);
  static constexpr unsigned peak_tasks=176, ceiling_mib=4096, worker_mib=64;
  static constexpr unsigned core=3; // Manager and two direct XPC helpers.
  // Prefer all seven extensions (failed spawns are withdrawn). After a
  // burst drains the idle desktop may never fit all ten jobs at once.
  // Only count ordinary slots, always leaving one for unrelated work.
  template<class P, size_t N>
  static unsigned vacancies(const P (&table)[N], unsigned limit) {
    if (limit>N) return 0;
    unsigned free=0;
    for (unsigned i=0;i<limit;++i) free+=!table[i].used;
    return free;
  }
  template<class P, size_t N, class Usage>
  static unsigned capacity(const P (&table)[N], unsigned limit, int ordinary,
                           const Usage& usage, unsigned spare_mib, uint64_t pending_kib) {
    if (limit>N || unsigned(ordinary)>=limit || table[ordinary].used ||
        !usage.live || usage.live!=usage.measured || !usage.kib || pending_kib) return 0;
    const unsigned available=vacancies(table,limit);
    for (unsigned jobs=core+count;jobs>=core;--jobs) {
      const unsigned cost=jobs*worker_mib;
      if (available>jobs && usage.live<=AppWindow::task_limit(peak_tasks)-jobs && spare_mib>=cost &&
          usage.kib<AppWindow::mem_limit((ceiling_mib-cost)*1024ull)) return jobs;
    }
    return 0;
  }
  static constexpr unsigned index(std::string_view label) {
    for (unsigned i=0;i<count;++i) if (label==labels[i]) return i;
    return count;
  }
  struct Child { int32_t pid{}; int slot{}; };
  Child workers[count]{};
  uint64_t started{};
  unsigned target=count, granted{};

  template<class P, size_t N, class Budget, class Usage>
  int claim(unsigned which, const P (&table)[N], unsigned limit, const Budget& budget,
            const Usage& usage, uint64_t now, int32_t next_pid, uint64_t group,
            unsigned spare_mib=0) {
    if (which>=count || workers[which].pid || target>count || granted>target || granted>=count ||
        limit>N || next_pid<=1 || group<=2 ||
        !started || now<started || now-started>=5000000000ull || !usage.live ||
        usage.measured>usage.live || usage.live-usage.measured>granted || !usage.kib) return -1;
    // Initial reservations can exceed the measured working set. At the
    // partial limit, only continue if the entire remainder now fits and
    // every sibling has been measured. Never exceed the original caps.
    const bool extend=granted==target;
    const unsigned remaining=(extend ? count : target)-granted;
    if ((extend && (usage.measured!=usage.live || spare_mib<remaining*worker_mib)) ||
        usage.live>peak_tasks-remaining ||
        usage.kib>=(ceiling_mib-worker_mib*remaining-
                    (worker_mib-20)*(usage.live-usage.measured))*1024ull) return -1;
    // Reserve 64 MiB for each remaining category. Top up the normal
    // 20 MiB unknown charge to the same amount for unsampled workers.
    // Only the already admitted siblings may still lack a first sample.
    unsigned missing=0;
    for (const auto& item:workers) {
      if (!item.pid) continue;
      const auto& p=table[item.slot];
      if (p.used && !p.exited && p.pid==item.pid && p.ppid==1 && !p.gui_client &&
          p.coalition[1]==group && p.execs.load()<=1 &&
          budget.gap(item.slot,p,now)!=Budget::Gap::none) ++missing;
    }
    if (missing!=usage.live-usage.measured) return -1;
    int slot=-1;
    unsigned free=0;
    for (unsigned i=0;i<limit;++i) if (!table[i].used) {
      if (slot<0) slot=int(i);
      ++free;
    }
    // Do not begin a burst that cannot fit. Reserve the last ordinary
    // slot and recheck capacity on every spawn under the process lock.
    if (free<=remaining) return -1;
    if (extend) target=count;
    workers[which]={next_pid,slot};
    ++granted;
    return slot;
  }
};

// Only the most recently scheduled pane can sponsor a request. Its
// owner must still be in the same user session and resource coalition.
// Only one attempt per edge and pane. Two private helpers may follow
// a provider started by this pane. No recursive promotion of workers.
struct Window {
  int32_t last[Count]{};
  int32_t provider{};
  Categories categories{};
  int32_t sibling_pid{};
  int sibling_slot{-1};
  uint64_t sibling_time{};
  // Remember only a verified, still queued Storage handshake that was
  // denied for lack of capacity. A new binding cannot reuse the ticket.
  Caller waiting{};
  uint64_t waiting_pane{};
  uint64_t ready_since{}, ready_last{};
  unsigned ready_jobs{};
  bool recovered{};
  bool provider_start(int pid,uint64_t now) const {
    return last[Manager]==pid && categories.started &&
           now>=categories.started && now-categories.started<5000000000ull;
  }
  template<class Process, size_t N, class Clients, class Usage>
  int claim(Caller caller, const Process (&table)[N], const Clients& clients,
            const Process* owner, uint64_t now, int ordinary, bool room, const Usage& usage,
            Service service, int32_t next_pid, const Process* source,
            unsigned spare_mib=0,uint64_t pending_kib=0,unsigned ordinary_limit=N) {
    const auto& pane = clients.pane;
    if (!service || (service>Cloud && service!=StorageKit) || next_pid<=1 || caller.pid<=1 || !caller.session ||
        pane.pid<=1 || pane.pid<=last[service] || size_t(pane.slot) >= N || !pane.time ||
        now < pane.time ||
        !owner || !owner->used || owner->exited || !owner->gui_client ||
        owner->pid <= 1 || owner->pid != clients.pane_owner || owner->host_pid <= 0 ||
        !owner->start_ticks || owner->cred.euid != 501 ||
        !usage.live || !usage.kib) return -1;
    const bool late=now-pane.time>=30000000000ull;
    const bool blocked=!room || size_t(ordinary)>=N || table[ordinary].used || usage.kib>=AppWindow::mem_limit(4608ull*1024);
    unsigned target=Categories::count;
    if (service==Manager && (blocked || usage.measured!=usage.live)) ready_since=0;
    if (service!=Manager && (blocked || (late && (service==Cache || caller.pid!=provider ||
        !provider_start(pane.pid,now))))) return -1;
    // launchd drains the endpoint after a failed spawn. For the second
    // sibling only, retain the normal unknown-task charge and an extra
    // 256 MiB of headroom if the first has not yet had a chance to report.
    if (usage.measured != usage.live) {
      if ((service!=Messages && service!=Cloud) ||
          last[service==Cloud ? Messages : Cloud]!=pane.pid ||
          usage.measured!=usage.live-1 || usage.gap_pid!=sibling_pid ||
          size_t(sibling_slot)>=N || !sibling_time || now<sibling_time ||
          now-sibling_time>=250000000ull || usage.kib>=AppWindow::mem_limit(4096ull*1024)) return -1;
      const auto& sibling=table[sibling_slot];
      if (!sibling.used || sibling.exited || sibling.pid!=sibling_pid || sibling.ppid!=1 ||
          sibling.gui_client || sibling.execs.load()>1) return -1;
    }
    // Caller holds both the process and audit locks.
    const auto* audit = owner->audit.load();
    const auto& p = table[pane.slot];
    if (!p.used || p.exited || p.pid != pane.pid || p.ppid != 1 ||
        p.host_pid <= 0 || !p.start_ticks || p.gui_client || p.execs.load() != 1 ||
        p.cred.euid != 501 || !audit || audit != p.audit.load() || audit->info.session != caller.session ||
        !std::string_view(p.path).starts_with(extensions) ||
        !((p.coalition[0] > 2 && p.coalition[0] == owner->coalition[0]) ||
          (p.coalition[1] > 2 && p.coalition[1] == owner->coalition[1]))) return -1;
    if (!source || source->pid!=caller.pid || source->task!=caller.task) return -1;
    if (service==Manager) {
      const bool storage=source==&p && std::string_view(p.path)==storage_panel &&
                         caller.bound_ns>=pane.time && caller.bound_ns<=now;
      if (blocked) {
        if (!late && storage) {
          waiting=caller;
          waiting_pane=pane.time;
        }
        return -1;
      }
      // Capacity can return in steps, including before the 30 s deadline.
      // A free slot for the manager alone must not consume the queued retry.
      const bool same=storage && waiting_pane==pane.time && waiting.pid==caller.pid &&
          waiting.task==caller.task && waiting.session==caller.session && waiting.bound_ns==caller.bound_ns;
      if (late && (!same || now-pane.time>=120000000000ull)) return -1;
      if (same) {
        const unsigned jobs=Categories::capacity(table,ordinary_limit,ordinary,usage,spare_mib,pending_kib);
        if (!jobs) { ready_since=0; return -1; }
        // launchd retries every second. A partial group needs continuous
        // headroom, not one transient sample during application teardown.
        if (jobs<Categories::core+Categories::count) {
          if (!ready_since || now<ready_last || now-ready_last>2500000000ull) {
            ready_since=now;
            ready_jobs=jobs;
          }
          ready_last=now;
          if (jobs<ready_jobs) ready_jobs=jobs;
          if (now-ready_since<3000000000ull) return -1;
          target=ready_jobs-Categories::core;
        }
      }
    }
    if (service==StorageKit) {
      // Only a Storage panel or its already admitted manager may sponsor
      // this daemon. Never promote unrelated login or disk probes.
      if (usage.live>=AppWindow::task_limit(176) || usage.kib>=AppWindow::mem_limit(4096ull*1024) || !caller.bound_ns ||
          caller.bound_ns<pane.time || caller.bound_ns>now ||
          std::string_view(p.path)!=storage_panel) return -1;
    }
    if (service==Messages || service==Cloud || (service==StorageKit && source!=&p)) {
      if (last[Manager]!=pane.pid || source->pid!=provider || !source->used || source->exited ||
          source->ppid!=1 || source->host_pid<=0 || !source->start_ticks || source->gui_client ||
          source->execs.load()!=1 || source->cred.euid!=501 || source->audit.load()!=audit ||
          std::string_view(source->path)!=manager || usage.kib>=AppWindow::mem_limit(4352ull*1024)) return -1;
    } else if (source!=&p) return -1;
    if (service==Manager) {
      recovered=late;
      waiting={};
      waiting_pane=0;
      ready_since=0;
      provider=next_pid;
      categories={};
      categories.target=target;
      categories.started=now;
    }
    if (service==Messages || service==Cloud) {
      sibling_slot=ordinary;
      sibling_pid=next_pid;
      sibling_time=now;
    }
    last[service] = pane.pid;
    return ordinary;
  }

  template<class Process, size_t N, class Clients, class Budget, class Usage, class Audit>
  int category(unsigned which, const Process (&table)[N], const Clients& clients,
               const Process* owner, const Process* source, const Audit* supplied,
               uint64_t group, uint64_t now, int32_t next_pid, bool room,
               const Budget& budget, const Usage& usage, unsigned limit, unsigned spare_mib=0) {
    const auto& pane=clients.pane;
    if (!room || !owner || !source || !pane.time || now<pane.time ||
        (now-pane.time>=30000000000ull && !provider_start(pane.pid,now)) ||
        pane.pid<=1 || pane.pid!=last[Manager] || size_t(pane.slot)>=N ||
        owner->pid!=clients.pane_owner || !owner->gui_client || source->pid!=provider ||
        source->gui_client || source->execs.load()!=1 || source->coalition[1]!=group ||
        std::string_view(source->path)!=manager) return -1;
    const auto& p=table[pane.slot];
    const auto* audit=owner->audit.load();
    if (!audit || !audit->info.session || (supplied && supplied!=audit) ||
        p.pid!=pane.pid || p.gui_client || p.execs.load()!=1 ||
        !std::string_view(p.path).starts_with(extensions) ||
        !((p.coalition[0]>2 && p.coalition[0]==owner->coalition[0]) ||
          (p.coalition[1]>2 && p.coalition[1]==owner->coalition[1]))) return -1;
    for (const auto* live:{owner,&p,source})
      if (!live->used || live->exited || live->pid<=1 || live->ppid!=1 || live->host_pid<=0 ||
          !live->start_ticks || live->cred.euid!=501 || live->audit.load()!=audit) return -1;
    const bool direct=last[Messages]==pane.pid && last[Cloud]==pane.pid;
    return categories.claim(which,table,limit,budget,usage,now,next_pid,group,direct ? spare_mib : 0);
  }
};
} // namespace idroid::pane_dependency
