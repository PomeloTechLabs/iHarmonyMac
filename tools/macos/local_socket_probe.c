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

static int check_local_socket(int type) {
    char directory[] = "/var/tmp/mine-local-XXXXXX";
    int server = -1, client = -1, accepted = -1, dir = -1, rc = 1;
    struct sockaddr_un address = {.sun_family = AF_UNIX}, reply = {0};
    struct stat info = {0};
    socklen_t n = sizeof(reply);
    char byte = 0;
    int line = 0;
#define CHECK(expr) do { if (!(expr)) { line = __LINE__; goto done; } } while (0)
    if (!mkdtemp(directory)) return 1;
    snprintf(address.sun_path, sizeof address.sun_path, "%s/%s", directory,
             "com.example.launchd.long-socket-name");
    address.sun_len = offsetof(struct sockaddr_un, sun_path) + strlen(address.sun_path);
    CHECK((server = socket(AF_UNIX, type, 0)) >= 0);
    CHECK((client = socket(AF_UNIX, type, 0)) >= 0);
    CHECK(bind(server, (struct sockaddr *)&address, address.sun_len) == 0);
    CHECK((dir = open(directory, O_RDONLY | O_DIRECTORY)) >= 0);
    CHECK(fstatat(dir, strrchr(address.sun_path, '/') + 1, &info, AT_SYMLINK_NOFOLLOW) == 0);
    CHECK(S_ISSOCK(info.st_mode));
    CHECK(getsockname(server, (struct sockaddr *)&reply, &n) == 0);
    CHECK(n == address.sun_len && !memcmp(&reply, &address, n));
    if (type == SOCK_STREAM) CHECK(listen(server, 1) == 0);
    CHECK(connect(client, (struct sockaddr *)&address, sizeof address) == 0);
    n = sizeof(reply);
    memset(&reply, 0, sizeof reply);
    CHECK(getpeername(client, (struct sockaddr *)&reply, &n) == 0);
    CHECK(n == address.sun_len && !memcmp(&reply, &address, n));
    if (type == SOCK_STREAM) CHECK((accepted = accept(server, NULL, NULL)) >= 0);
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
    CHECK(lstat(address.sun_path, &info) == -1 && errno == ENOENT);
    rc = 0;
done:
    printf("local socket type %d status %d line %d errno %d\n", type, rc, line, rc ? errno : 0);
    if (accepted >= 0) close(accepted);
    if (client >= 0) close(client);
    if (server >= 0) close(server);
    if (dir >= 0) close(dir);
    if (rc) unlink(address.sun_path);
    rmdir(directory);
    return rc;
#undef CHECK
}

#ifndef MINE_LOCAL_SOCKET_EMBEDDED
int main(void) {
    return check_local_socket(SOCK_STREAM) + check_local_socket(SOCK_DGRAM);
}
#endif
