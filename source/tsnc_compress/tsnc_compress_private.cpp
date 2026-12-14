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

// clang-format off
#include <agility/include/d3d12.h> // for D3D12 interface
#include <pix.h>    // for markers
#include <math.h>   // for pow
#include <stddef.h>
#include <host/tsnc_compress/tsnc_compress.h>
#include <host/tsnc_shared/tsnc_assert.h>
#include <host/tsnc_shared/tsnc_bc1.h>
#include <host/tsnc_shared/tsnc_error.h>
#include <host/tsnc_shared/tsnc_texture.h>
#include <host/tsnc_shared/tsnc_half.h>

#include "tsnc_compress_constants.h"
#include "tsnc_compress_matrix.h"
#include "tsnc_compress_private.h"
#include "tsnc_compress_root_signature.h"
// clang-format on

#define DESCRIPTOR_HEAP_SIZE                             (1024 * 512)
#define INPUT_CHANNEL_COUNT                              (COMPRESS_MAX_PACKED_OUTPUT_CHANNELS)
#define OUTPUT_CHANNEL_COUNT_MAX                         (COMPRESS_MAX_PACKED_OUTPUT_CHANNELS)
#define IMAGE_TRANSFORM_EPSILON                          (1.0e-3f)
#define MAX_CONSTANT_BUFFERS                             (1024 * 512)
#define BACKWARD_THREAD_GROUP_X                          (16)
#define BACKWARD_THREAD_GROUP_Y                          (16)
#define BACKWARD_SHADER_INDEX(depth, output, activation) ((depth * (OUTPUT_COUNT * ACTIVATION_COUNT)) + (output * ACTIVATION_COUNT) + activation)

#ifdef _WIN32
#    pragma comment(lib, "d3d12.lib")
#endif

#ifndef TSNC_D3D12_SET_NAME
#    define TSNC_D3D12_SET_NAME(object, name) (object)->SetName(L##name)
#endif

TSNC_STATIC_ASSERT(sizeof(BufferGradient) == 16);
TSNC_STATIC_ASSERT(sizeof(ConstantDiffTexture) == 16);
TSNC_STATIC_ASSERT(sizeof(ConstantBackward) == 128);
TSNC_STATIC_ASSERT(sizeof(ConstantAdam) == 40);
TSNC_STATIC_ASSERT(sizeof(ConstantLatent) == 32);
TSNC_STATIC_ASSERT(offsetof(ConstantBackward, latent) == 16);
TSNC_STATIC_ASSERT(offsetof(ConstantBackward, lossScales) == 80);
TSNC_STATIC_ASSERT(offsetof(ConstantAdam, learningRate) == 16);
TSNC_STATIC_ASSERT(offsetof(ConstantLatent, diffTexture) == 16);

typedef struct CompressChannelSource
{
    uint16_t textureIndex;
    uint16_t channelIndex;
} CompressChannelSource;

typedef struct CompressInputLayout
{
    uint32_t              totalChannelCount;
    uint32_t              packedTextureCount;
    CompressChannelSource channelSources[TSNC_COMPRESSION_MAX_INPUT_CHANNELS];
} CompressInputLayout;

static uint32_t getMlpOutputChannelCount(uint32_t packedTextureCount)
{
    return packedTextureCount * COMPRESS_PACKED_CHANNEL_COUNT;
}

static TsncReturnCode getCompressInputLayout(const TsncCompressTextureCollection* inputTextures, bool validateData, CompressInputLayout* outLayout)
{
    TSNC_RETURN_ON_ERROR(inputTextures, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outLayout, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(inputTextures->textureCount >= TSNC_COMPRESSION_MIN_INPUT_IMAGES, TSNC_ERROR_INVALID_ARGUMENT);
    TSNC_RETURN_ON_ERROR(inputTextures->textureCount <= TSNC_COMPRESSION_MAX_INPUT_IMAGES, TSNC_ERROR_INVALID_ARGUMENT);

    memset(outLayout, 0, sizeof(*outLayout));

    const TsncCompressTextureDescription* baseDescription = &inputTextures->textures[0].description;
    for (uint32_t textureIndex = 0; textureIndex < inputTextures->textureCount; ++textureIndex)
    {
        const TsncCompressTexture*            texture     = &inputTextures->textures[textureIndex];
        const TsncCompressTextureDescription* description = &texture->description;
        const size_t                          valueSize   = tsncGetValueSizeInBytes(description->valueFormat);

        TSNC_RETURN_ON_ERROR(description->dimensions == TSNC_COMPRESS_TEXTURE_DIMENSIONS_1D || description->dimensions == TSNC_COMPRESS_TEXTURE_DIMENSIONS_2D, TSNC_ERROR_INVALID_ARGUMENT);
        TSNC_RETURN_ON_ERROR(description->width > 0 && description->width <= TSNC_TEXTURE_MAX_WIDTH && description->width % 4 == 0, TSNC_ERROR_INVALID_ARGUMENT);
        TSNC_RETURN_ON_ERROR(description->height > 0 && description->height <= TSNC_TEXTURE_MAX_HEIGHT, TSNC_ERROR_INVALID_ARGUMENT);
        TSNC_RETURN_ON_ERROR((description->dimensions == TSNC_COMPRESS_TEXTURE_DIMENSIONS_1D && description->height == 1) ||
                                 (description->dimensions == TSNC_COMPRESS_TEXTURE_DIMENSIONS_2D && description->height % 4 == 0),
                             TSNC_ERROR_INVALID_ARGUMENT);
        TSNC_RETURN_ON_ERROR(description->mipLevels > 0, TSNC_ERROR_INVALID_ARGUMENT);
        TSNC_RETURN_ON_ERROR(description->mipLevels <= tsncTextureGetMaximumMipLevelsForResolution(description->width, description->height), TSNC_ERROR_INVALID_ARGUMENT);
        TSNC_RETURN_ON_ERROR(description->format == TSNC_TEXTURE_FORMAT_UNCOMPRESSED, TSNC_ERROR_INVALID_ARGUMENT);
        TSNC_RETURN_ON_ERROR(description->valueFormat == TSNC_VALUE_FORMAT_UINT8 || description->valueFormat == TSNC_VALUE_FORMAT_FLOAT32, TSNC_ERROR_INVALID_ARGUMENT);
        TSNC_RETURN_ON_ERROR(description->channelCount > 0 && description->channelCount <= TSNC_COMPRESSION_MAX_CHANNELS_PER_INPUT_IMAGE, TSNC_ERROR_INVALID_ARGUMENT);

        if (textureIndex > 0)
        {
            TSNC_RETURN_ON_ERROR(description->dimensions == baseDescription->dimensions, TSNC_ERROR_INVALID_ARGUMENT);
            TSNC_RETURN_ON_ERROR(description->width == baseDescription->width, TSNC_ERROR_INVALID_ARGUMENT);
            TSNC_RETURN_ON_ERROR(description->height == baseDescription->height, TSNC_ERROR_INVALID_ARGUMENT);
            TSNC_RETURN_ON_ERROR(description->mipLevels == baseDescription->mipLevels, TSNC_ERROR_INVALID_ARGUMENT);
        }

        TSNC_RETURN_ON_ERROR(outLayout->totalChannelCount + description->channelCount <= TSNC_COMPRESSION_MAX_INPUT_CHANNELS, TSNC_ERROR_INVALID_ARGUMENT);
        for (uint32_t channelIndex = 0; channelIndex < description->channelCount; ++channelIndex)
        {
            CompressChannelSource* channelSource = &outLayout->channelSources[outLayout->totalChannelCount++];
            channelSource->textureIndex          = (uint16_t)textureIndex;
            channelSource->channelIndex          = (uint16_t)channelIndex;
        }

        if (validateData)
        {
            TSNC_RETURN_ON_ERROR(texture->data, TSNC_ERROR_NULL_POINTER);
            const size_t pixelCount = tsncTextureGetPixelCount(description->width, description->height, description->mipLevels);
            TSNC_RETURN_ON_ERROR(pixelCount <= (SIZE_MAX / description->channelCount), TSNC_ERROR_OUT_OF_BOUNDS);
            const size_t sampleCount = pixelCount * description->channelCount;
            TSNC_RETURN_ON_ERROR(sampleCount <= (SIZE_MAX / valueSize), TSNC_ERROR_OUT_OF_BOUNDS);
            TSNC_RETURN_ON_ERROR(texture->dataSize >= sampleCount * valueSize, TSNC_ERROR_NOT_ENOUGH_MEMORY);
        }
    }

    TSNC_RETURN_ON_ERROR(outLayout->totalChannelCount >= TSNC_COMPRESSION_MIN_INPUT_CHANNELS, TSNC_ERROR_INVALID_ARGUMENT);
    outLayout->packedTextureCount = (outLayout->totalChannelCount + COMPRESS_PACKED_CHANNEL_COUNT - 1) / COMPRESS_PACKED_CHANNEL_COUNT;
    TSNC_RETURN_ON_ERROR(outLayout->packedTextureCount <= COMPRESS_MAX_PACKED_TEXTURE_COUNT, TSNC_ERROR_INVALID_ARGUMENT);
    return TSNC_OK;
}

static void configurePackedInputTextures(const TsncCompressTextureCollection* inputTextures, const CompressInputLayout* inputLayout, TsncCompressTextureCollection* outPackedTextures)
{
    memset(outPackedTextures, 0, sizeof(*outPackedTextures));
    outPackedTextures->textureCount = inputLayout->packedTextureCount;

    for (uint32_t packedTextureIndex = 0; packedTextureIndex < inputLayout->packedTextureCount; ++packedTextureIndex)
    {
        TsncCompressTextureDescription* description = &outPackedTextures->textures[packedTextureIndex].description;
        *description                                = inputTextures->textures[0].description;
        description->channelCount                   = COMPRESS_PACKED_CHANNEL_COUNT;
        description->format                         = TSNC_TEXTURE_FORMAT_UNCOMPRESSED;
        description->valueFormat                    = TSNC_VALUE_FORMAT_FLOAT32;
    }
}

// Compiled compressor shaders.
extern "C"
{
// Permutations of the backward pass for different network configurations. 16-deep
extern const uint8_t s_tsnc_optimizer_backward_16_6_relu[];
extern const uint8_t s_tsnc_optimizer_backward_16_6_silu[];
extern const uint8_t s_tsnc_optimizer_backward_16_6_gelu[];
extern const uint8_t s_tsnc_optimizer_backward_16_9_relu[];
extern const uint8_t s_tsnc_optimizer_backward_16_9_silu[];
extern const uint8_t s_tsnc_optimizer_backward_16_9_gelu[];
extern const uint8_t s_tsnc_optimizer_backward_16_12_relu[];
extern const uint8_t s_tsnc_optimizer_backward_16_12_silu[];
extern const uint8_t s_tsnc_optimizer_backward_16_12_gelu[];
extern const size_t  s_tsnc_optimizer_backward_16_6_relu_size;
extern const size_t  s_tsnc_optimizer_backward_16_6_silu_size;
extern const size_t  s_tsnc_optimizer_backward_16_6_gelu_size;
extern const size_t  s_tsnc_optimizer_backward_16_9_relu_size;
extern const size_t  s_tsnc_optimizer_backward_16_9_silu_size;
extern const size_t  s_tsnc_optimizer_backward_16_9_gelu_size;
extern const size_t  s_tsnc_optimizer_backward_16_12_relu_size;
extern const size_t  s_tsnc_optimizer_backward_16_12_silu_size;
extern const size_t  s_tsnc_optimizer_backward_16_12_gelu_size;

// Permutations of the backward pass for different network configurations. 32-deep
extern const uint8_t s_tsnc_optimizer_backward_32_6_relu[];
extern const uint8_t s_tsnc_optimizer_backward_32_6_silu[];
extern const uint8_t s_tsnc_optimizer_backward_32_6_gelu[];
extern const uint8_t s_tsnc_optimizer_backward_32_9_relu[];
extern const uint8_t s_tsnc_optimizer_backward_32_9_silu[];
extern const uint8_t s_tsnc_optimizer_backward_32_9_gelu[];
extern const uint8_t s_tsnc_optimizer_backward_32_12_relu[];
extern const uint8_t s_tsnc_optimizer_backward_32_12_silu[];
extern const uint8_t s_tsnc_optimizer_backward_32_12_gelu[];
extern const size_t  s_tsnc_optimizer_backward_32_6_relu_size;
extern const size_t  s_tsnc_optimizer_backward_32_6_silu_size;
extern const size_t  s_tsnc_optimizer_backward_32_6_gelu_size;
extern const size_t  s_tsnc_optimizer_backward_32_9_relu_size;
extern const size_t  s_tsnc_optimizer_backward_32_9_silu_size;
extern const size_t  s_tsnc_optimizer_backward_32_9_gelu_size;
extern const size_t  s_tsnc_optimizer_backward_32_12_relu_size;
extern const size_t  s_tsnc_optimizer_backward_32_12_silu_size;
extern const size_t  s_tsnc_optimizer_backward_32_12_gelu_size;

// Permutations of the backward pass for different network configurations. 64-deep
extern const uint8_t s_tsnc_optimizer_backward_64_6_relu[];
extern const uint8_t s_tsnc_optimizer_backward_64_6_silu[];
extern const uint8_t s_tsnc_optimizer_backward_64_6_gelu[];
extern const uint8_t s_tsnc_optimizer_backward_64_9_relu[];
extern const uint8_t s_tsnc_optimizer_backward_64_9_silu[];
extern const uint8_t s_tsnc_optimizer_backward_64_9_gelu[];
extern const uint8_t s_tsnc_optimizer_backward_64_12_relu[];
extern const uint8_t s_tsnc_optimizer_backward_64_12_silu[];
extern const uint8_t s_tsnc_optimizer_backward_64_12_gelu[];
extern const size_t  s_tsnc_optimizer_backward_64_6_relu_size;
extern const size_t  s_tsnc_optimizer_backward_64_6_silu_size;
extern const size_t  s_tsnc_optimizer_backward_64_6_gelu_size;
extern const size_t  s_tsnc_optimizer_backward_64_9_relu_size;
extern const size_t  s_tsnc_optimizer_backward_64_9_silu_size;
extern const size_t  s_tsnc_optimizer_backward_64_9_gelu_size;
extern const size_t  s_tsnc_optimizer_backward_64_12_relu_size;
extern const size_t  s_tsnc_optimizer_backward_64_12_silu_size;
extern const size_t  s_tsnc_optimizer_backward_64_12_gelu_size;

// Entry points with no permutations.
extern const unsigned char s_tsnc_optimizer_adam[];
extern const size_t        s_tsnc_optimizer_adam_size;
extern const unsigned char s_tsnc_optimizer_init_latent[];
extern const size_t        s_tsnc_optimizer_init_latent_size;
}

// the highest quality preset configuration
static TsncCompressParameters s_highQualityPreset = {

    32,
    512,
    10000,
    TSNC_ACTIVATION_FUNCTION_SILU,
    0.1f,   // latent
    0.01f,  // mlp
    {1, 1, 2, 2}};

// the medium quality preset configuration
static TsncCompressParameters s_mediumQualityPreset = {

    32,
    512,
    10000,
    TSNC_ACTIVATION_FUNCTION_SILU,
    0.1f,   // latent
    0.01f,  // mlp
    {1, 1, 2, 4}};

// the low quality preset configuration
static TsncCompressParameters s_lowQualityPreset = {

    16,
    512,
    10000,
    TSNC_ACTIVATION_FUNCTION_RELU,
    0.1f,   // latent
    0.01f,  // mlp
    {1, 2, 4, 8}};

static TsncCompressParameters s_previewQualityPreset = {

    16,
    512,
    100,
    TSNC_ACTIVATION_FUNCTION_RELU,
    0.1f,   // latent
    0.01f,  // mlp
    {1, 2, 4, 8}};

// Generate uniform random number.
static uint64_t nextRandom64(uint64_t* seed)
{
    uint64_t z;

    *seed = *seed + UINT64_C(0x9E3779B97F4A7C15);
    z     = *seed;

    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);

    return z ^ (z >> 31);
}

static uint32_t nextRandom32(uint64_t* seed)
{
    return (uint32_t)nextRandom64(seed);
}

static double nextUniformRandomDouble(uint64_t* seed)
{
    return (double)(nextRandom64(seed) >> 11) * (1.0 / 9007199254740992.0);
}

// Generate a uniform random number in the range [0, 1).
static float nextUniformRandom(uint64_t* seed)
{
    return (float)nextUniformRandomDouble(seed);
}

// Generate the next pseudorandom number in a normally distributed sequence.
static float nextNormalRandom(uint64_t* seed)
{
    const double u1 = 1.0 - nextUniformRandomDouble(seed);
    const double u2 = nextUniformRandomDouble(seed);
    return (float)(sqrt(-2.0 * log(u1)) * cos(2.0 * TSNC_PI * u2));
}

// Calculate mip levels for width/height.
static uint32_t computeTextureMipChainLevels(uint32_t width, uint32_t height)
{
    uint32_t maxDim = TSNC_MAX(width, height);
    uint32_t levels = 0;

    while (maxDim > 0)
    {
        levels++;
        maxDim /= 2;
    }

    return levels;
}

// Calcualte the number of elements (pixels) in a full mip chain for the specified width/height.
static uint32_t computeTextureMipChainElements(uint32_t width, uint32_t height)
{
    TSNC_ASSERT(width > 0);
    TSNC_ASSERT(height > 0);

    uint32_t maxDim        = TSNC_MAX(width, height);
    uint32_t currentWidth  = width;
    uint32_t currentHeight = height;
    uint32_t levels        = 0;
    uint32_t elementCount  = 0;

    while (maxDim > 0)
    {
        elementCount += (currentWidth * currentHeight);
        currentWidth /= 2;
        currentHeight /= 2;
        maxDim /= 2;
    }

    return elementCount;
}

static uint64_t calculateHash64(const void* buffer, size_t bufferSize)
{
    const uint8_t* data = (const uint8_t*)buffer;
    uint64_t       hash = UINT64_C(14695981039346656037);

    for (size_t index = 0; index < bufferSize; ++index)
    {
        hash ^= (uint64_t)data[index];
        hash *= UINT64_C(1099511628211);
    }

    hash ^= hash >> 33;
    hash *= UINT64_C(0xff51afd7ed558ccd);
    hash ^= hash >> 33;
    hash *= UINT64_C(0xc4ceb9fe1a85ec53);
    hash ^= hash >> 33;

    return hash;
}

static uint64_t combineHash64(uint64_t currentHash, uint64_t valueHash)
{
    return currentHash ^ (valueHash + UINT64_C(0x9e3779b97f4a7c15) + (currentHash << 6) + (currentHash >> 2));
}

