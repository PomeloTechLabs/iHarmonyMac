// SPDX-License-Identifier: GPL-3.0-or-later
// The two-level namespace resolves a client's create call in a module
// built for its own ABI. Both entry points preserve the native decoder settings.
// All other imports are re-exported from the public SDK framework.
#include <VideoToolbox/VideoToolbox.h>
#include <stdint.h>

#if (defined(MINE_VIDEO_REGISTER) + defined(MINE_VIDEO_NATIVE)) != defined(__arm64e__)
#error Incorrect VideoToolbox module architecture
#endif

// Pass only data across ABIs. No caller-owned record is
// retained, and no wrapper object needs to outlive the session.
extern OSStatus mine_video_create(CFAllocatorRef, CMVideoFormatDescriptionRef,
    CFDictionaryRef, CFDictionaryRef, int, uintptr_t, void *, VTDecompressionSessionRef *);

#if defined(__arm64e__)
extern OSStatus mine_video_native_create(CFAllocatorRef, CMVideoFormatDescriptionRef,
    CFDictionaryRef, CFDictionaryRef, const VTDecompressionOutputCallbackRecord *,
    VTDecompressionSessionRef *);
#endif

#if defined(MINE_VIDEO_NATIVE)
__attribute__((used)) static const char module_id[] = "Mine.Video.v5.native";
OSStatus VTDecompressionSessionCreate(CFAllocatorRef allocator, CMVideoFormatDescriptionRef format,
    CFDictionaryRef spec, CFDictionaryRef attrs, const VTDecompressionOutputCallbackRecord *record,
    VTDecompressionSessionRef *session) {
    // Preserve native callback authentication, identity and null semantics.
    return mine_video_native_create(allocator, format, spec, attrs, record, session);
}
#elif !defined(MINE_VIDEO_REGISTER)
__attribute__((used)) static const char module_id[] = "Mine.Video.v5.abi";
OSStatus VTDecompressionSessionCreate(CFAllocatorRef allocator, CMVideoFormatDescriptionRef format,
    CFDictionaryRef spec, CFDictionaryRef attrs, const VTDecompressionOutputCallbackRecord *record,
    VTDecompressionSessionRef *session) {
    return mine_video_create(allocator, format, spec, attrs, record != NULL,
        record ? (uintptr_t)record->decompressionOutputCallback : 0,
        record ? record->decompressionOutputRefCon : NULL, session);
}
#else
#include "native_c_callback.h"
__attribute__((used)) static const char module_id[] = "Mine.Video.v5.register";

OSStatus mine_video_create(CFAllocatorRef allocator, CMVideoFormatDescriptionRef format,
    CFDictionaryRef spec, CFDictionaryRef attrs, int supplied, uintptr_t fn,
    void *context, VTDecompressionSessionRef *session) {
    VTDecompressionOutputCallbackRecord native = {NULL, context};
    MINE_REGISTER_C_CALLBACK(native.decompressionOutputCallback,fn,return kVTParameterErr);
    return mine_video_native_create(allocator, format, spec, attrs, supplied ? &native : NULL, session);
}

OSStatus mine_video_native_create(CFAllocatorRef allocator, CMVideoFormatDescriptionRef format,
    CFDictionaryRef spec, CFDictionaryRef attrs, const VTDecompressionOutputCallbackRecord *record,
    VTDecompressionSessionRef *session) {
    // Keep VideoToolbox's native thread choice and all client properties.
    return VTDecompressionSessionCreate(allocator, format, spec, attrs, record, session);
}
#endif
