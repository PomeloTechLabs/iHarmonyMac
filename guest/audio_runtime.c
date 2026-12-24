// SPDX-License-Identifier: GPL-3.0-or-later
// Client-side overlay for the two-level AudioToolbox import. AudioUnit
// copies the render record synchronously. The client still owns its refCon.
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <stdint.h>

extern OSStatus mine_audio_set(AudioUnit, AudioUnitPropertyID, AudioUnitScope, AudioUnitElement,
                               const void*, UInt32);
extern OSStatus mine_device_register(AudioDeviceID, uintptr_t, void *, AudioDeviceIOProcID *);
#if defined(__arm64e__)
#include <ptrauth.h>
__attribute__((used)) static const char module_id[] = "Mine.Audio.v2.register";
// CoreAudio owns the returned registration ID. Keep it opaque through
// AudioDeviceStart/Stop/DestroyIOProcID. Only the client function crosses ABIs.
OSStatus mine_device_register(AudioDeviceID device, uintptr_t raw, void *context, AudioDeviceIOProcID *out) {
    AudioDeviceIOProc callback = NULL;
    if (raw) callback = ptrauth_sign_unauthenticated((AudioDeviceIOProc)raw, ptrauth_key_function_pointer, 0);
    return AudioDeviceCreateIOProcID(device, callback, context, out);
}
OSStatus mine_audio_set(AudioUnit unit, AudioUnitPropertyID property, AudioUnitScope scope,
                        AudioUnitElement bus, const void* data, UInt32 size) {
    if (property != kAudioUnitProperty_SetRenderCallback || !data || size != sizeof(AURenderCallbackStruct))
        return AudioUnitSetProperty(unit, property, scope, bus, data, size);
    struct { uintptr_t callback; void* context; } raw;
    _Static_assert(sizeof(raw) == sizeof(AURenderCallbackStruct), "render record size");
    __builtin_memcpy(&raw, data, sizeof raw);
    AURenderCallbackStruct native = {NULL, raw.context};
    if (raw.callback)
        native.inputProc = ptrauth_sign_unauthenticated((AURenderCallback)raw.callback,
                                                       ptrauth_key_function_pointer, 0);
    return AudioUnitSetProperty(unit, property, scope, bus, &native, sizeof native);
}
#elif defined(MINE_CORE_AUDIO)
__attribute__((used)) static const char module_id[] = "Mine.Audio.v2.device";
OSStatus AudioDeviceCreateIOProcID(AudioDeviceID device, AudioDeviceIOProc callback,
                                   void *context, AudioDeviceIOProcID *out) {
    return mine_device_register(device, (uintptr_t)callback, context, out);
}
#else
__attribute__((used)) static const char module_id[] = "Mine.Audio.v2.abi";
OSStatus AudioUnitSetProperty(AudioUnit unit, AudioUnitPropertyID property, AudioUnitScope scope,
                             AudioUnitElement bus, const void* data, UInt32 size) {
    return mine_audio_set(unit, property, scope, bus, data, size);
}
#endif
