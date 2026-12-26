// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <initializer_list>
#include <string_view>

namespace idroid::mac_apps {
// 26B131 com.apple.bluetoothuiservice.plist spells the binary as a
// flat bundle. Keep normal stat/open behavior and never search other
// bundles. The caller resolves the selected image and checks X_OK.
inline constexpr char bluetooth_flat[] =
    "/System/Library/CoreServices/BluetoothUIService.app/BluetoothUIService";
inline constexpr char bluetooth_image[] =
    "/System/Library/CoreServices/BluetoothUIService.app/Contents/MacOS/BluetoothUIService";
template<class Missing>
const char* alternate_program(bool desktop, std::string_view requested, Missing missing) {
  return desktop && requested == bluetooth_flat && missing() ? bluetooth_image : nullptr;
}

// Input is a logical guest path. The caller handles Data aliases. Only the
// single-user Applications directory is eligible, never a user's whole home.
inline std::string_view user_relative(std::string_view path) {
  if (!path.starts_with("/Users/")) return {};
  path.remove_prefix(7);
  const auto end = path.find('/');
  const auto user = path.substr(0, end);
  if (end == path.npos || user.empty() || user == "." || user == ".." || user == "Shared")
    return {};
  path.remove_prefix(end);
  if (path != "/Applications" && !path.starts_with("/Applications/")) return {};
  return path;
}

// Use the same executable shape for launch tracking and system-only
// service requests. The visible and physical Cryptex roots refer to
// system software. This does not affect third-party ABI selection.
inline bool system_application(std::string_view path) {
  for (auto root : {std::string_view("/System/Applications/"),
                    std::string_view("/System/Cryptexes/App/System/Applications/"),
                    std::string_view("/System/Volumes/Preboot/Cryptexes/App/System/Applications/")}) {
    if (!path.starts_with(root)) continue;
    path.remove_prefix(root.size());
    constexpr std::string_view utilities="Utilities/";
    if (path.starts_with(utilities)) path.remove_prefix(utilities.size());
    const auto slash=path.find('/');
    if (slash==path.npos || slash<=4 || path.front()=='.' ||
        !path.substr(0,slash).ends_with(".app")) return false;
    path.remove_prefix(slash);
    constexpr std::string_view exe="/Contents/MacOS/";
    if (!path.starts_with(exe)) return false;
    path.remove_prefix(exe.size());
    return !path.empty() && path.front()!='.' && path.find('/')==path.npos;
  }
  return false;
}

enum class BundlePart { None, Bundle, Contents, Payload };

// Normalize the Applications prefix before calling. Arbitrary subfolders
// may precede a bundle. After the first .app only Contents is eligible.
// Validate the whole path, including any nested bundles inside Contents.
inline BundlePart bundle_part(std::string_view path) {
  constexpr std::string_view root = "/Applications/";
  if (!path.starts_with(root)) return BundlePart::None;
  path.remove_prefix(root.size());
  auto part = BundlePart::None;
  for (;;) {
    const auto slash = path.find('/');
    const auto item = path.substr(0, slash);
    if (item.empty() || item == "." || item == "..") return BundlePart::None;
    if (part == BundlePart::Bundle) {
      if (item != "Contents") return BundlePart::None;
      part = BundlePart::Contents;
    } else if (part == BundlePart::Contents) {
      part = BundlePart::Payload;
    } else if (part == BundlePart::None && item.size() > 4 && item.ends_with(".app")) {
      part = BundlePart::Bundle;
    }
    if (slash == path.npos) return part;
    path.remove_prefix(slash + 1);
  }
}

inline bool user_bundle_hint(std::string_view path) {
  const auto app = user_relative(path);
  return app == "/Applications" || bundle_part(app) != BundlePart::None;
}
}  // namespace idroid::mac_apps
