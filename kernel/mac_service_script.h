// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "mac_pressure.h"
#include "mac_task_memory.h"
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <new>
#include <poll.h>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace idroid::trap { unsigned service_socket_demand(uint64_t& stamp); }
namespace idroid::service_script {
// The original guest bootstrap script may recreate an existing keychain
// on ANY error. Only opt in to initial creation on a verified empty volume.
// Never run the helper for a partial installation or an uncertain lookup.
constexpr char checker[]="/usr/libexec/security-checksystem";
constexpr char owner[]="/usr/sbin/systemkeychain";
constexpr char shell[]="/bin/bash";
constexpr char security[]="/usr/bin/security";
constexpr char store[]="/Library/Keychains/System.keychain";
constexpr char store_key[]="/private/var/db/SystemKey";
enum class Result { Skip, Existing, Unverified, Ready, Verify };

// A launchd socket can outlive its job. Once the idle timeout expires
// there is no Mach handshake to sponsor a restart. Observe the original
// listening fd in PID 1 without duplicating, accepting or reading it.
constexpr bool endpoint(std::string_view name) {
  constexpr std::string_view data="/System/Volumes/Data";
  if (name.starts_with(data)) name.remove_prefix(data.size());
  if (name.starts_with("/private/")) name.remove_prefix(8);
  return name=="/var/run/systemkeychaincheck.socket";
}
struct Listener {
  static_assert(std::atomic<ino_t>::is_always_lock_free);
  std::atomic<int> fd{-1};
  std::atomic<ino_t> inode{};
  std::atomic<uint64_t> last_connect{};
  static uint64_t now() {
    timespec t{};
    return clock_gettime(CLOCK_MONOTONIC,&t) ? 0 : uint64_t(t.tv_sec)*1000000000+t.tv_nsec;
  }
  // The accepting service can own the only descriptor by the time
  // launchd dispatches a job. A completed connect to the exact resolved
  // guest socket also counts for at most two ten-second retries.
  void connected(uint64_t stamp) {
    auto prior=last_connect.load();
    while (stamp>prior && !last_connect.compare_exchange_weak(prior,stamp)) {}
  }
  bool recent(uint64_t stamp) const {
    const auto last=last_connect.load();
    return last && stamp>=last && stamp-last<=25000000000ull;
  }
  unsigned demand(uint64_t stamp, uint64_t* observation=nullptr) {
    // A successful connect already qualifies. Avoid up to 1024 fstat
    // calls inside launchd when the fd has moved to another task.
    const auto last=last_connect.load();
    if (observation) *observation=last;
    const unsigned signal=last && stamp>=last && stamp-last<=25000000000ull ? 2u : unsigned(pending());
    return signal | (unsigned(inode.load()!=0)<<2);
  }
  void bound(int descriptor) {
    struct stat st{};
    if (fstat(descriptor,&st) || !S_ISSOCK(st.st_mode) || !st.st_ino) return;
    last_connect.store(0);
    inode.store(st.st_ino);
    fd.store(descriptor);
  }
  static bool matches(int descriptor,ino_t expected) {
    struct stat st{};
    return descriptor>=0 && !fstat(descriptor,&st) && S_ISSOCK(st.st_mode) && st.st_ino==expected;
  }
  bool pending() {
    const auto expected=inode.load();
    if (!expected) return false;
    int hint=fd.load();
    // The bootstrapper can pass its socket to launchd on a different
    // descriptor. Only on a stale hint, search PID 1's low fd table.
    if (!matches(hint,expected)) {
      hint=0;
      while (hint<1024 && !matches(hint,expected)) ++hint;
      if (hint==1024 || inode.load()!=expected) return false;
      fd.store(hint);
    }
    pollfd p{hint,POLLIN,0};
    if (poll(&p,1,0)!=1 || p.revents!=POLLIN) return false;
    int listening=0;
    socklen_t size=sizeof(listening);
    return !getsockopt(p.fd,SOL_SOCKET,SO_ACCEPTCONN,&listening,&size) && listening &&
           matches(p.fd,expected) && inode.load()==expected;
  }
};
// A queued launchd socket job may be deferred beyond the 25 s connect
// window while its client is starting. Under the process table lock,
// retain only an actual denial for the same bound listener and connect.
// Neither a speculative job nor a missed retry can start a new chain.
struct SocketRetry {
  uint64_t connection{}, last{}, served{};
  static constexpr uint64_t interval=15000000000ull;
  static constexpr uint64_t maximum=600000000000ull;
  bool active(unsigned sources,uint64_t observed,uint64_t now) const {
    return sources==4 && observed && observed==connection && observed>served &&
           last>=observed && now>=last && now-last<=interval && now-observed<=maximum;
  }
  void denied(unsigned sources,uint64_t observed,uint64_t now) {
    if (!observed || observed<=served || observed<connection || now<observed || now<last) return;
    if ((sources==6 && now-observed<=25000000000ull) || active(sources,observed,now)) {
      connection=observed;
      last=now;
    }
  }
  void started(uint64_t observed) {
    if (served<observed) served=observed;
    if (connection<=served) connection=last=0;
  }
};
// A new GUI client can block in its very first local socket read,
// before registering a Mach notification. Require the exact connection
// in the original process slot and image, never a coincident app launch.
template<class P, size_t N, class Demand>
bool launching_client(const P (&table)[N],const Demand& demand,uint64_t stamp,uint64_t now) {
  if (!stamp || now<stamp) return false;
  for (const auto& launch:demand.recent) {
    if (launch.pid<=1 || size_t(launch.slot)>=N || !launch.time || stamp<launch.time ||
        now-launch.time>demand.interval) continue;
    const auto& p=table[launch.slot];
    if (p.used && !p.exited && p.pid==launch.pid && p.ppid==1 && p.gui_client &&
        p.cred.euid==501 && p.host_pid>0 && p.start_ticks && p.execs.load()==1 &&
        p.service_connect_ns.load(std::memory_order_acquire)==stamp &&
        demand.application_image(p.path)) return true;
  }
  return false;
}
constexpr unsigned launch_mib=96, child_mib=48;
// Keep space for the GUI's first direct worker, using the same cost
// as LaunchReserve::begin. The chain must finish at or below 180 live tasks.
constexpr unsigned chain_limit=178, worker_mib=task_memory::LaunchReserve::direct_mib;
inline bool fits(pressure::DesktopUsage usage,unsigned spare_mib,unsigned vacancies,
                 bool launching=false,bool resumed=false) {
  // Above the ordinary limit, retain two vacancies and require full
  // host surplus. Charge growing clients and the child at the same time
  // instead of making a client's own reservation block its dependency.
  const unsigned extra_n=pressure::DesktopUsage::extra_slots();
  const uint64_t extra_kib=pressure::DesktopUsage::extra_ceiling_kib();
  if (vacancies<2 || !usage.fits_launch(spare_mib,launch_mib+128)) return false;
  if (usage.live>174+extra_n) {
    // A continuously retried connection can predate the current GUI.
    // Require a settled desktop and another free position in that case.
    // Do not extend the connect interval or start a speculative job.
    const bool settled=resumed && !usage.pending_kib && vacancies>=4 && usage.kib<=(4096ull<<10)+extra_kib;
    return (launching || settled) && usage.live<=chain_limit+extra_n && vacancies>=3 && spare_mib==640 &&
           usage.fits_launch(spare_mib,launch_mib+child_mib+worker_mib);
  }
  return usage.live<=170+extra_n || (usage.live<=174+extra_n && vacancies>=3 &&
                             spare_mib==640 && (!usage.pending_kib ||
                             usage.fits_launch(spare_mib,launch_mib+child_mib+128)));
}

// The original listener can still have a queued request when launchd
// has no room for the daemon and its first child in the ordinary pool.
// Reuse the same interactive range as foreground dependencies, preserving
// four free helpers and the last ordinary vacancy. Never lend to a new
// socket, an unsampled launch or an unbounded series of retries.
constexpr unsigned pair_limit=183;
template<class P, size_t N>
int retry_slot(const P (&table)[N],pressure::DesktopUsage usage,unsigned spare,
               unsigned vacancies,bool resumed,unsigned first,unsigned end) {
  const unsigned extra_n=pressure::DesktopUsage::extra_slots();
  const uint64_t extra_kib=pressure::DesktopUsage::extra_ceiling_kib();
  if (!resumed || !vacancies || spare!=640 || usage.live>pair_limit+extra_n ||
      usage.pending_kib || usage.kib>(4224ull<<10)+extra_kib ||
      !usage.fits_launch(spare,launch_mib+child_mib+worker_mib)) return -1;
  for (const auto& p:table)
    if (p.used && !p.exited && (p.launch_reserve.role==task_memory::LaunchReserve::Role::socket_service ||
        std::string_view(p.path)==owner)) return -1;
  return pressure::free_ui_slot(table,first,end,5);
}

// The original daemon starts a shell which execs the script in place.
// Verify the still-live launchd child, not argv[0] or the shell's name.
template<class Process>
bool authorized(const Process* parent, std::string_view previous) {
  return parent && parent->used && !parent->exited && parent->ppid==1 &&
         !parent->cred.ruid && !parent->cred.euid && parent->path==std::string_view(owner) &&
         (previous==owner || previous==shell || previous=="/bin/sh");
}

using Reserve=task_memory::LaunchReserve;
inline Reserve socket_service(uint64_t now) {
  return {now,launch_mib,1,Reserve::Role::socket_service};
}
constexpr bool helper_image(std::string_view image) {
  return image==shell || image=="/bin/sh" || image==checker;
}

// Only a real launchd job admitted on socket demand carries this ticket.
// Resolve a single child under the process lock. NOTE_FORK arrives after
// host creation, so also reject a sibling still awaiting its host PID.
template<class P, size_t N, class Usage>
int child_slot(const P& parent,const P (&table)[N],unsigned limit,const Usage& total,
               uint64_t now,unsigned spare_mib,unsigned first=0,unsigned end=0) {
  bool borrowed=false;
  if (first>=limit && first<end && end<=N)
    for (unsigned i=first;i<end;++i) if (&table[i]==&parent) { borrowed=true; break; }
  const unsigned extra_n=pressure::DesktopUsage::extra_slots();
  const uint64_t extra_kib=pressure::DesktopUsage::extra_ceiling_kib();
  if (limit>N || !authorized(&parent,owner) || parent.pid<=1 || parent.host_pid<=0 ||
      parent.launch_reserve.role!=Reserve::Role::socket_service ||
      parent.execs.load()!=1 || !parent.launch_reserve.current(now,1) || parent.forks ||
      !total.live || total.live>(borrowed ? pair_limit : chain_limit)+1+extra_n || total.measured>total.live) return -1;
  // The new daemon may be the only row awaiting its first sample.
  // total() already charges the entire 96 MiB for that identity.
  const auto missing=total.live-total.measured;
  if (missing && (missing!=1 || total.gap_pid!=parent.pid || total.gap_host!=parent.host_pid ||
                  total.pending_kib<(launch_mib<<10)-task_memory::ServiceBudget<N>::unknown)) return -1;
  const pressure::DesktopUsage usage{total.kib,total.measured,total.live,total.pending_kib};
  if (total.live>175+extra_n && (spare_mib!=640 ||
      !usage.fits_launch(spare_mib,child_mib+worker_mib,missing))) return -1;
  if (!usage.fits_launch(spare_mib,child_mib+128,missing)) return -1;
  for (const auto& p:table) if (p.used && p.ppid==parent.pid) return -1;
  if (borrowed) {
    if (spare_mib!=640 || total.pending_kib>(uint64_t(launch_mib)<<10) ||
        total.kib>(uint64_t(4224+launch_mib)<<10)+extra_kib) return -1;
    return pressure::free_ui_slot(table,first,end,4);
  }
  int slot=-1;
  for (unsigned i=0;i<limit;++i) if (!table[i].used) {
    if (slot>=0) return slot; // keep the last ordinary vacancy
    slot=int(i);
  }
  return -1;
}

inline bool interpreter(std::string_view header) {
  const auto nl=header.find('\n');
  if (nl==header.npos) return false;
  const auto line=header.substr(0,nl);
  return line.starts_with("#!") && line.substr(2)==shell;
}

template<class Resolve>
Result prepare(bool trusted, std::string_view image, std::string_view root,
               unsigned ruid, unsigned euid, Resolve resolve, const char* native_shell=nullptr,
               const char* native_security=nullptr) {
  if (image!=checker || !trusted || ruid || euid) return Result::Skip;
  if (root.size()<=1 || root.back()=='/') return Result::Unverified;
  char host[4096];
  struct stat st{};
  unsigned present=0;
  for (const auto* file:{store,store_key}) {
    if (resolve(file,false,host)) return Result::Unverified;
    std::string_view path(host);
    if (!path.starts_with(root)) return Result::Unverified;
    path.remove_prefix(root.size());
    constexpr std::string_view data="/System/Volumes/Data";
    if (!path.starts_with(data) || path.substr(data.size())!=file) return Result::Unverified;
    if (!lstat(host,&st)) {
      if (!S_ISREG(st.st_mode) || st.st_size<=0 || st.st_nlink!=1) return Result::Existing;
      ++present;
    } else if (errno!=ENOENT) return Result::Unverified;
    *strrchr(host,'/')=0;
    if (lstat(host,&st) || !S_ISDIR(st.st_mode)) return Result::Unverified;
  }
  if (present==1) return Result::Existing;
  // No PATH search, shell -c, host interpreter or script-provided flags.
  const auto* executable=present ? security : shell;
  const auto* mapped=present ? native_security : native_shell;
  for (const auto* program:{executable,checker}) {
    if (resolve(program,true,host)) return Result::Unverified;
    std::string_view path(host);
    // The validated executable inventory may serve /bin/bash from an
    // immutable native image. The script must still be the original file.
    if ((program==executable && mapped) ? path!=mapped :
        (!path.starts_with(root) || path.substr(root.size())!=program))
      return Result::Unverified;
    if (lstat(host,&st) || !S_ISREG(st.st_mode) || access(host,X_OK)) return Result::Unverified;
  }
  int fd=open(host,O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
  if (fd<0) return Result::Unverified;
  char line[64];
  const auto n=pread(fd,line,sizeof line,0);
  close(fd);
  if (n<=0 || !interpreter({line,size_t(n)})) return Result::Unverified;
  return present ? Result::Verify : Result::Ready;
}

// On an existing installation run only the script's original read-only
// check. Its real exit status goes to the daemon, including on failure.
// No forced recreation or changes to either keychain search list.
inline bool verify(char**& args,int& count) {
  const char* command[]={security,"-R","show-keychain-info",store};
  auto** next=static_cast<char**>(calloc(5,sizeof(char*)));
  if (!next) return false;
  for (int i=0;i<4;++i) {
    next[i]=strdup(command[i]);
    if (!next[i]) {
      for (int j=0;j<i;++j) free(next[j]);
      free(next);
      return false;
    }
  }
  for (int i=0;i<count;++i) free(args[i]);
  free(args);
  args=next;
  count=4;
  return true;
}

// Both spawn and non-terminal exec reach the same loader. Keep argv[1..]
// as individual arguments. The interpreter goes through normal guest dyld.
inline bool prepend(char**& args,int& count) {
  const int tail=count>0 ? count-1 : 0;
  auto** next=static_cast<char**>(calloc(size_t(tail)+3,sizeof(char*)));
  if (!next) return false;
  next[0]=strdup(shell);
  next[1]=strdup(checker);
  if (!next[0] || !next[1]) {
    free(next[0]); free(next[1]); free(next);
    return false;
  }
  for (int i=0;i<tail;++i) next[i+2]=args[i+1];
  if (count) free(args[0]);
  free(args);
  args=next;
  count=tail+2;
  return true;
}
}  // namespace idroid::service_script
