// SPDX-License-Identifier: MIT
// Self-contained Mach service handoff. No bootstrap service or system job.
#include <mach/mach.h>
#include <mach/notify.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define RECEIVE (MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) | \
                 MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT))

// Every endpoint belongs to this test. Compare the origin of a local
// message with the notifications the guest kernel creates during handoff.
static int check_origin(const mach_msg_header_t *header, size_t capacity, int notice) {
    size_t offset = (header->msgh_size + 3ull) & ~3ull;
    mach_msg_audit_trailer_t trailer;
    if (offset > capacity || sizeof trailer > capacity - offset) return 0;
    memcpy(&trailer, (const char *)header + offset, sizeof trailer);
    if (trailer.msgh_trailer_size < sizeof trailer) return 0;
    if (!notice) return trailer.msgh_audit.val[5] == (unsigned)getpid();
    for (unsigned i = 0; i < 8; i++) if (trailer.msgh_audit.val[i]) return 0;
    return trailer.msgh_sender.val[0] == 0 && trailer.msgh_sender.val[1] == 1;
}

#define CHECK(cond) do { if (!(cond)) { printf("port lifecycle failed line %d\n", __LINE__); return 1; } } while (0)

// With sync=0, libdispatch uses this request to watch for endpoint
// destruction even if sending never blocks. Both request IDs share
// the same slot on the name.
static int watch_endpoints(mach_port_t task, mach_port_t receiver) {
    const mach_msg_id_t possible = 66;
    mach_port_t port, old;
    union {
        mach_msg_header_t header;
        mach_dead_name_notification_t dead;
        unsigned char space[256];
    } msg;
    for (int i = 0; i < 4; ++i) {
        CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port));
        CHECK(!mach_port_insert_right(task, port, port, MACH_MSG_TYPE_MAKE_SEND));
        CHECK(!mach_port_request_notification(task, port, possible, 0, receiver,
              MACH_MSG_TYPE_MAKE_SEND_ONCE, &old) && !old);
        CHECK(mach_msg(&msg.header, RECEIVE, 0, sizeof msg, receiver, 0, 0) == MACH_RCV_TIMED_OUT);
        if (i == 1 || i == 2) {
            CHECK(!mach_port_request_notification(task, port, MACH_NOTIFY_DEAD_NAME, 0,
                  i == 1 ? receiver : MACH_PORT_NULL,
                  i == 1 ? MACH_MSG_TYPE_MAKE_SEND_ONCE : MACH_MSG_TYPE_MOVE_SEND_ONCE,
                  &old) && MACH_PORT_VALID(old));
            CHECK(!mach_port_deallocate(task, old));
            CHECK(!mach_msg(&msg.header, RECEIVE, 0, sizeof msg, receiver, 500, 0));
            CHECK(msg.header.msgh_id == MACH_NOTIFY_SEND_ONCE);
        }
        if (i == 3) {
            CHECK(!mach_port_request_notification(task, port, possible, 1, receiver,
                  MACH_MSG_TYPE_MAKE_SEND_ONCE, &old) && MACH_PORT_VALID(old));
            CHECK(!mach_msg(&msg.header, RECEIVE, 0, sizeof msg, receiver, 500, 0));
            CHECK(msg.header.msgh_id == possible && msg.dead.not_port == port);
            CHECK(!mach_port_deallocate(task, old));
            CHECK(!mach_msg(&msg.header, RECEIVE, 0, sizeof msg, receiver, 500, 0));
            CHECK(msg.header.msgh_id == MACH_NOTIFY_SEND_ONCE);
        }
        CHECK(!mach_port_mod_refs(task, port, MACH_PORT_RIGHT_RECEIVE, -1));
        if (i < 2) {
            CHECK(!mach_msg(&msg.header, RECEIVE, 0, sizeof msg, receiver, 500, 0));
            CHECK(msg.header.msgh_id == MACH_NOTIFY_DEAD_NAME && msg.dead.not_port == port);
            CHECK(check_origin(&msg.header, sizeof msg, 1));
            CHECK(!mach_port_deallocate(task, port));
        }
        CHECK(!mach_port_deallocate(task, port));
        CHECK(mach_msg(&msg.header, RECEIVE, 0, sizeof msg, receiver, 0, 0) == MACH_RCV_TIMED_OUT);
    }
    puts("endpoint death, replace, cancel and immediate send passed");
    return 0;
}

