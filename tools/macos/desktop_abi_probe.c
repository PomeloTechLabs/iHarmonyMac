/* SPDX-License-Identifier: MIT */
// Build for arm64-apple-macos12. Read-only checks on the current task.
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern int csops(pid_t, unsigned int, void *, size_t);

static int check_desktop_abi(void) {
    int errors = 0;
    const unsigned counts[] = {11, 12, 16, 17, 19};
    for (unsigned i = 0; i < sizeof counts / sizeof counts[0]; i++) {
        vm_region_submap_info_data_64_t info = {0};
        const mach_vm_address_t pc = (uintptr_t)&check_desktop_abi;
        mach_vm_address_t addr = pc;
        mach_vm_size_t size = 0;
        natural_t depth = 5;
        mach_msg_type_number_t n = counts[i];
        int kr = mach_vm_region_recurse(mach_task_self(), &addr, &size, &depth,
                                        (vm_region_recurse_info_t)&info, &n);
        int ok = n == 11 ? kr == KERN_INVALID_ARGUMENT :
            !kr && n == counts[i] && addr <= pc && pc - addr < size && !depth &&
            (info.protection & VM_PROT_EXECUTE);
        printf("region count %u returned %u status %d ok %d\n", counts[i], n, kr, ok);
        errors += !ok;
    }
    mach_vm_address_t next = 0;
    unsigned walked = 0;
    int result = -1;
    for (; walked < 25000; ++walked) {
        vm_region_submap_info_data_64_t info = {0};
        mach_vm_address_t addr = next;
        mach_vm_size_t size = 0;
        natural_t depth = 0;
        mach_msg_type_number_t n = VM_REGION_SUBMAP_INFO_COUNT_64;
        result = mach_vm_region_recurse(mach_task_self(), &addr, &size, &depth,
                                        (vm_region_recurse_info_t)&info, &n);
        if (result || addr < next || addr + size <= addr || n != 19 || depth) break;
        next = addr + size;
    }
    errors += !walked || result != KERN_INVALID_ADDRESS;
    struct stat node = {0};
    int rc = stat("/dev/console", &node);
    printf("regions %u end %d console status %d char %d uid %u gid %u\n",
           walked, result, rc, S_ISCHR(node.st_mode), node.st_uid, node.st_gid);
    errors += rc || !S_ISCHR(node.st_mode);
    unsigned char digest[20] = {0};
    rc = csops(getpid(), 5, digest, sizeof digest);
    printf("self CDHash status %d ", rc);
    for (unsigned i = 0; i < sizeof digest; ++i) printf("%02x", digest[i]);
    puts("");
    errors += rc != 0;
    thread_identifier_info_data_t ident = {0};
    thread_basic_info_data_t basic = {0};
    thread_t thread = mach_thread_self();
    uint64_t tid = 0;
    pthread_threadid_np(NULL, &tid);
    mach_msg_type_number_t n = THREAD_IDENTIFIER_INFO_COUNT;
    int id_rc = thread_info(thread, THREAD_IDENTIFIER_INFO, (thread_info_t)&ident, &n);
    n = THREAD_BASIC_INFO_COUNT;
    int basic_rc = thread_info(thread, THREAD_BASIC_INFO, (thread_info_t)&basic, &n);
    mach_port_deallocate(mach_task_self(), thread);
    printf("thread identifier %d match %d basic %d run state %d\n",
           id_rc, tid && tid == ident.thread_id, basic_rc, basic.run_state);
    errors += id_rc || !tid || tid != ident.thread_id || basic_rc || !basic.run_state;
    return errors;
}

#ifndef MINE_DESKTOP_PROBE_EMBEDDED
int main(void) { return check_desktop_abi(); }
#endif
