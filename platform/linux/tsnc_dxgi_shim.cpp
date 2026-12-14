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

// Linux implementation of the minimal DXGI stand-in declared in include/dxgi1_6.h.

#include <dxgi1_6.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

struct TsncDxgiFactoryState
{
    uint32_t                    physicalDeviceCount;
    VkPhysicalDeviceProperties* properties;
    VkDeviceSize*               deviceLocalMemory;
    VkDeviceSize*               hostVisibleMemory;
};

static bool allowSoftwareAdapters()
{
    const char* value = getenv("TSNC_ALLOW_SOFTWARE_ADAPTERS");
    return value && value[0] != '\0' && strcmp(value, "0") != 0;
}

static HRESULT enumeratePhysicalDevices(TsncDxgiFactoryState* state)
{
    VkApplicationInfo applicationInfo = {};
    applicationInfo.sType             = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    applicationInfo.pApplicationName  = "tsnc";
    applicationInfo.apiVersion        = VK_API_VERSION_1_1;

    VkInstanceCreateInfo instanceInfo = {};
    instanceInfo.sType                = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instanceInfo.pApplicationInfo     = &applicationInfo;

    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&instanceInfo, NULL, &instance) != VK_SUCCESS)
        return E_FAIL;

    uint32_t count = 0;
    if (vkEnumeratePhysicalDevices(instance, &count, NULL) != VK_SUCCESS)
    {
        vkDestroyInstance(instance, NULL);
        return E_FAIL;
    }

    VkPhysicalDevice* devices   = (VkPhysicalDevice*)calloc(count ? count : 1, sizeof(VkPhysicalDevice));
    state->properties           = (VkPhysicalDeviceProperties*)calloc(count ? count : 1, sizeof(VkPhysicalDeviceProperties));
    state->deviceLocalMemory    = (VkDeviceSize*)calloc(count ? count : 1, sizeof(VkDeviceSize));
    state->hostVisibleMemory    = (VkDeviceSize*)calloc(count ? count : 1, sizeof(VkDeviceSize));
    if (!devices || !state->properties || !state->deviceLocalMemory || !state->hostVisibleMemory)
    {
        free(devices);
        vkDestroyInstance(instance, NULL);
        return E_OUTOFMEMORY;
    }

    if (count > 0 && vkEnumeratePhysicalDevices(instance, &count, devices) < 0)
    {
        free(devices);
        vkDestroyInstance(instance, NULL);
        return E_FAIL;
    }

    for (uint32_t deviceIndex = 0; deviceIndex < count; ++deviceIndex)
    {
        vkGetPhysicalDeviceProperties(devices[deviceIndex], &state->properties[deviceIndex]);

        VkPhysicalDeviceMemoryProperties memoryProperties;
        vkGetPhysicalDeviceMemoryProperties(devices[deviceIndex], &memoryProperties);
        for (uint32_t heapIndex = 0; heapIndex < memoryProperties.memoryHeapCount; ++heapIndex)
        {
            if (memoryProperties.memoryHeaps[heapIndex].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)
                state->deviceLocalMemory[deviceIndex] += memoryProperties.memoryHeaps[heapIndex].size;
            else
                state->hostVisibleMemory[deviceIndex] += memoryProperties.memoryHeaps[heapIndex].size;
        }
    }

    state->physicalDeviceCount = count;
    free(devices);
    vkDestroyInstance(instance, NULL);
    return S_OK;
}

HRESULT CreateDXGIFactory2(UINT flags, REFIID iid, void** outFactory)
{
    (void)flags;
    (void)iid;

    if (!outFactory)
        return E_POINTER;
    *outFactory = NULL;

    TsncDxgiFactoryState* state = (TsncDxgiFactoryState*)calloc(1, sizeof(TsncDxgiFactoryState));
    if (!state)
        return E_OUTOFMEMORY;

    const HRESULT result = enumeratePhysicalDevices(state);
    if (FAILED(result))
    {
        free(state->properties);
        free(state->deviceLocalMemory);
        free(state->hostVisibleMemory);
        free(state);
        return result;
    }

    IDXGIFactory4* factory = new IDXGIFactory4();
    factory->state          = state;
    factory->referenceCount = 1;
    *outFactory             = factory;
    return S_OK;
}

