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

// Linux: Direct3D 12 is provided by vkd3d-proton (D3D12 implemented on top of Vulkan).
// This wrapper maps <d3d12.h> to the vkd3d-proton native headers and adds the few helpers the
// Windows SDK headers provide that vkd3d-proton's do not.

#pragma once

#ifndef NOMINMAX
#    define NOMINMAX
#endif

// vkd3d-proton implements COM methods that return structures (for example
// GetGPUDescriptorHandleForHeapStart) with the MSVC convention: a hidden pointer to the result.
// GCC/Clang would otherwise return small structures in registers, silently corrupting the
// result. This makes the widl-generated C++ wrappers use the explicit-pointer form.
#ifndef WIDL_EXPLICIT_AGGREGATE_RETURNS
#    define WIDL_EXPLICIT_AGGREGATE_RETURNS
#endif

// The widl-generated headers include <windows.h> unless COM_NO_WINDOWS_H is defined;
// vkd3d_windows.h provides the Windows types instead.
#ifndef COM_NO_WINDOWS_H
#    define COM_NO_WINDOWS_H
#endif
#include <vkd3d_windows.h>
#include <vkd3d_d3d12.h>
#include <vkd3d_d3d12sdklayers.h>

// Added to D3D12_COMPARISON_FUNC by newer Agility SDKs ("no comparison"); vkd3d-proton's headers
// predate it. Only meaningful for comparison samplers, where it is never used by the SDK.
#ifndef D3D12_COMPARISON_FUNC_NONE
#    define D3D12_COMPARISON_FUNC_NONE ((D3D12_COMPARISON_FUNC)0)
#endif

#ifdef __cplusplus
#    ifndef IID_PPV_ARGS
#        define IID_PPV_ARGS(pp) __uuidof(**(pp)), reinterpret_cast<void**>(pp)
#    endif
#endif

// Debug object names are UTF-16 (WCHAR) on vkd3d-proton but wchar_t is 32-bit on Linux, so the
// SDK routes SetName() through this macro, which is a no-op here.
#ifndef TSNC_D3D12_SET_NAME
#    define TSNC_D3D12_SET_NAME(object, name) ((void)(object))
#endif
