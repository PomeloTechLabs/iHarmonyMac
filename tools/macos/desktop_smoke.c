/* SPDX-License-Identifier: MIT */
// Optional launcher for macos-full-abi. Never changes login state.
#define MINE_LOCAL_SOCKET_EMBEDDED 1
#include "local_socket_probe.c"
#define MINE_AUDIT_EMBEDDED 1
#include "audit_session_probe.c"
#include <sys/wait.h>

static int run_block_probe(const char *path) {
    // HDC file send creates a non-executable file in the app's private Data.
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return 1;
    struct stat st;
    int ready = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
                ((st.st_mode & S_IXUSR) || !fchmod(fd, 0755));
    close(fd);
    if (!ready) return 1;
    pid_t child = fork();
    if (child < 0) return 1;
    if (!child) {
        execl(path, path, (char *)NULL);
        _exit(126);
    }
    int status;
    pid_t result;
    do {
        result = waitpid(child, &status, 0);
    } while (result < 0 && errno == EINTR);
    if (result != child) return 1;
    printf("ABI %s status %d\n", path, status);
    return !WIFEXITED(status) || WEXITSTATUS(status) != 0;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    int errors = check_local_socket(SOCK_STREAM);
    errors += check_local_socket(SOCK_DGRAM);
    errors += run_block_probe("/Library/mine-block-arm64");
    errors += run_block_probe("/Library/mine-block-arm64e");
    errors += check_session_events();
    return errors != 0;
}
