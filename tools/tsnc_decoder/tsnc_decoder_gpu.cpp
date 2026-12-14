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

#include "tsnc_decoder_gpu.h"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <host/tsnc_shared/tsnc_bc1.h>
#include <host/tsnc_shared/tsnc_half.h>
#include <host/tsnc_shared/tsnc_texture.h>
#include <host/tsnc_shared/tsnc_util.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#    pragma comment(lib, "d3d12.lib")
#    pragma comment(lib, "dxgi.lib")
#    define TSNC_FENCE_EVENT(event) (event)
#else
// vkd3d-proton blocks inside SetEventOnCompletion() when given a NULL event.
#    define TSNC_FENCE_EVENT(event) ((HANDLE)NULL)
#endif

enum
{
    GPU_NAME_CAPACITY        = 32,
    GPU_DESCRIPTION_CAPACITY = 512,

    // Must match the numthreads declaration in tsnc_decode.hlsl.
    DECODE_GROUP_WIDTH  = 8,
    DECODE_GROUP_HEIGHT = 8,

    // The fallback inference path loads weights and biases as 4-wide vectors.
    DECODE_VECTOR_WIDTH       = 4,
    DECODE_CHANNELS_PER_IMAGE = 3,

    DECODE_SHADER_RESOURCE_COUNT   = TSNC_TEXTURE_BUNDLE_MAX_LATENTS + (TSNC_TEXTURE_BUNDLE_MAX_LAYERS * 2),
    DECODE_OUTPUT_DESCRIPTOR_INDEX = DECODE_SHADER_RESOURCE_COUNT,
    DECODE_DESCRIPTOR_COUNT        = DECODE_SHADER_RESOURCE_COUNT + 1
};

// Root constants shared with the DecodeConstants cbuffer in tsnc_decode.hlsl.
typedef struct DecodeConstants
{
    uint32_t outputWidth;
    uint32_t outputHeight;
    uint32_t outputImageCount;
    uint32_t reserved;
    float    latentMipSelection[TSNC_TEXTURE_BUNDLE_MAX_LATENTS][4];
} DecodeConstants;

#define DECLARE_DECODE_SHADER(LAYER0_OUTPUT, LAYER1_OUTPUT, LAYER2_OUTPUT, ACTIVATION)                             \
    extern const unsigned char s_tsnc_decode_##LAYER0_OUTPUT##_##LAYER1_OUTPUT##_##LAYER2_OUTPUT##_##ACTIVATION[]; \
    extern const size_t        s_tsnc_decode_##LAYER0_OUTPUT##_##LAYER1_OUTPUT##_##LAYER2_OUTPUT##_##ACTIVATION##_size;

#define DECLARE_DECODE_ACTIVATIONS(LAYER0_OUTPUT, LAYER1_OUTPUT, LAYER2_OUTPUT) \
    DECLARE_DECODE_SHADER(LAYER0_OUTPUT, LAYER1_OUTPUT, LAYER2_OUTPUT, relu)    \
    DECLARE_DECODE_SHADER(LAYER0_OUTPUT, LAYER1_OUTPUT, LAYER2_OUTPUT, silu)    \
    DECLARE_DECODE_SHADER(LAYER0_OUTPUT, LAYER1_OUTPUT, LAYER2_OUTPUT, gelu)

#define DECLARE_DECODE_OUTPUTS(LAYER0_OUTPUT, LAYER1_OUTPUT)    \
    DECLARE_DECODE_ACTIVATIONS(LAYER0_OUTPUT, LAYER1_OUTPUT, 6) \
    DECLARE_DECODE_ACTIVATIONS(LAYER0_OUTPUT, LAYER1_OUTPUT, 9) \
    DECLARE_DECODE_ACTIVATIONS(LAYER0_OUTPUT, LAYER1_OUTPUT, 12)

extern "C"
{
DECLARE_DECODE_OUTPUTS(16, 16)
DECLARE_DECODE_OUTPUTS(16, 32)
DECLARE_DECODE_OUTPUTS(16, 64)
DECLARE_DECODE_OUTPUTS(32, 16)
DECLARE_DECODE_OUTPUTS(32, 32)
DECLARE_DECODE_OUTPUTS(32, 64)
DECLARE_DECODE_OUTPUTS(64, 16)
DECLARE_DECODE_OUTPUTS(64, 32)
DECLARE_DECODE_OUTPUTS(64, 64)
}

#undef DECLARE_DECODE_OUTPUTS
#undef DECLARE_DECODE_ACTIVATIONS
#undef DECLARE_DECODE_SHADER

struct GpuDecodeContext
{
    TsncTextureBundle*         textureBundle;
    IDXGIFactory4*             factory;
    IDXGIAdapter1*             adapter;
    ID3D12Device*              device;
    ID3D12CommandQueue*        commandQueue;
    ID3D12CommandAllocator*    commandAllocator;
    ID3D12GraphicsCommandList* commandList;
    ID3D12Fence*               fence;
    HANDLE                     fenceEvent;
    uint64_t                   fenceValue;
    ID3D12DescriptorHeap*      descriptorHeap;
    ID3D12RootSignature*       rootSignature;
    ID3D12PipelineState*       pipelineState;
    ID3D12Resource*            latentTextures[TSNC_TEXTURE_BUNDLE_MAX_LATENTS];
    ID3D12Resource*            weightBuffers[TSNC_TEXTURE_BUNDLE_MAX_LAYERS];
    ID3D12Resource*            biasBuffers[TSNC_TEXTURE_BUNDLE_MAX_LAYERS];
    ID3D12Resource*            outputBuffer;
    ID3D12Resource*            readbackBuffer;
    uint64_t                   outputBufferSize;
    uint32_t                   descriptorSize;
    uint32_t                   latentCount;
    uint32_t                   layerCount;
    uint32_t                   outputImageCount;
    uint32_t                   latentMipCounts[TSNC_TEXTURE_BUNDLE_MAX_LATENTS];
};

#define GPU_RELEASE(OBJECT)      \
    do                           \
    {                            \
        if (OBJECT)              \
        {                        \
            (OBJECT)->Release(); \
            (OBJECT) = NULL;     \
        }                        \
    }                            \
    while (0)

static bool formatGpuName(uint32_t gpuIndex, char* outGpuName, size_t gpuNameCapacity)
{
    return sprintf_s(outGpuName, gpuNameCapacity, "gpu-%u", gpuIndex) > 0;
}

bool gpuDecodeParseGpuName(const char* gpuName, uint32_t* outGpuIndex)
{
    static const char prefix[] = "gpu-";
    if (!gpuName || !outGpuIndex || strncmp(gpuName, prefix, sizeof(prefix) - 1) != 0 || gpuName[sizeof(prefix) - 1] == '\0')
        return false;

    const char* currentCharacter = gpuName + sizeof(prefix) - 1;
    if (currentCharacter[0] == '0' && currentCharacter[1] != '\0')
        return false;

    uint32_t gpuIndex = 0;
    while (*currentCharacter != '\0')
    {
        if (*currentCharacter < '0' || *currentCharacter > '9')
            return false;

        const uint32_t digit = (uint32_t)(*currentCharacter - '0');
        if (gpuIndex > (UINT32_MAX - digit) / 10)
            return false;

        gpuIndex = gpuIndex * 10 + digit;
        currentCharacter++;
    }

    *outGpuIndex = gpuIndex;
    return true;
}

static void getGpuDescription(const DXGI_ADAPTER_DESC1* adapterDescription, char* outDescription, size_t descriptionCapacity)
{
    if (WideCharToMultiByte(CP_UTF8, 0, adapterDescription->Description, -1, outDescription, (int32_t)descriptionCapacity, NULL, NULL) == 0)
        strcpy_s(outDescription, descriptionCapacity, "Unknown GPU");
}

