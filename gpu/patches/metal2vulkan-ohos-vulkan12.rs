//! Vulkan 1.2 equivalents of the device features and commands used by the runtime.
use ash::{vk, Device, Instance};
use std::collections::{HashMap, VecDeque};
use std::ffi::{c_void, CStr};
use std::sync::{Mutex, PoisonError};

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

const IMAGE_REQ_CACHE_LIMIT: usize = 256;

#[derive(Clone, PartialEq, Eq, Hash)]
struct ImageReqKey {
    flags: u32,
    image_type: i32,
    format: i32,
    extent: [u32; 3],
    mip_levels: u32,
    array_layers: u32,
    samples: u32,
    tiling: i32,
    usage: u32,
    sharing_mode: i32,
    view_formats: Vec<i32>,
}

impl ImageReqKey {
    fn from_info(info: &vk::ImageCreateInfo<'_>, view_formats: &[vk::Format]) -> Self {
        Self {
            flags: info.flags.as_raw(),
            image_type: info.image_type.as_raw(),
            format: info.format.as_raw(),
            extent: [info.extent.width, info.extent.height, info.extent.depth],
            mip_levels: info.mip_levels,
            array_layers: info.array_layers,
            samples: info.samples.as_raw(),
            tiling: info.tiling.as_raw(),
            usage: info.usage.as_raw(),
            sharing_mode: info.sharing_mode.as_raw(),
            view_formats: view_formats.iter().map(|f| f.as_raw()).collect(),
        }
    }
}

#[derive(Default)]
struct ImageReqEntries {
    map: HashMap<ImageReqKey, (vk::MemoryRequirements, bool)>,
    order: VecDeque<ImageReqKey>,
}

/// Bounded cache of fallback `vkCreateImage` memory-requirement queries on drivers
/// without `VK_KHR_maintenance4`.
#[derive(Default)]
pub(crate) struct ImageReqCache {
    inner: Mutex<ImageReqEntries>,
}

impl ImageReqCache {
    fn get(&self, key: &ImageReqKey) -> Option<(vk::MemoryRequirements, bool)> {
        let inner = self.inner.lock().unwrap_or_else(PoisonError::into_inner);
        inner.map.get(key).copied()
    }

    fn insert(&self, key: ImageReqKey, value: (vk::MemoryRequirements, bool)) {
        let mut inner = self.inner.lock().unwrap_or_else(PoisonError::into_inner);
        if inner.map.contains_key(&key) {
            return;
        }
        while inner.order.len() >= IMAGE_REQ_CACHE_LIMIT {
            if let Some(oldest) = inner.order.pop_front() {
                inner.map.remove(&oldest);
            }
        }
        inner.order.push_back(key.clone());
        inner.map.insert(key, value);
    }
}

/// Cached variant of [`image_requirements`] for callers whose `p_next` carries at most
/// `VkImageFormatListCreateInfo` matching `view_formats`. Bypassed when `maintenance4` is active.
pub(crate) unsafe fn image_requirements_cached(
    device: &Device,
    info: &vk::ImageCreateInfo<'_>,
    view_formats: &[vk::Format],
    maintenance4: bool,
    cache: &ImageReqCache,
) -> Result<(vk::MemoryRequirements, bool), crate::Error> {
    if maintenance4 {
        return unsafe { image_requirements(device, info, true) };
    }
    let key = ImageReqKey::from_info(info, view_formats);
    if let Some(hit) = cache.get(&key) {
        return Ok(hit);
    }
    let value = unsafe { image_requirements(device, info, false)? };
    cache.insert(key, value);
    Ok(value)
}

#[cfg(test)]
#[test]
fn image_req_cache_distinguishes_view_formats_and_bounds_entries() {
    let cache = ImageReqCache::default();
    let info = vk::ImageCreateInfo::default()
        .image_type(vk::ImageType::TYPE_2D)
        .format(vk::Format::R8G8B8A8_UNORM)
        .extent(vk::Extent3D { width: 64, height: 64, depth: 1 })
        .mip_levels(1)
        .array_layers(1)
        .samples(vk::SampleCountFlags::TYPE_1);
    let k1 = ImageReqKey::from_info(&info, &[]);
    let k2 = ImageReqKey::from_info(&info, &[vk::Format::R8G8B8A8_SRGB]);
    let v1 = (vk::MemoryRequirements { size: 16384, alignment: 4096, memory_type_bits: 1 }, false);
    let v2 = (vk::MemoryRequirements { size: 32768, alignment: 4096, memory_type_bits: 3 }, true);
    cache.insert(k1.clone(), v1);
    cache.insert(k2.clone(), v2);
    assert_eq!(cache.get(&k1).map(|(r, d)| (r.size, d)), Some((16384, false)));
    assert_eq!(cache.get(&k2).map(|(r, d)| (r.size, d)), Some((32768, true)));
    for i in 0..(IMAGE_REQ_CACHE_LIMIT as u32 + 16) {
        let varied = info.extent(vk::Extent3D { width: 64 + i, height: 64, depth: 1 });
        cache.insert(ImageReqKey::from_info(&varied, &[]), v1);
    }
    let inner = cache.inner.lock().unwrap();
    assert_eq!(inner.map.len(), IMAGE_REQ_CACHE_LIMIT);
    assert_eq!(inner.order.len(), IMAGE_REQ_CACHE_LIMIT);
    assert!(!inner.map.contains_key(&k1));
}

