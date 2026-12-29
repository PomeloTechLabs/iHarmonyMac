// SPDX-License-Identifier: GPL-3.0-or-later
// Cached surface registration and later attachment, adapted from
// tiann/iDroid adfd4294 for HSM's pinned state pages and control ring.
#pragma once
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <unistd.h>
#include <vector>
#include "reims_graphics_wire.h"

namespace hsm::surface_pages {
inline bool hole(int fd, uint64_t capacity, uint64_t start, uint64_t length) {
  if (fd < 0 || !length || start > capacity || length > capacity - start ||
      capacity > uint64_t(std::numeric_limits<off_t>::max())) return false;
#if defined(SEEK_DATA)
  constexpr int seek_data = SEEK_DATA;
#else
  // OHOS SDK 26 declares SEEK_DATA only in linux/fs.h, not unistd.h.
  constexpr int seek_data = 3;
#endif
  const auto data = lseek(fd, static_cast<off_t>(start), seek_data);
  // The RAM memfd has a fixed size. Unsupported filesystems and every
  // other error fall back to the normal one-run registration.
  return data < 0 ? errno == ENXIO : uint64_t(data) >= start + length;
}

enum class Mode { Normal, Deferred, Attach };
struct Block {
  uint32_t context;
  uint64_t offset, size, runs, length;
  std::vector<uint8_t> packet(Mode mode, const uint8_t* layout = nullptr) const {
    struct {
      RgfxSurfacePages pages;
      RgfxSurfacePagesCache cache;
      RgfxSurfacePagesLayout layout;
    } msg{};
    static_assert(offsetof(decltype(msg), cache) == RGFX_SURFACE_PAGES_CACHE_OFFSET);
    static_assert(offsetof(decltype(msg), layout) == RGFX_SURFACE_PAGES_LAYOUT_OFFSET);
    msg.pages.header.type = RGFX_CMD_SURFACE_PAGES;
    msg.pages.context = context;
    msg.pages.run_count = mode == Mode::Deferred ? 0 : 1;
    msg.pages.block_offset = offset;
    msg.pages.block_size = size;
    msg.pages.runs_offset = runs;
    msg.pages.length = length;
    msg.cache.flags = RGFX_SURFACE_PAGES_CACHED;
    if (mode == Mode::Deferred) msg.cache.flags |= RGFX_SURFACE_PAGES_DEFERRED;
    if (mode == Mode::Attach) msg.cache.flags |= RGFX_SURFACE_PAGES_ATTACH;
    const bool with_layout = layout && mode != Mode::Attach;
    if (with_layout) memcpy(&msg.layout, layout, sizeof msg.layout);
    std::vector<uint8_t> bytes(with_layout ? sizeof msg : size_t{RGFX_SURFACE_PAGES_LAYOUT_OFFSET});
    memcpy(bytes.data(), &msg, bytes.size());
    return bytes;
  }
};

struct Result { int32_t transport; uint32_t status; bool deferred = false; };
template<class Send>
Result register_block(const Block& block, const uint8_t* layout, bool eligible, Send send) {
  if (eligible) {
    auto result = send(block.packet(Mode::Deferred, layout));
    // A lost reply may already have installed the block. Retry only a
    // definite refusal, never a timeout or malformed response.
    if (result.transport || result.status != RGFX_STATUS_REFUSED) {
      result.deferred = !result.transport && result.status == RGFX_STATUS_OK;
      return result;
    }
  }
  return send(block.packet(Mode::Normal, layout));
}

inline bool needs_attach(bool deferred, bool read_only, bool dirty, bool pending) {
  return deferred && (!read_only || dirty || pending);
}
} // namespace hsm::surface_pages
