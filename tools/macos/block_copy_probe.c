/* SPDX-License-Identifier: MIT */
// Build as arm64 and arm64e with -fblocks. Exercise the actual guest Block
// runtime and the compiler's native indirect-call ABI with our own function.
#include <Block.h>
#include <dispatch/dispatch.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>

typedef int (^Callback)(int);
extern void *objc_retainBlock(void *);
extern void *objc_retain(void *);
extern void objc_release(void *);

static int test_helpers_and_dispatch(int base) {
    // Exercise BLOCK_HAS_COPY_DISPOSE (nested stack Block capture) + retain/release
    // + passing an objc_retainBlock-copied heap Block to dispatch_async.
    Callback inner = ^(int x) { return base + x * 3; };
    Callback outer = ^(int y) { return inner(y) + 5; };
    Callback retained = (Callback)objc_retainBlock((void *)outer);
    if (!retained || retained == outer) return 11;
    // Extra retain/release cycle via libobjc must work cleanly on the signed ISA.
    objc_retain((void *)retained);
    objc_release((void *)retained);
    int v1 = retained(4) - base;
    printf("block helpers retained result %d\n", v1);
    if (v1 != 17) return 12;
    // Also exercise passing a heap-copied plain Block to dispatch_async.
    __block int async_val = 0;
    dispatch_queue_t q = dispatch_queue_create("dev.mine.block.helpers", DISPATCH_QUEUE_SERIAL);
    dispatch_semaphore_t sem = dispatch_semaphore_create(0);
    dispatch_block_t work = (dispatch_block_t)objc_retainBlock((void *)^{
        async_val = retained(6) - base;
        dispatch_semaphore_signal(sem);
    });
    if (!work) return 13;
    dispatch_async(q, work);
    if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 2000000000))) return 14;
    printf("block helpers async result %d\n", async_val);
    Block_release(work);
    Block_release(retained);
    dispatch_release(sem);
    dispatch_release(q);
    return async_val != 23 ? 15 : 0;
}

#ifdef MINE_TEST_26B131_CALLOUT
// The queued wrapper is private and the public API can choose other
// implementations. Test this fixed-cache build with our own copied Block.
static int test_release_callout(void) {
    typedef void (*Callout)(dispatch_block_t);
    static const uint8_t uuid[16] = {
        0xc2,0x08,0xf2,0xeb,0x29,0xb0,0x3d,0x9e,0xba,0x56,0x45,0xfd,0x90,0xe3,0x7b,0x16
    };
    static const uint32_t body[] = {0xa9be4ff4,0xa9017bfd,0x910043fd,
                                    0xaa0003f3,0xaa0003e8,0xf8410d09};
    uintptr_t address = 0x18550ca14ULL;
    if (memcmp((const void *)0x180000058ULL, uuid, sizeof uuid) ||
        memcmp((const void *)(address + 4), body, sizeof body)) return 7;
    enum { count = 16 };
    int value = 0, signed_fields = 0;
    int *output = &value;
    dispatch_block_t copies[count];
    for (int i = 0; i < count; ++i) {
        copies[i] = Block_copy(^{ *output += 41; });
        if (!copies[i]) return 8;
        uintptr_t field;
        memcpy(&field, (const char *)copies[i] + 16, sizeof field);
        signed_fields += (field >> 48) != 0;
    }
    const uint32_t *code = (const uint32_t *)address;
    printf("dispatch release start signed slots %d plain %d dual %d\n",
           signed_fields, code[7] == 0xd63f0120, code[7] == 0xf2503d3f);
    for (int i = 0; i < count; ++i) ((Callout)address)(copies[i]);
    printf("dispatch release result %d\n", value);
    return value != 41 * count;
}
#endif

static void count_once(void *context) {
    ++*(int *)context;
}

static void add_index(void *context, size_t index) {
    *(int *)context += (int)index + 1;
}

