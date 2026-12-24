// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdint.h>
#include <stdio.h>

// Control threads only. The pointer may already be stale at stop. Never
// dereference it or log addresses, and report unknown objects explicitly.
static void reportAudioMapping(int fd, const char *role, uintptr_t buffer) {
    if (!buffer) return;
    mach_vm_address_t start = buffer;
    mach_vm_size_t bytes = 0;
    natural_t depth = 0;
    vm_region_submap_info_data_64_t info = {0};
    mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
    kern_return_t kr = mach_vm_region_recurse(mach_task_self(), &start, &bytes, &depth,
                                              (vm_region_recurse_info_t)&info, &count);
    if (kr || count < 16 || info.is_submap || start > buffer || buffer - start >= bytes) {
        dprintf(fd, "%s object unavailable kr=%d\n", role, kr);
        return;
    }
    dprintf(fd, "%s object=%u offset=%llu remaining=%llu mode=%u\n", role,
            (unsigned)info.object_id, (unsigned long long)(info.offset + (buffer - start)),
            (unsigned long long)(bytes - (buffer - start)), (unsigned)info.share_mode);
}
