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

# ##################################################################################################
# Private functions
function(__get_all_targets_for_subdirectory output_var folder)
    set(targets)
    __get_all_targets_recursive(targets ${CMAKE_CURRENT_SOURCE_DIR}/${folder})
    set(${output_var} ${targets} PARENT_SCOPE)
endfunction()

macro(__get_all_targets_recursive targets dir)
    get_property(subdirectories DIRECTORY ${dir} PROPERTY SUBDIRECTORIES)
    foreach(subdir ${subdirectories})
        __get_all_targets_recursive(${targets} ${subdir})
    endforeach()

    get_property(current_targets DIRECTORY ${dir} PROPERTY BUILDSYSTEM_TARGETS)
    list(APPEND ${targets} ${current_targets})
endmacro()

function(__is_test_target target output_var)
    string(REGEX MATCH "^Test" is_starting_with_test_word ${target})
    get_target_property(is_test_property_set ${target} TEST_MODULE)
    if(is_starting_with_test_word OR is_test_property_set)
        set(${output_var} TRUE PARENT_SCOPE)
    else()
        set(${output_var} FALSE PARENT_SCOPE)
    endif()
endfunction()

function(__is_target_has_folder_property target output_var)
    get_target_property(FOLDER_PROP ${target} FOLDER)
    if(FOLDER_PROP STREQUAL "FOLDER_PROP-NOTFOUND")
        set(${output_var} FALSE PARENT_SCOPE)
    else()
        set(${output_var} TRUE PARENT_SCOPE)
    endif()
endfunction()

# ##################################################################################################
# Public functions
function(set_msvc_warning_level_to_target target warning_level)
    if(NOT MSVC)
        return()
    endif()
    get_target_property(type ${target} TYPE)
    if(NOT ${type} STREQUAL "UTILITY" AND NOT ${type} STREQUAL "INTERFACE_LIBRARY")
        target_compile_options(${target} PRIVATE ${warning_level})
    endif()
endfunction()

# Compiler/linker flags recommended by
# https://readthedocs.intel.com/SecureCodingStandards/latest/compiler/c-cpp/
function(set_sdle_compiler_flags target)
    if(NOT MSVC)
        return()
    endif()
    target_compile_options(
        ${target}
        PRIVATE "$<$<CONFIG:Release>:/W4>"
                "$<$<CONFIG:Release>:/WX>"
                "$<$<CONFIG:Release>:/wd6326>"
                "$<$<CONFIG:Release>:/wd4201>"
                "$<$<CONFIG:Release>:/GS>"
                "$<$<CONFIG:Release>:/sdl>"
                "$<$<CONFIG:Release>:/guard:cf>"
                "$<$<CONFIG:Release>:/analyze>"
                "$<$<CONFIG:Release>:/Gy>"
                # debug builds are intentionally less strict
                "$<$<CONFIG:Debug>:/W3>"
                "$<$<CONFIG:Debug>:/wd6326>"
                "$<$<CONFIG:Release>:/wd4201>"
                "$<$<CONFIG:Debug>:/GS>"
                "$<$<CONFIG:Debug>:/sdl>"
                "$<$<CONFIG:Debug>:/Od>"
                "$<$<CONFIG:Debug>:/D_DEBUG>"
    )
    target_link_options(
        ${target}
        PRIVATE
        "$<$<CONFIG:Release>:/NXCOMPAT>"
        "$<$<CONFIG:Release>:/DYNAMICBASE>"
        "$<$<CONFIG:Release>:/CETCOMPAT>"
        "$<$<CONFIG:Debug>:/DYNAMICBASE>"
        "$<$<CONFIG:Debug>:/CETCOMPAT>"
    )
endfunction()

function(set_folder_name_to_targets_recursively folder name)
    __get_all_targets_for_subdirectory(targets ${folder})
    foreach(target IN LISTS targets)
        __is_target_has_folder_property(${target} is_target_has_folder_property)
        if(is_target_has_folder_property)
            continue()
        endif()

        __is_test_target(${target} is_test_target)
        if(is_test_target)
            set_target_properties(${target} PROPERTIES FOLDER "${name}/Tests")
        else()
            set_target_properties(${target} PROPERTIES FOLDER "${name}")
        endif()
    endforeach()
endfunction()

function(set_msvc_warning_level_to_targets_recursively folder warning_level)
    __get_all_targets_for_subdirectory(targets ${folder})
    foreach(target IN LISTS targets)
        set_msvc_warning_level_to_target(${target} ${warning_level})
    endforeach()
endfunction()

function(set_compiler_flags_to_targets_recursively folder)
    __get_all_targets_for_subdirectory(targets ${folder})
    foreach(target IN LISTS targets)
        get_target_property(type ${target} TYPE)
        if(NOT ${type} STREQUAL "UTILITY" AND NOT ${type} STREQUAL "INTERFACE_LIBRARY")
            set_sdle_compiler_flags(${target})
        endif()
    endforeach()
endfunction()

