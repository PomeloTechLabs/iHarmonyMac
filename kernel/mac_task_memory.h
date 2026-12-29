// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <bitset>
#include <cstdint>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>

namespace idroid::task_memory {

// Fork-safe stack-buffered procfs read (no fopen/fgets/malloc).
// Guest processes inherit host state via fork() without execve(); calling
// stdio/jemalloc from background watcher threads races with concurrent fork().
inline bool read_proc_file(const char* path, char* buf, size_t cap, size_t& out_len, int* err = nullptr) {
  out_len = 0;
  if (!path || !buf || cap < 2) return false;
  int fd = ::open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    if (err) *err = errno;
    return false;
  }
  size_t total = 0;
  while (total < cap - 1) {
    const ssize_t n = ::read(fd, buf + total, cap - 1 - total);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (err) *err = errno;
      ::close(fd);
      return false;
    }
    if (n == 0) break;
    total += static_cast<size_t>(n);
  }
  ::close(fd);
  buf[total] = '\0';
  out_len = total;
  return total > 0;
}

template <typename Fn>
inline bool for_each_line(const char* text, Fn&& fn) {
  const char* p = text;
  while (*p) {
    const char* nl = strchr(p, '\n');
    const size_t len = nl ? static_cast<size_t>(nl - p) : strlen(p);
    char line[256];
    const size_t copy = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
    memcpy(line, p, copy);
    line[copy] = '\0';
    if (!fn(line)) return false;
    if (!nl) break;
    p = nl + 1;
  }
  return true;
}

struct Sample {
  uint64_t size{}, rss{}, peak{}, anon{}, file{}, swap{}, tables{};

  // An estimate of private pressure, not PSS. Exclude file and shared
  // mappings, in particular the dyld cache inherited by all children.
  uint64_t footprint() const { return anon + swap + tables; }
};

// A spawn can take several samples to reach its working set. This is a
// temporary reservation for pacing optional work, never a measurement.
// Stored in the process slot, zeroed for a new occupant and never inherited.
struct LaunchReserve {
  uint64_t since;
  uint16_t mib;
  uint8_t max_exec;
  enum class Role : uint8_t { ordinary, direct, helper, waiting_page, socket_service, waiting_window } role;
  static constexpr uint64_t lifetime=12000000000ull;
  static constexpr unsigned direct_mib=320;

  static LaunchReserve begin(uint64_t now,bool gui,bool page,bool pane,bool child,bool proxy) {
    // The first exec of a launchd xpcproxy is the requested image. A
    // further exec, or any replacement of a direct child, ends the hold.
    return {now,uint16_t(child ? direct_mib : page ? 192 : gui ? 128 : pane ? 96 : 0),
            uint8_t(proxy),child ? Role::direct : Role::ordinary};
  }
  // A parked xpcproxy is already counted as a task. Start its page
  // allowance only on release, even if the queue outlived the allowance.
  static LaunchReserve parked() { return {0,0,0,Role::waiting_page}; }
  static LaunchReserve queued_window(uint64_t now) { return {now,0,0,Role::waiting_window}; }
  bool waiting_window() const { return role==Role::waiting_window; }
  template<class P,size_t N>
  static bool window_busy(const P (&table)[N]) {
    for (const auto& p:table)
      if (p.used && !p.exited && p.launch_reserve.waiting_window()) return true;
    return false;
  }
  static LaunchReserve agent(uint64_t now,uint16_t cost,bool proxy) {
    return {now,cost,uint8_t(proxy),Role::ordinary};
  }
  void release_page(uint64_t now) {
    if (role==Role::waiting_page) *this=begin(now,false,true,false,false,true);
  }
  bool current(uint64_t now,unsigned exec) const {
    return since && mib && exec<=max_exec && now>=since && now-since<lifetime;
  }
  // A direct worker can replace a helper well after its own launch.
  // On Pro S one replacement came 31 s later. Keep the role for this
  // image, never the parent's charge or timestamp. Helpers have no
  // further descendants in the budget. They measured ~250 MiB each.
  // A fork may enter its first worker image by exec, unlike posix_spawn.
  LaunchReserve worker(uint64_t now,unsigned exec,bool gui,bool terminal,bool forked) const {
    if (terminal || !now || exec>max_exec || now<since) return {};
    if (gui) return begin(now,false,false,false,true,forked);
    if (role!=Role::direct || !since) return {};
    return {now,256,uint8_t(forked),Role::helper};
  }
  // Ordinary tasks may have no launch hold. Every overflow allocation
  // needs a nonzero cost, including a later-generation user helper.
  LaunchReserve overflow_worker(uint64_t now,unsigned exec,bool gui,bool terminal,bool forked) const {
    const auto hold=worker(now,exec,gui,terminal,forked);
    if (hold.mib) return hold;
    return agent(now,terminal ? 128 : direct_mib,forked);
  }
  uint64_t pending(uint64_t now,unsigned exec,uint64_t charged) const {
    if (!current(now,exec)) return 0;
    const uint64_t floor=uint64_t(mib)<<10;
    return charged<floor ? floor-charged : 0;
  }
};
static_assert(sizeof(LaunchReserve)==16);

