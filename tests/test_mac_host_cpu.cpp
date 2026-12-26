// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_host_cpu.h"
#include <cassert>
#include <climits>

using namespace idroid::host_cpu;

int main() {
  std::vector<uint32_t> words;
  unsigned reads = 0;
  auto unavailable = [&](uint32_t*, unsigned) { ++reads; return false; };
  assert(!fill(words, -1, kLoad, unavailable));
  assert(!fill(words, 0, kBasic, unavailable));
  assert(!fill(words, INT_MAX, kBasic, unavailable));
  assert(!fill(words, 8, 0x10000001, unavailable));
  assert(!fill(words, 8, 0, unavailable));
  assert(fill(words, 5, kBasic, unavailable));
  assert(words.size() == 25 && !reads);
  for (unsigned i=0; i<5; ++i) {
    assert(words[i*5] == 0x0100000c && words[i*5+1] == 2);
    assert(words[i*5+2] == 1 && words[i*5+3] == i && words[i*5+4] == (i == 0));
  }
  assert(fill(words, 3, kLoad, unavailable));
  assert(words == std::vector<uint32_t>(12,0) && reads == 1);
  // A machine-wide line can start with a low user count. It is not a CPU index.
  for (auto line : {"cpu 1 10 20 30 40 50 60 70\n", "cpu-1 1 2 3 4 5 6 7",
                    "cpu3 1 2 3 4 5 6 7", "cpu1 1 2 3 4 5 6", "cpu1 1 2 -3 4 5 6 7",
                    "cpu1 1 2 3 4 5 6 7x", "cpu1 1 2 3 4 5 6 18446744073709551616"}) {
    assert(!load_line(line, words.data(), 3, 100));
  }
  assert(!load_line("cpu0 1 2 3 4 5 6 7", words.data(), 3, -1));
  assert(words == std::vector<uint32_t>(12,0));
  assert(load_line("cpu2 20 2 6 60 14 10 12 0 0 0\n", words.data(), 3, 200));
  assert(load_line("cpu0\t20  4  2 1 4 7 8\n", words.data(), 3, 100));
  assert((words == std::vector<uint32_t>{20,17,5,4, 0,0,0,0, 10,14,37,1}));
  int32_t out[5]={0,0,0,0,42};
  total(words,out);
  assert(out[0]==30 && out[1]==31 && out[2]==42 && out[3]==5 && out[4]==42);
  assert(!idle_row(words.data()+4, 5000, 5001));
  assert(words[4]==0 && words[6]==0);
  assert(idle_row(words.data()+4, 2000000, 1600000));
  assert(words[4]==40 && words[5]==0 && words[6]==160 && words[7]==0);
  // Darwin exports low natural_t words, so per-row and aggregate wrap are defined.
  assert(load_line("cpu0 4294967298 0 4294967294 0 0 1 2", words.data(), 3, 100));
  assert(words[0]==2 && words[1]==1);
  words[4]=UINT32_MAX;
  total(words,out);
  assert(out[0]==11);
  assert(fill(words, 3, kLoad, unavailable));
  assert(words == std::vector<uint32_t>(12,0) && reads == 2);
  return 0;
}
