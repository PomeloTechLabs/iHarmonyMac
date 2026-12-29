// SPDX-License-Identifier: GPL-3.0-or-later
// Darwin process accounting, shared under the process table lock.
// Priority transitions follow tiann/iDroid kernel/proc.cpp at bd5541f4.
#pragma once
#include "darwin.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace idroid::proc {
struct ServiceActivity {
  enum : uint32_t {
    Track = 1, IdleExit = 2, Defer = 4, Launch = 8, DeferAlways = 16, Shutdown = 32
  };
  uint32_t flags;
  bool busy, external, was_busy;
  bool clean_idle() const {
    return (flags & (Track | IdleExit)) == (Track | IdleExit) && !busy && !external;
  }

  uint32_t status() const {
    return (flags & Track) ? (flags & (Track | IdleExit | Launch)) | (busy ? 4u : 0u) : 0;
  }
  bool idle_after_work() const {
    return (flags & (Track | IdleExit | Launch)) == (Track | IdleExit) &&
           was_busy && !busy && !external;
  }
  // iDroid DirtyState starts clean on first track, then again when
  // both self and external marks clear. Repeated tracking or clearing
  // a launch/defer flag does not begin a new period of inactivity.
  uint64_t idle_since;
  void changed(uint64_t now) {
    if (!(flags & Track) || busy || external) idle_since = 0;
    else if (!idle_since) idle_since = now;
  }
  bool quiet(uint64_t now) const {
    // Voluntary cache notification only. The opt-in paging path
    // additionally requires idle_after_work() (a prior self mark).
    const uint64_t delay = (flags & (Defer | DeferAlways)) ? 120000000000ull : 60000000000ull;
    return clean_idle() && !(flags & (Launch | Shutdown)) && idle_since &&
           now >= idle_since && now - idle_since >= delay;
  }
  static bool system_helper(const char* path) {
    constexpr char root[] = "/System/Library/";
    constexpr char binary[] = ".xpc/Contents/MacOS/";
    if (strncmp(path, root, sizeof(root) - 1)) return false;
    const char* services = strstr(path + sizeof(root) - 1, "/XPCServices/");
    const char* exe = services ? strstr(services, binary) : nullptr;
    if (!exe) return false;
    const char* name = exe + sizeof(binary) - 1;
    return *name && !strchr(name, '/');
  }
  int change(int flavor, uint32_t arg, bool owner, bool parent, bool admin, bool may_control) {
    if (flavor == 1) {
      if (!owner && !parent && !admin) return darwin::EPERM_;
      if ((arg & (IdleExit | Launch)) && !(arg & Track)) return darwin::EINVAL_;
      if ((arg & (Defer | DeferAlways)) &&
          (!(arg & IdleExit) || (arg & (Defer | DeferAlways)) == (Defer | DeferAlways)))
        return darwin::EINVAL_;
      flags |= arg & (Track | IdleExit | Defer | Launch | DeferAlways | Shutdown);
      return 0;
    }
    if (flavor == 3) return 0;
    if (flavor != 2 && flavor != 4) return darwin::EINVAL_;
    if (!owner && !may_control) return darwin::EPERM_;
    if (!(flags & Track)) return darwin::EINVAL_;
    if (flavor == 2) {
      bool& bit = owner ? busy : external;
      if (bit == bool(arg)) return darwin::EALREADY_;
      bit = arg != 0;
      if (owner && bit) was_busy = true;
      return 0;
    }
    if (!(arg & (Launch | Defer | DeferAlways))) return darwin::EINVAL_;
    if (arg & Launch) flags &= ~Launch;
    if (arg & (Defer | DeferAlways)) flags &= ~(Defer | DeferAlways);
    return 0;
  }
};

// macOS memorystatus_control: the first 24 bytes are common to the
// two priority list ABIs. This is guest accounting only. No host
// process scheduling or memory reclamation is requested here.
struct PriorityProperties {
  int32_t priority;
  uint32_t pad;
  uint64_t user_data;
};
struct PriorityEntry {
  int32_t pid, priority;
  uint64_t user_data;
  int32_t limit;
  uint32_t state;
};
struct PriorityEntryV2 {
  PriorityEntry base;
  uint64_t start_time;
  uint8_t reserved[96];
};
static_assert(sizeof(PriorityProperties) == 16 && sizeof(PriorityEntry) == 24 &&
              sizeof(PriorityEntryV2) == 128);

struct MemoryLimits {
  int32_t active;
  uint32_t active_attr;
  int32_t inactive;
  uint32_t inactive_attr;
};
struct PriorityGroupEntry {
  int32_t version, pid, priority, probability;
  uint64_t user_data;
  int32_t limit;
  uint32_t state;
  char name[17], pad[3];
};
static_assert(sizeof(MemoryLimits) == 16 && sizeof(PriorityGroupEntry) == 56 &&
              offsetof(PriorityGroupEntry, user_data) == 16);

// Read only complete fields from the checked posix_spawn attribute snapshot.
struct SpawnPriority {
  uint32_t type{};
  uint16_t flags{};
  int32_t priority{};
  static SpawnPriority read(const uint8_t* attr, size_t len) {
    SpawnPriority p{};
    if (len >= 40) memcpy(&p.type, attr + 36, 4);
    if (len >= 72) {
      memcpy(&p.flags, attr + 64, 2);
      memcpy(&p.priority, attr + 68, 4);
    }
    return p;
  }
};

