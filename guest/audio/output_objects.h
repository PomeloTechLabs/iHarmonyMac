// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <string.h>

// kAudioObjectPropertyOwnedObjects takes a union of classes, including
// subclasses. Return each direct child once in the unqualified order.
static inline int output_owned(AudioObjectID owner, bool output_side, size_t size,
                               const void* qualifier, AudioObjectID children[3]) {
  if (size && (!qualifier || size % sizeof(AudioClassID))) return -1;
  enum { Device = 1, Stream = 2, Volume = 4, Mute = 8, All = Device | Stream | Volume | Mute };
  unsigned matches = size ? 0 : All;
  for (size_t pos = 0; pos < size && matches != All; pos += sizeof(AudioClassID)) {
    AudioClassID type;
    memcpy(&type, (const unsigned char*)qualifier + pos, sizeof type);
    switch (type) {
      case kAudioObjectClassIDWildcard:
      case kAudioObjectClassID: matches = All; break;
      case kAudioDeviceClassID: matches |= Device; break;
      case kAudioStreamClassID: matches |= Stream; break;
      case kAudioControlClassID: matches |= Volume | Mute; break;
      case kAudioLevelControlClassID:
      case kAudioVolumeControlClassID: matches |= Volume; break;
      case kAudioBooleanControlClassID:
      case kAudioMuteControlClassID: matches |= Mute; break;
    }
  }
  int n = 0;
  if (owner == kObjPlugIn && (matches & Device)) children[n++] = kObjDevice;
  if (owner == kObjDevice && output_side) {
    if (matches & Stream) children[n++] = kObjStream;
    if (matches & Volume) children[n++] = kObjVolume;
    if (matches & Mute) children[n++] = kObjMute;
  }
  return n;
}