HRESULT IDXGIFactory4::EnumAdapters1(UINT adapterIndex, IDXGIAdapter1** outAdapter)
{
    if (!outAdapter)
        return E_POINTER;
    *outAdapter = NULL;

    if (adapterIndex >= state->physicalDeviceCount)
        return DXGI_ERROR_NOT_FOUND;

    const VkPhysicalDeviceProperties* properties = &state->properties[adapterIndex];

    IDXGIAdapter1* adapter     = new IDXGIAdapter1();
    adapter->vulkanDeviceIndex = adapterIndex;
    adapter->referenceCount    = 1;
    memset(&adapter->description, 0, sizeof(adapter->description));

    DXGI_ADAPTER_DESC1* description = &adapter->description;
    snprintf(description->Description, sizeof(description->Description), "%s", properties->deviceName);
    description->VendorId             = properties->vendorID;
    description->DeviceId             = properties->deviceID;
    description->DedicatedVideoMemory = (SIZE_T)state->deviceLocalMemory[adapterIndex];
    description->SharedSystemMemory   = (SIZE_T)state->hostVisibleMemory[adapterIndex];
    description->AdapterLuid.LowPart  = adapterIndex;
    description->AdapterLuid.HighPart = 0;

    // Like WARP on Windows, CPU implementations (e.g. Mesa lavapipe) are reported as software
    // adapters and skipped by the tools, unless TSNC_ALLOW_SOFTWARE_ADAPTERS=1 is set.
    if (properties->deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && !allowSoftwareAdapters())
        description->Flags = DXGI_ADAPTER_FLAG_SOFTWARE;

    *outAdapter = adapter;
    return S_OK;
}

ULONG IDXGIFactory4::AddRef()
{
    return ++referenceCount;
}

ULONG IDXGIFactory4::Release()
{
    const ULONG count = --referenceCount;
    if (count == 0)
    {
        free(state->properties);
        free(state->deviceLocalMemory);
        free(state->hostVisibleMemory);
        free(state);
        delete this;
    }
    return count;
}

HRESULT IDXGIAdapter1::GetDesc1(DXGI_ADAPTER_DESC1* outDescription)
{
    if (!outDescription)
        return E_POINTER;
    *outDescription = description;
    return S_OK;
}

ULONG IDXGIAdapter1::AddRef()
{
    return ++referenceCount;
}

ULONG IDXGIAdapter1::Release()
{
    const ULONG count = --referenceCount;
    if (count == 0)
        delete this;
    return count;
}

HRESULT D3D12CreateDevice(IDXGIAdapter1* adapter, D3D_FEATURE_LEVEL minimumFeatureLevel, REFIID iid, void** outDevice)
{
    if (adapter)
    {
        // vkd3d-proton reads this on every device creation and indexes the raw Vulkan
        // physical-device list, which is the order EnumAdapters1() reports.
        char index[16];
        snprintf(index, sizeof(index), "%u", adapter->vulkanDeviceIndex);
        setenv("VKD3D_VULKAN_DEVICE", index, 1);
    }

    return D3D12CreateDevice((IUnknown*)NULL, minimumFeatureLevel, iid, outDevice);
}

int WideCharToMultiByte(UINT codePage, DWORD flags, const char* source, int sourceLength, char* destination, int destinationSize, const char* defaultCharacter, BOOL* usedDefaultCharacter)
{
    (void)codePage;
    (void)flags;
    (void)defaultCharacter;

    if (usedDefaultCharacter)
        *usedDefaultCharacter = FALSE;
    if (!source || !destination || destinationSize <= 0)
        return 0;

    size_t length = sourceLength < 0 ? strlen(source) : (size_t)sourceLength;
    if (length >= (size_t)destinationSize)
        length = (size_t)destinationSize - 1;
    memcpy(destination, source, length);
    destination[length] = '\0';
    return (int)length + 1;
}
