// SPDX-License-Identifier: MIT
// A self-contained dispatch2 lifetime check using the public Darwin API.
#include <sys/event.h>
#include <mach/mach.h>
#include <errno.h>
#include <stdio.h>
#include <unistd.h>

static int test(int fd, unsigned id, int oneshot) {
    struct kevent change, out;
    struct timespec poll = {0, 0};
    void *cookie = &change;
    EV_SET(&change, id, EVFILT_USER, EV_ADD | EV_CLEAR | EV_DISPATCH2 |
           (oneshot ? EV_ONESHOT : 0), NOTE_TRIGGER, 0, cookie);
    if (kevent(fd, &change, 1, &out, 1, &poll) != 1 ||
        out.udata != cookie || (out.flags & EV_ERROR)) return 1;
    if (!oneshot) {
        EV_SET(&change, id, EVFILT_USER, EV_DELETE | EV_UDATA_SPECIFIC | EV_RECEIPT,
               0, 0, cookie);
        if (kevent(fd, &change, 1, &out, 1, &poll) != 1 ||
            out.flags != (change.flags | EV_ERROR) || out.data != EINPROGRESS ||
            out.udata != cookie || out.ident != id || out.filter != change.filter) return 2;
    }
    EV_SET(&change, id, EVFILT_USER, EV_ENABLE | EV_UDATA_SPECIFIC, 0, 0, cookie);
    if (kevent(fd, &change, 1, &out, 1, &poll) != 1 ||
        out.udata != cookie || out.ident != id || out.filter != EVFILT_USER ||
        out.flags != (EV_DELETE | EV_DISPATCH2 | EV_ONESHOT) ||
        out.data != 0 || out.fflags != 0) return 3;
    if (kevent(fd, NULL, 0, &out, 1, &poll) != 0) return 4;
    EV_SET(&change, id, EVFILT_USER, EV_DELETE | EV_UDATA_SPECIFIC | EV_RECEIPT,
           0, 0, cookie);
    if (kevent(fd, &change, 1, &out, 1, &poll) != 1 ||
        out.flags != (change.flags | EV_ERROR) || out.data != ENOENT) return 5;
    return 0;
}

static int test_receipts(int fd) {
    struct kevent change, out;
    struct timespec poll = {0, 0};
    EV_SET(&change, 3, EVFILT_USER, EV_ADD | EV_CLEAR | EV_RECEIPT, 0, 0, &change);
    if (kevent(fd, &change, 1, &out, 1, &poll) != 1 || out.data ||
        out.flags != (change.flags | EV_ERROR) || out.udata != &change) return 1;
    change.flags = EV_DELETE;
    if (kevent(fd, &change, 1, NULL, 0, &poll)) return 2;
    // With no room for an error receipt the syscall itself must fail.
    errno = 0;
    if (kevent(fd, &change, 1, NULL, 0, &poll) != -1 || errno != ENOENT) return 3;
    return 0;
}

static int send_local(mach_port_t p, int id) {
    mach_msg_header_t h = {
        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
        .msgh_size = sizeof(h), .msgh_remote_port = p, .msgh_id = id
    };
    return mach_msg(&h, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(h), 0,
                    MACH_PORT_NULL, 100, MACH_PORT_NULL);
}

static int test_mach(int fd) {
    mach_port_t port;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port)) return 1;
    struct kevent64_s change = {0}, out = {0};
    struct timespec poll = {0, 0};
    struct { mach_msg_header_t h; mach_msg_max_trailer_t trailer; } msg = {0};
    EV_SET64(&change, port, EVFILT_MACHPORT, EV_ADD | EV_DISPATCH2,
             MACH_RCV_MSG, 0, 17, (uintptr_t)&msg, sizeof(msg));
    if (kevent64(fd, &change, 1, NULL, 0, 0, &poll)) return 2;
    if (send_local(port, 111) || send_local(port, 222)) return 3;
    // Mach port readiness can be posted asynchronously by the IPC watcher.
    struct timespec deadline = {1, 0};
    int n = kevent64(fd, NULL, 0, &out, 1, 0, &deadline);
    if (n != 1 || out.fflags || msg.h.msgh_id != 111) {
        printf("mach event count %d flags %x fflags %x first %d\n",
               n, out.flags, out.fflags, msg.h.msgh_id == 111);
        return 4;
    }
    change.flags = EV_DELETE | EV_DISPATCH2 | EV_RECEIPT;
    if (kevent64(fd, &change, 1, &out, 1, 0, &poll) != 1 ||
        out.flags != (change.flags | EV_ERROR) || out.data != EINPROGRESS ||
        out.udata != change.udata || out.ident != port || out.filter != change.filter) return 5;
    change.flags = EV_ENABLE | EV_UDATA_SPECIFIC;
    if (kevent64(fd, &change, 1, &out, 1, 0, &poll) != 1 ||
        out.flags != (EV_ONESHOT | EV_DELETE | EV_DISPATCH2) ||
        out.udata != 17 || out.ident != port || out.fflags || out.data ||
        msg.h.msgh_id != 111) return 6;
    if (mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg),
                 port, 100, MACH_PORT_NULL) || msg.h.msgh_id != 222) return 7;
    return mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1) ? 8 : 0;
}

int main(void) {
    int fd = kqueue();
    if (fd < 0) return 10;
    int a = test(fd, 1, 0), b = test(fd, 2, 1);
    int c = test_mach(fd);
    int d = test_receipts(fd);
    printf("kevent deferred %d oneshot %d mach %d receipt %d\n", a, b, c, d);
    close(fd);
    return a || b || c || d;
}
