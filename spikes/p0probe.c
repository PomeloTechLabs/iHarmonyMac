// SPDX-License-Identifier: GPL-3.0-or-later

// P0 probe: what the host lets a fork-per-process, native-execution XNU personality do.
// Build: $NDK/toolchains/llvm/prebuilt/darwin-x86_64/bin/aarch64-linux-android33-clang -O2 -static p0probe.c
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <linux/filter.h>
#include <linux/futex.h>
#include <linux/seccomp.h>
#include <setjmp.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

static sigjmp_buf jb;
static void on_ill(int sig) { siglongjmp(jb, sig); }

#define PROBE(name, ...)                                   \
  do {                                                              \
    int s = sigsetjmp(jb, 1);                                       \
    if (s == 0) {                                                   \
      __asm__ volatile(__VA_ARGS__);                        \
      printf("  %-28s ok\n", name);                                 \
    } else {                                                        \
      printf("  %-28s SIG%s\n", name, s == SIGILL ? "ILL" : "?");   \
    }                                                               \
  } while (0)

static void probe_isa(void) {
  struct sigaction sa = {0};
  sa.sa_handler = on_ill;
  sigaction(SIGILL, &sa, 0);
  uint64_t v = 1, w = 2;
  uint64_t *p = &v;
  printf("ISA (instructions arm64e iOS code assumes):\n");
  PROBE("LSE cas", ".arch_extension lse\n cas %0, %1, [%2]" : "+r"(w) : "r"(w), "r"(p) : "memory");
  PROBE("LSE ldadd", ".arch_extension lse\n ldadd %1, %0, [%2]" : "=r"(w) : "r"(w), "r"(p) : "memory");
  PROBE("RCpc ldapr", ".arch_extension rcpc\n ldapr %0, [%1]" : "=r"(w) : "r"(p) : "memory");
  PROBE("pacia (non-hint)", ".arch_extension pauth\n pacia %0, %1" : "+r"(w) : "r"(v));
  PROBE("autia (non-hint)", ".arch_extension pauth\n autia %0, %1" : "+r"(w) : "r"(v));
  PROBE("xpaci", ".arch_extension pauth\n xpaci %0" : "+r"(w));
  PROBE("pacga", ".arch_extension pauth\n pacga %0, %1, %1" : "=r"(w) : "r"(v));
  PROBE("ldraa", ".arch_extension pauth\n ldraa %0, [%1]" : "=r"(w) : "r"(p) : "memory");
  PROBE("paciasp (hint)", "paciasp\n autiasp" ::: "x30");
  // The OHOS assembler does not recognize these per-instruction extensions.
  PROBE("fjcvtzs w9, d0", "fmov d0, #1.0\n .inst 0x1e7e0009" ::: "d0", "x9");
  PROBE("fadd h0, h0, h0", ".inst 0x1ee02800" ::: "d0");
  PROBE("sdot v0.4s, v1.16b, v2.16b", ".inst 0x4e829420" ::: "v0");
  PROBE("tpidrro_el0 read", "mrs %0, tpidrro_el0" : "=r"(w));
  PROBE("cntvct_el0 read", "mrs %0, cntvct_el0" : "=r"(w));
  const uint64_t address = (uintptr_t)p;
  uint64_t signed_address = address, authenticated = address;
  PROBE("pacia/autia round trip",
        ".arch_extension pauth\n pacia %0, %2\n mov %1, %0\n autia %1, %2"
        : "+&r"(signed_address), "=&r"(authenticated) : "r"(v));
  printf("  PACIA changed address=%d; AUTIA recovered=%d\n",
         signed_address != address, authenticated == address);
  errno = 0;
  const int keys = prctl(61 /* PR_PAC_GET_ENABLED_KEYS */, 0, 0, 0, 0);
  const int keys_error = errno;
  printf("  PAC keys query=%d errno=%d\n", keys, keys_error);
  // Turn the address keys off (Linux 5.13+): authentication then passes unsigned pointers.
  int k = prctl(60 /* PR_PAC_SET_ENABLED_KEYS */, 0xf, 0, 0, 0);
  printf("PAC keys disabled: %s\n", k == 0 ? "ok" : strerror(errno));
  if (k == 0) {
    w = (uint64_t)p;
    PROBE("  ldraa unsigned ptr", ".arch_extension pauth\n ldraa %0, [%1]" : "=r"(w) : "r"(p) : "memory");
    w = 0x1234;
    PROBE("  autia unsigned", ".arch_extension pauth\n autia %0, %1" : "+r"(w) : "r"(v));
    printf("  autia left pointer unchanged: %s\n", w == 0x1234 ? "yes" : "no");
  }
}

