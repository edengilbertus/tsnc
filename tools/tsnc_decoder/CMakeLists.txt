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

set(TARGET tsnc_decoder)

set(HLSL_FILES tsnc_decode.hlsl)
set(HLSL_INCLUDE_FILES ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_shared/tsnc_core.hlsl
                       ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_decompress/tsnc_inference.hlsl
)

set_source_files_properties(${HLSL_FILES} ${HLSL_INCLUDE_FILES} PROPERTIES VS_TOOL_OVERRIDE "None")
source_group("Shader Files" FILES ${HLSL_FILES} ${HLSL_INCLUDE_FILES})

add_executable(
    ${TARGET}
    ${HLSL_FILES}
    ${HLSL_INCLUDE_FILES}
    tsnc_decoder.cpp
    tsnc_decoder_gpu.cpp
    tsnc_decoder_gpu.h
)

set(TSNC_DECODE_DEPTH_VALUES 16 32 64)
set(TSNC_DECODE_OUTPUT_VALUES 6 9 12)
set(TSNC_DECODE_ACTIVATIONS RELU SILU GELU)

foreach(LAYER0_OUTPUT IN LISTS TSNC_DECODE_DEPTH_VALUES)
    foreach(LAYER1_OUTPUT IN LISTS TSNC_DECODE_DEPTH_VALUES)
        foreach(LAYER2_OUTPUT IN LISTS TSNC_DECODE_OUTPUT_VALUES)
            foreach(ACTIVATION IN LISTS TSNC_DECODE_ACTIVATIONS)
                string(TOLOWER "${ACTIVATION}" ACTIVATION_LOWER)
                math(EXPR OUTPUT_IMAGE_COUNT "${LAYER2_OUTPUT} / 3")

                tsnc_hlsl_compile_dxil(
                    TARGET
                    ${TARGET}
                    OUTPUT
                    ${CMAKE_CURRENT_BINARY_DIR}/tsnc_decode_${LAYER0_OUTPUT}_${LAYER1_OUTPUT}_${LAYER2_OUTPUT}_${ACTIVATION_LOWER}.dxil
                    SOURCE
                    ${CMAKE_CURRENT_SOURCE_DIR}/tsnc_decode.hlsl
                    ENTRY
                    CSMain
                    PROFILE
                    cs_6_2
                    VARIABLE_NAME
                    s_tsnc_decode_${LAYER0_OUTPUT}_${LAYER1_OUTPUT}_${LAYER2_OUTPUT}_${ACTIVATION_LOWER}
                    DEFINES
                    LATENT_COUNT=4
                    LAYER_COUNT=3
                    OUTPUT_IMAGE_COUNT=${OUTPUT_IMAGE_COUNT}
                    LATENT_BINDING_SLOT=t0
                    BIASES_BINDING_SLOT=t4
                    WEIGHT_BINDING_SLOT=t7
                    TSNC_MODEL_LAYER1_IN=${LAYER0_OUTPUT}
                    TSNC_MODEL_LAYER2_IN=${LAYER1_OUTPUT}
                    TSNC_MODEL_LAYER2_OUT=${LAYER2_OUTPUT}
                    TSNC_ACTIVATION_${ACTIVATION}=1
                    TSNC_FMA_IMPLEMENTATION=1
                    TSNC_FP32=1
                    INCLUDES
                    ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_shared
                    ${CMAKE_SOURCE_DIR}/include/gpu/tsnc_decompress
                    DEPENDS
                    ${HLSL_INCLUDE_FILES}
                    OPTIONS
                    -enable-16bit-types
                    EXPECTED_BINDINGS
                    cb0
                    s0
                    t0
                    t4
                    t7
                    u0
                    EXPECTED_CBUFFER_SIZE
                    80
                )
            endforeach()
        endforeach()
    endforeach()
endforeach()

# Enable LTO in a portable way
include(CheckIPOSupported)
check_ipo_supported(RESULT LTO_SUPPORTED OUTPUT LTO_ERROR)

if(LTO_SUPPORTED)
    set_property(TARGET tsnc_decoder PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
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

    target_compile_options(tsnc_decoder PRIVATE $<$<CONFIG:Release>:${RELEASE_FLAGS}>)

    target_link_options(tsnc_decoder PRIVATE $<$<CONFIG:Release>:/NODEFAULTLIB:libcmtd.lib>)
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
    tsnc_decompress
    tsnc_tools_common
)

if(WIN32)
    target_link_libraries(${TARGET} d3d12.lib dxgi.lib dxguid.lib)
else()
    target_link_libraries(${TARGET} tsnc_dxgi_linux)
endif()
