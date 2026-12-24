// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <cstring>
#include <string>
#include <vector>
#include "mac_diagnostics.h"
#include "mac_vulkan_requirements.h"
#ifndef NDEBUG
#include "mac_vulkan_legacy.h"
#endif

namespace mine::vulkan_check {
// Runs on a worker in the UI process. The child does not see the hardware
// driver on all devices. Keep this instance independent of the Metal host.
struct Probe {
  void* library = dlopen("libvulkan.so", RTLD_NOW | RTLD_LOCAL);
  PFN_vkGetInstanceProcAddr get = library ?
      reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(library, "vkGetInstanceProcAddr")) : nullptr;
  VkInstance instance{};
  VkDevice device{};
  PFN_vkDestroyInstance destroy{};
  PFN_vkDestroyDevice close_device{};
#ifdef MINE_DECODER_CHECK
  // The standalone media test retains its device only until the last frame.
  bool for_decoder{};
  VkPhysicalDevice selected{};
  uint32_t queue_family{};
#endif
  ~Probe() {
    if (device && close_device) close_device(device, nullptr);
    if (instance && destroy) destroy(instance, nullptr);
    if (library) dlclose(library);
  }

  std::string run(diagnostics::Events& trace) {
    if (!get) { trace.record("vk12 unavailable=%s","vkGetInstanceProcAddr"); return "无法加载 Vulkan 驱动"; }
#define MINE_VK_LOAD(name) \
    auto name = reinterpret_cast<PFN_##name>(get(instance, #name)); \
    if (!name) { trace.record("vk12 unavailable=%s", #name); return "缺少 " #name; }
    MINE_VK_LOAD(vkCreateInstance)
    MINE_VK_LOAD(vkEnumerateInstanceVersion)
    uint32_t loader=VK_API_VERSION_1_0;
    const VkResult version_status=vkEnumerateInstanceVersion(&loader);
    if (version_status!=VK_SUCCESS) {
      trace.record("vk12 call=vkEnumerateInstanceVersion result=%d",int(version_status));
      return "无法读取 Vulkan 加载器版本";
    }
    trace.record("vk12 loader=%u.%u.%u", VK_API_VERSION_MAJOR(loader),
                 VK_API_VERSION_MINOR(loader), VK_API_VERSION_PATCH(loader));
    if (loader<VK_API_VERSION_1_2) return "Vulkan 加载器版本低于 1.2";
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
#ifdef MINE_TEST_VULKAN12
    app.apiVersion = VK_API_VERSION_1_2;
    trace.record("%s", "vk12 ceiling=1.2");
#else
    app.apiVersion = effective_version(loader,VK_API_VERSION_1_3);
#endif
    VkInstanceCreateInfo create{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    create.pApplicationInfo = &app;
    VkResult rc = vkCreateInstance(&create, nullptr, &instance);
    trace.record("vk12 instance=%d", int(rc));
    if (rc) { instance = {}; return "无法创建 Vulkan 实例（" + std::to_string(rc) + "）"; }
    MINE_VK_LOAD(vkDestroyInstance)
    destroy = vkDestroyInstance;
    MINE_VK_LOAD(vkEnumeratePhysicalDevices)
    MINE_VK_LOAD(vkGetPhysicalDeviceProperties2)
    MINE_VK_LOAD(vkEnumerateDeviceExtensionProperties)
    MINE_VK_LOAD(vkGetPhysicalDeviceQueueFamilyProperties)
    MINE_VK_LOAD(vkCreateDevice)
    MINE_VK_LOAD(vkGetDeviceProcAddr)
    MINE_VK_LOAD(vkDestroyDevice)
    close_device = vkDestroyDevice;
    uint32_t count = 0;
    if (vkEnumeratePhysicalDevices(instance, &count, nullptr) || !count) return "未找到 Vulkan 设备";
    std::vector<VkPhysicalDevice> devices(count);
    if (vkEnumeratePhysicalDevices(instance, &count, devices.data())) return "读取 Vulkan 设备失败";
    std::string message, legacy, incomplete;
    for (uint32_t i=0; i<count; ++i) {
      VkPhysicalDevice gpu = devices[i];
      VkPhysicalDeviceSubgroupProperties subgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
      VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
      properties.pNext = &subgroup;
      vkGetPhysicalDeviceProperties2(gpu, &properties);
      const auto& p = properties.properties;
      uint32_t v = p.apiVersion;
      std::string version = std::to_string(VK_API_VERSION_MAJOR(v)) + "." +
          std::to_string(VK_API_VERSION_MINOR(v)) + "." + std::to_string(VK_API_VERSION_PATCH(v));
      trace.record("vk12 api=%s driver=%u workgroup=%u attachments=%u", version.c_str(),
                   p.driverVersion, p.limits.maxComputeWorkGroupInvocations, p.limits.maxColorAttachments);
      message = "Vulkan " + version;
      if (v < VK_API_VERSION_1_2) { message += "，低于 1.2"; continue; }
      uint32_t n = 0;
      if (vkEnumerateDeviceExtensionProperties(gpu, nullptr, &n, nullptr)) continue;
      std::vector<VkExtensionProperties> ext(n);
      if (vkEnumerateDeviceExtensionProperties(gpu, nullptr, &n, ext.data())) continue;
      auto has = [&](const char* key) {
        for (const auto& e:ext) if (!std::strcmp(e.extensionName, key)) return true;
        return false;
      };
      const bool core13 = effective_version(app.apiVersion,v) >= VK_API_VERSION_1_3;
#ifdef MINE_TEST_VULKAN12
      message += "（测试上限 1.2）";
#else
      if (!core13 && v>=VK_API_VERSION_1_3) message += "（加载器限制为 1.2）";
#endif
      trace.record("vk12 subgroupWidth=%u", subgroup.subgroupSize);
      trace.record("vk12 core13=%d groupSize=%u,%u,%u",int(core13),p.limits.maxComputeWorkGroupSize[0],
                   p.limits.maxComputeWorkGroupSize[1],p.limits.maxComputeWorkGroupSize[2]);
      const char* first_missing = nullptr;
      const bool extensions = check_extensions(core13, has, [&](const char *key) {
        if (!first_missing) first_missing = key;
        trace.record("vk12 missing=%s", key);
      });
      MINE_VK_LOAD(vkGetPhysicalDeviceFeatures2)
      VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
      VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
      features.pNext = &f12;
      const char* sync_extension = VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME;
      VkPhysicalDeviceSynchronization2FeaturesKHR sync{
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR};
      if (core13 || has(sync_extension)) f12.pNext = &sync;
      vkGetPhysicalDeviceFeatures2(gpu, &features);
      const bool sync2 = sync.synchronization2 == VK_TRUE;
      trace.record("vk12 synchronization2=%d", int(sync2));
      trace.record("vk12 bda=%u timeline=%u descriptors=%u runtimeArray=%u shaderInt64=%u",
          f12.bufferDeviceAddress, f12.timelineSemaphore, f12.descriptorIndexing,
          f12.runtimeDescriptorArray, features.features.shaderInt64);
      const bool basics = basic_features(sync2, f12, [&](const char* key) {
        if (!first_missing) first_missing = key;
        trace.record("vk12 missingFeature=%s", key);
      });
      vkGetPhysicalDeviceQueueFamilyProperties(gpu, &n, nullptr);
      std::vector<VkQueueFamilyProperties> families(n);
      vkGetPhysicalDeviceQueueFamilyProperties(gpu, &n, families.data());
      constexpr unsigned flags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
      uint32_t family = 0;
      while (family<n && (!families[family].queueCount || (families[family].queueFlags & flags) != flags)) ++family;
      if (family == n) { message += "，无图形和计算共用队列"; continue; }
      float priority = 1;
      VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
      queue.queueFamilyIndex = family;
      queue.queueCount = 1;
      queue.pQueuePriorities = &priority;
      VkDeviceCreateInfo desc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
      desc.queueCreateInfoCount = 1;
      desc.pQueueCreateInfos = &queue;
      if (sync2) {
        desc.pNext = &sync;
        if (!core13) {
          desc.enabledExtensionCount = 1;
          desc.ppEnabledExtensionNames = &sync_extension;
        }
      }
      rc = vkCreateDevice(gpu, &desc, nullptr, &device);
      trace.record("vk12 createDevice=%d", int(rc));
      if (rc) { device = {}; message += "，创建设备失败（" + std::to_string(rc) + "）"; continue; }
#ifdef MINE_DECODER_CHECK
      if (for_decoder) {
        selected=gpu;
        queue_family=family;
        return message;
      }
#endif
      const bool commands = sync2 && sync_commands(core13, [&](const char* command) {
        return vkGetDeviceProcAddr(device,command)!=nullptr;
      }, [&](const char* command) {
        if (!first_missing) first_missing = command;
        trace.record("vk12 unavailable=%s",command);
      });
      bool verified = true;
#ifndef NDEBUG
      if (!core13) {
        verified = render_pass(get,instance,gpu,device,family,trace);
        trace.record("vk12 renderPassReadback=%d",int(verified));
        if (commands) {
          const bool readback=render_pass(get,instance,gpu,device,family,trace,{},true);
          trace.record("vk12 renderPassSync2Readback=%d",int(readback));
          verified = verified && readback;
        }
      }
#endif
      if (!extensions || !commands || !workgroup_limits(p.limits) || !basics) {
        incomplete = message + "，" + (first_missing ? std::string("缺少 ") + first_missing :
                                       "计算工作组上限不足") + "。重新导入镜像无法解决。详情见诊断日志。";
      } else if (!verified) {
        incomplete = message + "，渲染回读测试未通过。请导出诊断日志。";
      } else if (core13) {
        return message + "，基础设备已创建。完整图形功能将在启动桌面时检查。";
      } else {
        legacy = message + "，已通过基础检查。兼容路径会在启动时检查实际功能。";
      }
      close_device(device,nullptr);
      device = {};
    }
#undef MINE_VK_LOAD
    if (!legacy.empty()) return legacy;
    if (!incomplete.empty()) return incomplete;
    return message.empty() ? "未找到 Vulkan 设备" : message;
  }
};
}  // namespace mine::vulkan_check