// A rolling estimate for background service admission. Charge unseen
// processes (including a fork in progress) immediately. PSS and shared
// code are deliberately not added to this estimate.
template<unsigned N>
struct ServiceBudget {
  struct Key {
    int32_t pid, host;
    uint32_t exec;
    uint64_t start;
    bool operator==(const Key&) const = default;
  };
  struct Parent {
    Key image;
    unsigned slot;
  };
  struct Entry {
    Key key;
    uint64_t time, kib;
    bool revisit;
    uint64_t swap{}, checked{}, shared_kib{};
    uint64_t anon{}, resident_at{}, resident_kib{}, cow_kib{};
  } data[N]{};
  static constexpr uint64_t unknown=20*1024, lifetime=12000000000ull;
  static constexpr uint64_t revisit_delay=1000000000ull, growth_kib=4*1024;
  static constexpr uint64_t window_kib=128*1024;
  // Only used for a voluntary early hint with gaps elsewhere in the
  // ledger. An old pid, proxy, pre-exec or pre-navigation report cannot
  // identify a member of the current pool.
  template<class P>
  bool pool_member(unsigned i,const P& p,uint64_t now,uint64_t birth) const {
    if (i>=N || !p.used || p.exited || p.task_gone || p.task<0 ||
        p.host_pid<=0 || !p.start_ticks) return false;
    const auto& e=data[i];
    return e.time && e.time>=birth && e.time<=now && now-e.time<lifetime/2 &&
           e.key==key(p) && e.anon;
  }
  // The pressure observer needs only the latest unadjusted RssAnon.
  // Its samples must be newer than the ordinary admission ledger, which
  // can survive a full missed poll. Do not include swap, PTEs or credit.
  template<class P,class Probe>
  bool resident_sample(unsigned i,const P& p,uint64_t now,Probe& probe) const {
    if (i>=N || !p.used || p.exited || p.task_gone || p.pid!=probe.pid ||
        p.task<0 || unsigned(p.task)!=probe.slot || p.host_pid<=0 || !p.start_ticks) return false;
    const auto& entry=data[i];
    if (!entry.time || entry.time>now || now-entry.time>=lifetime/2 ||
        !(entry.key==key(p)) || (entry.anon>>10)>UINT32_MAX) return false;
    probe.stamp=entry.time;
    probe.exec=entry.key.exec;
    probe.anon=uint32_t(entry.anon>>10);
    return true;
  }
  // The first dependency of an open pane can use the part of the window
  // reserve already charged to its GUI owner. Keep two unknown charges
  // for the new service and an ordinary shell, even for a large owner.
  static_assert(window_kib>2*unknown);
  template<class P>
  uint64_t window_credit(unsigned i,const P& owner,uint64_t now) const {
    if (i>=N || !owner.used || owner.exited || owner.host_pid<=0 || !owner.start_ticks) return 0;
    const auto& last=data[i];
    if (!last.time || now<last.time || now-last.time>=lifetime || last.revisit ||
        !(last.key==key(owner))) return 0;
    constexpr auto cap=window_kib-2*unknown;
    return last.kib<cap ? last.kib : cap;
  }
  // A queued application already occupies part of its own 128 MiB
  // allowance. Use only recent, settled anonymous memory of this exact
  // image. Do not use swap or page tables as evidence of a loaded UI.
  template<class P>
  unsigned loaded_window_mib(unsigned i,const P& owner,uint64_t launched,uint64_t now) const {
    if (!owner.gui_client || !launched) return 0;
    const auto charged=window_credit(i,owner,now);
    if (!charged) return 0;
    const auto& e=data[i];
    if (e.time<launched || now-e.time>=lifetime/2 || (e.anon>>10)>e.kib) return 0;
    const auto mib=(e.anon>>20)<(charged>>10) ? (e.anon>>20) : (charged>>10);
    return mib<64 ? unsigned(mib) : 64;
  }
  enum class Gap : unsigned { none, binding, birth, empty, identity, future, expired };
  struct Total {
    uint64_t kib{};
    unsigned measured{}, live{};
    uint64_t departing_kib{};
    uint64_t shared_swap_kib{};
    Gap gap{};
    int32_t gap_pid{}, gap_host{};
    uint64_t swap_kib{};
    unsigned checked{}, sharing{};
    uint64_t shared_anon_kib{}, gui_kib{};
    unsigned resident_checks{}, resident_sharing{};
    uint64_t pending_kib{};
    uint64_t newest_ns{};
    // Only request the existing staggered self reports when enough swap
    // is present to change a foreground decision. Keep the raw pressure
    // signal and background service budget independent of this review.
    bool review_due(uint64_t now, uint64_t previous) const {
      return now && live && live<=N && measured<=live && measured*5>=live*4 &&
             swap_kib>=window_kib && swap_kib<=kib &&
             (!previous || (now>=previous && now-previous>=lifetime));
    }
    // A foreground XPC handshake was rejected at the 4.5 GiB private
    // pressure boundary. Ask for the same staggered self-reports as
    // WebContent. Only a retry of a bound request may use them. Count
    // one kind of overlap, never a sum of resident and swapped pages.
    // Return a correction for this decision alone, never change total().
    static constexpr uint64_t dependency_limit=4608ull*1024;
    bool probe_swap() const { return swap_kib>=window_kib; }
    uint64_t dependency_overlap(uint64_t now, uint64_t bound, bool room,
                                uint64_t& swap_probe, uint64_t& resident_probe) const {
      if (!room || !bound || bound>now || now-bound>=30000000000ull ||
          !live || live>N || live>=176 || measured!=live ||
          kib<dependency_limit || kib>=dependency_limit+window_kib ||
          swap_kib>kib || shared_swap_kib>swap_kib || shared_anon_kib>kib-swap_kib) return 0;
      const bool swapped=probe_swap();
      auto& probe=swapped ? swap_probe : resident_probe;
      if (!probe || (now>=probe && now-probe>=lifetime)) {
        probe=now;
        return 0;
      }
      const auto n=swapped ? sharing : resident_sharing;
      const auto reports=swapped ? checked : resident_checks;
      if (probe>now || now-bound<500000000ull || n<2 || n>reports || reports>live) return 0;
      // Charge at least half the verified overlap and reserve the full
      // unknown-task charge for the one new helper allowed by the caller.
      const uint64_t half=(swapped ? shared_swap_kib : shared_anon_kib)/2;
      const auto saving=half<window_kib ? half : window_kib;
      return kib+unknown<dependency_limit+saving ? saving : 0;
    }
    static constexpr unsigned reserve_mib(bool scoped, bool window_reserve, bool local) {
      if (!window_reserve) return 0;
      // On Pro S a GUI and its newly launched workers added ~570 MiB
      // before the second XPC request. Charge this to the unowned pool
      // only. Scoped jobs and the global high-water mark are unchanged.
      return local && !scoped ? 640 : 128;
    }
    bool defer(bool scoped, bool window_reserve=false, bool local=false) const {
      // The pre-Safari desktop measured over 4 GiB in these counters.
      // Keep a separate margin for scoped dependencies, existing app
      // pools and late login work. Neither figure is a host OOM limit.
      // Entering Settings through About added 111-113 MiB in two
      // measured sessions. Leave a margin for a new foreground window
      // in both pools. Test only, as deferring login work has a cost.
      const uint64_t limit=((scoped ? 2860ull : 2620ull) - reserve_mib(scoped,window_reserve,local))*1024;
      return kib > limit-unknown;
    }
  };
  template<class P> static Key key(const P& p) {
    return {p.pid,p.host_pid,p.execs.load(),p.start_ticks};
  }
  struct WebWorkers {
    unsigned live{}, measured{};
    uint64_t kib{}, largest{}, oldest{};
    unsigned settled{};
  };
  // This is a subset of total(), never an additional charge. Reuse the same
  // poll and identity checks. A waiting xpcproxy has no content_birth yet.
  template<class P>
  WebWorkers web_workers(const P* procs,uint64_t now,uint64_t owner) const {
    WebWorkers result;
    if (owner<=2 || !now) return result;
    for (unsigned i=0;i<N;++i) {
      const auto& p=procs[i];
      if (!p.used || p.exited || !p.content_worker || p.content_owner!=owner ||
          !p.content_birth || p.content_birth>now) continue;
      ++result.live;
      const auto& entry=data[i];
      if (!entry.time || entry.time<p.content_birth || now<entry.time ||
          now-entry.time>=lifetime || !(entry.key==key(p))) continue;
      ++result.measured;
      // A first post-exec sample can precede most of the page faults.
      // Wait for the follow-up poll before releasing another queued page.
      if (!entry.revisit && entry.time-p.content_birth>=revisit_delay) ++result.settled;
      result.kib+=entry.kib;
      if (entry.kib>result.largest) result.largest=entry.kib;
      if (!result.oldest || p.content_birth<result.oldest) result.oldest=p.content_birth;
    }
    return result;
  }
  // Two early reports can clear revisit before the sample is old enough
  // to satisfy web_workers(). While a proxy waits, avoid treating that
  // first-second measurement as fresh for the entire six-second sweep.
  template<class P>
  static bool web_followup(const P& p,const Entry& last,uint64_t now) {
    return p.content_worker && p.content_birth && now>=p.content_birth &&
           now-p.content_birth>=revisit_delay &&
           (last.time<p.content_birth || last.time-p.content_birth<revisit_delay);
  }
  // A 192-task desktop takes six seconds to scan in batches of 16.
  // A GUI and its helpers can start and exhaust headroom within one
  // such rotation. Prioritize new identities, leaving >= 3/4 of each
  // batch for ordinary sampling. Reuse any remaining priority positions
  // to check startup growth after the initial fork/exec measurement.
  // Never read a slot twice in a poll.
  template<bool Waiting=false, class P, unsigned B>
  unsigned select_batch(const P* procs,unsigned& cursor,unsigned (&slots)[B],uint64_t now) const {
    unsigned used=0, pending=0;
    unsigned follow[B/4 ? B/4 : 1];
    const auto ready=[](const P& p) {
      return p.used && !p.exited && p.host_pid>0 && p.start_ticks;
    };
    for (unsigned n=0;n<N && used<B/4;++n) {
      const unsigned i=(cursor+n)%N;
      const auto& p=procs[i];
      if (!ready(p)) continue;
      const auto& last=data[i];
      if (!last.time || !(last.key==key(p)))
        slots[used++]=i;
      else if (pending<B/4 && now>=last.time) {
        bool due=last.revisit && now-last.time>=revisit_delay;
        if constexpr (Waiting) due=due || web_followup(p,last,now);
        if (due) follow[pending++]=i;
      }
    }
    for (unsigned j=0;j<pending && used<B/4;++j) slots[used++]=follow[j];
    const unsigned early=used;
    for (unsigned n=0;n<N && used<B;++n) {
      const unsigned i=cursor;
      cursor=(cursor+1)%N;
      if (!ready(procs[i])) continue;
      unsigned j=0;
      while (j<early && slots[j]!=i) ++j;
      if (j==early) slots[used++]=i;
    }
    return used;
  }
  template<class P>
  bool record(unsigned i,const P& p,Key old,uint64_t now,const Sample& sample,
              bool checked=false,uint64_t shared_kib=0,
              bool resident_checked=false,uint64_t resident_kib=0) {
    if (i>=N || !p.used || p.exited || old.host<=0 || !old.start ||
        !now || !(key(p)==old) || !sample.rss || !sample.tables) return false;
    const uint64_t kib=sample.footprint()>>10;
    const auto& last=data[i];
    // A fallback scan can finish after the process has published a newer sample.
    if (last.key==old && last.time>=now) return false;
    const bool revisit=!last.time || !(last.key==old) ||
                       (kib>last.kib && kib-last.kib>=growth_kib);
    Entry next{old,now,kib,revisit,sample.swap};
    next.anon=sample.anon;
    // New matching pages cannot retroactively discount an earlier sample.
    if constexpr (requires { p.cow_text_kib.load(); })
      next.cow_kib=p.cow_text_kib.load(std::memory_order_relaxed);
    // Private mappings inherited at fork appear in each task's RssAnon.
    // Never change the raw pressure ledger. Retain only a recent measured
    // difference for a foreground retry, excluding web workers themselves.
    if (resident_checked) {
      next.resident_at=now;
      if (!revisit && resident_kib<=sample.anon/1024 && sample.anon<=sample.rss)
        next.resident_kib=resident_kib<2*window_kib ? resident_kib : 2*window_kib;
    } else if (last.key==old && last.resident_at && now>=last.resident_at &&
               now-last.resident_at<lifetime) {
      next.resident_at=last.resident_at;
      // Any change could be loss of shared pages. Never restore the
      // discount if a subsequent poll happens to return the old size.
      const auto drift=(sample.anon>last.anon ? sample.anon-last.anon : last.anon-sample.anon)/1024;
      if (!revisit && sample.swap==last.swap && drift<last.resident_kib)
        next.resident_kib=last.resident_kib-drift;
    }
    if (checked) {
      next.checked=now;
      if (shared_kib<=sample.swap/1024)
        next.shared_kib=shared_kib<growth_kib ? shared_kib : growth_kib;
    } else if (last.key==old && last.swap==sample.swap && last.checked &&
               now>=last.checked && now-last.checked<lifetime) {
      next.checked=last.checked;
      next.shared_kib=last.shared_kib;
    }
    data[i]=next;
    return true;
  }
  // Keep the reason tied to the exact snapshot used for admission. Never
  // open procfs or copy executable paths while the process table is locked.
  template<class P>
  Gap gap(unsigned i, const P& p, uint64_t now) const {
    const auto& entry=data[i];
    // record() rejects unbound tasks. Preserve the existing validity
    // predicate and only classify a missing or mismatched identity.
    if (entry.time && entry.key==key(p)) {
      if (now<entry.time) return Gap::future;
      return now-entry.time>=lifetime ? Gap::expired : Gap::none;
    }
    if (p.host_pid<=0) return Gap::binding;
    if (!p.start_ticks) return Gap::birth;
    return entry.time ? Gap::identity : Gap::empty;
  }
  template<class P>
  uint64_t cow_credit(unsigned i,const P* procs,uint64_t now) const {
    if constexpr (requires { procs[i].cow_parent; procs[i].ppid; }) {
      const auto& p=procs[i];
      const auto& origin=p.cow_parent;
      const auto& entry=data[i];
      if (!entry.cow_kib || p.ppid<=1 || p.ppid!=origin.image.pid ||
          !origin.image.start || origin.image.host<=0 || origin.slot>=N || origin.slot==i) return 0;
      const auto& parent=procs[origin.slot];
      if (!parent.used || parent.exited || !(key(parent)==origin.image) ||
          gap(origin.slot,parent,now)!=Gap::none) return 0;
      if constexpr (requires { parent.task_gone; })
        if (parent.task_gone || p.task_gone) return 0;
      // Never discount swap, PTEs or more anonymous memory than either
      // of the two currently measured images actually holds.
      const auto parent_anon=data[origin.slot].anon>>10;
      const auto child_anon=entry.anon>>10;
      uint64_t credit=entry.cow_kib;
      if (credit>parent_anon) credit=parent_anon;
      if (credit>child_anon) credit=child_anon;
      return credit<entry.kib ? credit : entry.kib;
    }
    return 0;
  }
  template<class P>
  Total total(const P* procs,uint64_t now,const P* departing=nullptr,
              const P* waiting=nullptr) const {
    Total t;
    // smaps_rollup cannot identify individual shared pages. Exclude both
    // ends of a credited relationship from the resident retry discount,
    // once per slot even for siblings and multi-generation forks.
    std::bitset<N> credited, resident;
    for (unsigned i=0;i<N;++i) {
      const auto& p=procs[i];
      if (!p.used || p.exited) continue;
      ++t.live;
      const auto& entry=data[i];
      const auto missing=gap(i,p,now);
      const auto credit=missing==Gap::none ? cow_credit(i,procs,now) : 0;
      const auto charge=missing==Gap::none ? entry.kib-credit : unknown;
      if constexpr (requires { p.launch_reserve; }) {
        if (p.launch_reserve.mib)
          t.pending_kib+=p.launch_reserve.pending(now,p.execs.load(),charge);
      }
      t.kib+=charge;
      if (missing==Gap::none) {
        // Charge a queued GUI proxy in full. Its own polling must not
        // make the rest of the desktop look freshly sampled.
        if (&p!=waiting && entry.time>t.newest_ns) t.newest_ns=entry.time;
        t.swap_kib+=entry.swap>>10;
        if constexpr (requires { p.cow_parent; }) {
          if (credit) {
            credited[i]=true;
            credited[p.cow_parent.slot]=true;
          }
        }
        if (!p.content_worker && entry.resident_at && now>=entry.resident_at && now-entry.resident_at<lifetime) {
          ++t.resident_checks;
          resident[i]=entry.resident_kib>0 && entry.resident_kib<=charge;
        }
        if (p.gui_client && !p.content_worker && !entry.revisit) t.gui_kib+=charge;
        if (entry.checked && now>=entry.checked && now-entry.checked<lifetime) {
          ++t.checked;
          if (entry.shared_kib) ++t.sharing;
          t.shared_swap_kib+=entry.shared_kib;
        }
        if (&p==departing) t.departing_kib=charge;
        ++t.measured;
      } else {
        if (t.gap==Gap::none) {
          t.gap=missing;
          t.gap_pid=p.pid;
          t.gap_host=p.host_pid>0 ? p.host_pid : 0;
        }
      }
    }
    resident&=~credited;
    if (resident.any()) {
      for (unsigned i=0;i<N;++i) if (resident[i]) {
        ++t.resident_sharing;
        t.shared_anon_kib+=data[i].resident_kib;
        if (procs[i].gui_client && !data[i].revisit) t.gui_kib-=data[i].resident_kib;
      }
    }
    return t;
  }
};