static HRESULT getNextCompatibleGpu(IDXGIFactory4* factory, uint32_t* nextAdapterIndex, IDXGIAdapter1** outAdapter, ID3D12Device** outDevice, DXGI_ADAPTER_DESC1* outAdapterDescription)
{
    *outAdapter = NULL;
    *outDevice  = NULL;
    memset(outAdapterDescription, 0, sizeof(*outAdapterDescription));

    for (;;)
    {
        IDXGIAdapter1* adapter           = NULL;
        const HRESULT  enumerationResult = factory->EnumAdapters1(*nextAdapterIndex, &adapter);
        if (enumerationResult != S_OK)
            return enumerationResult;
        (*nextAdapterIndex)++;

        DXGI_ADAPTER_DESC1 adapterDescription = {};
        const HRESULT      descriptionResult  = adapter->GetDesc1(&adapterDescription);
        if (descriptionResult != S_OK || (adapterDescription.Flags & DXGI_ADAPTER_FLAG_SOFTWARE))
        {
            adapter->Release();
            continue;
        }

        ID3D12Device* device = NULL;
        if (D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)) != S_OK)
        {
            if (device)
                device->Release();
            adapter->Release();
            continue;
        }

        *outAdapter            = adapter;
        *outDevice             = device;
        *outAdapterDescription = adapterDescription;
        return S_OK;
    }
}

static HRESULT selectCompatibleGpu(IDXGIFactory4* factory, uint32_t selectedGpuIndex, IDXGIAdapter1** outAdapter, ID3D12Device** outDevice, DXGI_ADAPTER_DESC1* outAdapterDescription)
{
    uint32_t nextAdapterIndex = 0;
    for (uint32_t currentGpuIndex = 0;; ++currentGpuIndex)
    {
        IDXGIAdapter1*     adapter            = NULL;
        ID3D12Device*      device             = NULL;
        DXGI_ADAPTER_DESC1 adapterDescription = {};
        const HRESULT      result             = getNextCompatibleGpu(factory, &nextAdapterIndex, &adapter, &device, &adapterDescription);
        if (result != S_OK)
            return result;

        if (currentGpuIndex == selectedGpuIndex)
        {
            *outAdapter            = adapter;
            *outDevice             = device;
            *outAdapterDescription = adapterDescription;
            return S_OK;
        }

        device->Release();
        adapter->Release();
    }
}

TsncReturnCode gpuDecodeListGpus(TsncCliLogger* logger)
{
    IDXGIFactory4* factory       = NULL;
    const HRESULT  factoryResult = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    if (factoryResult != S_OK)
    {
        tsncCliLoggerWriteError(logger, "Error: Could not create a DXGI factory.\n");
        return TSNC_ERROR_DX12_ERROR;
    }

    uint32_t nextAdapterIndex = 0;
    uint32_t gpuCount         = 0;
    HRESULT  enumerationResult;
    tsncCliLoggerWriteOutput(logger, "Compatible GPUs:\n");
    for (;;)
    {
        IDXGIAdapter1*     adapter            = NULL;
        ID3D12Device*      device             = NULL;
        DXGI_ADAPTER_DESC1 adapterDescription = {};
        enumerationResult                     = getNextCompatibleGpu(factory, &nextAdapterIndex, &adapter, &device, &adapterDescription);
        if (enumerationResult != S_OK)
            break;

        char gpuName[GPU_NAME_CAPACITY];
        char gpuDescription[GPU_DESCRIPTION_CAPACITY];
        if (!formatGpuName(gpuCount, gpuName, TSNC_ARRAY_ELEMENT_COUNT(gpuName)))
        {
            device->Release();
            adapter->Release();
            factory->Release();
            tsncCliLoggerWriteError(logger, "Error: Could not format a GPU name.\n");
            return TSNC_ERROR_INVALID_ARGUMENT;
        }
        getGpuDescription(&adapterDescription, gpuDescription, TSNC_ARRAY_ELEMENT_COUNT(gpuDescription));

        tsncCliLoggerWriteOutput(logger,
                                 "%s\n"
                                 "  Description: %s\n"
                                 "  Vendor ID: 0x%04x\n"
                                 "  Device ID: 0x%04x\n"
                                 "  Adapter LUID: 0x%08x%08x\n"
                                 "  Dedicated video memory: %llu MiB\n"
                                 "  Shared system memory: %llu MiB\n",
                                 gpuName,
                                 gpuDescription,
                                 adapterDescription.VendorId,
                                 adapterDescription.DeviceId,
                                 (uint32_t)adapterDescription.AdapterLuid.HighPart,
                                 adapterDescription.AdapterLuid.LowPart,
                                 (unsigned long long)(adapterDescription.DedicatedVideoMemory / (1024ull * 1024ull)),
                                 (unsigned long long)(adapterDescription.SharedSystemMemory / (1024ull * 1024ull)));

        device->Release();
        adapter->Release();
        gpuCount++;
    }

    factory->Release();

    if (enumerationResult != DXGI_ERROR_NOT_FOUND)
    {
        tsncCliLoggerWriteError(logger, "Error: Could not enumerate DXGI adapters (0x%08x).\n", (uint32_t)enumerationResult);
        return TSNC_ERROR_DX12_ERROR;
    }

    if (gpuCount == 0)
        tsncCliLoggerWriteOutput(logger, "No compatible GPUs found.\n");

    return TSNC_OK;
}

static D3D12_HEAP_PROPERTIES makeHeapProperties(D3D12_HEAP_TYPE heapType)
{
    D3D12_HEAP_PROPERTIES heapProperties = {};
    heapProperties.Type                  = heapType;
    heapProperties.CPUPageProperty       = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    heapProperties.MemoryPoolPreference  = D3D12_MEMORY_POOL_UNKNOWN;
    heapProperties.CreationNodeMask      = 1;
    heapProperties.VisibleNodeMask       = 1;
    return heapProperties;
}

static D3D12_RESOURCE_DESC makeBufferDescription(uint64_t sizeInBytes, D3D12_RESOURCE_FLAGS flags)
{
    D3D12_RESOURCE_DESC bufferDescription = {};
    bufferDescription.Dimension           = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDescription.Width               = sizeInBytes;
    bufferDescription.Height              = 1;
    bufferDescription.DepthOrArraySize    = 1;
    bufferDescription.MipLevels           = 1;
    bufferDescription.Format              = DXGI_FORMAT_UNKNOWN;
    bufferDescription.SampleDesc.Count    = 1;
    bufferDescription.Layout              = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bufferDescription.Flags               = flags;
    return bufferDescription;
}

static D3D12_RESOURCE_BARRIER makeTransition(ID3D12Resource* resource, D3D12_RESOURCE_STATES stateBefore, D3D12_RESOURCE_STATES stateAfter)
{
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource   = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = stateBefore;
    barrier.Transition.StateAfter  = stateAfter;
    return barrier;
}

static D3D12_CPU_DESCRIPTOR_HANDLE getCpuDescriptorHandle(GpuDecodeContext* context, uint32_t descriptorIndex)
{
    D3D12_CPU_DESCRIPTOR_HANDLE handle = context->descriptorHeap->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += (SIZE_T)descriptorIndex * context->descriptorSize;
    return handle;
}