// Get preset parameters.
TsncReturnCode tsncCompressPrivateGetOptionsForPreset(TsncCompressQualityPreset preset, TsncCompressParameters* outOptions)
{
    TSNC_RETURN_ON_ERROR(outOptions, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(TSNC_COMPRESS_QUALITY_PRESET_PREVIEW <= preset && preset <= TSNC_COMPRESS_QUALITY_PRESET_HIGH, TSNC_ERROR_OUT_OF_BOUNDS);

    switch (preset)
    {
    case TSNC_COMPRESS_QUALITY_PRESET_PREVIEW:
        memcpy(outOptions, &s_previewQualityPreset, sizeof(TsncCompressParameters));
        break;

    case TSNC_COMPRESS_QUALITY_PRESET_LOW:
        memcpy(outOptions, &s_lowQualityPreset, sizeof(TsncCompressParameters));
        break;

    case TSNC_COMPRESS_QUALITY_PRESET_MEDIUM:
        memcpy(outOptions, &s_mediumQualityPreset, sizeof(TsncCompressParameters));
        break;

    case TSNC_COMPRESS_QUALITY_PRESET_HIGH:
        memcpy(outOptions, &s_highQualityPreset, sizeof(TsncCompressParameters));
        break;
    }

    return TSNC_OK;
}

// Get the buffer size for an image description.
TsncReturnCode tsncCompressPrivateGetCompressedBufferSize(const TsncCompressTextureDescription* description, size_t* outSize)
{
    TSNC_RETURN_ON_ERROR(description, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outSize, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(description->width > 0, TSNC_ERROR_OUT_OF_BOUNDS);
    TSNC_RETURN_ON_ERROR(description->width <= TSNC_TEXTURE_MAX_WIDTH, TSNC_ERROR_OUT_OF_BOUNDS);
    TSNC_RETURN_ON_ERROR(description->height > 0, TSNC_ERROR_OUT_OF_BOUNDS);
    TSNC_RETURN_ON_ERROR(description->height <= TSNC_TEXTURE_MAX_HEIGHT, TSNC_ERROR_OUT_OF_BOUNDS);
    TSNC_RETURN_ON_ERROR(description->mipLevels > 0, TSNC_ERROR_INVALID_ARGUMENT);
    TSNC_RETURN_ON_ERROR(description->dimensions != TSNC_COMPRESS_TEXTURE_DIMENSIONS_UNKNOWN, TSNC_ERROR_INVALID_ARGUMENT);
    TSNC_RETURN_ON_ERROR(description->dimensions != TSNC_COMPRESS_TEXTURE_DIMENSIONS_RESERVED, TSNC_ERROR_INVALID_ARGUMENT);

    if (description->dimensions == TSNC_COMPRESS_TEXTURE_DIMENSIONS_1D)
    {
        TSNC_RETURN_ON_ERROR(description->height == 1, TSNC_ERROR_INVALID_ARGUMENT);
    }

    // Compute maximum mip levels for resolution.
    const uint32_t expectedMipLevels = computeTextureMipChainLevels(description->width, description->height);
    TSNC_RETURN_ON_ERROR(description->mipLevels <= expectedMipLevels, TSNC_ERROR_INVALID_ARGUMENT);

    // work out the total size required for full mip-level for the resource.
    size_t   sizeInBytes      = 0;
    uint32_t currentMipWidth  = description->width;
    uint32_t currentMipHeight = description->height;

    for (uint32_t currentMipIndex = 0; currentMipIndex < description->mipLevels; ++currentMipIndex)
    {
        const uint32_t blockWidth  = TSNC_ALIGN_UP(currentMipWidth, TSNC_BC1_BLOCK_WIDTH) / TSNC_BC1_BLOCK_WIDTH;
        const uint32_t blockHeight = TSNC_ALIGN_UP(currentMipHeight, TSNC_BC1_BLOCK_HEIGHT) / TSNC_BC1_BLOCK_HEIGHT;
        sizeInBytes += blockWidth * blockHeight * TSNC_BC1_BLOCK_BYTES;

        currentMipWidth  = currentMipWidth / 2;
        currentMipHeight = currentMipHeight / 2;
    }

    *outSize = sizeInBytes;
    return TSNC_OK;
}

static TsncReturnCode createGpuSubmissionObjects(TsncCompressContext_Private* context)
{
    TSNC_ASSERT(context);
    TSNC_ASSERT(context->device);

    HRESULT result = S_OK;

    // Create a compute queue for our training workload to execute on.
    D3D12_COMMAND_QUEUE_DESC commandQueueDescription;
    commandQueueDescription.Flags    = D3D12_COMMAND_QUEUE_FLAG_DISABLE_GPU_TIMEOUT;
    commandQueueDescription.NodeMask = 0;
    commandQueueDescription.Priority = 0;
    commandQueueDescription.Type     = D3D12_COMMAND_LIST_TYPE_COMPUTE;

    result = context->device->CreateCommandQueue(&commandQueueDescription, IID_PPV_ARGS(&context->commandQueue));
    TSNC_RETURN_ON_ERROR(result == S_OK, TSNC_ERROR_DX12_ERROR);

    result = context->device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COMPUTE, IID_PPV_ARGS(&context->commandAllocator));
    TSNC_RETURN_ON_ERROR(result == S_OK, TSNC_ERROR_DX12_ERROR);

    result = context->device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COMPUTE, context->commandAllocator, NULL, IID_PPV_ARGS(&context->commandList));
    TSNC_RETURN_ON_ERROR(result == S_OK, TSNC_ERROR_DX12_ERROR);

    result = context->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&context->fence));
    TSNC_RETURN_ON_ERROR(result == S_OK, TSNC_ERROR_DX12_ERROR);

    context->fenceValue = 1;
#ifdef _WIN32
    context->fenceEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
    TSNC_RETURN_ON_ERROR(context->fenceEvent, TSNC_ERROR_DX12_ERROR);
#else
    // vkd3d-proton: a NULL event makes SetEventOnCompletion() block until the fence completes.
    context->fenceEvent = NULL;
#endif

    result = context->commandList->Close();
    TSNC_RETURN_ON_ERROR(result == S_OK, TSNC_ERROR_DX12_ERROR);
    context->commandListOpen = false;

    return TSNC_OK;
}