inline bool kib(const char* p, uint64_t& bytes) {
  while (*p == ' ' || *p == '\t') ++p;
  if (*p < '0' || *p > '9') return false;
  uint64_t value = 0;
  while (*p >= '0' && *p <= '9') {
    unsigned digit = *p++ - '0';
    if (value > (UINT64_MAX / 1024 - digit) / 10) return false;
    value = value * 10 + digit;
  }
  while (*p == ' ' || *p == '\t') ++p;
  if (strcmp(p, "kB\n") && strcmp(p, "kB")) return false;
  bytes = value * 1024;
  return true;
}

// Compare only anonymous bytes actually charged by the task ledger.
// On Pro S, rollup Anonymous can be larger than status RssAnon by
// ~268 MiB even on unrelated processes. Never credit that difference.
struct AnonReview {
  uint64_t anon{}, pss{};
  unsigned seen{};
  int error{};
  static constexpr uint64_t guard=4ull<<20;
  uint64_t credit(uint64_t before, uint64_t after=0) const {
    if (error || seen!=3 || !pss || !before) return 0;
    uint64_t charged=before;
    if (anon>before && anon-before>guard) {
      // Require a second status read bracketing this rollup. Never
      // discount a falling or malformed rollup, or a changing heap.
      if (!after || (after>before ? after-before : before-after)>guard) return 0;
      if (after<charged) charged=after;
    } else if (before>anon && before-anon>guard) return 0;
    if (anon<charged) charged=anon;
    if (pss>=charged || charged-pss<guard+1024) return 0;
    // Retain the entire drift allowance and round PSS up one KiB.
    return (charged-pss-guard)/1024-1;
  }
};
inline uint64_t shared_anon(FILE* f, uint64_t expected, AnonReview* review=nullptr) {
  if (review) *review={};
  uint64_t anon=0, pss=0;
  unsigned seen=0;
  char line[256];
  while (fgets(line,sizeof line,f)) {
    if (!strncmp(line,"Anonymous:",10)) {
      if ((seen&1) || !kib(line+10,anon)) return 0;
      seen|=1;
    } else if (!strncmp(line,"Pss_Anon:",9)) {
      if ((seen&2) || !kib(line+9,pss)) return 0;
      seen|=2;
    }
  }
  const AnonReview values{anon,pss,seen,ferror(f)};
  if (review) *review=values;
  return values.credit(expected);
}
inline uint64_t shared_anon_text(const char* text, uint64_t expected, AnonReview* review=nullptr) {
  if (review) *review={};
  uint64_t anon=0, pss=0;
  unsigned seen=0;
  bool bad=false;
  for_each_line(text, [&](const char* line) {
    if (!strncmp(line,"Anonymous:",10)) {
      if ((seen&1) || !kib(line+10,anon)) { bad=true; return false; }
      seen|=1;
    } else if (!strncmp(line,"Pss_Anon:",9)) {
      if ((seen&2) || !kib(line+9,pss)) { bad=true; return false; }
      seen|=2;
    }
    return true;
  });
  if (bad) return 0;
  const AnonReview values{anon,pss,seen,0};
  if (review) *review=values;
  return values.credit(expected);
}
inline bool read_status(int host, Sample& out);
inline uint64_t self_shared_anon(int host, const Sample& before, AnonReview& review) {
  if (host<=0 || !before.anon || before.anon>before.rss) return 0;
  char buf[8192];
  size_t len=0;
  int err=0;
  if (!read_proc_file("/proc/self/smaps_rollup", buf, sizeof buf, len, &err)) {
    review={0,0,0,err};
    return 0;
  }
  const auto result=shared_anon_text(buf,before.anon,&review);
  if (result || review.error || review.seen!=3 || review.anon<=before.anon ||
      review.anon-before.anon<=AnonReview::guard || review.anon>before.size) return result;
  Sample after{};
  if (!read_status(host,after) || after.anon>after.rss || after.swap!=before.swap) return 0;
  return review.credit(before.anon,after.anon);
}

