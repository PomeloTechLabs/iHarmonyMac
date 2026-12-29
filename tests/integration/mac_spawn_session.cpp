// SPDX-License-Identifier: GPL-3.0-or-later
// Real fork, setsid, process-shared futex, file actions and child status.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include "guest_context.h"
#include "mac_spawn_session.h"
#include "mac_orphans.h"
#include "proc.h"
#include "signals.h"
#include "log.h"
#include "vm.h"
#include "mac_pty.h"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace {
using namespace idroid;
using namespace std::chrono_literals;
struct Process {
  bool used, exited;
  int pid, sid, pgid;
  uint64_t tty_inode;
  int tty_dev, tty_fg;
  mine::orphans::State orphan{};
};
constexpr Process parent{true, false, 37, 23, 25, 901, 13, 29};
Process* current;
int endpoint;
}

// Use the production PTY lookup and session transition with a single
// process record. No actual host controlling terminal is involved.
namespace idroid::proc {
int32_t self_pid() { return current->pid; }
trap::Sys set_group(int32_t pid, int32_t group, bool session) {
  assert(!pid && !group && session);
  if (auto error=spawn_session::establish(*current)) return trap::Sys::fail(error);
  return trap::Sys::ok(current->sid);
}
}
namespace {
void preflight() {
  Process procs[] = {parent, {true, true, 25, 23, 25}, {true, false, 41, 41, 41}};
  using spawn_session::check;
  assert(!check(procs,parent,false,false,0));
  assert(check(procs,parent,false,true,-1)==darwin::EINVAL_);
  assert(check(procs,parent,false,true,0)==darwin::EPERM_);
  assert(check(procs,parent,false,true,41)==darwin::EPERM_);
  assert(check(procs,parent,false,true,42)==darwin::EPERM_);
  assert(!check(procs,parent,false,true,25));
  using spawn_session::group_error;
  assert(!group_error(procs,parent,0) && !group_error(procs,parent,25));
  assert(group_error(procs,parent,-1)==darwin::EINVAL_);
  assert(group_error(procs,parent,37)==darwin::EPERM_);
  assert(!group_error(procs,parent,37,&parent));
  assert(group_error(procs,parent,0,&procs[1])==darwin::ESRCH_);
  assert(group_error(procs,parent,0,&procs[2])==darwin::EPERM_);
  assert(group_error(procs,procs[2],0,&procs[2])==darwin::EPERM_);
  procs[0].orphan.failed_spawn=true;
  assert(group_error(procs,parent,25)==darwin::EPERM_);
  procs[0].orphan.failed_spawn=false;
  assert(check(procs,procs[2],true,false,0)==darwin::EPERM_);
  assert(!check(procs,procs[2],false,false,0));
  procs[0].exited=true;
  assert(check(procs,parent,false,true,25)==darwin::EPERM_);
}

enum Case { ok, guest_leader, host_leader, early_exit, timeout, already_reaped };
void run(Case which, Process& child) {
  spawn_session::Completion ready;
  assert(ready.prepare());
  child=parent;
  child.pid=61;
  if (which==guest_leader) child.pgid=61;
  int pipefd[2];
  assert(!pipe2(pipefd,O_CLOEXEC));
  pid_t pid=fork();
  assert(pid>=0);
  if (!pid) {
    current=&child;
    macpty::after_fork();
    close(pipefd[1]);
    if (which==early_exit || which==already_reaped) _exit(77);
    if (which==host_leader) assert(setpgid(0,0)==0);
    // The SETSID handshake must not borrow a file descriptor.
    assert(dup2(pipefd[0],STDIN_FILENO)==STDIN_FILENO);
    close(pipefd[0]);
    char c;
    if (which==timeout) {
      assert(read(0,&c,1)==1);
      assert(!ready.publish(0));  // parent already cancelled the launch
      _exit(91);
    }
    assert(macpty::input_for(endpoint));
    const auto result=macpty::create_session();
    const int err=result.err;
    const int alias=macpty::open_slave("/dev/tty",O_RDWR);
    if (!err) {
      assert(result.v0==61 && alias==-1 && errno==ENXIO && !macpty::input_for(endpoint));
      assert(fcntl(endpoint,F_GETFD)>=0);  // inherited fd is still open
      assert(getsid(0)==getpid() && getpgrp()==getpid());
      assert(macpty::create_session().err==darwin::EPERM_);
    } else {
      assert(alias>=0 && macpty::input_for(alias));
      close(alias);
    }
    assert(ready.publish(err));
    if (err) _exit(127);
    assert(read(0,&c,1)==1);
    _exit(0);
  }
  close(pipefd[0]);
  int status=0;
  if (which==already_reaped) assert(waitpid(pid,&status,0)==pid);
  const auto error=ready.await(pid,which==timeout ? 3ms : 2s);
  if (which==ok) {
    assert(!error && child.sid==61 && child.pgid==61);
    assert(!child.tty_inode && !child.tty_dev && !child.tty_fg);
    assert(getsid(pid)==pid && getpgid(pid)==pid);
  } else {
    if (which==timeout) assert(error==darwin::ETIMEDOUT_);
    else if (which==early_exit || which==already_reaped) assert(error==darwin::ECHILD_);
    else assert(error==darwin::EPERM_);
    assert(child.sid==23 && child.pgid==(which==guest_leader ? 61 : 25));
    assert(child.tty_inode==901 && child.tty_dev==13 && child.tty_fg==29);
  }
  if (which==ok || which==timeout) assert(write(pipefd[1],"x",1)==1);
  close(pipefd[1]);
  if (which!=already_reaped) assert(waitpid(pid,&status,0)==pid);
  assert(WIFEXITED(status));
  assert(macpty::input_for(endpoint));
  assert(WEXITSTATUS(status)==(which==ok ? 0 : which==timeout ? 91 :
                               which==early_exit || which==already_reaped ? 77 : 127));
}
}  // namespace
int main() {
  preflight();
  void* mapping=mmap(nullptr,sizeof(Process),PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);
  assert(mapping!=MAP_FAILED);
  auto* child=new(mapping) Process{};
  const auto session=getsid(0), group=getpgrp();
  macpty::table.s_=1;
  macpty::after_fork();
  assert(!macpty::table.s_);
  int pair[2];
  assert(!socketpair(AF_UNIX,SOCK_STREAM,0,pair));
  endpoint=pair[0];
  struct stat st{};
  assert(!fstat(endpoint,&st));
  macpty::Settings settings{};
  macpty::slots[0]={&settings,0,st.st_ino,{-1,-1},-1,getpid(),"/dev/ttys000"};
  macpty::enabled=true;
  macpty::controlling=0;
  for (int round=0;round<16;++round)
    for (auto which : {ok,guest_leader,host_leader,early_exit,timeout,already_reaped}) run(which,*child);
  assert(session==getsid(0) && group==getpgrp());
  close(pair[0]);
  close(pair[1]);
  assert(!munmap(mapping,sizeof(Process)));
  std::puts("PASS 96 SETSID forks, group validation, tty detach, file actions, cancellation, failure and early exit");
}
