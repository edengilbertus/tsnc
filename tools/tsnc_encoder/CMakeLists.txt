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

set(TARGET tsnc_encoder)

add_executable(
    ${TARGET}
    tsnc_encoder.cpp tsnc_encoder_input.h
)

# Enable LTO in a portable way
include(CheckIPOSupported)
check_ipo_supported(RESULT LTO_SUPPORTED OUTPUT LTO_ERROR)

if(LTO_SUPPORTED)
    set_property(TARGET tsnc_encoder PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
else()
    message(WARNING "LTO not supported: ${LTO_ERROR}")
endif()

if(MSVC)
    set(RELEASE_FLAGS
        /EHs-
        /EHc-
        /GS-
        /GL
        /Oi
        /fp:fast
        /arch:AVX2
    )

    target_compile_options(tsnc_encoder PRIVATE $<$<CONFIG:Release>:${RELEASE_FLAGS}>)

    target_link_options(tsnc_encoder PRIVATE $<$<CONFIG:Release>:/NODEFAULTLIB:libcmtd.lib>)
endif()

target_include_directories(
    ${TARGET}
    PUBLIC ${CMAKE_SOURCE_DIR}/external/
    PUBLIC ${CMAKE_SOURCE_DIR}/include/
    PUBLIC ${CMAKE_SOURCE_DIR}/tools/tsnc_tools_common
)

target_link_libraries(
    ${TARGET}
    tsnc_shared
    tsnc_compress
    tsnc_decompress
    tsnc_tools_common
)

if(NOT WIN32)
    target_link_libraries(${TARGET} tsnc_dxgi_linux)
endif()
