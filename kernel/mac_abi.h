// SPDX-License-Identifier: GPL-3.0-or-later
// One exec-scoped ABI selection shared by the main image and dyld mappings.
#pragma once
#include "mac_cfstring.h"
#include "mac_tlv.h"
#include "mac_apps.h"
#include "mac_image.h"
#include <string_view>

namespace idroid::mac_abi {
struct Policy {
  bool cxx = false;
  bool tlv = false;
  bool strings = false;
  bool callbacks = false;
  // For a terminal exec we learn the selected slice only after parsing
  // the fat header. Never enable native-image overrides on this path.
  bool automatic_plain = false;
};

// Decide per image before looking at imports. A process opting in does
// not imply that every framework in it uses the plain calling convention.
struct Imports {
  bool cxx{}, tlv{}, callbacks{}, strings{}, native_video{};
};
inline Imports imports(Policy policy, Image image, bool main, Architecture program) {
  if (!image.matches(program, main)) return {};
  if (program == Architecture::Arm64e)
    return {false, false, false, false, main && policy.callbacks};
  return {policy.cxx, policy.tlv, policy.callbacks,
          policy.callbacks && policy.strings, false};
}

// Derived from the selected slice, not the spawn preference. Keep the
// pending execution local to the mapper until the entire load succeeds.
// A selected arm64e process records images for lookups but never routes
// an arm64e library through a plain C++ or callback adapter.
class Execution {
  Architecture program{};
  Policy policy{};
public:
  Execution() = default;
  Execution(Image main, Policy requested) {
    if (!main.matches(Architecture::Arm64,true) &&
        !main.matches(Architecture::Arm64e,true)) return;
    program=main.arch;
    if (!requested.automatic_plain || plain()) policy=requested;
  }
  bool plain() const { return program==Architecture::Arm64; }
  bool native() const { return program==Architecture::Arm64e; }
  bool track() const {
    return plain() || (native() && (policy.cxx || policy.tlv || policy.strings || policy.callbacks));
  }
  bool adapt_libraries() const { return plain() && (policy.callbacks || policy.cxx || policy.tlv); }
  bool adapt_strings() const { return plain() && policy.strings; }
  Imports plan(Image image, bool main) const {
    return imports(policy,image,main,program);
  }
};

// LaunchServices may return the physical Data path of applications installed
// either system-wide or under a user's Applications directory. Keep the
// actual executable path intact. Validate the components before matching.
inline bool installed_application(std::string_view path) {
  constexpr std::string_view data = "/System/Volumes/Data/";
  if (path.starts_with(data)) path.remove_prefix(data.size() - 1);
  if (path.starts_with("/Users/")) path = mac_apps::user_relative(path);
  return mac_apps::bundle_part(path) == mac_apps::BundlePart::Payload;
}

// dyld's executable_path anchors @executable_path and bundle lookups. Use
// the same spelling as fsgetpath for a GUI executable on an active, identity
// Data firmlink. Never change the file mapped or the path used for audit.
inline const char* launch_executable(const char* image,const char* logical) {
  constexpr std::string_view data="/System/Volumes/Data";
  constexpr std::string_view marker=".app/Contents/MacOS/";
  const std::string_view actual(image), visible(logical);
  if (!actual.starts_with(data) || actual.substr(data.size())!=visible ||
      !visible.starts_with("/Applications/") || !installed_application(visible)) return image;
  const auto app=visible.find(".app/");
  if (app==visible.npos || !visible.substr(app).starts_with(marker)) return image;
  const auto leaf=visible.substr(app+marker.size());
  return !leaf.empty() && leaf.front()!='.' && leaf.find('/')==leaf.npos ? logical : image;
}

inline Policy select(const char* path, const char* const* env, unsigned uid, unsigned euid,
                     bool terminal, bool runtime, bool cxx_installed) {
  if (!env || !path || !*path || uid != 501 || uid != euid) return {};
  bool application = installed_application(path);
  Policy policy{mac_cxx::requested(env,uid,euid), terminal && mac_tlv::requested(path,env,uid,euid),
                terminal && mac_cfstring::requested(env,uid,euid),
                terminal && mac_tlv::callbacks_requested(env,uid,euid)};
  bool automatic = terminal && !application;
  for (auto v = env; *v; ++v) {
    // Preserve per-module diagnostic selections, including explicit
    // opt-outs. An aggregate request below still takes precedence.
    std::string_view option(*v);
    if (option.starts_with("MINE_CXX_ABI=") || option.starts_with("MINE_TLV_ABI=") ||
        option.starts_with("MINE_CFSTRING_ABI=") || option.starts_with("MINE_CALLBACK_ABI="))
      automatic = false;
    if (strncmp(*v, "MINE_ABI=", 9)) continue;
    if (strcmp(*v, "MINE_ABI=arm64") || (!terminal && !application)) return {};
    application = true;
    break;
  }
  if (application) policy = {true, true, true, true};
  else if (automatic) policy = {true, true, true, true, true};
  policy.cxx &= cxx_installed;
  policy.tlv &= runtime;
  policy.callbacks &= runtime;
  return policy;
}
}  // namespace idroid::mac_abi
