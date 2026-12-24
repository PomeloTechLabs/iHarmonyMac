// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_inherited_text.h"
#include <cassert>
#include <sys/wait.h>

using namespace idroid::inherited_text;
static void check_child(pid_t child) {
  int status{};
  assert(child>0 && waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
}

int main() {
  constexpr auto app="/Applications/Demo.app/Contents/MacOS/Demo";
  constexpr auto helper="/System/Volumes/Data/Applications/Demo.app/Contents/Frameworks/H.app/Contents/MacOS/H";
  assert(related(app,helper) && related(helper,app));
  assert(!related(app,"/Applications/Demo.app2.app/Contents/MacOS/Demo"));
  assert(!related(app,"/Applications/Demo.app/Contents/../Demo"));
  assert(!related(app,"/Users/user/Applications/Demo.app/Contents/MacOS/Demo"));
  assert(!related("/bin/sh","/bin/sh"));
  constexpr size_t length=minimum, offset=16384;
  int fd=memfd_create("mock",MFD_CLOEXEC);
  assert(fd>=0 && !ftruncate(fd,offset+length));
  unsigned char byte=9;
  assert(pwrite(fd,&byte,1,offset+length-1)==1);
  Key key{};
  assert(!identify(fd,offset+1,length,key) && !identify(fd,offset,length+16384,key));
  assert(identify(fd,offset,length,key));
  auto* original=static_cast<unsigned char*>(mmap(nullptr,length,PROT_READ|PROT_WRITE,
                                                 MAP_ANONYMOUS|MAP_PRIVATE,-1,0));
  assert(original!=MAP_FAILED && !private_rx(uintptr_t(original),length));
  original[0]=1; // parent-only ABI edit
  original[length-1]=9;
  assert(!mprotect(original,length,PROT_READ|PROT_EXEC));
  assert(private_rx(uintptr_t(original),length));
  auto* dest=mmap(nullptr,length,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(dest!=MAP_FAILED);
  idroid::reuse::enabled=true;
  Inventory test;
  test.remember(original,key);
  test.remember(original,key);
  assert(test.count==1);
  assert(!test.consume_forked());
  auto descendant=fork();
  if (!descendant) {
    test.after_fork();
    auto nested=fork();
    if (!nested) {
      test.after_fork();
      assert(test.consume_forked() && !test.consume_forked());
      _exit(0);
    }
    check_child(nested);
    assert(test.consume_forked() && !test.consume_forked());
    test.after_fork();
    test.reset_exec();
    assert(!test.consume_forked() && !test.count);
    _exit(0);
  }
  check_child(descendant);
  assert(!test.consume_forked() && test.count==1);
  auto report=[](size_t n){assert(n==length);};
  for (unsigned trial=0;trial<7;++trial) {
    const auto child=fork();
    if (child) { check_child(child); continue; }
    if (trial==1) assert(!mprotect(original+16384,16384,PROT_READ));
    if (trial==2) assert(!test.busy.test_and_set());
    test.after_fork();
    const bool inherited=test.consume_forked();
    assert(inherited==(trial!=2) && !test.consume_forked());
    const auto parked=test.prepare(inherited && trial!=0,100,report);
    if (trial<3) { assert(!parked && !test.waiting); _exit(0); }
    assert(parked==length && !test.count && test.waiting==1);
    size_t same{};
    Key other=key;
    ++other.ino;
    assert(test.take(dest,fd,other,101,same)==MAP_FAILED && test.waiting==1);
    if (trial==3) {
      test.expire(100+lifetime);
      assert(!test.waiting && !test.deadline);
    } else if (trial==4) {
      assert(test.take(dest,fd,key,100+lifetime,same)==MAP_FAILED && !test.waiting);
    } else if (trial==5) {
      assert(test.take(dest,-1,key,101,same)==MAP_FAILED && !test.waiting);
    } else {
      assert(test.take(dest,fd,key,101,same)==dest && !test.waiting && !test.deadline);
      auto* p=static_cast<unsigned char*>(dest);
      assert(same==length-sysconf(_SC_PAGESIZE) && p[0]==0 && p[length-1]==9);
      assert(test.take(dest,fd,key,102,same)==MAP_FAILED);
      p[length-1]=7;
      assert(!mprotect(p,length,PROT_READ|PROT_EXEC));
      assert(private_rx(uintptr_t(p),length));
      auto nested=fork();
      if (!nested) _exit(p[length-1]==7 ? 0 : 1);
      check_child(nested);
    }
    _exit(0);
  }
  auto multi=fork();
  if (!multi) {
    for (unsigned i=1;i<12;++i) {
      Key other=key;
      other.bytes=(i+1)*minimum;
      other.ino+=i;
      void* p=mmap(nullptr,other.bytes,PROT_READ|PROT_EXEC,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
      assert(p!=MAP_FAILED);
      test.remember(p,other);
    }
    assert(test.count==test.capacity && test.current[0].key.bytes==12*minimum);
    size_t total=0;
    test.after_fork();
    auto n=test.prepare(true,100,[&](size_t bytes){ total+=bytes; });
    assert(n==total && total<=maximum && total>maximum-12*minimum);
    assert(test.waiting>1 && test.waiting<test.capacity);
    test.reset_exec();
    assert(!test.waiting && !test.count && !test.deadline);
    _exit(0);
  }
  check_child(multi);
  assert(original[0]==1 && original[length-1]==9);
  assert(!munmap(original,length) && !munmap(dest,length) && !close(fd));
  puts("Inherited text isolation, file refresh, invalidation and expiry passed");
}