// A send right can expire between enqueue and delivery. Unlike a named
// dead right in our table, the descriptor then carries MACH_PORT_DEAD.
static int check_attachments(mach_port_t task, mach_port_t receiver) {
    struct message {
        mach_msg_header_t h;
        mach_msg_body_t body;
        mach_msg_port_descriptor_t rights[3];
    } msg = {0};
    union { struct message msg; unsigned char bytes[256]; } incoming;
    mach_port_t port, expires;
    mach_port_urefs_t refs = 0;
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port));
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &expires));
    CHECK(!mach_port_insert_right(task, port, port, MACH_MSG_TYPE_MAKE_SEND));
    CHECK(!mach_port_insert_right(task, expires, expires, MACH_MSG_TYPE_MAKE_SEND));
    msg.h.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
    msg.h.msgh_size = sizeof msg;
    msg.h.msgh_remote_port = receiver;
    msg.h.msgh_id = 301;
    msg.body.msgh_descriptor_count = 3;
    for (unsigned i = 0; i < 3; ++i) {
        msg.rights[i].name = i == 2 ? expires : port;
        msg.rights[i].type = MACH_MSG_PORT_DESCRIPTOR;
        msg.rights[i].disposition = i ? MACH_MSG_TYPE_MOVE_SEND : MACH_MSG_TYPE_COPY_SEND;
    }
    CHECK(!mach_msg(&msg.h, MACH_SEND_MSG, sizeof msg, 0, 0, 0, 0));
    CHECK(!mach_port_get_refs(task, port, MACH_PORT_RIGHT_SEND, &refs) && refs == 0);
    CHECK(!mach_port_mod_refs(task, expires, MACH_PORT_RIGHT_RECEIVE, -1));
    CHECK(!mach_msg(&incoming.msg.h, RECEIVE, 0, sizeof incoming, receiver, 500, 0));
    CHECK(incoming.msg.h.msgh_id == 301 && incoming.msg.body.msgh_descriptor_count == 3);
    CHECK(incoming.msg.rights[0].name == port && incoming.msg.rights[1].name == port);
    CHECK(!mach_port_get_refs(task, port, MACH_PORT_RIGHT_SEND, &refs) && refs == 2);
    CHECK(!mach_port_mod_refs(task, port, MACH_PORT_RIGHT_RECEIVE, -1));
    CHECK(!mach_port_get_refs(task, port, MACH_PORT_RIGHT_SEND, &refs) && refs == 0);
    CHECK(!mach_port_get_refs(task, port, MACH_PORT_RIGHT_DEAD_NAME, &refs) && refs == 2);
    CHECK(!mach_port_deallocate(task, port) && !mach_port_deallocate(task, port));
    CHECK(mach_port_get_refs(task, port, MACH_PORT_RIGHT_SEND, &refs) == KERN_INVALID_NAME);
    CHECK(incoming.msg.rights[2].name == MACH_PORT_DEAD);
    CHECK(incoming.msg.rights[2].disposition == MACH_MSG_TYPE_PORT_SEND);
    int errors = 0;
    const mach_port_t special[] = {incoming.msg.rights[2].name, MACH_PORT_NULL};
    for (unsigned i = 0; i < 2; ++i) {
        mach_port_t name = special[i];
        mach_port_urefs_t send = 0, once = 0;
        int kr = mach_port_get_refs(task, name, MACH_PORT_RIGHT_SEND, &send);
        int sk = mach_port_get_refs(task, name, MACH_PORT_RIGHT_SEND_ONCE, &once);
        int dk = mach_port_get_refs(task, name, MACH_PORT_RIGHT_DEAD_NAME, &refs);
        int retain = mach_port_mod_refs(task, name, MACH_PORT_RIGHT_SEND, 1);
        int release = mach_port_deallocate(task, name);
        printf("attachment %s send=%d/%u once=%d/%u dead=%d retain=%d release=%d\n",
               i ? "null" : "expired", kr, send, sk, once, dk, retain, release);
        errors += kr || send != 1 || sk || once != 1 || dk != KERN_INVALID_NAME || retain || release;
    }
    CHECK(!errors);
    puts("merged, named dead and expired attachment checks passed");
    return 0;
}

