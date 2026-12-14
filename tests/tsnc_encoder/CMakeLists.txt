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

add_test(
    NAME tsnc_encoder_bmp_rgb_channels
    COMMAND
        ${CMAKE_COMMAND} "-DTSNC_ENCODER=$<TARGET_FILE:tsnc_encoder>"
        "-DINPUT_A=${CMAKE_SOURCE_DIR}/tests/data/default_mat_0_ref_diff_256x256.bmp"
        "-DINPUT_B=${CMAKE_SOURCE_DIR}/tests/data/default_mat_0_ref_norm_256x256.bmp"
        "-DOUTPUT=${CMAKE_CURRENT_BINARY_DIR}/bmp_rgb_channels.tsnc" -P
        ${CMAKE_CURRENT_SOURCE_DIR}/tsnc_test_bmp_rgb_channels.cmake
)

set_tests_properties(tsnc_encoder_bmp_rgb_channels PROPERTIES LABELS "Unit")

# The encoder input unit test uses Win32 temporary-file APIs.
if(WIN32)
set(TARGET tsnc_encoder_test)

add_executable(
    ${TARGET}
    ${CMAKE_SOURCE_DIR}/tools/tsnc_encoder/tsnc_encoder.cpp
    ${CMAKE_SOURCE_DIR}/tools/tsnc_encoder/tsnc_encoder_input.h tsnc_test_encoder_input.cpp
)

target_compile_definitions(${TARGET} PRIVATE TSNC_ENCODER_NO_ENTRY_POINT)

target_link_libraries(
    ${TARGET}
    PRIVATE gtest_main
            tsnc_shared
            tsnc_compress
            tsnc_decompress
            tsnc_tools_common
)

target_include_directories(
    ${TARGET}
    PRIVATE ${CMAKE_SOURCE_DIR}/external/ ${CMAKE_SOURCE_DIR}/include/
            ${CMAKE_SOURCE_DIR}/tools/tsnc_encoder ${CMAKE_SOURCE_DIR}/tools/tsnc_tools_common
)

tsnc_add_unit_test(${TARGET})
endif()

add_test(
    NAME tsnc_encoder_short_options
    COMMAND
        $<TARGET_FILE:tsnc_encoder> --gpu-list -I input.png -IT 1 -F 1 1 2 2 -FM bmp -Q low -JQ 80
)

set_tests_properties(tsnc_encoder_short_options PROPERTIES LABELS "Platform")
