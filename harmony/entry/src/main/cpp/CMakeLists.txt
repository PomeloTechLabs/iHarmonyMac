cmake_minimum_required(VERSION 3.22)
project(iharmony LANGUAGES C CXX ASM)
add_compile_definitions(MINE_TECH_PREVIEW=1)

get_filename_component(IDROID_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../../../.." ABSOLUTE)
add_subdirectory("${IDROID_ROOT}" "${CMAKE_CURRENT_BINARY_DIR}/ikernel")

add_library(iharmony SHARED ohos_entry.cpp "${IDROID_ROOT}/spikes/p0probe.c")
target_compile_features(iharmony PRIVATE cxx_std_20)
target_compile_options(iharmony PRIVATE -ffixed-x18)
target_include_directories(iharmony PRIVATE "${IDROID_ROOT}/kernel")
target_link_libraries(iharmony PRIVATE ikernel ace_napi.z child_process hilog_ndk.z ohcrypto deviceinfo_ndk.z time_service_ndk)

add_library(iharmony_speaker SHARED mac_speaker.cpp)
target_compile_features(iharmony_speaker PRIVATE cxx_std_20)
target_compile_options(iharmony_speaker PRIVATE -ffixed-x18 -fvisibility=hidden)
target_include_directories(iharmony_speaker PRIVATE "${IDROID_ROOT}/kernel")
target_link_libraries(iharmony_speaker PRIVATE hilog_ndk.z ohaudio)
add_library(iharmony_runtime SHARED ohos_entry.cpp "${IDROID_ROOT}/spikes/p0probe.c")
target_compile_definitions(iharmony_runtime PRIVATE MINE_RUNTIME_CHILD)
target_compile_features(iharmony_runtime PRIVATE cxx_std_20)
target_compile_options(iharmony_runtime PRIVATE -ffixed-x18)
target_include_directories(iharmony_runtime PRIVATE "${IDROID_ROOT}/kernel")
target_link_libraries(iharmony_runtime PRIVATE ikernel hilog_ndk.z ohcrypto deviceinfo_ndk.z time_service_ndk)
add_dependencies(iharmony iharmony_speaker iharmony_runtime)

set(REIMS_DIST "${IDROID_ROOT}/build/gpu-ohos")
if(EXISTS "${REIMS_DIST}/libreims_vgpu.so")
  add_library(reims_vgpu SHARED IMPORTED)
  set_target_properties(reims_vgpu PROPERTIES
    IMPORTED_LOCATION "${REIMS_DIST}/libreims_vgpu.so")
  add_library(iharmony_gpu SHARED "${IDROID_ROOT}/gpu/host/gpu-host.cpp")
  target_compile_features(iharmony_gpu PRIVATE cxx_std_20)
  # NV12 conversion runs synchronously on the presentation path.
  target_compile_options(iharmony_gpu PRIVATE "$<$<CONFIG:Debug>:-O2>")
  target_include_directories(iharmony_gpu PRIVATE "${IDROID_ROOT}/kernel" "${REIMS_DIST}/include")
  target_link_libraries(iharmony_gpu PRIVATE reims_vgpu hilog_ndk.z native_window)
endif()

if(EXISTS "${REIMS_DIST}/libiharmony_vulkan_smoke.so")
  add_library(iharmony_vulkan_smoke SHARED IMPORTED)
  set_target_properties(iharmony_vulkan_smoke PROPERTIES
    IMPORTED_LOCATION "${REIMS_DIST}/libiharmony_vulkan_smoke.so")
  target_link_libraries(iharmony PRIVATE iharmony_vulkan_smoke)
  target_compile_definitions(iharmony PRIVATE IHARMONY_VULKAN_SMOKE)
endif()

# Keep the per-frame pixel conversion optimized in debug HAPs.
set_property(SOURCE "${IDROID_ROOT}/kernel/hostlink.cpp" TARGET_DIRECTORY ikernel
  APPEND PROPERTY COMPILE_OPTIONS $<$<CONFIG:Debug>:-O2>)
