# Copyright (C) 2026 Intel Corporation

# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"),
# to deal in the Software without restriction, including without limitation
# the rights to use, copy, modify, merge, publish, distribute, sublicense,
# and/or sell copies of the Software, and to permit persons to whom
# the Software is furnished to do so, subject to the following conditions:

# The above copyright notice and this permission notice shall be included
# in all copies or substantial portions of the Software.

# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
# OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
# THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES
# OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
# ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE
# OR OTHER DEALINGS IN THE SOFTWARE.

# Linux (non-Windows) build configuration.
#
# - Compiles with GCC or Clang, force-including platform/linux/tsnc_posix_compat.h, which supplies
#   the MSVC secure-CRT / SAL extensions the SDK uses.
# - Direct3D 12 is provided by vkd3d-proton (a D3D12 implementation on top of Vulkan) built as a
#   native Linux library. scripts/linux/setup_deps.sh builds it into external/linux/vkd3d-proton.
# - platform/linux/include provides <d3d12.h>, <dxgi1_6.h>, <pix.h> and <agility/include/d3d12.h>.

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# GNU extensions are required: vkd3d-proton's __uuidof emulation uses typeof().
set(CMAKE_CXX_EXTENSIONS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

set(TSNC_LINUX_PLATFORM_DIR "${CMAKE_SOURCE_DIR}/platform/linux")

add_compile_options(
    "SHELL:-include ${TSNC_LINUX_PLATFORM_DIR}/tsnc_posix_compat.h"
    -Wno-unknown-pragmas
    -Wno-multichar
    -fno-strict-aliasing
    # MSVC accepts narrowing conversions inside brace initializers; GCC rejects them by default.
    $<$<COMPILE_LANGUAGE:CXX>:-Wno-narrowing>
)

# Must precede external/ so that <agility/include/d3d12.h> resolves to the Linux wrapper.
include_directories(BEFORE "${TSNC_LINUX_PLATFORM_DIR}/include")

find_package(Threads REQUIRED)
find_package(Vulkan REQUIRED)

set(TSNC_VKD3D_PROTON_DIR "${CMAKE_SOURCE_DIR}/external/linux/vkd3d-proton"
    CACHE PATH "Install prefix of a native (Linux) vkd3d-proton build"
)

find_path(
    TSNC_VKD3D_PROTON_INCLUDE_DIR vkd3d_d3d12.h
    PATHS "${TSNC_VKD3D_PROTON_DIR}/include/vkd3d-proton" "${TSNC_VKD3D_PROTON_DIR}/include"
    NO_DEFAULT_PATH
)
find_library(
    TSNC_VKD3D_PROTON_D3D12_LIBRARY
    NAMES vkd3d-proton-d3d12
    PATHS "${TSNC_VKD3D_PROTON_DIR}/lib" "${TSNC_VKD3D_PROTON_DIR}/lib64"
          "${TSNC_VKD3D_PROTON_DIR}/lib/x86_64-linux-gnu"
    NO_DEFAULT_PATH
)
if(NOT TSNC_VKD3D_PROTON_INCLUDE_DIR OR NOT TSNC_VKD3D_PROTON_D3D12_LIBRARY)
    message(
        FATAL_ERROR
            "vkd3d-proton (native) not found under ${TSNC_VKD3D_PROTON_DIR}. "
            "Run scripts/linux/setup_deps.sh, or pass -DTSNC_VKD3D_PROTON_DIR=<install prefix>."
    )
endif()
get_filename_component(TSNC_VKD3D_PROTON_LIBRARY_DIR "${TSNC_VKD3D_PROTON_D3D12_LIBRARY}" DIRECTORY)
message(STATUS "vkd3d-proton: ${TSNC_VKD3D_PROTON_D3D12_LIBRARY}")

# Everything that talks to D3D12 links this. The RPATH lets the tools find libvkd3d-proton-d3d12.so
# and libvkd3d-proton-d3d12core.so (loaded with dlopen) without LD_LIBRARY_PATH.
add_library(tsnc_d3d12 INTERFACE)
target_include_directories(tsnc_d3d12 SYSTEM INTERFACE "${TSNC_VKD3D_PROTON_INCLUDE_DIR}")
target_link_libraries(tsnc_d3d12 INTERFACE "${TSNC_VKD3D_PROTON_D3D12_LIBRARY}" Threads::Threads ${CMAKE_DL_LIBS})
# libvkd3d-proton-d3d12.so dlopen()s libvkd3d-proton-d3d12core.so. An installed vkd3d-proton has no
# RUNPATH, so the dynamic loader falls back to the executable's DT_RPATH, which requires the old
# (non-RUNPATH) tag to be emitted.
target_link_options(tsnc_d3d12 INTERFACE "LINKER:--disable-new-dtags")
set(CMAKE_BUILD_RPATH "${TSNC_VKD3D_PROTON_LIBRARY_DIR}")
set(CMAKE_INSTALL_RPATH "${TSNC_VKD3D_PROTON_LIBRARY_DIR}")

# DXGI stand-in (Vulkan adapter enumeration) used by the tsnc_encoder and tsnc_decoder tools.
add_library(tsnc_dxgi_linux STATIC "${TSNC_LINUX_PLATFORM_DIR}/tsnc_dxgi_shim.cpp"
                                   "${TSNC_LINUX_PLATFORM_DIR}/include/dxgi1_6.h"
)
target_link_libraries(tsnc_dxgi_linux PUBLIC tsnc_d3d12 Vulkan::Vulkan)
set_target_properties(tsnc_dxgi_linux PROPERTIES FOLDER "platform")
