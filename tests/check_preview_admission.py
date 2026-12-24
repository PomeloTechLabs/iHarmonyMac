#!/usr/bin/env python3
"""Exercise the desktop spawn and fork branches in a Linux host build."""
from pathlib import Path
import re
import subprocess


def section(source, first, stop):
    if source.count(first) != 1:
        raise ValueError(f"expected one occurrence of {first!r}")
    start = source.index(first)
    return source[start:source.index(stop, start)]


def main():
    root = Path(__file__).resolve().parents[1]
    kernel = root / "kernel"
    build = root / "build/host-tests"
    build.mkdir(parents=True, exist_ok=True)
    proc = (kernel / "proc.cpp").read_text(encoding="utf-8")
    parts = {
        "limits": "\n".join(re.findall(
            r"^constexpr int k(?:MaxProcs|DesktopBudget|DesktopApps|DesktopWeb|DesktopServices|"
            r"DesktopContent|DesktopSupport|ExtraServices|ExtraWeb) = [^;]+;", proc, re.M)),
        "capacity": section(proc, "static bool service_capacity(", "// Use only the dedicated command positions"),
        "request": section(proc, "static bool service_request(", "// The address field"),
        "spawn_sample": section(proc, "    const bool user_child=pressure::DesktopUsage::sample_child("
                                      "self().pid,self().cred.euid);\n    const uint64_t capacity_time", "#endif"),
        "room": section(proc, "    const bool room = capacity && sample_time", "#endif"),
        "spawn": section(proc, "    if (pslot<0 && pressure::DesktopUsage::extra_slots() && room &&",
                         "    // A slot is only a scheduling decision."),
        "fork_sample": section(proc, "  const bool user_child=pressure::DesktopUsage::sample_child("
                                     "self().pid,self().cred.euid);\n  const auto capacity_time", "#endif"),
        "fork": section(proc, "    if (pslot<0 && pressure::DesktopUsage::extra_slots() && capacity &&", "#endif"),
    }
    code = TEST
    for name, source in parts.items():
        code = code.replace(f"@{name}@", source)
    exe = build / "test_preview_admission"
    subprocess.run(["clang++", "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", kernel,
                    "-x", "c++", "-", "-o", exe], input=code.encode(), check=True)
    subprocess.run([exe], check=True, timeout=10)