// Zero is a newly allocated slot. Keep internal flags separate from the
// public suspended/tracked/dirty bits in the two priority list formats.
struct MemoryPriority {
  static constexpr int32_t default_band = 180, inactive_band = 40;
  uint64_t user_data, idle_since;
  MemoryLimits limits;
  int32_t requested, effective, assertion;
  bool assigned, initialized, managed, elevated, limits_set, priority_updated;
  uint8_t relaunch;

  static bool valid(int32_t priority) { return priority >= -2 && priority <= 210; }
  int32_t current() const { return initialized ? effective : default_band; }
  int32_t base() const { return assigned ? requested : default_band; }
  void apply(int32_t band, const ServiceActivity& activity, uint64_t now, bool elevate = true) {
    if (!band && !activity.clean_idle() && (!managed || assertion)) band = 30;
    if (elevate && elevated) band = std::max(band, inactive_band);
    if (!band && current()) idle_since = now;
    if (band) idle_since = 0;
    initialized = true;
    effective = band;
  }
  int set(const PriorityProperties& props, bool claim, const ServiceActivity& activity, uint64_t now) {
    if (!valid(props.priority)) return darwin::EINVAL_;
    if (claim && !managed) return darwin::EPERM_;
    const bool immediate = props.priority == -2 || (props.priority > 0 && props.priority <= 20);
    const int32_t band = immediate ? 0 : props.priority == -1 ? default_band : props.priority;
    // A prior assertion also counts, even if released before SETEXEC.
    // Dirty-state transitions alone do not constitute a priority request.
    priority_updated = true;
    user_data = props.user_data;
    if (claim) {
      assertion = band;
      const bool active = (activity.flags & ServiceActivity::Track) && !activity.clean_idle();
      apply(active ? std::max(base(), assertion) : assertion, activity, now, !immediate);
    } else {
      assigned = true;
      requested = band;
      apply(std::max(band, assertion), activity, now, !immediate);
    }
    return 0;
  }
  void transition(const ServiceActivity& activity, uint64_t now) {
    apply(std::max(activity.clean_idle() ? 0 : base(), assertion), activity, now);
  }
  void manage(bool on, const ServiceActivity& activity, uint64_t now) {
    managed = on;
    if (!on && assertion) {
      assertion = 0;
      transition(activity, now);
    }
  }
  void elevate(bool on, bool immediate, const ServiceActivity& activity, uint64_t now) {
    if (elevated == on) return;
    elevated = on;
    if (!immediate) return;
    const int32_t band = !initialized && activity.clean_idle() ? 0 : current();
    if (on && band < inactive_band) apply(inactive_band, activity, now);
    if (!on && band == inactive_band) apply(assertion, activity, now);
  }
  void spawn(SpawnPriority p, const ServiceActivity& activity, uint64_t now) {
    // SETEXEC may carry an effective-only priority. Never overwrite an
    // existing assignment by RunningBoard in that case.
    if ((p.flags & 0x8000) && (!(p.flags & 1) || !priority_updated))
      set({p.type == 0x0700 ? 150 : p.priority, 0, 0}, false, activity, now);
    if (p.flags & 0x30) relaunch = (p.flags >> 4) & 3;
  }
  // Additional veto only. The HSM idle CPU, owner, queue and foreground
  // checks still apply. Never shorten the grace period on assertion release.
  bool permits_idle_trim(uint64_t now) const {
    if (assertion || relaunch > 1) return false;
    if (!initialized) return !managed;
    return !effective && idle_since && now >= idle_since && now - idle_since >= 60000000000ull;
  }
  PriorityEntry describe(int32_t pid, bool suspended, const ServiceActivity& activity) const {
    const uint32_t state = (suspended ? 1u : 0u) |
        ((activity.flags & ServiceActivity::Track) ? 8u : 0u) |
        ((activity.busy || activity.external) ? 32u : 0u);
    return {pid, current(), user_data, limits_set ? limits.active : -1, state};
  }
};

// Snapshot only live processes for the list. A single-pid query may
// also inspect an exited child until its parent finishes reaping it.
template<class Pool>
int priority_snapshot(const Pool& pool, int32_t pid, size_t stride, uint8_t* data, size_t capacity) {
  if (pid && !data) return int(stride);
  if (pid && capacity != sizeof(PriorityEntry) && capacity != sizeof(PriorityEntryV2))
    return -darwin::EINVAL_;
  const size_t width = pid ? capacity : stride;
  size_t total = 0;
  for (const auto& p : pool) {
    if (!p.used || (pid ? p.pid != pid : p.exited)) continue;
    if (data) {
      if (capacity - total < width) break;  // only whole entries fit
      const PriorityEntryV2 entry{p.memory.describe(p.pid, p.suspend_count > 0, p.activity), 0, {}};
      memcpy(data + total, &entry, width);
    }
    if (pid) return int(stride);
    total += width;
  }
  return pid ? -darwin::ESRCH_ : int(total);
}

}  // namespace idroid::proc