const BUFFER_REQ_CACHE_LIMIT: usize = 64;

#[derive(Clone, Copy, PartialEq, Eq, Hash)]
struct BufferReqKey {
    flags: u32,
    size: u64,
    usage: u32,
    sharing_mode: i32,
    external_handles: u32,
}

#[derive(Default)]
struct BufferReqEntries {
    map: HashMap<BufferReqKey, vk::MemoryRequirements>,
    order: VecDeque<BufferReqKey>,
}

/// Bounded cache of fallback `vkCreateBuffer` memory-requirement queries on drivers
/// without `VK_KHR_maintenance4`.
#[derive(Default)]
pub(crate) struct BufferReqCache {
    inner: Mutex<BufferReqEntries>,
}

impl BufferReqCache {
    fn get(&self, key: &BufferReqKey) -> Option<vk::MemoryRequirements> {
        let inner = self.inner.lock().unwrap_or_else(PoisonError::into_inner);
        inner.map.get(key).copied()
    }

    fn insert(&self, key: BufferReqKey, value: vk::MemoryRequirements) {
        let mut inner = self.inner.lock().unwrap_or_else(PoisonError::into_inner);
        if inner.map.contains_key(&key) {
            return;
        }
        while inner.order.len() >= BUFFER_REQ_CACHE_LIMIT {
            if let Some(oldest) = inner.order.pop_front() {
                inner.map.remove(&oldest);
            }
        }
        inner.order.push_back(key);
        inner.map.insert(key, value);
    }
}

/// Cached variant of [`buffer_requirements`] for callers whose `p_next` carries at most
/// `VkExternalMemoryBufferCreateInfo` matching `external_handles`. Bypassed under `maintenance4`.
pub(crate) unsafe fn buffer_requirements_cached(
    device: &Device,
    info: &vk::BufferCreateInfo<'_>,
    external_handles: vk::ExternalMemoryHandleTypeFlags,
    maintenance4: bool,
    cache: &BufferReqCache,
) -> Result<vk::MemoryRequirements, crate::Error> {
    if maintenance4 {
        return unsafe { buffer_requirements(device, info, true) };
    }
    let key = BufferReqKey {
        flags: info.flags.as_raw(),
        size: info.size,
        usage: info.usage.as_raw(),
        sharing_mode: info.sharing_mode.as_raw(),
        external_handles: external_handles.as_raw(),
    };
    if let Some(hit) = cache.get(&key) {
        return Ok(hit);
    }
    let value = unsafe { buffer_requirements(device, info, false)? };
    cache.insert(key, value);
    Ok(value)
}

#[cfg(test)]
#[test]
fn buffer_req_cache_distinguishes_external_handles_and_bounds_entries() {
    let cache = BufferReqCache::default();
    let k1 = BufferReqKey { flags: 0, size: 4096, usage: 1, sharing_mode: 0, external_handles: 0 };
    let k2 = BufferReqKey { flags: 0, size: 4096, usage: 1, sharing_mode: 0, external_handles: 1 };
    let v1 = vk::MemoryRequirements { size: 4096, alignment: 256, memory_type_bits: 1 };
    let v2 = vk::MemoryRequirements { size: 4096, alignment: 4096, memory_type_bits: 3 };
    cache.insert(k1, v1);
    cache.insert(k2, v2);
    assert_eq!(cache.get(&k1).map(|r| r.alignment), Some(256));
    assert_eq!(cache.get(&k2).map(|r| r.alignment), Some(4096));
    for i in 0..(BUFFER_REQ_CACHE_LIMIT as u64 + 8) {
        cache.insert(BufferReqKey { size: 8192 + i * 4096, ..k1 }, v1);
    }
    let inner = cache.inner.lock().unwrap();
    assert_eq!(inner.map.len(), BUFFER_REQ_CACHE_LIMIT);
    assert!(!inner.map.contains_key(&k1));
}
