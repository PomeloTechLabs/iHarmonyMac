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

// Compare the final admission decision with raw table availability. Do not
// run the allocator again: the real path can reserve a slot or consume credit.
enum class Admission : unsigned { Initial, Alternate, Denied, TaskFailed, Count };
enum class Request : unsigned { Service, App, Pane, Web, Terminal, Count };
enum class Space : unsigned { Inside, Outside, Full, Count };
struct SlotView {
  unsigned inside{}, outside{}, exited{}, pending{};
  Space space() const {
    return inside ? Space::Inside : outside ? Space::Outside : Space::Full;
  }
};
template<class Process, size_t N>
SlotView slots(const Process (&table)[N], unsigned limit) {
  SlotView view{};
  for (size_t i = 0; i < N; ++i) {
    const auto& p = table[i];
    if (!p.used) ++(i < limit ? view.inside : view.outside);
    else if (p.exited) ++view.exited;
    else if (p.host_pid <= 0) ++view.pending;
  }
  return view;
}

struct AdmissionSample {
  SlotView view{};
  Request request{};
  Admission result{};
  unsigned count{}, limit{}, capacity{};
  bool crowded{}, throttled{};

  // Called under the process lock before the new table entry is published.
  template<class Process, size_t N>
  void record(const Process (&table)[N], unsigned ceiling, Request type, int initial,
              int chosen, bool task_failed, bool deferred, bool throttle, unsigned headroom) {
    if (!ceiling || ceiling >= N) return;
    request = type;
    result = chosen < 0 ? Admission::Denied : task_failed ? Admission::TaskFailed :
             chosen == initial ? Admission::Initial : Admission::Alternate;
    limit = ceiling;
    view = slots(table, limit);
    capacity = headroom;
    crowded = deferred;
    throttled = throttle;
    // Sample each kind independently so background retries cannot hide a
    // failed interactive start or a transition to a completely full table.
    static std::atomic<unsigned> counts[unsigned(Request::Count)][unsigned(Admission::Count)]
                                       [unsigned(Space::Count)]{};
    count = counts[unsigned(type)][unsigned(result)][unsigned(view.space())]
                .fetch_add(1, std::memory_order_relaxed) + 1;
  }
  ~AdmissionSample() {
    if (sample(count))
      ILOG(kLoad, "macOS compat admission kind=%u decision=%u limit=%u inside=%u outside=%u exited=%u pending=%u capacity=%u crowded=%d throttle=%d count=%u",
           unsigned(request), unsigned(result), limit, view.inside, view.outside, view.exited,
           view.pending, capacity, int(crowded), int(throttled), count);
  }
};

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
