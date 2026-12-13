// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "proc.h"
#include "trap.h"

namespace idroid::audit_device {
enum Event : uint16_t { Start = 44901, Update = 44902, End = 44903 };
void init();
void publish(Event type, const proc::AuditInfo& session, int32_t pid, const proc::Cred& cred);
int open_device(int flags);
bool ioctl(int fd, uint32_t command, uint64_t argument, trap::Sys* result);
}
