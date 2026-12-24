// SPDX-License-Identifier: GPL-3.0-or-later
// Part of the native registrar, compiled without ARC. Only the guest
// Metal plugin knows about this optional class. Do not load Metal here.
#import <objc/NSObject.h>
#include <Block.h>
#include "native_capture_owner.h"

extern "C" void *mine_save_metal_handler(const void *);
extern "C" void mine_invoke_metal_handler(void *, id);
extern "C" void mine_notify_free(void *);

@interface MineMetalHandlersV1 : NSObject
+ (void *)mineCopyCommandHandler:(const void *)block;
@end

@implementation MineMetalHandlersV1
+ (void *)mineCopyCommandHandler:(const void *)block {
    void *saved = mine_save_metal_handler(block);
    if (!saved) return nullptr;
    mine::NativeCaptureOwner<mine_notify_free> owner(saved);
    // A +1 SDK Block. The last copy releases the capture in its original
    // ABI even if the command buffer is discarded without being committed.
    auto handler = ^(id buffer) { mine_invoke_metal_handler(owner.get(), buffer); };
    void *copy = _Block_copy(handler);
    if (!copy) abort();
    return copy;
}
@end