static int dispatch_callbacks(void) {
    static dispatch_once_t once;
    int count = 0;
    dispatch_once_f(&once, &count, count_once);
    dispatch_once_f(&once, &count, count_once);
    if (count != 1) return 1;
    dispatch_queue_t serial = dispatch_queue_create("dev.mine.abi", DISPATCH_QUEUE_SERIAL);
    if (!serial) return 1;
    dispatch_sync_f(serial, &count, count_once);
    dispatch_apply_f(3, serial, &count, add_index);
    printf("dispatch callback result %d\n", count);
    // A Block's invoke field is signed with the slot address. Dispatch
    // converts that pointer to a zero-discriminator C function callback.
    int *value = &count;
    dispatch_sync(serial, ^{ *value += 7; });
    static dispatch_once_t block_once;
    dispatch_once(&block_once, ^{ *value += 9; });
    printf("dispatch Block result %d\n", count);
    dispatch_async(serial, ^{ *value += 11; });
    dispatch_async_f(serial, value, count_once);
    dispatch_sync(serial, ^{ *value += 1; });
    printf("dispatch queued result %d\n", count);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20000000), serial, ^{
        *value += 5;
        dispatch_semaphore_signal(done);
    });
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2000000000))) return 2;
    printf("dispatch delayed result %d\n", count);
    // A submitted dispatch block has its own release path in libdispatch.
    dispatch_block_t submitted = dispatch_block_create(0, ^{ *value += 13; });
    dispatch_group_t work = dispatch_group_create();
    dispatch_group_async(work, serial, submitted);
    dispatch_group_async(work, serial, ^{ *value += 2; });
    if (dispatch_group_wait(work, dispatch_time(DISPATCH_TIME_NOW, 2000000000))) return 3;
    Block_release(submitted);
    dispatch_group_notify(work, serial, ^{
        *value += 17;
        dispatch_semaphore_signal(done);
    });
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2000000000))) return 4;
    dispatch_release(work);
    printf("dispatch group result %d\n", count);
    dispatch_source_t events = dispatch_source_create(DISPATCH_SOURCE_TYPE_DATA_ADD, 0, 0, serial);
    if (!events) return 5;
    dispatch_source_set_event_handler(events, ^{
        *value += 19;
        dispatch_semaphore_signal(done);
    });
    dispatch_activate(events);
    dispatch_source_merge_data(events, 1);
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2000000000))) return 6;
    dispatch_source_cancel(events);
    dispatch_release(events);
    printf("dispatch source result %d\n", count);
    dispatch_release(done);
    dispatch_release(serial);
    return count != 93;
}

__attribute__((noinline)) static int invoke(Callback f) {
    int result = f(2);
    return result + 1;
}

int main(int argc, char **argv) {
    if (argc != 1 && (argc != 2 || (strcmp(argv[1], "copy") && strcmp(argv[1], "retain") && strcmp(argv[1], "helpers")))) return 64;
    const int copy_only = argc == 2 && (!strcmp(argv[1], "copy") || !strcmp(argv[1], "retain"));
    const int retain_path = argc == 2 && !strcmp(argv[1], "retain");
    const int helpers_only = argc == 2 && !strcmp(argv[1], "helpers");
    setvbuf(stdout, NULL, _IONBF, 0);
    int base = getpid();
    if (helpers_only) return test_helpers_and_dispatch(base);
    Callback stack = ^(int n) { return base + n; };
    printf("block stack result %d\n", invoke(stack) - base);
    if (!copy_only) {
        Class (*message)(id, SEL) = (Class (*)(id, SEL))objc_msgSend;
        Class cls = message((id)stack, sel_registerName("class"));
        printf("stack block class available %d\n", cls != NULL);
        if (!cls) return 2;
    }
    Callback copy = retain_path ? (Callback)objc_retainBlock((void *)stack) : Block_copy(stack);
    if (!copy || copy == stack) return 1;
    puts("block copy allocated");
    int value = invoke(copy) - base;
    printf("block copy result %d\n", value);
    Block_release(copy);
    if (value != 3) return 1;
    if (copy_only) return 0;
    if (dispatch_callbacks()) return 1;
#ifdef MINE_TEST_26B131_CALLOUT
    return test_release_callout();
#else
    return 0;
#endif
}
