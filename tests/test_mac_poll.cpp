// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_poll.h"
#include <cassert>
#include <cstdio>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace idroid::macpoll;

int main() {
  pollfd terminal[]={{-1,POLLIN,0},{4,POLLOUT,0},{5,POLLIN,0},{8,POLLIN,0}};
  int probes=0;
  auto input=[&](int fd) { ++probes; return fd==8; };
  assert(!waits_for_terminal(terminal,4,0,input) && !waits_for_terminal(terminal,4,999,input));
  assert(!probes && !waits_for_terminal(terminal,2,-1,input) && !probes);
  assert(!waits_for_terminal(terminal,3,1000,input) && probes==1);
  assert(waits_for_terminal(terminal,4,1000,input) && waits_for_terminal(terminal,4,-1,input));
  constexpr short rd_norm=0x40,rd_band=0x80,wr_band=0x100;
  assert(interest(rd_band)==(POLLPRI|POLLRDHUP));
  assert(interest(wr_band)==POLLOUT && !interest(0x1000));
  assert(result(rd_norm,POLLIN)==rd_norm && result(rd_band,POLLIN)==0);
  assert(result(normal|urgent,POLLPRI)==(normal|urgent));
  assert(result(wr_band,POLLOUT)==wr_band);
  assert(result(POLLOUT,POLLHUP|POLLOUT)==POLLHUP);
  assert(result(POLLIN,POLLNVAL)==POLLNVAL && result(0,POLLERR)==POLLERR);
  assert(result(POLLIN|POLLOUT,POLLIN|POLLOUT|POLLRDHUP)==(POLLIN|POLLHUP));

  int server=socket(AF_INET,SOCK_STREAM,0),client=socket(AF_INET,SOCK_STREAM,0);
  sockaddr_in addr{};
  addr.sin_family=AF_INET;
  addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
  socklen_t n=sizeof addr;
  assert(!bind(server,reinterpret_cast<sockaddr*>(&addr),n) && !listen(server,1));
  assert(!getsockname(server,reinterpret_cast<sockaddr*>(&addr),&n));
  assert(!connect(client,reinterpret_cast<sockaddr*>(&addr),n));
  int peer=accept(server,nullptr,nullptr);
  assert(peer>=0);
  auto wait=[&](short mask,int ms) {
    pollfd p{client,interest(mask),0};
    assert(poll(&p,1,ms)>=0);
    return result(mask,p.revents);
  };
  assert(!wait(POLLIN,0) && wait(wr_band,50)==wr_band);
  assert(write(peer,"x",1)==1 && wait(rd_norm,500)==rd_norm);
  assert(!wait(rd_band,0));
  assert(!shutdown(peer,SHUT_WR));
  // Wait explicitly for FIN so that an early payload cannot win the race.
  assert(wait(POLLHUP,500)==POLLHUP);
  short eof=wait(POLLIN|POLLOUT,0);
  assert(eof==(POLLHUP|POLLIN) && wait(rd_band,0)==(POLLHUP|rd_band));
  char c;
  assert(read(client,&c,1)==1 && c=='x');
  assert(wait(rd_norm,0)==(POLLHUP|rd_norm) && !read(client,&c,1));
  assert(write(client,"y",1)==1 && read(peer,&c,1)==1 && c=='y');
  assert(!close(peer) && !close(server) && !close(client));
  printf("TCP data before FIN, EOF, reverse write and Darwin event masks passed (events=%#x)\n",eof);
}
