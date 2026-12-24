// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <ctime>

namespace idroid::drag_meter {
// Cumulative client-side counters for this process. WaitCompletions is
// deliberately excluded. Concurrent calls can overlap the main thread
// and a call can start before the interval where its completion is seen.
struct ClientWork {
  uint64_t calls{}, us{}, batches{}, batch_us{};
  template <typename Times>
  static ClientWork sample(const Times& t) {
    return {t.methods + t.other, t.method_us + t.other_us, t.batches, t.batch_us};
  }
  bool covers(const ClientWork& earlier) const {
    return calls >= earlier.calls && us >= earlier.us &&
           batches >= earlier.batches && batch_us >= earlier.batch_us;
  }
};
// One HID producer and one display consumer. Never block presentation
// for tracing. "move" is the most recent enqueued input at submission,
// not proof that this frame already includes the corresponding event.
struct Frame {
  uint64_t down{}, input{}, submit{}, take{}, ready{}, returned{}, done{};
  uint32_t move{}, swap{}, surface{};
  uint64_t begin{}, panel[5]{}, begin_cpu{}, done_cpu{};
  ClientWork begin_work{}, done_work{};
};
struct Timeline {
  std::atomic_flag busy = ATOMIC_FLAG_INIT;
  std::atomic<uint64_t> active{};
  Frame frames[128]{};
  unsigned count{}, move{};
  uint64_t input{};
  struct Begin { uint32_t id; uint64_t ns, cpu; ClientWork work; };
  Begin begins[16]{};
  void start(uint64_t down) {
    active.store(0);
    if (busy.test_and_set(std::memory_order_acquire)) return;
    count = move = 0;
    input = 0;
    for (auto& b : begins) b = {};
    active.store(down);
    busy.clear(std::memory_order_release);
  }
  void enqueue(unsigned index, uint64_t ns) {
    if (busy.test_and_set(std::memory_order_acquire)) return;
    move = index;
    input = ns;
    busy.clear(std::memory_order_release);
  }
  void begin(uint32_t id, uint64_t ns, uint64_t cpu = 0, ClientWork work = {}) {
    if (!active.load() || busy.test_and_set(std::memory_order_acquire)) return;
    begins[id % 16] = {id, ns, cpu, work};
    busy.clear(std::memory_order_release);
  }
  Frame submit(uint32_t id, uint32_t surface, uint64_t ns) {
    if (!active.load() || busy.test_and_set(std::memory_order_acquire)) return {};
    Frame f{};
    auto& b = begins[id % 16];
    if (b.id == id) {
      if (b.ns <= ns) {
        f.begin = b.ns;
        f.begin_cpu = b.cpu;
        f.begin_work = b.work;
      }
      b = {};
    }
    if (move && input && input <= ns) {
      f.down = active.load();
      f.input = input;
      f.submit = ns;
      f.move = move;
      f.swap = id;
      f.surface = surface;
    }
    busy.clear(std::memory_order_release);
    return f;
  }
  void finish(const Frame& f) {
    if (!f.down || busy.test_and_set(std::memory_order_acquire)) return;
    if (f.down == active.load()) frames[count++ % 128] = f;
    busy.clear(std::memory_order_release);
  }
  // Only the HID producer may start a new interval. A display worker
  // arriving during export sees active == 0 and leaves the records alone.
  template<class Emit>
  unsigned stop(Emit emit) {
    if (!active.exchange(0) || busy.test_and_set(std::memory_order_acquire)) return 0;
    const unsigned end = count;
    busy.clear(std::memory_order_release);
    const unsigned first = end > 128 ? end - 128 : 0;
    for (unsigned i=first; i<end; ++i) emit(frames[i%128]);
    return end-first;
  }
};
// Only the HID thread starts and stops intervals. Only the main thread
// writes completed calls. Never wait on the other thread in either path.
// Futex waits are nested inside receive-only calls. A wake includes
// changes before kernel entry and interruptions, not just delivered IPC.
enum Kind { Send, Receive, Rpc, Wait, IO, Mach, Bsd, Protect, Maximum, Copy, Wake, TimedOut, Kinds };
// Receive-only, successful deliveries that had to wait. The before/after
// split is relative to enqueue of the message actually taken. A notification
// can race with a waiter, and an earlier wake can concern a different port.
struct Delivery {
  int32_t sender{};
  uint32_t id{}, count{};
  uint64_t before{}, after{};
  uint64_t total() const { return before + after; }
};
struct Deliveries {
  Delivery slots[24]{};
  uint32_t missing{};
  uint64_t missing_ns{};
  void record(int32_t sender, uint32_t id, uint64_t start, uint64_t queued, uint64_t end) {
    if (!start || end < start) return;
    if (queued && queued <= end) {
      for (auto& d : slots) {
        if (d.count && (d.sender != sender || d.id != id)) continue;
        d.sender = sender;
        d.id = id;
        ++d.count;
        const auto cut = queued < start ? start : queued;
        d.before += cut - start;
        d.after += end - cut;
        return;
      }
    }
    ++missing;
    missing_ns += end - start;
  }
};
struct Stats {
  uint64_t ns[Kinds]{}, count[Kinds]{}, longest_ns{}, cpu_ns{};
  uint64_t limits[8]{};
  int longest_call{};
  Deliveries arrivals;
};
// A local send can mark both sides of IpcHold using the receiver's
// monotonic clock. Zero means that this path was not sampled.
// The previous mach_msg on the sending worker may itself be a blocking
// receive. Keep its time separate from work after return. CPU belongs to
// the complete return-to-send interval, never to a clipped fraction.
struct SenderWindow {
  uint64_t start{}, returned{}, cpu{};
  unsigned mode{};
  bool valid(uint64_t entered) const {
    return mode && mode<=3 && start && start<=returned && returned<=entered && cpu<=entered-returned;
  }
};
struct LastCall {
  uint64_t epoch{}, start{}, returned{}, cpu{};
  unsigned mode{};
  SenderWindow until(uint64_t gesture, uint64_t ticks, uint64_t entered) const {
    if (!gesture || epoch!=gesture || !cpu || ticks<cpu) return {};
    SenderWindow w{start,returned,ticks-cpu,mode};
    return w.valid(entered) ? w : SenderWindow{};
  }
};
// Private to this process. Both operations run under the existing IPC
// lock. A collision, different gesture, or reused message loses detail
// instead of borrowing a neighbor's timing. Never grow the shared Msg.
struct SenderLog {
  static constexpr unsigned capacity=128;
  struct Entry { uintptr_t key; uint64_t entered, epoch; SenderWindow window; };
  Entry entries[capacity]{};
  Entry& slot(uintptr_t key) { return entries[(key>>7)%capacity]; }
  void record(uintptr_t key,uint64_t entered,uint64_t epoch,SenderWindow window) {
    slot(key)={key,entered,epoch,window};
  }
  SenderWindow take(uintptr_t key,uint64_t entered,uint64_t epoch) {
    auto& e=slot(key);
    if (!entered || !epoch || key!=e.key || entered!=e.entered || epoch!=e.epoch) return {};
    const auto result=e.window;
    e={};
    return result;
  }
};
struct SendTimes {
  uint64_t entered{}, locked{};
  SenderWindow worker{};
  bool valid(uint64_t queued) const {
    return entered && entered<=locked && locked<=queued;
  }
};
// Main-thread deliveries are serialized. Keep timestamps only, with no
// message bodies or ports. The HID thread clips the waits after Meter::end,
// never in a presentation callback or while holding a shared lock.
struct WaitHistory {
  struct Span {
    uint64_t start, cut, end;
    int32_t sender;
    uint32_t id;
    uint64_t deadline;
    SendTimes self;
  };
  static constexpr unsigned capacity = 4096;
  Span spans[capacity];
  unsigned first{}, used{};
  uint64_t dropped_through{};
  bool incomplete{};
  void reset() { first=used=0; dropped_through=0; incomplete=false; }
  const Span& at(unsigned i) const { return spans[(first+i)%capacity]; }
  bool covers(uint64_t from) const { return !incomplete && from>=dropped_through; }
  void record(uint64_t start, uint64_t queued, uint64_t end, int32_t sender, uint32_t id,
              uint64_t timer_delay = 0, SendTimes self = {}) {
    if (!start || !queued || end<start || end<queued ||
        (used && start<at(used-1).end)) {
      incomplete=true;
      return;
    }
    // Zero marks an ordinary message. Timer delay is encoded as ns + 1
    // so even an expiry observed exactly at its deadline is recognizable.
    const auto deadline = !timer_delay ? 0 : timer_delay-1 >= queued ? 1 : queued-(timer_delay-1);
    // A long gesture can outlive both rings. Keep complete intervals at
    // the tail and never interpret an overwritten wait as zero latency.
    if (used==capacity) {
      dropped_through=at(0).end;
      first=(first+1)%capacity;
      --used;
    }
    if (timer_delay || !self.valid(queued)) self={};
    spans[(first+used++)%capacity]={start, queued<start ? start : queued, end, sender, id, deadline, self};
  }
  struct Part {
    uint64_t before{}, after{}, longest{};
    int32_t sender{};
    uint32_t id{}, count{};
    uint32_t timers{};
    uint64_t timer_wait{}, timer_late{};
    struct LocalPeak {
      bool sampled{};
      uint64_t until_send{}, lock_wait{}, inside{}, after{};
      unsigned mode{};
      uint64_t prior{}, in_call{}, since_return{}, wall{}, cpu{};
    } local;
  };
  Part between(uint64_t from, uint64_t to) const {
    Part out{};
    if (!covers(from) || to<=from) return out;
    unsigned lo=0, hi=used;
    while (lo<hi) {
      const auto mid=(lo+hi)/2;
      if (at(mid).end<=from) lo=mid+1;
      else hi=mid;
    }
    for (unsigned i=lo;i<used;++i) {
      const auto& s=at(i);
      if (s.start>=to) break;
      if (s.end<=from) continue;
      const auto a=s.start>from ? s.start : from, b=s.end<to ? s.end : to;
      const auto cut=s.cut<a ? a : s.cut>b ? b : s.cut;
      out.before+=cut-a;
      out.after+=b-cut;
      if (s.deadline) {
        ++out.timers;
        const auto at=s.deadline<a ? a : s.deadline>cut ? cut : s.deadline;
        out.timer_wait+=at-a;
        out.timer_late+=cut-at;
      }
      ++out.count;
      if (b-a>out.longest) {
        out.longest=b-a;
        out.sender=s.sender;
        out.id=s.id;
        out.local={};
        if (s.self.entered) {
          // Clip every boundary to the same main-thread wait in this
          // gap. Time before the send includes normal waiting for work.
          const auto clip=[&](uint64_t t) { return t<a ? a : t>cut ? cut : t; };
          const auto entered=clip(s.self.entered), locked=clip(s.self.locked);
          out.local={true,entered-a,locked-entered,cut-locked,b-cut};
          const auto& w=s.self.worker;
          if (w.valid(s.self.entered)) {
            const auto start=clip(w.start), returned=clip(w.returned);
            out.local.mode=w.mode;
            out.local.prior=start-a;
            out.local.in_call=returned-start;
            out.local.since_return=entered-returned;
            out.local.wall=s.self.entered-w.returned;
            out.local.cpu=w.cpu;
          }
        }
      }
    }
    return out;
  }
};
struct Sample {
  uint64_t epoch{}, start{};
};
inline uint64_t nanos(clockid_t id) {
  const int saved = errno;
  timespec t{};
  const bool valid = clock_gettime(id, &t) == 0;
  errno = saved;
  return valid ? uint64_t(t.tv_sec) * 1000000000ull + t.tv_nsec : 0;
}
inline uint64_t main_cpu(int pid) {
  // Linux dynamic clock ID, MAKE_THREAD_CPUCLOCK(tid, CPUCLOCK_SCHED).
  return nanos(static_cast<clockid_t>((~uint32_t(pid) << 3) | 6u));
}
struct Meter {
  std::atomic<int> main{0};
  std::atomic_flag writer = ATOMIC_FLAG_INIT;
  std::atomic<uint64_t> epoch{0};
  Stats stats;
  WaitHistory history;
  void begin(int pid) {
    main.store(0, std::memory_order_release);
    if (writer.test_and_set(std::memory_order_acquire)) return;
    stats = {};
    history.reset();
    stats.cpu_ns = main_cpu(pid);
    epoch.fetch_add(1, std::memory_order_relaxed);
    writer.clear(std::memory_order_release);
    main.store(pid, std::memory_order_release);
  }
  Sample enter(int tid) const {
    if (tid <= 0 || tid != main.load(std::memory_order_acquire)) return {};
    return {epoch.load(std::memory_order_acquire), nanos(CLOCK_MONOTONIC)};
  }
  void delivered(Sample first, int32_t sender, uint32_t id, uint64_t queued,
                 uint64_t timer_delay = 0, SendTimes self = {}) {
    if (!first.start) return;
    const auto end = nanos(CLOCK_MONOTONIC);
    if (writer.test_and_set(std::memory_order_acquire)) return;
    if (main.load(std::memory_order_acquire) && epoch.load(std::memory_order_relaxed) == first.epoch) {
      stats.arrivals.record(sender, id, first.start, queued, end);
      history.record(first.start, queued, end, sender, id, timer_delay, self);
    }
    writer.clear(std::memory_order_release);
  }
  void finish(Sample s, Kind kind, int call, unsigned mask = 0) {
    if (!s.start) return;
    const uint64_t now = nanos(CLOCK_MONOTONIC);
    if (now < s.start || writer.test_and_set(std::memory_order_acquire)) return;
    if (main.load(std::memory_order_acquire) && epoch.load(std::memory_order_relaxed) == s.epoch) {
      const auto elapsed = now - s.start;
      stats.ns[kind] += elapsed;
      ++stats.count[kind];
      if (kind == Maximum) ++stats.limits[mask & 7];
      if (kind != Wake && kind != TimedOut && elapsed > stats.longest_ns) {
        stats.longest_ns = elapsed;
        stats.longest_call = call;
      }
    }
    writer.clear(std::memory_order_release);
  }
  bool end(Stats& out) {
    const int pid = main.exchange(0, std::memory_order_acq_rel);
    if (!pid || writer.test_and_set(std::memory_order_acquire)) return false;
    out = stats;
    writer.clear(std::memory_order_release);
    const uint64_t cpu = main_cpu(pid);
    out.cpu_ns = out.cpu_ns && cpu >= out.cpu_ns ? cpu - out.cpu_ns : 0;
    return true;
  }
};
inline Meter meter;
}  // namespace idroid::drag_meter
