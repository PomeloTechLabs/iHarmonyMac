// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <cstddef>
#include <cstring>

namespace idroid::pressure {
struct HostRamTier {
  uint64_t floor_kib{};
  uint64_t expand_avail_kib{};
  uint64_t expand_free_kib{};
  uint64_t launch_ceiling_kib{};
  unsigned extra_slots{};
};

// Guest admission estimates by host MemTotal. The OS group kill threshold
// is unknown. Neither the estimate nor these limits are package PSS.
inline constexpr HostRamTier host_ram_tier(uint64_t total_kib) {
  if (total_kib >= 28ull * 1024 * 1024)
    return {4ull << 20, 7680ull << 10, 1536ull << 10, 8704ull << 10, 64};
  if (total_kib >= 20ull * 1024 * 1024)
    return {3584ull << 10, 7168ull << 10, 1280ull << 10, 5120ull << 10, 0};
  if (total_kib >= 14ull * 1024 * 1024)
    return {1792ull << 10, 4ull << 20, 1ull << 20, 5120ull << 10, 0};
  if (total_kib >= 10ull * 1024 * 1024)
    return {2ull << 20, 4ull << 20, 1ull << 20, 5120ull << 10, 0};
  return {0, 0, 0, 5120ull << 10, 0};
}

// HarmonyOS delivers onMemoryLevel(WARNING/CRITICAL) on transient boot or
// launch spikes and often does not send a follow-up NORMAL callback once
// memory rebounds. Require MemAvailable to stay at or above the tier floor
// before allowing the adaptive pressure loop to self-recover normal admission.
inline constexpr uint64_t host_pressure_recovery_kib(uint64_t total_kib) {
  const uint64_t floor = host_ram_tier(total_kib).floor_kib;
  return floor ? floor : (1536ull << 10);
}

// Read only the first few lines of /proc/meminfo. A truncated, absent or
// malformed MemFree must never look like a host with zero pages left.
struct HostSample {
  uint64_t total{}, available{}, free{};
  bool valid_free{};
  uint64_t page_tables{};
  bool valid_ptes{};
  static HostSample parse(const char* text) {
    auto amount=[](const char* p,uint64_t& out) {
      while (*p==' ' || *p=='\t') ++p;
      if (*p<'0' || *p>'9') return false;
      uint64_t value=0;
      while (*p>='0' && *p<='9') {
        unsigned digit=*p++-'0';
        if (value>(UINT64_MAX-digit)/10) return false;
        value=value*10+digit;
      }
      while (*p==' ' || *p=='\t') ++p;
      if (strncmp(p,"kB\n",3)) return false;
      out=value;
      return true;
    };
    HostSample s{};
    const char* avail=strstr(text,"\nMemAvailable:");
    if (strncmp(text,"MemTotal:",9) || !amount(text+9,s.total) ||
        !avail || !amount(avail+14,s.available) || s.available>s.total) return {};
    const char* row=strstr(text,"\nMemFree:");
    s.valid_free=row && amount(row+9,s.free) && s.free<=s.available;
    const char* pte=strstr(text,"\nPageTables:");
    s.valid_ptes=pte && amount(pte+12,s.page_tables) && s.page_tables<=s.total;
    return s;
  }
};

inline constexpr bool host_pressure_healthy(HostSample host) {
  return host.total > 0 && host.available <= host.total &&
         host.available >= host_pressure_recovery_kib(host.total);
}

// HongMeng HKIP reserves a fixed MMU page-table pool (~2.7% of MemTotal,
// ~320 MiB on 12 GB tablets). Exhausting it fails mmu_pt_prepare and invokes
// kernel OOM even when gigabytes of general RAM remain available.
// Returns 0=normal, 1=elevated (>=70% cap), 2=urgent (>=80% cap), 3=critical (>=92% cap).
inline constexpr uint64_t pte_cap_kib(uint64_t total_kib) {
  return total_kib * 27 / 1000;
}
inline constexpr uint8_t pte_pressure_level(uint64_t total_kib, uint64_t page_tables_kib) {
  if (!total_kib || !page_tables_kib || page_tables_kib > total_kib) return 0;
  const uint64_t cap = pte_cap_kib(total_kib);
  if (!cap) return 0;
  if (page_tables_kib * 100 >= cap * 92) return 3;
  if (page_tables_kib * 100 >= cap * 80) return 2;
  if (page_tables_kib * 100 >= cap * 70) return 1;
  return 0;
}
inline constexpr uint64_t pte_guest_growth_kib(uint64_t current_pte_kib, uint64_t baseline_pte_kib) {
  return (baseline_pte_kib && current_pte_kib > baseline_pte_kib)
             ? (current_pte_kib - baseline_pte_kib)
             : 0;
}
// Hard-blocking launchd spawns on global /proc/meminfo PageTables deadlocks
// cold boot on 12 GB tablets whose HarmonyOS background apps (or larger KERN
// page-table pool) already sit near/above 2.7% before HSM boots. Keep idle
// PTE trimming eager at all times, and only engage pte_crowded admission
// deferral after initial login, at desktop-scale process counts, and once
// this session has materially grown host PageTables above its launch baseline.
inline constexpr bool pte_crowded_admission(uint64_t total_kib, uint64_t current_pte_kib,
                                            uint64_t baseline_pte_kib, unsigned live,
                                            bool first_login) {
  if (first_login || live < 96 || !total_kib || !current_pte_kib || current_pte_kib > total_kib)
    return false;
  if (host_ram_tier(total_kib).floor_kib != (2048ull << 10)) return false;
  if (pte_pressure_level(total_kib, current_pte_kib) < 3) return false;
  if (baseline_pte_kib) return pte_guest_growth_kib(current_pte_kib, baseline_pte_kib) >= (96ull << 10);
  return live >= 112;
}
inline constexpr bool pte_fork_pace_needed(uint64_t total_kib, uint64_t current_pte_kib,
                                           uint64_t baseline_pte_kib) {
  if (!total_kib || !current_pte_kib || current_pte_kib > total_kib) return false;
  if (pte_pressure_level(total_kib, current_pte_kib) < 3) return false;
  return !baseline_pte_kib || pte_guest_growth_kib(current_pte_kib, baseline_pte_kib) >= (64ull << 10);
}

// Publish the tier as a single value, including across a host fork.
inline std::atomic<uint64_t>& runtime_ram_kib() {
  static std::atomic<uint64_t> value{0};
  return value;
}
inline HostRamTier runtime_tier() {
  return host_ram_tier(runtime_ram_kib().load(std::memory_order_relaxed));
}
inline uint64_t runtime_extra_ceiling_kib() {
  return runtime_tier().launch_ceiling_kib - host_ram_tier(0).launch_ceiling_kib;
}
// Search only the caller's existing interactive range. Keep the lower
// positions available for page and input helpers.
template<class Process, size_t N>
int free_ui_slot(const Process (&table)[N],unsigned first,unsigned end,unsigned keep=4) {
  if (first>=end || end>N) return -1;
  int slot=-1;
  for (unsigned k=end;k>first;--k) {
    if (table[k-1].used) continue;
    if (slot<0) slot=int(k-1);
    if (!keep) return slot;
    --keep;
  }
  return -1;
}

// Only for a fresh, page-aligned, shared anonymous mapping before the
// first guest runs. Include a page only after comparing every byte.
template<class Drop>
size_t sparse_zeros(void* mapping, size_t length, size_t page, Drop drop) {
  static constexpr uint8_t zero[16384]{};
  if (!mapping || (page!=4096 && page!=16384) ||
      reinterpret_cast<uintptr_t>(mapping)%page) return 0;
  auto* data=static_cast<uint8_t*>(mapping);
  const size_t end=length-length%page;
  size_t skipped=0,start=0;
  for (size_t i=0;i<end;i+=page) {
    if (!memcmp(data+i,zero,page)) continue;
    if (i>start) {
      if (!drop(data+start,i-start)) return skipped;
      skipped+=i-start;
    }
    start=i+page;
  }
  if (end>start && drop(data+start,end-start)) skipped+=end-start;
  return skipped;
}

// AbilityConstant.MemoryLevel -> XNU NOTE_MEMORYSTATUS_PRESSURE_*.
// UI_HIDDEN describes visibility only. A moderate level clears a prior
// low-memory condition without generating a spurious startup notification.
constexpr uint8_t normal = 1, warning = 2, critical = 4;
// The desktop sampler already observes MemAvailable twice a second.
// Publish its percentage and the *advisory* cache trim state together.
// These signals are for guest queries only, never launch admission.
struct GuestPressure {
  int available{-1};
  bool trim{};

