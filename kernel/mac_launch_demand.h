// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>

namespace idroid::launch_demand {

// 26B131, from the imported system only. Offsets are meaningful exclusively
// between the two digest checks. The firmware audit decodes both versions
// and compares the entire plist tree, including every Mach service.
struct Manifest {
  const char* path;
  std::string_view original, projected;
  size_t first, end;  // [first,end) is the top-level LaunchEvents XML pair
  size_t dict, slot, pairs;  // binary cache dictionary and key position
};

inline constexpr Manifest cache{
    "/System/Library/xpc/launchd.plist",
    "4b1277b303b8dcdc47980a8071f244e1b2d67fbca672ca8cb7fa834167de52ef",
    "b602ae454cd30d1bfe7a93cd80a8ac670fe3a9302e1cf040ccede7a2e721b7c1",
    0, 0, 0, 0, 0};
inline constexpr Manifest providers[] = {
    {"/System/Library/LaunchAgents/com.apple.assistantd.plist",
     "95b25da222271cd749a4a4ac368f1fe148a2599e762e2540818d7676207b526d",
     "72519db06725c3ecb720a6f9e4785562b3fc5143a036bab3d46e8eba1091e452",
     2353, 10786, 890518, 4, 7},
    {"/System/Library/LaunchAgents/com.apple.intelligenceplatformd.plist",
     "69a2e15944d367d05849e14f70be881ac70fcbb1e48702b5f03e4941334ebf45",
     "1ef263f8cfb62908e8338e4576b1d3c2b39b2820a279396ef8246821182cdd43",
     548, 5567, 821551, 6, 9},
    {"/System/Library/LaunchDaemons/com.apple.contextstored.plist",
     "4b21aef13a69a5060ef366c2002cc281e64866f49c4880d835f3e5b55d8d63b7",
     "ead58dc7b1057b9d04b1c8c826e8ae6f607763cb431c96888f94fa27a72121f0",
     313, 3596, 1182454, 5, 8},
};

constexpr bool provider(std::string_view file, bool daemon) {
  for (const auto& entry : providers) {
    const std::string_view path(entry.path);
    if (daemon == path.starts_with("/System/Library/LaunchDaemons/") &&
        path.substr(path.rfind('/') + 1) == file) return true;
  }
  return false;
}

// The binary cache uses four-byte references. Standalone plists can use
// smaller references. A small dictionary stores
// keys followed by values. Drop the matching pair without moving any other
// object or changing its number, including shared strings and event values.
inline bool drop_pair(std::string& bytes, size_t dict, size_t slot, size_t n, size_t width) {
  if ((width != 1 && width != 2 && width != 4) || !n || n >= 15 || slot >= n ||
      dict >= bytes.size() || bytes.size() - dict < 1 + 2 * width * n ||
      static_cast<unsigned char>(bytes[dict]) != 0xd0 + n) return false;
  char* refs = bytes.data() + dict + 1;
  size_t used = 0;
  for (size_t i = 0; i < 2 * n; ++i) {
    if (i == slot || i == n + slot) continue;
    if (used != i) memcpy(refs + used * width, refs + i * width, width);
    ++used;
  }
  memset(refs + used * width, 0, 2 * width);
  bytes[dict] = static_cast<char>(0xd0 + n - 1);
  return true;
}

inline bool remove_events(std::string& bytes, const Manifest& item) {
  return drop_pair(bytes, item.dict, item.slot, item.pairs, 4);
}

// Caller discards the scratch buffer on failure. Never edit the user's
// launchd database or let an unknown revision opt into the directory filter.
template<class Verify>
bool project(const Manifest& item, std::string& bytes, Verify verify) {
  if (!verify(bytes, item.original)) return false;
  if (item.pairs) {
    if (item.first >= item.end || item.end > bytes.size()) return false;
    const auto pair = std::string_view(bytes).substr(item.first, item.end - item.first);
    if (!pair.starts_with("<key>LaunchEvents</key>") || !pair.ends_with("</dict>")) return false;
    memset(bytes.data() + item.first, ' ', pair.size());
  } else {
    if (!bytes.starts_with("bplist00")) return false;
    for (const auto& job : providers)
      if (!remove_events(bytes, job)) return false;
  }
  return verify(bytes, item.projected);
}

}  // namespace idroid::launch_demand
