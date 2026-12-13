// SPDX-License-Identifier: MIT
// Self-contained Mach service handoff. No bootstrap service or system job.
#include <mach/mach.h>
#include <mach/notify.h>
#include <stdio.h>

#define CHECK(cond) do { if (!(cond)) { printf("port lifecycle failed line %d\n", __LINE__); return 1; } } while (0)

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
    CHECK(!mach_msg(&msg.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg, receiver, 500, 0));
    CHECK(msg.header.msgh_id == MACH_NOTIFY_PORT_DESTROYED && msg.handoff.not_port.name == service);
    CHECK(!mach_port_get_attributes(task, service, MACH_PORT_RECEIVE_STATUS,
                                    (mach_port_info_t)&status, &count));
    CHECK(!status.mps_pdrequest && !status.mps_mscount && status.mps_msgcount == 1);
    CHECK(!mach_msg(&msg.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg, service, 500, 0));
    CHECK(msg.header.msgh_id == 123);
    CHECK(!mach_port_request_notification(task, service, MACH_NOTIFY_NO_SENDERS, 1, receiver,
                                          MACH_MSG_TYPE_MAKE_SEND_ONCE, &old) && !old);
    CHECK(!mach_port_request_notification(task, service, MACH_NOTIFY_NO_SENDERS, 0, MACH_PORT_NULL,
                                          MACH_MSG_TYPE_MOVE_SEND_ONCE, &old) && MACH_PORT_VALID(old));
    CHECK(!mach_port_deallocate(task, old));
    CHECK(!mach_msg(&msg.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg, receiver, 500, 0));
    CHECK(msg.header.msgh_id == MACH_NOTIFY_SEND_ONCE);
    puts("port lifecycle recovered queued message and cancelled notification ok");
    return 0;
}
