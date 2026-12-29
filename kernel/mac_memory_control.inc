// SPDX-License-Identifier: GPL-3.0-or-later
// Included in idroid::proc with the process table and lock in scope.
trap::Sys memory_priority(uint32_t cmd, int32_t pid, uint32_t flags, void* data, size_t size) {
  using trap::Sys;
  const bool list = cmd == 1 || cmd == 35;
  // Read the caller's own record without privilege. Cross-task control
  // requires the guest credential or the actual image's entitlement.
  // Signature lookup and guest copies must run outside the process lock.
  if (cred().euid && !((list || cmd == 8 || cmd == 17) && pid == self().pid)) {
    char value[16]{};
    if (!trap::entitlement(g_exe_path, "com.apple.private.memorystatus", value, sizeof value) ||
        strcmp(value, "true")) return Sys::fail(d::EPERM_);
  }
  auto copy = [&](void* buf, size_t n, bool output = false) {
    return vm::range_in_guest(uintptr_t(data), n) &&
        (output ? copy_local(data, buf, n) : copy_local(buf, data, n)) == ssize_t(n);
  };

  if (cmd == 100) {
    // Group changes are all-or-nothing on a bad buffer or priority. A
    // process may exit between collection and submission, so skip it.
    if (!(flags & 8)) return Sys::ok();  // no priority changes requested
    if (!data || !size || size > 65536 || size % sizeof(PriorityGroupEntry))
      return Sys::fail(d::EINVAL_);
    auto* entries = static_cast<PriorityGroupEntry*>(malloc(size));
    if (!entries) return Sys::fail(d::ENOMEM_);
    const size_t count = size / sizeof(*entries);
    int error = 0;
    if (!copy(entries, size)) error = d::EFAULT_;
    else if (entries[0].version != 1) error = d::EINVAL_;
    for (size_t i = 0; !error && i < count; ++i)
      if (!MemoryPriority::valid(entries[i].priority)) error = d::EINVAL_;
    if (!error) {
      shm::Hold hold(g->lock);
      const auto now = service_clock_ns();
      for (size_t i = 0; i < count; ++i) {
        const auto& e = entries[i];
        if (e.pid <= 1) continue;
        if (Proc* p = by_pid(e.pid); p && !p->exited)
          p->memory.set({e.priority, 0, e.user_data}, false, p->activity, now);
      }
    }
    free(entries);
    return error ? Sys::fail(error) : Sys::ok();
  }
  if (!list) {
    if (pid <= 0) return Sys::fail(d::EINVAL_);
    if (pid == 1 && cmd != 8 && cmd != 17) return Sys::fail(d::EPERM_);
    PriorityProperties props{};
    MemoryLimits limits{};
    if (cmd == 2) {
      if ((flags & ~1u) || !data || size != sizeof props) return Sys::fail(d::EINVAL_);
      if (!copy(&props, sizeof props)) return Sys::fail(d::EFAULT_);
    }
    if (cmd == 7 || cmd == 8) {
      if (!data || size != sizeof limits) return Sys::fail(d::EINVAL_);
      if (cmd == 7 && !copy(&limits, sizeof limits)) return Sys::fail(d::EFAULT_);
    }
    {
      shm::Hold hold(g->lock);
      Proc* p = by_pid(pid);
      if (!p || p->exited) return Sys::fail(d::ESRCH_);
      auto& memory = p->memory;
      switch (cmd) {
        case 2: {
          const int error = memory.set(props, flags & 1, p->activity, service_clock_ns());
          return error ? Sys::fail(error) : Sys::ok();
        }
        case 7:
          memory.limits = limits;
          memory.limits_set = true;
          return Sys::ok();
        case 8:
          limits = memory.limits_set ? memory.limits : MemoryLimits{-1, 0, -1, 0};
          break;
        case 14: case 15:
          memory.elevate(cmd == 14, flags != 0, p->activity, service_clock_ns());
          return Sys::ok();
        case 16:
          memory.manage(flags != 0, p->activity, service_clock_ns());
          return Sys::ok();
        case 17: return Sys::ok(memory.managed);
        default: return Sys::fail(d::EINVAL_);
      }
    }
    return copy(&limits, sizeof limits, true) ? Sys::ok() : Sys::fail(d::EFAULT_);
  }

  const size_t stride = cmd == 35 ? sizeof(PriorityEntryV2) : sizeof(PriorityEntry);
  if (!size) data = nullptr;
  // Keep the common launchd exit query allocation-free. Never touch
  // guest buffers or allocate while holding the process-table lock.
  uint8_t single[sizeof(PriorityEntryV2)];
  uint8_t* snapshot = data ? single : nullptr;
  if (data && !pid) {
    snapshot = static_cast<uint8_t*>(malloc(kMaxProcs * stride));
    if (!snapshot) return Sys::fail(d::ENOMEM_);
  }
  int result;
  {
    shm::Hold hold(g->lock);
    result = priority_snapshot(g->procs, pid, stride, snapshot, size);
  }
  if (data && result > 0) {
    const size_t bytes = pid ? size : size_t(result);
    if (!copy(snapshot, bytes, true)) result = -d::EFAULT_;
  }
  if (!pid) free(snapshot);
  return result < 0 ? Sys::fail(-result) : Sys::ok(result);
}

trap::Sys dirty_control(int32_t pid, int flavor, uint32_t arg) {
  using trap::Sys;
  shm::Hold hold(g->lock);
  Proc* p = by_pid(pid);
  if (!p || (p->exited && flavor != 3)) return Sys::fail(d::ESRCH_);
  const bool owner = p == &self();
  const bool parent = p->ppid == self().pid;
  const auto& caller = cred();
  const bool root = !caller.euid;
  const bool allowed = pid != 1 && (!self().sandboxed || parent) &&
      (root || caller.euid == p->cred.ruid || caller.euid == p->cred.svuid ||
       caller.ruid == p->cred.ruid || caller.ruid == p->cred.svuid);
  const int error = p->activity.change(flavor, arg, owner, parent, root, allowed);
  if (error) return Sys::fail(error);
  if (flavor != 3) {
    const auto now = service_clock_ns();
    p->activity.changed(now);
    if (flavor == 1 || flavor == 2) p->memory.transition(p->activity, now);
  }
  return Sys::ok(flavor == 3 ? p->activity.status() : 0);
}
