# Copyright (C) 2026 Intel Corporation

# Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
# associated documentation files (the "Software"), to deal in the Software without restriction,
# including without limitation the rights to use, copy, modify, merge, publish, distribute,
# sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:

# The above copyright notice and this permission notice shall be included in all copies or
# substantial portions of the Software.

# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT
# NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
# NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
# DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT
# OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

cmake_minimum_required(VERSION 4.0)
list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake")
include(TestUtils)
include(TargetUtils)

set_property(GLOBAL PROPERTY USE_FOLDERS TRUE)

# Path to the DirectX Shader Compiler. Windows uses the checked-in package; Linux uses the
# matching Linux release that scripts/linux/setup_deps.sh downloads into external/linux/.
if(CMAKE_HOST_WIN32)
    set(DXC_EXECUTABLE "${CMAKE_SOURCE_DIR}/external/dxc/bin/dxc.exe"
        CACHE FILEPATH "Path to the DirectX Shader Compiler"
    )
else()
    set(DXC_EXECUTABLE "${CMAKE_SOURCE_DIR}/external/linux/dxc/bin/dxc"
        CACHE FILEPATH "Path to the DirectX Shader Compiler"
    )
endif()
if(NOT EXISTS "${DXC_EXECUTABLE}")
    message(FATAL_ERROR "DirectX Shader Compiler not found: ${DXC_EXECUTABLE}")
endif()
execute_process(
    COMMAND "${DXC_EXECUTABLE}" --version RESULT_VARIABLE DXC_VERSION_RESULT
    OUTPUT_VARIABLE DXC_VERSION_OUTPUT ERROR_VARIABLE DXC_VERSION_ERROR
)
if(CMAKE_HOST_WIN32)
    if(NOT DXC_VERSION_RESULT EQUAL 0 OR NOT DXC_VERSION_OUTPUT MATCHES "1\\.10\\.2611\\.19.*b6a4228f9")
        message(FATAL_ERROR "The checked-in DXC package must be version 1.10.2611.19 (b6a4228f9). "
                            "Reported output: ${DXC_VERSION_OUTPUT}${DXC_VERSION_ERROR}"
        )
    endif()
else()
    # The Linux release of v1.10.2611 is built from the same commit but reports its version
    # differently, so only require that it runs and warn if it does not look like v1.10.
    if(NOT DXC_VERSION_RESULT EQUAL 0)
        message(FATAL_ERROR "DXC failed to run: ${DXC_VERSION_OUTPUT}${DXC_VERSION_ERROR}")
    endif()
    if(NOT DXC_VERSION_OUTPUT MATCHES "1\\.10" AND NOT DXC_VERSION_OUTPUT MATCHES "b6a4228f9")
        message(WARNING "Expected DXC v1.10.2611 (b6a4228f9). Reported: ${DXC_VERSION_OUTPUT}")
    endif()
endif()

# Generated shader byte arrays are compiled as C sources.
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(EXECUTABLE_OUTPUT_PATH "${CMAKE_CURRENT_BINARY_DIR}/bin")
set(LIBRARY_OUTPUT_PATH "${CMAKE_CURRENT_BINARY_DIR}/bin")

# Default to bundled ISPC, but allow override
set(ISPC_TARGET "avx2-i32x8")

if(CMAKE_HOST_WIN32)
    set(ISPC_EXECUTABLE "${CMAKE_SOURCE_DIR}/external/ispc/bin/ispc.exe"
        CACHE FILEPATH "Path to ISPC compiler" FORCE
    )
else()
    set(ISPC_EXECUTABLE "${CMAKE_SOURCE_DIR}/external/linux/ispc/bin/ispc"
        CACHE FILEPATH "Path to ISPC compiler"
    )
endif()
if(NOT EXISTS "${ISPC_EXECUTABLE}")
    message(FATAL_ERROR "ISPC compiler not found: ${ISPC_EXECUTABLE}")
endif()

set(TSNC_MAJOR_VERSION 0)
set(TSNC_MINOR_VERSION 1)
set(TSNC_BUILD_NUMBER 0)

set(BUILD_TESTS ON CACHE BOOL "Build unit tests")

set(BUILD_EXAMPLES ON CACHE BOOL "Build example projects")

set(JSON_DIAGNOSTICS_OPTION 1) # Enable JSON diagnostics

project(tsnc)

option(ENABLE_ASAN "Enable AddressSanitizer" OFF)

if(ENABLE_ASAN)
    add_compile_options(/fsanitize=address)

    foreach(lang C CXX)
        string(REPLACE "/RTC1" "" CMAKE_${lang}_FLAGS_DEBUG "${CMAKE_${lang}_FLAGS_DEBUG}")
        string(REPLACE "/RTCs" "" CMAKE_${lang}_FLAGS_DEBUG "${CMAKE_${lang}_FLAGS_DEBUG}")
        string(REPLACE "/RTCu" "" CMAKE_${lang}_FLAGS_DEBUG "${CMAKE_${lang}_FLAGS_DEBUG}")
    endforeach()

    add_link_options(/INCREMENTAL:NO)
    add_link_options(/DEBUG)
    add_compile_options(/Zi)
endif()

add_definitions(-DNOMINMAX -DUNICODE -D_UNICODE)

if(NOT WIN32)
    include(LinuxPlatform)
endif()
add_definitions(-D_SILENCE_STDEXT_ARR_ITERS_DEPRECATION_WARNING)
add_definitions(-D_SILENCE_ALL_CXX17_DEPRECATION_WARNINGS)

enable_testing()

add_subdirectory(external)
add_subdirectory(source)
add_subdirectory(tools)

if(BUILD_TESTS)
    add_subdirectory(tests)
endif()

if(BUILD_EXAMPLES AND WIN32)
    add_subdirectory(examples)
endif()
