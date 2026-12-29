// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "mac_launch_events.h"

namespace idroid::dns_jobs {

// Only the two verified 26B131 views of the same Mach service change.
// The helper manifest on the Data volume never claims a stock service.
// A failed projection (including an old network helper) keeps the stock owner.
inline constexpr const char* paths[] = {
    "/System/Library/LaunchDaemons/com.apple.mDNSResponder.plist",
    "/Library/LaunchDaemons/dev.mine.desktop.network.plist"};
inline constexpr const char* original[] = {
    "cf4640edf49c255bce24c4fed29a12a144ba005a3f7e5141d232cb6c2235f0da",
    "c743bfb09c493481e29d354b95577549864a370a743ea81e6ac9ea397851af2f"};
inline constexpr const char* projected[] = {
    "b04754d57f16d8caecb1ddf8c6a7e89e4c0e400cda778407282bcb39341aa1bb",
    "c417cbefa89ebf1ab256e5f36d85cb4bc171190809645270667199452353356c"};
inline constexpr char cache_digest[] =
    "32d92becfbf2c8dd40490ac064555dfbc1155cab14469e9ba312da34c24fce20";

template<class Verify, class Stage>
bool prepare(std::string& cache, std::string (&jobs)[2], Verify verify, Stage stage) {
  if (!verify(cache, launch_events::cache_digest) || !verify(jobs[0], original[0]) ||
      !verify(jobs[1], original[1])) return false;
  auto next = cache;
  if (!launch_demand::drop_pair(next, 844610, 0, 3, 4) || !verify(next, cache_digest)) return false;
  jobs[0].replace(508, 44, 44, ' ');
  jobs[1].insert(jobs[1].find("</dict>"),
                 "<key>MachServices</key><dict><key>com.apple.dnssd.service</key><true/></dict>");
  for (unsigned i = 0; i < 2; ++i)
    if (!verify(jobs[i], projected[i]) || !stage(i, jobs[i], projected[i])) return false;
  cache.swap(next);
  return true;
}
}  // namespace idroid::dns_jobs