static TsncReturnCode waitForGpu(GpuDecodeContext* context)
{
    const uint64_t signalValue = ++context->fenceValue;

    TSNC_RETURN_ON_ERROR(context->commandQueue->Signal(context->fence, signalValue) == S_OK, TSNC_ERROR_DX12_ERROR);

    if (context->fence->GetCompletedValue() < signalValue)
    {
        TSNC_RETURN_ON_ERROR(context->fence->SetEventOnCompletion(signalValue, TSNC_FENCE_EVENT(context->fenceEvent)) == S_OK, TSNC_ERROR_DX12_ERROR);
#ifdef _WIN32
        WaitForSingleObject(context->fenceEvent, INFINITE);
#endif
    }

    return TSNC_OK;
}

static TsncReturnCode submitAndWait(GpuDecodeContext* context)
{
    TSNC_RETURN_ON_ERROR(context->commandList->Close() == S_OK, TSNC_ERROR_DX12_ERROR);

    ID3D12CommandList* commandLists[] = {context->commandList};
    context->commandQueue->ExecuteCommandLists(1, commandLists);

    const TsncReturnCode returnCode = waitForGpu(context);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    TSNC_RETURN_ON_ERROR(context->commandAllocator->Reset() == S_OK, TSNC_ERROR_DX12_ERROR);
    TSNC_RETURN_ON_ERROR(context->commandList->Reset(context->commandAllocator, context->pipelineState) == S_OK, TSNC_ERROR_DX12_ERROR);

    return TSNC_OK;
}

