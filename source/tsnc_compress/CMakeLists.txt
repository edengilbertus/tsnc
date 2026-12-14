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

set(TARGET tsnc_compress)

set(TSNC_COMPRESS_HLSL_FILES
    ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_shared/tsnc_core.hlsl
    ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_compress/tsnc_training.hlsl
    ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_compress/tsnc_optimizer.hlsl
)
set_source_files_properties(${TSNC_COMPRESS_HLSL_FILES} PROPERTIES VS_TOOL_OVERRIDE "None")

add_library(
    ${TARGET} STATIC
    ${TSNC_COMPRESS_HLSL_FILES}
    ${CMAKE_SOURCE_DIR}/include/host/tsnc_compress/tsnc_compress.h
    ${CMAKE_SOURCE_DIR}/include/host/tsnc_compress/tsnc_compress_session.h
    ${CMAKE_SOURCE_DIR}/include/host/tsnc_compress/tsnc_quality.h
    tsnc_compress.cpp
    tsnc_compress_constants.h
    tsnc_compress_private.cpp
    tsnc_compress_private.h
    tsnc_compress_session.cpp
    tsnc_compress_root_signature_static.cpp
    tsnc_compress_root_signature.h
    tsnc_compress_matrix.cpp
    tsnc_compress_matrix.h
    tsnc_quality.cpp
    tsnc_quality_kernels.ispc
)

set(TSNC_MODEL_DEPTH_VALUES 16 32 64)

set(TSNC_MODEL_OUTPUT_CHANNEL_COUNT_VALUES 6 9 12)

set(TSNC_ACTIVATIONS RELU SILU GELU)

foreach(MODEL_DEPTH IN LISTS TSNC_MODEL_DEPTH_VALUES)
    foreach(OUTPUT_CHANNEL_COUNT IN LISTS TSNC_MODEL_OUTPUT_CHANNEL_COUNT_VALUES)
        foreach(ACTIVATION IN LISTS TSNC_ACTIVATIONS)

            string(TOLOWER "${ACTIVATION}" ACTIVATION_LOWER)

            set(BACKWARD_DEFINES
                TSNC_ENTRY_BACKWARD=1
                TSNC_MODEL_LAYER1_IN=${MODEL_DEPTH}
                TSNC_MODEL_LAYER2_IN=${MODEL_DEPTH}
                TSNC_MODEL_LAYER2_OUT=${OUTPUT_CHANNEL_COUNT}
                TSNC_FMA_IMPLEMENTATION=1
                TSNC_FP32=1
                TSNC_ACTIVATION_${ACTIVATION}=1
            )
            set(BACKWARD_BINDINGS
                cb0
                s0
                t0
                t1
                t2
                t3
                t4
                t5
                t6
                t7
                t8
                t9
                u0
                u1
                u2
                u3
                u4
                u5
                u6
                u7
            )
            if(OUTPUT_CHANNEL_COUNT GREATER_EQUAL 9)
                list(APPEND BACKWARD_BINDINGS t10)
            endif()
            if(OUTPUT_CHANNEL_COUNT GREATER_EQUAL 12)
                list(APPEND BACKWARD_BINDINGS t11)
            endif()

            tsnc_hlsl_compile_dxil(
                TARGET
                tsnc_compress
                OUTPUT
                ${CMAKE_BINARY_DIR}/tsnc_optimizer_backward_${MODEL_DEPTH}_${OUTPUT_CHANNEL_COUNT}_${ACTIVATION_LOWER}.dxil
                SOURCE
                ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_compress/tsnc_optimizer.hlsl
                ENTRY
                backward
                PROFILE
                cs_6_6
                VARIABLE_NAME
                s_tsnc_optimizer_backward_${MODEL_DEPTH}_${OUTPUT_CHANNEL_COUNT}_${ACTIVATION_LOWER}
                DEFINES
                ${BACKWARD_DEFINES}
                INCLUDES
                ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_shared
                ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_compress
                DEPENDS
                ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_shared/tsnc_core.hlsl
                ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_compress/tsnc_training.hlsl
                OPTIONS
                -enable-16bit-types
                EXPECTED_BINDINGS
                ${BACKWARD_BINDINGS}
                EXPECTED_CBUFFER_SIZE
                128
            )

        endforeach()
    endforeach()
