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

#pragma once

#ifdef ISPC
/// A typedef for an 8bit unsigned integer for use with ISPC code.
///
/// @ingroup tsnc
typedef uint8 uint8_t;

/// A typedef for an 16bit unsigned integer for use with ISPC code.
///
/// @ingroup tsnc
typedef uint16 uint16_t;

/// A typedef for an 32bit signed integer for use with ISPC code.
///
/// @ingroup tsnc
typedef int32 int32_t;

/// A typedef for an 32bit unsigned integer for use with ISPC code.
///
/// @ingroup tsnc
typedef uint32 uint32_t;
#else
#    include <stdint.h>
#endif  // #ifdef ISPC

/// An invalid handle.
///
/// @ingroup tsnc
#define TSNC_INVALID_HANDLE (0x0)

/// Define a single bit for a bitfield/flags set.
///
/// @ingroup tsnc
#define TSNC_BIT(x) (1 << x)

#ifndef _WIN32
#    define __cdecl
#endif  // #ifndef _WIN32

#ifndef TSNC_DEPRECATED_FUNC
#    define TSNC_DEPRECATED_FUNC(message) __declspec(deprecated(message))
#endif  // #ifndef TSNC_DEPRECATED_FUNC

#ifndef TSNC_DEPRECATED_TYPE
#    define TSNC_DEPRECATED_TYPE(message) __declspec(deprecated(message))
#endif  // #ifndef TSNC_DEPRECATED_TYPE

#ifndef TSNC_SUCCESS
#    define TSNC_SUCCESS(cond) __success(cond)
#endif  // #ifndef TSNC_SUCCESS

/// Typedef for return codes from functions. See Error.h for return codes.
///
/// @ingroup tsnc
typedef int32_t TsncReturnCode;

/// A macro to help definition of interface functions.
///
/// @ingroup tsnc
#ifdef ISPC
#    define TSNC_INTERFACE TsncReturnCode
#else
#    define TSNC_INTERFACE extern TSNC_SUCCESS(return >= 0) TsncReturnCode __cdecl
#endif  // #ifdef ISPC

/// Helper macro for forward declarations of structures to avoid header dependencies.
///
/// @ingroup tsnc
#define TSNC_FORWARD_DECLARE_STRUCT(x) typedef struct x x;

/// Helper macro to define bitfields within a structure.
///
/// @ingroup tsnc
#define TSNC_CODEGEN_BITFIELD(start, end) end - start + 1

/// Helper macro to define a handle type.
///
/// @ingroup tsnc
#define TSNC_DECLARE_HANDLE(type) typedef uintptr_t type

#if defined(_MSC_VER) || defined(__cplusplus)
/// Helper macro to define a restricted pointer.
///
/// @ingroup tsnc
#    define TSNC_RESTRICT __restrict
#else
/// Helper macro to define a restricted pointer.
///
/// @ingroup tsnc
#    define TSNC_RESTRICT restrict
#endif

/// A structure encapsulating a point
///
/// @ingroup tsnc
#ifdef ISPC
uniform struct TsncPoint
{
    uint32 x;  //< The x coordinate of the point.
    uint32 y;  //< The y coordinate of the point.
};
#else
typedef struct TsncPoint
{
    union
    {
        struct
        {
            uint32_t x;  //< The x coordinate of the point.
            uint32_t y;  //< The y coordinate of the point.
        };

        uint32_t coords[2];  //< An array of coordinate values comprising the point.
    };
} TsncPoint;
#endif  // #ifdef ISPC

/// A structure encapsulating a rectangle
///
/// @ingroup tsnc
#ifdef ISPC
uniform struct TsncRectangle
{
    uint32 x;  //< The x coordinate of the rectangle.
    uint32 y;  //< The y coordinate of the rectangle.
    uint32 w;  //< The width of the rectangle.
    uint32 h;  //< The height of the rectangle.
};
#else
typedef struct TsncRectangle
{
    union
    {
        struct
        {
            uint32_t x;  //< The x coordinate of the rectangle.
            uint32_t y;  //< The y coordinate of the rectangle.
            uint32_t w;  //< The width of the rectangle.
            uint32_t h;  //< The height of the rectangle.
        };

        uint32_t coords[4];  //< An array of coordinate values comprising the rectangle.
    };
} TsncRectangle;
#endif  // #ifdef ISPC

/// A structure encapsulating a single 32bit RGBA color.
///
/// @ingroup tsnc
#ifdef ISPC
uniform struct TsncColorRgba8
{
    uint8_t r;  ///< The red component of the color.
    uint8_t g;  ///< The green component of the color.
    uint8_t b;  ///< The blue component of the color.
    uint8_t a;  ///< The alpha component of the color.
};
#else
typedef struct TsncColorRgba8
{
    union
    {
        struct
        {
            uint8_t r;  ///< The red component of the color.
            uint8_t g;  ///< The green component of the color.
            uint8_t b;  ///< The blue component of the color.
            uint8_t a;  ///< The alpha component of the color.
        };

        uint32_t value;
    };
} TsncColorRgba8;
#endif  // #ifdef ISPC
