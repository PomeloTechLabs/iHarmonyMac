// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace mine::vulkan_check {
// The loader can cap a newer driver. Use the same effective API as the
// Metal backend before choosing between core and KHR command names.
constexpr unsigned effective_version(unsigned instance, unsigned physical) {
  return instance < physical ? instance : physical;
}

template<class Has, class Missing>
bool sync_commands(bool core13, Has has, Missing missing) {
  const char* commands[] = {
    core13 ? "vkCmdPipelineBarrier2" : "vkCmdPipelineBarrier2KHR",
    core13 ? "vkQueueSubmit2" : "vkQueueSubmit2KHR",
    core13 ? "vkCmdWriteTimestamp2" : "vkCmdWriteTimestamp2KHR"
  };
  bool ok = true;
  for (auto command : commands)
    if (!has(command)) { missing(command); ok = false; }
  return ok;
}

template<class Limits>
constexpr bool workgroup_limits(const Limits& limits) {
  const auto& size = limits.maxComputeWorkGroupSize;
  return limits.maxComputeWorkGroupInvocations >= 512 && size[0] >= 512 && size[1] >= 512 && size[2] >= 64;
}
// Keep this small pre-import check in sync with the OHOS runtime floor.
// The 1.2 backend binds actual textures on devices without null descriptors.
// Full shader, format, limits and memory checks remain in the Metal backend.
template<class Has, class Missing>
bool check_extensions(bool core13, Has has, Missing missing) {
  bool ok = true;
  auto require = [&](const char *name) {
    if (!has(name)) { missing(name); ok = false; }
  };
  require("VK_KHR_swapchain");
  require(core13 ? "VK_EXT_robustness2" : "VK_KHR_synchronization2");
  return ok;
}

template<class Features, class Missing>
constexpr bool basic_features(bool sync2, const Features& f, Missing missing) {
  bool ok = true;
  auto require = [&](bool present, const char* name) {
    if (!present) { missing(name); ok = false; }
  };
  require(sync2, "synchronization2");
#define MINE_VK_REQUIRED(field) require(f.field, #field)
  MINE_VK_REQUIRED(bufferDeviceAddress);
  MINE_VK_REQUIRED(timelineSemaphore);
  MINE_VK_REQUIRED(runtimeDescriptorArray);
  MINE_VK_REQUIRED(descriptorBindingPartiallyBound);
  MINE_VK_REQUIRED(descriptorBindingUpdateUnusedWhilePending);
  MINE_VK_REQUIRED(descriptorBindingSampledImageUpdateAfterBind);
  MINE_VK_REQUIRED(descriptorBindingStorageImageUpdateAfterBind);
  MINE_VK_REQUIRED(shaderSampledImageArrayNonUniformIndexing);
  MINE_VK_REQUIRED(shaderStorageImageArrayNonUniformIndexing);
  MINE_VK_REQUIRED(descriptorBindingUniformTexelBufferUpdateAfterBind);
  MINE_VK_REQUIRED(descriptorBindingStorageTexelBufferUpdateAfterBind);
  MINE_VK_REQUIRED(shaderUniformTexelBufferArrayDynamicIndexing);
  MINE_VK_REQUIRED(shaderStorageTexelBufferArrayDynamicIndexing);
  MINE_VK_REQUIRED(shaderUniformTexelBufferArrayNonUniformIndexing);
  MINE_VK_REQUIRED(shaderStorageTexelBufferArrayNonUniformIndexing);
#undef MINE_VK_REQUIRED
  return ok;
}
} // namespace mine::vulkan_check
