// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <vulkan/vulkan.h>
#include <cstring>
#include <span>
#include "mac_diagnostics.h"
#include "mac_vulkan_legacy_shader.h"

namespace mine::vulkan_check {
template<typename F> struct Cleanup {
  F release;
  explicit Cleanup(F fn) : release(fn) {}
  Cleanup(const Cleanup&) = delete;
  ~Cleanup() { release(); }
};

// Exercise the legacy rendering path on 1.2 drivers without dynamic rendering.
// No surface, guest image, Metal descriptors or 1.3 entry points.
// Invoked only on the debug build's image preparation worker.
inline bool render_pass(PFN_vkGetInstanceProcAddr get, VkInstance instance, VkPhysicalDevice gpu,
                        VkDevice dev, uint32_t family, diagnostics::Events& trace,
                        std::span<const uint8_t> frame = {}, bool sync2 = false) {
#define VK12_LOAD(name) \
  auto name = reinterpret_cast<PFN_##name>(get(instance, #name)); \
  if (!name) { trace.record("vk12 unavailable=%s", #name); return false; }
#define VK12_TRY(name, ...) do { \
    const VkResult result = name(__VA_ARGS__); \
    if (result != VK_SUCCESS) { trace.record("vk12 call=%s result=%d", #name, int(result)); return false; } \
  } while (0)
  VK12_LOAD(vkGetPhysicalDeviceMemoryProperties)
  VK12_LOAD(vkGetDeviceQueue)
  VK12_LOAD(vkCreateImage)
  VK12_LOAD(vkDestroyImage)
  VK12_LOAD(vkGetImageMemoryRequirements)
  VK12_LOAD(vkCreateBuffer)
  VK12_LOAD(vkDestroyBuffer)
  VK12_LOAD(vkGetBufferMemoryRequirements)
  VK12_LOAD(vkAllocateMemory)
  VK12_LOAD(vkFreeMemory)
  VK12_LOAD(vkBindImageMemory)
  VK12_LOAD(vkBindBufferMemory)
  VK12_LOAD(vkCreateImageView)
  VK12_LOAD(vkDestroyImageView)
  VK12_LOAD(vkCreateRenderPass)
  VK12_LOAD(vkDestroyRenderPass)
  VK12_LOAD(vkCreateFramebuffer)
  VK12_LOAD(vkDestroyFramebuffer)
  VK12_LOAD(vkCreateCommandPool)
  VK12_LOAD(vkDestroyCommandPool)
  VK12_LOAD(vkAllocateCommandBuffers)
  VK12_LOAD(vkBeginCommandBuffer)
  VK12_LOAD(vkCmdBeginRenderPass)
  VK12_LOAD(vkCmdEndRenderPass)
  VK12_LOAD(vkCmdCopyImageToBuffer)
  VK12_LOAD(vkCmdCopyBufferToImage)
  VK12_LOAD(vkCmdPipelineBarrier)
  VK12_LOAD(vkEndCommandBuffer)
  VK12_LOAD(vkCreateFence)
  VK12_LOAD(vkDestroyFence)
  VK12_LOAD(vkQueueSubmit)
  VK12_LOAD(vkWaitForFences)
  VK12_LOAD(vkDeviceWaitIdle)
  VK12_LOAD(vkMapMemory)
  VK12_LOAD(vkUnmapMemory)
  VK12_LOAD(vkInvalidateMappedMemoryRanges)
  VK12_LOAD(vkFlushMappedMemoryRanges)
  PFN_vkCmdPipelineBarrier2KHR pipeline_barrier2 = nullptr;
  PFN_vkQueueSubmit2KHR queue_submit2 = nullptr;
  if (sync2) {
    VK12_LOAD(vkGetDeviceProcAddr)
    pipeline_barrier2 = reinterpret_cast<PFN_vkCmdPipelineBarrier2KHR>(
        vkGetDeviceProcAddr(dev, "vkCmdPipelineBarrier2KHR"));
    queue_submit2 = reinterpret_cast<PFN_vkQueueSubmit2KHR>(vkGetDeviceProcAddr(dev, "vkQueueSubmit2KHR"));
    if (!pipeline_barrier2 || !queue_submit2) return false;
  }

  // Only the separate decoder fixture supplies a picture. Normal debug
  // preflight clears an 8x8 attachment with no media or guest dependencies.
  const bool upload=!frame.empty();
  if (sync2 && upload) return false;
  const uint32_t width=upload ? 320 : 8, height=upload ? 180 : 8;
  const uint32_t bytes=width*height*4;
  if (upload && frame.size()!=bytes) return false;
  constexpr VkFormat format=VK_FORMAT_R8G8B8A8_UNORM;
  VkPhysicalDeviceMemoryProperties memory{};
  vkGetPhysicalDeviceMemoryProperties(gpu, &memory);
  auto allocate = [&](VkMemoryRequirements req, VkMemoryPropertyFlags flags, VkDeviceMemory& out) {
    VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    info.allocationSize=req.size;
    for (uint32_t i=0; i<memory.memoryTypeCount; ++i) {
      if (!(req.memoryTypeBits & (1u<<i)) || (memory.memoryTypes[i].propertyFlags & flags)!=flags) continue;
      info.memoryTypeIndex=i;
      VkDeviceMemory mem{};
      VK12_TRY(vkAllocateMemory,dev,&info,nullptr,&mem);
      out=mem;
      return true;
    }
    return false;
  };

  VkDeviceMemory pixels{}, staging{};
  Cleanup release_memory{[&] {
    if (pixels) vkFreeMemory(dev,pixels,nullptr);
    if (staging) vkFreeMemory(dev,staging,nullptr);
  }};
  VkImageCreateInfo im{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
  im.imageType=VK_IMAGE_TYPE_2D;
  im.format=format;
  im.extent={width,height,1};
  im.mipLevels=im.arrayLayers=1;
  im.samples=VK_SAMPLE_COUNT_1_BIT;
  im.tiling=VK_IMAGE_TILING_OPTIMAL;
  im.usage=VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  if (upload) im.usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  VkImage image{};
  VK12_TRY(vkCreateImage,dev,&im,nullptr,&image);
  Cleanup release_image{[&]{ vkDestroyImage(dev,image,nullptr); }};
  VkMemoryRequirements req{};
  vkGetImageMemoryRequirements(dev,image,&req);
  if (!allocate(req,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,pixels)) return false;
  VK12_TRY(vkBindImageMemory,dev,image,pixels,0);

  VkBufferCreateInfo buf{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
  buf.size=upload ? bytes*2 : bytes;
  buf.usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  if (upload) buf.usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  VkBuffer buffer{};
  VK12_TRY(vkCreateBuffer,dev,&buf,nullptr,&buffer);
  Cleanup release_buffer{[&]{ vkDestroyBuffer(dev,buffer,nullptr); }};
  vkGetBufferMemoryRequirements(dev,buffer,&req);
  if (!allocate(req,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,staging)) return false;
  VK12_TRY(vkBindBufferMemory,dev,buffer,staging,0);
  void* mapped=nullptr;
  VK12_TRY(vkMapMemory,dev,staging,0,VK_WHOLE_SIZE,0,&mapped);
  Cleanup unmap{[&]{ vkUnmapMemory(dev,staging); }};
  VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
  range.memory=staging;
  range.size=VK_WHOLE_SIZE;
  if (upload) {
    // Non-overlapping upload/readback regions. Poison the latter so a
    // missing copy cannot pass by re-reading the original frame.
    std::memcpy(mapped,frame.data(),bytes);
    std::memset(static_cast<uint8_t*>(mapped)+bytes,0,bytes);
    VK12_TRY(vkFlushMappedMemoryRanges,dev,1,&range);
  }

  VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
  view_info.image=image;
  view_info.viewType=VK_IMAGE_VIEW_TYPE_2D;
  view_info.format=format;
  view_info.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
  VkImageView view{};
  VK12_TRY(vkCreateImageView,dev,&view_info,nullptr,&view);
  Cleanup release_view{[&]{ vkDestroyImageView(dev,view,nullptr); }};

  VkAttachmentDescription attachment{};
  attachment.format=format;
  attachment.samples=VK_SAMPLE_COUNT_1_BIT;
  attachment.loadOp=VK_ATTACHMENT_LOAD_OP_CLEAR;
  attachment.storeOp=VK_ATTACHMENT_STORE_OP_STORE;
  attachment.stencilLoadOp=VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  attachment.stencilStoreOp=VK_ATTACHMENT_STORE_OP_DONT_CARE;
  attachment.initialLayout=VK_IMAGE_LAYOUT_UNDEFINED;
  attachment.finalLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  VkAttachmentReference color{0,VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sub{};
  sub.pipelineBindPoint=VK_PIPELINE_BIND_POINT_GRAPHICS;
  sub.colorAttachmentCount=1;
  sub.pColorAttachments=&color;
  VkSubpassDependency dep{0,VK_SUBPASS_EXTERNAL,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,VK_ACCESS_TRANSFER_READ_BIT,0};
  VkRenderPassCreateInfo pass_info{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
  pass_info.attachmentCount=pass_info.subpassCount=pass_info.dependencyCount=1;
  pass_info.pAttachments=&attachment;
  pass_info.pSubpasses=&sub;
  pass_info.pDependencies=&dep;
  VkRenderPass pass{};
  VK12_TRY(vkCreateRenderPass,dev,&pass_info,nullptr,&pass);
  Cleanup release_pass{[&]{ vkDestroyRenderPass(dev,pass,nullptr); }};
  VkFramebufferCreateInfo fb_info{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
  fb_info.renderPass=pass;
  fb_info.attachmentCount=1;
  fb_info.pAttachments=&view;
  fb_info.width=width;
  fb_info.height=height;
  fb_info.layers=1;
  VkFramebuffer fb{};
  VK12_TRY(vkCreateFramebuffer,dev,&fb_info,nullptr,&fb);
  Cleanup release_frame{[&]{ vkDestroyFramebuffer(dev,fb,nullptr); }};

  VkPipeline pipeline{};
  VkPipelineLayout layout{};
  VkShaderModule modules[2]{};
  VK12_LOAD(vkDestroyPipeline)
  VK12_LOAD(vkDestroyPipelineLayout)
  VK12_LOAD(vkDestroyShaderModule)
  Cleanup release_pipeline{[&] {
    if (pipeline) vkDestroyPipeline(dev,pipeline,nullptr);
    if (layout) vkDestroyPipelineLayout(dev,layout,nullptr);
    for (VkShaderModule module:modules) if (module) vkDestroyShaderModule(dev,module,nullptr);
  }};
  if (sync2) {
    VK12_LOAD(vkCreateShaderModule)
    VK12_LOAD(vkCreatePipelineLayout)
    VK12_LOAD(vkCreateGraphicsPipelines)
    VkPipelineShaderStageCreateInfo stages[2]{};
    const std::span<const uint32_t> code[] = {legacy_vertex,legacy_fragment};
    constexpr VkShaderStageFlagBits types[] = {VK_SHADER_STAGE_VERTEX_BIT,VK_SHADER_STAGE_FRAGMENT_BIT};
    for (unsigned i=0; i<2; ++i) {
      VkShaderModuleCreateInfo module{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      module.codeSize=code[i].size_bytes();
      module.pCode=code[i].data();
      VK12_TRY(vkCreateShaderModule,dev,&module,nullptr,&modules[i]);
      stages[i]={VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
      stages[i].stage=types[i];
      stages[i].module=modules[i];
      stages[i].pName="main";
    }
    const VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    VK12_TRY(vkCreatePipelineLayout,dev,&layout_info,nullptr,&layout);
    const VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology=VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    const VkViewport view_port{0,0,float(width),float(height),0,1};
    const VkRect2D scissor{{2,2},{4,4}};
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount=viewport.scissorCount=1;
    viewport.pViewports=&view_port;
    viewport.pScissors=&scissor;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.polygonMode=VK_POLYGON_MODE_FILL;
    raster.lineWidth=1;
    VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples=VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState write_rgba{};
    write_rgba.colorWriteMask=VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                              VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount=1;
    blend.pAttachments=&write_rgba;
    VkGraphicsPipelineCreateInfo graphics{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    graphics.stageCount=2;
    graphics.pStages=stages;
    graphics.pVertexInputState=&input;
    graphics.pInputAssemblyState=&assembly;
    graphics.pViewportState=&viewport;
    graphics.pRasterizationState=&raster;
    graphics.pMultisampleState=&multisample;
    graphics.pColorBlendState=&blend;
    graphics.layout=layout;
    graphics.renderPass=pass;
    VK12_TRY(vkCreateGraphicsPipelines,dev,VK_NULL_HANDLE,1,&graphics,nullptr,&pipeline);
  }
  VK12_LOAD(vkCmdBindPipeline)
  VK12_LOAD(vkCmdDraw)

  VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
  pool_info.queueFamilyIndex=family;
  VkCommandPool pool{};
  VK12_TRY(vkCreateCommandPool,dev,&pool_info,nullptr,&pool);
  Cleanup release_pool{[&]{ vkDestroyCommandPool(dev,pool,nullptr); }};
  VkCommandBufferAllocateInfo cmd_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
  cmd_info.commandPool=pool;
  cmd_info.commandBufferCount=1;
  VkCommandBuffer cmd{};
  VK12_TRY(vkAllocateCommandBuffers,dev,&cmd_info,&cmd);
  VkCommandBufferBeginInfo start{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
  start.flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  VK12_TRY(vkBeginCommandBuffer,cmd,&start);
  VkClearValue clear{};
  clear.color.float32[0]=clear.color.float32[2]=clear.color.float32[3]=1.0f;
  VkRenderPassBeginInfo begin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
  begin.renderPass=pass;
  begin.framebuffer=fb;
  begin.renderArea.extent={width,height};
  begin.clearValueCount=1;
  begin.pClearValues=&clear;
  vkCmdBeginRenderPass(cmd,&begin,VK_SUBPASS_CONTENTS_INLINE);
  if (pipeline) {
    vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_GRAPHICS,pipeline);
    vkCmdDraw(cmd,3,1,0,0);
  }
  vkCmdEndRenderPass(cmd);
  VkBufferImageCopy copy{};
  copy.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
  copy.imageExtent=im.extent;
  if (upload) {
    VkImageMemoryBarrier move{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    move.srcQueueFamilyIndex=move.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
    move.image=image;
    move.subresourceRange=view_info.subresourceRange;
    move.oldLayout=attachment.finalLayout;
    move.newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    move.srcAccessMask=VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    move.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&move);
    vkCmdCopyBufferToImage(cmd,buffer,image,move.newLayout,1,&copy);
    move.oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    move.newLayout=attachment.finalLayout;
    move.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
    move.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0,0,nullptr,0,nullptr,1,&move);
    copy.bufferOffset=bytes;
  }
  vkCmdCopyImageToBuffer(cmd,image,attachment.finalLayout,buffer,1,&copy);
  if (sync2) {
    VkMemoryBarrier2KHR barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2_KHR};
    barrier.srcStageMask=VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR;
    barrier.srcAccessMask=VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR;
    barrier.dstStageMask=VK_PIPELINE_STAGE_2_HOST_BIT_KHR;
    barrier.dstAccessMask=VK_ACCESS_2_HOST_READ_BIT_KHR;
    VkDependencyInfoKHR dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
    dependency.memoryBarrierCount=1;
    dependency.pMemoryBarriers=&barrier;
    pipeline_barrier2(cmd,&dependency);
  } else {
    VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    barrier.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,
                         1,&barrier,0,nullptr,0,nullptr);
  }
  VK12_TRY(vkEndCommandBuffer,cmd);
  VkQueue queue{};
  vkGetDeviceQueue(dev,family,0,&queue);
  VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
  VkFence fence{};
  VK12_TRY(vkCreateFence,dev,&fence_info,nullptr,&fence);
  Cleanup release_fence{[&]{ vkDestroyFence(dev,fence,nullptr); }};
  if (sync2) {
    VkCommandBufferSubmitInfoKHR buffer_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO_KHR};
    buffer_info.commandBuffer=cmd;
    buffer_info.deviceMask=1;
    VkSubmitInfo2KHR submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2_KHR};
    submit.commandBufferInfoCount=1;
    submit.pCommandBufferInfos=&buffer_info;
    const VkResult submitted=queue_submit2(queue,1,&submit,fence);
    if (submitted!=VK_SUCCESS) {
      trace.record("vk12 call=vkQueueSubmit2KHR result=%d",int(submitted));
      return false;
    }
  } else {
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount=1;
    submit.pCommandBuffers=&cmd;
    VK12_TRY(vkQueueSubmit,queue,1,&submit,fence);
  }
  const VkResult waited=vkWaitForFences(dev,1,&fence,VK_TRUE,2000000000ull);
  if (waited!=VK_SUCCESS) {
    trace.record("vk12 call=vkWaitForFences result=%d",int(waited));
    vkDeviceWaitIdle(dev); // Never release a pending command buffer.
    return false;
  }
  VK12_TRY(vkInvalidateMappedMemoryRanges,dev,1,&range);
  if (upload) return std::memcmp(static_cast<uint8_t*>(mapped)+bytes,frame.data(),bytes)==0;
  constexpr unsigned char rgba[]={255,0,255,255};
  constexpr unsigned char green[]={0,255,0,255};
  for (unsigned y=0;y<height;++y)
    for (unsigned x=0;x<width;++x) {
      const bool drawn=sync2 && x>=2 && x<6 && y>=2 && y<6;
      if (std::memcmp(static_cast<unsigned char*>(mapped)+4*(y*width+x),drawn ? green : rgba,4))
        return false;
    }
  return true;
#undef VK12_TRY
#undef VK12_LOAD
}
}  // namespace mine::vulkan_check