// seccomp: trap svc issued from [lo, hi) — the guest range — and pass the host's own.
static volatile int sigsys_seen;
static volatile long sigsys_nr;
static void on_sys(int sig, siginfo_t *si, void *uc) {
  (void)sig;
  sigsys_seen = 1;
  sigsys_nr = si->si_syscall;
  ucontext_t *u = uc;
  u->uc_mcontext.regs[0] = 42;  // the "XNU" answer
}

static int probe_seccomp(void) {
  // A guest code page at a fixed iOS-like address.
  void *code = mmap((void *)0x100000000ul, 0x4000, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  if (code != (void *)0x100000000ul) { printf("  guest code map failed: %s\n", strerror(errno)); return 1; }
  uint32_t *c = code;
  c[0] = 0xd2800030;  // mov x16, #1   (Darwin: exit; x16 holds the number)
  c[1] = 0xd2800008 | (SYS_getpid << 5);  // mov x8, #__NR_getpid
  c[2] = 0xd4001001;  // svc #0x80
  c[3] = 0xd65f03c0;  // ret
  __builtin___clear_cache((char *)c, (char *)(c + 4));
  if (mprotect(code, 0x4000, PROT_READ | PROT_EXEC) != 0) {
    printf("  guest RW to RX: %s\n", strerror(errno));
    munmap(code, 0x4000);
    return 1;
  }
  printf("  guest RW to RX: ok\n");

  uint64_t lo = 0x100000000ul, hi = 0x1800000000ul;
  struct sock_filter f[] = {
    BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
    BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)(lo >> 32), 0, 2),
    BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)(hi >> 32), 1, 0),
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
    BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  struct sock_fprog prog = {sizeof f / sizeof f[0], f};
  struct sigaction sa = {0};
  sa.sa_sigaction = on_sys;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGSYS, &sa, 0);
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) ||
      syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog) != 0) {
    printf("  seccomp TSYNC install failed: %s\n", strerror(errno));
    munmap(code, 0x4000);
    return 1;
  }
  long r = ((long (*)(void))code)();
  const int host_ok = getpid() > 0;
  printf("  guest svc trapped=%d linux-nr(x8)=%ld ret=%ld; host getpid still works: %d\n",
         sigsys_seen, sigsys_nr, r, host_ok);
  munmap(code, 0x4000);
  return !(sigsys_seen && sigsys_nr == SYS_getpid && r == 42 && host_ok);
}

