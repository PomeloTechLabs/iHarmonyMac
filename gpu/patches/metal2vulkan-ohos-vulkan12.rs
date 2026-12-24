//! Vulkan 1.2 equivalents of the device features and commands used by the runtime.
use ash::{vk, Device, Instance};
use std::ffi::{c_void, CStr};

macro_rules! promoted {
    ($( $field:ident, $ty:ident, $ext:path, [$($bit:ident),+] );+ $(;)?) => {
        #[derive(Default)]
        pub(crate) struct Promoted {
            $($field: vk::$ty<'static>,)+
        }

        impl Promoted {
            pub(crate) fn chain<'a>(
                &'a mut self, mut features: vk::PhysicalDeviceFeatures2<'a>,
                available: impl Fn(&CStr) -> bool,
            ) -> vk::PhysicalDeviceFeatures2<'a> {
                $(if available($ext) { features = features.push_next(&mut self.$field); })+
                features
            }

            // Only flags actually queried in the named extension get copied into the
            // normalized profile. The aggregate Vulkan 1.3 struct is never chained on 1.2.
            pub(crate) fn read(&self, flags: &mut vk::PhysicalDeviceVulkan13Features) {
                $($(flags.$bit = self.$field.$bit;)+)+
            }

            pub(crate) fn from_enabled(flags: &vk::PhysicalDeviceVulkan13Features) -> Self {
                let mut result = Self::default();
                $($(result.$field.$bit = flags.$bit;)+)+
                result
            }

            pub(crate) fn extensions(&self) -> impl Iterator<Item = &'static CStr> + '_ {
                [$(($ext, $(self.$field.$bit == vk::TRUE)||+),)+]
                    .into_iter().filter_map(|(name, enabled)| enabled.then_some(name))
            }
        }
    };
}

promoted! {
    sync, PhysicalDeviceSynchronization2Features, ash::khr::synchronization2::NAME, [synchronization2];
    rendering, PhysicalDeviceDynamicRenderingFeatures, ash::khr::dynamic_rendering::NAME, [dynamic_rendering];
    maintenance, PhysicalDeviceMaintenance4Features, ash::khr::maintenance4::NAME, [maintenance4];
    cache, PhysicalDevicePipelineCreationCacheControlFeatures, ash::ext::pipeline_creation_cache_control::NAME, [pipeline_creation_cache_control];
    subgroups, PhysicalDeviceSubgroupSizeControlFeatures, ash::ext::subgroup_size_control::NAME, [subgroup_size_control, compute_full_subgroups];
    robust, PhysicalDeviceImageRobustnessFeatures, ash::ext::image_robustness::NAME, [robust_image_access];
    demote, PhysicalDeviceShaderDemoteToHelperInvocationFeatures, ash::ext::shader_demote_to_helper_invocation::NAME, [shader_demote_to_helper_invocation];
    terminate, PhysicalDeviceShaderTerminateInvocationFeatures, ash::khr::shader_terminate_invocation::NAME, [shader_terminate_invocation];
    zero, PhysicalDeviceZeroInitializeWorkgroupMemoryFeatures, ash::khr::zero_initialize_workgroup_memory::NAME, [shader_zero_initialize_workgroup_memory];
}

// ash's Vulkan 1.3 method signatures match the extension aliases. Check
// every alias the selected profile can use before exposing its device.
const ALIASES: &[(&CStr, &CStr)] = &[
    (c"vkCmdPipelineBarrier2", c"vkCmdPipelineBarrier2KHR"),
    (c"vkCmdWriteTimestamp2", c"vkCmdWriteTimestamp2KHR"),
    (c"vkQueueSubmit2", c"vkQueueSubmit2KHR"),
];

const MAINTENANCE: &[(&CStr, &CStr)] = &[
    (c"vkGetDeviceBufferMemoryRequirements", c"vkGetDeviceBufferMemoryRequirementsKHR"),
    (c"vkGetDeviceImageMemoryRequirements", c"vkGetDeviceImageMemoryRequirementsKHR"),
];

const DYNAMIC_STATE: &[(&CStr, &CStr)] = &[
    (c"vkCmdSetCullMode", c"vkCmdSetCullModeEXT"),
    (c"vkCmdSetFrontFace", c"vkCmdSetFrontFaceEXT"),
    (c"vkCmdSetPrimitiveTopology", c"vkCmdSetPrimitiveTopologyEXT"),
    (c"vkCmdSetViewportWithCount", c"vkCmdSetViewportWithCountEXT"),
    (c"vkCmdSetScissorWithCount", c"vkCmdSetScissorWithCountEXT"),
    (c"vkCmdSetDepthTestEnable", c"vkCmdSetDepthTestEnableEXT"),
    (c"vkCmdSetDepthWriteEnable", c"vkCmdSetDepthWriteEnableEXT"),
    (c"vkCmdSetDepthCompareOp", c"vkCmdSetDepthCompareOpEXT"),
    (c"vkCmdSetStencilTestEnable", c"vkCmdSetStencilTestEnableEXT"),
    (c"vkCmdSetStencilOp", c"vkCmdSetStencilOpEXT"),
    (c"vkCmdSetRasterizerDiscardEnable", c"vkCmdSetRasterizerDiscardEnableEXT"),
    (c"vkCmdSetDepthBiasEnable", c"vkCmdSetDepthBiasEnableEXT"),
    (c"vkCmdSetPrimitiveRestartEnable", c"vkCmdSetPrimitiveRestartEnableEXT"),
];

