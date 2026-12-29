// SPDX-License-Identifier: GPL-3.0-or-later
// Real Linux TCP and epoll. Simulate an external connect/listen by doing it
// in the fork child. No child-side callback can mutate our kevent tables.
#include <cassert>
#include <cstdio>
#include <sys/wait.h>
#include "guest_context.h"
#include "kevent.cpp"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace idroid::threads {
void workloop_request(uint64_t,int32_t) { std::abort(); }
}

int main() {
  using namespace idroid::kevent;
  int forks=0;
  auto elsewhere=[&](auto operation) {
    const auto pid=fork();
    assert(pid>=0);
    if (!pid) _exit(operation()==0?0:1);
    ++forks;
    int st;
    assert(waitpid(pid,&st,0)==pid && WIFEXITED(st) && !WEXITSTATUS(st));
  };
  auto stream=[] {
    const auto fd=socket(AF_INET,SOCK_STREAM,0);
    assert(fd>=0 && fd<kSockBits);
    socket_opened(fd);
    return fd;
  };
  auto arm=[](int fd,int16_t filter) {
    const auto i=free_knote();
    assert(i>=0);
    attach_knote(i,0);
    auto& k=g_knotes[i];
    k.kev.ident=fd;
    k.kev.filter=filter;
    k.enabled=true;
    epoll_arm(i);
    return i;
  };
  auto poll_once=[](int ms) {
    epoll_event ev{};
    const int n=epoll_wait(g_epoll,&ev,1,ms);
    assert(n==(ms?1:0));
    return ev;
  };
  auto remove=[](int i) {
    auto& k=g_knotes[i];
    k.in_epoll=false;
    update_epoll(static_cast<int>(k.kev.ident));
    detach_knote(i);
  };
  auto finish=[](int fd) {
    g_fresh_tcp.forget(fd);
    set_sock_connecting(fd,false);
    assert(!close(fd));
  };
  g_epoll=epoll_create1(EPOLL_CLOEXEC);
  assert(g_epoll>=0);
  g_kq_end=1;
  g_kqs[0].used=true;
  g_kqs[0].fd=-1;
  for (unsigned round=0;round<16;++round) {
    const int server=stream(), client=stream();
    sockaddr_in addr{};
    addr.sin_family=AF_INET;
    addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    auto* sa=reinterpret_cast<sockaddr*>(&addr);
    socklen_t len=sizeof addr;
    assert(!bind(server,sa,len) && !getsockname(server,sa,&len));
    const int read=arm(server,EVFILT_READ);
    const int write=arm(client,EVFILT_WRITE);
    assert(g_knotes[read].wait_for_tcp && g_knotes[write].wait_for_tcp);
    assert(!is_sock_connecting(server) && !is_sock_connecting(client));
    poll_once(0); // EPOLLHUP of a fresh stream is never an EOF.
    elsewhere([&]{ return listen(server,2); });
    epoll_arm(read);
    assert(g_knotes[read].in_epoll && !g_knotes[read].wait_for_tcp && !is_sock_connecting(server));
    poll_once(0);
    const int alias=dup(client);
    assert(alias>=0 && alias<kSockBits);
    g_fresh_tcp.copied(client,alias);
    const int alias_read=arm(alias,EVFILT_READ);
    assert(g_knotes[alias_read].wait_for_tcp);
    elsewhere([&]{ return connect(alias,sa,len); });
    const auto incoming=poll_once(1000);
    assert(incoming.data.fd==server && current_arm(incoming,read) && (incoming.events&EPOLLIN));
    int peer=accept(server,nullptr,nullptr);
    assert(peer>=0);
    remove(read);
    finish(server);
    if (round%2) assert(is_sock_connecting(alias));
    else epoll_arm(write);
    assert(is_sock_connecting(client) && is_sock_connecting(alias));
    assert(g_knotes[write].in_epoll && !g_knotes[write].wait_for_tcp);
    assert(g_knotes[alias_read].in_epoll && !g_knotes[alias_read].wait_for_tcp);
    const auto writable=poll_once(1000);
    assert(writable.data.fd==client && current_arm(writable,write) && (writable.events&EPOLLOUT));
    // A local callback can race the peer check. It must not arm twice.
    socket_connecting(alias);
    assert(current_arm(writable,write));
    poll_once(0);
    remove(alias_read);
    remove(write);
    const int input=arm(client,EVFILT_READ);
    char value=42;
    assert(send(peer,&value,1,0)==1 && !shutdown(peer,SHUT_WR));
    const auto data=poll_once(1000);
    assert(current_arm(data,input) && (data.events&EPOLLIN));
    assert(recv(client,&value,1,0)==1 && value==42 && recv(client,&value,1,0)==0);
    remove(input);
    finish(client); finish(alias); finish(peer);
  }
  // A fresh fd number can now refer to an unrelated file description.
  int reused=stream(), pair[2];
  assert(!socketpair(AF_UNIX,SOCK_STREAM,0,pair));
  assert(dup2(pair[0],reused)==reused);
  const int i=arm(reused,EVFILT_WRITE);
  assert(!g_fresh_tcp.pending(reused) && g_knotes[i].in_epoll);
  assert(current_arm(poll_once(1000),i));
  remove(i);
  finish(reused); finish(pair[0]); finish(pair[1]);
  // A paired datagram may carry a control channel. A host peer does not
  // indicate that the guest has connected to the service.
  assert(!socketpair(AF_UNIX,SOCK_DGRAM,0,pair));
  socket_opened(pair[0]);
  const int control=arm(pair[0],EVFILT_WRITE);
  assert(g_knotes[control].wait_for_tcp && !is_sock_connecting(pair[0]));
  poll_once(0);
  socket_connecting(pair[0]);
  assert(current_arm(poll_once(1000),control));
  remove(control);
  finish(pair[0]); finish(pair[1]);
  assert(!close(g_epoll));
  printf("PASS TCP readiness, %d external listen/connect forks, duplicate notification, FIN and fd reuse\n",forks);
}