TEST = r'''
#include <cassert>
#include "mac_pane_dependency.h"
using namespace idroid;
using Usage=pressure::DesktopUsage;
using Reserve=task_memory::LaunchReserve;
@limits@
static_assert(kDesktopBudget+kExtraServices+kExtraWeb==214);
unsigned available=4194304;
// The real capacity parser and cache see a deterministic host, independent of WSL RAM.
#define open(...) 42
#define close(...) ((void)0)
#define read(fd,buf,n) snprintf(buf,n,"MemTotal: 33554432 kB\nMemFree: 100000 kB\nMemAvailable: %u kB\n",available)
#define ILOG(...) ((void)0)
@capacity@
@request@
#undef read
#undef close
#undef open
struct Caller {
  int pid=77;
  struct { unsigned euid=501; } cred;
  bool gui_client=false;
  std::atomic<unsigned> execs{};
  Reserve launch_reserve{};
} caller;
Caller& self() { return caller; }
struct Slot { bool used{}; };
Usage snapshot{4000ull<<10,214,214,0};
Usage usage_now() { return snapshot; }
struct Table {
  Slot procs[kMaxProcs];
  struct { Usage total(Slot*,uint64_t) { return snapshot; } } service_memory;
} table{}, *g=&table;
namespace ipc { bool normal=true; bool host_memory_normal() { return normal; } }
uint64_t tick=1ull<<30, delay=0;
uint64_t service_clock_ns() { return tick; }
int claim(bool forked,bool queue_proxy=false,bool socket_child=false) {
  const bool terminal=false;
  int pslot=-1;
  if (forked) {
    @fork_sample@
    assert(!room); // no terminal-specific reserve
    tick+=delay;
    @fork@
    if (pslot>=0) assert(overflow_hold.mib==320 && overflow_hold.max_exec==1);
  } else {
    const int limit=kDesktopApps, pane_owner=0;
    const char *pane=nullptr, *gpath="/Applications/Example.app/Contents/MacOS/Helper";
    const bool app_request=false, elastic_request=service_request(limit,self().pid,gpath);
    const auto pane_job=pane_dependency::Unknown;
    struct { int pid=0; } sender;
    Reserve overflow_hold{};
    @spawn_sample@
    tick+=delay;
    const auto sample_time=capacity_time ? service_clock_ns() : 0;
    @room@
    @spawn@
    if (pslot>=0) assert(overflow_hold.mib==320 && !overflow_hold.max_exec);
  }
  return pslot;
}
int main() {
      assert(service_capacity("MemTotal: 24449524 kB\nMemFree: 353752 kB\nMemAvailable: 8525824 kB\n"));
    {
      bool grow=true;
      assert(service_capacity("MemTotal: 24449524 kB\nMemFree: 353752 kB\nMemAvailable: 9525824 kB\n",&grow) && !grow);
      assert(service_capacity("MemTotal: 24449524 kB\nMemFree: 1310720 kB\nMemAvailable: 7340032 kB\n",&grow) && grow);
      assert(service_capacity("MemTotal: 24449524 kB\nMemFree: 1310720 kB\nMemAvailable: 7340031 kB\n",&grow) && !grow);
      assert(service_capacity("MemTotal: 24449524 kB\nMemAvailable: 7340032 kB\n",&grow) && !grow);
      assert(service_capacity("MemTotal: 24449524 kB\nMemFree: 7340033 kB\nMemAvailable: 7340032 kB\n",&grow) && !grow);
      grow=true;
      assert(!recent_capacity(0,&grow) && !grow);
      unsigned spare=1;
      assert(!recent_capacity(0,&grow,&spare) && !grow && !spare);
      assert(service_capacity("MemTotal: 24449524 kB\nMemAvailable: 4980736 kB\n",&grow,&spare));
      assert(!grow && spare==640);
      assert(service_capacity("MemTotal: 24449524 kB\nMemAvailable: 4980735 kB\n",&grow,&spare));
      assert(!grow && spare==639);
      assert(service_capacity("MemTotal: 24449524 kB\nMemAvailable: 4915200 kB\n",&grow,&spare));
      assert(spare==608);
      assert(service_capacity("MemTotal: 24449524 kB\nMemAvailable: 3670016 kB\n",&grow,&spare) && !grow && !spare);
      assert(!service_capacity("MemTotal: 24449524 kB\nMemAvailable: 3670015 kB\n",&grow,&spare) && !spare);
      spare=1;
      assert(!service_capacity("MemTotal: 8388608 kB\nMemAvailable: 5000000 kB\n",&grow,&spare) && !spare);
      assert(service_capacity("MemTotal: 12000000 kB\nMemFree: 1048576 kB\nMemAvailable: 4194304 kB\n",&grow,&spare) && grow && spare==640);
      assert(service_capacity("MemTotal: 12000000 kB\nMemAvailable: 2097152 kB\n",&grow,&spare) && !grow && !spare);
      assert(!service_capacity("MemTotal: 12000000 kB\nMemAvailable: 2097151 kB\n",&grow,&spare) && !spare);
      assert(service_capacity("MemTotal: 16777216 kB\nMemFree: 1048576 kB\nMemAvailable: 5242880 kB\n",&grow,&spare) && grow && spare==640);
      assert(service_capacity("MemTotal: 16777216 kB\nMemAvailable: 2621440 kB\n",&grow,&spare) && !grow && !spare);
      assert(!service_capacity("MemTotal: 16777216 kB\nMemAvailable: 2621439 kB\n",&grow,&spare) && !spare);
      assert(service_capacity("MemTotal: 33554432 kB\nMemFree: 1572864 kB\nMemAvailable: 7864320 kB\n",&grow,&spare) && grow && spare==640);
      assert(service_capacity("MemTotal: 33554432 kB\nMemAvailable: 4194304 kB\n",&grow,&spare) && !grow && !spare);
      assert(!service_capacity("MemTotal: 33554432 kB\nMemAvailable: 4194303 kB\n",&grow,&spare) && !spare);
      spare=1;
      assert(!service_capacity("MemTotal: 24449524 kB\n",&grow,&spare) && !spare);
    }
    assert(!service_capacity("MemTotal: 24449524 kB\n"));
    assert(!service_capacity("MemTotal: 24449524 kB\nMemAvailable: 3670015 kB\n"));
    assert(service_capacity("MemTotal: 16777216 kB\nMemAvailable: 7340032 kB\n"));
    assert(!service_capacity("MemTotal: 8388608 kB\nMemAvailable: 7340032 kB\n"));
    assert(!service_capacity("MemTotal: 24449524 kB\nMemAvailable: 24449525 kB\n"));
    assert(!service_capacity("MemTotal: -1 kB\nMemAvailable: 3670016 kB\n"));
    assert(!service_capacity("MemTotal: 24449524 kB\nMemAvailable: 3670016 bytes\n"));
    assert(!service_capacity("MemTotal: 24449524 kB\nMemAvailable: 3670016 kB"));
    assert(!service_capacity("MemTotal: 18446744073709551616 kB\nMemAvailable: 3670016 kB\n"));
    assert(service_capacity("MemTotal: 20971520 kB\nMemAvailable: 3670016 kB\n"));
  for (int i=0;i<214;++i) table.procs[i].used=true;
  assert(claim(false)<0 && claim(true)<0 && Usage::extra_slots()==64);
  available+=2*640*1024;
  tick+=1ull<<30;
  assert(claim(false)==214 && claim(true)==214);
  tick+=499999999;
  delay=1;
  assert(claim(false)<0); // cached sample expires while waiting for lock
  delay=0;
  tick=3ull<<30;
  assert(claim(true)==214);
  tick+=499999999;
  delay=1;
  assert(claim(true)<0);
  delay=0;
  caller.cred.euid=0;
  assert(claim(false)<0 && claim(true)<0);
  caller.cred.euid=501;
  caller.pid=1;
  assert(claim(false)<0 && claim(true)<0);
  caller.pid=77;
  assert(claim(false,true)<0 && claim(false,false,true)<0);
  ipc::normal=false;
  assert(claim(false)<0 && claim(true)<0);
  ipc::normal=true;
  --snapshot.measured;
  assert(claim(false)<0 && claim(true)<0);
  ++snapshot.measured;
  snapshot.pending_kib=320ull<<10;
  snapshot.kib=Usage::active_ceiling_kib()-(640ull<<10)+1;
  assert(claim(false)<0 && claim(true)<0);
  --snapshot.kib;
  for (int i=214;i<278;++i) {
    assert(claim(false)==i && claim(true)==i);
    table.procs[i].used=true;
  }
  assert(claim(false)<0 && claim(true)<0);
  puts("First-run capacity, spawn and fork guards, cached readings and 64 overflow slots passed");
}
'''


if __name__ == "__main__":
    main()
