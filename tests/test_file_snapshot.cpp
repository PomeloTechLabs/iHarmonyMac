// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_snapshot.h"
#include <cassert>
#include <cstdlib>
#include <sys/mman.h>
#include <sys/wait.h>
#include <vector>

int main() {
  using idroid::cache_data::FileSnapshot;
  char dir[]="./snapshot-XXXXXX";
  assert(mkdtemp(dir));
  constexpr size_t page=4096, size=(5u<<20)+3*page;
  std::vector<uint8_t> data(size,0x76);
  memset(data.data(),0,page);
  memset(data.data()+size-page,0,page);
  uint64_t skipped=0;
  int fd;
  {
    FileSnapshot file;
    assert(!file.create(dir,0) && !file.create(dir,UINT64_MAX));
    assert(file.create(dir,size));
    // Directory removal must already be possible before writing.
    assert(!rmdir(dir));
    assert(!file.append(data.data(),size,1,skipped));
    assert(!file.append(data.data(),UINT64_MAX,1,skipped));
    assert(file.append(data.data(),0,page,skipped));
    assert(file.append(data.data()+page,page,size-page,skipped));
    fd=file.finish();
    assert(fd>=1024 && skipped==2*page && file.finish()==-1);
  }
  struct stat st{};
  assert(!fstat(fd,&st) && !st.st_nlink && !(st.st_mode&0777));
  assert((fcntl(fd,F_GETFL)&O_ACCMODE)==O_RDONLY && (fcntl(fd,F_GETFD)&FD_CLOEXEC));
  assert(pwrite(fd,data.data(),1,0)<0 && ftruncate(fd,0)<0);
  assert(mmap(nullptr,size,PROT_WRITE,MAP_SHARED,fd,0)==MAP_FAILED);
  auto map=[&] {
    auto* p=static_cast<uint8_t*>(mmap(nullptr,size,PROT_READ|PROT_WRITE,MAP_PRIVATE,fd,0));
    assert(p!=MAP_FAILED && !memcmp(p,data.data(),size));
    return p;
  };
  auto* parent=map();
  parent[17]=0x13;
  const auto child=fork();
  assert(child>=0);
  if (!child) {
    auto* image=map();
    assert(!image[17] && parent[17]==0x13);
    image[page]=parent[17]=0x42;
    _exit(0);
  }
  int status{};
  assert(waitpid(child,&status,0)==child && status==0);
  assert(parent[17]==0x13 && parent[page]==0x76);
  auto* fresh=map();
  assert(!close(fd) && fresh[page]==0x76);
  assert(!munmap(fresh,size) && !munmap(parent,size));
}
