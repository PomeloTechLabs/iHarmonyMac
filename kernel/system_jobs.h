// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace idroid::system_jobs {

void initialize(const char* scratch);
int open_file(const char* host_path, int flags, int mode);
const char* guest_path(int fd);
bool is_backing_fd(int fd);

}  // namespace idroid::system_jobs