static int probe_memory(void) {
  // Match vm::reserve_all(): 4 GiB .. 96 GiB.
  void *r = mmap((void *)0x100000000ul, 0x1700000000ul, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
  const int reserve_ok = r == (void *)0x100000000ul;
  printf("  reserve 4..96 GiB: %s\n", reserve_ok ? "ok" : strerror(errno));
  if (r != MAP_FAILED) munmap(r, 0x1700000000ul);

  void *rwx = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  printf("  anonymous RWX: %s\n", rwx == MAP_FAILED ? strerror(errno) : "ok");
  if (rwx != MAP_FAILED) munmap(rwx, 0x4000);

#if defined(__OHOS__)
  const int code_fd = (int)syscall(SYS_memfd_create, "guest-code", 1 /* MFD_CLOEXEC */);
  const uint32_t return_42[] = {0x52800540, 0xd65f03c0};
  if (code_fd >= 0 && ftruncate(code_fd, 0x4000) == 0 &&
      pwrite(code_fd, return_42, sizeof return_42, 0) == sizeof return_42) {
    void *exec = mmap(NULL, 0x4000, PROT_READ | PROT_EXEC, MAP_PRIVATE, code_fd, 0);
    printf("  memfd private RX: %s\n", exec == MAP_FAILED ? strerror(errno) : "mapped");
    if (exec != MAP_FAILED) {
      __builtin___clear_cache(exec, (char *)exec + sizeof return_42);
      printf("  memfd guest code returned %d\n", ((int (*)(void))exec)());
      munmap(exec, 0x4000);
    }
    void *readable = mmap(NULL, 0x4000, PROT_READ, MAP_PRIVATE, code_fd, 0);
    if (readable != MAP_FAILED) {
      const int protected = mprotect(readable, 0x4000, PROT_READ | PROT_EXEC);
      printf("  memfd private R to RX: %s\n", protected == 0 ? "ok" : strerror(errno));
      munmap(readable, 0x4000);
    }
  } else {
    printf("  memfd executable staging: %s\n", strerror(errno));
  }
  if (code_fd >= 0) close(code_fd);
  void *shared_code = mmap(NULL, 0x4000, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (shared_code != MAP_FAILED) {
    memcpy(shared_code, return_42, sizeof return_42);
    __builtin___clear_cache(shared_code, (char *)shared_code + sizeof return_42);
    const int protected = mprotect(shared_code, 0x4000, PROT_READ | PROT_EXEC);
    printf("  anonymous shared RW to RX: %s\n", protected == 0 ? "ok" : strerror(errno));
    if (protected == 0) {
      pid_t code_child = fork();
      if (code_child == 0) _exit(((int (*)(void))shared_code)());
      int code_status = 0;
      if (code_child > 0 && waitpid(code_child, &code_status, 0) == code_child)
        printf("  anonymous shared code child status=%#x\n", code_status);
    }
    munmap(shared_code, 0x4000);
  }
#endif

  // memfd shared across fork, at the same address in both, with a cross-process futex.
  int fd = (int)syscall(SYS_memfd_create, "kernel-arena", 1 /* MFD_CLOEXEC */);
  if (fd < 0) { printf("  memfd_create: %s\n", strerror(errno)); return 1; }
  if (ftruncate(fd, 1 << 20) != 0) {
    printf("  memfd ftruncate: %s\n", strerror(errno));
    close(fd);
    return 1;
  }
  volatile uint32_t *a = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (a == MAP_FAILED) { printf("  shared mmap: %s\n", strerror(errno)); return 1; }
  a[0] = 0;
  a[2] = 0x1234;
  pid_t pid = fork();
  if (pid == 0) {
    if (a[2] != 0x1234) _exit(2);
    a[1] = 0xC0FFEE;
    __atomic_store_n(&a[0], 1, __ATOMIC_RELEASE);
    syscall(SYS_futex, a, FUTEX_WAKE, 1, 0, 0, 0);
    _exit(7);
  }
  if (pid < 0) {
    printf("  fork: %s\n", strerror(errno));
    munmap((void *)a, 1 << 20);
    return 1;
  }
  struct timespec timeout = {2, 0};
  int futex_rc = (int)syscall(SYS_futex, a, FUTEX_WAIT, 0, &timeout, 0, 0);
  int futex_error = futex_rc < 0 ? errno : 0;
  int status = 0;
  pid_t reaped;
  do {
    reaped = waitpid(pid, &status, 0);
  } while (reaped < 0 && errno == EINTR);
  const int shared_ok = __atomic_load_n(&a[0], __ATOMIC_ACQUIRE) == 1 && a[1] == 0xC0FFEE;
  const int exit_ok = reaped == pid && WIFEXITED(status) && WEXITSTATUS(status) == 7;
  printf("  memfd across fork: %s, futex wait=%d errno=%d, waitpid status=%#x\n",
         shared_ok ? "ok" : "FAILED", futex_rc, futex_error, status);
  munmap((void *)a, 1 << 20);
  return !(reserve_ok && shared_ok && exit_ok && (!futex_error || futex_error == EAGAIN));
}

#if defined(__OHOS__)
int idroid_host_probe(void) {
#else
int main(void) {
#endif
  probe_isa();
  printf("memory:\n");
  printf("  HWCAP=%#lx HWCAP2=%#lx\n", getauxval(AT_HWCAP), getauxval(AT_HWCAP2));
  const int memory_failed = probe_memory();
  uint64_t input = 0x12345678, output = 0;
  struct iovec local = {&output, sizeof output}, remote = {&input, sizeof input};
  errno = 0;
  ssize_t copied = syscall(SYS_process_vm_readv, getpid(), &local, 1, &remote, 1, 0);
  int copy_error = errno;
  printf("  process_vm_readv self: bytes=%zd errno=%d value_matches=%d\n",
         copied, copy_error, output == input);
  printf("seccomp by instruction pointer:\n");
  return probe_seccomp() || memory_failed;
}
