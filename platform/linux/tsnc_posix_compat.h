// Copyright (C) 2026 Intel Corporation

// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"),
// to deal in the Software without restriction, including without limitation
// the rights to use, copy, modify, merge, publish, distribute, sublicense,
// and/or sell copies of the Software, and to permit persons to whom
// the Software is furnished to do so, subject to the following conditions:

// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.

// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
// THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES
// OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
// ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE
// OR OTHER DEALINGS IN THE SOFTWARE.

// Portability shims for building the SDK with GCC / Clang on Linux.
//
// This header is force-included (-include) into every C and C++ translation unit on non-Windows
// builds by the top-level CMakeLists.txt. It supplies the subset of the MSVC "secure CRT" and
// SAL / __declspec extensions that the SDK uses, so the shared sources stay unchanged.

#pragma once

#ifndef _WIN32

#    include <errno.h>
#    include <stdarg.h>
#    include <stddef.h>
#    include <stdint.h>
#    include <stdio.h>
#    include <stdlib.h>
#    include <string.h>
#    include <strings.h>

#    ifndef __cplusplus
#        include <stdbool.h>
#    endif

// tsnc_types.h hooks
#    define TSNC_SUCCESS(cond)
#    define TSNC_DEPRECATED_FUNC(message) __attribute__((deprecated(message)))
#    define TSNC_DEPRECATED_TYPE(message) __attribute__((deprecated(message)))

#    ifndef MAX_PATH
#        define MAX_PATH (4096)
#    endif

#    ifndef _TRUNCATE
#        define _TRUNCATE ((size_t)-1)
#    endif

#    define _stricmp  strcasecmp
#    define _strnicmp strncasecmp

#    ifndef __debugbreak
#        define __debugbreak() __builtin_trap()
#    endif

#    ifndef __cdecl
#        define __cdecl
#    endif

typedef int errno_t;

static inline int vsprintf_s(char* buffer, size_t bufferSize, const char* format, va_list arguments)
{
    if (!buffer || bufferSize == 0 || !format)
        return -1;

    const int written = vsnprintf(buffer, bufferSize, format, arguments);
    if (written < 0 || (size_t)written >= bufferSize)
    {
        buffer[0] = '\0';
        return -1;
    }
    return written;
}

static inline int vsnprintf_s(char* buffer, size_t bufferSize, size_t count, const char* format, va_list arguments)
{
    if (!buffer || bufferSize == 0 || !format)
        return -1;

    const size_t limit   = (count == _TRUNCATE || count >= bufferSize) ? bufferSize : count + 1;
    const int    written = vsnprintf(buffer, limit, format, arguments);
    if (written < 0)
    {
        buffer[0] = '\0';
        return -1;
    }
    if ((size_t)written >= limit)
    {
        // Truncated: MSVC returns -1 for _TRUNCATE; anything else is an error that clears the buffer.
        if (count != _TRUNCATE)
            buffer[0] = '\0';
        return -1;
    }
    return written;
}

static inline int sprintf_s(char* buffer, size_t bufferSize, const char* format, ...)
{
    va_list arguments;
    va_start(arguments, format);
    const int written = vsprintf_s(buffer, bufferSize, format, arguments);
    va_end(arguments);
    return written;
}

static inline errno_t strcpy_s(char* destination, size_t destinationSize, const char* source)
{
    if (!destination || destinationSize == 0)
        return EINVAL;
    if (!source)
    {
        destination[0] = '\0';
        return EINVAL;
    }

    const size_t length = strlen(source);
    if (length >= destinationSize)
    {
        destination[0] = '\0';
        return ERANGE;
    }
    memcpy(destination, source, length + 1);
    return 0;
}

static inline errno_t strncpy_s(char* destination, size_t destinationSize, const char* source, size_t count)
{
    if (!destination || destinationSize == 0)
        return EINVAL;
    if (!source)
    {
        destination[0] = '\0';
        return EINVAL;
    }

    size_t length = strlen(source);
    if (count != _TRUNCATE && count < length)
        length = count;

    if (length >= destinationSize)
    {
        if (count == _TRUNCATE)
        {
            memcpy(destination, source, destinationSize - 1);
            destination[destinationSize - 1] = '\0';
            return 80;  // STRUNCATE
        }
        destination[0] = '\0';
        return ERANGE;
    }

    memcpy(destination, source, length);
    destination[length] = '\0';
    return 0;
}

static inline errno_t strcat_s(char* destination, size_t destinationSize, const char* source)
{
    if (!destination || destinationSize == 0 || !source)
        return EINVAL;

    const size_t destinationLength = strnlen(destination, destinationSize);
    const size_t sourceLength      = strlen(source);
    if (destinationLength + sourceLength >= destinationSize)
    {
        destination[0] = '\0';
        return ERANGE;
    }
    memcpy(destination + destinationLength, source, sourceLength + 1);
    return 0;
}

static inline errno_t fopen_s(FILE** file, const char* path, const char* mode)
{
    if (!file)
        return EINVAL;

    *file = fopen(path, mode);
    return *file ? 0 : errno;
}

static inline size_t fread_s(void* buffer, size_t bufferSize, size_t elementSize, size_t count, FILE* stream)
{
    if (elementSize == 0 || count == 0)
        return 0;
    if (!buffer || !stream || count > bufferSize / elementSize)
        return 0;

    return fread(buffer, elementSize, count, stream);
}

#endif  // #ifndef _WIN32
