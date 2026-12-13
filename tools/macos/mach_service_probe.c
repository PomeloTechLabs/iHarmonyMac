/* Exercise the original libSystem bootstrap API from separate launchd jobs. */
#include <mach/mach.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/attr.h>
#include <unistd.h>

extern kern_return_t bootstrap_check_in(mach_port_t, const char *, mach_port_t *);
extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);

static const char service_name[] = "dev.mine.mach-round-trip";
enum { REQUEST = 0x4948, REPLY = 0x4949, TIMEOUT_MS = 15000, COPY_SEND = 19 };

struct payload {
    mach_msg_header_t header;
    uint32_t value;
};

struct receive_buffer {
    struct payload message;
    mach_msg_audit_trailer_t trailer;
};

static int report(const char *operation, kern_return_t result) {
    printf("%s: %#x\n", operation, (unsigned int)result);
    fflush(NULL);
    return result != KERN_SUCCESS;
}

static int serve(mach_port_t bootstrap) {
    mach_port_t port;
    if (report("server check-in", bootstrap_check_in(bootstrap, service_name, &port))) {
        return 1;
    }
    struct receive_buffer request = {0};
    kern_return_t result = mach_msg(&request.message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                                    0, sizeof(request), port, TIMEOUT_MS, MACH_PORT_NULL);
    if (report("server receive", result) || request.message.header.msgh_id != REQUEST ||
        request.message.header.msgh_size != sizeof(request.message) || request.message.value != 41) {
        return 1;
    }
    struct payload reply = {
        .header = {
            .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0),
            .msgh_size = sizeof(reply),
            .msgh_remote_port = request.message.header.msgh_remote_port,
            .msgh_id = REPLY,
        },
        .value = request.message.value + 1,
    };
    result = mach_msg(&reply.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(reply), 0,
                      MACH_PORT_NULL, TIMEOUT_MS, MACH_PORT_NULL);
    return report("server sent 42", result);
}

static int call(mach_port_t bootstrap) {
    mach_port_t remote, local;
    if (report("client lookup", bootstrap_look_up(bootstrap, service_name, &remote)) ||
        report("client reply port", mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE,
                                                       &local))) {
        return 1;
    }
    struct payload request = {
        .header = {
            .msgh_bits = MACH_MSGH_BITS(COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
            .msgh_size = sizeof(request),
            .msgh_remote_port = remote,
            .msgh_local_port = local,
            .msgh_id = REQUEST,
        },
        .value = 41,
    };
    kern_return_t result = mach_msg(&request.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
                                    sizeof(request), 0, MACH_PORT_NULL, TIMEOUT_MS, MACH_PORT_NULL);
    if (report("client sent 41", result)) {
        return 1;
    }
    struct receive_buffer reply = {0};
    result = mach_msg(&reply.message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(reply),
                      local, TIMEOUT_MS, MACH_PORT_NULL);
    if (report("client receive", result) || reply.message.header.msgh_id != REPLY ||
        reply.message.header.msgh_size != sizeof(reply.message) || reply.message.value != 42) {
        return 1;
    }
    return report("client received 42", KERN_SUCCESS);
}

static int check_data_volume(void) {
    static const char visible[] = "/Users/.mine-macos-data-probe";
    static const char backing[] = "/System/Volumes/Data/Users/.mine-macos-data-probe";
    int writer = open(visible, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (report("Data create through /Users", writer < 0)) {
        return 1;
    }
    const char payload = 'M';
    int status = report("Data write", pwrite(writer, &payload, 1, 0) != 1);
    int reader = open(backing, O_RDONLY);
    if (report("Data open through mount", reader < 0)) {
        status = 1;
    } else {
        char value = 0;
        status |= report("Data shared contents", pread(reader, &value, 1, 0) != 1 || value != payload);
        struct attrlist attributes = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_DEVID};
        struct { uint32_t length, device; } from_alias, from_mount, system;
        status |= report("Data shared mount identity",
                         getattrlist(visible, &attributes, &from_alias, sizeof(from_alias), 0) != 0 ||
                         getattrlist(backing, &attributes, &from_mount, sizeof(from_mount), 0) != 0 ||
                         getattrlist("/System", &attributes, &system, sizeof(system), 0) != 0 ||
                         from_alias.device != from_mount.device || from_alias.device == system.device);
        close(reader);
    }
    close(writer);
    status |= report("Data unlink through /Users", unlink(visible) != 0);
    return status;
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3) {
        return 2;
    }
    mach_port_t bootstrap;
    if (report(argv[1], task_get_bootstrap_port(mach_task_self(), &bootstrap))) {
        return 1;
    }
    if (strcmp(argv[1], "server") == 0) {
        return serve(bootstrap);
    }
    if (strcmp(argv[1], "client") != 0 || (argc == 3 && strcmp(argv[2], "data") != 0)) {
        return 2;
    }
    if (argc == 3 && check_data_volume()) {
        return 1;
    }
    return call(bootstrap);
}
