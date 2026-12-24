// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <poll.h>

namespace idroid::macpoll {
// Darwin's POLLWRNORM is POLLOUT. The same name on Linux is 0x100,
// which Darwin uses for POLLWRBAND. Never pass the high bits through.
constexpr short normal = POLLIN | 0x40;
constexpr short urgent = POLLPRI | 0x80;
constexpr short output = POLLOUT | 0x100;

// The caller supplies translated host events. A long terminal wait may
// outlive an otherwise idle task's memory sample. Never inspect other fds
// on the common short-timeout path.
template<class IsTerminal>
bool waits_for_terminal(const pollfd* fds, nfds_t count, int ms, IsTerminal input) {
  if (ms>=0 && ms<1000) return false;
  for (nfds_t i=0;i<count;++i)
    if (fds[i].fd>=0 && (fds[i].events & POLLIN) && input(fds[i].fd)) return true;
  return false;
}

inline short interest(short requested) {
  short events = 0;
  if (requested & normal) events |= POLLIN;
  if (requested & urgent) events |= POLLPRI;
  if (requested & output) events |= POLLOUT;
  if (requested & (normal | urgent | POLLHUP)) events |= POLLRDHUP;
  return events;
}

// XNU bsd/kern/sys_generic.c poll_callback reports EV_EOF as POLLHUP
// on the read filter even while unread bytes precede TCP FIN. Linux
// normally sets only POLLIN for this unless RDHUP was requested.
inline short result(short requested, short received) {
  short events = received & (POLLNVAL | POLLERR);
  if (received & POLLNVAL) return events;
  if (received & (POLLRDHUP | POLLHUP))
    return events | POLLHUP | (requested & (normal | urgent));
  if (received & (POLLIN | POLLPRI)) events |= requested & normal;
  if (received & POLLPRI) events |= requested & urgent;
  if (received & POLLOUT) events |= requested & output;
  return events;
}
} // namespace idroid::macpoll