const RENDERING: &[(&CStr, &CStr)] = &[
    (c"vkCmdBeginRendering", c"vkCmdBeginRenderingKHR"),
    (c"vkCmdEndRendering", c"vkCmdEndRenderingKHR"),
];

/// The caller owns a new live device with synchronization2. Other alias
/// groups are loaded only if the corresponding features were enabled.
pub(crate) unsafe fn load(
    instance: &Instance, device: &Device, dynamic_rendering: bool, dynamic_state: bool,
    maintenance4: bool,
) -> Result<Device, crate::Error> {
    let active = if dynamic_rendering { RENDERING } else { &[] };
    let state = if dynamic_state { DYNAMIC_STATE } else { &[] };
    let requirements = if maintenance4 { MAINTENANCE } else { &[] };
    let names = || ALIASES.iter().chain(active).chain(state).chain(requirements);
    let raw = device.handle();
    let resolve = |name: &CStr| unsafe { instance.get_device_proc_addr(raw, name.as_ptr()) };
    for &(_, extension) in names() {
        if resolve(extension).is_none() {
            return Err(crate::Error::vulkan("vkGetDeviceProcAddr")(
                vk::Result::ERROR_EXTENSION_NOT_PRESENT,
            ));
        }
    }
    Ok(unsafe {
        Device::load_with(
            |name| {
                let name = names().find(|(core, _)| *core == name)
                    .map_or(name, |(_, extension)| extension);
                resolve(name).map_or(std::ptr::null::<c_void>(), |function| {
                    function as *const () as *const c_void
                })
            },
            raw,
        )
    })
}

/// Read the native requirements without binding any memory. On drivers
/// without maintenance4, only the object exists during this query.
pub(crate) unsafe fn buffer_requirements(
    device: &Device, info: &vk::BufferCreateInfo<'_>, maintenance4: bool,
) -> Result<vk::MemoryRequirements, crate::Error> {
    if maintenance4 {
        let mut result = vk::MemoryRequirements2::default();
        let query = vk::DeviceBufferMemoryRequirements::default().create_info(info);
        unsafe { device.get_device_buffer_memory_requirements(&query, &mut result) };
        Ok(result.memory_requirements)
    } else {
        let buffer = unsafe { device.create_buffer(info, None) }
            .map_err(crate::Error::vulkan("vkCreateBuffer"))?;
        let result = unsafe { device.get_buffer_memory_requirements(buffer) };
        unsafe { device.destroy_buffer(buffer, None) };
        Ok(result)
    }
}

pub(crate) unsafe fn image_requirements(
    device: &Device, info: &vk::ImageCreateInfo<'_>, maintenance4: bool,
) -> Result<(vk::MemoryRequirements, bool), crate::Error> {
    let mut dedicated = vk::MemoryDedicatedRequirements::default();
    let mut result = vk::MemoryRequirements2::default().push_next(&mut dedicated);
    unsafe { image_requirements_into(device, info, maintenance4, &mut result)? };
    Ok((result.memory_requirements, dedicated.requires_dedicated_allocation == vk::TRUE))
}

pub(crate) unsafe fn image_requirements_into(
    device: &Device, info: &vk::ImageCreateInfo<'_>, maintenance4: bool,
    result: &mut vk::MemoryRequirements2<'_>,
) -> Result<(), crate::Error> {
    if maintenance4 {
        let query = vk::DeviceImageMemoryRequirements::default().create_info(info);
        unsafe { device.get_device_image_memory_requirements(&query, result) };
    } else {
        let image = unsafe { device.create_image(info, None) }
            .map_err(crate::Error::vulkan("vkCreateImage"))?;
        let query = vk::ImageMemoryRequirementsInfo2::default().image(image);
        unsafe {
            device.get_image_memory_requirements2(&query, result);
            device.destroy_image(image, None);
        }
    }
    Ok(())
}

pub(crate) unsafe fn format_features(
    instance: &Instance, physical: vk::PhysicalDevice, format: vk::Format, flags2: bool,
) -> (vk::FormatFeatureFlags2, vk::FormatFeatureFlags2) {
    if flags2 {
        let mut three = vk::FormatProperties3::default();
        let mut queried = vk::FormatProperties2::default().push_next(&mut three);
        unsafe { instance.get_physical_device_format_properties2(physical, format, &mut queried) };
        (three.linear_tiling_features, three.optimal_tiling_features)
    } else {
        let old = unsafe { instance.get_physical_device_format_properties(physical, format) };
        let extend = |bits: vk::FormatFeatureFlags| vk::FormatFeatureFlags2::from_raw(bits.as_raw().into());
        (extend(old.linear_tiling_features), extend(old.optimal_tiling_features))
    }
}