static TsncReturnCode selectDecodeShader(GpuDecodeContext* context, const unsigned char** outShaderBytecode, size_t* outShaderBytecodeSize)
{
    TSNC_RETURN_ON_ERROR(context, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outShaderBytecode, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outShaderBytecodeSize, TSNC_ERROR_NULL_POINTER);

    *outShaderBytecode     = NULL;
    *outShaderBytecodeSize = 0;

    TsncReturnCode returnCode = TSNC_OK;

    uint32_t layerInputCounts[TSNC_TEXTURE_BUNDLE_MAX_LAYERS]  = {};
    uint32_t layerOutputCounts[TSNC_TEXTURE_BUNDLE_MAX_LAYERS] = {};
    for (uint32_t currentLayerIndex = 0; currentLayerIndex < context->layerCount; ++currentLayerIndex)
    {
        TsncNetworkLayer* currentLayer = NULL;
        returnCode                     = tsncTextureBundleGetNetworkLayerAtIndex(context->textureBundle, currentLayerIndex, &currentLayer);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncNetworkLayerGetInputCount(currentLayer, &layerInputCounts[currentLayerIndex]);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncNetworkLayerGetOutputCount(currentLayer, &layerOutputCounts[currentLayerIndex]);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    TsncActiviationFunction activationFunction = TSNC_ACTIVATION_FUNCTION_RELU;
    returnCode                                 = tsncTextureBundleGetActivationFunction(context->textureBundle, &activationFunction);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    TSNC_RETURN_ON_ERROR(layerInputCounts[0] == 12, TSNC_ERROR_INVALID_FORMAT);
    TSNC_RETURN_ON_ERROR(layerInputCounts[1] == layerOutputCounts[0], TSNC_ERROR_INVALID_FORMAT);
    TSNC_RETURN_ON_ERROR(layerInputCounts[2] == layerOutputCounts[1], TSNC_ERROR_INVALID_FORMAT);
    TSNC_RETURN_ON_ERROR(layerOutputCounts[2] == context->outputImageCount * DECODE_CHANNELS_PER_IMAGE, TSNC_ERROR_INVALID_FORMAT);

#define SELECT_DECODE_SHADER(LAYER0_OUTPUT, LAYER1_OUTPUT, LAYER2_OUTPUT, ACTIVATION_ENUM, ACTIVATION_NAME)                                                                                          \
    if (layerOutputCounts[0] == LAYER0_OUTPUT && layerOutputCounts[1] == LAYER1_OUTPUT && layerOutputCounts[2] == LAYER2_OUTPUT && activationFunction == TSNC_ACTIVATION_FUNCTION_##ACTIVATION_ENUM) \
    {                                                                                                                                                                                                \
        *outShaderBytecode     = s_tsnc_decode_##LAYER0_OUTPUT##_##LAYER1_OUTPUT##_##LAYER2_OUTPUT##_##ACTIVATION_NAME;                                                                              \
        *outShaderBytecodeSize = s_tsnc_decode_##LAYER0_OUTPUT##_##LAYER1_OUTPUT##_##LAYER2_OUTPUT##_##ACTIVATION_NAME##_size;                                                                       \
        return TSNC_OK;                                                                                                                                                                              \
    }

#define SELECT_DECODE_ACTIVATIONS(LAYER0_OUTPUT, LAYER1_OUTPUT, LAYER2_OUTPUT)    \
    SELECT_DECODE_SHADER(LAYER0_OUTPUT, LAYER1_OUTPUT, LAYER2_OUTPUT, RELU, relu) \
    SELECT_DECODE_SHADER(LAYER0_OUTPUT, LAYER1_OUTPUT, LAYER2_OUTPUT, SILU, silu) \
    SELECT_DECODE_SHADER(LAYER0_OUTPUT, LAYER1_OUTPUT, LAYER2_OUTPUT, GELU, gelu)

#define SELECT_DECODE_OUTPUTS(LAYER0_OUTPUT, LAYER1_OUTPUT)    \
    SELECT_DECODE_ACTIVATIONS(LAYER0_OUTPUT, LAYER1_OUTPUT, 6) \
    SELECT_DECODE_ACTIVATIONS(LAYER0_OUTPUT, LAYER1_OUTPUT, 9) \
    SELECT_DECODE_ACTIVATIONS(LAYER0_OUTPUT, LAYER1_OUTPUT, 12)

    SELECT_DECODE_OUTPUTS(16, 16)
    SELECT_DECODE_OUTPUTS(16, 32)
    SELECT_DECODE_OUTPUTS(16, 64)
    SELECT_DECODE_OUTPUTS(32, 16)
    SELECT_DECODE_OUTPUTS(32, 32)
    SELECT_DECODE_OUTPUTS(32, 64)
    SELECT_DECODE_OUTPUTS(64, 16)
    SELECT_DECODE_OUTPUTS(64, 32)
    SELECT_DECODE_OUTPUTS(64, 64)

#undef SELECT_DECODE_OUTPUTS
#undef SELECT_DECODE_ACTIVATIONS
#undef SELECT_DECODE_SHADER

    return TSNC_ERROR_INVALID_FORMAT;
}

static TsncReturnCode createRootSignature(GpuDecodeContext* context, TsncCliLogger* logger)
{
    const uint32_t shaderResourceCount = DECODE_SHADER_RESOURCE_COUNT;

    D3D12_DESCRIPTOR_RANGE descriptorRanges[2]            = {};
    descriptorRanges[0].RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    descriptorRanges[0].NumDescriptors                    = shaderResourceCount;
    descriptorRanges[0].BaseShaderRegister                = 0;
    descriptorRanges[0].RegisterSpace                     = 0;
    descriptorRanges[0].OffsetInDescriptorsFromTableStart = 0;
    descriptorRanges[1].RangeType                         = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    descriptorRanges[1].NumDescriptors                    = 1;
    descriptorRanges[1].BaseShaderRegister                = 0;
    descriptorRanges[1].RegisterSpace                     = 0;
    descriptorRanges[1].OffsetInDescriptorsFromTableStart = shaderResourceCount;

    D3D12_ROOT_PARAMETER rootParameters[2]                = {};
    rootParameters[0].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    rootParameters[0].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_ALL;
    rootParameters[0].DescriptorTable.NumDescriptorRanges = TSNC_ARRAY_ELEMENT_COUNT(descriptorRanges);
    rootParameters[0].DescriptorTable.pDescriptorRanges   = descriptorRanges;
    rootParameters[1].ParameterType                       = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    rootParameters[1].ShaderVisibility                    = D3D12_SHADER_VISIBILITY_ALL;
    rootParameters[1].Constants.ShaderRegister            = 0;
    rootParameters[1].Constants.RegisterSpace             = 0;
    rootParameters[1].Constants.Num32BitValues            = sizeof(DecodeConstants) / sizeof(uint32_t);

    D3D12_STATIC_SAMPLER_DESC staticSampler = {};
    staticSampler.Filter                    = D3D12_FILTER_MIN_MAG_MIP_POINT;
    staticSampler.AddressU                  = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    staticSampler.AddressV                  = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    staticSampler.AddressW                  = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    staticSampler.ComparisonFunc            = D3D12_COMPARISON_FUNC_NEVER;
    staticSampler.BorderColor               = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
    staticSampler.MinLOD                    = 0.0f;
    staticSampler.MaxLOD                    = D3D12_FLOAT32_MAX;
    staticSampler.ShaderRegister            = 0;
    staticSampler.RegisterSpace             = 0;
    staticSampler.ShaderVisibility          = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC rootSignatureDescription = {};
    rootSignatureDescription.NumParameters             = TSNC_ARRAY_ELEMENT_COUNT(rootParameters);
    rootSignatureDescription.pParameters               = rootParameters;
    rootSignatureDescription.NumStaticSamplers         = 1;
    rootSignatureDescription.pStaticSamplers           = &staticSampler;
    rootSignatureDescription.Flags                     = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    ID3DBlob*     serializedRootSignature = NULL;
    ID3DBlob*     serializationErrors     = NULL;
    const HRESULT serializeResult         = D3D12SerializeRootSignature(&rootSignatureDescription, D3D_ROOT_SIGNATURE_VERSION_1_0, &serializedRootSignature, &serializationErrors);
    if (serializeResult != S_OK)
    {
        if (serializationErrors)
            tsncCliLoggerWriteError(logger, "Error: Could not serialize the decode root signature.\n%s\n", (const char*)serializationErrors->GetBufferPointer());
        else
            tsncCliLoggerWriteError(logger, "Error: Could not serialize the decode root signature.\n");

        GPU_RELEASE(serializationErrors);
        GPU_RELEASE(serializedRootSignature);
        return TSNC_ERROR_DX12_ERROR;
    }

    const HRESULT createResult = context->device->CreateRootSignature(0, serializedRootSignature->GetBufferPointer(), serializedRootSignature->GetBufferSize(), IID_PPV_ARGS(&context->rootSignature));

    GPU_RELEASE(serializationErrors);
    GPU_RELEASE(serializedRootSignature);

    TSNC_RETURN_ON_ERROR(createResult == S_OK, TSNC_ERROR_DX12_ERROR);

    return TSNC_OK;
}

static TsncReturnCode uploadLatentSurfaces(GpuDecodeContext* context, ID3D12Resource** uploadBuffers)
{
    TsncReturnCode returnCode = TSNC_OK;

    for (uint32_t currentLatentIndex = 0; currentLatentIndex < context->latentCount; ++currentLatentIndex)
    {
        TsncLatentSurface* currentLatentSurface = NULL;
        uint32_t           latentWidth          = 0;
        uint32_t           latentHeight         = 0;
        uint32_t           latentMipCount       = 0;

        returnCode = tsncTextureBundleGetLatentSurfaceAtIndex(context->textureBundle, currentLatentIndex, &currentLatentSurface);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncLatentSurfaceGetWidth(currentLatentSurface, &latentWidth);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncLatentSurfaceGetHeight(currentLatentSurface, &latentHeight);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncLatentSurfaceGetMipCount(currentLatentSurface, &latentMipCount);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        TSNC_RETURN_ON_ERROR(latentMipCount > 0 && latentMipCount <= TSNC_TEXTURE_MAX_MIP_LEVELS, TSNC_ERROR_INVALID_FORMAT);

        context->latentMipCounts[currentLatentIndex] = latentMipCount;

        D3D12_RESOURCE_DESC textureDescription = {};
        textureDescription.Dimension           = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        textureDescription.Width               = latentWidth;
        textureDescription.Height              = latentHeight;
        textureDescription.DepthOrArraySize    = 1;
        textureDescription.MipLevels           = (uint16_t)latentMipCount;
        textureDescription.Format              = DXGI_FORMAT_BC1_UNORM;
        textureDescription.SampleDesc.Count    = 1;
        textureDescription.Layout              = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        textureDescription.Flags               = D3D12_RESOURCE_FLAG_NONE;

        const D3D12_HEAP_PROPERTIES defaultHeapProperties = makeHeapProperties(D3D12_HEAP_TYPE_DEFAULT);
        TSNC_RETURN_ON_ERROR(context->device->CreateCommittedResource(&defaultHeapProperties,
                                                                      D3D12_HEAP_FLAG_NONE,
                                                                      &textureDescription,
                                                                      D3D12_RESOURCE_STATE_COPY_DEST,
                                                                      NULL,
                                                                      IID_PPV_ARGS(&context->latentTextures[currentLatentIndex])) == S_OK,
                             TSNC_ERROR_DX12_ERROR);

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT mipFootprints[TSNC_TEXTURE_MAX_MIP_LEVELS] = {};
        uint32_t                           mipRowCounts[TSNC_TEXTURE_MAX_MIP_LEVELS]  = {};
        uint64_t                           mipRowSizes[TSNC_TEXTURE_MAX_MIP_LEVELS]   = {};
        uint64_t                           uploadBufferSize                           = 0;

        context->device->GetCopyableFootprints(&textureDescription, 0, latentMipCount, 0, mipFootprints, mipRowCounts, mipRowSizes, &uploadBufferSize);

        const D3D12_HEAP_PROPERTIES uploadHeapProperties = makeHeapProperties(D3D12_HEAP_TYPE_UPLOAD);
        const D3D12_RESOURCE_DESC   uploadDescription    = makeBufferDescription(uploadBufferSize, D3D12_RESOURCE_FLAG_NONE);
        TSNC_RETURN_ON_ERROR(context->device->CreateCommittedResource(&uploadHeapProperties,
                                                                      D3D12_HEAP_FLAG_NONE,
                                                                      &uploadDescription,
                                                                      D3D12_RESOURCE_STATE_GENERIC_READ,
                                                                      NULL,
                                                                      IID_PPV_ARGS(&uploadBuffers[currentLatentIndex])) == S_OK,
                             TSNC_ERROR_DX12_ERROR);

        uint8_t* uploadData = NULL;
        TSNC_RETURN_ON_ERROR(uploadBuffers[currentLatentIndex]->Map(0, NULL, (void**)&uploadData) == S_OK, TSNC_ERROR_DX12_ERROR);

        for (uint32_t currentMipIndex = 0; currentMipIndex < latentMipCount; ++currentMipIndex)
        {
            uint32_t mipWidth  = 0;
            uint32_t mipHeight = 0;
            void*    mipData   = NULL;

            returnCode = tsncGetMipDimensionsForMipLevel(currentLatentSurface, currentMipIndex, &mipWidth, &mipHeight);
            TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
            returnCode = tsncLatentSurfaceGetDataForMipLevel(currentLatentSurface, currentMipIndex, &mipData);
            TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

            const uint64_t sourceRowPitch = (uint64_t)(TSNC_ALIGN_UP(mipWidth, TSNC_BC1_BLOCK_WIDTH) / TSNC_BC1_BLOCK_WIDTH) * TSNC_BC1_BLOCK_BYTES;
            const uint32_t sourceRowCount = TSNC_ALIGN_UP(mipHeight, TSNC_BC1_BLOCK_HEIGHT) / TSNC_BC1_BLOCK_HEIGHT;

            if (mipRowSizes[currentMipIndex] != sourceRowPitch || mipRowCounts[currentMipIndex] != sourceRowCount)
            {
                uploadBuffers[currentLatentIndex]->Unmap(0, NULL);
                return TSNC_ERROR_INVALID_FORMAT;
            }

            for (uint32_t currentRowIndex = 0; currentRowIndex < mipRowCounts[currentMipIndex]; ++currentRowIndex)
            {
                void*       destinationRow = uploadData + mipFootprints[currentMipIndex].Offset + ((uint64_t)currentRowIndex * mipFootprints[currentMipIndex].Footprint.RowPitch);
                const void* sourceRow      = TSNC_VOID_PTR_INC(mipData, currentRowIndex * sourceRowPitch);

                memcpy(destinationRow, sourceRow, (size_t)mipRowSizes[currentMipIndex]);
            }
        }

        uploadBuffers[currentLatentIndex]->Unmap(0, NULL);

        for (uint32_t currentMipIndex = 0; currentMipIndex < latentMipCount; ++currentMipIndex)
        {
            D3D12_TEXTURE_COPY_LOCATION destinationLocation = {};
            destinationLocation.pResource                   = context->latentTextures[currentLatentIndex];
            destinationLocation.Type                        = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            destinationLocation.SubresourceIndex            = currentMipIndex;

            D3D12_TEXTURE_COPY_LOCATION sourceLocation = {};
            sourceLocation.pResource                   = uploadBuffers[currentLatentIndex];
            sourceLocation.Type                        = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            sourceLocation.PlacedFootprint             = mipFootprints[currentMipIndex];

            context->commandList->CopyTextureRegion(&destinationLocation, 0, 0, 0, &sourceLocation, NULL);
        }

        const D3D12_RESOURCE_BARRIER barrier = makeTransition(context->latentTextures[currentLatentIndex], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        context->commandList->ResourceBarrier(1, &barrier);

        D3D12_SHADER_RESOURCE_VIEW_DESC shaderResourceViewDescription = {};
        shaderResourceViewDescription.Shader4ComponentMapping         = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        shaderResourceViewDescription.Format                          = DXGI_FORMAT_BC1_UNORM;
        shaderResourceViewDescription.ViewDimension                   = D3D12_SRV_DIMENSION_TEXTURE2D;
        shaderResourceViewDescription.Texture2D.MipLevels             = latentMipCount;

        context->device->CreateShaderResourceView(context->latentTextures[currentLatentIndex], &shaderResourceViewDescription, getCpuDescriptorHandle(context, currentLatentIndex));
    }

    D3D12_SHADER_RESOURCE_VIEW_DESC nullShaderResourceViewDescription = {};
    nullShaderResourceViewDescription.Shader4ComponentMapping         = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nullShaderResourceViewDescription.Format                          = DXGI_FORMAT_BC1_UNORM;
    nullShaderResourceViewDescription.ViewDimension                   = D3D12_SRV_DIMENSION_TEXTURE2D;
    nullShaderResourceViewDescription.Texture2D.MipLevels             = 1;

    for (uint32_t currentLatentIndex = context->latentCount; currentLatentIndex < TSNC_TEXTURE_BUNDLE_MAX_LATENTS; ++currentLatentIndex)
        context->device->CreateShaderResourceView(NULL, &nullShaderResourceViewDescription, getCpuDescriptorHandle(context, currentLatentIndex));

    return TSNC_OK;
}

static TsncReturnCode copyNetworkValuesToFloat(float* destination, const void* source, uint32_t valueCount, TsncValueFormat sourceFormat)
{
    TSNC_RETURN_ON_ERROR(destination, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(source, TSNC_ERROR_NULL_POINTER);

    if (sourceFormat == TSNC_VALUE_FORMAT_FLOAT32)
    {
        memcpy(destination, source, (size_t)valueCount * sizeof(float));
        return TSNC_OK;
    }

    if (sourceFormat == TSNC_VALUE_FORMAT_FLOAT16)
    {
        const TsncFloat16* sourceValues = (const TsncFloat16*)source;
        for (uint32_t currentValueIndex = 0; currentValueIndex < valueCount; ++currentValueIndex)
            destination[currentValueIndex] = tsncFloat16ToFloat32(sourceValues[currentValueIndex]);
        return TSNC_OK;
    }

    return TSNC_ERROR_INVALID_FORMAT;
}

static TsncReturnCode uploadNetworkLayers(GpuDecodeContext* context, ID3D12Resource** weightUploadBuffers, ID3D12Resource** biasUploadBuffers)
{
    TsncReturnCode returnCode = TSNC_OK;

    const D3D12_HEAP_PROPERTIES defaultHeapProperties = makeHeapProperties(D3D12_HEAP_TYPE_DEFAULT);
    const D3D12_HEAP_PROPERTIES uploadHeapProperties  = makeHeapProperties(D3D12_HEAP_TYPE_UPLOAD);

    for (uint32_t currentLayerIndex = 0; currentLayerIndex < context->layerCount; ++currentLayerIndex)
    {
        TsncNetworkLayer* currentLayer              = NULL;
        TsncValueFormat   layerFormat               = TSNC_VALUE_FORMAT_UNKNOWN;
        uint32_t          biasCount                 = 0;
        void*             biasData                  = NULL;
        uint32_t          convertedWeightBufferSize = 0;

        returnCode = tsncTextureBundleGetNetworkLayerAtIndex(context->textureBundle, currentLayerIndex, &currentLayer);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncNetworkLayerGetFormat(currentLayer, &layerFormat);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncNetworkLayerGetBiasCount(currentLayer, &biasCount);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncNetworkLayerGetBiases(currentLayer, &biasData);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncNetworkLayerGetConvertTargetSize(currentLayer, &convertedWeightBufferSize);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

        const uint32_t sourceElementSize = tsncGetValueSizeInBytes(layerFormat);
        TSNC_RETURN_ON_ERROR(sourceElementSize > 0, TSNC_ERROR_INVALID_FORMAT);
        TSNC_RETURN_ON_ERROR((convertedWeightBufferSize % sourceElementSize) == 0, TSNC_ERROR_INVALID_FORMAT);

        const uint32_t weightValueCount = convertedWeightBufferSize / sourceElementSize;
        const uint64_t weightBufferSize = (uint64_t)weightValueCount * sizeof(float);
        const uint64_t biasBufferSize   = (uint64_t)TSNC_ALIGN_UP(biasCount, DECODE_VECTOR_WIDTH) * sizeof(float);
        const uint32_t vectorStride     = DECODE_VECTOR_WIDTH * sizeof(float);

        TSNC_RETURN_ON_ERROR((weightBufferSize % vectorStride) == 0, TSNC_ERROR_INVALID_FORMAT);

        // Expand the converted weights to FP32 so the fallback shader has no native FP16 requirement.
        const D3D12_RESOURCE_DESC weightDescription = makeBufferDescription(weightBufferSize, D3D12_RESOURCE_FLAG_NONE);
        TSNC_RETURN_ON_ERROR(context->device->CreateCommittedResource(&uploadHeapProperties,
                                                                      D3D12_HEAP_FLAG_NONE,
                                                                      &weightDescription,
                                                                      D3D12_RESOURCE_STATE_GENERIC_READ,
                                                                      NULL,
                                                                      IID_PPV_ARGS(&weightUploadBuffers[currentLayerIndex])) == S_OK,
                             TSNC_ERROR_DX12_ERROR);

        float* mappedWeights = NULL;
        TSNC_RETURN_ON_ERROR(weightUploadBuffers[currentLayerIndex]->Map(0, NULL, (void**)&mappedWeights) == S_OK, TSNC_ERROR_DX12_ERROR);

        if (layerFormat == TSNC_VALUE_FORMAT_FLOAT32)
        {
            returnCode = tsncNetworkLayerConvert(mappedWeights, currentLayer);
        }
        else
        {
            void* convertedWeights = malloc(convertedWeightBufferSize);
            if (!convertedWeights)
            {
                weightUploadBuffers[currentLayerIndex]->Unmap(0, NULL);
                return TSNC_ERROR_OUT_OF_MEMORY;
            }

            returnCode = tsncNetworkLayerConvert(convertedWeights, currentLayer);
            if (returnCode == TSNC_OK)
                returnCode = copyNetworkValuesToFloat(mappedWeights, convertedWeights, weightValueCount, layerFormat);

            free(convertedWeights);
        }

        weightUploadBuffers[currentLayerIndex]->Unmap(0, NULL);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

        TSNC_RETURN_ON_ERROR(context->device->CreateCommittedResource(&defaultHeapProperties,
                                                                      D3D12_HEAP_FLAG_NONE,
                                                                      &weightDescription,
                                                                      D3D12_RESOURCE_STATE_COMMON,
                                                                      NULL,
                                                                      IID_PPV_ARGS(&context->weightBuffers[currentLayerIndex])) == S_OK,
                             TSNC_ERROR_DX12_ERROR);

        context->commandList->CopyBufferRegion(context->weightBuffers[currentLayerIndex], 0, weightUploadBuffers[currentLayerIndex], 0, weightBufferSize);

        // Biases use the same FP32 vector layout and are padded to a whole vector.
        const D3D12_RESOURCE_DESC biasDescription = makeBufferDescription(biasBufferSize, D3D12_RESOURCE_FLAG_NONE);
        TSNC_RETURN_ON_ERROR(context->device->CreateCommittedResource(&uploadHeapProperties,
                                                                      D3D12_HEAP_FLAG_NONE,
                                                                      &biasDescription,
                                                                      D3D12_RESOURCE_STATE_GENERIC_READ,
                                                                      NULL,
                                                                      IID_PPV_ARGS(&biasUploadBuffers[currentLayerIndex])) == S_OK,
                             TSNC_ERROR_DX12_ERROR);

        float* mappedBiases = NULL;
        TSNC_RETURN_ON_ERROR(biasUploadBuffers[currentLayerIndex]->Map(0, NULL, (void**)&mappedBiases) == S_OK, TSNC_ERROR_DX12_ERROR);
        memset(mappedBiases, 0, (size_t)biasBufferSize);
        returnCode = copyNetworkValuesToFloat(mappedBiases, biasData, biasCount, layerFormat);
        biasUploadBuffers[currentLayerIndex]->Unmap(0, NULL);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

        TSNC_RETURN_ON_ERROR(
            context->device->CreateCommittedResource(&defaultHeapProperties, D3D12_HEAP_FLAG_NONE, &biasDescription, D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(&context->biasBuffers[currentLayerIndex])) ==
                S_OK,
            TSNC_ERROR_DX12_ERROR);

        context->commandList->CopyBufferRegion(context->biasBuffers[currentLayerIndex], 0, biasUploadBuffers[currentLayerIndex], 0, biasBufferSize);

        const D3D12_RESOURCE_BARRIER barriers[2] = {makeTransition(context->weightBuffers[currentLayerIndex], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
                                                    makeTransition(context->biasBuffers[currentLayerIndex], D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)};
        context->commandList->ResourceBarrier(TSNC_ARRAY_ELEMENT_COUNT(barriers), barriers);

        D3D12_SHADER_RESOURCE_VIEW_DESC shaderResourceViewDescription = {};
        shaderResourceViewDescription.Shader4ComponentMapping         = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        shaderResourceViewDescription.Format                          = DXGI_FORMAT_UNKNOWN;
        shaderResourceViewDescription.ViewDimension                   = D3D12_SRV_DIMENSION_BUFFER;
        shaderResourceViewDescription.Buffer.StructureByteStride      = vectorStride;

        shaderResourceViewDescription.Buffer.NumElements = (uint32_t)(biasBufferSize / vectorStride);
        context->device->CreateShaderResourceView(context->biasBuffers[currentLayerIndex], &shaderResourceViewDescription, getCpuDescriptorHandle(context, TSNC_TEXTURE_BUNDLE_MAX_LATENTS + currentLayerIndex));

        shaderResourceViewDescription.Buffer.NumElements = weightBufferSize / vectorStride;
        context->device->CreateShaderResourceView(context->weightBuffers[currentLayerIndex],
                                                  &shaderResourceViewDescription,
                                                  getCpuDescriptorHandle(context, TSNC_TEXTURE_BUNDLE_MAX_LATENTS + TSNC_TEXTURE_BUNDLE_MAX_LAYERS + currentLayerIndex));
    }

    return TSNC_OK;
}

static TsncReturnCode createOutputBuffers(GpuDecodeContext* context, uint32_t maxOutputWidth, uint32_t maxOutputHeight)
{
    const uint64_t pixelCount = (uint64_t)maxOutputWidth * maxOutputHeight;
    TSNC_RETURN_ON_ERROR(pixelCount <= UINT64_MAX / sizeof(uint32_t), TSNC_ERROR_INVALID_ARGUMENT);

    const uint64_t imageSizeInBytes = pixelCount * sizeof(uint32_t);
    TSNC_RETURN_ON_ERROR(context->outputImageCount > 0 && imageSizeInBytes <= UINT64_MAX / context->outputImageCount, TSNC_ERROR_INVALID_ARGUMENT);

    context->outputBufferSize = imageSizeInBytes * context->outputImageCount;
    TSNC_RETURN_ON_ERROR(context->outputBufferSize / sizeof(uint32_t) <= UINT32_MAX, TSNC_ERROR_INVALID_ARGUMENT);

    const D3D12_HEAP_PROPERTIES defaultHeapProperties = makeHeapProperties(D3D12_HEAP_TYPE_DEFAULT);
    const D3D12_RESOURCE_DESC   outputDescription     = makeBufferDescription(context->outputBufferSize, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    TSNC_RETURN_ON_ERROR(context->device->CreateCommittedResource(&defaultHeapProperties, D3D12_HEAP_FLAG_NONE, &outputDescription, D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(&context->outputBuffer)) ==
                             S_OK,
                         TSNC_ERROR_DX12_ERROR);

    const D3D12_HEAP_PROPERTIES readbackHeapProperties = makeHeapProperties(D3D12_HEAP_TYPE_READBACK);
    const D3D12_RESOURCE_DESC   readbackDescription    = makeBufferDescription(context->outputBufferSize, D3D12_RESOURCE_FLAG_NONE);
    TSNC_RETURN_ON_ERROR(
        context->device->CreateCommittedResource(&readbackHeapProperties, D3D12_HEAP_FLAG_NONE, &readbackDescription, D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(&context->readbackBuffer)) == S_OK,
        TSNC_ERROR_DX12_ERROR);

    D3D12_UNORDERED_ACCESS_VIEW_DESC unorderedAccessViewDescription = {};
    unorderedAccessViewDescription.Format                           = DXGI_FORMAT_UNKNOWN;
    unorderedAccessViewDescription.ViewDimension                    = D3D12_UAV_DIMENSION_BUFFER;
    unorderedAccessViewDescription.Buffer.NumElements               = (uint32_t)(context->outputBufferSize / sizeof(uint32_t));
    unorderedAccessViewDescription.Buffer.StructureByteStride       = sizeof(uint32_t);

    context->device->CreateUnorderedAccessView(context->outputBuffer, NULL, &unorderedAccessViewDescription, getCpuDescriptorHandle(context, DECODE_OUTPUT_DESCRIPTOR_INDEX));

    return TSNC_OK;
}

TsncReturnCode gpuDecodeContextCreate(TsncTextureBundle* textureBundle,
                                      uint32_t           gpuIndex,
                                      uint32_t           outputImageCount,
                                      uint32_t           maxOutputWidth,
                                      uint32_t           maxOutputHeight,
                                      char*              outGpuDescription,
                                      size_t             gpuDescriptionCapacity,
                                      TsncCliLogger*     logger,
                                      GpuDecodeContext** outContext)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outContext, TSNC_ERROR_NULL_POINTER);

    *outContext = NULL;

    GpuDecodeContext* context = (GpuDecodeContext*)calloc(1, sizeof(GpuDecodeContext));
    TSNC_RETURN_ON_ERROR(context, TSNC_ERROR_OUT_OF_MEMORY);

    context->textureBundle    = textureBundle;
    context->outputImageCount = outputImageCount;

    TsncReturnCode returnCode = tsncTextureBundleGetLatentCount(textureBundle, &context->latentCount);
    if (returnCode == TSNC_OK)
        returnCode = tsncTextureBundleGetNetworkLayerCount(textureBundle, &context->layerCount);

    TsncValueFormat networkFormat = TSNC_VALUE_FORMAT_UNKNOWN;
    if (returnCode == TSNC_OK)
        returnCode = tsncTextureBundleGetNetworkFormat(textureBundle, &networkFormat);

    if (returnCode != TSNC_OK)
    {
        gpuDecodeContextDestroy(context);
        return returnCode;
    }

    if (networkFormat != TSNC_VALUE_FORMAT_FLOAT16 && networkFormat != TSNC_VALUE_FORMAT_FLOAT32)
    {
        gpuDecodeContextDestroy(context);
        tsncCliLoggerWriteError(logger, "Error: The texture bundle network format is not supported by the GPU backend.\n");
        return TSNC_ERROR_INVALID_FORMAT;
    }

    const unsigned char* shaderBytecode     = NULL;
    size_t               shaderBytecodeSize = 0;
    returnCode                              = selectDecodeShader(context, &shaderBytecode, &shaderBytecodeSize);
    if (returnCode != TSNC_OK)
    {
        gpuDecodeContextDestroy(context);
        tsncCliLoggerWriteError(logger, "Error: The texture bundle network configuration is not supported by the GPU backend.\n");
        return returnCode;
    }

    if (context->latentCount == 0 || context->latentCount > TSNC_TEXTURE_BUNDLE_MAX_LATENTS || context->layerCount != TSNC_TEXTURE_BUNDLE_MAX_LAYERS)
    {
        gpuDecodeContextDestroy(context);
        tsncCliLoggerWriteError(logger, "Error: The texture bundle layout is not supported by the GPU backend.\n");
        return TSNC_ERROR_INVALID_FORMAT;
    }

    if (CreateDXGIFactory2(0, IID_PPV_ARGS(&context->factory)) != S_OK)
    {
        gpuDecodeContextDestroy(context);
        tsncCliLoggerWriteError(logger, "Error: Could not create a DXGI factory.\n");
        return TSNC_ERROR_DX12_ERROR;
    }

    DXGI_ADAPTER_DESC1 adapterDescription = {};
    const HRESULT      adapterResult      = selectCompatibleGpu(context->factory, gpuIndex, &context->adapter, &context->device, &adapterDescription);
    if (adapterResult != S_OK)
    {
        gpuDecodeContextDestroy(context);
        if (adapterResult == DXGI_ERROR_NOT_FOUND)
            tsncCliLoggerWriteError(logger, "Error: The selected GPU is not available. Use --gpu-list to list valid GPU names.\n");
        else
            tsncCliLoggerWriteError(logger, "Error: Could not enumerate DXGI adapters (0x%08x).\n", (uint32_t)adapterResult);
        return TSNC_ERROR_DX12_ERROR;
    }

    if (outGpuDescription && gpuDescriptionCapacity > 0)
        getGpuDescription(&adapterDescription, outGpuDescription, gpuDescriptionCapacity);

    D3D12_COMMAND_QUEUE_DESC commandQueueDescription = {};
    commandQueueDescription.Type                     = D3D12_COMMAND_LIST_TYPE_DIRECT;
    commandQueueDescription.Flags                    = D3D12_COMMAND_QUEUE_FLAG_NONE;

    if (context->device->CreateCommandQueue(&commandQueueDescription, IID_PPV_ARGS(&context->commandQueue)) != S_OK ||
        context->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&context->commandAllocator)) != S_OK ||
        context->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, context->commandAllocator, NULL, IID_PPV_ARGS(&context->commandList)) != S_OK ||
        context->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&context->fence)) != S_OK)
    {
        gpuDecodeContextDestroy(context);
        tsncCliLoggerWriteError(logger, "Error: Could not create the Direct3D 12 command objects.\n");
        return TSNC_ERROR_DX12_ERROR;
    }

