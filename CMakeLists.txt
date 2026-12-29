# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.22)
project(idroid LANGUAGES C CXX ASM)

# HarmonyOS builds link iKernel into both ARM64 entry libraries.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_compile_options(-Wall -Wextra -Wno-unused-parameter -fno-exceptions -fno-rtti
                    -fno-stack-protector -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0)

set(IKERNEL_SOURCES
  kernel/main.cpp
  kernel/host_memory.cpp
  kernel/log.cpp
  kernel/darwin.cpp
  kernel/vm.cpp
  kernel/loader.cpp
  kernel/commpage.cpp
  kernel/path.cpp
  kernel/system_jobs.cpp
  kernel/fsevents_device.cpp
  kernel/audit_device.cpp
  kernel/setup_disk.cpp
  kernel/signals.cpp
  kernel/isa_compat.cpp
  kernel/entry.S
  kernel/trap.cpp
  kernel/bsd.cpp
  kernel/bsd_sysctl.cpp
  kernel/route_iflist.cpp
  src/bridge/ifaddrs.cpp
  kernel/bsd_proc.cpp
  kernel/bsd_fs.cpp
  kernel/bsd_net.cpp
  kernel/bsd_misc.cpp
  kernel/codesign.cpp
  kernel/image_cdhash.c
  src/frameworks/Security/CodeSignature.c
  src/system/common_sha.c
  kernel/mach.cpp
  kernel/mig.cpp
  kernel/ipc.cpp
  kernel/iosurface.cpp
  kernel/gpu.cpp
  kernel/shm.cpp
  kernel/sysv_sem.cpp
  kernel/sysv_shm.cpp
  kernel/proc.cpp
  kernel/memobj.cpp
  kernel/iokit.cpp
  kernel/hostlink.cpp
  kernel/threads.cpp
  kernel/kevent.cpp
)
if(CMAKE_SYSTEM_NAME STREQUAL "OHOS")
  # Keep debug diagnostics while optimizing guest syscall, IPC and VM hot paths.
  set_property(SOURCE kernel/path.cpp kernel/darwin.cpp kernel/bsd_fs.cpp kernel/loader.cpp
      kernel/bsd.cpp kernel/bsd_sysctl.cpp kernel/bsd_net.cpp kernel/bsd_proc.cpp
      kernel/bsd_misc.cpp kernel/proc.cpp kernel/trap.cpp kernel/vm.cpp kernel/memobj.cpp
      kernel/mach.cpp kernel/mig.cpp kernel/ipc.cpp kernel/kevent.cpp kernel/shm.cpp
      kernel/sysv_sem.cpp kernel/sysv_shm.cpp
      kernel/host_memory.cpp kernel/threads.cpp kernel/gpu.cpp kernel/iosurface.cpp
      kernel/iokit.cpp kernel/commpage.cpp kernel/log.cpp
      APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:Debug>:-O2>")
  # Hot host thread state is accessed on entry and during signal dispatch.
  # Use OHOS ELF TLS for these small, trivially initialized fields. Leave
  # large per-thread mapping buffers on the toolchain's lazy allocation path.
  option(MINE_OHOS_NATIVE_THREAD_STATE "Use ELF TLS for small kernel thread fields" ON)
  if(MINE_OHOS_NATIVE_THREAD_STATE)
    set_property(SOURCE kernel/signals.cpp kernel/threads.cpp kernel/trap.cpp
        kernel/ipc.cpp kernel/kevent.cpp kernel/iokit.cpp kernel/bsd_misc.cpp kernel/proc.cpp
        APPEND PROPERTY COMPILE_OPTIONS -fno-emulated-tls)
  endif()
  add_library(ikernel STATIC ${IKERNEL_SOURCES})
  option(MINE_ACCOUNT_WAITS "Sample numeric account service waits in a local diagnostic build" OFF)
  if(MINE_ACCOUNT_WAITS)
    target_compile_definitions(ikernel PRIVATE MINE_ACCOUNT_WAITS=1)
  endif()
  option(MINE_DESKTOP_PROBE "Sample Settings and WebKit service lookups and NECP actions" OFF)
  if(MINE_DESKTOP_PROBE)
    target_compile_definitions(ikernel PRIVATE MINE_DESKTOP_PROBE=1)
  endif()
  option(MINE_UPDATE_LOOKUP_TRIAL "One imported desktop boot with the native softwareupdated Mach service" OFF)
  if(MINE_UPDATE_LOOKUP_TRIAL)
    if(NOT MINE_DESKTOP_PROBE OR MINE_TRIAL_XPC)
      message(FATAL_ERROR "The one-boot update lookup trial requires the desktop probe and stock XPC cache")
    endif()
    target_compile_definitions(ikernel PUBLIC MINE_UPDATE_LOOKUP_TRIAL=1)
  endif()
  set_target_properties(ikernel PROPERTIES POSITION_INDEPENDENT_CODE ON)
  target_compile_options(ikernel PRIVATE -ffixed-x18)
else()
  add_executable(ikernel ${IKERNEL_SOURCES})
  target_link_options(ikernel PRIVATE -static)
endif()
target_include_directories(ikernel PRIVATE kernel)
set_property(SOURCE kernel/image_cdhash.c src/system/common_sha.c
             APPEND PROPERTY INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/sdk/include")
set_property(SOURCE src/system/common_sha.c APPEND PROPERTY COMPILE_OPTIONS -O2)
set_property(SOURCE src/bridge/ifaddrs.cpp APPEND PROPERTY COMPILE_OPTIONS -fexceptions)
