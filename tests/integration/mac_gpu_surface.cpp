// SPDX-License-Identifier: GPL-3.0-or-later
// Build with gpu/build-ohos.sh's generated include directory.
#include <cassert>
#include <cstdio>
#include <sys/mman.h>
#include "../../gpu/host/surface_pages.hpp"

int main() {
  using namespace hsm::surface_pages;
  constexpr uint64_t page=16384, end=page*4;
  const int fd=memfd_create("surface-ram",MFD_CLOEXEC);
  assert(fd>=0 && !ftruncate(fd,end));
  assert(hole(fd,end,page,page));
  assert(!hole(fd,end,page,0) && !hole(fd,end,end,1) && !hole(fd,end,UINT64_MAX,2));
  assert(!hole(-1,end,page,page));
  assert(pwrite(fd,"X",1,page*2)==1 && hole(fd,end,page,page));
  assert(!hole(fd,end,page,page*2));
  auto* pixels=static_cast<unsigned char*>(mmap(nullptr,end,PROT_WRITE|PROT_READ,MAP_SHARED,fd,0));
  assert(pixels!=MAP_FAILED);
  pixels[page+1]=8;
  assert(!hole(fd,end,page,page));
  assert(!fallocate(fd,FALLOC_FL_PUNCH_HOLE|FALLOC_FL_KEEP_SIZE,page,page));
  assert(hole(fd,end,page,page));
  assert(!munmap(pixels,end) && !close(fd));

  const Block block{33,0x8000,0x6000,0xd000,page};
  unsigned char layout[sizeof(RgfxSurfacePagesLayout)]{23};
  auto check=[&](const std::vector<uint8_t>& wire,int runs,unsigned flags,bool shape) {
    assert(wire.size()==RGFX_SURFACE_PAGES_LAYOUT_OFFSET+(shape ? sizeof layout : 0));
    RgfxSurfacePages pages{};
    RgfxSurfacePagesCache cache{};
    memcpy(&pages,wire.data(),sizeof pages);
    memcpy(&cache,wire.data()+RGFX_SURFACE_PAGES_CACHE_OFFSET,sizeof cache);
    assert(pages.header.type==RGFX_CMD_SURFACE_PAGES && pages.context==block.context);
    assert(pages.block_offset==block.offset && pages.block_size==block.size);
    assert(pages.runs_offset==block.runs && pages.length==page && pages.run_count==unsigned(runs));
    assert(cache.flags==(RGFX_SURFACE_PAGES_CACHED|flags));
    if (shape) assert(!memcmp(layout,wire.data()+RGFX_SURFACE_PAGES_LAYOUT_OFFSET,sizeof layout));
  };
  check(block.packet(Mode::Attach,layout),1,RGFX_SURFACE_PAGES_ATTACH,false);
  check(block.packet(Mode::Normal),1,0,false);
  for (auto outcome:{Result{0,RGFX_STATUS_OK},Result{0,RGFX_STATUS_REFUSED},
                     Result{0,RGFX_STATUS_INVALID_ARGUMENT},Result{-1,RGFX_STATUS_REFUSED}}) {
    for (bool eligible:{false,true}) {
      int count=0;
      auto result=register_block(block,layout,eligible,[&](const std::vector<uint8_t>& bytes) {
        bool first=++count==1 && eligible;
        check(bytes,!first,first ? RGFX_SURFACE_PAGES_DEFERRED : 0,true);
        return first ? outcome : Result{0,RGFX_STATUS_OK};
      });
      const bool retry=eligible && !outcome.transport && outcome.status==RGFX_STATUS_REFUSED;
      assert(count==1+retry);
      assert(result.deferred==(eligible && !outcome.transport && outcome.status==RGFX_STATUS_OK));
      if (!eligible || retry) assert(!result.transport && result.status==RGFX_STATUS_OK);
      else assert(result.transport==outcome.transport && result.status==outcome.status);
    }
  }
  for (unsigned mask=0;mask<16;++mask)
    assert(needs_attach(mask&1,mask&2,mask&4,mask&8)==((mask&1) && mask!=3));
  puts("PASS GPU sparse memfd, dirty ranges, 8 registration outcomes, 16 attach states and wire layout");
}