// VmSwap includes inherited pages once per mapping. Only count a verified
// difference from this task's own proportional share, in KiB. Require an
// unchanged total across both procfs reads and round the charge upwards.
inline uint64_t shared_swap(FILE* f, uint64_t expected) {
  uint64_t swap=0, pss=0;
  unsigned seen=0;
  char line[256];
  while (fgets(line,sizeof line,f)) {
    if (!strncmp(line,"Swap:",5)) {
      if ((seen&1) || !kib(line+5,swap)) return 0;
      seen|=1;
    } else if (!strncmp(line,"SwapPss:",8)) {
      if ((seen&2) || !kib(line+8,pss)) return 0;
      seen|=2;
    }
  }
  if (ferror(f) || seen!=3 || swap!=expected || pss>=swap) return 0;
  return (swap-pss)/1024-1;
}
inline uint64_t shared_swap_text(const char* text, uint64_t expected) {
  uint64_t swap=0, pss=0;
  unsigned seen=0;
  bool bad=false;
  for_each_line(text, [&](const char* line) {
    if (!strncmp(line,"Swap:",5)) {
      if ((seen&1) || !kib(line+5,swap)) { bad=true; return false; }
      seen|=1;
    } else if (!strncmp(line,"SwapPss:",8)) {
      if ((seen&2) || !kib(line+8,pss)) { bad=true; return false; }
      seen|=2;
    }
    return true;
  });
  if (bad || seen!=3 || swap!=expected || pss>=swap) return 0;
  return (swap-pss)/1024-1;
}
inline uint64_t self_shared_swap(uint64_t expected) {
  char buf[8192];
  size_t len=0;
  if (!read_proc_file("/proc/self/smaps_rollup", buf, sizeof buf, len)) return 0;
  return shared_swap_text(buf, expected);
}