endforeach()

tsnc_hlsl_compile_dxil(
    TARGET
    tsnc_compress
    OUTPUT
    ${CMAKE_BINARY_DIR}/tsnc_optimizer_adam.dxil
    SOURCE
    ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_compress/tsnc_optimizer.hlsl
    ENTRY
    adam
    PROFILE
    cs_6_6
    VARIABLE_NAME
    s_tsnc_optimizer_adam
    DEFINES
    TSNC_ENTRY_ADAM=1
    TSNC_FMA_IMPLEMENTATION=1
    TSNC_FP32=1
    TSNC_ACTIVATION_RELU=1
    TSNC_MODEL_LAYER1_IN=16
    TSNC_MODEL_LAYER2_IN=16
    TSNC_MODEL_LAYER2_OUT=6
    INCLUDES
    ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_shared
    ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_compress
    DEPENDS
    ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_shared/tsnc_core.hlsl
    ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_compress/tsnc_training.hlsl
    OPTIONS
    -enable-16bit-types
    EXPECTED_BINDINGS
    cb0
    u0
    EXPECTED_CBUFFER_SIZE
    40
)

tsnc_hlsl_compile_dxil(
    TARGET
    tsnc_compress
    OUTPUT
    ${CMAKE_BINARY_DIR}/tsnc_optimizer_init_latent.dxil
    SOURCE
    ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_compress/tsnc_optimizer.hlsl
    ENTRY
    init_latent
    PROFILE
    cs_6_6
    VARIABLE_NAME
    s_tsnc_optimizer_init_latent
    DEFINES
    TSNC_ENTRY_INIT_LATENT=1
    TSNC_FMA_IMPLEMENTATION=1
    TSNC_FP32=1
    TSNC_ACTIVATION_RELU=1
    TSNC_MODEL_LAYER1_IN=16
    TSNC_MODEL_LAYER2_IN=16
    TSNC_MODEL_LAYER2_OUT=6
    INCLUDES
    ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_shared
    ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_compress
    DEPENDS
    ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_shared/tsnc_core.hlsl
    ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_compress/tsnc_training.hlsl
    OPTIONS
    -enable-16bit-types
    EXPECTED_BINDINGS
    cb0
    t0
    t1
    u0
    EXPECTED_CBUFFER_SIZE
    32
)

if(MSVC)
    set(RELEASE_FLAGS
        /EHs-
        /EHc-
        /GS-
        /GL
        /Oi
        /std:c++17
        /fp:fast
        /arch:AVX2
    )

    set(DEBUG_FLAGS /std:c++17)

    target_compile_options(tsnc_compress PRIVATE $<$<CONFIG:Release>:${RELEASE_FLAGS}>)
    target_compile_options(tsnc_compress PRIVATE $<$<CONFIG:Debug>:${DEBUG_FLAGS}>)

    target_link_options(tsnc_compress PRIVATE $<$<CONFIG:Release>:/NODEFAULTLIB:libcmtd.lib>)
endif()

target_include_directories(
    ${TARGET}
    PUBLIC ${CMAKE_SOURCE_DIR}/external/
    PUBLIC ${CMAKE_SOURCE_DIR}/include/
)

target_link_libraries(
    ${TARGET}
    PRIVATE tsnc_shared
)

if(NOT WIN32)
    # On Windows d3d12.lib is pulled in with #pragma comment; on Linux it is vkd3d-proton.
    target_link_libraries(${TARGET} PUBLIC tsnc_d3d12)
endif()

target_enable_ispc(tsnc_compress)
