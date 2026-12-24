// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_speaker.h"

// Loaded by the UI process only. The reader takes ownership of the
// session socket, and releases the renderer before returning.
extern "C" __attribute__((visibility("default"))) void MineRunSpeaker(int fd) {
  idroid::mac_audio::speaker(fd);
}
