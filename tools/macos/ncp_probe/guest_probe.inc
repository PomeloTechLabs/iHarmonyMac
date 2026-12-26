// Included only in an isolated experiment. Use the existing staggered
// self-sampler with no process-table or IPC lock. Never discard live data.
static void lab_guest(int role, int host, uint64_t now, const task_memory::Sample& sample) {
  struct State { int owner; uint64_t first, since, issued, cpu; unsigned reports; };
  static State state{};
  if (state.owner!=host) state={host,now,now,0,0,0};
  if (state.issued) {
    if (state.reports>=3 || now < state.issued+(state.reports==0 ? 1 : state.reports==1 ? 12 : 40)*1000000000ull) return;
    ++state.reports;
    OH_LOG_Print(LOG_APP, LOG_INFO, 0x1200, "HsmGuestLab",
                 "role=%{public}d pid=%{public}d pass=%{public}u anon=%{public}llu swap=%{public}llu",
                 role,host,state.reports,(unsigned long long)(sample.anon>>10),(unsigned long long)(sample.swap>>10));
    return;
  }
  timespec t{};
  if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID,&t)) return;
  uint64_t cpu=uint64_t(t.tv_sec)*1000000000ull+t.tv_nsec;
  if (!state.cpu || cpu<state.cpu || cpu-state.cpu>100000000ull) {
    state.since=now;
    state.cpu=cpu;
  }
  if (now<state.first+60000000000ull || now<state.since+20000000000ull) return;
  if (!reuse::enabled || reuse::busy.test_and_set(std::memory_order_acquire)) return;
  uint64_t addresses[128];
  unsigned count=reuse::ranges.lab_candidates(addresses,128);
  reuse::busy.clear(std::memory_order_release);
  state.issued=now;
  unsigned advised=0,failed=0;
  const uint64_t start=service_clock_ns();
  for (unsigned i=0;i<count && advised<32;++i) {
    const auto lo=addresses[i];
    if (service_clock_ns()-start>=12000000ull) break;
    // This helper takes a try-lock and rechecks the mapping. PAGEOUT is
    // reversible. Never use FREE or DONTNEED in a running guest here.
    if (!reuse::discard(lo,65536,[&] {
      return madvise(reinterpret_cast<void*>(lo),65536,MADV_PAGEOUT)==0;
    })) ++failed;
    else ++advised;
  }
  const auto us=(service_clock_ns()-start)/1000;
  task_memory::Sample after{};
  if (!task_memory::read_status(host,after)) return;
  OH_LOG_Print(LOG_APP, LOG_INFO, 0x1200, "HsmGuestLab",
               "role=%{public}d pid=%{public}d pass=0 candidates=%{public}u sent=%{public}u failures=%{public}u "
               "us=%{public}llu prev=%{public}llu oldSwap=%{public}llu anon=%{public}llu swap=%{public}llu",
               role,host,count,advised,failed,(unsigned long long)us,
               (unsigned long long)(sample.anon>>10),(unsigned long long)(sample.swap>>10),
               (unsigned long long)(after.anon>>10),(unsigned long long)(after.swap>>10));
}
