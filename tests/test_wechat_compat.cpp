// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "codesign_der.h"
#include "stack_layout.h"

namespace {

void test_xnu_ascending_stack_layout() {
  alignas(16) std::vector<uint8_t> buf(65536, 0xCC);
  const uint64_t lo = reinterpret_cast<uint64_t>(buf.data());
  const uint64_t hi = (lo + buf.size()) & ~15ull;

  const char* argv[] = {"/Applications/WeChat.app/Contents/MacOS/WeChat", "--test"};
  const char* envp[] = {"HOME=/Users/vintage", "PATH=/usr/bin:/bin", "LANG=zh_CN.UTF-8"};
  const char* apple[] = {"ptr_munge=0x1234", "stack_guard=0x567800"};
  const char* exec_apple = "executable_path=/Applications/WeChat.app/Contents/MacOS/WeChat";

  const uint64_t sp = idroid::loader::layout_stack_args(
      lo, hi, 0x100004000ull, exec_apple, 2, argv, 3, envp, 2, apple);
  assert(sp >= lo && sp < hi && (sp & 15ull) == 0);

  // Verify pointer table layout: mh, argc, argv[], 0, envp[], 0, exec_apple, apple[], 0.
  const auto* p = reinterpret_cast<const uint64_t*>(sp);
  assert(p[0] == 0x100004000ull);
  assert(p[1] == 2);
  const uint64_t argv0 = p[2], argv1 = p[3];
  assert(p[4] == 0);
  const uint64_t env0 = p[5], env1 = p[6], env2 = p[7];
  assert(p[8] == 0);
  const uint64_t app0 = p[9], app1 = p[10], app2 = p[11];
  assert(p[12] == 0);

  // Verify string contents and strictly ascending order:
  // executable_path < argv[0] < argv[1] < envp[0] < envp[1] < envp[2] < apple[1] < apple[2] < hi - 16.
  assert(strcmp(reinterpret_cast<const char*>(app0), exec_apple) == 0);
  assert(strcmp(reinterpret_cast<const char*>(argv0), argv[0]) == 0);
  assert(strcmp(reinterpret_cast<const char*>(argv1), argv[1]) == 0);
  assert(strcmp(reinterpret_cast<const char*>(env0), envp[0]) == 0);
  assert(strcmp(reinterpret_cast<const char*>(env1), envp[1]) == 0);
  assert(strcmp(reinterpret_cast<const char*>(env2), envp[2]) == 0);
  assert(strcmp(reinterpret_cast<const char*>(app1), apple[0]) == 0);
  assert(strcmp(reinterpret_cast<const char*>(app2), apple[1]) == 0);
  assert(app0 < argv0 && argv0 < argv1 && argv1 < env0 && env0 < env1 && env1 < env2 &&
         env2 < app1 && app1 < app2 && app2 < hi - idroid::loader::kStackTopZeroPad);

  // Verify 16 trailing zero bytes below hi so forward 8B/16B scans from environ[0] stop safely.
  const auto* tail = reinterpret_cast<const uint8_t*>(hi - idroid::loader::kStackTopZeroPad);
  for (size_t i = 0; i < idroid::loader::kStackTopZeroPad; ++i) assert(tail[i] == 0);

  // Verify overflow rejection when stack is too small.
  assert(idroid::loader::layout_stack_args(hi - 64, hi, 0x100004000ull, exec_apple, 2, argv, 3,
                                           envp, 2, apple) == 0);
}

void test_xml_to_der_entitlements() {
  const std::string xml =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
      "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
      "<plist version=\"1.0\">\n"
      "<dict>\n"
      "  <key>keychain-access-groups</key>\n"
      "  <array>\n"
      "    <string>5A4RE8SF68.com.tencent.xinWeChat</string>\n"
      "  </array>\n"
      "  <key>com.apple.security.app-sandbox</key>\n"
      "  <true/>\n"
      "  <key>com.apple.security.network.client</key>\n"
      "  <false/>\n"
      "  <key>com.example.count</key>\n"
      "  <integer>42</integer>\n"
      "  <key>com.example.escaped</key>\n"
      "  <string>a&amp;b&lt;c&gt;</string>\n"
      "</dict>\n"
      "</plist>\n";

  const auto blob = idroid::trap::codesign_der::transmute_xml_to_der(
      reinterpret_cast<const uint8_t*>(xml.data()), xml.size());
  assert(blob.size() > 16);
  // 8-byte header: 0xfade7172 + big-endian total length.
  assert(blob[0] == 0xfa && blob[1] == 0xde && blob[2] == 0x71 && blob[3] == 0x72);
  const uint32_t total = (uint32_t{blob[4]} << 24) | (uint32_t{blob[5]} << 16) |
                         (uint32_t{blob[6]} << 8) | blob[7];
  assert(total == blob.size());
  // Outer tag 0x70 (CoreEntitlements APPLICATION 16), followed by version INTEGER 1 (02 01 01)
  // and root dict tag 0xB0.
  assert(blob[8] == 0x70);
  size_t off = 10;
  if (blob[9] & 0x80) off += (blob[9] & 0x7f);
  assert(off + 4 <= blob.size());
  assert(blob[off] == 0x02 && blob[off + 1] == 0x01 && blob[off + 2] == 0x01);
  assert(blob[off + 3] == 0xb0);

  // Verify sorted key order ("com.apple.security.app-sandbox" appears before "keychain-access-groups")
  // and decoded XML entities ("a&b<c>").
  const std::string raw(reinterpret_cast<const char*>(blob.data()), blob.size());
  const size_t pos_sb = raw.find("com.apple.security.app-sandbox");
  const size_t pos_kc = raw.find("keychain-access-groups");
  const size_t pos_esc = raw.find("a&b<c>");
  assert(pos_sb != std::string::npos && pos_kc != std::string::npos && pos_sb < pos_kc);
  assert(pos_esc != std::string::npos);

  // Invalid / truncated XML must return empty vector.
  const std::string bad = "<plist><dict><key>unclosed</dict></plist>";
  assert(idroid::trap::codesign_der::transmute_xml_to_der(
             reinterpret_cast<const uint8_t*>(bad.data()), bad.size())
             .empty());
}

}  // namespace

int main() {
  test_xnu_ascending_stack_layout();
  test_xml_to_der_entitlements();
  puts("PASS test_wechat_compat");
  return 0;
}