  // iDroid reports elevated pressure to percentage-based clients too.
  // Keep the actual sample intact. A hint must never raise a lower value
  // or become an allocation limit. Only an explicit critical notification
  // can lower a healthy sample into the guest's critical band (<12).
  constexpr int reported(uint32_t notified) const {
    const int pct = available < 0 ? 80 : available;
    if (notified == critical && pct > 11) return 11;
    return (notified == warning || trim) && pct > 20 ? 20 : pct;
  }
  constexpr uint32_t level(uint32_t notified) const {
    const int pct = reported(notified);
    return pct < 12 ? critical : pct < 25 ? warning : normal;
  }

  // One lock-free word across fork. Low seven bits encode 0..100, bit
  // seven records trim, and the remaining bits hold monotonic milliseconds.
  static constexpr uint64_t encode(HostSample host, bool trimming, uint64_t ns) {
    const uint64_t ms = ns / 1000000;
    if (!ms || !host.total || host.available > host.total) return 0;
    const auto percent = static_cast<uint64_t>(__uint128_t(host.available) * 100 / host.total);
    return (ms << 8) | (trimming ? 128 : 0) | percent;
  }
  static constexpr GuestPressure decode(uint64_t word, uint64_t ns) {
    const uint64_t now = ns / 1000000, when = word >> 8;
    if (!when || now < when || now - when >= 2000) return {};
    return {int(word & 127), bool(word & 128)};
  }
};

constexpr uint8_t level(int value) {
  switch (value) {
    case 0: case 4: return normal;
    case 1: case 5: return warning;
    case 2: case 6: return critical;
    default: return 0;
  }
}

// Multiple content workers can put the desktop under pressure while
// each is well below the single-process limit. Only the GUI client
// that owns the pool can decide which pages are safe to release.
struct PoolOwner {
  int32_t pid{};
  int task{-1};
  unsigned pages{};
  uint64_t kib{};
  uint64_t settled_birth{}, newest_birth{};
  bool early{};
};

template<class Process, size_t N, class Budget>
PoolOwner pool_owner(const Process (&procs)[N], uint64_t kib, unsigned measured,
                     unsigned live, uint64_t now, bool pretrim, bool early, const Budget& ledger) {
  PoolOwner result;
  if (!now || !live || measured>live || measured*5<live*4) return result;
  const bool below=kib<3800ull*1024+(pretrim ? 20ull*1024*(live-measured) : runtime_extra_ceiling_kib());
  if (below && !(pretrim && early)) return result;
  const bool partial=below && measured<live;
  for (const auto& app:procs) {
    if (!app.used || app.exited || app.task_gone || !app.gui_client || app.pid<=1 ||
        app.task<0 || app.host_pid<=0) continue;
    unsigned pages=0, confirmed=0;
    uint64_t settled=0, newest=0;
    for (const auto& p:procs) {
      if (!p.used || p.exited || p.task_gone || !p.content_worker || p.content_owner<=2 || p.host_pid<=0 ||
          !p.content_birth || now<p.content_birth) continue;
      if (p.content_owner!=app.coalition[0] && p.content_owner!=app.coalition[1]) continue;
      if (p.content_birth>newest) newest=p.content_birth;
      if (now-p.content_birth<2000000000ull) continue;
      ++pages;
      if (partial && !ledger.pool_member(unsigned(&p-procs),p,now,p.content_birth)) continue;
      if (p.content_birth>settled) settled=p.content_birth;
      ++confirmed;
    }
    if (pages<2) continue;
    // For an early hint, require a single unambiguous owner. Keep the
    // ordinary largest-pool policy once the regular watermark is reached.
    if (below && result.pid) return {};
    // Never resolve an ambiguous pool by dropping its unmeasured owner.
    if (partial && (confirmed<2 || !ledger.pool_member(unsigned(&app-procs),app,now,0))) return {};
    if (confirmed>result.pages) result={app.pid,app.task,confirmed,kib,settled,newest,below};
  }
  return result;
}

// Cached estimate from the service sampler. Never infer pressure from
// unknown task charges alone. This is a trim signal, not an OOM limit.
struct DesktopUsage {
  uint64_t kib{};
  unsigned measured{}, live{};
  uint64_t pending_kib{};
  uint64_t newest_ns{};
  uint64_t measured_kib() const {
    if (!live || measured>live || measured*5<live*4) return 0;
    const auto unseen=20ull*1024*(live-measured);
    return kib>unseen ? kib-unseen : 0;
  }
  static constexpr uint64_t launch_ceiling=host_ram_tier(0).launch_ceiling_kib;
  static void configure_for_ram(uint64_t total_kib) {
    runtime_ram_kib().store(total_kib,std::memory_order_relaxed);
  }
  static bool configure_first_sample(uint64_t total_kib) {
    uint64_t unset=0;
    return total_kib && runtime_ram_kib().compare_exchange_strong(unset,total_kib,std::memory_order_relaxed);
  }
  static void reset_runtime_limits() {
    configure_for_ram(0);
  }
  static uint64_t active_ceiling_kib() {
    return runtime_tier().launch_ceiling_kib;
  }
  static uint64_t extra_ceiling_kib() {
    return runtime_extra_ceiling_kib();
  }
  static unsigned extra_slots() {
    return runtime_tier().extra_slots;
  }
  // A direct user spawn may be the first capacity query in this process.
  static bool sample_child(int parent, unsigned euid) {
    const auto total=runtime_ram_kib().load(std::memory_order_relaxed);
    return parent>1 && euid==501 && (!total || host_ram_tier(total).extra_slots);
  }
  // Fully sampled synchronous work shares the same two budgets as the
  // GUI's direct worker. Neither shared-page estimates nor swap are credit.
  bool fits_launch(unsigned spare_mib,unsigned cost_mib,unsigned charged_expired=0) const {
    const uint64_t ceiling=active_ceiling_kib();
    const uint64_t cost=uint64_t(cost_mib)<<10;
    return live && measured<=live && live-measured==charged_expired &&
           charged_expired<=2 && cost_mib>128*charged_expired && kib && cost<=ceiling &&
           spare_mib>=cost_mib && kib<=ceiling-cost &&
           pending_kib<=ceiling-cost-kib &&
           pending_kib<=(uint64_t(spare_mib-cost_mib)<<10);
  }
  // Last resort only. Do not borrow from the dedicated desktop reserves.
  // The caller samples the host outside the process lock, then checks
  // eligibility, pressure and the same reservation it will publish.
  template<class Process, size_t N>
  int overflow_slot(const Process (&table)[N],unsigned first,uint64_t checked,uint64_t now,
                    unsigned spare_mib,unsigned cost_mib) const {
    const unsigned extra=extra_slots();
    if (!extra || first>=N || extra>N-first || !checked || now<checked || now-checked>=500000000ull ||
        spare_mib>640 || !fits_launch(spare_mib,cost_mib)) return -1;
    for (unsigned i=first;i<first+extra;++i)
      if (!table[i].used) return int(i);
    return -1;
  }
  bool large(bool was_large) const {
    return live && measured<=live && measured*5>=live*4 &&
           kib>=((was_large ? 3968ull : 4096ull)*1024 + extra_ceiling_kib());
  }
  // Only count measured memory when selecting smaller cache owners.
  // One newly spawned process still carries a 20 MiB placeholder.
  bool crowded() const {
    return live>=176 && measured<=live && measured*5>=live*4 &&
           kib>=(((4864ull+20ull*(live-measured))<<10) + extra_ceiling_kib());
  }
  // Check a new GUI or WebContent job *before* creating its proxy. Spare
  // system RAM is not a guarantee that the whole app group may grow.
  // Keep servicing existing windows, login and their XPC dependencies.
  bool defer_window(bool page,unsigned spare_mib) const {
    // A single large application can fill the same memory budget with
    // fewer processes. Check WebContent from the start of the crowded
    // range. Keep the existing threshold for ordinary GUI launches.
    if (live<(page ? 176u : 184u)) return false;
    const unsigned cost=page ? 192u : 128u;
    const auto ceiling=active_ceiling_kib();
    const auto limit=ceiling-(uint64_t(cost)<<10);
    // An app and its helpers can still be growing between polls. When
    // measured memory alone is >=4 GiB (+ tier offset), include those
    // reservations in the ceiling even before reaching the cache-trim
    // threshold. Do not lower the host-surplus gate for an otherwise
    // uncrowded desktop.
    if (!crowded())
      return pending_kib && large(false) &&
             kib>=(((4096ull+20ull*(live-measured))<<10) + extra_ceiling_kib()) &&
             (kib>limit || pending_kib>limit-kib);
    return kib>limit || pending_kib>limit-kib || spare_mib<cost ||
           pending_kib>(uint64_t(spare_mib-cost)<<10);
  }
  // Only pace retryable work while a window, page or worker is growing.
  // Unknown tasks alone must not trigger the 4 GiB pressure threshold.
  // Keep the original 20 MiB charge for the next service and use the
  // same host surplus as first_worker. A saturated reading stays exempt.
  bool wait_for_launch(unsigned spare) const {
    if (!pending_kib || spare>=640 || !large(false) ||
        kib<(((4096ull+20ull*(live-measured))<<10) + extra_ceiling_kib())) return false;
    const uint64_t ceiling=active_ceiling_kib(), extra=20ull<<10;
    const uint64_t room=uint64_t(spare)<<10;
    return kib>ceiling-extra || pending_kib>ceiling-extra-kib ||
           room<extra || pending_kib>room-extra;
  }
  // A GUI app can launch its first worker directly, without xpcproxy.
  // Only borrow one of the existing interactive positions. A new worker
  // on Pro S reached 313208 KiB before its first trim. Charge 320 MiB
  // against both half the host surplus and the active guest budget.
  template<class Parent, size_t N, class Focus>
  bool first_worker(const Parent& p,const Parent (&table)[N],const Focus& focus,uint64_t now,unsigned spare) const {
    if (!(live>=180 && live<=181+extra_slots() && fits_launch(spare,320) &&
           p.used && !p.exited && p.gui_client && p.pid>1 && p.ppid==1 &&
           p.host_pid>0 && p.start_ticks && p.cred.euid==501 && !p.forks &&
           p.pid==focus.front_pid && focus.front_since && focus.front_since<=focus.front_seen &&
           now>=focus.front_seen && now-focus.front_seen<=1000000000ull &&
           now-focus.front_since<=20000000000ull)) return false;
    // NOTE_FORK is published only after the host fork succeeds. Also
    // cover the slot between reservation and that publication.
    for (const auto& child:table) if (child.used && child.ppid==p.pid) return false;
    return true;
  }
  // Shared by fork and spawn. Include tasks still binding to a host
  // process, but don't let unknown-task charges alone trigger a pause.
  // The sampler reserves half the surplus above the tier floor (max 640 MiB).
  // A saturated reading is ample headroom for the regular slot policy.
  // These are trial pacing limits, not an estimate of an OS kill limit.
  bool pause_growth(bool interactive, unsigned surplus_mib) const {
    if (surplus_mib>=640 || live<(interactive ? 184u : 180u) || !large(false)) return false;
    const uint64_t unknown_kib=uint64_t(live-measured)*20*1024;
    return kib>=unknown_kib+(4096ull<<10)+extra_ceiling_kib();
  }
};

// Local cache pressure is independent of the extra launch slots and
// admission ceiling on larger machines. Require fresh ledger updates,
// not just repeated polls of one high reading. No PID-count threshold.
struct SessionTrim {
  static constexpr uint64_t mib=1024, second=1000000000ull;
  // Match the existing direct-worker allowance. A GUI launch may
  // immediately fault in both its window and a family of XPC helpers.
  static constexpr uint64_t gui_limit=(4096-320)*mib;
  uint64_t stamp{}, baseline{}, since{}, start_kib{}, hold_until{}, tight_until{};
  unsigned hot{}, cool{};
  bool active{};