#ifdef _WIN32
    context->fenceEvent = CreateEventW(NULL, FALSE, FALSE, NULL);
#else
    // vkd3d-proton: a NULL event makes SetEventOnCompletion() block until the fence completes,
    // so no OS event is needed. Use a non-NULL sentinel so the "event created" checks still hold.
    context->fenceEvent = (HANDLE)(uintptr_t)1;
#endif
    if (!context->fenceEvent)
    {
        gpuDecodeContextDestroy(context);
        tsncCliLoggerWriteError(logger, "Error: Could not create a fence event.\n");
        return TSNC_ERROR_DX12_ERROR;
    }

    D3D12_DESCRIPTOR_HEAP_DESC descriptorHeapDescription = {};
    descriptorHeapDescription.NumDescriptors             = DECODE_DESCRIPTOR_COUNT;
    descriptorHeapDescription.Type                       = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    descriptorHeapDescription.Flags                      = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

    if (context->device->CreateDescriptorHeap(&descriptorHeapDescription, IID_PPV_ARGS(&context->descriptorHeap)) != S_OK)
    {
        gpuDecodeContextDestroy(context);
        tsncCliLoggerWriteError(logger, "Error: Could not create a descriptor heap.\n");
        return TSNC_ERROR_DX12_ERROR;
    }

    context->descriptorSize = context->device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    returnCode = createRootSignature(context, logger);
    if (returnCode != TSNC_OK)
    {
        gpuDecodeContextDestroy(context);
        return returnCode;
    }

    D3D12_COMPUTE_PIPELINE_STATE_DESC pipelineStateDescription = {};
    pipelineStateDescription.pRootSignature                    = context->rootSignature;
    pipelineStateDescription.CS.pShaderBytecode                = shaderBytecode;
    pipelineStateDescription.CS.BytecodeLength                 = shaderBytecodeSize;

    const HRESULT pipelineStateResult = context->device->CreateComputePipelineState(&pipelineStateDescription, IID_PPV_ARGS(&context->pipelineState));

    if (pipelineStateResult != S_OK)
    {
        gpuDecodeContextDestroy(context);
        tsncCliLoggerWriteError(logger, "Error: Could not create the decode pipeline state (0x%08x).\n", (uint32_t)pipelineStateResult);
        return TSNC_ERROR_DX12_ERROR;
    }

    // Upload buffers only need to outlive the upload submission below.
    ID3D12Resource* latentUploadBuffers[TSNC_TEXTURE_BUNDLE_MAX_LATENTS] = {};
    ID3D12Resource* weightUploadBuffers[TSNC_TEXTURE_BUNDLE_MAX_LAYERS]  = {};
    ID3D12Resource* biasUploadBuffers[TSNC_TEXTURE_BUNDLE_MAX_LAYERS]    = {};

    returnCode = uploadLatentSurfaces(context, latentUploadBuffers);
    if (returnCode == TSNC_OK)
        returnCode = uploadNetworkLayers(context, weightUploadBuffers, biasUploadBuffers);
    if (returnCode == TSNC_OK)
        returnCode = createOutputBuffers(context, maxOutputWidth, maxOutputHeight);
    if (returnCode == TSNC_OK)
        returnCode = submitAndWait(context);

    for (uint32_t currentLatentIndex = 0; currentLatentIndex < TSNC_TEXTURE_BUNDLE_MAX_LATENTS; ++currentLatentIndex)
        GPU_RELEASE(latentUploadBuffers[currentLatentIndex]);
    for (uint32_t currentLayerIndex = 0; currentLayerIndex < TSNC_TEXTURE_BUNDLE_MAX_LAYERS; ++currentLayerIndex)
    {
        GPU_RELEASE(weightUploadBuffers[currentLayerIndex]);
        GPU_RELEASE(biasUploadBuffers[currentLayerIndex]);
    }

    if (returnCode != TSNC_OK)
    {
        gpuDecodeContextDestroy(context);
        tsncCliLoggerWriteError(logger, "Error: Could not upload the texture bundle to the GPU.\n");
        return returnCode;
    }

    *outContext = context;

    return TSNC_OK;
}

