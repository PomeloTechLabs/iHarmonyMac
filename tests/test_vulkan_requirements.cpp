// SPDX-License-Identifier: GPL-3.0-or-later
#include "harmony/entry/src/main/cpp/mac_vulkan_requirements.h"
#include <cassert>
#include <string_view>

int main() {
  using namespace mine::vulkan_check;
  auto mini = [](std::string_view key) {
    return key == "VK_KHR_swapchain" || key == "VK_KHR_synchronization2";
  };
  std::string_view last;
  auto missing = [&](const char *s) { last = s; };
  static_assert(effective_version(12,13) == 12);
  static_assert(effective_version(13,12) == 12);
  static_assert(effective_version(13,13) == 13);
  auto khr = [](std::string_view key) { return key.ends_with("KHR"); };
  assert(sync_commands(false, khr, missing));
  assert(sync_commands(true, [&](const char *key) { return !khr(key); }, missing));
  for (auto command : {"vkCmdPipelineBarrier2KHR","vkQueueSubmit2KHR","vkCmdWriteTimestamp2KHR",
                       "vkCmdPipelineBarrier2","vkQueueSubmit2","vkCmdWriteTimestamp2"}) {
    assert(!sync_commands(!khr(command), [&](std::string_view key) { return key != command; }, missing));
    assert(last == command);
  }
  last = {};
  struct Limits {
    unsigned maxComputeWorkGroupInvocations = 512;
    unsigned maxComputeWorkGroupSize[3] = {512,512,64};
  } limits;
  assert(workgroup_limits(limits));
  for (auto& size : limits.maxComputeWorkGroupSize) {
    --size;
    assert(!workgroup_limits(limits));
    ++size;
  }
  limits.maxComputeWorkGroupInvocations = 256;
  assert(!workgroup_limits(limits));
  assert(check_extensions(false, mini, missing) && last.empty());
  assert(!check_extensions(true, mini, missing) && last == "VK_EXT_robustness2");
  auto swap = [](std::string_view key) { return key == "VK_KHR_swapchain"; };
  assert(!check_extensions(false, swap, missing) && last == "VK_KHR_synchronization2");
  struct Features {
    bool bufferDeviceAddress = true, timelineSemaphore = true, runtimeDescriptorArray = true;
    bool descriptorBindingPartiallyBound = true, descriptorBindingUpdateUnusedWhilePending = true;
    bool descriptorBindingSampledImageUpdateAfterBind = true, descriptorBindingStorageImageUpdateAfterBind = true;
    bool shaderSampledImageArrayNonUniformIndexing = true, shaderStorageImageArrayNonUniformIndexing = true;
    bool descriptorBindingUniformTexelBufferUpdateAfterBind = true, descriptorBindingStorageTexelBufferUpdateAfterBind = true;
    bool shaderUniformTexelBufferArrayDynamicIndexing = true, shaderStorageTexelBufferArrayDynamicIndexing = true;
    bool shaderUniformTexelBufferArrayNonUniformIndexing = true, shaderStorageTexelBufferArrayNonUniformIndexing = true;
  } f;
  last = {};
  assert(basic_features(true, f, missing) && last.empty());
  assert(!basic_features(false, f, missing) && last == "synchronization2");
  f.descriptorBindingPartiallyBound = false;
  assert(!basic_features(true, f, missing) && last == "descriptorBindingPartiallyBound");
  f.shaderStorageImageArrayNonUniformIndexing = false;
  f.shaderUniformTexelBufferArrayDynamicIndexing = false;
  int count = 0;
  assert(!basic_features(true, f, [&](const char* key) { ++count; missing(key); }));
  assert(count == 3 && last == "shaderUniformTexelBufferArrayDynamicIndexing");
}