  // Reducing launchd's inherited pages lowers the sum of RssAnon much
  // more than the package PSS. Keep early cache relief during a burst
  // of GUI helpers without treating it as a reason to reject a window.
  static bool helper_burst(const DesktopUsage& u) {
    return u.measured>=160 && u.measured_kib()>=3072*mib && u.pending_kib>=192*mib;
  }

  // On Pro S (24 GiB), 16 GiB laptops/foldables, and 12 GiB compact tablets,
  // tighten the local window budget monotonically so early cache trimming
  // engages well before HMKernel's memory or PageTables watchdog is reached.
  static constexpr uint64_t window_limit(HostRamTier tier) {
    if (tier.floor_kib==2048*mib) return gui_limit-768*mib;
    if (tier.floor_kib==1792*mib) return gui_limit-576*mib;
    return tier.floor_kib==3584*mib ? gui_limit-320*mib : gui_limit;
  }
  static bool exceeds_window_budget(uint64_t current,uint64_t pending,uint64_t limit) {
    return current>=limit-192*mib && (current>limit || pending>limit-current);
  }

  void update(const DesktopUsage& u,HostSample host,uint64_t now) {
    const auto current=u.measured_kib();
    if (!current || !u.newest_ns || now<u.newest_ns || now-u.newest_ns>=6*second ||
        u.newest_ns<stamp) { *this={}; return; }
    if (stamp==u.newest_ns) return;
    const auto tier=host_ram_tier(host.total);
    const bool scarce=tier.floor_kib && host.available<tier.expand_avail_kib &&
                      host.valid_free && host.free<tier.expand_free_kib/2;
    const bool low=tier.floor_kib && host.available<tier.floor_kib+512*mib;
    // File reclamation can replenish MemFree without leaving enough
    // package headroom. Use the same budget at admission and on retry.
    const auto limit=window_limit(tier);
    const bool limited=tier.floor_kib && host.available<tier.expand_avail_kib &&
                       ((limit<gui_limit && exceeds_window_budget(current,u.pending_kib,limit)) ||
                        (u.live>=176 && current>gui_limit));
    // A short run of growth or outstanding launch allocations can fill
    // the remaining headroom before the next round of self reports.
    if (!stamp || u.newest_ns-stamp>=6*second) *this={};
    stamp=u.newest_ns;
    if (!since || now-since>6*second || current<baseline) {
      since=now;
      baseline=current;
    }
    const bool burst=current-baseline>=192*mib || u.pending_kib>=192*mib;
    const bool warm=limited || (scarce && helper_burst(u)) ||
                    current>=4096*mib || (current>=3584*mib && (scarce || burst)) ||
                    (current>=3072*mib && low);
    if (warm) {
      cool=0;
      if (!hot) start_kib=current;
      if (hot<6) ++hot;
      if (hot>=2) active=true;
    } else {
      hot=0;
      hold_until=tight_until=0;
      if (current>=3968*mib) cool=0;
      else if (++cool>=4) active=false;
      return;
    }
    // A launchd retry can arrive ten seconds later. Re-evaluate host
    // headroom from new samples only, never from the retry itself.
    tight_until=active && (low || scarce || limited) && current>=limit-192*mib ? now+2*second : 0;
    // After at least two seconds of trimming, briefly pace only new
    // windows if the footprint is still rising into a tight host.
    // A flat high reading, reservations alone and stale samples cannot
    // renew the hold. It expires even if the pressure worker stalls.
    if (hot>=6 && current>=start_kib+128*mib &&
        (low || (scarce && current>=4096*mib) ||
         (host.valid_free && host.free<512*mib && current>=4608*mib))) {
      hold_until=now+2*second;
      start_kib=current;
    }
  }
  static bool held(uint64_t until,uint64_t now) {
    return now && now<until && until-now<=2*second;
  }
  // A stable desktop can still lack the headroom to open another app.
  // Check only new GUI jobs. Existing windows, their XPC dependencies,
  // terminal commands and desktop services need to keep running.
  static bool reserve_window(const DesktopUsage& u,bool tight) {
    return tight && exceeds_window_budget(u.measured_kib(),u.pending_kib,window_limit(runtime_tier()));
  }
  // On compact Pro S desktops the guest ledger excludes the host UI and
  // can remain below 3800 MiB even while window headroom is exhausted.
  // A reservation, stale sample or estimated missing task is insufficient.
  static bool pool_candidate(const DesktopUsage& u,uint64_t now) {
    const auto limit=window_limit(runtime_tier());
    // R74 had 181/182 and 181/185 valid entries. Allow up to one
    // unknown per 40 tasks, subtract every unknown charge and require
    // fresh observations of the actual owner and workers in pool_owner.
    return limit<gui_limit && u.live && u.measured<=u.live && u.live-u.measured<=u.live/40 &&
           u.measured_kib()>=limit &&
           u.newest_ns && now>=u.newest_ns && now-u.newest_ns<2*second;
  }
  bool allow_pool(const PoolOwner& owner,uint64_t now) const {
    return !owner.early || (active && held(tight_until,now));
  }
  // Settings can request several 96 MiB extension holds before the
  // first one has faulted in. Keep room for the next foreground app.
  static bool pace_discovery(const DesktopUsage& u,uint64_t now,bool trimming) {
    constexpr auto limit=gui_limit-96*mib;
    if (!trimming || !u.newest_ns || now<u.newest_ns || now-u.newest_ns>=2*second) return false;
    return helper_burst(u) ||
           (u.measured_kib()>=3584*mib && (u.kib>limit || u.pending_kib>limit-u.kib));
  }
  // Only an outstanding launch may justify parking one application proxy.
  // Keep room for the proxy's initial unknown charge. A measured footprint
  // that already exceeds the guard must never qualify by waiting it out.
  static constexpr uint64_t window_timeout=14*second;
  static bool window_sample(const DesktopUsage& u,uint64_t now,uint64_t checked,unsigned spare) {
    return checked && now>=checked && now-checked<second/2 && u.newest_ns &&
           now>=u.newest_ns && now-u.newest_ns<2*second && u.kib && u.live &&
           u.live==u.measured && spare>=320 && spare<=640;
  }
  static bool queue_window(const DesktopUsage& u,uint64_t now,uint64_t checked,unsigned spare) {
    return window_sample(u,now,checked,spare) && u.live<184 && u.kib<=window_limit(runtime_tier())-20*mib &&
           u.pending_kib && reserve_window(u,true) && !u.defer_window(false,spare);
  }
  static bool resume_window(const DesktopUsage& u,uint64_t since,uint64_t now,
                            uint64_t checked,unsigned spare,bool held_back) {
    const auto limit=window_limit(runtime_tier());
    return since && now>=since && now-since<window_timeout && u.newest_ns>since &&
           !held_back && window_sample(u,now,checked,spare) && u.live<=184 &&
           u.kib<=limit && u.pending_kib<=limit-u.kib &&
           u.fits_launch(spare,320) && !u.defer_window(false,spare);
  }
  // A prewarm job may also become a foreground navigation. Permit one
  // additional, fully budgeted worker after input on a settled page.
  // A new worker invalidates the single-page condition, and the action
  // must postdate the existing page, so a restore click cannot qualify.
  template<class Focus,class Workers>
  static bool navigation(const Focus& focus,const Workers& workers,const DesktopUsage& u,
                         uint64_t action,uint64_t now,unsigned spare) {
    return workers.live==1 && workers.measured==1 && workers.settled==1 &&
           workers.oldest && action>=workers.oldest && action-workers.oldest>=3*second &&
           focus.front_pid>1 && focus.front_since && action>=focus.front_since &&
           focus.front_seen>=focus.front_since && now>=focus.front_seen && now-focus.front_seen<=second &&
           action>focus.admitted_at && now>=action && now-action<=12*second &&
           u.kib<=4096*mib && !u.pending_kib &&
           workers.largest && workers.largest<=320*mib && u.fits_launch(spare,320);
  }
  // The networking and GPU processes are not pages. Never delay a
  // browser's first WebContent for a local hint. A second page in the
  // same coalition can follow before the first publishes its footprint.
  // After the burst window, recheck both current usage and the worker's
  // short-lived low-headroom signal. A denial extends neither interval.
  template<class Process,size_t N>
  static bool overlap(const Process (&table)[N],uint64_t owner,uint64_t now,
                      const DesktopUsage& usage,bool tight=false) {
    const auto current=usage.measured_kib();
    if (owner<=2 || !now || current<3584*mib) return false;
    for (const auto& p:table) {
      if (!p.used || p.exited || !p.content_worker || p.content_owner!=owner ||
          !p.content_birth || now<p.content_birth) continue;
      if (now-p.content_birth<3*second || (tight && current>=3968*mib)) return true;
    }
    return false;
  }
  // A freshly launched browser may request another page while its first
  // page and helpers are still faulting in. Only stagger this pair on the
  // Pro S tier. A reservation or a short process name is not ownership.
  template<class Process,size_t N>
  static uint64_t second_page_after(const Process (&table)[N],uint64_t owner,uint64_t now,
                                    const DesktopUsage& u,unsigned spare) {
    if (runtime_tier().floor_kib!=3584*mib || owner<=2 || !u.newest_ns ||
        now<u.newest_ns || now-u.newest_ns>=2*second || now>UINT64_MAX-6*second ||
        u.live<160 || u.live>=184 || u.kib<2880*mib || u.kib>=3584*mib ||
        !u.pending_kib || !u.fits_launch(spare,192)) return 0;
    bool client=false;
    uint64_t birth=0;
    for (const auto& p:table) {
      if (!p.used || p.exited) continue;
      if (p.gui_client && (p.coalition[0]==owner || p.coalition[1]==owner)) {
        if (client) return 0;
        client=true;
      }
      if (!p.content_worker || p.content_owner!=owner) continue;
      if (birth || !p.content_birth || now<p.content_birth || now-p.content_birth>=6*second)
        return 0;
      birth=p.content_birth;
    }
    return client && birth ? birth+6*second : 0;
  }
};

struct ResidentProbe {
  unsigned slot;
  int32_t pid;
  uint64_t identity;
  uint32_t anon{};
  uint64_t stamp{};
  uint32_t exec{};
  bool idle_service{};
};

// Local desktop policy, independent of the host's memory level. At high
// occupancy give subscribed guest caches a chance to trim. Bound fanout
// per tick and track the task creation serial, never just the slot.
template<unsigned Slots>
struct DesktopPressure {
  // A local hint must not interrupt service startup or keep clients in
  // low-memory mode for the lifetime of a busy desktop. A tick is one
  // completed 500 ms poll. Incoming host events always bypass this policy.
  struct Client {
    uint64_t identity{};
    uint32_t first{}, sent{};
    bool restored{};
    uint32_t watermark{}, previous{}, sampled{};
    bool pool{};
    uint64_t last_pool_birth{};
    uint64_t pool_kib{};
    bool pool_escalated{};
    bool ineffective{}, escalated{};
    uint64_t surface_epoch{};
    uint32_t surface_at{}, surface_peak{};
    uint32_t last_surface_hint{};
    bool nearly_full{}, advanced_hint{};
    uint64_t resident_stamp{};
    uint32_t resident_exec{};
  } clients[Slots]{};
  static constexpr unsigned grace=6, duration=20;
  uint32_t ticks{};
  bool high{}, early{}, busy{}, large{}, crowded{}, trimming{};
  unsigned remaining{};
  void host_event() {
    high=busy=large=crowded=trimming=false;
    for (auto& c:clients) c={};
    remaining=0;
  }
  void tick(unsigned used, DesktopUsage usage={},bool trim=false) {
    ++ticks;
    const unsigned extra=DesktopUsage::extra_slots();
    if (used>=(early ? 174u : 190u)+extra) busy=true;
    if (used<=(early ? 164u : 180u)+extra) busy=false;
    large=usage.large(large);
    crowded=usage.crowded();
    trimming=trim;
    high=busy || large || trimming;
    remaining=8;
  }
  // Slot occupancy alone says nothing about a particular task's footprint.
  // Require two high samples even for the first hint. Keep the high-water
  // mark across brief drops in task count to avoid repeated cache rebuilds.
  static constexpr unsigned cooldown=120, floorKiB=256*1024, stepKiB=64*1024;
  // Only the first hint to established clients can use the smaller
  // threshold. Keep the existing rules for a newly launched web process
  // and require substantial growth before sending anything again.
  static constexpr unsigned settled=90, establishedKiB=48*1024;
  unsigned threshold(const Client& c,bool idle_service=false) const {
    // One staggered, warning-only trim for long-running subscribers.
    // Do not keep requesting the same cache or disturb a new launch.
    // Quiet system subscribers on Pro S typically use 14–20 MiB each.
    // A single warning lets their own allocators choose what to release.
    if (early && trimming && idle_service && !c.sent && ticks-c.first>=settled) return 12*1024;
    if (crowded && !c.sent && ticks-c.first>=settled) return 32*1024;
    if (trimming && !c.sent && ticks-c.first>=20) return 48*1024;
    return early && !c.sent && ticks-c.first>=settled ? establishedKiB : floorKiB;
  }
  // Probes are queued before tick() increments the counter. A follow-up
  // only measures a client and never makes it eligible for another hint.
  bool follow_up(unsigned index, uint64_t identity) const {
    if ((!early && !large) || !identity || index>=Slots) return false;
    const auto& c=clients[index];
    return c.identity==identity && c.sent && !c.restored && ticks-c.sent==duration-1;
  }
  bool eligible(unsigned index, uint64_t identity) const {
    if (!high || !identity || index>=Slots) return false;
    const auto& c=clients[index];
    return c.identity==identity && (c.sent ? c.restored && ticks-c.sent>=cooldown
                                           : ticks-c.first>=grace);
  }
  bool priority(unsigned index, uint64_t identity) const {
    if (!eligible(index,identity)) return false;
    const auto& c=clients[index];
    // Sample new subscribers promptly, and confirm large readings on the
    // next poll instead of waiting for a full turn through the service list.
    return (!c.sent && ticks-c.first==grace) || c.previous>=threshold(c);
  }
  // Caller holds the IPC table lock. Keep at least half the read budget
  // for the rotating cursor. No task can occur twice in the same batch.
  template<class Task>
  unsigned select_probes(const Task* tasks,unsigned limit,unsigned& cursor,ResidentProbe (&out)[8]) const {
    if (!high || limit>Slots) return 0;
    unsigned count=0, idle=limit;
    auto add=[&](unsigned i) { out[count++]={i,tasks[i].pid,tasks[i].identity}; };
    for (unsigned i=0;i<limit && count<4;++i) {
      const auto& task=tasks[i];
      if (!task.used || !task.memory_listener) continue;
      if (follow_up(i,task.identity) || priority(i,task.identity)) {
        add(i);
        continue;
      }
      // One spare priority position after a full 3.5-4.5 s self-report
      // period. select_probes runs just before the ninth 500 ms tick.
      // Never count the old report twice or assume the service stayed
      // idle. distinct() and sample() recheck both at delivery.
      const auto& c=clients[i];
      if (idle==limit && early && trimming && !c.sent && c.resident_stamp &&
          ticks-c.sampled==8 && c.previous>=threshold(c,true) && eligible(i,task.identity))
        idle=i;
    }
    if (idle<limit && count<4) add(idle);
    const unsigned first=count;
    for (unsigned n=0;n<limit && count<8;++n) {
      if (cursor>=limit) cursor=0;
      const unsigned i=cursor++;
      const auto& task=tasks[i];
      if (!task.used || !task.memory_listener || !eligible(i,task.identity)) continue;
      unsigned j=0;
      while (j<first && out[j].slot!=i) ++j;
      if (j==first) add(i);
    }
    return count;
  }
  // A self-report can cover several 500 ms ticks. Reusing it must never
  // confirm growth, trigger another trim or count as a post-trim reading.
  // The IPC identity was checked again after leaving the process lock.
  bool distinct(const ResidentProbe& p) {
    if (p.slot>=Slots || !p.identity) return false;
    auto& c=clients[p.slot];
    if (c.identity!=p.identity) return false;
    if (!p.stamp) {
      c.previous=0;
      return false;
    }
    if (p.stamp<=c.resident_stamp) return false;
    if (c.resident_stamp && p.exec!=c.resident_exec) {
      // Preserve a pending return to normal and its cooldown. The new
      // image cannot be judged against the previous image's heap.
      c.watermark=0;
      c.previous=0;
      c.ineffective=false;
    } else if (p.stamp-c.resident_stamp>=12000000000ull) {
      // A normal cooldown also creates a gap. Only expire the pending
      // pair of readings, not a confirmed follow-up for the same exec.
      c.previous=0;
    }
    c.resident_stamp=p.stamp;
    c.resident_exec=p.exec;
    return true;
  }
  bool sample(unsigned index, uint64_t identity, uint32_t anonKiB, uint8_t* note=nullptr,
              bool idle_service=false) {
    if (!eligible(index,identity)) return false;
    auto& c=clients[index];
    if (c.sampled==ticks) return false;
    c.sampled=ticks;
    const auto previous=c.previous;
    const auto minimum=threshold(c,idle_service);
    c.previous=anonKiB>=minimum && (!c.sent || uint64_t(anonKiB)>=uint64_t(c.watermark)+stepKiB)
                 ? anonKiB : 0;
    if (!remaining || previous<minimum || !c.previous || !ticks) return false;
    // Stagger trim work across tasks. Restoration takes precedence.
    if ((early || large) && remaining<8) return false;
    // A single escalation per identity between host events. Reuse the
    // warning cooldown, growth margin and two independent readings.
    const bool escalate=note && large && c.ineffective && !c.escalated &&
                        previous>=2*floorKiB && anonKiB>=2*floorKiB;
    if (note) *note=escalate ? critical : warning;
    c.escalated |= escalate;
    c.ineffective=false;
    c.previous=0;
    c.watermark=anonKiB;
    c.last_pool_birth=0;
    c.sent=ticks;
    c.restored=false;
    --remaining;
    return true;
  }
  // IOSurface mappings are outside RssAnon. A large private cache can
  // occupy most of the display pool without a single large heap.
#ifdef MINE_TRIAL_SURFACE_MIB
  static constexpr uint64_t surface_limit_kib=MINE_TRIAL_SURFACE_MIB*1024ull;
#else
  static constexpr uint64_t surface_limit_kib=512ull*1024;
#endif
  // Notify only a subscribed owner, never invalidate or unmap its pixels.
  static constexpr unsigned surface_interval=8;
  bool surface_warning(unsigned index, uint64_t identity, uint64_t epoch,
                       uint64_t sole_kib, uint64_t active_kib) {
    // Under high aggregate private-memory pressure a single
    // cache can own most of a smaller live pool. Ask it to trim at the
    // normal cadence, even if the IOSurface allocator has free space.
    const bool concentrated=(large || trimming) && sole_kib>=224ull*1024 &&
                            sole_kib>=active_kib-active_kib/4;
    if (index>=Slots || !identity || !ticks || sole_kib>active_kib ||
        active_kib>surface_limit_kib || (!concentrated && active_kib<384ull*1024) || sole_kib<128ull*1024)
      return false;
    auto& c=clients[index];
    if (c.identity!=identity || c.surface_at==ticks) return false;
    const bool confirmed=c.surface_at && ticks-c.surface_at==surface_interval &&
                         c.surface_epoch==epoch;
    // A burst can fill the shared pixel pool before the usual minute is
    // up. Advance just one repeat after two readings with <=32 MiB left,
    // a return to normal and at least 64 MiB of additional private pixels.
    // Never shorten the cooldown of an anonymous or browser-pool warning.
    const bool tight=active_kib>=surface_limit_kib-32ull*1024;
    if (c.surface_epoch!=epoch) c.last_surface_hint=0;
    const bool advance=tight && c.nearly_full && c.sent && c.sent==c.last_surface_hint &&
                       !c.advanced_hint && ticks-c.sent>=2*duration && ticks-c.sent<cooldown;
    c.nearly_full=tight;
    c.surface_epoch=epoch;
    c.surface_at=ticks;
    if (!confirmed || !remaining || ticks-c.first<grace ||
        (c.sent && (!c.restored || (ticks-c.sent<cooldown && !advance))) ||
        (c.surface_peak && sole_kib<uint64_t(c.surface_peak)+stepKiB)) return false;
    c.surface_peak=uint32_t(sole_kib);
    c.advanced_hint=advance;
    c.last_surface_hint=ticks;
    c.sent=ticks;
    c.restored=false;
    c.pool=true; // restore after ten seconds even if anonymous usage is low
    c.ineffective=false;
    c.previous=0;
    --remaining;
    return true;
  }
  bool pool_warning(unsigned index, uint64_t identity, const PoolOwner& owner, uint8_t* note=nullptr) {
    if (index>=Slots || !identity || !remaining || !ticks) return false;
    auto& c=clients[index];
    if (c.identity!=identity || ticks-c.first<grace || !owner.settled_birth ||
        owner.newest_birth<owner.settled_birth) return false;
    // A second navigation may create another cache before the regular
    // cooldown ends. Only renew after normal was delivered and a worker
    // born after the last hint has settled. Count in-flight workers in
    // the watermark so that one startup burst cannot trigger twice.
    const bool fresh=c.last_pool_birth && owner.settled_birth>c.last_pool_birth;
    if (c.sent && (!c.restored || ticks-c.sent<(fresh ? duration : cooldown))) return false;
    const bool escalate=note && c.pool_kib && !c.pool_escalated &&
                        (owner.pages>=3 || (owner.pages>=2 && (large || owner.kib>=c.pool_kib+64ull*1024)));
    if (note) *note=escalate ? critical : warning;
    c.pool_escalated |= escalate;
    c.pool_kib=owner.kib;
    c.sent=ticks;
    if (owner.newest_birth>c.last_pool_birth) c.last_pool_birth=owner.newest_birth;
    c.pool=true;
    c.ineffective=false;
    c.restored=false;
    c.previous=0;
    --remaining;
    return true;
  }
  uint8_t take(unsigned index, uint64_t identity, uint32_t anonKiB=0) {
    if (index>=Slots || !identity) return 0;
    auto& c=clients[index];
    if (c.identity!=identity) c={identity,ticks};
    if (c.sent && !c.restored) {
      if (!remaining || ((high || c.pool) && ticks-c.sent<duration)) return 0;
      --remaining;
      // A missing follow-up, a smaller working set or an owner-only
      // warning cannot establish that the process failed to trim.
      c.ineffective=large && !c.pool && c.watermark>=floorKiB && anonKiB>=c.watermark;
      c.restored=true;
      c.pool=false;
      return normal;
    }
    if (!high) {
      c.previous=0;
      c.pool_kib=0;
      c.pool_escalated=false;
    }
    return 0;
  }
};

// Coalesce repeated hints while the task's watcher is busy. Keep the
// most recent occurrence of each level, in order. A warning-only client
// must still observe a warning followed quickly by a return to normal.
struct Pending {
  uint8_t notes[3];
  uint8_t count;
  void push(uint8_t note) {
    if (note != normal && note != warning && note != critical) return;
    unsigned n = 0;
    for (unsigned i = 0; i < count; ++i)
      if (notes[i] != note) notes[n++] = notes[i];
    notes[n++] = note;
    count = n;
  }
  uint8_t latest(uint32_t mask) const {
    for (unsigned i = count; i > 0; --i)
      if (notes[i - 1] & mask) return notes[i - 1];
    return 0;
  }
};
}  // namespace idroid::pressure
