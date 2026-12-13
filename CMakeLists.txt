# SPDX-License-Identifier: GPL-3.0-or-later

cmake_minimum_required(VERSION 3.22)
project(idroid LANGUAGES C CXX ASM)

# Android arm64 only: configure with the NDK toolchain (scripts/build.sh).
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
  kernel/proc.cpp
  kernel/memobj.cpp
  kernel/iokit.cpp
  kernel/hostlink.cpp
  kernel/threads.cpp
  kernel/kevent.cpp
)
if(CMAKE_SYSTEM_NAME STREQUAL "OHOS")
  # rootless-init walks the entire imported volume on every full macOS boot.
  set_property(SOURCE kernel/path.cpp kernel/darwin.cpp kernel/bsd_fs.cpp kernel/loader.cpp
      APPEND PROPERTY COMPILE_OPTIONS "$<$<CONFIG:Debug>:-O2>")
  add_library(ikernel STATIC ${IKERNEL_SOURCES})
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