inline bool parse_line(const char* line, Sample& s, bool& have_rss, bool& have_anon) {
  if (!strncmp(line, "VmSize:", 7)) {
    if (!kib(line + 7, s.size)) return false;
  } else if (!strncmp(line, "VmRSS:", 6)) {
    if (!kib(line + 6, s.rss)) return false;
    have_rss = true;
  } else if (!strncmp(line, "VmHWM:", 6)) {
    if (!kib(line + 6, s.peak)) return false;
  } else if (!strncmp(line, "RssAnon:", 8)) {
    if (!kib(line + 8, s.anon)) return false;
    have_anon = true;
  } else if (!strncmp(line, "RssFile:", 8)) {
    if (!kib(line + 8, s.file)) return false;
  } else if (!strncmp(line, "VmSwap:", 7)) {
    if (!kib(line + 7, s.swap)) return false;
  } else if (!strncmp(line, "VmPTE:", 6)) {
    if (!kib(line + 6, s.tables)) return false;
  }
  return true;
}

inline bool parse(FILE* stream, Sample& out) {
  Sample s{};
  char line[256];
  bool have_rss = false, have_anon = false;
  while (fgets(line, sizeof line, stream)) {
    if (!parse_line(line, s, have_rss, have_anon)) return false;
  }
  if (ferror(stream) || !s.size || !have_rss || !have_anon ||
      s.anon > UINT64_MAX - s.swap || s.anon + s.swap > UINT64_MAX - s.tables) return false;
  if (s.peak < s.rss) s.peak = s.rss;
  out = s;
  return true;
}

