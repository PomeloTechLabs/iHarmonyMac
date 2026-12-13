// SPDX-License-Identifier: MIT
// Run unmodified in macos-full-abi on a PAC-capable host. Compare results
// across thread creation, fork and a guest breakpoint round trip. Never
// dereference a signed pointer or print any pointer or authentication code.
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static uint64_t object;
static uint64_t reference[5];

static unsigned check(int init) {
    const uintptr_t value = (uintptr_t)&object;
    unsigned changed = 0;
    for (unsigned i = 1; i <= 16; ++i) {
        uint64_t p[5] = {value, value, value, value, 0};
        uint64_t mod = i;
#define SIGN(op, n) __asm__ volatile(op " %0, %1" : "+r"(p[n]) : "r"(mod))
        SIGN("pacia", 0);
        SIGN("pacib", 1);
        SIGN("pacda", 2);
        SIGN("pacdb", 3);
        __asm__ volatile("pacga %0, %1, %2" : "=r"(p[4]) : "r"(value), "r"(mod));
        for (unsigned j = 0; j != 5; ++j) {
            if (p[j] != (j == 4 ? 0 : value)) changed |= 1u << j;
            if (i == 1) {
                if (init) reference[j] = p[j];
                else if (p[j] != reference[j]) return 0;
            }
        }
        SIGN("autia", 0);
        SIGN("autib", 1);
        SIGN("autda", 2);
        SIGN("autdb", 3);
#undef SIGN
        for (unsigned j = 0; j != 4; ++j) if (p[j] != value) return 0;
    }
    return changed;
}

static int trap_check(void) {
    // iKernel's guest breakpoint for getuid, independent of fast veneers.
    register uint64_t uid __asm__("x0");
    register uint64_t call __asm__("x16") = 24;
    __asm__ volatile("brk #0x4d54" : "=r"(uid), "+r"(call) : : "x1", "cc", "memory");
    return uid == getuid() && check(0) == 31;
}

static void *worker(void *unused) {
    (void)unused;
    return (void *)(uintptr_t)trap_check();
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    unsigned mask = check(1);
    int trap = trap_check();
    pid_t pid = fork();
    if (pid == 0) _exit(!trap_check());
    int status = -1;
    int child = pid > 0 && waitpid(pid, &status, 0) == pid && status == 0;
    unsigned workers = 0;
    pthread_t threads[8];
    for (unsigned i = 0; i != 8; ++i)
        if (pthread_create(&threads[i], NULL, worker, NULL)) return 2;
    for (unsigned i = 0; i != 8; ++i) {
        void *result = NULL;
        if (!pthread_join(threads[i], &result) && result == (void *)1) ++workers;
    }
    printf("PAC continuity mask %u breakpoint %d fork %d threads %u/8\n", mask, trap, child, workers);
    return !(mask == 31 && trap && child && workers == 8);
}
