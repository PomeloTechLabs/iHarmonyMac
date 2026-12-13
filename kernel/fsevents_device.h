// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

#include "trap.h"

namespace idroid::fsevents {
int open_device();
bool ioctl(int fd, uint32_t command, uint64_t argument, trap::Sys* result);
}
