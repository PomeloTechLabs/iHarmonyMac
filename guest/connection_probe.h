// SPDX-License-Identifier: GPL-3.0-or-later
// One request per QA process. Keep callback data valid even on cancellation
// after a timeout. No credentials, cookies or application data are sent.
#pragma once
#include <Network/Network.h>
#include <stdio.h>
#include <string.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <netdb.h>
#include <time.h>
#include <unistd.h>

// Select the IPv4 source without sending a datagram. Compare the socket and
// the Darwin route snapshot without logging addresses or network identifiers.
static void check_default_route(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) { puts("network route socket unavailable"); return; }
    struct sockaddr_in dest = {0}, local = {0};
    dest.sin_len = sizeof dest;
    dest.sin_family = AF_INET;
    dest.sin_addr.s_addr = htonl(0xc0000201);
    dest.sin_port = htons(80);
    socklen_t size = sizeof local;
    int selected = 0;
    socklen_t length = sizeof selected;
    struct ifaddrs *list = NULL;
    if (connect(fd, (struct sockaddr *)&dest, sizeof dest) ||
        getsockname(fd, (struct sockaddr *)&local, &size) || size < sizeof local ||
        local.sin_family != AF_INET || !local.sin_addr.s_addr || getifaddrs(&list)) {
        puts("network route unavailable");
    } else {
        // Darwin IP_OUT_IF is implemented by the container.
        if (getsockopt(fd, IPPROTO_IP, 0x25e0, &selected, &length)) selected = -1;
        const char *name = NULL;
        unsigned index = 0;
        for (struct ifaddrs *p = list; p; p = p->ifa_next) {
            if (p->ifa_addr && p->ifa_addr->sa_family == AF_INET && (p->ifa_flags & IFF_UP) &&
                ((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr == local.sin_addr.s_addr) {
                name = p->ifa_name;
                break;
            }
        }
        for (struct ifaddrs *p = list; name && p; p = p->ifa_next) {
            if (p->ifa_addr && p->ifa_addr->sa_family == AF_LINK && !strcmp(name,p->ifa_name))
                index = ((struct sockaddr_dl *)p->ifa_addr)->sdl_index;
        }
        printf("network route name=%s index=%u out=%d match=%d\n",
               name ? name : "-", index, selected, index && (int)index == selected);
        freeifaddrs(list);
    }
    close(fd);
}

struct ConnectionCheck {
    dispatch_semaphore_t connected, sent, received, cancelled;
    int ready, written, status;
    uint64_t started;
};

__attribute__((noinline))
static void observe_connection(nw_connection_t c, struct ConnectionCheck *check) {
    // All three handlers are nullable and can be replaced before start.
    // A removed handler must never fire. The live blocks capture a stable
    // pointer from their caller and run later on the connection's queue.
    nw_connection_set_path_changed_handler(c, ^(nw_path_t path) {
        (void)path;
        puts("network unexpected removed path handler");
    });
    nw_connection_set_path_changed_handler(c, NULL);
    nw_connection_set_viability_changed_handler(c, NULL);
    nw_connection_set_better_path_available_handler(c, NULL);
    nw_connection_set_path_changed_handler(c, ^(nw_path_t path) {
        printf("network path event status=%d v4=%d v6=%d dns=%d elapsed_ms=%llu\n",
               (int)nw_path_get_status(path), nw_path_has_ipv4(path), nw_path_has_ipv6(path),
               nw_path_has_dns(path),
               (unsigned long long)((clock_gettime_nsec_np(CLOCK_MONOTONIC)-check->started)/1000000));
    });
    nw_connection_set_viability_changed_handler(c, ^(bool viable) {
        printf("network viable event value=%d elapsed_ms=%llu\n", viable,
               (unsigned long long)((clock_gettime_nsec_np(CLOCK_MONOTONIC)-check->started)/1000000));
    });
    nw_connection_set_better_path_available_handler(c, ^(bool better) {
        printf("network better event value=%d elapsed_ms=%llu\n", better,
               (unsigned long long)((clock_gettime_nsec_np(CLOCK_MONOTONIC)-check->started)/1000000));
    });
    nw_connection_set_state_changed_handler(c, ^(nw_connection_state_t state, nw_error_t error) {
        printf("network tls state=%d domain=%d code=%d elapsed_ms=%llu\n", (int)state,
               error ? (int)nw_error_get_error_domain(error) : 0,
               error ? nw_error_get_error_code(error) : 0,
               (unsigned long long)((clock_gettime_nsec_np(CLOCK_MONOTONIC)-check->started)/1000000));
        if (state == nw_connection_state_cancelled)
            dispatch_semaphore_signal(check->cancelled);
        if (state == nw_connection_state_ready || state == nw_connection_state_failed) {
            if (state == nw_connection_state_ready) check->ready = 1;
            dispatch_semaphore_signal(check->connected);
        }
    });
}

__attribute__((noinline))
static void request_headers(nw_connection_t c, struct ConnectionCheck *check) {
    static const char request[] = "HEAD / HTTP/1.1\r\nHost: www.apple.com\r\n"
                                  "User-Agent: Mine/1.0\r\nAccept: */*\r\n\r\n";
    dispatch_data_t data = dispatch_data_create(request, sizeof request - 1, NULL, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
    nw_connection_send(c, data, NW_CONNECTION_DEFAULT_MESSAGE_CONTEXT, true, ^(nw_error_t error) {
        check->written = !error;
        dispatch_semaphore_signal(check->sent);
    });
#if !OS_OBJECT_USE_OBJC
    dispatch_release(data);
#endif
    nw_connection_receive(c, 12, 4096, ^(dispatch_data_t reply, nw_content_context_t context,
                                         bool complete, nw_error_t error) {
        (void)context;
        printf("network receive size=%zu complete=%d domain=%d code=%d\n",
               reply ? dispatch_data_get_size(reply) : 0, complete,
               error ? (int)nw_error_get_error_domain(error) : 0,
               error ? nw_error_get_error_code(error) : 0);
        if (reply && !error) {
            const void *ptr = NULL;
            size_t len = 0;
            dispatch_data_t view = dispatch_data_create_map(reply, &ptr, &len);
            const unsigned char *p = ptr;
            printf("network map length=%zu http1=%d\n", len, view && len >= 7 && !memcmp(p, "HTTP/1.", 7));
            if (view && len >= 12 && !memcmp(p, "HTTP/1.", 7) && p[8] == ' ') {
                int code = 0;
                for (int i = 9; i < 12; ++i) {
                    if (p[i] < '0' || p[i] > '9') { code = 0; break; }
                    code = code * 10 + p[i] - '0';
                }
                check->status = code;
            }
#if !OS_OBJECT_USE_OBJC
            if (view) dispatch_release(view);
#endif
        }
        dispatch_semaphore_signal(check->received);
    });
}

static int check_connection(void) {
    static struct ConnectionCheck check;
    check_default_route();
    // Keep TLS on the original hostname. Report resolver availability
    // independently without substituting addresses or changing trust.
    uint64_t before = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    struct addrinfo hints = {0}, *answers = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int result = getaddrinfo("www.apple.com", "443", &hints, &answers);
    unsigned resolved = 0, resolved6 = 0;
    for (struct addrinfo *p=answers; p; p=p->ai_next) {
        if (p->ai_family == AF_INET) ++resolved;
        if (p->ai_family == AF_INET6) ++resolved6;
    }
    if (answers) freeaddrinfo(answers);
    printf("network resolver rc=%d v4=%u v6=%u elapsed_ms=%llu\n", result, resolved, resolved6,
           (unsigned long long)((clock_gettime_nsec_np(CLOCK_MONOTONIC)-before)/1000000));
    check.connected = dispatch_semaphore_create(0);
    check.sent = dispatch_semaphore_create(0);
    check.received = dispatch_semaphore_create(0);
    check.cancelled = dispatch_semaphore_create(0);
    nw_endpoint_t endpoint = nw_endpoint_create_host("www.apple.com", "443");
    nw_parameters_t parameters = nw_parameters_create_secure_tcp(
        NW_PARAMETERS_DEFAULT_CONFIGURATION, NW_PARAMETERS_DEFAULT_CONFIGURATION);
    nw_connection_t connection = nw_connection_create(endpoint, parameters);
    if (!connection) return 1;
    dispatch_queue_t queue = dispatch_queue_create("dev.mine.network.check", DISPATCH_QUEUE_SERIAL);
    nw_connection_set_queue(connection, queue);
    check.started = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    observe_connection(connection, &check);
    nw_connection_start(connection);
    dispatch_time_t limit = dispatch_time(DISPATCH_TIME_NOW, 15*NSEC_PER_SEC);
    int ready = !dispatch_semaphore_wait(check.connected, limit) && check.ready;
    int sent = 0, status = 0;
    unsigned visited = 0, stopped = 0;
    nw_path_t current = nw_connection_copy_current_path(connection);
    if (current) {
        printf("network path status=%d v4=%d v6=%d dns=%d wifi=%d\n",
               (int)nw_path_get_status(current), nw_path_has_ipv4(current), nw_path_has_ipv6(current),
               nw_path_has_dns(current), nw_path_uses_interface_type(current, nw_interface_type_wifi));
        unsigned *all = &visited, *first = &stopped;
        nw_path_enumerate_interfaces(current, ^bool(nw_interface_t interface) {
            ++*all;
            const char *name = nw_interface_get_name(interface);
            printf("network path interface=%s index=%u type=%d\n", name ? name : "-",
                   nw_interface_get_index(interface), (int)nw_interface_get_type(interface));
            return true;
        });
        nw_path_enumerate_interfaces(current, ^bool(nw_interface_t interface) {
            if (interface) ++*first;
            return false;
        });
#if !OS_OBJECT_USE_OBJC
        nw_release(current);
#endif
    }
    printf("network visitors all=%u first=%u\n", visited, stopped);
    if (ready) {
        request_headers(connection, &check);
        sent = !dispatch_semaphore_wait(check.sent, limit) && check.written;
        if (!dispatch_semaphore_wait(check.received, limit)) status = check.status;
    }
    nw_connection_cancel(connection);
    int cancelled = !dispatch_semaphore_wait(check.cancelled, dispatch_time(DISPATCH_TIME_NOW, 2*NSEC_PER_SEC));
#if !OS_OBJECT_USE_OBJC
    nw_release(connection);
    nw_release(parameters);
    nw_release(endpoint);
    dispatch_release(queue);
#endif
    printf("network tls ready=%d sent=%d http=%d cancelled=%d\n", ready, sent, status, cancelled);
    return !ready || !sent || status != 200 || !cancelled || !visited || stopped!=1;
}
