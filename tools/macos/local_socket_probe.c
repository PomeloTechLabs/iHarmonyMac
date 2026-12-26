/* SPDX-License-Identifier: MIT */
// Run inside the macOS guest. Only uses a temporary directory owned by this run.
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static int check_peer_pid(int fd, const char *side) {
    pid_t peer = -1;
    socklen_t length = sizeof peer;
    int error = getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &peer, &length) ? errno : 0;
    int failed = error || length != sizeof peer || peer != getpid();
    printf("local peerpid %s status %d length %u errno %d\n", side, failed, length, error);
    return failed;
}

// A connected pair needs no pathname permission. Check every stage even
// if the preceding SO_NREAD reported zero for a nonempty receive queue.
static int check_local_pair(void) {
    int pair[2], errors = 0;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) {
        printf("local socketpair failed errno %d\n", errno);
        return 1;
    }
    errors += check_peer_pid(pair[0], "socketpair");
    const char data[] = "hello";
    const int expected[] = {5, 3, 0};
    errno = 0;
    if (send(pair[1], data, 5, MSG_DONTWAIT) != 5) {
        printf("local nread send failed errno %d\n", errno);
        errors++;
        goto done;
    }
    for (size_t i = 0; i < sizeof expected / sizeof expected[0]; ++i) {
        int count = -1;
        socklen_t length = sizeof count;
        int error = getsockopt(pair[0], SOL_SOCKET, SO_NREAD, &count, &length) ? errno : 0;
        int failed = error || length != sizeof count || count != expected[i];
        printf("local nread expected %d got %d status %d length %u errno %d\n",
               expected[i], count, failed, length, error);
        errors += failed;
        if (!expected[i]) break;
        char buffer[3];
        size_t size = expected[i] - expected[i + 1];
        errno = 0;
        if (recv(pair[0], buffer, size, MSG_DONTWAIT) != (ssize_t)size ||
            memcmp(buffer, data + 5 - expected[i], size)) {
            printf("local nread drain failed errno %d\n", errno);
            errors++;
            break;
        }
    }
done:
    close(pair[0]);
    close(pair[1]);
    return errors != 0;
}

static int check_local_socket(int type) {
    char directory[] = "/var/tmp/mine-local-XXXXXX";
    int errors = type == SOCK_STREAM ? check_local_pair() : 0;
    int server = -1, client = -1, accepted = -1, dir = -1, rc = 1;
    int created = 0, bound = 0;
    struct sockaddr_un address = {.sun_family = AF_UNIX}, reply = {0};
    struct stat info = {0};
    socklen_t n = sizeof(reply);
    char byte = 0;
    int line = 0;
#define CHECK(expr) do { if (!(expr)) { line = __LINE__; goto done; } } while (0)
    CHECK(mkdtemp(directory));
    created = 1;
    // Use all 103 bytes before sun_path's NUL. The host's sandbox prefix
    // cannot fit alongside this name, even with a very short guest root.
    const char *leaf = type == SOCK_STREAM ?
        "com.example.desktop.application.profile.single-instance-main.SingletonSocket" :
        "com.example.launchd.long-socket-name";
    int length = snprintf(address.sun_path, sizeof address.sun_path, "%s/%s", directory, leaf);
    CHECK(length > 0 && (size_t)length < sizeof address.sun_path);
    if (type == SOCK_STREAM) CHECK((size_t)length == sizeof address.sun_path - 1);
    address.sun_len = offsetof(struct sockaddr_un, sun_path) + strlen(address.sun_path);
    CHECK((server = socket(AF_UNIX, type, 0)) >= 0);
    CHECK((client = socket(AF_UNIX, type, 0)) >= 0);
    CHECK(bind(server, (struct sockaddr *)&address, address.sun_len) == 0);
    bound = 1;
    CHECK((dir = open(directory, O_RDONLY | O_DIRECTORY)) >= 0);
    CHECK(fstatat(dir, leaf, &info, AT_SYMLINK_NOFOLLOW) == 0);
    CHECK(S_ISSOCK(info.st_mode));
    CHECK(getsockname(server, (struct sockaddr *)&reply, &n) == 0);
    CHECK(n == address.sun_len && !memcmp(&reply, &address, n));
    if (type == SOCK_STREAM) {
        CHECK(listen(server, 1) == 0);
        // A second instance must find the existing listener, then connect
        // to it without displacing the socket or rebinding the client.
        int second = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(second >= 0);
        int collision = bind(second, (struct sockaddr *)&address, address.sun_len) ? errno : 0;
        close(second);
        printf("local singleton path bytes %d status %d collision errno %d\n",
               length, collision != EADDRINUSE, collision);
        errors += collision != EADDRINUSE;
        errno = 0;
    }
    CHECK(connect(client, (struct sockaddr *)&address, sizeof address) == 0);
    n = sizeof(reply);
    memset(&reply, 0, sizeof reply);
    CHECK(getpeername(client, (struct sockaddr *)&reply, &n) == 0);
    CHECK(n == address.sun_len && !memcmp(&reply, &address, n));
    if (type == SOCK_STREAM) {
        CHECK((accepted = accept(server, NULL, NULL)) >= 0);
        errors += check_peer_pid(client, "client");
        errors += check_peer_pid(accepted, "accepted");
    }
    CHECK(send(client, "S", 1, 0) == 1);
    CHECK(recv(accepted >= 0 ? accepted : server, &byte, 1, MSG_DONTWAIT) == 1 && byte == 'S');
    if (type == SOCK_DGRAM) {
        // Bound the test even if the host changes its queue limit.
        int sent = 0;
        while (sent < 4096 && send(client, "Q", 1, MSG_DONTWAIT) == 1) ++sent;
        CHECK(sent > 0 && sent < 4096 && errno == ENOBUFS);
        CHECK(recv(server, &byte, 1, MSG_DONTWAIT) == 1 && byte == 'Q');
        CHECK(send(client, "R", 1, MSG_DONTWAIT) == 1);
    }
    CHECK(unlink(address.sun_path) == 0);
    bound = 0;
    CHECK(lstat(address.sun_path, &info) == -1 && errno == ENOENT);
    rc = 0;
done:
    printf("local socket type %d status %d line %d errno %d\n", type, rc, line, rc ? errno : 0);
    if (accepted >= 0) close(accepted);
    if (client >= 0) close(client);
    if (server >= 0) close(server);
    if (dir >= 0) close(dir);
    if (bound && unlink(address.sun_path) && errno != ENOENT) {
        printf("local socket unlink failed errno %d\n", errno);
        errors++;
    }
    if (created && rmdir(directory)) {
        printf("local socket rmdir failed errno %d\n", errno);
        errors++;
    }
    return rc || errors;
#undef CHECK
}

#ifndef MINE_LOCAL_SOCKET_EMBEDDED
int main(int argc, char **argv) {
    int errors = check_local_socket(SOCK_STREAM);
    // The compact desktop intentionally excludes pathname datagrams.
    if (argc == 2 && !strcmp(argv[1], "--stream")) return errors;
    return errors + check_local_socket(SOCK_DGRAM);
}
#endif
