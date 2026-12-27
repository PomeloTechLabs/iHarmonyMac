// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Developer builds only. No account panels, message contents, URLs,
// addresses, client IDs or caller-supplied labels enter the output.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <string_view>
#include "log.h"
#include "mac_settings.h"

namespace idroid::desktop_probe {
enum Role : unsigned { Other, Settings, SiriPane, Safari, Networking, Content, Roles };
constexpr Role role(std::string_view path) {
  if (path == system_jobs::settings_app) return Settings;
  if (path == "/System/Library/ExtensionKit/Extensions/SiriPreferenceExtension.appex/"
              "Contents/MacOS/SiriPreferenceExtension") return SiriPane;
  for (std::string_view prefix : {"/System/Volumes/Preboot/Cryptexes/App",
                                  "/System/Cryptexes/App", "/System/Volumes/Preboot/Cryptexes/OS",
                                  "/System/Cryptexes/OS"}) {
    if (path.starts_with(prefix)) {
      path.remove_prefix(prefix.size());
      break;
    }
  }
  if (path == "/System/Applications/Safari.app/Contents/MacOS/Safari" ||
      path == "/Applications/Safari.app/Contents/MacOS/Safari") return Safari;
  if (path.starts_with("/System/Library/Frameworks/WebKit.framework/")) {
    if (path.ends_with("/XPCServices/com.apple.WebKit.Networking.xpc/Contents/MacOS/"
                       "com.apple.WebKit.Networking")) return Networking;
    if (path.ends_with("/XPCServices/com.apple.WebKit.WebContent.xpc/Contents/MacOS/"
                       "com.apple.WebKit.WebContent")) return Content;
  }
  return Other;
}

// Only inline, unambiguous, NUL-delimited names in requests to launchd.
inline constexpr std::string_view services[] = {
    "", "com.apple.assistant.settings", "com.apple.assistant.analytics",
    "com.apple.intelligenceplatform.EventLog", "com.apple.intelligenceplatform.Knosis",
    "com.apple.coreduetd.context", "com.apple.softwareupdated",
    "com.apple.softwareupdated.OSUpdate", "com.apple.sumaccontroller",
    "com.apple.mobile.softwareupdated", "com.apple.suhelperd",
    "com.apple.webprivacyd", "com.apple.Safari.SafeBrowsing.Service", "com.apple.dmd.policy"};
inline unsigned endpoint(const uint8_t* data, size_t size) {
  if (!data || !size || size > 1024) return 0;
  std::string_view body(reinterpret_cast<const char*>(data), size);
  unsigned found = 0;
  while (!body.empty()) {
    const auto end = body.find('\0');
    if (end == body.npos) break;
    const auto name = body.substr(0, end);
    if (name.starts_with("com.apple.")) {
      for (unsigned i = 1; i < std::size(services); ++i) {
        if (name != services[i]) continue;
        if (found) return 0;
        found = i;
      }
    }
    body.remove_prefix(end + 1);
  }
  return found;
}

constexpr bool sample(unsigned n) {
  return n && (n <= 4 || !(n & (n - 1)));
}

// The staged ADD buffer belongs to the kernel. Read only the TLV structure
// and whether a nonzero DELEGATED_UPID is present, never the guest pointer.
inline bool delegated(const uint8_t* bytes, size_t size) {
  bool found = false;
  for (size_t at = 0; at < size;) {
    if (size - at < 5) return false;
    uint32_t length;
    memcpy(&length, bytes + at + 1, sizeof length);
    if (length > size - at - 5) return false;
    if (bytes[at] == 210 && length >= 8) {
      constexpr uint8_t zero[8]{};
      found = memcmp(bytes + at + 5, zero, sizeof zero) != 0;
    }
    at += 5 + length;
  }
  return found;
}

// Keep CLAIM and ordinary path reads separate. Successful and failed
// operations count independently so the first failure always produces a row.
inline constexpr unsigned actions[] = {1, 4, 8, 9, 16, 17, 19, 26};
struct Network {
  std::atomic<unsigned> counts[Roles][std::size(actions)][2]{};
  void record(Role client, uint64_t op, int error) {
    if (client < Safari || client >= Roles) return;
    for (unsigned i = 0; i < std::size(actions); ++i) {
      if (op != actions[i]) continue;
      auto& count = counts[client][i][error != 0];
      const auto n = count.fetch_add(1, std::memory_order_relaxed) + 1;
      if (sample(n))
        ILOG(kLoad, "macOS compat necp role=%u op=%u err=%d count=%u",
             unsigned(client), actions[i], error, n);
      return;
    }
  }
};
}  // namespace idroid::desktop_probe
