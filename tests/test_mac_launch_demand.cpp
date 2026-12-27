// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_launch_jobs.h"
#include <cassert>
#include <iterator>

using namespace idroid::launch_demand;
using idroid::pane_dependency::omit_desktop_job;

int main() {
  for (auto& job : providers) {
    const std::string_view path = job.path;
    const auto file = path.substr(path.rfind('/') + 1);
    const bool daemon = path.starts_with("/System/Library/LaunchDaemons/");
    assert(provider(file, daemon) && !provider(file, !daemon));
    assert(!provider(std::string(file) + ".bak", daemon));
    assert(!provider(path, daemon));
    for (bool local : {false, true})
      for (bool push : {false, true})
        for (bool extra : {false, true})
          for (bool backdrop : {false, true}) {
            assert(omit_desktop_job(file, daemon, local, backdrop, push, extra));
            assert(omit_desktop_job(file, daemon, local, backdrop, push, extra, true) == !local);
            for (auto other : {file, std::string_view("com.apple.apsd.plist"),
                               std::string_view("com.apple.identityservicesd.plist"),
                               std::string_view("com.apple.intelligencecontextd.plist")}) {
              for (bool domain : {false, true}) {
                if (provider(other, domain)) continue;
                assert(omit_desktop_job(other, domain, local, backdrop, push, extra, true) ==
                       omit_desktop_job(other, domain, local, backdrop, push, extra, false));
              }
            }
          }
  }
  const std::string input = "prefix<key>LaunchEvents</key><dict><dict></dict></dict>suffix";
  const std::string result = "prefix" + std::string(input.size() - 12, ' ') + "suffix";
  Manifest item{"fixture", "before", "after", 6, input.size() - 6, 1, 0, 3};
  auto verify = [&](std::string_view bytes, std::string_view hash) {
    return (hash == "before" && bytes == input) || (hash == "after" && bytes == result);
  };
  std::string xml = input;
  assert(project(item, xml, verify) && xml == result);
  assert(!project(item, xml, verify) && xml == result);
  xml = input;
  assert(!project(item, xml, [](auto&, auto hash) { return hash == "before"; }));
  auto unchecked = [](auto&, auto) { return true; };
  assert(!project(item, xml, unchecked));
  xml = input;
  ++item.end;
  assert(!project(item, xml, unchecked) && xml == input);
  item.end = input.size() + 1;
  assert(!project(item, xml, unchecked));
  assert(!project(cache, xml, unchecked));
  std::string short_cache = "bplist00";
  assert(!project(cache, short_cache, unchecked));

  // Every reference is four bytes. Neither the object table nor adjacent
  // objects may move, even if the removed key is first or last.
  const std::string dict = "x\xd3" "key1key2key3val1val2val3y";
  for (size_t slot = 0; slot < 3; ++slot) {
    auto bytes = dict;
    item.slot = slot;
    assert(remove_events(bytes, item));
    auto expected = dict;
    expected[1] = char(0xd2);
    expected.erase(2 + 12 + slot * 4, 4);
    expected.erase(2 + slot * 4, 4);
    expected.insert(expected.size() - 1, 8, '\0');
    assert(bytes == expected);
    assert(!remove_events(bytes, item));
    bytes = dict.substr(0, dict.size() - 2);
    assert(!remove_events(bytes, item));
  }
  auto bad = dict;
  item.slot = item.pairs;
  assert(!remove_events(bad, item));
  item.pairs = 15;
  assert(!remove_events(bad, item) && bad == dict);
}
