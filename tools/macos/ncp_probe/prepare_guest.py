#!/usr/bin/env python3
"""One-shot page-out measurement on an otherwise unmodified desktop build."""
from pathlib import Path
import sys


def insert(text, token, replacement):
    if text.count(token) != 1:
        raise ValueError("unexpected source layout: " + token)
    return text.replace(token, replacement)


def prepare(path):
    src = Path(path).resolve(strict=True)
    here = Path(__file__).resolve().parent
    if (src.name != "src" or src.parent.parent != here.parents[2] / "build"
            or not (src.parent / "source.tar").is_file() or (src / ".git").exists()
            or (src / "harmony/entry/src/main/cpp/ncp_probe.h").exists()):
        raise ValueError("expected a fresh standalone build/<run>/src archive")
    ranges = src / "kernel/mac_reuse.h"
    proc = src / "kernel/proc.cpp"
    r = ranges.read_text(encoding="utf-8")
    p = proc.read_text(encoding="utf-8")
    r = insert(r, "  void clear() { count=0; }", """  void clear() { count=0; }
  // Only report tracked private RW pages in the macOS malloc pointer arena.
  unsigned lab_candidates(uint64_t* addresses, unsigned cap) const {
    unsigned n=0;
    for (unsigned i=0; i<count && n<cap; ++i) {
      const auto& s=spans[i];
      if (!s.writable || s.lo<0x7180000000ull || s.end>0x8000000000ull) continue;
      for (uint64_t lo=s.lo; lo+65536<=s.end && n<cap; lo+=65536) addresses[n++]=lo;
    }
    return n;
  }""")
    p = insert(p, '#include "mac_task_memory.h"', '''#include "mac_task_memory.h"
#include "mac_reuse.h"
#include <hilog/log.h>''')
    decl = 'void publish_service_memory() {'
    p = insert(p, decl, (here / "guest_probe.inc").read_text(encoding="utf-8") + "\n" + decl)
    begin = p.index(decl)
    end = p.index('  probe=probe && sample.swap', begin)
    block = p[begin:end]
    block = insert(block, '  DesktopBudget::Key key{};', '''  int lab_role=0;
  DesktopBudget::Key key{};''')
    block = insert(block, '    key=DesktopBudget::key(p);', '''    key=DesktopBudget::key(p);
    if (p.ppid==1 && !p.gui_client && !p.content_worker && !p.tty_inode && !p.suspend_count) {
      const char* names[] = {"SetStoreUpdateService","iconservicesagent","usernoted","accountsd",
                             "appleaccountd","fontworker","colorsyncd","distnoted"};
      const char* base=strrchr(p.path,'/');
      if (base && (!strncmp(p.path,"/System/Library/",16) || !strncmp(p.path,"/usr/",5)))
        for (int j=0; j<8; ++j) if (!strcmp(base+1,names[j])) lab_role=j+1;
    }''')
    p = p[:begin] + block + '  if (lab_role) lab_guest(lab_role,host,now,sample);\n' + p[end:]
    ranges.write_text(r, encoding="utf-8", newline="\n")
    proc.write_text(p, encoding="utf-8", newline="\n")


if __name__ == "__main__":
    prepare(sys.argv[1])