function(tsnc_hlsl_compile_dxil)
    set(options)
    set(oneValueArgs
        OUTPUT
        SOURCE
        ENTRY
        PROFILE
        VARIABLE_NAME
        TARGET
        EXPECTED_CBUFFER_SIZE
    )
    set(multiValueArgs
        DEFINES
        INCLUDES
        DEPENDS
        OPTIONS
        EXPECTED_BINDINGS
    )
    cmake_parse_arguments(
        HLSL
        "${options}"
        "${oneValueArgs}"
        "${multiValueArgs}"
        ${ARGN}
    )

    foreach(requiredArgument OUTPUT SOURCE ENTRY)
        if(NOT HLSL_${requiredArgument})
            message(FATAL_ERROR "${requiredArgument} is required")
        endif()
    endforeach()

    if(NOT HLSL_PROFILE)
        set(HLSL_PROFILE cs_6_0)
    endif()

    if(NOT HLSL_VARIABLE_NAME)
        get_filename_component(_name ${HLSL_OUTPUT} NAME_WE)
        set(HLSL_VARIABLE_NAME ${_name}_dxil)
    endif()

    if(NOT DXC_EXECUTABLE)
        find_program(DXC_EXECUTABLE dxc REQUIRED)
    endif()

    set(HLSL_DEFINE_ARGS)
    foreach(definition IN LISTS HLSL_DEFINES)
        list(APPEND HLSL_DEFINE_ARGS "-D${definition}")
    endforeach()

    set(HLSL_INCLUDE_ARGS)
    foreach(includeDirectory IN LISTS HLSL_INCLUDES)
        list(APPEND HLSL_INCLUDE_ARGS "-I${includeDirectory}")
    endforeach()

    if(NOT HLSL_EXPECTED_BINDINGS)
        message(FATAL_ERROR "EXPECTED_BINDINGS is required")
    endif()
    if(NOT HLSL_EXPECTED_CBUFFER_SIZE)
        message(FATAL_ERROR "EXPECTED_CBUFFER_SIZE is required")
    endif()
    list(JOIN HLSL_EXPECTED_BINDINGS "," HLSL_EXPECTED_BINDINGS_CSV)
    set(VALIDATION_STAMP "${HLSL_OUTPUT}.validated")

    add_custom_command(
        OUTPUT ${HLSL_OUTPUT} ${VALIDATION_STAMP}
        COMMAND
            ${DXC_EXECUTABLE} -E ${HLSL_ENTRY} -T ${HLSL_PROFILE} -HV 2021 -O1 -WX
            ${HLSL_DEFINE_ARGS} ${HLSL_INCLUDE_ARGS} ${HLSL_OPTIONS} -Fo ${HLSL_OUTPUT}
            ${HLSL_SOURCE}
        COMMAND
            ${CMAKE_COMMAND} "-DDXC_EXECUTABLE=${DXC_EXECUTABLE}" "-DDXIL_FILE=${HLSL_OUTPUT}"
            "-DEXPECTED_BINDINGS=${HLSL_EXPECTED_BINDINGS_CSV}"
            "-DEXPECTED_CBUFFER_SIZE=${HLSL_EXPECTED_CBUFFER_SIZE}" -P
            ${CMAKE_SOURCE_DIR}/cmake/ValidateDxilBindings.cmake
        COMMAND ${CMAKE_COMMAND} -E touch ${VALIDATION_STAMP}
        DEPENDS ${HLSL_SOURCE} ${HLSL_DEPENDS} ${CMAKE_SOURCE_DIR}/cmake/ValidateDxilBindings.cmake
        COMMAND_EXPAND_LISTS VERBATIM
    )

    set(C_FILE "${CMAKE_CURRENT_BINARY_DIR}/${HLSL_VARIABLE_NAME}.c")
    set(GEN_SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/gen_${HLSL_VARIABLE_NAME}.cmake")

    file(
        WRITE ${GEN_SCRIPT}
        "
file(READ \"${HLSL_OUTPUT}\" BINARY_DATA HEX)
string(REGEX REPLACE \"(..)\" \"0x\\\\1,\" FORMATTED \"\${BINARY_DATA}\")

file(WRITE \"${C_FILE}\" \"#include <stddef.h>\\n#include <stdint.h>\\n\\n\")
file(APPEND \"${C_FILE}\" \"const unsigned char ${HLSL_VARIABLE_NAME}[] = {\\n\")
file(APPEND \"${C_FILE}\" \"\${FORMATTED}\\n\")
file(APPEND \"${C_FILE}\" \"};\\n\\n\")
file(APPEND \"${C_FILE}\" \"const size_t ${HLSL_VARIABLE_NAME}_size = sizeof(${HLSL_VARIABLE_NAME});\\n\")
"
    )

    add_custom_command(
        OUTPUT ${C_FILE} COMMAND ${CMAKE_COMMAND} -P ${GEN_SCRIPT}
        DEPENDS ${HLSL_OUTPUT} ${VALIDATION_STAMP} ${GEN_SCRIPT} VERBATIM
    )

    set(GENERATED_FILES ${HLSL_OUTPUT} ${VALIDATION_STAMP} ${C_FILE})
    set_source_files_properties(${GENERATED_FILES} PROPERTIES GENERATED TRUE)

    if(HLSL_TARGET)
        target_sources(${HLSL_TARGET} PRIVATE ${GENERATED_FILES})
    endif()

    set(${HLSL_VARIABLE_NAME}_FILES ${GENERATED_FILES} PARENT_SCOPE)
endfunction()

function(tsnc_embed_file TARGET_NAME INPUT_FILE SYMBOL_NAME)
    if(NOT TARGET ${TARGET_NAME})
        message(FATAL_ERROR "Target '${TARGET_NAME}' does not exist")
    endif()

    if(NOT IS_ABSOLUTE "${INPUT_FILE}")
        set(INPUT_FILE "${CMAKE_CURRENT_SOURCE_DIR}/${INPUT_FILE}")
    endif()

    get_filename_component(INPUT_FILE_NAME "${INPUT_FILE}" NAME)
    string(REPLACE "." "_" SAFE_NAME "${INPUT_FILE_NAME}")

    set(OUTPUT_H "${CMAKE_CURRENT_BINARY_DIR}/${TARGET_NAME}_${SAFE_NAME}.h")
    set(GEN_SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/${TARGET_NAME}_${SAFE_NAME}_embed.cmake")

    # Generator script (build-time)
    file(
        WRITE "${GEN_SCRIPT}"
        "
file(READ \"\${INPUT_FILE}\" FILE_CONTENT HEX)
string(REGEX REPLACE \"(..)\" \"0x\\\\1,\" FILE_BYTES \"\${FILE_CONTENT}\")

file(WRITE \"\${OUTPUT_H}\" \"/* Auto-generated from ${INPUT_FILE_NAME} */\\n\")
file(APPEND \"\${OUTPUT_H}\" \"#pragma once\\n\")
file(APPEND \"\${OUTPUT_H}\" \"static const unsigned char ${SYMBOL_NAME}[] = { \${FILE_BYTES} };\\n\")
file(APPEND \"\${OUTPUT_H}\" \"static const unsigned int ${SYMBOL_NAME}Size = sizeof(${SYMBOL_NAME});\\n\")
"
    )

    # Custom command to generate header
    add_custom_command(
        OUTPUT "${OUTPUT_H}"
        COMMAND ${CMAKE_COMMAND} -DINPUT_FILE=${INPUT_FILE} -DOUTPUT_H=${OUTPUT_H} -P
                "${GEN_SCRIPT}"
        DEPENDS "${INPUT_FILE}" "${GEN_SCRIPT}"
        COMMENT "Embedding ${INPUT_FILE_NAME} into header for ${TARGET_NAME}"
        VERBATIM
    )

    # Create a custom target so we can hook dependency
    set(GEN_TARGET "${TARGET_NAME}_${SAFE_NAME}_embed")
    add_custom_target(${GEN_TARGET} DEPENDS "${OUTPUT_H}")

    # Ensure main target builds after header is generated
    add_dependencies(${TARGET_NAME} ${GEN_TARGET})

    # Make header visible to target sources
    target_include_directories(${TARGET_NAME} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
endfunction()

function(target_enable_ispc TARGET)
    get_target_property(TARGET_SOURCES ${TARGET} SOURCES)

    set(ISPC_OBJECTS)

    if(WIN32)
        set(ISPC_OBJECT_EXTENSION "obj")
        set(ISPC_PLATFORM_FLAGS)
    else()
        # Position-independent code so the objects can be linked into PIE executables.
        set(ISPC_OBJECT_EXTENSION "o")
        set(ISPC_PLATFORM_FLAGS --pic)
    endif()

    foreach(SRC IN LISTS TARGET_SOURCES)
        if(NOT SRC MATCHES "\\.ispc$")
            continue()
        endif()

        get_filename_component(ABS_SRC "${SRC}" ABSOLUTE)
        get_filename_component(NAME "${SRC}" NAME_WE)

        set(OBJ "${CMAKE_CURRENT_BINARY_DIR}/${NAME}.${ISPC_OBJECT_EXTENSION}")
        set(HDR "${CMAKE_CURRENT_BINARY_DIR}/${NAME}_ispc.h")

        add_custom_command(
            OUTPUT "${OBJ}" "${HDR}"
            COMMAND "${ISPC_EXECUTABLE}" "${ABS_SRC}" "--target=${ISPC_TARGET}" --werror
                    ${ISPC_PLATFORM_FLAGS} -I "${CMAKE_SOURCE_DIR}/include" -o "${OBJ}" -g -h "${HDR}"
            DEPENDS "${ABS_SRC}"
            COMMENT "Generating ${NAME}.${ISPC_OBJECT_EXTENSION}, ${NAME}_ispc.h"
            VERBATIM
        )

        set_source_files_properties("${OBJ}" PROPERTIES GENERATED TRUE EXTERNAL_OBJECT TRUE)

        list(APPEND ISPC_OBJECTS "${OBJ}")
    endforeach()

    if(ISPC_OBJECTS)
        target_sources(${TARGET} PRIVATE ${ISPC_OBJECTS})

        target_include_directories(${TARGET} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    endif()
endfunction()
