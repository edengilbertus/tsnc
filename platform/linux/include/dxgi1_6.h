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

// Linux: a minimal stand-in for the DXGI adapter-enumeration API used by the command line tools.
//
// There is no DXGI on Linux. Adapters are enumerated through Vulkan (the same physical devices
// vkd3d-proton sees, in the same order), and D3D12CreateDevice() is given an overload taking an
// adapter, which selects that physical device through vkd3d-proton's VKD3D_VULKAN_DEVICE.
//
// Only the members the tools use are implemented. Adapter descriptions are UTF-8 (not UTF-16),
// and WideCharToMultiByte() below simply copies them.

#pragma once

#include <d3d12.h>

typedef struct TsncDxgiLuid
{
    DWORD LowPart;
    LONG  HighPart;
} TsncDxgiLuid;

typedef struct DXGI_ADAPTER_DESC1
{
    char         Description[256];
    UINT         VendorId;
    UINT         DeviceId;
    UINT         SubSysId;
    UINT         Revision;
    SIZE_T       DedicatedVideoMemory;
    SIZE_T       DedicatedSystemMemory;
    SIZE_T       SharedSystemMemory;
    TsncDxgiLuid AdapterLuid;
    UINT         Flags;
} DXGI_ADAPTER_DESC1;

enum
{
    DXGI_ADAPTER_FLAG_NONE     = 0,
    DXGI_ADAPTER_FLAG_REMOTE   = 1,
    DXGI_ADAPTER_FLAG_SOFTWARE = 2
};

#ifndef CP_ACP
#    define CP_ACP (0)
#endif
#ifndef CP_UTF8
#    define CP_UTF8 (65001)
#endif

struct TsncDxgiFactoryState;

class IDXGIAdapter1
{
public:
    HRESULT GetDesc1(DXGI_ADAPTER_DESC1* outDescription);
    ULONG   AddRef();
    ULONG   Release();

    UINT               vulkanDeviceIndex;
    DXGI_ADAPTER_DESC1 description;
    ULONG              referenceCount;
};

class IDXGIFactory4
{
public:
    HRESULT EnumAdapters1(UINT adapterIndex, IDXGIAdapter1** outAdapter);
    ULONG   AddRef();
    ULONG   Release();

    TsncDxgiFactoryState* state;
    ULONG                 referenceCount;
};

// IID for IID_PPV_ARGS(&factory); the value matches the Windows IDXGIFactory4 IID.
__CRT_UUID_DECL(IDXGIFactory4, 0x1bc6ea02, 0xef36, 0x464f, 0xbf, 0x0c, 0x21, 0xca, 0x39, 0xe5, 0x16, 0x8a)

HRESULT CreateDXGIFactory2(UINT flags, REFIID iid, void** outFactory);

// Creates a D3D12 device on the Vulkan physical device backing the adapter.
HRESULT D3D12CreateDevice(IDXGIAdapter1* adapter, D3D_FEATURE_LEVEL minimumFeatureLevel, REFIID iid, void** outDevice);

// Copies a UTF-8 adapter description. Mirrors the Win32 signature used by the tools.
int WideCharToMultiByte(UINT codePage, DWORD flags, const char* source, int sourceLength, char* destination, int destinationSize, const char* defaultCharacter, BOOL* usedDefaultCharacter);
