// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_pipe.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>

// A live helper retains unrelated descriptors across simulated exec. A
// reader must still see EOF when the sender closes its own last reference.
static void check_last_writer(bool socket) {
  int pair[2], gate[2], notify[2];
  assert(!(socket ? socketpair(AF_UNIX, SOCK_STREAM, 0, pair) : pipe(pair)));
  assert(!pipe(gate) && !pipe(notify));
  assert(!idroid::macpipe::set_flags(pair[1], FD_CLOEXEC));
  const int copy=idroid::macpipe::remember(fcntl(pair[1], F_DUPFD_CLOEXEC, 64));
  assert(copy>=64);
  pid_t pid=fork();
  assert(pid>=0);
  if (!pid) {
    close(pair[0]);
    close(gate[1]);
    close(notify[0]);
    int sockets=-1;
    int count=idroid::macpipe::on_exec(nullptr,&sockets);
    assert(sockets==(socket ? 2 : 0));
    assert(write(notify[1], &count, sizeof count)==sizeof count);
    char c;
    assert(read(gate[0], &c, 1)==1);
    _exit(0);
  }
  close(gate[0]);
  close(notify[1]);
  int count=-1;
  assert(read(notify[0], &count, sizeof count)==sizeof count);
  assert(write(copy, "x", 1)==1);
  assert(!close(copy) && !close(pair[1]));
  char c;
  assert(read(pair[0], &c, 1)==1 && c=='x');
  pollfd p{pair[0],POLLIN,0};
  bool eof=poll(&p,1,200)>0 && (p.revents & (POLLHUP|POLLIN)) && !read(pair[0],&c,1);
  int status=0;
  assert(!waitpid(pid,&status,WNOHANG));
  assert(write(gate[1],"x",1)==1 && waitpid(pid,&status,0)==pid && status==0);
  close(pair[0]);
  close(gate[1]);
  close(notify[0]);
  fprintf(stderr,"%s: closed=%d EOF while helper alive=%d\n",socket ? "socketpair" : "pipe",count,eof);
  assert(count==2 && eof);
}

int main() {
  check_last_writer(false);
  check_last_writer(true);
  using namespace idroid::macpipe;
  int pair[2];
  assert(!socketpair(AF_UNIX,SOCK_STREAM,0,pair));
  assert(!set_flags(pair[0],FD_CLOEXEC) && !set_flags(pair[1],FD_CLOEXEC));
  assert(spawn_dup(pair[0],pair[0])==pair[0] && inherit(pair[1])==0);
  assert(!on_exec() && !fcntl(pair[0],F_GETFD) && !fcntl(pair[1],F_GETFD));
  assert(!set_flags(pair[0],FD_CLOEXEC));
  assert(!set_flags(pair[1],FD_CLOEXEC) && !set_flags(pair[1],0));
  int copy=remember(fcntl(pair[0],F_DUPFD_CLOEXEC,64));
  assert(copy>=64 && spawn_dup(pair[1],copy)==copy);
  assert(on_exec()==1 && !fcntl(copy,F_GETFD) && !fcntl(pair[1],F_GETFD));
  close(copy);
  assert(!set_flags(pair[1],FD_CLOEXEC));
  assert(!on_exec([](int){return true;}) && fcntl(pair[1],F_GETFD)==FD_CLOEXEC);
  assert(!set_flags(pair[1],FD_CLOEXEC) && !close(pair[1]));
  int other[2];
  assert(!socketpair(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0,other));
  assert(other[1]==pair[1]); // recycled number now refers to a host endpoint
  errno=ERANGE;
  assert(!on_exec() && errno==ERANGE);
  assert(fcntl(other[0],F_GETFD)==FD_CLOEXEC && fcntl(other[1],F_GETFD)==FD_CLOEXEC);
  close(other[0]);
  close(other[1]);
  puts("spawn inheritance, self dup, replacement, reserved and reused sockets passed");
}
