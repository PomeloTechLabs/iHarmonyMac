// SPDX-License-Identifier: GPL-3.0-or-later
// Private ports in the SDK fixture only. No bootstrap registration.
#pragma once
#include <mach/mach.h>
#include <mach/notify.h>

typedef union {
    mach_msg_header_t header;
    struct { mach_msg_header_t h; mach_msg_body_t body; mach_msg_port_descriptor_t right; } returned;
    unsigned char bytes[256];
} PortPacket;

static int port_ping(mach_port_t dest, mach_port_t reply, int type, int id) {
    mach_msg_header_t msg = {0};
    msg.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, type);
    msg.msgh_remote_port = dest;
    msg.msgh_local_port = reply;
    msg.msgh_size = sizeof msg;
    msg.msgh_id = id;
    return mach_msg(&msg, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof msg, 0, 0, 500, 0);
}

static int port_read(mach_port_t name, PortPacket *packet, int timeout) {
    return mach_msg(&packet->header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof *packet,
                    name, timeout, 0);
}

// The helper owns the receive right and two local send references. It
// leaves a message queued when it exits. Only its private parent can
// recover this port. Use public SDK calls on both sides of the transfer.
static int port_handoff_child(void) {
    mach_port_t task = mach_task_self(), service = 0, old = 0;
    mach_port_array_t slots = NULL;
    mach_msg_type_number_t count = 0;
    PortPacket packet = {0};
    if (mach_ports_lookup(task, &slots, &count) || count != 3 || !MACH_PORT_VALID(slots[2])) return 1;
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &service) ||
        mach_port_insert_right(task, service, service, MACH_MSG_TYPE_MAKE_SEND) ||
        mach_port_mod_refs(task, service, MACH_PORT_RIGHT_SEND, 1)) return 2;
    if (port_ping(slots[2], service, MACH_MSG_TYPE_MAKE_SEND, 201)) return 3;
    if (port_read(service, &packet, 2500) || packet.header.msgh_id != 202 ||
        MACH_MSGH_BITS_REMOTE(packet.header.msgh_bits) != MACH_MSG_TYPE_PORT_SEND_ONCE) return 4;
    if (mach_port_request_notification(task, service, MACH_NOTIFY_PORT_DESTROYED, 0,
                                       packet.header.msgh_remote_port, MACH_MSG_TYPE_MOVE_SEND_ONCE, &old)
        || old) return 5;
    return port_ping(service, MACH_PORT_NULL, 0, 203) ? 6 : 0;
}

static int check_port_handoff(void) {
    mach_port_t task = mach_task_self(), receiver = 0, service = 0, old = 0;
    mach_port_array_t slots = NULL;
    mach_msg_type_number_t count = 0, size = MACH_PORT_RECEIVE_STATUS_COUNT;
    mach_port_status_t status = {0};
    PortPacket packet = {0};
    int failure = 0, child_status = -1, recovered = 0, queued = 0;
    pid_t child = -1, waited;
    char *args[] = {"/Library/MineTLV/bundlefiles", "--port-handoff", NULL};
    char *env[] = {"HOME=/Users/mine-test", "PATH=/usr/bin:/bin", NULL};
#define HANDOFF_REQUIRE(expr) do { if (!(expr)) { failure = __LINE__; goto done; } } while (0)
    HANDOFF_REQUIRE(!mach_ports_lookup(task, &slots, &count) && count == 3 && !slots[2]);
    HANDOFF_REQUIRE(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &receiver));
    HANDOFF_REQUIRE(!mach_port_insert_right(task, receiver, receiver, MACH_MSG_TYPE_MAKE_SEND));
    slots[2] = receiver;
    HANDOFF_REQUIRE(!mach_ports_register(task, slots, count));
    int rc = posix_spawn(&child, args[0], NULL, NULL, args, env);
    slots[2] = MACH_PORT_NULL;
    HANDOFF_REQUIRE(!mach_ports_register(task, slots, count) && !rc);
    HANDOFF_REQUIRE(!port_read(receiver, &packet, 3000) && packet.header.msgh_id == 201);
    service = packet.header.msgh_remote_port;
    HANDOFF_REQUIRE(MACH_PORT_VALID(service));
    HANDOFF_REQUIRE(!port_ping(service, receiver, MACH_MSG_TYPE_MAKE_SEND_ONCE, 202));
    HANDOFF_REQUIRE(!port_read(receiver, &packet, 3000) && packet.header.msgh_id == MACH_NOTIFY_PORT_DESTROYED);
    HANDOFF_REQUIRE((packet.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
                    packet.returned.body.msgh_descriptor_count == 1 &&
                    packet.returned.right.disposition == MACH_MSG_TYPE_PORT_RECEIVE &&
                    packet.returned.right.name == service);
    recovered = 1;
    HANDOFF_REQUIRE(!port_read(service, &packet, 500) && packet.header.msgh_id == 203);
    queued = 1;
    HANDOFF_REQUIRE(!mach_port_request_notification(task, service, MACH_NOTIFY_NO_SENDERS, 0,
                                                    receiver, MACH_MSG_TYPE_MAKE_SEND_ONCE, &old) && !old);
    HANDOFF_REQUIRE(port_read(receiver, &packet, 0) == MACH_RCV_TIMED_OUT);
    HANDOFF_REQUIRE(!mach_port_deallocate(task, service));
    HANDOFF_REQUIRE(!mach_port_get_attributes(task, service, MACH_PORT_RECEIVE_STATUS,
                                              (mach_port_info_t)&status, &size));
    HANDOFF_REQUIRE(!status.mps_msgcount && !status.mps_srights);
    HANDOFF_REQUIRE(!port_read(receiver, &packet, 500) && packet.header.msgh_id == MACH_NOTIFY_NO_SENDERS);
    HANDOFF_REQUIRE(port_read(receiver, &packet, 0) == MACH_RCV_TIMED_OUT);
done:
    if (child > 0) {
        do { waited = waitpid(child, &child_status, 0); } while (waited < 0 && errno == EINTR);
        if (!failure && (waited != child || child_status)) failure = __LINE__;
    }
    if (slots) {
        for (unsigned i = 0; i < count; ++i)
            if (MACH_PORT_VALID(slots[i])) mach_port_deallocate(task, slots[i]);
        vm_deallocate(task, (vm_address_t)slots, count * sizeof *slots);
    }
    if (service) mach_port_destroy(task, service);
    if (receiver) mach_port_destroy(task, receiver);
    printf("ipc handoff child=%d recovered=%d queued=%d senders=%u failure=%d\n",
           child_status, recovered, queued, (unsigned)status.mps_srights, failure);
#undef HANDOFF_REQUIRE
    return failure != 0;
}

