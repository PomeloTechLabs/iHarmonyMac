// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>
#include <sys/mman.h>

namespace idroid::mig {
// A mach_vm_read reply carries a pointer until kernel_send has copied
// the payload. Borrow unused reply space for a small read and return
// larger mappings to the host immediately after that one send.
class ReadBuffer {
 public:
  ReadBuffer() = default;
  ReadBuffer(const ReadBuffer&) = delete;
  ReadBuffer& operator=(const ReadBuffer&) = delete;
  ~ReadBuffer() {
    if (length_) munmap(mapping_, length_);
  }
  uint8_t* stage(uint32_t size, uint8_t* reply, uint32_t cap) {
    // Header, count, OOL descriptor, NDR, dataCnt and minimal trailer.
    constexpr uint32_t reserved = 24 + 4 + 16 + 8 + 4 + 8;
    if (cap >= reserved && size <= cap - reserved) return reply + reserved;
    if (length_) return nullptr;
    mapping_ = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping_ == MAP_FAILED) return nullptr;
    length_ = size;
    return static_cast<uint8_t*>(mapping_);
  }
 private:
  void* mapping_ = nullptr;
  uint32_t length_ = 0;
};
}  // namespace idroid::mig
