// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_mapping.h"
#include "mac_fileport.h"
#include "mac_task_memory.h"
#include <atomic>
#include <cassert>
#include <sys/mman.h>
#include <sys/wait.h>

static void join(pid_t pid) {
  int status=0;
  assert(pid>0 && waitpid(pid,&status,0)==pid && WIFEXITED(status) && !WEXITSTATUS(status));
}

static void fileports() {
  using Pool=idroid::mac_fileport::Pool<2>;
  auto* pool=static_cast<Pool*>(mmap(nullptr,sizeof(Pool),PROT_READ|PROT_WRITE,
                                     MAP_SHARED|MAP_ANONYMOUS,-1,0));
  assert(pool!=MAP_FAILED);
  pool->init();
  assert(pool->capacity==2);
  assert(!pool->put(-1) && !pool->put(pool->endpoints[0]));
  pid_t pid=fork();
  if (pid==0) {
    int p[2];
    assert(pipe(p)==0);
    assert(pool->put(p[0]) && pool->put(p[1]));
    assert(!pool->put(p[0]) && errno==ENFILE);
    _exit(0);
  }
  join(pid);
  const auto a=pool->tokens[0], b=pool->tokens[1];
  int input=pool->get(a), other=pool->get(a), output=pool->get(b);
  assert(input>=0 && other>=0 && input!=other && output>=0);
  assert(write(output,"XY",2)==2);
  close(output);
  pool->drop(b);
  char c=0;
  assert(read(input,&c,1)==1 && c=='X');
  assert(read(other,&c,1)==1 && c=='Y');
  assert(read(input,&c,1)==0);
  pool->drop(a);
  assert(pool->get(a)<0);
  for (int i=0;i<512;++i) {
    auto next=pool->put(input);
    assert(next && next!=a);
    pool->drop(a);
    int fd=pool->get(next);
    assert(fd>=0 && pool->get(a)<0);
    close(fd);
    pool->drop(next);
  }
  close(input);
  close(other);
  for (int fd:pool->endpoints) close(fd);
  munmap(pool,sizeof(Pool));
}

static void mapping(int flags) {
  using namespace idroid::mac_mapping;
  const char* path="test-preview-vma.bin";
  int fd=open(path,O_CREAT|O_EXCL|O_RDWR|O_CLOEXEC,0600);
  const size_t page=sysconf(_SC_PAGESIZE);
  assert(fd>=0 && ftruncate(fd,2*page)==0 && pin(fd));
  auto* data=static_cast<char*>(mmap(nullptr,2*page,PROT_READ|PROT_WRITE,flags,fd,0));
  assert(data!=MAP_FAILED);
  close(fd);
  data[0]=1;
  assert(!munmap(data,page));
  assert(claim(path)<0 && errno==EWOULDBLOCK);
  int done[2];
  assert(pipe(done)==0);
  pid_t pid=fork();
  if (!pid) {
    close(done[1]);
    char c;
    assert(read(done[0],&c,1)==0);
    _exit(0);
  }
  close(done[0]);
  assert(!munmap(data+page,page));
  assert(claim(path)<0 && errno==EWOULDBLOCK);
  close(done[1]);
  join(pid);
  fd=claim(path);
  assert(fd>=0 && !unlink(path));
  close(fd);
}

static void samples() {
  using namespace idroid::task_memory;
  ServiceBudget<1> budget{};
  struct Process {
    bool used=true, exited=false, content_worker=false, gui_client=false;
    LaunchReserve launch_reserve{};
    int pid=1, host_pid=20;
    std::atomic<uint32_t> execs{1};
    uint64_t start_ticks=55;
  } p;
  Sample current{.rss=65536,.anon=32768,.tables=4096};
  auto key=budget.key(p);
  assert(budget.record(0,p,key,10,current));
  assert(!budget.record(0,p,key,9,current) && !budget.record(0,p,key,10,current));
  assert(budget.data[0].revisit && budget.total(&p,11).measured==1);
  p.launch_reserve=LaunchReserve::agent(10,96,true);
  const auto usage=budget.total(&p,11);
  assert(usage.pending_kib && usage.kib+usage.pending_kib==(96u<<10));
  assert(!budget.total(&p,10+budget.lifetime).measured);
  ++p.execs;
  assert(!budget.record(0,p,key,12,current) && !budget.total(&p,12).measured);
  key=budget.key(p);
  ++p.start_ticks;
  assert(!budget.record(0,p,key,13,current));
  p.exited=true;
  assert(!budget.record(0,p,budget.key(p),14,current));
}

int main() {
  fileports();
  mapping(MAP_PRIVATE);
  mapping(MAP_SHARED);
  samples();
}
