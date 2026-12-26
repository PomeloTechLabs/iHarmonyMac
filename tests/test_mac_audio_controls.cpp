// SPDX-License-Identifier: GPL-3.0-or-later
#include "guest/audio/output_gain.h"
#include "mac_audio_install.h"
#include <algorithm>
#include <cassert>
#include <filesystem>
#include <iostream>

namespace fs = std::filesystem;
using namespace idroid::mac_audio;

// Stand in for SDK class constants on the Linux host. The actual arm64e
// driver includes this same helper after the CoreAudio headers.
using AudioObjectID = uint32_t;
using AudioClassID = uint32_t;
enum { kObjPlugIn = 1, kObjDevice, kObjStream, kObjVolume, kObjMute };
enum : AudioClassID {
  kAudioObjectClassIDWildcard = 10, kAudioObjectClassID, kAudioDeviceClassID, kAudioStreamClassID,
  kAudioControlClassID, kAudioLevelControlClassID, kAudioVolumeControlClassID,
  kAudioBooleanControlClassID, kAudioMuteControlClassID
};
#include "guest/audio/output_objects.h"

static void test_owned() {
  AudioObjectID ids[3]{};
  auto check = [&](AudioObjectID owner, std::initializer_list<AudioClassID> classes,
                   std::initializer_list<AudioObjectID> expected) {
    auto size = classes.size() * sizeof(AudioClassID);
    int count = output_owned(owner, true, size, classes.begin(), ids);
    assert(count == int(expected.size()) && std::equal(expected.begin(), expected.end(), ids));
  };
  check(kObjPlugIn, {}, {kObjDevice});
  check(kObjPlugIn, {kAudioDeviceClassID, kAudioStreamClassID}, {kObjDevice});
  check(kObjPlugIn, {kAudioObjectClassID}, {kObjDevice});
  check(kObjPlugIn, {kAudioControlClassID}, {});
  check(kObjDevice, {}, {kObjStream, kObjVolume, kObjMute});
  check(kObjDevice, {kAudioObjectClassID}, {kObjStream, kObjVolume, kObjMute});
  check(kObjDevice, {kAudioObjectClassIDWildcard}, {kObjStream, kObjVolume, kObjMute});
  check(kObjDevice, {kAudioStreamClassID}, {kObjStream});
  check(kObjDevice, {kAudioControlClassID}, {kObjVolume, kObjMute});
  check(kObjDevice, {kAudioLevelControlClassID}, {kObjVolume});
  check(kObjDevice, {kAudioVolumeControlClassID}, {kObjVolume});
  check(kObjDevice, {kAudioBooleanControlClassID}, {kObjMute});
  check(kObjDevice, {kAudioMuteControlClassID, kAudioStreamClassID, kAudioMuteControlClassID},
        {kObjStream, kObjMute});
  check(kObjDevice, {kAudioDeviceClassID, 999}, {});
  assert(output_owned(kObjDevice, false, 0, nullptr, ids) == 0);
  assert(output_owned(kObjDevice, true, sizeof(AudioClassID), nullptr, ids) < 0);
  AudioClassID type = kAudioMuteControlClassID;
  unsigned char bytes[1 + sizeof type];
  memcpy(bytes + 1, &type, sizeof type);
  assert(output_owned(kObjPlugIn, true, sizeof bytes, bytes, ids) < 0);
  assert(output_owned(kObjDevice, true, sizeof type, bytes + 1, ids) == 1 && ids[0] == kObjMute);
}

static void test_gain() {
  int16_t mix[] = {-32768, 32767, -2, 0, 1, 2};
  gain_apply(kGainOne, mix, 6);
  assert(mix[0] == -32768 && mix[1] == 32767);
  const auto half = gain_level(0.5f);
  gain_apply(half, mix, 6);
  assert(mix[0] == -16384 && mix[1] == 16383 && mix[2] == -1 && !mix[4] && mix[5] == 1);
  gain_apply(half | kGainMute, mix, 6);
  for (int16_t sample : mix) assert(!sample);
  assert(gain_scalar(half | kGainMute) == 0.5f);
  mix[0] = -100;
  gain_apply(0, mix, 1);
  assert(!mix[0] && gain_level(-1.f) == 0 && gain_level(2.f) == kGainOne);
  assert(gain_to_db(0) == MINE_MIN_DB && gain_from_db(MINE_MIN_DB) == 0);
  assert(gain_to_db(1) == 0 && gain_from_db(0) == 1);
  for (unsigned n = 0; n <= 100; ++n) {
    const float v = n / 100.f;
    assert(fabsf(gain_from_db(gain_to_db(v)) - v) < 0.00001f);
  }
}

static std::string contents(const fs::path& file) {
  std::ifstream input(file, std::ios::binary);
  return {std::istreambuf_iterator<char>(input), {}};
}

int main() {
  test_owned();
  test_gain();
  char folder[] = "/tmp/mine-speaker-test-XXXXXX";
  assert(mkdtemp(folder));
  const fs::path root(folder), resources = root / "resources";
  const std::string original(52400, 'A'), replacement("new-driver");
  fs::create_directory(resources);
  std::ofstream(resources / "mine-speaker.plist") << "plist";
  for (int trial = 0; trial < 10; ++trial) {
    const auto data = root / std::to_string(trial);
    const auto hal = data / "Library/Audio/Plug-Ins/HAL";
    const auto active = hal / "MineAudio.driver";
    const auto saved = hal / ".mine-speaker.pre-controls";
    const auto driver = "Contents/MacOS/MineAudio";
    const auto bin = active / driver;
    fs::create_directories(hal);
    std::ofstream(resources / "mine-speaker") << original;
    assert(prepare(data, resources) && prepare(data, resources));
    const auto original_time = fs::last_write_time(bin);
    std::ofstream(resources / "mine-speaker") << replacement;
    install::Dir pinned(hal);
    if (trial == 1) std::ofstream(bin) << std::string(original.size(), 'B');
    if (trial == 2) std::ofstream(active / "Contents/Info.plist") << "custom";
    if (trial == 3) std::ofstream(active / "Contents/custom") << "custom";
    if (trial == 4) fs::create_hard_link(bin, data / "other");
    if (trial == 5) {
      fs::rename(bin, data / "other");
      fs::create_symlink(data / "other", bin);
    }
    if (trial == 6) fs::create_directory(saved);
    if (trial == 7) fs::permissions(bin, fs::perms::owner_read);
    unsigned checks = 0;
    auto verify = [&](const std::string& bytes) {
      ++checks;
      if (trial == 8 && checks == 2) {
        fs::rename(active, data / "original");
        fs::create_directory(active);
        std::ofstream(active / "custom") << "keep";
      }
      if (trial == 9 && checks == 3) std::ofstream(saved / driver) << "changed";
      return bytes == original;
    };
    auto expected = contents(bin);
    assert(install::publish(pinned, resources, verify) == (trial == 0));
    assert(install::original_active(pinned, resources, [&](const auto& bytes) {
      return bytes == original;
    }) == (trial == 6));
    if (!trial) {
      assert(checks == 3 && contents(bin) == replacement && contents(saved / driver) == original);
      assert(prepare(data, resources) && fs::last_write_time(saved / driver) == original_time);
    } else if (trial == 8) {
      assert(contents(active / "custom") == "keep" && contents(data / "original" / driver) == original);
    } else if (trial == 9) {
      assert(contents(bin) == "changed");
    } else {
      assert(contents(bin) == expected);
    }
  }
  fs::remove_all(root);
  std::cout << "Speaker volume, mute, installation and rollback passed\n";
}