static int check_send_lifetime(mach_msg_type_name_t mode, int discard) {
    mach_port_t task = mach_task_self(), service = MACH_PORT_NULL, receiver = MACH_PORT_NULL;
    mach_port_t old = MACH_PORT_NULL;
    mach_msg_header_t ping = {0};
    mach_port_status_t status = {0};
    mach_msg_type_number_t count = MACH_PORT_RECEIVE_STATUS_COUNT;
    union { mach_msg_header_t header; unsigned char data[256]; } incoming;
    int failure = 0;
#define PORT_REQUIRE(expr) do { if (!(expr)) { failure = __LINE__; goto done; } } while (0)
    PORT_REQUIRE(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &service));
    PORT_REQUIRE(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &receiver));
    if (mode != MACH_MSG_TYPE_MAKE_SEND)
        PORT_REQUIRE(!mach_port_insert_right(task, service, service, MACH_MSG_TYPE_MAKE_SEND));
    ping.msgh_bits = MACH_MSGH_BITS(mode, 0);
    ping.msgh_remote_port = service;
    ping.msgh_size = sizeof ping;
    ping.msgh_id = 123;
    PORT_REQUIRE(!mach_msg(&ping, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof ping, 0, 0, 200, 0));
    PORT_REQUIRE(!mach_port_request_notification(task, service, MACH_NOTIFY_NO_SENDERS, 1, receiver,
                                                MACH_MSG_TYPE_MAKE_SEND_ONCE, &old) && !old);
    if (mode == MACH_MSG_TYPE_COPY_SEND) PORT_REQUIRE(!mach_port_deallocate(task, service));
    // Only the message owns a send right now. A size query leaves it queued.
    PORT_REQUIRE(mach_msg(&incoming.header, MACH_RCV_MSG | MACH_RCV_LARGE | MACH_RCV_TIMEOUT,
                          0, sizeof ping, service, 200, 0) == MACH_RCV_TOO_LARGE);
    PORT_REQUIRE(!mach_port_get_attributes(task, service, MACH_PORT_RECEIVE_STATUS,
                                          (mach_port_info_t)&status, &count));
    PORT_REQUIRE(status.mps_msgcount == 1 && status.mps_srights);
    PORT_REQUIRE(mach_msg(&incoming.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                          sizeof incoming, receiver, 0, 0) == MACH_RCV_TIMED_OUT);
    PORT_REQUIRE(mach_msg(&incoming.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                          discard ? sizeof ping : sizeof incoming, service, 200, 0)
                 == (discard ? MACH_RCV_TOO_LARGE : MACH_MSG_SUCCESS));
    PORT_REQUIRE(discard || incoming.header.msgh_id == 123);
    count = MACH_PORT_RECEIVE_STATUS_COUNT;
    PORT_REQUIRE(!mach_port_get_attributes(task, service, MACH_PORT_RECEIVE_STATUS,
                                          (mach_port_info_t)&status, &count));
    PORT_REQUIRE(!status.mps_msgcount && !status.mps_srights);
    PORT_REQUIRE(!mach_msg(&incoming.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                           sizeof incoming, receiver, 200, 0));
    PORT_REQUIRE(incoming.header.msgh_id == MACH_NOTIFY_NO_SENDERS);
    PORT_REQUIRE(mach_msg(&incoming.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                          sizeof incoming, receiver, 0, 0) == MACH_RCV_TIMED_OUT);
done:
    if (service) mach_port_mod_refs(task, service, MACH_PORT_RIGHT_RECEIVE, -1);
    if (receiver) mach_port_mod_refs(task, receiver, MACH_PORT_RIGHT_RECEIVE, -1);
    printf("ipc destination mode=%u discard=%d queued=%u senders=%u failure=%d\n",
           (unsigned)mode, discard, status.mps_msgcount, (unsigned)status.mps_srights, failure);
#undef PORT_REQUIRE
    return failure != 0;
}
