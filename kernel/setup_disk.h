// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <string>
#include <sys/stat.h>

namespace idroid::setup_disk {
constexpr uint64_t capacity = 512ull << 20;
constexpr uint32_t device = (1u << 24) | 9;
constexpr const char* name = "disk9";
// IORegistryEntry IDs start above the range reserved by XNU. Keep the
// process-local node index separate from this cross-process identifier.
constexpr uint64_t registry_id(uint32_t index) {
  return (1ull << 32) + 256 + index;
}
void init();
bool enabled();
bool active();
bool online();
bool reserved(int fd);
bool is_image(const struct stat& st);
int open_image(int flags);
int attach(const std::string& request, uint32_t& created, bool wait_for_driver = false);
int start_driver(const std::string& request);
int eject();
uint32_t block_size();
std::string instance();
}