TsncReturnCode tsncCompressPrivateWait(TsncCompressContext_Private* context)
{
    TSNC_RETURN_ON_ERROR(context, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(context->commandSubmissionPending, TSNC_ERROR_UNEXPECTED_STATE);

    HRESULT result = S_OK;
    tsncDebugLog("Waiting for GPU... ");

    result = context->commandQueue->Signal(context->fence, context->fenceValue);
    TSNC_RETURN_ON_ERROR(result == S_OK, TSNC_ERROR_DX12_ERROR);

    if (context->fence->GetCompletedValue() < context->fenceValue)
    {
        result = context->fence->SetEventOnCompletion(context->fenceValue, context->fenceEvent);
        TSNC_RETURN_ON_ERROR(result == S_OK, TSNC_ERROR_DX12_ERROR);

#ifdef _WIN32
        WaitForSingleObject(context->fenceEvent, INFINITE);
#endif
    }
    context->fenceValue++;
    context->commandSubmissionPending = false;

    tsncDebugLog("Done!\n");

    return TSNC_OK;
}

static TsncReturnCode resetCommandRecording(TsncCompressContext_Private* context, uint32_t descriptorHeapIndex)
{
    TSNC_ASSERT(context);
    TSNC_RETURN_ON_ERROR(!context->commandListOpen, TSNC_ERROR_UNEXPECTED_STATE);
    TSNC_RETURN_ON_ERROR(!context->commandSubmissionPending, TSNC_ERROR_CONTEXT_IN_USE);

    HRESULT result = context->commandAllocator->Reset();
    TSNC_RETURN_ON_ERROR(result == S_OK, TSNC_ERROR_DX12_ERROR);

    result = context->commandList->Reset(context->commandAllocator, NULL);
    TSNC_RETURN_ON_ERROR(result == S_OK, TSNC_ERROR_DX12_ERROR);

    context->descriptorHeapCurrentIndex = descriptorHeapIndex;
    context->constantRingIndex          = 0;
    context->commandListOpen            = true;
    return TSNC_OK;
}

TsncReturnCode tsncCompressPrivateResetCommandRecording(TsncCompressContext_Private* context)
{
    TSNC_RETURN_ON_ERROR(context, TSNC_ERROR_NULL_POINTER);
    return resetCommandRecording(context, context->descriptorHeapPersistentCount);
}

TsncReturnCode tsncCompressPrivateSubmit(TsncCompressContext_Private* context, bool waitForCompletion)
{
    TSNC_ASSERT(context);
    TSNC_RETURN_ON_ERROR(context->commandListOpen, TSNC_ERROR_UNEXPECTED_STATE);

    HRESULT result = context->commandList->Close();
    TSNC_RETURN_ON_ERROR(result == S_OK, TSNC_ERROR_DX12_ERROR);
    context->commandListOpen = false;

    context->commandQueue->ExecuteCommandLists(1, (ID3D12CommandList**)&context->commandList);
    context->commandSubmissionPending = true;
    if (waitForCompletion)
    {
        return tsncCompressPrivateWait(context);
    }

    return TSNC_OK;
}

static TsncReturnCode createGpuTexture(TsncCompressContext_Private* context, const TsncCompressTextureDescription* textureDescription, ID3D12Resource** outUploadResource, ID3D12Resource** outResource)
{
    TSNC_ASSERT(context);

    D3D12_HEAP_PROPERTIES uploadHeapProperties;
#if D3D12_SDK_VERSION < 620
    uploadHeapProperties.Type = D3D12_HEAP_TYPE_UPLOAD;
#else
    uploadHeapProperties.Type = D3D12_HEAP_TYPE_GPU_UPLOAD;
#endif
    uploadHeapProperties.VisibleNodeMask      = 0;
    uploadHeapProperties.CPUPageProperty      = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    uploadHeapProperties.CreationNodeMask     = 0;
    uploadHeapProperties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;

    D3D12_HEAP_PROPERTIES gpuHeapProperties;
    gpuHeapProperties.Type                 = D3D12_HEAP_TYPE_DEFAULT;
    gpuHeapProperties.VisibleNodeMask      = 0;
    gpuHeapProperties.CPUPageProperty      = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    gpuHeapProperties.CreationNodeMask     = 0;
    gpuHeapProperties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;

    D3D12_RESOURCE_DESC textureResourceDescription;
    textureResourceDescription.Dimension          = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    textureResourceDescription.Width              = textureDescription->width;
    textureResourceDescription.Height             = textureDescription->height;
    textureResourceDescription.MipLevels          = textureDescription->mipLevels;
    textureResourceDescription.Alignment          = 0;
    textureResourceDescription.DepthOrArraySize   = 1;
    textureResourceDescription.Format             = DXGI_FORMAT_R32G32B32A32_FLOAT;
    textureResourceDescription.Layout             = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    textureResourceDescription.Flags              = D3D12_RESOURCE_FLAG_NONE;
    textureResourceDescription.SampleDesc.Count   = 1;
    textureResourceDescription.SampleDesc.Quality = 0;

    uint32_t rowCount[TSNC_TEXTURE_MAX_MIP_LEVELS];
    uint64_t rowSizeInBytes[TSNC_TEXTURE_MAX_MIP_LEVELS];
    uint64_t totalBytes = 0;
    context->device->GetCopyableFootprints(&textureResourceDescription, 0, textureResourceDescription.MipLevels, 0, NULL, rowCount, rowSizeInBytes, &totalBytes);

    D3D12_RESOURCE_DESC bufferResourceDescription;
    bufferResourceDescription.Dimension          = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferResourceDescription.Width              = totalBytes;
    bufferResourceDescription.Height             = 1;
    bufferResourceDescription.MipLevels          = 1;
    bufferResourceDescription.Alignment          = 0;
    bufferResourceDescription.DepthOrArraySize   = 1;
    bufferResourceDescription.Format             = DXGI_FORMAT_UNKNOWN;
    bufferResourceDescription.Layout             = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bufferResourceDescription.Flags              = D3D12_RESOURCE_FLAG_NONE;
    bufferResourceDescription.SampleDesc.Count   = 1;
    bufferResourceDescription.SampleDesc.Quality = 0;

    HRESULT d3dReturnCode = S_OK;
    d3dReturnCode = context->device->CreateCommittedResource(&uploadHeapProperties, D3D12_HEAP_FLAG_NONE, &bufferResourceDescription, D3D12_RESOURCE_STATE_COPY_SOURCE, NULL, IID_PPV_ARGS(outUploadResource));
    TSNC_RETURN_ON_ERROR(d3dReturnCode == S_OK, TSNC_ERROR_DX12_ERROR);
    d3dReturnCode = context->device->CreateCommittedResource(&gpuHeapProperties, D3D12_HEAP_FLAG_NONE, &textureResourceDescription, D3D12_RESOURCE_STATE_COPY_DEST, NULL, IID_PPV_ARGS(outResource));
    TSNC_RETURN_ON_ERROR(d3dReturnCode == S_OK, TSNC_ERROR_DX12_ERROR);
    return TSNC_OK;
}

// Helper to create a GPU buffer (with upload mirror).
static TsncReturnCode createGpuBuffer(TsncCompressContext_Private* context, size_t bufferSizeInBytes, bool isUav, ID3D12Resource** outUploadResource, ID3D12Resource** outResource)
{
    TSNC_ASSERT(context);
    TSNC_ASSERT(outUploadResource);
    TSNC_ASSERT(outResource);

    HRESULT d3dReturnCode = S_OK;

    // Create the buffer for the latent data.
    D3D12_HEAP_PROPERTIES cpuHeapProperties;
#if D3D12_SDK_VERSION < 620
    cpuHeapProperties.Type = D3D12_HEAP_TYPE_UPLOAD;
#else
    cpuHeapProperties.Type = D3D12_HEAP_TYPE_GPU_UPLOAD;
#endif
    cpuHeapProperties.VisibleNodeMask      = 0;
    cpuHeapProperties.CPUPageProperty      = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    cpuHeapProperties.CreationNodeMask     = 0;
    cpuHeapProperties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;

    D3D12_HEAP_PROPERTIES gpuHeapProperties;
    gpuHeapProperties.Type                 = D3D12_HEAP_TYPE_DEFAULT;
    gpuHeapProperties.VisibleNodeMask      = 0;
    gpuHeapProperties.CPUPageProperty      = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    gpuHeapProperties.CreationNodeMask     = 0;
    gpuHeapProperties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;

    D3D12_RESOURCE_DESC bufferDescription;
    bufferDescription.Dimension          = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDescription.Width              = bufferSizeInBytes;
    bufferDescription.Height             = 1;
    bufferDescription.MipLevels          = 1;
    bufferDescription.Alignment          = 0;
    bufferDescription.DepthOrArraySize   = 1;
    bufferDescription.Format             = DXGI_FORMAT_UNKNOWN;
    bufferDescription.Layout             = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bufferDescription.Flags              = isUav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    bufferDescription.SampleDesc.Count   = 1;
    bufferDescription.SampleDesc.Quality = 0;

#if D3D12_SDK_VERSION < 620
    // Plain upload heaps cannot hold unordered-access buffers. The upload copy is only mapped and
    // used as a copy source (or constant buffer), so it does not need the flag.
    D3D12_RESOURCE_DESC uploadBufferDescription = bufferDescription;
    uploadBufferDescription.Flags               = D3D12_RESOURCE_FLAG_NONE;
#else
    const D3D12_RESOURCE_DESC uploadBufferDescription = bufferDescription;
#endif

    // Create the resources.
    d3dReturnCode = context->device->CreateCommittedResource(&cpuHeapProperties, D3D12_HEAP_FLAG_NONE, &uploadBufferDescription, D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(outUploadResource));
    TSNC_RETURN_ON_ERROR(d3dReturnCode == S_OK, TSNC_ERROR_DX12_ERROR);
    d3dReturnCode = context->device->CreateCommittedResource(&gpuHeapProperties, D3D12_HEAP_FLAG_NONE, &bufferDescription, D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(outResource));
    TSNC_RETURN_ON_ERROR(d3dReturnCode == S_OK, TSNC_ERROR_DX12_ERROR);

    return TSNC_OK;
}

// create a GPU buffer.
static TsncReturnCode createGpuReadbackBuffer(TsncCompressContext_Private* context, size_t bufferSizeInBytes, bool isUav, ID3D12Resource** outReadbackResource)
{
    TSNC_ASSERT(context);
    TSNC_ASSERT(outReadbackResource);

    HRESULT d3dReturnCode = S_OK;

    // Create the buffer for the latent data.
    D3D12_HEAP_PROPERTIES cpuHeapProperties;
    cpuHeapProperties.Type                 = D3D12_HEAP_TYPE_READBACK;
    cpuHeapProperties.VisibleNodeMask      = 0;
    cpuHeapProperties.CPUPageProperty      = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    cpuHeapProperties.CreationNodeMask     = 0;
    cpuHeapProperties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;

    D3D12_RESOURCE_DESC bufferDescription;
    bufferDescription.Dimension          = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDescription.Width              = bufferSizeInBytes;
    bufferDescription.Height             = 1;
    bufferDescription.MipLevels          = 1;
    bufferDescription.Alignment          = 0;
    bufferDescription.DepthOrArraySize   = 1;
    bufferDescription.Format             = DXGI_FORMAT_UNKNOWN;
    bufferDescription.Layout             = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bufferDescription.Flags              = isUav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
    bufferDescription.SampleDesc.Count   = 1;
    bufferDescription.SampleDesc.Quality = 0;

    // Create the resources.
    d3dReturnCode = context->device->CreateCommittedResource(&cpuHeapProperties, D3D12_HEAP_FLAG_NONE, &bufferDescription, D3D12_RESOURCE_STATE_COMMON, NULL, IID_PPV_ARGS(outReadbackResource));
    TSNC_RETURN_ON_ERROR(d3dReturnCode == S_OK, TSNC_ERROR_DX12_ERROR);

    return TSNC_OK;
}

static TsncReturnCode createOptimizerSnapshotResources(TsncCompressContext_Private* context)
{
    TSNC_ASSERT(context);

    uint64_t optimizerElementCount = 0;
    for (uint32_t currentLayerIndex = 0; currentLayerIndex < TSNC_TEXTURE_BUNDLE_MAX_LAYERS; ++currentLayerIndex)
    {
        context->mlpOptimizerOffsets[currentLayerIndex] = (uint32_t)optimizerElementCount;
        optimizerElementCount += context->mlpLayerElementCount[currentLayerIndex];
    }
    for (uint32_t currentLatentIndex = 0; currentLatentIndex < TSNC_TEXTURE_BUNDLE_MAX_LATENTS; ++currentLatentIndex)
    {
        context->latentOptimizerOffsets[currentLatentIndex] = (uint32_t)optimizerElementCount;
        optimizerElementCount += context->latents[currentLatentIndex].dataElements;
    }

    TSNC_RETURN_ON_ERROR(optimizerElementCount > 0 && optimizerElementCount <= UINT32_MAX, TSNC_ERROR_OUT_OF_BOUNDS);
    context->optimizerElementCount = (uint32_t)optimizerElementCount;

    const size_t   snapshotBufferSize = (size_t)context->optimizerElementCount * sizeof(BufferGradient);
    TsncReturnCode returnCode         = createGpuReadbackBuffer(context, snapshotBufferSize, false, &context->optimizerSnapshotReadbackBuffer);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    TSNC_D3D12_SET_NAME(context->optimizerSnapshotReadbackBuffer, "Optimizer snapshot readback buffer");
    return TSNC_OK;
}

static TsncReturnCode createRootSignature(TsncCompressContext_Private* context, TsncShaderBindingLayout layout, ID3D12RootSignature** outRootSignature)
{
    TSNC_RETURN_ON_ERROR(context, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outRootSignature, TSNC_ERROR_NULL_POINTER);

    TsncReturnCode            returnCode = TSNC_OK;
    RootSignatureBuildContext buildContext;
    D3D12_ROOT_SIGNATURE_DESC rootSignatureDescription = {};
    returnCode                                         = buildRootSignatureDescription(&buildContext, layout, &rootSignatureDescription);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    ID3DBlob* rootSignatureBlob = NULL;
    ID3DBlob* errorBlob         = NULL;
    HRESULT   d3dResult         = D3D12SerializeRootSignature(&rootSignatureDescription, D3D_ROOT_SIGNATURE_VERSION_1, &rootSignatureBlob, &errorBlob);
    if (d3dResult != S_OK)
    {
        if (errorBlob)
            tsncDebugLog("%s", (const char*)errorBlob->GetBufferPointer());

        if (errorBlob)
            errorBlob->Release();
        if (rootSignatureBlob)
            rootSignatureBlob->Release();
        return TSNC_ERROR_DX12_ERROR;
    }

    d3dResult = context->device->CreateRootSignature(0, rootSignatureBlob->GetBufferPointer(), rootSignatureBlob->GetBufferSize(), IID_PPV_ARGS(outRootSignature));
    if (errorBlob)
        errorBlob->Release();
    rootSignatureBlob->Release();
    TSNC_RETURN_ON_ERROR(d3dResult == S_OK, TSNC_ERROR_DX12_ERROR);
    return TSNC_OK;
}

static TsncReturnCode createComputeShader(TsncCompressContext_Private* context, const char* shaderBytecode, size_t shaderByteCodeSize, ID3D12RootSignature* rootSignature, ID3D12PipelineState** outPipelineState)
{
    TSNC_RETURN_ON_ERROR(context, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(shaderBytecode, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(shaderByteCodeSize, TSNC_ERROR_INVALID_ARGUMENT);
    TSNC_RETURN_ON_ERROR(rootSignature, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outPipelineState, TSNC_ERROR_NULL_POINTER);

    D3D12_COMPUTE_PIPELINE_STATE_DESC computePipelineStateDescription = {};
    computePipelineStateDescription.pRootSignature                    = rootSignature;
    computePipelineStateDescription.CS.pShaderBytecode                = shaderBytecode;
    computePipelineStateDescription.CS.BytecodeLength                 = shaderByteCodeSize;
    computePipelineStateDescription.Flags                             = D3D12_PIPELINE_STATE_FLAG_NONE;

    HRESULT d3dResult = context->device->CreateComputePipelineState(&computePipelineStateDescription, IID_PPV_ARGS(outPipelineState));
    TSNC_RETURN_ON_ERROR(d3dResult == S_OK, TSNC_ERROR_DX12_ERROR);
    return TSNC_OK;
}

// Create descriptor heaps for the context.
static TsncReturnCode createDescriptorHeaps(TsncCompressContext_Private* context)
{
    TSNC_RETURN_ON_ERROR(context, TSNC_ERROR_NULL_POINTER);

    HRESULT d3dResult = S_OK;

    D3D12_DESCRIPTOR_HEAP_DESC descriptorHeapDescription = {};
    descriptorHeapDescription.NumDescriptors             = DESCRIPTOR_HEAP_SIZE;
    descriptorHeapDescription.Type                       = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    descriptorHeapDescription.Flags                      = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

    d3dResult = context->device->CreateDescriptorHeap(&descriptorHeapDescription, IID_PPV_ARGS(&context->descriptorHeap));
    TSNC_RETURN_ON_ERROR(d3dResult == S_OK, TSNC_ERROR_DX12_ERROR);

    D3D12_DESCRIPTOR_HEAP_DESC samplerDescriptorHeapDescription = {};
    samplerDescriptorHeapDescription.NumDescriptors             = 16;
    samplerDescriptorHeapDescription.Type                       = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    samplerDescriptorHeapDescription.Flags                      = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;

    d3dResult = context->device->CreateDescriptorHeap(&samplerDescriptorHeapDescription, IID_PPV_ARGS(&context->samplerDescriptorHeap));
    TSNC_RETURN_ON_ERROR(d3dResult == S_OK, TSNC_ERROR_DX12_ERROR);

    context->descriptorHeapHandleIncrementSize        = context->device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    context->samplerDescriptorHeapHandleIncrementSize = context->device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

    return TSNC_OK;
}

// Create constant ring buffer.
static TsncReturnCode createConstantRingBuffer(TsncCompressContext_Private* context)
{
    TSNC_RETURN_ON_ERROR(context, TSNC_ERROR_NULL_POINTER);

    TsncReturnCode returnCode     = TSNC_OK;
    const uint32_t ringBufferSize = TSNC_ALIGN_UP(sizeof(ConstantAdam), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT) * MAX_CONSTANT_BUFFERS;
    returnCode                    = createGpuBuffer(context, ringBufferSize, false, &context->constantUploadRingBuffer, &context->constantRingBuffer);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    TSNC_D3D12_SET_NAME(context->constantUploadRingBuffer, "Constant upload ring buffer");
    TSNC_D3D12_SET_NAME(context->constantRingBuffer, "Constant ring buffer");

    return TSNC_OK;
}

// Create hash buffer.
static TsncReturnCode createHashBuffer(TsncCompressContext_Private* context)
{
    TSNC_RETURN_ON_ERROR(context, TSNC_ERROR_NULL_POINTER);

    TsncReturnCode returnCode = TSNC_OK;

    // Create the hash buffer, single buffer that is large enough for all threads in the backward pass.
    const size_t hashBufferElementCount = context->parameters.window * context->parameters.window;
    const size_t hashBufferElementSize  = sizeof(uint32_t);
    const size_t hashBufferSize         = hashBufferElementCount * hashBufferElementSize;
    returnCode                          = createGpuBuffer(context, hashBufferSize, true, &context->hashUploadBuffer, &context->hashBuffer);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    context->hashBufferElementCount = hashBufferElementCount;
    TSNC_D3D12_SET_NAME(context->hashBuffer, "Hash buffer");
    TSNC_D3D12_SET_NAME(context->hashUploadBuffer, "Hash upload buffer");

    uint32_t* hashBuffer = NULL;
    context->hashUploadBuffer->Map(0, NULL, (void**)&hashBuffer);

    uint64_t seed = 0x123456789ABCDEF0ULL;

    for (uint32_t currentHashIndex = 0; currentHashIndex < hashBufferElementCount; ++currentHashIndex)
    {
        hashBuffer[currentHashIndex] = nextRandom32(&seed);
    }
    context->hashUploadBuffer->Unmap(0, NULL);

    // Copy hashBuffer buffer up to GPU.
    context->commandList->CopyBufferRegion(context->hashBuffer, 0, context->hashUploadBuffer, 0, hashBufferSize);

    return TSNC_OK;
}

// Bytecode/size tables for the backward pass shader permutations, indexed by BACKWARD_SHADER_INDEX().
static const char* s_backwardPassPointers[] = {(const char*)s_tsnc_optimizer_backward_16_6_relu,  (const char*)s_tsnc_optimizer_backward_16_6_silu,  (const char*)s_tsnc_optimizer_backward_16_6_gelu,
                                               (const char*)s_tsnc_optimizer_backward_16_9_relu,  (const char*)s_tsnc_optimizer_backward_16_9_silu,  (const char*)s_tsnc_optimizer_backward_16_9_gelu,
                                               (const char*)s_tsnc_optimizer_backward_16_12_relu, (const char*)s_tsnc_optimizer_backward_16_12_silu, (const char*)s_tsnc_optimizer_backward_16_12_gelu,
                                               (const char*)s_tsnc_optimizer_backward_32_6_relu,  (const char*)s_tsnc_optimizer_backward_32_6_silu,  (const char*)s_tsnc_optimizer_backward_32_6_gelu,
                                               (const char*)s_tsnc_optimizer_backward_32_9_relu,  (const char*)s_tsnc_optimizer_backward_32_9_silu,  (const char*)s_tsnc_optimizer_backward_32_9_gelu,
                                               (const char*)s_tsnc_optimizer_backward_32_12_relu, (const char*)s_tsnc_optimizer_backward_32_12_silu, (const char*)s_tsnc_optimizer_backward_32_12_gelu,
                                               (const char*)s_tsnc_optimizer_backward_64_6_relu,  (const char*)s_tsnc_optimizer_backward_64_6_silu,  (const char*)s_tsnc_optimizer_backward_64_6_gelu,
                                               (const char*)s_tsnc_optimizer_backward_64_9_relu,  (const char*)s_tsnc_optimizer_backward_64_9_silu,  (const char*)s_tsnc_optimizer_backward_64_9_gelu,
                                               (const char*)s_tsnc_optimizer_backward_64_12_relu, (const char*)s_tsnc_optimizer_backward_64_12_silu, (const char*)s_tsnc_optimizer_backward_64_12_gelu};

static const size_t s_backwardPassSizes[] = {s_tsnc_optimizer_backward_16_6_relu_size,  s_tsnc_optimizer_backward_16_6_silu_size,  s_tsnc_optimizer_backward_16_6_gelu_size,
                                             s_tsnc_optimizer_backward_16_9_relu_size,  s_tsnc_optimizer_backward_16_9_silu_size,  s_tsnc_optimizer_backward_16_9_gelu_size,
                                             s_tsnc_optimizer_backward_16_12_relu_size, s_tsnc_optimizer_backward_16_12_silu_size, s_tsnc_optimizer_backward_16_12_gelu_size,
                                             s_tsnc_optimizer_backward_32_6_relu_size,  s_tsnc_optimizer_backward_32_6_silu_size,  s_tsnc_optimizer_backward_32_6_gelu_size,
                                             s_tsnc_optimizer_backward_32_9_relu_size,  s_tsnc_optimizer_backward_32_9_silu_size,  s_tsnc_optimizer_backward_32_9_gelu_size,
                                             s_tsnc_optimizer_backward_32_12_relu_size, s_tsnc_optimizer_backward_32_12_silu_size, s_tsnc_optimizer_backward_32_12_gelu_size,
                                             s_tsnc_optimizer_backward_64_6_relu_size,  s_tsnc_optimizer_backward_64_6_silu_size,  s_tsnc_optimizer_backward_64_6_gelu_size,
                                             s_tsnc_optimizer_backward_64_9_relu_size,  s_tsnc_optimizer_backward_64_9_silu_size,  s_tsnc_optimizer_backward_64_9_gelu_size,
                                             s_tsnc_optimizer_backward_64_12_relu_size, s_tsnc_optimizer_backward_64_12_silu_size, s_tsnc_optimizer_backward_64_12_gelu_size};

TSNC_STATIC_ASSERT(TSNC_ARRAY_ELEMENT_COUNT(s_backwardPassPointers) == BACKWARD_SHADER_PERMUTATION_COUNT);
TSNC_STATIC_ASSERT(TSNC_ARRAY_ELEMENT_COUNT(s_backwardPassSizes) == BACKWARD_SHADER_PERMUTATION_COUNT);

// Create the root signatures shared by every PSO permutation. Cheap (no shader compilation), so this stays eager.
static TsncReturnCode createRootSignatures(TsncCompressContext_Private* context)
{
    TSNC_ASSERT(context);

    TsncReturnCode returnCode = TSNC_OK;

    returnCode = createRootSignature(context, TSNC_SHADER_BINDING_LAYOUT_BACKWARD_6, &context->backwardRootSignature[0]);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = createRootSignature(context, TSNC_SHADER_BINDING_LAYOUT_BACKWARD_9, &context->backwardRootSignature[1]);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = createRootSignature(context, TSNC_SHADER_BINDING_LAYOUT_BACKWARD_12, &context->backwardRootSignature[2]);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = createRootSignature(context, TSNC_SHADER_BINDING_LAYOUT_ADAM, &context->adamRootSignature);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = createRootSignature(context, TSNC_SHADER_BINDING_LAYOUT_INIT_LATENT, &context->initLatentRootSignature);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    return TSNC_OK;
}

// Resolve the depth/output/shader permutation indices for the backward pass PSO matching the current parameters.
static TsncReturnCode computeBackwardShaderIndices(const TsncCompressContext_Private* context, uint32_t* outOutputIndex, uint32_t* outShaderIndex)
{
    TSNC_ASSERT(context);
    TSNC_ASSERT(outOutputIndex);
    TSNC_ASSERT(outShaderIndex);

    int32_t depthIndex = -1;
    switch (context->parameters.depth)
    {
    case 16:
        depthIndex = 0;
        break;
    case 32:
        depthIndex = 1;
        break;
    case 64:
        depthIndex = 2;
        break;
    default:
        break;
    }
    TSNC_RETURN_ON_ERROR(0 <= depthIndex && depthIndex < DEPTH_COUNT, TSNC_ERROR_INVALID_ARGUMENT);

    TSNC_RETURN_ON_ERROR(context->packedInputCount >= 2 && context->packedInputCount <= COMPRESS_MAX_PACKED_TEXTURE_COUNT, TSNC_ERROR_INVALID_ARGUMENT);
    *outOutputIndex = context->packedInputCount - 2;
    *outShaderIndex = BACKWARD_SHADER_INDEX(depthIndex, *outOutputIndex, (uint32_t)context->parameters.activationFunction);

    return TSNC_OK;
}

// Lazily compile the backward pass PSO for this permutation, reusing it if it was already compiled on this context.
static TsncReturnCode ensureBackwardPipelineState(TsncCompressContext_Private* context, uint32_t shaderIndex, uint32_t outputIndex)
{
    TSNC_ASSERT(context);

    if (context->backwardComputeState[shaderIndex])
        return TSNC_OK;

    return createComputeShader(context, s_backwardPassPointers[shaderIndex], s_backwardPassSizes[shaderIndex], context->backwardRootSignature[outputIndex], &context->backwardComputeState[shaderIndex]);
}

// Lazily compile the Adam optimizer PSO, reusing it if it was already compiled on this context.
static TsncReturnCode ensureAdamPipelineState(TsncCompressContext_Private* context)
{
    TSNC_ASSERT(context);

    if (context->adamComputeState)
        return TSNC_OK;

    return createComputeShader(context, (const char*)s_tsnc_optimizer_adam, s_tsnc_optimizer_adam_size, context->adamRootSignature, &context->adamComputeState);
}

// Lazily compile the latent initialization PSO, reusing it if it was already compiled on this context.
static TsncReturnCode ensureInitLatentPipelineState(TsncCompressContext_Private* context)
{
    TSNC_ASSERT(context);

    if (context->initLatentComputeState)
        return TSNC_OK;

    return createComputeShader(context, (const char*)s_tsnc_optimizer_init_latent, s_tsnc_optimizer_init_latent_size, context->initLatentRootSignature, &context->initLatentComputeState);
}

// Create a compress context.
TsncReturnCode tsncCompressPrivateContextCreate(const TsncContextParameters* contextParameters, TsncCompressContext* outContext)
{
    TSNC_STATIC_ASSERT(sizeof(TsncCompressContext) >= sizeof(TsncCompressContext_Private));
    TSNC_RETURN_ON_ERROR(contextParameters, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outContext, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(contextParameters->device, TSNC_ERROR_INVALID_ARGUMENT);
    TSNC_RETURN_ON_ERROR(contextParameters->allocationFunction, TSNC_ERROR_INVALID_ARGUMENT);
    TSNC_RETURN_ON_ERROR(contextParameters->freeFunction, TSNC_ERROR_INVALID_ARGUMENT);

    memset(outContext, 0, sizeof(TsncCompressContext));

    TsncCompressContext_Private* contextPrivate = (TsncCompressContext_Private*)outContext;

    // Create all the buffers we need.
    contextPrivate->device                     = contextParameters->device;
    contextPrivate->descriptorHeapCurrentIndex = 0;
    contextPrivate->constantRingIndex          = 0;
    contextPrivate->allocate                   = contextParameters->allocationFunction;
    contextPrivate->free                       = contextParameters->freeFunction;

    TsncReturnCode returnCode = TSNC_OK;
    HRESULT        result     = S_OK;

    returnCode = createGpuSubmissionObjects(contextPrivate);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    returnCode = createDescriptorHeaps(contextPrivate);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    returnCode = createConstantRingBuffer(contextPrivate);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    returnCode = createRootSignatures(contextPrivate);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    // Sampler
    D3D12_SAMPLER_DESC samplerDescription;
    samplerDescription.Filter         = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    samplerDescription.AddressU       = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samplerDescription.AddressV       = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samplerDescription.AddressW       = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    samplerDescription.MipLODBias     = 0.0f;
    samplerDescription.ComparisonFunc = D3D12_COMPARISON_FUNC_NONE;
    samplerDescription.BorderColor[0] = 0.0f;  // R
    samplerDescription.BorderColor[1] = 0.0f;  // G
    samplerDescription.BorderColor[2] = 0.0f;  // B
    samplerDescription.BorderColor[3] = 0.0f;  // A
    samplerDescription.MinLOD         = 0.0f;
    samplerDescription.MaxLOD         = D3D12_FLOAT32_MAX;
    samplerDescription.MaxAnisotropy  = 1;
    contextPrivate->device->CreateSampler(&samplerDescription, contextPrivate->samplerDescriptorHeap->GetCPUDescriptorHandleForHeapStart());

    // GPU is not kicked yet.
    contextPrivate->gpuKicked = false;

    return TSNC_OK;
}

// Create latent space rsources and data.
static TsncReturnCode createLatent(TsncCompressContext_Private* context, const TsncCompressTexture* currentLatentTexture, TsncCompressLatent_Private* outLatent)
{
    TSNC_RETURN_ON_ERROR(context, TSNC_ERROR_NULL_POINTER);

    TsncReturnCode returnCode    = TSNC_OK;
    HRESULT        d3dReturnCode = S_OK;

    const uint32_t latentMipCount = currentLatentTexture->description.mipLevels;

    // Create buffer for the latent data & copy the randomized latent data to the CPU-side upload resource.
    const uint32_t latentDataElementCount = tsncGetBlockCount(currentLatentTexture->description.width, currentLatentTexture->description.height, currentLatentTexture->description.mipLevels);
    const uint32_t latentElementSize      = sizeof(MlpBcBlock);
    const uint32_t latentDataBufferSize   = latentDataElementCount * latentElementSize;
    returnCode                            = createGpuBuffer(context, latentDataBufferSize, true, &outLatent->uploadData, &outLatent->data);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    TSNC_D3D12_SET_NAME(outLatent->data, "Latent data buffer");
    TSNC_D3D12_SET_NAME(outLatent->uploadData, "Latent data upload buffer");

    MlpBcBlock* latentDataBuffer = NULL;
    d3dReturnCode                = outLatent->uploadData->Map(0, NULL, (void**)&latentDataBuffer);
    TSNC_RETURN_ON_ERROR(d3dReturnCode == S_OK, TSNC_ERROR_DX12_ERROR);

    for (uint32_t currentBlockIndex = 0; currentBlockIndex < latentDataElementCount; ++currentBlockIndex)
    {
        for (uint32_t currentIndex = 0; currentIndex < LATENT_BC_BLOCK_SIZE; ++currentIndex)
        {
            latentDataBuffer[currentBlockIndex].values[currentIndex].x = nextNormalRandom(&context->randomState);
            latentDataBuffer[currentBlockIndex].values[currentIndex].y = 0;
            latentDataBuffer[currentBlockIndex].values[currentIndex].z = 0.0f;
            latentDataBuffer[currentBlockIndex].values[currentIndex].w = 0.0f;
        }
    }

    outLatent->uploadData->Unmap(0, NULL);

    // Create a buffer for the dims & copy the dimensions into the CPU-side upload resource.
    const uint32_t dimensionsBufferElementSize = sizeof(ConstantDimension);
    const uint32_t dimensionsBufferSize        = latentMipCount * dimensionsBufferElementSize;
    returnCode                                 = createGpuBuffer(context, dimensionsBufferSize, false, &outLatent->dimensionsUploadBuffer, &outLatent->dimensionsBuffer);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    TSNC_D3D12_SET_NAME(outLatent->dimensionsBuffer, "Latent dimensions buffer");
    TSNC_D3D12_SET_NAME(outLatent->dimensionsUploadBuffer, "Latent dimensions upload buffer");

    ConstantDimension* dimensionsDataBuffer = NULL;
    d3dReturnCode                           = outLatent->dimensionsUploadBuffer->Map(0, NULL, (void**)&dimensionsDataBuffer);
    TSNC_RETURN_ON_ERROR(d3dReturnCode == S_OK, TSNC_ERROR_DX12_ERROR);
    uint32_t currentMipWidth  = currentLatentTexture->description.width;
    uint32_t currentMipHeight = currentLatentTexture->description.height;
    for (uint32_t currentMipLevel = 0; currentMipLevel < latentMipCount; ++currentMipLevel)
    {
        const ConstantDimension currentDimensions = {currentMipWidth, currentMipHeight};
        outLatent->dimensions[currentMipLevel].x  = currentDimensions.x;
        outLatent->dimensions[currentMipLevel].y  = currentDimensions.y;
        dimensionsDataBuffer[currentMipLevel]     = currentDimensions;

        currentMipWidth  = TSNC_MAX(1, currentMipWidth >> 1);
        currentMipHeight = TSNC_MAX(1, currentMipHeight >> 1);
    }

    outLatent->dimensionsUploadBuffer->Unmap(0, NULL);

    // Create buffer for the offsets  & copy the dimensions into the CPU-side upload resource.
    const uint32_t offsetsBufferElementSize = sizeof(uint32_t);
    const uint32_t offsetsBufferSize        = latentMipCount * offsetsBufferElementSize;
    returnCode                              = createGpuBuffer(context, offsetsBufferSize, false, &outLatent->offsetsUploadBuffer, &outLatent->offsetsBuffer);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    TSNC_D3D12_SET_NAME(outLatent->offsetsBuffer, "Latent offsets buffer");
    TSNC_D3D12_SET_NAME(outLatent->offsetsUploadBuffer, "Latent offsets upload buffer");

    uint32_t* offsetDataBuffer = NULL;
    d3dReturnCode              = outLatent->offsetsUploadBuffer->Map(0, NULL, (void**)&offsetDataBuffer);
    TSNC_RETURN_ON_ERROR(d3dReturnCode == S_OK, TSNC_ERROR_DX12_ERROR);
    currentMipWidth              = currentLatentTexture->description.width;
    currentMipHeight             = currentLatentTexture->description.height;
    uint32_t currentElementCount = 0;
    for (uint32_t currentMipLevel = 0; currentMipLevel < latentMipCount; ++currentMipLevel)
    {
        const uint32_t currentOffset      = currentElementCount * LATENT_BC_BLOCK_SIZE;
        offsetDataBuffer[currentMipLevel] = currentOffset;
        currentElementCount += TSNC_MAX(1, (TSNC_ALIGN_UP(currentMipWidth, TSNC_BC1_BLOCK_WIDTH) / TSNC_BC1_BLOCK_WIDTH) * (TSNC_ALIGN_UP(currentMipHeight, TSNC_BC1_BLOCK_HEIGHT) / TSNC_BC1_BLOCK_HEIGHT));
        currentMipWidth  = TSNC_MAX(1, currentMipWidth >> 1);
        currentMipHeight = TSNC_MAX(1, currentMipHeight >> 1);
    }

    outLatent->offsetsUploadBuffer->Unmap(0, NULL);

    // Constant buffers, one per mip level.
    const uint32_t constantBufferElementSize = TSNC_ALIGN_UP(sizeof(ConstantLatent), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    const uint32_t constantBufferSize        = latentMipCount * constantBufferElementSize;
    returnCode                               = createGpuBuffer(context, constantBufferSize, true, &outLatent->constantUploadBuffer, &outLatent->constantBuffer);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    TSNC_D3D12_SET_NAME(outLatent->constantBuffer, "Latent constant buffer");
    TSNC_D3D12_SET_NAME(outLatent->constantUploadBuffer, "Latent constant upload buffer");

    void* constantBufferBase = NULL;
    d3dReturnCode            = outLatent->constantUploadBuffer->Map(0, NULL, (void**)&constantBufferBase);
    TSNC_RETURN_ON_ERROR(d3dReturnCode == S_OK, TSNC_ERROR_DX12_ERROR);

    for (uint32_t currentMipIndex = 0; currentMipIndex < latentMipCount; ++currentMipIndex)
    {
        const ConstantDimension* currentDimensions = &outLatent->dimensions[currentMipIndex];
        const uint32_t           dispatchX         = TSNC_ALIGN_UP(currentDimensions->x, TSNC_BC1_BLOCK_WIDTH) / TSNC_BC1_BLOCK_WIDTH;
        const uint32_t           dispatchY         = TSNC_ALIGN_UP(currentDimensions->y, TSNC_BC1_BLOCK_HEIGHT) / TSNC_BC1_BLOCK_HEIGHT;
        const uint32_t           dispatchZ         = 1;
        ConstantLatent* currentConstantBuffer = (ConstantLatent*)((uintptr_t)constantBufferBase + (currentMipIndex * TSNC_ALIGN_UP(sizeof(ConstantLatent), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT)));

        currentConstantBuffer->dispatchSize[0]           = dispatchX;
        currentConstantBuffer->dispatchSize[1]           = dispatchY;
        currentConstantBuffer->dispatchSize[2]           = 1;
        currentConstantBuffer->lod                       = currentMipIndex;
        currentConstantBuffer->diffTexture.texDimsLength = latentMipCount;
        currentConstantBuffer->diffTexture.uvShift[0]    = 0.0f;
        currentConstantBuffer->diffTexture.uvShift[1]    = 0.0f;
    }
    outLatent->constantUploadBuffer->Unmap(0, NULL);

    outLatent->dataElements = latentDataElementCount * LATENT_BC_BLOCK_SIZE;
    outLatent->mipCount     = latentMipCount;
    outLatent->uvShifts[0]  = 0.0f;
    outLatent->uvShifts[1]  = 0.0f;

    // GPU commands to upload the data we need for the latents.
    context->commandList->CopyBufferRegion(outLatent->data, 0, outLatent->uploadData, 0, latentDataBufferSize);
    context->commandList->CopyBufferRegion(outLatent->dimensionsBuffer, 0, outLatent->dimensionsUploadBuffer, 0, dimensionsBufferSize);
    context->commandList->CopyBufferRegion(outLatent->offsetsBuffer, 0, outLatent->offsetsUploadBuffer, 0, offsetsBufferSize);
    context->commandList->CopyBufferRegion(outLatent->constantBuffer, 0, outLatent->constantUploadBuffer, 0, constantBufferSize);

    // Transition the latent buffers to their target states.
    D3D12_RESOURCE_BARRIER barriers[4];
    barriers[0].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[0].Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barriers[0].Transition.pResource   = outLatent->data;
    barriers[0].Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barriers[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[0].Transition.Subresource = 0;

    barriers[1].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[1].Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barriers[1].Transition.pResource   = outLatent->dimensionsBuffer;
    barriers[1].Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    barriers[1].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[1].Transition.Subresource = 0;

    barriers[2].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[2].Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barriers[2].Transition.pResource   = outLatent->offsetsBuffer;
    barriers[2].Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    barriers[2].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[2].Transition.Subresource = 0;

    barriers[3].Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barriers[3].Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barriers[3].Transition.pResource   = outLatent->constantBuffer;
    barriers[3].Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    barriers[3].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barriers[3].Transition.Subresource = 0;

    context->commandList->ResourceBarrier(4, barriers);

    return TSNC_OK;
}

// Get the next handle in sequence.
static TsncReturnCode getNextDescriptorHandle(TsncCompressContext_Private* context, D3D12_CPU_DESCRIPTOR_HANDLE* outCpuHandle, D3D12_GPU_DESCRIPTOR_HANDLE* outGpuHandle)
{
    TSNC_ASSERT(context);
    TSNC_RETURN_ON_ERROR(context, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(context->descriptorHeapCurrentIndex < DESCRIPTOR_HEAP_SIZE, TSNC_ERROR_OUT_OF_MEMORY);
    TSNC_RETURN_ON_ERROR(outCpuHandle, TSNC_ERROR_NULL_POINTER);

    D3D12_CPU_DESCRIPTOR_HANDLE cpuBase = context->descriptorHeap->GetCPUDescriptorHandleForHeapStart();
    D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = context->descriptorHeap->GetGPUDescriptorHandleForHeapStart();

    // Get the handle offset and add that.
    const uint32_t offset = (context->descriptorHeapCurrentIndex * context->descriptorHeapHandleIncrementSize);
    outCpuHandle->ptr     = (size_t)(cpuBase.ptr + offset);

    if (outGpuHandle)
    {
        outGpuHandle->ptr = (size_t)(gpuBase.ptr + offset);
    }

    return TSNC_OK;
}

// Allocate a descriptor handle.
static TsncReturnCode allocateDescriptorHandle(TsncCompressContext_Private* context, D3D12_CPU_DESCRIPTOR_HANDLE* outCpuHandle, D3D12_GPU_DESCRIPTOR_HANDLE* outGpuHandle)
{
    TSNC_ASSERT(context);
    TSNC_RETURN_ON_ERROR(context, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(context->descriptorHeapCurrentIndex < DESCRIPTOR_HEAP_SIZE, TSNC_ERROR_OUT_OF_MEMORY);
    TSNC_RETURN_ON_ERROR(outCpuHandle, TSNC_ERROR_NULL_POINTER);

    TsncReturnCode returnCode = getNextDescriptorHandle(context, outCpuHandle, outGpuHandle);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    // Advance the offset.
    context->descriptorHeapCurrentIndex++;
    return TSNC_OK;
}

// Create a buffer SRV.
static TsncReturnCode createBufferSrv(TsncCompressContext_Private* context,
                                      ID3D12Resource*              resource,
                                      const uint32_t               elementCount,
                                      const uint32_t               elementStride,
                                      D3D12_CPU_DESCRIPTOR_HANDLE* outCpuHandle,
                                      D3D12_GPU_DESCRIPTOR_HANDLE* outGpuHandle)
{
    TSNC_ASSERT(context);
    TSNC_ASSERT(resource);
    TSNC_ASSERT(outCpuHandle);

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDescription;
    memset(&srvDescription, 0, sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC));
    srvDescription.Format                     = DXGI_FORMAT_UNKNOWN;
    srvDescription.ViewDimension              = D3D12_SRV_DIMENSION_BUFFER;
    srvDescription.Shader4ComponentMapping    = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDescription.Buffer.FirstElement        = 0;
    srvDescription.Buffer.Flags               = D3D12_BUFFER_SRV_FLAG_NONE;
    srvDescription.Buffer.NumElements         = elementCount;
    srvDescription.Buffer.StructureByteStride = elementStride;
    TsncReturnCode returnCode                 = allocateDescriptorHandle(context, outCpuHandle, outGpuHandle);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    context->device->CreateShaderResourceView(resource, &srvDescription, *outCpuHandle);

    return TSNC_OK;
}

// Create a texture SRV.
static TsncReturnCode createTextureSrv(TsncCompressContext_Private* context,
                                       ID3D12Resource*              resource,
                                       DXGI_FORMAT                  format,
                                       const uint32_t               mipLevels,
                                       D3D12_CPU_DESCRIPTOR_HANDLE* outCpuHandle,
                                       D3D12_GPU_DESCRIPTOR_HANDLE* outGpuHandle)
{
    TSNC_ASSERT(context);
    TSNC_ASSERT(resource);
    TSNC_ASSERT(outCpuHandle);

    D3D12_SHADER_RESOURCE_VIEW_DESC srvDescription;
    memset(&srvDescription, 0, sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC));
    srvDescription.Format                        = format;
    srvDescription.ViewDimension                 = D3D12_SRV_DIMENSION_TEXTURE2D;
    srvDescription.Shader4ComponentMapping       = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srvDescription.Texture2D.MipLevels           = mipLevels;
    srvDescription.Texture2D.MostDetailedMip     = 0;
    srvDescription.Texture2D.PlaneSlice          = 0;
    srvDescription.Texture2D.ResourceMinLODClamp = 0.0f;
    TsncReturnCode returnCode                    = allocateDescriptorHandle(context, outCpuHandle, outGpuHandle);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    context->device->CreateShaderResourceView(resource, &srvDescription, *outCpuHandle);

    return TSNC_OK;
}

// Create a buffer UAV.
static TsncReturnCode createBufferUav(TsncCompressContext_Private* context,
                                      ID3D12Resource*              resource,
                                      const uint32_t               elementCount,
                                      const uint32_t               elementStride,
                                      D3D12_CPU_DESCRIPTOR_HANDLE* outCpuHandle,
                                      D3D12_GPU_DESCRIPTOR_HANDLE* outGpuHandle)
{
    TSNC_ASSERT(context);
    TSNC_ASSERT(resource);
    TSNC_ASSERT(outCpuHandle);

    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDescription;
    memset(&uavDescription, 0, sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC));
    uavDescription.Format                      = DXGI_FORMAT_UNKNOWN;
    uavDescription.ViewDimension               = D3D12_UAV_DIMENSION_BUFFER;
    uavDescription.Buffer.CounterOffsetInBytes = 0;
    uavDescription.Buffer.FirstElement         = 0;
    uavDescription.Buffer.Flags                = D3D12_BUFFER_UAV_FLAG_NONE;
    uavDescription.Buffer.NumElements          = elementCount;
    uavDescription.Buffer.StructureByteStride  = elementStride;
    TsncReturnCode returnCode                  = allocateDescriptorHandle(context, outCpuHandle, outGpuHandle);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    context->device->CreateUnorderedAccessView(resource, NULL, &uavDescription, *outCpuHandle);

    return TSNC_OK;
}

// Initialize the latent values.
static TsncReturnCode initializeLatent(TsncCompressContext_Private* context, const TsncCompressLatent_Private* latent)
{
    TSNC_ASSERT(context);
    TSNC_ASSERT(latent);

    TsncReturnCode              returnCode = TSNC_OK;
    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle;

    // SRVs
    D3D12_GPU_DESCRIPTOR_HANDLE baseSrv;
    returnCode = createBufferSrv(context, latent->dimensionsBuffer, latent->mipCount, sizeof(ConstantDimension), &cpuHandle, &baseSrv);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = createBufferSrv(context, latent->offsetsBuffer, latent->mipCount, sizeof(uint32_t), &cpuHandle, NULL);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    // UAVs
    D3D12_GPU_DESCRIPTOR_HANDLE baseUav;
    returnCode = createBufferUav(context, latent->data, latent->dataElements, sizeof(BufferGradient), &cpuHandle, &baseUav);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    for (uint32_t currentMipIndex = 0; currentMipIndex < latent->mipCount; ++currentMipIndex)
    {
        const ConstantDimension* currentDimensions = &latent->dimensions[currentMipIndex];

        // Calculate the dimensions.
        const uint32_t blockWidth  = TSNC_ALIGN_UP(currentDimensions->x, TSNC_BC1_BLOCK_WIDTH) / TSNC_BC1_BLOCK_WIDTH;
        const uint32_t blockHeight = TSNC_ALIGN_UP(currentDimensions->y, TSNC_BC1_BLOCK_HEIGHT) / TSNC_BC1_BLOCK_HEIGHT;
        const uint32_t dispatchX   = TSNC_ALIGN_UP(blockWidth, 32) / 32;
        const uint32_t dispatchY   = TSNC_ALIGN_UP(blockHeight, 32) / 32;
        const uint32_t dispatchZ   = 1;

        D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDescription;
        cbvDescription.BufferLocation = latent->constantBuffer->GetGPUVirtualAddress() + (currentMipIndex * TSNC_ALIGN_UP(sizeof(ConstantLatent), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT));
        cbvDescription.SizeInBytes    = TSNC_ALIGN_UP(sizeof(ConstantLatent), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

        // Set the state we need to dispatch.
        context->commandList->SetComputeRootSignature(context->initLatentRootSignature);
        ID3D12DescriptorHeap* descriptorHeaps[1] = {context->descriptorHeap};
        context->commandList->SetDescriptorHeaps(1, descriptorHeaps);
        context->commandList->SetComputeRootConstantBufferView(TSNC_INIT_LATENT_ROOT_CBV, cbvDescription.BufferLocation);
        context->commandList->SetComputeRootDescriptorTable(TSNC_INIT_LATENT_ROOT_SRV, baseSrv);
        context->commandList->SetComputeRootDescriptorTable(TSNC_INIT_LATENT_ROOT_UAV, baseUav);
        context->commandList->SetPipelineState(context->initLatentComputeState);
        context->commandList->Dispatch(dispatchX, dispatchY, dispatchZ);

        // Barrier after the initialization of latent values.
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        context->commandList->ResourceBarrier(1, &barrier);
    }

    return TSNC_OK;
}

// Create resources for backward pass.
static TsncReturnCode createBackward(TsncCompressContext_Private* context, const TsncCompressTextureCollection* inputTextures)
{
    TsncReturnCode returnCode    = TSNC_OK;
    HRESULT        d3dReturnCode = S_OK;

    TsncCompressTextureCollection_Private* outputTextures = &context->outputTextures;

    const uint32_t constantBufferSize = TSNC_ALIGN_UP(sizeof(ConstantBackward), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    returnCode                        = createGpuBuffer(context, constantBufferSize, true, &context->backwardConstantUploadBuffer, &context->backwardConstantBuffer);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    TSNC_D3D12_SET_NAME(context->backwardConstantUploadBuffer, "Backward constant upload buffer");
    TSNC_D3D12_SET_NAME(context->backwardConstantBuffer, "Backward constant buffer");

    ConstantBackward* constantBuffer = NULL;
    d3dReturnCode                    = context->backwardConstantUploadBuffer->Map(0, NULL, (void**)&constantBuffer);
    TSNC_RETURN_ON_ERROR(d3dReturnCode == S_OK, TSNC_ERROR_DX12_ERROR);

    // Calculate the latent mip counts based on output texture dimensions.
    uint32_t latentMipCount[4] = {0};
    float    lodMax            = 0.0f;
    for (uint32_t currentLatentIndex = 0; currentLatentIndex < outputTextures->textureCount; ++currentLatentIndex)
    {
        const uint32_t outputWidth     = outputTextures->textures[currentLatentIndex].description.width;
        const uint32_t outputHeight    = outputTextures->textures[currentLatentIndex].description.height;
        const float    currentLodCount = (float)outputTextures->textures[currentLatentIndex].description.mipLevels;

        latentMipCount[currentLatentIndex] = currentLodCount;
        lodMax                             = TSNC_MAX(lodMax, currentLodCount);
    }

    // Program the constant buffer with the values.
    constantBuffer->dispatchSize[0] = context->parameters.window;
    constantBuffer->dispatchSize[1] = context->parameters.window;
    constantBuffer->lodMax          = lodMax;
    for (uint32_t currentLatentIndex = 0; currentLatentIndex < TSNC_TEXTURE_BUNDLE_MAX_LATENTS; ++currentLatentIndex)
    {
        constantBuffer->latent.latents[currentLatentIndex].texDimsLength = latentMipCount[currentLatentIndex];
        constantBuffer->latent.latents[currentLatentIndex].uvShift[0]    = 0.0f;
        constantBuffer->latent.latents[currentLatentIndex].uvShift[1]    = 0.0f;
    }

    const uint32_t outputChannelCount = getMlpOutputChannelCount(context->packedInputCount);
    for (uint32_t outputChannelIndex = 0; outputChannelIndex < OUTPUT_CHANNEL_COUNT_MAX; ++outputChannelIndex)
    {
        constantBuffer->lossScales[outputChannelIndex] = outputChannelIndex < context->inputChannelCount ? context->inverseColorTransform[outputChannelIndex * outputChannelCount + outputChannelIndex]
                                                                                                         : 0.0f;
    }

    context->backwardConstantUploadBuffer->Unmap(0, NULL);
    context->commandList->CopyBufferRegion(context->backwardConstantBuffer, 0, context->backwardConstantUploadBuffer, 0, sizeof(ConstantBackward));

    context->backwardCbvAddress = context->backwardConstantBuffer->GetGPUVirtualAddress();

    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle;
    const uint32_t              descriptorStartIndex = context->descriptorHeapCurrentIndex;

    // SRVs
    returnCode = getNextDescriptorHandle(context, &cpuHandle, &context->backwardBaseSrv);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    // s0 : latent (8)
    for (uint32_t currentLatentIndex = 0; currentLatentIndex < TSNC_TEXTURE_BUNDLE_MAX_LATENTS; ++currentLatentIndex)
    {
        const TsncCompressLatent_Private* currentLatent = &context->latents[currentLatentIndex];
        returnCode                                      = createBufferSrv(context, currentLatent->dimensionsBuffer, currentLatent->mipCount, sizeof(ConstantDimension), &cpuHandle, NULL);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = createBufferSrv(context, currentLatent->offsetsBuffer, currentLatent->mipCount, sizeof(uint32_t), &cpuHandle, NULL);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    // s8..s11 : input textures
    for (uint32_t currentInputIndex = 0; currentInputIndex < inputTextures->textureCount; ++currentInputIndex)
    {
        const uint32_t currentMipLevels = inputTextures->textures[currentInputIndex].description.mipLevels;
        returnCode                      = createTextureSrv(context, context->inputResource[currentInputIndex], DXGI_FORMAT_R32G32B32A32_FLOAT, currentMipLevels, &cpuHandle, NULL);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    // UAVs
    D3D12_GPU_DESCRIPTOR_HANDLE baseUav;
    returnCode = getNextDescriptorHandle(context, &cpuHandle, &context->backwardBaseUav);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    // u0: hash (1)
    returnCode = createBufferUav(context, context->hashBuffer, context->hashBufferElementCount, sizeof(uint32_t), &cpuHandle, NULL);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    // u1 : latent (4)
    for (uint32_t currentLatentIndex = 0; currentLatentIndex < TSNC_TEXTURE_BUNDLE_MAX_LATENTS; ++currentLatentIndex)
    {
        const TsncCompressLatent_Private* currentLatent = &context->latents[currentLatentIndex];
        returnCode                                      = createBufferUav(context, currentLatent->data, currentLatent->dataElements, sizeof(BufferGradient), &cpuHandle, NULL);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    // u5 : mlp (3)
    for (uint32_t currentMlpLayerIndex = 0; currentMlpLayerIndex < TSNC_TEXTURE_BUNDLE_MAX_LAYERS; ++currentMlpLayerIndex)
    {
        const uint32_t layerSize = context->mlpLayerElementCount[currentMlpLayerIndex];
        returnCode               = createBufferUav(context, context->mlpLayerBuffers[currentMlpLayerIndex], layerSize, sizeof(BufferGradient), &cpuHandle, NULL);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    const uint32_t expectedDescriptorCount = TSNC_BACKWARD_UAV_COUNT + TSNC_BACKWARD_LATENT_SRV_COUNT + inputTextures->textureCount;
    TSNC_RETURN_ON_ERROR(context->descriptorHeapCurrentIndex - descriptorStartIndex == expectedDescriptorCount, TSNC_ERROR_OUT_OF_BOUNDS);

    return TSNC_OK;
}

// Helper to fill a buffer of weights and biases for the MLP.
static TsncReturnCode fillWeightBiasBuffer(TsncCompressContext_Private* context, float* buffer, size_t bufferSize, uint32_t inputCount, uint32_t outputCount, bool distributionStandard)
{
    TSNC_ASSERT(buffer);
    TSNC_ASSERT(inputCount > 0);
    TSNC_ASSERT(outputCount > 0);

    const uint32_t weightCount = inputCount * outputCount;
    const uint32_t biasCount   = outputCount;

    float* weightBuffer = buffer;
    float* biasBuffer   = weightBuffer + weightCount;

    // Initialize weights from a standard normal distribution.
    for (uint32_t currentWeightIndex = 0; currentWeightIndex < weightCount; ++currentWeightIndex)
        weightBuffer[currentWeightIndex] = nextNormalRandom(&context->randomState);

    // Now the biases, starting at zero.
    for (uint32_t currentBiasIndex = 0; currentBiasIndex < biasCount; ++currentBiasIndex)
        biasBuffer[currentBiasIndex] = 0.0f;

    // Generate a set of random numbers adhering to aspecific distribution.
    const uint32_t randomDistributionRowWidth     = 10000;
    const uint32_t randomDistributionElementCount = randomDistributionRowWidth * inputCount;
    float*         vec                            = (float*)context->allocate(sizeof(float) * randomDistributionElementCount);
    TSNC_RETURN_ON_ERROR(vec, TSNC_ERROR_OUT_OF_MEMORY);

    if (distributionStandard)
    {
        for (uint32_t currentValueIndex = 0; currentValueIndex < randomDistributionElementCount; ++currentValueIndex)
            vec[currentValueIndex] = TSNC_MAX(nextNormalRandom(&context->randomState), 0.0f);
    }
    else
    {
        for (uint32_t currentValueIndex = 0; currentValueIndex < randomDistributionElementCount; ++currentValueIndex)
            vec[currentValueIndex] = nextUniformRandom(&context->randomState);
    }

    // Matrix multiply the random quantity matrix by the weights.
    float* resultMatrix = (float*)context->allocate(sizeof(float) * biasCount * randomDistributionRowWidth);
    if (!resultMatrix)
    {
        context->free(vec);
    }

    TSNC_RETURN_ON_ERROR(resultMatrix, TSNC_ERROR_OUT_OF_MEMORY);

    tsncMatrixMultiply(vec, weightBuffer, randomDistributionRowWidth, inputCount, outputCount, resultMatrix);

    // Compute standard deviation of all rows of the matrix.
    float* resultStdDev = (float*)context->allocate(sizeof(float) * biasCount);
    if (!resultStdDev)
    {
        context->free(vec);
        context->free(resultMatrix);
    }
    TSNC_RETURN_ON_ERROR(resultStdDev, TSNC_ERROR_OUT_OF_MEMORY);
    tsncMatrixStandardDeviation(resultMatrix, randomDistributionRowWidth, biasCount, 0, resultStdDev);

    // Divide through by the standard deviation accounting for broadcast rules.
    tsncMatrixDivideColumns(weightBuffer, inputCount, outputCount, resultStdDev);

    for (uint32_t currentBiasIndex = 0; currentBiasIndex < biasCount; ++currentBiasIndex)
    {
        double sum = 0.0;

        for (uint32_t currentRowIndex = 0; currentRowIndex < randomDistributionRowWidth; ++currentRowIndex)
        {
            sum += resultMatrix[currentRowIndex * biasCount + currentBiasIndex] / resultStdDev[currentBiasIndex];
        }

        biasBuffer[currentBiasIndex] = (float)(-sum / (double)randomDistributionRowWidth);
    }

    // Write every 16 bytes from the back of the buffer so its safe from overwrite.
    BufferGradient* finalValues    = (BufferGradient*)((uintptr_t)buffer + bufferSize - sizeof(BufferGradient));
    const size_t    lastValueIndex = (weightCount + biasCount - 1);
    float*          value          = buffer + lastValueIndex;
    for (int32_t currentValueIndex = lastValueIndex; currentValueIndex >= 0; --currentValueIndex)
    {
        finalValues->x = *value;
        finalValues->y = 0;
        finalValues->z = 0.0f;
        finalValues->w = 0.0f;

        // Bring the pointers back.
        finalValues--;
        value--;
    }

    // Free all the temporary memory we used.
    context->free(vec);
    context->free(resultMatrix);
    context->free(resultStdDev);

    return TSNC_OK;
}

// Dispatch the backward pass.
static TsncReturnCode backward(TsncCompressContext_Private* context)
{
    TSNC_ASSERT(context);

    // Sampler
    D3D12_GPU_DESCRIPTOR_HANDLE baseSampler = context->samplerDescriptorHeap->GetGPUDescriptorHandleForHeapStart();

    uint32_t       outputIndex  = 0;
    uint32_t       currentIndex = 0;
    TsncReturnCode returnCode   = computeBackwardShaderIndices(context, &outputIndex, &currentIndex);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    // Set the state we need to dispatch.
    context->commandList->SetComputeRootSignature(context->backwardRootSignature[outputIndex]);
    ID3D12DescriptorHeap* descriptorHeaps[2] = {context->descriptorHeap, context->samplerDescriptorHeap};
    context->commandList->SetDescriptorHeaps(2, descriptorHeaps);
    context->commandList->SetComputeRootConstantBufferView(0, context->backwardCbvAddress);  // CBV
    context->commandList->SetComputeRootDescriptorTable(1, context->backwardBaseSrv);        // SRV
    context->commandList->SetComputeRootDescriptorTable(2, context->backwardBaseUav);        // UAV
    context->commandList->SetComputeRootDescriptorTable(3, baseSampler);                     // Samplers
    context->commandList->SetPipelineState(context->backwardComputeState[currentIndex]);
    context->commandList->Dispatch(TSNC_ALIGN_UP(context->parameters.window, BACKWARD_THREAD_GROUP_X) / BACKWARD_THREAD_GROUP_X,
                                   TSNC_ALIGN_UP(context->parameters.window, BACKWARD_THREAD_GROUP_Y) / BACKWARD_THREAD_GROUP_Y,
                                   1);

    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    context->commandList->ResourceBarrier(1, &barrier);

    return TSNC_OK;
}

// Dispatch the adam pass.
static TsncReturnCode adam(TsncCompressContext_Private* context, ID3D12Resource* buffer, uint32_t elementCount, uint32_t cumulativeSize, uint32_t dispatchX, uint32_t dispatchY, float learningRate, uint32_t index)
{
    TSNC_ASSERT(context);

    const float t         = (float)index + 1.0f;
    const float b1        = 0.9f;
    const float b2        = 0.999f;
    const float denom1    = 1.0f - powf(b1, t);
    const float denom2    = 1.0f - powf(b2, t);
    const float invDenom1 = 1.0f / ((denom1 > TSNC_EPSILON) ? denom1 : TSNC_EPSILON);
    const float invDenom2 = 1.0f / ((denom2 > TSNC_EPSILON) ? denom2 : TSNC_EPSILON);

    TsncReturnCode returnCode    = TSNC_OK;
    HRESULT        d3dReturnCode = S_OK;

    const uint32_t dispatchZ = 1;

    // Allocate a chunk of constant buffer ring & populate it.
    uint8_t*    basePointer = NULL;
    D3D12_RANGE range;
    range.Begin   = context->constantRingIndex * TSNC_ALIGN_UP(sizeof(ConstantAdam), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    range.End     = range.Begin + TSNC_ALIGN_UP(sizeof(ConstantAdam), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    d3dReturnCode = context->constantUploadRingBuffer->Map(0, NULL, (void**)&basePointer);
    TSNC_RETURN_ON_ERROR(d3dReturnCode == S_OK, TSNC_ERROR_DX12_ERROR);

    ConstantAdam* constantBuffer    = (ConstantAdam*)(basePointer + range.Begin);
    constantBuffer->cumulativeSize  = cumulativeSize;
    constantBuffer->dispatchSize[0] = dispatchX;
    constantBuffer->dispatchSize[1] = dispatchY;
    constantBuffer->dispatchSize[2] = dispatchZ;
    constantBuffer->learningRate    = learningRate;
    constantBuffer->beta1           = b1;
    constantBuffer->beta2           = b2;
    constantBuffer->invBias1        = invDenom1;
    constantBuffer->invBias2        = invDenom2;
    constantBuffer->step            = index;

    context->constantUploadRingBuffer->Unmap(0, &range);

    // Create a CBV for this region of the CB ring.
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbvDescription;
    cbvDescription.BufferLocation = context->constantUploadRingBuffer->GetGPUVirtualAddress() +
                                    context->constantRingIndex * TSNC_ALIGN_UP(sizeof(ConstantAdam), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
    cbvDescription.SizeInBytes = TSNC_ALIGN_UP(sizeof(ConstantAdam), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);

    // UAV
    D3D12_GPU_DESCRIPTOR_HANDLE baseUav;
    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle;
    createBufferUav(context, buffer, elementCount, sizeof(BufferGradient), &cpuHandle, &baseUav);

    // Sampler
    D3D12_GPU_DESCRIPTOR_HANDLE baseSampler = context->samplerDescriptorHeap->GetGPUDescriptorHandleForHeapStart();

    PIXBeginEvent(context->commandList, PIX_COLOR(255, 0, 0), "Adam");

    // Set the state we need to dispatch.
    context->commandList->SetComputeRootSignature(context->adamRootSignature);
    ID3D12DescriptorHeap* descriptorHeaps[1] = {context->descriptorHeap};
    context->commandList->SetDescriptorHeaps(1, descriptorHeaps);
    context->commandList->SetComputeRootConstantBufferView(0, cbvDescription.BufferLocation);  // CBV
    context->commandList->SetComputeRootDescriptorTable(1, baseUav);                           // UAV
    context->commandList->SetPipelineState(context->adamComputeState);
    context->commandList->Dispatch(TSNC_MAX((dispatchX + 31) / 32, 1), TSNC_MAX((dispatchY + 31) / 32, 1), 1);

    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    context->commandList->ResourceBarrier(1, &barrier);

    PIXEndEvent(context->commandList);

    // Advance the constant buffer ring.
    context->constantRingIndex++;

    return TSNC_OK;
}

// Kick adam passes for each MLP layer.
static TsncReturnCode optimizeMultilayerPerceptron(TsncCompressContext_Private* context, float learningRate, uint32_t index)
{
    TSNC_ASSERT(context);

    TsncReturnCode returnCode = TSNC_OK;

    PIXBeginEvent(context->commandList, PIX_COLOR(255, 0, 0), "Optimize MLP");

    const uint32_t scalarsPerThread = 4;

    // Kick batch of adam passes.
    {
        const uint32_t cumulativeSize = 12 * context->parameters.depth + context->parameters.depth;
        const uint32_t groups         = TSNC_ALIGN_UP(cumulativeSize, scalarsPerThread) / scalarsPerThread;  // 4 scalars per thread
        uint32_t       dispatchX      = (TSNC_MIN(groups, 32));
        uint32_t       dispatchY      = ((groups + dispatchX - 1) / dispatchX);
        dispatchX                     = TSNC_MAX(1, dispatchX);
        dispatchY                     = TSNC_MAX(1, dispatchY);

        returnCode = adam(context, context->mlpLayerBuffers[0], context->mlpLayerElementCount[0], cumulativeSize, dispatchX, dispatchY, learningRate, index);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    {
        const uint32_t cumulativeSize = context->parameters.depth * context->parameters.depth + context->parameters.depth;
        const uint32_t groups         = TSNC_ALIGN_UP(cumulativeSize, scalarsPerThread) / scalarsPerThread;  // 4 scalars per thread
        uint32_t       dispatchX      = (TSNC_MIN(groups, 32));
        uint32_t       dispatchY      = ((groups + dispatchX - 1) / dispatchX);
        dispatchX                     = TSNC_MAX(1, dispatchX);
        dispatchY                     = TSNC_MAX(1, dispatchY);

        returnCode = adam(context, context->mlpLayerBuffers[1], context->mlpLayerElementCount[1], cumulativeSize, dispatchX, dispatchY, learningRate, index);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    {
        const uint32_t outputCount    = getMlpOutputChannelCount(context->packedInputCount);
        const uint32_t cumulativeSize = context->parameters.depth * outputCount + outputCount;
        const uint32_t groups         = TSNC_ALIGN_UP(cumulativeSize, scalarsPerThread) / scalarsPerThread;  // 4 scalars per thread
        uint32_t       dispatchX      = (TSNC_MIN(groups, 32));
        uint32_t       dispatchY      = ((groups + dispatchX - 1) / dispatchX);
        dispatchX                     = TSNC_MAX(1, dispatchX);
        dispatchY                     = TSNC_MAX(1, dispatchY);

        returnCode = adam(context, context->mlpLayerBuffers[2], context->mlpLayerElementCount[2], cumulativeSize, dispatchX, dispatchY, learningRate, index);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    PIXEndEvent(context->commandList);

    return TSNC_OK;
}

// Kick adam passes for each latent buffer.
static TsncReturnCode optimizeLatents(TsncCompressContext_Private* context, float learningRate, uint32_t index)
{
    TSNC_ASSERT(context);

    TsncReturnCode returnCode = TSNC_OK;

    PIXBeginEvent(context->commandList, PIX_COLOR(255, 0, 0), "Optimize Latents");

    for (uint32_t currentLatentIndex = 0; currentLatentIndex < TSNC_TEXTURE_BUNDLE_MAX_LATENTS; ++currentLatentIndex)
    {
        const uint32_t cumulativeSize = context->latents[currentLatentIndex].dataElements;
        const uint32_t groups         = (cumulativeSize + 3) / 4;  // 4 scalars per thread
        // Make a roughly square 2D grid in currentX, currentY and keep z = 1 (or use a small z if groups large)
        uint32_t dispatchX = (uint32_t)(sqrt(groups));
        uint32_t dispatchY = (groups + dispatchX - 1) / dispatchX;
        dispatchX          = TSNC_MAX(1, dispatchX);  // divide by thread group size.
        dispatchY          = TSNC_MAX(1, dispatchY);

        returnCode = adam(context, context->latents[currentLatentIndex].data, context->latents[currentLatentIndex].dataElements, cumulativeSize, dispatchX, dispatchY, learningRate, index);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    PIXEndEvent(context->commandList);

    return TSNC_OK;
}

static void recordOptimizerBufferSnapshot(TsncCompressContext_Private* context, ID3D12Resource* source, uint32_t elementCount, uint32_t destinationElementOffset)
{
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource   = source;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    context->commandList->ResourceBarrier(1, &barrier);

    const size_t sourceSize        = (size_t)elementCount * sizeof(BufferGradient);
    const size_t destinationOffset = (size_t)destinationElementOffset * sizeof(BufferGradient);
    context->commandList->CopyBufferRegion(context->optimizerSnapshotReadbackBuffer, destinationOffset, source, 0, sourceSize);

    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    context->commandList->ResourceBarrier(1, &barrier);
}

static TsncReturnCode recordOptimizerSnapshot(TsncCompressContext_Private* context)
{
    TSNC_ASSERT(context);
    TSNC_RETURN_ON_ERROR(context->optimizerSnapshotEnabled && context->optimizerSnapshotReadbackBuffer, TSNC_ERROR_NOT_INITIALIZED);

    for (uint32_t currentLayerIndex = 0; currentLayerIndex < TSNC_TEXTURE_BUNDLE_MAX_LAYERS; ++currentLayerIndex)
    {
        recordOptimizerBufferSnapshot(context, context->mlpLayerBuffers[currentLayerIndex], context->mlpLayerElementCount[currentLayerIndex], context->mlpOptimizerOffsets[currentLayerIndex]);
    }
    for (uint32_t currentLatentIndex = 0; currentLatentIndex < TSNC_TEXTURE_BUNDLE_MAX_LATENTS; ++currentLatentIndex)
    {
        recordOptimizerBufferSnapshot(context, context->latents[currentLatentIndex].data, context->latents[currentLatentIndex].dataElements, context->latentOptimizerOffsets[currentLatentIndex]);
    }

    return TSNC_OK;
}

TsncReturnCode tsncCompressPrivateRecordIterations(TsncCompressContext_Private* context, uint32_t iterationCount, bool captureFinalIterationTelemetry)
{
    TSNC_ASSERT(context);

    const uint32_t optimizerDispatchCountPerIteration = TSNC_TEXTURE_BUNDLE_MAX_LAYERS + TSNC_TEXTURE_BUNDLE_MAX_LATENTS;
    TSNC_RETURN_ON_ERROR(iterationCount <= (MAX_CONSTANT_BUFFERS / optimizerDispatchCountPerIteration), TSNC_ERROR_OUT_OF_BOUNDS);
    const uint64_t descriptorCount = (uint64_t)iterationCount * optimizerDispatchCountPerIteration;
    TSNC_RETURN_ON_ERROR(descriptorCount <= (DESCRIPTOR_HEAP_SIZE - context->descriptorHeapPersistentCount), TSNC_ERROR_OUT_OF_BOUNDS);

    TsncReturnCode returnCode = TSNC_OK;

    PIXBeginEvent(context->commandList, PIX_COLOR(255, 0, 0), "Training loop");
    for (uint32_t currentChunkIteration = 0; currentChunkIteration < iterationCount; ++currentChunkIteration)
    {
        const uint32_t currentIterationIndex = context->completedIterationCount + currentChunkIteration;
        const bool     captureTelemetry      = context->optimizerSnapshotEnabled && captureFinalIterationTelemetry && currentChunkIteration == (iterationCount - 1);

        PIXBeginEvent(context->commandList, PIX_COLOR(255, 0, 0), "Training step");
        tsncDebugLog("Training step %d\n", currentIterationIndex);

        const float alphaK                    = 0.99995f;
        context->currentLearningRateForMlp    = alphaK * context->currentLearningRateForMlp + (1.0f - alphaK) * 0.001f;
        context->currentLearningRateForLatent = alphaK * context->currentLearningRateForLatent + (1.0f - alphaK) * 0.005f;

        returnCode = backward(context);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

        if (captureTelemetry)
        {
            returnCode = recordOptimizerSnapshot(context);
            TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        }

        returnCode = optimizeMultilayerPerceptron(context, context->currentLearningRateForMlp, currentIterationIndex);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

        returnCode = optimizeLatents(context, context->currentLearningRateForLatent, currentIterationIndex);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

        PIXEndEvent(context->commandList);
    }
    PIXEndEvent(context->commandList);

    return TSNC_OK;
}

static float readTextureSample(const TsncCompressTexture* texture, size_t sampleIndex, const float normalizedUint8[256])
{
    TSNC_ASSERT(texture);
    TSNC_ASSERT(texture->data);
    TSNC_ASSERT(normalizedUint8);

    if (texture->description.valueFormat == TSNC_VALUE_FORMAT_UINT8)
        return normalizedUint8[((const uint8_t*)texture->data)[sampleIndex]];

    TSNC_ASSERT(texture->description.valueFormat == TSNC_VALUE_FORMAT_FLOAT32);
    return ((const float*)texture->data)[sampleIndex];
}

static TsncReturnCode imageTransformAndMean(const TsncCompressTexture* texture, size_t channels, const float normalizedUint8[256], float* mean, float* transform)
{
    TSNC_ASSERT(texture);
    TSNC_ASSERT(mean);
    TSNC_ASSERT(transform);
    TSNC_ASSERT(channels > 0);

    const size_t width      = texture->description.width;
    const size_t height     = texture->description.height;
    const size_t pixelCount = width * height;
    TSNC_ASSERT(pixelCount > 0);

    memset(mean, 0, channels * sizeof(float));
    memset(transform, 0, channels * channels * sizeof(float));

    // Compute per-channel means.
    for (size_t currentRowIndex = 0; currentRowIndex < height; ++currentRowIndex)
    {
        for (size_t currentColumnIndex = 0; currentColumnIndex < width; ++currentColumnIndex)
        {
            size_t base = (currentRowIndex * width + currentColumnIndex) * channels;

            for (size_t currentChannelIndex = 0; currentChannelIndex < channels; ++currentChannelIndex)
            {
                mean[currentChannelIndex] += readTextureSample(texture, base + currentChannelIndex, normalizedUint8);
            }
        }
    }

    for (size_t currentChannelIndex = 0; currentChannelIndex < channels; ++currentChannelIndex)
    {
        mean[currentChannelIndex] /= (float)pixelCount;
    }

    // Compute per-channel standard deviations.
    for (size_t currentChannelIndex = 0; currentChannelIndex < channels; ++currentChannelIndex)
    {
        float varianceSum = 0.0f;

        for (size_t currentRowIndex = 0; currentRowIndex < height; ++currentRowIndex)
        {
            for (size_t currentColumnIndex = 0; currentColumnIndex < width; ++currentColumnIndex)
            {
                size_t base     = (currentRowIndex * width + currentColumnIndex) * channels;
                float  centered = readTextureSample(texture, base + currentChannelIndex, normalizedUint8) - mean[currentChannelIndex];

                varianceSum += centered * centered;
            }
        }

        float stdDev                                                    = sqrtf(varianceSum / (float)(pixelCount - 1));
        transform[currentChannelIndex * channels + currentChannelIndex] = 1.0f / (stdDev + IMAGE_TRANSFORM_EPSILON);
    }

    return TSNC_OK;
}

// Compute the CPU-side transform used to normalize inputs and export the final MLP.
static TsncReturnCode createColorTransform(const TsncCompressTextureCollection* inputTextures,
                                           const CompressInputLayout*           inputLayout,
                                           const float                          normalizedUint8[256],
                                           float*                               outTransform,
                                           float*                               outInverseTransform,
                                           float*                               outMean)
{
    TsncReturnCode returnCode = TSNC_OK;

    const uint32_t outputChannelCount  = getMlpOutputChannelCount(inputLayout->packedTextureCount);
    const size_t   actualMatrixRowSize = outputChannelCount;
    const uint32_t actualMatrixSize    = actualMatrixRowSize * actualMatrixRowSize;
    memset(outTransform, 0, actualMatrixSize * sizeof(float));
    memset(outInverseTransform, 0, actualMatrixSize * sizeof(float));
    memset(outMean, 0, COMPRESS_MAX_PACKED_OUTPUT_CHANNELS * sizeof(float));

    uint32_t outputChannelOffset = 0;
    for (uint32_t currentInputIndex = 0; currentInputIndex < inputTextures->textureCount; ++currentInputIndex)
    {
        const TsncCompressTexture* currentInputTexture = &inputTextures->textures[currentInputIndex];
        const uint32_t             channelCount        = currentInputTexture->description.channelCount;

        float channelTransform[TSNC_COMPRESSION_MAX_CHANNELS_PER_INPUT_IMAGE * TSNC_COMPRESSION_MAX_CHANNELS_PER_INPUT_IMAGE];
        float channelMean[TSNC_COMPRESSION_MAX_CHANNELS_PER_INPUT_IMAGE];
        returnCode = imageTransformAndMean(currentInputTexture, channelCount, normalizedUint8, channelMean, channelTransform);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

        for (uint32_t currentChannelIndex = 0; currentChannelIndex < channelCount; ++currentChannelIndex)
        {
            const uint32_t outputChannelIndex                                           = outputChannelOffset + currentChannelIndex;
            outTransform[outputChannelIndex * actualMatrixRowSize + outputChannelIndex] = channelTransform[currentChannelIndex * channelCount + currentChannelIndex];
            outMean[outputChannelIndex]                                                 = channelMean[currentChannelIndex];
        }

        outputChannelOffset += channelCount;
    }

    for (uint32_t outputChannelIndex = inputLayout->totalChannelCount; outputChannelIndex < outputChannelCount; ++outputChannelIndex)
        outTransform[outputChannelIndex * actualMatrixRowSize + outputChannelIndex] = 1.0f;

    tsnxMatrixDiagonalPseudoInverse(outTransform, actualMatrixSize, outInverseTransform);
    return TSNC_OK;
}

static uint32_t quantizeUnsignedUint(float value, uint32_t bits)
{
    const uint32_t maxValue = (1u << bits) - 1u;

    value = TSNC_CLAMP(value, 0.0f, 1.0f);
    return (uint32_t)lrintf(value * (float)maxValue);
}

static uint16_t rgbToUInt16(const float* rgb)
{
    const uint16_t r = (uint16_t)quantizeUnsignedUint(rgb[0], 5);
    const uint16_t g = (uint16_t)quantizeUnsignedUint(rgb[1], 6);
    const uint16_t b = (uint16_t)quantizeUnsignedUint(rgb[2], 5);
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static float sigmoid(float x)
{
    return 1.0f / (1.0f + exp(-x));
}

// Convert a BC1 block.
static TsncBc1Block convertBc1(const BufferGradient** indices, const BufferGradient* end0Block, const BufferGradient* end1Block)
{
    TsncBc1Block block;
    const float  end0Color[3] = {sigmoid(end0Block[0].x), sigmoid(end0Block[1].x), sigmoid(end0Block[2].x)};
    const float  end1Color[3] = {sigmoid(end1Block[0].x), sigmoid(end1Block[1].x), sigmoid(end1Block[2].x)};
    block.color0              = rgbToUInt16(end0Color);
    block.color1              = rgbToUInt16(end1Color);
    block.indices             = 0u;

    const bool invert = (block.color0 < block.color1);

    if (invert)
    {
        const uint16_t temporaryColor = block.color0;
        block.color0                  = block.color1;
        block.color1                  = temporaryColor;
    }

    for (uint32_t currentPixelIndex = 0; currentPixelIndex < TSNC_BC1_BLOCK_PIXELS; ++currentPixelIndex)
    {
        const float           currentRawIndexValue = sigmoid(indices[currentPixelIndex]->x);
        const float           currentIndexValue    = invert ? (1.0f - currentRawIndexValue) : currentRawIndexValue;
        const uint32_t        quantizedIndex       = quantizeUnsignedUint(currentIndexValue, 2);
        static const uint32_t lookupTable[4]       = {0, 2, 3, 1};
        block.indices |= (lookupTable[quantizedIndex] & 3u) << (currentPixelIndex * 2u);
    }

    if (block.color0 == block.color1)
    {
        block.color1  = 0;
        block.indices = 0;
    }

    return block;
}

typedef struct BlockPointers
{
    const BufferGradient* indices[TSNC_BC1_BLOCK_PIXELS];
    const BufferGradient* e0;
    const BufferGradient* e1;
} BlockPointers;

// Calculate the addresses of the values we need to read to encode a BC block
static void getBlockPointers(const BufferGradient* buffer, uint32_t width, uint32_t height, uint32_t mipIndex, uint32_t blockIndex, BlockPointers* outPointers)
{
    // Compute the offset to the mip level we are reading.
    uint32_t totalOffset = 0;
    for (uint32_t currentMipIndex = 0; currentMipIndex < mipIndex; ++currentMipIndex)
    {
        const uint32_t mipWidth          = tsncTextureGetMipDimension(width, currentMipIndex);
        const uint32_t mipHeight         = tsncTextureGetMipDimension(height, currentMipIndex);
        const uint32_t mipWidthInBlocks  = TSNC_ALIGN_UP(mipWidth, TSNC_BC1_BLOCK_WIDTH) / TSNC_BC1_BLOCK_WIDTH;
        const uint32_t mipHeightInBlocks = TSNC_ALIGN_UP(mipHeight, TSNC_BC1_BLOCK_HEIGHT) / TSNC_BC1_BLOCK_HEIGHT;
        const uint32_t mipSize           = mipWidthInBlocks * mipHeightInBlocks * sizeof(MlpBcBlock);
        totalOffset += mipSize;
    }

    // Offset the buffer by the offset to the mip level.
    buffer = (const BufferGradient*)TSNC_VOID_PTR_INC(buffer, totalOffset);

    // Calculate width & height of the requested mip level.
    width  = tsncTextureGetMipDimension(width, mipIndex);
    height = tsncTextureGetMipDimension(height, mipIndex);

    const uint32_t endPointSize     = 3;
    const uint32_t endPointPairSize = endPointSize * 2;
    const uint32_t widthInBlocks    = (width + (TSNC_BC1_BLOCK_WIDTH - 1)) / TSNC_BC1_BLOCK_WIDTH;
    const uint32_t heightInBlocks   = (height + (TSNC_BC1_BLOCK_HEIGHT - 1)) / TSNC_BC1_BLOCK_HEIGHT;
    TSNC_ASSERT(blockIndex < (widthInBlocks * heightInBlocks));

    const BufferGradient* endpointsBase = buffer + (width * height);
    const uint32_t        blockX        = blockIndex % widthInBlocks;
    const uint32_t        blockY        = blockIndex / widthInBlocks;
    const uint32_t        pixelX        = blockX * TSNC_BC1_BLOCK_WIDTH;
    const uint32_t        pixelY        = blockY * TSNC_BC1_BLOCK_HEIGHT;

    for (uint32_t currentY = 0; currentY < TSNC_BC1_BLOCK_HEIGHT; ++currentY)
    {
        const uint32_t rowOffset = (pixelY + currentY) * width + pixelX;

        for (uint32_t currentX = 0; currentX < TSNC_BC1_BLOCK_WIDTH; ++currentX)
        {
            const uint32_t pointerIndex        = currentY * TSNC_BC1_BLOCK_WIDTH + currentX;
            outPointers->indices[pointerIndex] = &buffer[rowOffset + currentX];
        }
    }

    const uint32_t        endpointBlockIndex = blockY * widthInBlocks + blockX;
    const BufferGradient* blockEndpoints     = endpointsBase + endpointBlockIndex * endPointPairSize;
    outPointers->e0                          = blockEndpoints;
    outPointers->e1                          = blockEndpoints + endPointSize;
}

// Generate a set of output textures from the input & the compression parameters.
static TsncReturnCode configureOutputTextures(const TsncCompressParameters* parameters, const TsncCompressTextureCollection* inputTextures, TsncCompressTextureCollection_Private* outputTextures)
{
    for (uint32_t currentOutputIndex = 0; currentOutputIndex < TSNC_TEXTURE_BUNDLE_MAX_LATENTS; ++currentOutputIndex)
    {
        const uint32_t downscaleFactor = parameters->downscaleFactors[currentOutputIndex];
        TSNC_RETURN_ON_ERROR(downscaleFactor > 0 && TSNC_IS_POW2(downscaleFactor), TSNC_ERROR_INVALID_ARGUMENT);

        const uint32_t currentTextureWidth  = TSNC_MAX(1U, inputTextures->textures[0].description.width / downscaleFactor);
        const uint32_t currentTextureHeight = TSNC_MAX(1U, inputTextures->textures[0].description.height / downscaleFactor);

        outputTextures->textures[currentOutputIndex].description.dimensions = TSNC_COMPRESS_TEXTURE_DIMENSIONS_2D;
        outputTextures->textures[currentOutputIndex].description.width      = currentTextureWidth;
        outputTextures->textures[currentOutputIndex].description.height     = currentTextureHeight;

        // Calculate mip levels according to the downscale factors.
        const uint32_t mipLevelAdjust          = (uint32_t)log2(downscaleFactor);
        uint32_t       currentTextureMipLevels = inputTextures->textures[0].description.mipLevels;
        if (inputTextures->textures[0].description.mipLevels > mipLevelAdjust)
            currentTextureMipLevels = currentTextureMipLevels - mipLevelAdjust;

        outputTextures->textures[currentOutputIndex].description.mipLevels = currentTextureMipLevels;
        outputTextures->textures[currentOutputIndex].description.format    = TSNC_TEXTURE_FORMAT_BC1;
    }
    outputTextures->textureCount = TSNC_TEXTURE_BUNDLE_MAX_LATENTS;

    return TSNC_OK;
}

// Get the texture bundle data size.
TsncReturnCode tsncCompressPrivateGetCompressedBundleDataSize(const TsncCompressParameters* parameters, const TsncCompressTextureCollection* inputTextures, size_t* outSize)
{
    TSNC_RETURN_ON_ERROR(parameters, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(inputTextures, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outSize, TSNC_ERROR_NULL_POINTER);
    CompressInputLayout inputLayout;
    TsncReturnCode      returnCode = getCompressInputLayout(inputTextures, false, &inputLayout);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    const size_t mlpOutputChannelCount = getMlpOutputChannelCount(inputLayout.packedTextureCount);
    const size_t mlpOutput[]           = {parameters->depth, parameters->depth, mlpOutputChannelCount};
    const size_t mlpInput[]            = {INPUT_CHANNEL_COUNT, parameters->depth, parameters->depth};
    const size_t mlpWeightCount[]      = {mlpOutput[0] * mlpInput[0], mlpOutput[1] * mlpInput[1], mlpOutput[2] * mlpInput[2]};
    const size_t mlpBiasCount[]        = {mlpOutput[0], mlpOutput[1], mlpOutput[2]};
    const size_t mlpLayerSizes[]       = {mlpWeightCount[0] + mlpBiasCount[0], mlpWeightCount[1] + mlpBiasCount[1], mlpWeightCount[2] + mlpBiasCount[2]};

    size_t totalMemoryRequired = 0;
    for (uint32_t currentNetworkLayerIndex = 0; currentNetworkLayerIndex < TSNC_TEXTURE_BUNDLE_MAX_LAYERS; ++currentNetworkLayerIndex)
    {
        const size_t currentMlpElementCount = mlpLayerSizes[currentNetworkLayerIndex];
        totalMemoryRequired += TSNC_ALIGN_UP(currentMlpElementCount * sizeof(float), sizeof(uint64_t));
    }

    TsncCompressTextureCollection_Private outputTextures;
    returnCode = configureOutputTextures(parameters, inputTextures, &outputTextures);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    for (uint32_t currentLatentIndex = 0; currentLatentIndex < TSNC_TEXTURE_BUNDLE_MAX_LATENTS; ++currentLatentIndex)
    {
        const uint32_t totalBlockCount = tsncGetBlockCount(outputTextures.textures[currentLatentIndex].description.width,
                                                           outputTextures.textures[currentLatentIndex].description.height,
                                                           outputTextures.textures[currentLatentIndex].description.mipLevels);
        totalMemoryRequired += TSNC_ALIGN_UP(totalBlockCount * sizeof(TsncBc1Block), sizeof(uint64_t));
    }

    *outSize = totalMemoryRequired;

    return TSNC_OK;
}

void convertToFloat16(void* buffer, uint32_t bufferSize)
{
    TSNC_ASSERT(buffer);
    TSNC_ASSERT(bufferSize % sizeof(float) == 0);

    uint32_t     count       = bufferSize / sizeof(float);
    const float* source      = (float*)buffer;
    TsncFloat16* destination = (TsncFloat16*)buffer;

    for (uint32_t i = 0U; i < count; ++i)
    {
        destination[i] = tsncFloat32ToFloat16(source[i]);
    }
}

// Create a texture bundle from the current GPU data.
TsncReturnCode tsncCompressPrivateCreateTextureBundle(TsncCompressContext_Private* context, TsncTextureBundle* outTextureBundle, void* dataBuffer, size_t dataBufferSize)
{
    TSNC_ASSERT(context);
    TSNC_ASSERT(outTextureBundle);
    TSNC_RETURN_ON_ERROR(dataBuffer, TSNC_ERROR_OUT_OF_MEMORY);

    TsncReturnCode returnCode = TSNC_OK;

    const TsncCompressTextureCollection_Private* outputTextures = &context->outputTextures;

    // Work out the sizes of the weights & biases for each MLP layer.
    const size_t mlpOutputChannelCount = getMlpOutputChannelCount(context->packedInputCount);
    const size_t mlpOutput[]           = {context->parameters.depth, context->parameters.depth, mlpOutputChannelCount};
    const size_t mlpInput[]            = {INPUT_CHANNEL_COUNT, context->parameters.depth, context->parameters.depth};
    const size_t mlpWeightCount[]      = {mlpOutput[0] * mlpInput[0], mlpOutput[1] * mlpInput[1], mlpOutput[2] * mlpInput[2]};
    const size_t mlpBiasCount[]        = {mlpOutput[0], mlpOutput[1], mlpOutput[2]};
    const size_t mlpLayerSizes[]       = {mlpWeightCount[0] + mlpBiasCount[0], mlpWeightCount[1] + mlpBiasCount[1], mlpWeightCount[2] + mlpBiasCount[2]};

    // Copy the data back to the host and process.
    returnCode = resetCommandRecording(context, context->descriptorHeapPersistentCount);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    ID3D12Resource* readbackMlpResources[TSNC_TEXTURE_BUNDLE_MAX_LAYERS] = {NULL};
    for (uint32_t currentMlpLayerIndex = 0; currentMlpLayerIndex < TSNC_TEXTURE_BUNDLE_MAX_LAYERS; ++currentMlpLayerIndex)
    {
        // Transition the UAV to copy source.
        D3D12_RESOURCE_BARRIER barrier;
        barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        barrier.Transition.pResource   = context->mlpLayerBuffers[currentMlpLayerIndex];
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        barrier.Transition.Subresource = 0;

        const size_t mlpLayerElementCount       = mlpLayerSizes[currentMlpLayerIndex];
        const size_t mlpLayerElementSizeInBytes = sizeof(BufferGradient);
        const size_t mlpLayerSizeInBytes        = mlpLayerElementCount * mlpLayerElementSizeInBytes;

        returnCode = createGpuReadbackBuffer(context, mlpLayerSizeInBytes, false, &readbackMlpResources[currentMlpLayerIndex]);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

        context->commandList->ResourceBarrier(1, &barrier);
        context->commandList->CopyBufferRegion(readbackMlpResources[currentMlpLayerIndex], 0, context->mlpLayerBuffers[currentMlpLayerIndex], 0, mlpLayerSizeInBytes);

        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        context->commandList->ResourceBarrier(1, &barrier);
    }

    ID3D12Resource* readbackLatentResources[TSNC_TEXTURE_BUNDLE_MAX_LATENTS] = {NULL};
    for (uint32_t currentLatentIndex = 0; currentLatentIndex < TSNC_TEXTURE_BUNDLE_MAX_LATENTS; ++currentLatentIndex)
    {
        // Transition the UAV to copy source.
        D3D12_RESOURCE_BARRIER barrier;
        barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        barrier.Transition.pResource   = context->latents[currentLatentIndex].data;
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        barrier.Transition.Subresource = 0;

        const size_t latentElementCount       = context->latents[currentLatentIndex].dataElements;
        const size_t latentElementSizeInBytes = sizeof(BufferGradient);
        const size_t latentSizeInBytes        = latentElementCount * latentElementSizeInBytes;

        returnCode = createGpuReadbackBuffer(context, latentSizeInBytes, false, &readbackLatentResources[currentLatentIndex]);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

        context->commandList->ResourceBarrier(1, &barrier);
        context->commandList->CopyBufferRegion(readbackLatentResources[currentLatentIndex], 0, context->latents[currentLatentIndex].data, 0, latentSizeInBytes);

        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        context->commandList->ResourceBarrier(1, &barrier);
    }

    returnCode = tsncCompressPrivateSubmit(context, true);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    size_t currentTextureBundleBufferOffset = 0;

    // Construct a texture bundle for the encoded data.
    returnCode = tsncTextureBundleSetHash(outTextureBundle, context->inputHash);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncTextureBundleSetActivationFunction(outTextureBundle, context->parameters.activationFunction);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncTextureBundleSetNetworkFormat(outTextureBundle, TSNC_VALUE_FORMAT_FLOAT16);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncTextureBundleSetLatentCount(outTextureBundle, TSNC_TEXTURE_BUNDLE_MAX_LATENTS);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncTextureBundleSetNetworkLayerCount(outTextureBundle, TSNC_TEXTURE_BUNDLE_MAX_LAYERS);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    // Create network layers.
    for (uint32_t currentNetworkLayerIndex = 0; currentNetworkLayerIndex < TSNC_TEXTURE_BUNDLE_MAX_LAYERS; ++currentNetworkLayerIndex)
    {
        ID3D12Resource* currentMlpReadback     = readbackMlpResources[currentNetworkLayerIndex];
        const uint32_t  currentMlpElementCount = mlpLayerSizes[currentNetworkLayerIndex];

        uint32_t       currentLayerOutput      = mlpOutput[currentNetworkLayerIndex];
        uint32_t       currentLayerInput       = mlpInput[currentNetworkLayerIndex];
        uint32_t       currentLayerWeightCount = mlpWeightCount[currentNetworkLayerIndex];
        uint32_t       currentLayerBiasCount   = mlpBiasCount[currentNetworkLayerIndex];
        const uint32_t currentLayerSize        = currentLayerWeightCount + currentLayerBiasCount;

        // Allocate buffer for the latent data.
        float* layerBuffer = (float*)TSNC_VOID_PTR_INC(dataBuffer, currentTextureBundleBufferOffset);
        currentTextureBundleBufferOffset += currentLayerSize * sizeof(float);
        TSNC_RETURN_ON_ERROR(currentTextureBundleBufferOffset <= dataBufferSize, TSNC_ERROR_OUT_OF_MEMORY);

        float* weightBuffer = layerBuffer;
        float* biasBuffer   = layerBuffer + mlpWeightCount[currentNetworkLayerIndex];

        BufferGradient* gradientBuffer = NULL;
        currentMlpReadback->Map(0, NULL, (void**)&gradientBuffer);

        for (uint32_t currentLayerValueIndex = 0; currentLayerValueIndex < currentMlpElementCount; ++currentLayerValueIndex)
        {
            layerBuffer[currentLayerValueIndex] = gradientBuffer[currentLayerValueIndex].x;
        }

        currentMlpReadback->Unmap(0, NULL);

        // Only the last layer, we need to apply the transformation back onto the MLP weights.
        if (currentNetworkLayerIndex == (TSNC_TEXTURE_BUNDLE_MAX_LAYERS - 1))
        {
            const uint32_t Dh       = mlpInput[2];
            const uint32_t Do       = mlpOutput[2];
            const uint32_t paddedDo = currentLayerOutput;

            TSNC_ASSERT(mlpWeightCount[2] * sizeof(float) <= sizeof(context->scratchBuffer));
            float* transformedWeights = (float*)context->scratchBuffer;

            tsncMatrixMultiply(weightBuffer, context->inverseColorTransform, Dh, Do, Do, transformedWeights);
            memcpy(weightBuffer, transformedWeights, sizeof(float) * mlpWeightCount[2]);

            float* transformedBias = (float*)context->scratchBuffer;
            TSNC_ASSERT(mlpBiasCount[2] * sizeof(float) <= sizeof(context->scratchBuffer));

            tsncMatrixMultiply(biasBuffer, context->inverseColorTransform, 1, Do, Do, transformedBias);
            for (size_t currentBiasIndex = 0; currentBiasIndex < Do; ++currentBiasIndex)
            {
                transformedBias[currentBiasIndex] += context->colorMean[currentBiasIndex];
            }

            memcpy(biasBuffer, transformedBias, sizeof(float) * mlpBiasCount[2]);

            for (uint32_t outputChannelIndex = context->inputChannelCount; outputChannelIndex < Do; ++outputChannelIndex)
            {
                for (uint32_t inputChannelIndex = 0; inputChannelIndex < Dh; ++inputChannelIndex)
                    weightBuffer[inputChannelIndex * Do + outputChannelIndex] = 0.0f;
                biasBuffer[outputChannelIndex] = 0.0f;
            }
        }

        // Do a pass on the weights and biases to convert them all to float16.
        convertToFloat16(weightBuffer, currentLayerWeightCount * sizeof(float));
        convertToFloat16(biasBuffer, currentLayerBiasCount * sizeof(float));

        // Populate the network layer with the configuration and data.
        TsncNetworkLayer* currentNetworkLayer;
        returnCode = tsncTextureBundleGetNetworkLayerAtIndex(outTextureBundle, currentNetworkLayerIndex, &currentNetworkLayer);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncNetworkLayerSetOutputCount(currentNetworkLayer, mlpOutput[currentNetworkLayerIndex]);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncNetworkLayerSetInputCount(currentNetworkLayer, mlpInput[currentNetworkLayerIndex]);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncNetworkLayerSetFormat(currentNetworkLayer, TSNC_VALUE_FORMAT_FLOAT16);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncNetworkLayerSetWeights(currentNetworkLayer, weightBuffer, currentLayerWeightCount);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncNetworkLayerSetBiases(currentNetworkLayer, biasBuffer, currentLayerBiasCount);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

        // Free the resource after we've read it.
        currentMlpReadback->Release();
    }

    // Now create the latent surfaces.
    for (uint32_t currentLatentIndex = 0; currentLatentIndex < TSNC_TEXTURE_BUNDLE_MAX_LATENTS; ++currentLatentIndex)
    {
        ID3D12Resource* currentLatentReadback = readbackLatentResources[currentLatentIndex];

        const uint32_t totalBlockCount = tsncGetBlockCount(outputTextures->textures[currentLatentIndex].description.width,
                                                           outputTextures->textures[currentLatentIndex].description.height,
                                                           outputTextures->textures[currentLatentIndex].description.mipLevels);

        TsncBc1Block* latentBuffer = (TsncBc1Block*)TSNC_VOID_PTR_INC(dataBuffer, currentTextureBundleBufferOffset);
        currentTextureBundleBufferOffset += totalBlockCount * sizeof(TsncBc1Block);
        TSNC_RETURN_ON_ERROR(currentTextureBundleBufferOffset <= dataBufferSize, TSNC_ERROR_OUT_OF_MEMORY);

        // Figure out where the gradient structures are for index & end point data.
        BufferGradient* latentSurfaceBuffer = NULL;
        currentLatentReadback->Map(0, NULL, (void**)&latentSurfaceBuffer);

        uint32_t writeBlockIndex = 0;

        // Construct BC1 data.
        for (uint32_t currentMipIndex = 0; currentMipIndex < outputTextures->textures[currentLatentIndex].description.mipLevels; ++currentMipIndex)
        {
            const uint32_t currentBlockWidth = TSNC_MAX(1, TSNC_ALIGN_UP(outputTextures->textures[currentLatentIndex].description.width >> currentMipIndex, TSNC_BC1_BLOCK_WIDTH) / TSNC_BC1_BLOCK_WIDTH);
            const uint32_t currentBlockHeight = TSNC_MAX(1, TSNC_ALIGN_UP(outputTextures->textures[currentLatentIndex].description.height >> currentMipIndex, TSNC_BC1_BLOCK_HEIGHT) / TSNC_BC1_BLOCK_HEIGHT);

            // Block count for the current mip level.
            const uint32_t blockCount = currentBlockWidth * currentBlockHeight;

            for (uint32_t currentBlockIndex = 0; currentBlockIndex < blockCount; ++currentBlockIndex)
            {
                // Get pointers to the block data within this mip level.
                BlockPointers pointers;
                getBlockPointers(latentSurfaceBuffer,
                                 outputTextures->textures[currentLatentIndex].description.width,
                                 outputTextures->textures[currentLatentIndex].description.height,
                                 currentMipIndex,
                                 currentBlockIndex,
                                 &pointers);

                TSNC_RETURN_ON_ERROR(writeBlockIndex < totalBlockCount, TSNC_ERROR_OUT_OF_BOUNDS);

                // Store the encoded data to the buffer.
                latentBuffer[writeBlockIndex] = convertBc1(pointers.indices, pointers.e0, pointers.e1);
                writeBlockIndex++;
            }
        }

        TSNC_RETURN_ON_ERROR(writeBlockIndex == totalBlockCount, TSNC_ERROR_OUT_OF_BOUNDS);

        currentLatentReadback->Unmap(0, NULL);

        // Calculate offsets into the mip data.
        uint32_t mipOffsets[TSNC_TEXTURE_MAX_MIP_LEVELS] = {0};
        for (uint32_t currentMipIndex = 1; currentMipIndex < outputTextures->textures[currentLatentIndex].description.mipLevels; ++currentMipIndex)
        {
            const uint32_t previousBlockWidth = TSNC_MAX(1, TSNC_ALIGN_UP(outputTextures->textures[currentLatentIndex].description.width >> (currentMipIndex - 1), TSNC_BC1_BLOCK_WIDTH) / TSNC_BC1_BLOCK_WIDTH);
            const uint32_t previousBlockHeight = TSNC_MAX(1, TSNC_ALIGN_UP(outputTextures->textures[currentLatentIndex].description.height >> (currentMipIndex - 1), TSNC_BC1_BLOCK_HEIGHT) / TSNC_BC1_BLOCK_HEIGHT);
            const uint32_t previousBlockCount = previousBlockWidth * previousBlockHeight;

            mipOffsets[currentMipIndex] = mipOffsets[currentMipIndex - 1] + (previousBlockCount * sizeof(TsncBc1Block));
        }

        TsncLatentSurface* currentLatentSurface = NULL;
        returnCode                              = tsncTextureBundleGetLatentSurfaceAtIndex(outTextureBundle, currentLatentIndex, &currentLatentSurface);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncLatentSurfaceSetWidth(currentLatentSurface, outputTextures->textures[currentLatentIndex].description.width);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncLatentSurfaceSetHeight(currentLatentSurface, outputTextures->textures[currentLatentIndex].description.height);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncLatentSurfaceSetMipOffsets(currentLatentSurface, outputTextures->textures[currentLatentIndex].description.mipLevels, mipOffsets);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncLatentSurfaceSetFormat(currentLatentSurface, TSNC_TEXTURE_FORMAT_BC1);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncLatentSurfaceSetData(currentLatentSurface, latentBuffer, totalBlockCount * sizeof(TsncBc1Block));
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

        // free the readback buffer now we're done with it
        currentLatentReadback->Release();
    }

    return TSNC_OK;
}

TsncReturnCode tsncCompressPrivateMapOptimizerSnapshot(TsncCompressContext_Private* context, const BufferGradient** outValues)
{
    TSNC_RETURN_ON_ERROR(context, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outValues, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(context->optimizerSnapshotEnabled && context->optimizerSnapshotReadbackBuffer, TSNC_ERROR_NOT_INITIALIZED);

    D3D12_RANGE readRange = {0, (size_t)context->optimizerElementCount * sizeof(BufferGradient)};
    HRESULT     result    = context->optimizerSnapshotReadbackBuffer->Map(0, &readRange, (void**)outValues);
    TSNC_RETURN_ON_ERROR(result == S_OK, TSNC_ERROR_DX12_ERROR);
    return TSNC_OK;
}

void tsncCompressPrivateUnmapOptimizerSnapshot(TsncCompressContext_Private* context)
{
    TSNC_ASSERT(context);
    TSNC_ASSERT(context->optimizerSnapshotReadbackBuffer);
    D3D12_RANGE writeRange = {0, 0};
    context->optimizerSnapshotReadbackBuffer->Unmap(0, &writeRange);
}

TsncReturnCode tsncCompressPrivatePrepare(TsncCompressContext* context, const TsncCompressParameters* parameters, const TsncCompressTextureCollection* inputTexturesParam, bool enableTelemetry)
{
    TSNC_STATIC_ASSERT(sizeof(TsncCompressContext) >= sizeof(TsncCompressContext_Private));

    TSNC_RETURN_ON_ERROR(context, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(parameters, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(inputTexturesParam, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(parameters->depth == 16 || parameters->depth == 32 || parameters->depth == 64, TSNC_ERROR_INVALID_ARGUMENT);
    TSNC_RETURN_ON_ERROR(parameters->learningRateForLatent > 0.0f, TSNC_ERROR_INVALID_ARGUMENT);
    TSNC_RETURN_ON_ERROR(parameters->learningRateForMlp > 0.0f, TSNC_ERROR_INVALID_ARGUMENT);
    TSNC_RETURN_ON_ERROR(parameters->activationFunction == TSNC_ACTIVATION_FUNCTION_RELU || parameters->activationFunction == TSNC_ACTIVATION_FUNCTION_SILU ||
                             parameters->activationFunction == TSNC_ACTIVATION_FUNCTION_GELU,
                         TSNC_ERROR_INVALID_ARGUMENT);

    CompressInputLayout inputLayout;
    TsncReturnCode      returnCode = getCompressInputLayout(inputTexturesParam, true, &inputLayout);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    TsncCompressTextureCollection packedInputTextures;
    configurePackedInputTextures(inputTexturesParam, &inputLayout, &packedInputTextures);

    float normalizedUint8[256];
    for (uint32_t value = 0; value < TSNC_ARRAY_ELEMENT_COUNT(normalizedUint8); ++value)
        normalizedUint8[value] = (float)value / 255.0f;

    HRESULT                      d3dReturnCode  = S_OK;
    TsncCompressContext_Private* contextPrivate = (TsncCompressContext_Private*)context;

    TSNC_RETURN_ON_ERROR(!contextPrivate->compressionResourcesCreated && !contextPrivate->gpuKicked, TSNC_ERROR_CONTEXT_IN_USE);

    returnCode = resetCommandRecording(contextPrivate, 0);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    contextPrivate->compressionResourcesCreated   = true;
    contextPrivate->compressionFailed             = false;
    contextPrivate->optimizerSnapshotEnabled      = enableTelemetry;
    contextPrivate->completedIterationCount       = 0;
    contextPrivate->descriptorHeapPersistentCount = 0;
    contextPrivate->currentLearningRateForMlp     = parameters->learningRateForMlp;
    contextPrivate->currentLearningRateForLatent  = parameters->learningRateForLatent;
    contextPrivate->randomState                   = UINT64_C(0x123456789ABCDEF0);

    contextPrivate->packedInputCount  = inputLayout.packedTextureCount;
    contextPrivate->inputChannelCount = inputLayout.totalChannelCount;

    // Take a copy of the parameters.
    memcpy(&contextPrivate->parameters, parameters, sizeof(TsncCompressParameters));

    // Calculate a deterministic hash for the texture bundle.
    uint64_t hashValue = calculateHash64(&contextPrivate->parameters, sizeof(contextPrivate->parameters));
    hashValue          = combineHash64(hashValue, calculateHash64(&inputTexturesParam->textureCount, sizeof(inputTexturesParam->textureCount)));
    for (uint32_t currentInputIndex = 0; currentInputIndex < inputTexturesParam->textureCount; ++currentInputIndex)
    {
        const TsncCompressTexture* texture = &inputTexturesParam->textures[currentInputIndex];
        hashValue                          = combineHash64(hashValue, calculateHash64(&texture->description, sizeof(texture->description)));
        hashValue                          = combineHash64(hashValue, calculateHash64(texture->data, texture->dataSize));
    }
    contextPrivate->inputHash = hashValue;

    // Compile only the PSO permutations this call actually needs, reusing any already compiled on this context.
    uint32_t backwardOutputIndex = 0;
    uint32_t backwardShaderIndex = 0;
    returnCode                   = computeBackwardShaderIndices(contextPrivate, &backwardOutputIndex, &backwardShaderIndex);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = ensureBackwardPipelineState(contextPrivate, backwardShaderIndex, backwardOutputIndex);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = ensureAdamPipelineState(contextPrivate);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = ensureInitLatentPipelineState(contextPrivate);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    returnCode = configureOutputTextures(&contextPrivate->parameters, inputTexturesParam, &contextPrivate->outputTextures);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    PIXBeginEvent(contextPrivate->commandList, PIX_COLOR(255, 0, 0), "Create resources 1");

    for (uint32_t currentInputIndex = 0; currentInputIndex < packedInputTextures.textureCount; ++currentInputIndex)
    {
        TsncCompressTextureDescription textureDescription;
        textureDescription.width     = packedInputTextures.textures[currentInputIndex].description.width;
        textureDescription.height    = packedInputTextures.textures[currentInputIndex].description.height;
        textureDescription.mipLevels = packedInputTextures.textures[currentInputIndex].description.mipLevels;

        returnCode = createGpuTexture(contextPrivate, &textureDescription, &contextPrivate->inputUploadResource[currentInputIndex], &contextPrivate->inputResource[currentInputIndex]);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    returnCode = createHashBuffer(contextPrivate);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    tsncDebugLog("Preprocessing input...");

    // Enough storage for maximum number of input textures.
    returnCode = createColorTransform(inputTexturesParam, &inputLayout, normalizedUint8, contextPrivate->colorTransform, contextPrivate->inverseColorTransform, contextPrivate->colorMean);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    // Pack the source channels directly into the RGB training textures while populating their upload resources.
    const uint32_t outputChannelCount = getMlpOutputChannelCount(inputLayout.packedTextureCount);
    for (uint32_t currentInputIndex = 0; currentInputIndex < packedInputTextures.textureCount; ++currentInputIndex)
    {
        const TsncCompressTexture* currentTexture = &packedInputTextures.textures[currentInputIndex];

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT subresourceFootprints[TSNC_TEXTURE_MAX_MIP_LEVELS];
        uint64_t                           totalBytes = 0;
        D3D12_RESOURCE_DESC                textureResourceDescription;
        textureResourceDescription.Dimension          = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        textureResourceDescription.Width              = currentTexture->description.width;
        textureResourceDescription.Height             = currentTexture->description.height;
        textureResourceDescription.MipLevels          = currentTexture->description.mipLevels;
        textureResourceDescription.Alignment          = 0;
        textureResourceDescription.DepthOrArraySize   = 1;
        textureResourceDescription.Format             = DXGI_FORMAT_R32G32B32A32_FLOAT;
        textureResourceDescription.Layout             = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        textureResourceDescription.Flags              = D3D12_RESOURCE_FLAG_NONE;
        textureResourceDescription.SampleDesc.Count   = 1;
        textureResourceDescription.SampleDesc.Quality = 0;

        contextPrivate->device->GetCopyableFootprints(&textureResourceDescription, 0, currentTexture->description.mipLevels, 0, subresourceFootprints, NULL, NULL, &totalBytes);

        uint8_t* textureData = NULL;
        d3dReturnCode        = contextPrivate->inputUploadResource[currentInputIndex]->Map(0, NULL, (void**)&textureData);
        TSNC_RETURN_ON_ERROR(d3dReturnCode == S_OK, TSNC_ERROR_DX12_ERROR);

        // Populate the data for each mip-level and copy it up to the GPU.
        uint32_t currentPixelIndex = 0;

        for (uint32_t currentMipIndex = 0; currentMipIndex < currentTexture->description.mipLevels; ++currentMipIndex)
        {
            const D3D12_PLACED_SUBRESOURCE_FOOTPRINT* currentMipFootprint = &subresourceFootprints[currentMipIndex];
            uint8_t*                                  dstSubresource      = textureData + currentMipFootprint->Offset;
            const uint32_t                            mipWidth            = TSNC_MAX(1, currentTexture->description.width >> currentMipIndex);
            const uint32_t                            mipHeight           = TSNC_MAX(1, currentTexture->description.height >> currentMipIndex);

            for (uint32_t currentY = 0; currentY < mipHeight; ++currentY)
            {
                float* dstRow = (float*)(dstSubresource + currentY * currentMipFootprint->Footprint.RowPitch);

                for (uint32_t currentX = 0; currentX < mipWidth; ++currentX)
                {
                    for (uint32_t packedChannelIndex = 0; packedChannelIndex < COMPRESS_PACKED_CHANNEL_COUNT; ++packedChannelIndex)
                    {
                        const uint32_t outputChannelIndex = currentInputIndex * COMPRESS_PACKED_CHANNEL_COUNT + packedChannelIndex;
                        float          sourceValue        = 0.0f;

                        if (outputChannelIndex < inputLayout.totalChannelCount)
                        {
                            const CompressChannelSource* channelSource     = &inputLayout.channelSources[outputChannelIndex];
                            const TsncCompressTexture*   sourceTexture     = &inputTexturesParam->textures[channelSource->textureIndex];
                            const size_t                 sourceSampleIndex = (size_t)currentPixelIndex * sourceTexture->description.channelCount + channelSource->channelIndex;
                            sourceValue                                    = readTextureSample(sourceTexture, sourceSampleIndex, normalizedUint8);
                        }

                        const float mean                          = contextPrivate->colorMean[outputChannelIndex];
                        const float transform                     = contextPrivate->colorTransform[outputChannelIndex * outputChannelCount + outputChannelIndex];
                        dstRow[currentX * 4 + packedChannelIndex] = (sourceValue - mean) * transform;
                    }
                    dstRow[currentX * 4 + 3] = 1.0f;

                    currentPixelIndex++;
                }
            }

            D3D12_TEXTURE_COPY_LOCATION srcLocation = {};
            srcLocation.pResource                   = contextPrivate->inputUploadResource[currentInputIndex];
            srcLocation.PlacedFootprint             = *currentMipFootprint;
            srcLocation.Type                        = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;

            D3D12_TEXTURE_COPY_LOCATION dstLocation = {};
            dstLocation.pResource                   = contextPrivate->inputResource[currentInputIndex];
            dstLocation.SubresourceIndex            = currentMipIndex;
            dstLocation.Type                        = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            contextPrivate->commandList->CopyTextureRegion(&dstLocation, 0, 0, 0, &srcLocation, NULL);
        }

        // Transition the whole resource to shader resource.
        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Flags                  = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        barrier.Transition.pResource   = contextPrivate->inputResource[currentInputIndex];
        barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        contextPrivate->commandList->ResourceBarrier(1, &barrier);

        contextPrivate->inputUploadResource[currentInputIndex]->Unmap(0, NULL);
    }

    // Work out the sizes of the weights & biases for each MLP layer.
    const size_t mlpOutputChannelCount = getMlpOutputChannelCount(contextPrivate->packedInputCount);
    const size_t mlpOutput[]           = {parameters->depth, parameters->depth, mlpOutputChannelCount};
    const size_t mlpInput[]            = {INPUT_CHANNEL_COUNT, parameters->depth, parameters->depth};
    const size_t mlpWeightCount[]      = {mlpOutput[0] * mlpInput[0], mlpOutput[1] * mlpInput[1], mlpOutput[2] * mlpInput[2]};
    const size_t mlpBiasCount[]        = {mlpOutput[0], mlpOutput[1], mlpOutput[2]};
    const size_t mlpLayerSizes[]       = {mlpWeightCount[0] + mlpBiasCount[0], mlpWeightCount[1] + mlpBiasCount[1], mlpWeightCount[2] + mlpBiasCount[2]};

    // Create the MLP buffers.
    for (uint32_t currentMlpLayerIndex = 0; currentMlpLayerIndex < TSNC_TEXTURE_BUNDLE_MAX_LAYERS; ++currentMlpLayerIndex)
    {
        const size_t mlpLayerElementCount       = mlpLayerSizes[currentMlpLayerIndex];
        const size_t mlpLayerElementSizeInBytes = sizeof(BufferGradient);
        const size_t mlpLayerSizeInBytes        = mlpLayerElementCount * mlpLayerElementSizeInBytes;
        returnCode = createGpuBuffer(contextPrivate, mlpLayerSizeInBytes, true, &contextPrivate->mlpLayerUploadBuffers[currentMlpLayerIndex], &contextPrivate->mlpLayerBuffers[currentMlpLayerIndex]);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        contextPrivate->mlpLayerElementCount[currentMlpLayerIndex] = mlpLayerElementCount;
        TSNC_D3D12_SET_NAME(contextPrivate->mlpLayerBuffers[currentMlpLayerIndex], "MLP layer buffer");
        TSNC_D3D12_SET_NAME(contextPrivate->mlpLayerUploadBuffers[currentMlpLayerIndex], "MLP Layer upload buffer");

        // Fill the buffer up. The buffer is laid out with weights at the start, and biases at the end.
        float* mlpLayerBuffer = NULL;
        contextPrivate->mlpLayerUploadBuffers[currentMlpLayerIndex]->Map(0, NULL, (void**)&mlpLayerBuffer);

        const bool stdDistribution = currentMlpLayerIndex == 1;
        returnCode                 = fillWeightBiasBuffer(contextPrivate, mlpLayerBuffer, mlpLayerSizeInBytes, mlpInput[currentMlpLayerIndex], mlpOutput[currentMlpLayerIndex], stdDistribution);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

        contextPrivate->mlpLayerUploadBuffers[currentMlpLayerIndex]->Unmap(0, NULL);

        // Copy the MLP upload buffers up to the GPU memory ones.
        contextPrivate->commandList->CopyBufferRegion(contextPrivate->mlpLayerBuffers[currentMlpLayerIndex], 0, contextPrivate->mlpLayerUploadBuffers[currentMlpLayerIndex], 0, mlpLayerSizeInBytes);
    }

    PIXEndEvent(contextPrivate->commandList);

    // Create & initialize latent resources according to the output texture descriptions.
    PIXBeginEvent(contextPrivate->commandList, PIX_COLOR(255, 0, 0), "Initialize latent");
    for (uint32_t currentOutputIndex = 0; currentOutputIndex < contextPrivate->outputTextures.textureCount; ++currentOutputIndex)
    {
        const TsncCompressTexture* currentLatentTexture = &contextPrivate->outputTextures.textures[currentOutputIndex];

        returnCode = createLatent(contextPrivate, currentLatentTexture, &contextPrivate->latents[currentOutputIndex]);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

        returnCode = initializeLatent(contextPrivate, &contextPrivate->latents[currentOutputIndex]);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    PIXEndEvent(contextPrivate->commandList);

    PIXBeginEvent(contextPrivate->commandList, PIX_COLOR(255, 0, 0), "Create resources 2");

    // Create the constant buffers for other passes.
    returnCode = createBackward(contextPrivate, &packedInputTextures);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    if (contextPrivate->optimizerSnapshotEnabled)
    {
        returnCode = createOptimizerSnapshotResources(contextPrivate);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    PIXEndEvent(contextPrivate->commandList);

    tsncDebugLog("Done!\n");

    contextPrivate->descriptorHeapPersistentCount = contextPrivate->descriptorHeapCurrentIndex;

    return TSNC_OK;
}

static void releaseResource(IUnknown* resource)
{
    if (resource)
        resource->Release();
}

void tsncCompressPrivateReleaseCompressionResources(TsncCompressContext_Private* context)
{
    TSNC_ASSERT(context);

    if (context->commandListOpen)
    {
        context->commandList->Close();
        context->commandListOpen = false;
    }

    for (uint32_t currentInputIndex = 0; currentInputIndex < COMPRESS_MAX_PACKED_TEXTURE_COUNT; ++currentInputIndex)
    {
        releaseResource(context->inputUploadResource[currentInputIndex]);
        releaseResource(context->inputResource[currentInputIndex]);
        context->inputUploadResource[currentInputIndex] = NULL;
        context->inputResource[currentInputIndex]       = NULL;
    }

    releaseResource(context->hashBuffer);
    releaseResource(context->hashUploadBuffer);
    context->hashBuffer       = NULL;
    context->hashUploadBuffer = NULL;

    for (uint32_t currentMlpLayerIndex = 0; currentMlpLayerIndex < TSNC_TEXTURE_BUNDLE_MAX_LAYERS; ++currentMlpLayerIndex)
    {
        releaseResource(context->mlpLayerBuffers[currentMlpLayerIndex]);
        releaseResource(context->mlpLayerUploadBuffers[currentMlpLayerIndex]);
        context->mlpLayerBuffers[currentMlpLayerIndex]       = NULL;
        context->mlpLayerUploadBuffers[currentMlpLayerIndex] = NULL;
        context->mlpLayerElementCount[currentMlpLayerIndex]  = 0;
    }

    for (uint32_t currentLatentIndex = 0; currentLatentIndex < TSNC_TEXTURE_BUNDLE_MAX_LATENTS; ++currentLatentIndex)
    {
        releaseResource(context->latents[currentLatentIndex].constantBuffer);
        releaseResource(context->latents[currentLatentIndex].dimensionsBuffer);
        releaseResource(context->latents[currentLatentIndex].offsetsBuffer);
        releaseResource(context->latents[currentLatentIndex].data);
        releaseResource(context->latents[currentLatentIndex].constantUploadBuffer);
        releaseResource(context->latents[currentLatentIndex].dimensionsUploadBuffer);
        releaseResource(context->latents[currentLatentIndex].offsetsUploadBuffer);
        releaseResource(context->latents[currentLatentIndex].uploadData);
        context->latents[currentLatentIndex].constantBuffer         = NULL;
        context->latents[currentLatentIndex].dimensionsBuffer       = NULL;
        context->latents[currentLatentIndex].offsetsBuffer          = NULL;
        context->latents[currentLatentIndex].data                   = NULL;
        context->latents[currentLatentIndex].constantUploadBuffer   = NULL;
        context->latents[currentLatentIndex].dimensionsUploadBuffer = NULL;
        context->latents[currentLatentIndex].offsetsUploadBuffer    = NULL;
        context->latents[currentLatentIndex].uploadData             = NULL;
        context->latents[currentLatentIndex].dataElements           = 0;
        context->latents[currentLatentIndex].mipCount               = 0;
    }

    releaseResource(context->backwardConstantBuffer);
    releaseResource(context->backwardConstantUploadBuffer);
    releaseResource(context->optimizerSnapshotReadbackBuffer);
    context->backwardConstantBuffer          = NULL;
    context->backwardConstantUploadBuffer    = NULL;
    context->optimizerSnapshotReadbackBuffer = NULL;

    context->packedInputCount              = 0;
    context->inputChannelCount             = 0;
    context->outputTextures.textureCount   = 0;
    context->gpuKicked                     = false;
    context->compressionResourcesCreated   = false;
    context->compressionFailed             = false;
    context->optimizerSnapshotEnabled      = false;
    context->completedIterationCount       = 0;
    context->descriptorHeapCurrentIndex    = 0;
    context->descriptorHeapPersistentCount = 0;
    context->optimizerElementCount         = 0;
    context->constantRingIndex             = 0;
    context->currentLearningRateForMlp     = 0.0f;
    context->currentLearningRateForLatent  = 0.0f;
}

// Destroy the context.
TsncReturnCode tsncCompressPrivateReleaseContext(TsncCompressContext* context)
{
    TSNC_RETURN_ON_ERROR(context, TSNC_ERROR_NULL_POINTER);

    TsncCompressContext_Private* contextPrivate = (TsncCompressContext_Private*)context;

    releaseResource(contextPrivate->constantRingBuffer);
    releaseResource(contextPrivate->constantUploadRingBuffer);
    contextPrivate->constantRingBuffer       = NULL;
    contextPrivate->constantUploadRingBuffer = NULL;

    // Release shaders.
    for (uint32_t currentShaderIndex = 0; currentShaderIndex < BACKWARD_SHADER_PERMUTATION_COUNT; ++currentShaderIndex)
    {
        releaseResource(contextPrivate->backwardComputeState[currentShaderIndex]);
        contextPrivate->backwardComputeState[currentShaderIndex] = NULL;
    }
    for (uint32_t currentOutputIndex = 0; currentOutputIndex < OUTPUT_COUNT; ++currentOutputIndex)
    {
        releaseResource(contextPrivate->backwardRootSignature[currentOutputIndex]);
        contextPrivate->backwardRootSignature[currentOutputIndex] = NULL;
    }
    releaseResource(contextPrivate->adamComputeState);
    releaseResource(contextPrivate->adamRootSignature);
    releaseResource(contextPrivate->initLatentComputeState);
    releaseResource(contextPrivate->initLatentRootSignature);
    contextPrivate->adamComputeState        = NULL;
    contextPrivate->adamRootSignature       = NULL;
    contextPrivate->initLatentComputeState  = NULL;
    contextPrivate->initLatentRootSignature = NULL;

    releaseResource(contextPrivate->descriptorHeap);
    releaseResource(contextPrivate->fence);
    releaseResource(contextPrivate->samplerDescriptorHeap);
    releaseResource(contextPrivate->commandAllocator);
    releaseResource(contextPrivate->commandList);
    releaseResource(contextPrivate->commandQueue);
    contextPrivate->descriptorHeap        = NULL;
    contextPrivate->fence                 = NULL;
    contextPrivate->samplerDescriptorHeap = NULL;
    contextPrivate->commandAllocator      = NULL;
    contextPrivate->commandList           = NULL;
    contextPrivate->commandQueue          = NULL;

#ifdef _WIN32
    if (contextPrivate->fenceEvent)
    {
        CloseHandle(contextPrivate->fenceEvent);
        contextPrivate->fenceEvent = NULL;
    }
#endif

    return TSNC_OK;
}