int main(void) {
    mach_port_t task = mach_task_self(), service, receiver, old;
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &service));
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &receiver));
    CHECK(!mach_port_insert_right(task, service, service, MACH_MSG_TYPE_MAKE_SEND));
    CHECK(!mach_port_request_notification(task, service, MACH_NOTIFY_PORT_DESTROYED, 0, receiver,
                                          MACH_MSG_TYPE_MAKE_SEND_ONCE, &old) && !old);
    mach_port_status_t status;
    mach_msg_type_number_t count = MACH_PORT_RECEIVE_STATUS_COUNT;
    CHECK(!mach_port_get_attributes(task, service, MACH_PORT_RECEIVE_STATUS,
                                    (mach_port_info_t)&status, &count));
    CHECK(status.mps_pdrequest && status.mps_mscount == 1);
    mach_msg_header_t ping = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
        .msgh_size = sizeof ping, .msgh_remote_port = service, .msgh_id = 123};
    CHECK(!mach_msg(&ping, MACH_SEND_MSG, sizeof ping, 0, 0, 0, 0));
    CHECK(!mach_port_mod_refs(task, service, MACH_PORT_RIGHT_RECEIVE, -1));
    union {
        mach_msg_header_t header;
        mach_port_destroyed_notification_t handoff;
        unsigned char space[256];
    } msg;
    CHECK(!mach_msg(&msg.header, RECEIVE, 0, sizeof msg, receiver, 500, 0));
    CHECK(msg.header.msgh_id == MACH_NOTIFY_PORT_DESTROYED && msg.handoff.not_port.name == service);
    int handoff = check_origin(&msg.header, sizeof msg, 1);
    CHECK(!mach_port_get_attributes(task, service, MACH_PORT_RECEIVE_STATUS,
                                    (mach_port_info_t)&status, &count));
    CHECK(!status.mps_pdrequest && !status.mps_mscount && status.mps_msgcount == 1);
    CHECK(!mach_msg(&msg.header, RECEIVE, 0, sizeof msg, service, 500, 0));
    CHECK(msg.header.msgh_id == 123);
    int local = check_origin(&msg.header, sizeof msg, 0);
    CHECK(!mach_port_request_notification(task, service, MACH_NOTIFY_NO_SENDERS, 1, receiver,
                                          MACH_MSG_TYPE_MAKE_SEND_ONCE, &old) && !old);
    CHECK(!mach_port_request_notification(task, service, MACH_NOTIFY_NO_SENDERS, 0, MACH_PORT_NULL,
                                          MACH_MSG_TYPE_MOVE_SEND_ONCE, &old) && MACH_PORT_VALID(old));
    CHECK(!mach_port_deallocate(task, old));
    CHECK(!mach_msg(&msg.header, RECEIVE, 0, sizeof msg, receiver, 500, 0));
    CHECK(msg.header.msgh_id == MACH_NOTIFY_SEND_ONCE);
    int cancelled = check_origin(&msg.header, sizeof msg, 1);
    CHECK(!mach_port_request_notification(task, service, MACH_NOTIFY_NO_SENDERS, 0, receiver,
                                          MACH_MSG_TYPE_MAKE_SEND_ONCE, &old) && !old);
    CHECK(!mach_port_deallocate(task, service));
    CHECK(!mach_msg(&msg.header, RECEIVE, 0, sizeof msg, receiver, 500, 0));
    CHECK(msg.header.msgh_id == MACH_NOTIFY_NO_SENDERS);
    int idle = check_origin(&msg.header, sizeof msg, 1);
    printf("port origins handoff=%d local=%d cancelled=%d no_senders=%d\n", handoff, local, cancelled, idle);
    CHECK(handoff && local && cancelled && idle);
    puts("port lifecycle recovered queued message and cancelled notification ok");
    return watch_endpoints(task, receiver) || check_attachments(task, receiver);
}