TsncReturnCode gpuDecodeMipLevel(GpuDecodeContext* context, uint32_t outputWidth, uint32_t outputHeight, uint32_t outputMipLevel, uint32_t outputTotalMipLevel, uint32_t* const* outputImageData)
{
    TSNC_RETURN_ON_ERROR(context, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outputImageData, TSNC_ERROR_NULL_POINTER);

    const uint64_t pixelCount = (uint64_t)outputWidth * outputHeight;
    TSNC_RETURN_ON_ERROR(pixelCount <= UINT64_MAX / sizeof(uint32_t), TSNC_ERROR_INVALID_ARGUMENT);

    const uint64_t imageSizeInBytes = pixelCount * sizeof(uint32_t);
    TSNC_RETURN_ON_ERROR(context->outputImageCount > 0 && imageSizeInBytes <= UINT64_MAX / context->outputImageCount, TSNC_ERROR_INVALID_ARGUMENT);

    const uint64_t usedBufferSize = imageSizeInBytes * context->outputImageCount;
    TSNC_RETURN_ON_ERROR(usedBufferSize <= context->outputBufferSize, TSNC_ERROR_INVALID_ARGUMENT);

    DecodeConstants constants  = {};
    constants.outputWidth      = outputWidth;
    constants.outputHeight     = outputHeight;
    constants.outputImageCount = context->outputImageCount;

    // Pick the continuous latent mip pair for this output level, matching the host decoder.
    for (uint32_t currentLatentIndex = 0; currentLatentIndex < context->latentCount; ++currentLatentIndex)
    {
        const uint32_t latentMipCount = context->latentMipCounts[currentLatentIndex];
        const float    mipFraction    = (float)outputMipLevel / (float)outputTotalMipLevel;
        const float    continuousMip  = mipFraction * (float)(latentMipCount - 1);
        const uint32_t firstMipLevel  = TSNC_MIN((uint32_t)continuousMip, latentMipCount - 1);
        const uint32_t secondMipLevel = TSNC_MIN(firstMipLevel + 1, latentMipCount - 1);

        constants.latentMipSelection[currentLatentIndex][0] = (float)firstMipLevel;
        constants.latentMipSelection[currentLatentIndex][1] = (float)secondMipLevel;
        constants.latentMipSelection[currentLatentIndex][2] = continuousMip - (float)firstMipLevel;
    }

    ID3D12DescriptorHeap* descriptorHeaps[] = {context->descriptorHeap};
    context->commandList->SetDescriptorHeaps(1, descriptorHeaps);
    context->commandList->SetComputeRootSignature(context->rootSignature);
    context->commandList->SetPipelineState(context->pipelineState);
    context->commandList->SetComputeRootDescriptorTable(0, context->descriptorHeap->GetGPUDescriptorHandleForHeapStart());
    context->commandList->SetComputeRoot32BitConstants(1, sizeof(DecodeConstants) / sizeof(uint32_t), &constants, 0);

    const D3D12_RESOURCE_BARRIER unorderedAccessBarrier = makeTransition(context->outputBuffer, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    context->commandList->ResourceBarrier(1, &unorderedAccessBarrier);

    const uint32_t groupCountX = TSNC_ALIGN_UP(outputWidth, DECODE_GROUP_WIDTH) / DECODE_GROUP_WIDTH;
    const uint32_t groupCountY = TSNC_ALIGN_UP(outputHeight, DECODE_GROUP_HEIGHT) / DECODE_GROUP_HEIGHT;
    context->commandList->Dispatch(groupCountX, groupCountY, 1);

    const D3D12_RESOURCE_BARRIER copyBarrier = makeTransition(context->outputBuffer, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    context->commandList->ResourceBarrier(1, &copyBarrier);

    context->commandList->CopyBufferRegion(context->readbackBuffer, 0, context->outputBuffer, 0, usedBufferSize);

    const D3D12_RESOURCE_BARRIER commonBarrier = makeTransition(context->outputBuffer, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    context->commandList->ResourceBarrier(1, &commonBarrier);

    const TsncReturnCode returnCode = submitAndWait(context);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    const D3D12_RANGE readRange    = {0, (SIZE_T)usedBufferSize};
    const D3D12_RANGE writeRange   = {0, 0};
    const uint8_t*    readbackData = NULL;
    TSNC_RETURN_ON_ERROR(context->readbackBuffer->Map(0, &readRange, (void**)&readbackData) == S_OK, TSNC_ERROR_DX12_ERROR);

    for (uint32_t currentImageIndex = 0; currentImageIndex < context->outputImageCount; ++currentImageIndex)
        memcpy(outputImageData[currentImageIndex], readbackData + (currentImageIndex * imageSizeInBytes), (size_t)imageSizeInBytes);

    context->readbackBuffer->Unmap(0, &writeRange);

    return TSNC_OK;
}

void gpuDecodeContextDestroy(GpuDecodeContext* context)
{
    if (!context)
        return;

    if (context->commandQueue && context->fence && context->fenceEvent)
        waitForGpu(context);

    for (uint32_t currentLatentIndex = 0; currentLatentIndex < TSNC_TEXTURE_BUNDLE_MAX_LATENTS; ++currentLatentIndex)
        GPU_RELEASE(context->latentTextures[currentLatentIndex]);

    for (uint32_t currentLayerIndex = 0; currentLayerIndex < TSNC_TEXTURE_BUNDLE_MAX_LAYERS; ++currentLayerIndex)
    {
        GPU_RELEASE(context->weightBuffers[currentLayerIndex]);
        GPU_RELEASE(context->biasBuffers[currentLayerIndex]);
    }

    GPU_RELEASE(context->readbackBuffer);
    GPU_RELEASE(context->outputBuffer);
    GPU_RELEASE(context->pipelineState);
    GPU_RELEASE(context->rootSignature);
    GPU_RELEASE(context->descriptorHeap);
    GPU_RELEASE(context->commandList);
    GPU_RELEASE(context->commandAllocator);
    GPU_RELEASE(context->fence);
    GPU_RELEASE(context->commandQueue);
    GPU_RELEASE(context->device);
    GPU_RELEASE(context->adapter);
    GPU_RELEASE(context->factory);

#ifdef _WIN32
    if (context->fenceEvent)
        CloseHandle(context->fenceEvent);
#endif
    context->fenceEvent = NULL;

    free(context);
}