inline bool parse_text(const char* text, Sample& out) {
  Sample s{};
  bool have_rss = false, have_anon = false;
  if (!for_each_line(text, [&](const char* line) {
        return parse_line(line, s, have_rss, have_anon);
      }))
    return false;
  if (!s.size || !have_rss || !have_anon ||
      s.anon > UINT64_MAX - s.swap || s.anon + s.swap > UINT64_MAX - s.tables) return false;
  if (s.peak < s.rss) s.peak = s.rss;
  out = s;
  return true;
}

inline bool read_status(int host, Sample& out) {
  if (host <= 0) return false;
  char path[64];
  snprintf(path, sizeof path, "/proc/%d/status", host);
  char buf[8192];
  size_t len = 0;
  if (!read_proc_file(path, buf, sizeof buf, len)) return false;
  return parse_text(buf, out);
}

// Counts are in natural_t words, including on arm64e. Return only complete
// revisions. Unavailable ledger counters and purgeable details stay zero.
inline uint32_t count(int flavor, uint32_t cap) {
  if (flavor == 20) return cap >= 12 ? 12 : 0;
  if (flavor != 22 && flavor != 23) return 0;
  return cap >= 38 ? 38 : cap >= 36 ? 36 : 0;
}

inline uint32_t pack(const Sample& s, int flavor, int32_t* out, uint32_t cap) {
  const auto n = count(flavor, cap);
  if (!n) return 0;
  // VmSize includes reserved guest address space. Never use it as resident
  // memory or as the basis for the physical footprint.
  uint64_t words[19] = {s.size};
  if (flavor == 20) {
    words[1] = s.rss;
    words[2] = s.peak;
    words[5] = 1; // POLICY_TIMESHARE, suspend_count = 0
  } else {
    words[1] = 16384ull << 32; // region_count unknown, guest page_size
    words[2] = s.rss;
    words[3] = s.peak;
    words[6] = s.anon;
    words[8] = s.file;
    words[15] = s.swap; // approximation for compressed memory
    words[18] = s.footprint();
  }
  memcpy(out, words, n * sizeof(*out));
  return n;
}

// arm64 task_vm_info is packed to four bytes. Emit whole revisions only.
// Only the local task has a verified address envelope. A peer's memory
// report cannot describe its extra guest ranges or the local allocator.
inline uint32_t pack_local_vm(const Sample& s, int flavor, int32_t* out, uint32_t cap,
                              uint64_t lo, uint64_t hi, uint64_t remaining) {
  const auto base = pack(s, flavor, out, cap);
  if (base != 38 || cap < 42 || hi <= lo) return base;
  const uint32_t n = cap >= 93 ? 93 : cap >= 89 ? 89 : cap >= 87 ? 87 :
                     cap >= 86 ? 86 : cap >= 84 ? 84 : 42;
  memset(out + base, 0, (n - base) * sizeof(*out));
  memcpy(out + 38, &lo, sizeof lo);
  memcpy(out + 40, &hi, sizeof hi);
  if (n >= 86) memcpy(out + 84, &remaining, sizeof remaining);
  return n;
}
} // namespace idroid::task_memory
