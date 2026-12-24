// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

namespace mine::desktop {

// tiann/iDroid 0eb1224, tools/fwprep/macos.go, TestMacChosenSysCfgAndHousingColor.
// OSData, little endian. No device identifiers or hardware serials.
inline constexpr uint8_t housing[] = {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0};
inline constexpr uint8_t syscfg[] = {
    'g', 'f', 'C', 'S', 24, 0, 0, 0, 24, 0, 0, 0, 2, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0};

}  // namespace mine::desktop
