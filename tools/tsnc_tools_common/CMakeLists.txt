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

set(TARGET tsnc_tools_common)

if(WIN32)
    set(TSNC_CLI_LOGGER_SOURCE tsnc_cli_logger.cpp)
else()
    set(TSNC_CLI_LOGGER_SOURCE tsnc_cli_logger_posix.cpp)
endif()

add_library(
    ${TARGET} STATIC
    ${TSNC_CLI_LOGGER_SOURCE}
    tsnc_cli_logger.h
    tsnc_command_line.cpp
    tsnc_command_line.h
    tsnc_job_system.cpp
    tsnc_job_system.h
    tsnc_timer.cpp
    tsnc_timer.h
)

target_include_directories(
    ${TARGET}
    PUBLIC ${CMAKE_SOURCE_DIR}/external/
    PUBLIC ${CMAKE_SOURCE_DIR}/include/
)

target_link_libraries(
    ${TARGET} tsnc_shared
)

if(NOT WIN32)
    target_link_libraries(${TARGET} Threads::Threads)
endif()
