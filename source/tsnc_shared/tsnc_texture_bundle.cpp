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

#include "tsnc_texture_bundle_private.h"

#include <host/tsnc_shared/tsnc_assert.h>
#include <host/tsnc_shared/tsnc_bc1.h>
#include <host/tsnc_shared/tsnc_error.h>
#include <host/tsnc_shared/tsnc_file_format.h>
#include <host/tsnc_shared/tsnc_serializer.h>
#include <host/tsnc_shared/tsnc_texture.h>
#include <host/tsnc_shared/tsnc_texture_bundle.h>
#include <string.h>

static bool isValidValueFormat(TsncValueFormat valueFormat)
{
    switch (valueFormat)
    {
    case TSNC_VALUE_FORMAT_FLOAT32:
    case TSNC_VALUE_FORMAT_FLOAT16:
        return true;
    default:
        return false;
    }
}

static bool isValidTextureFormat(TsncTextureFormat textureFormat)
{
    switch (textureFormat)
    {
    case TSNC_TEXTURE_FORMAT_UNCOMPRESSED:
    case TSNC_TEXTURE_FORMAT_BC1:
        return true;

    default:
        return false;
    }
}

static bool isValidActivation(TsncActiviationFunction activationFunction)
{
    switch (activationFunction)
    {
    case TSNC_ACTIVATION_FUNCTION_RELU:
    case TSNC_ACTIVATION_FUNCTION_SILU:
    case TSNC_ACTIVATION_FUNCTION_GELU:
        return true;

    default:
        return false;
    }
}

static uint32_t calculateMipOffsets(TsncLatentSurface_Private* latentSurface)
{
    TSNC_ASSERT(latentSurface);
    TSNC_ASSERT(latentSurface->textureFormat == TSNC_TEXTURE_FORMAT_BC1);

    const uint32_t blockSize = 8;
    uint32_t       totalSize = 0;

    for (uint32_t currentMipIndex = 0; currentMipIndex < latentSurface->mipCount; ++currentMipIndex)
    {
        const uint32_t mipWidth   = TSNC_MAX(1u, latentSurface->width >> currentMipIndex);
        const uint32_t mipHeight  = TSNC_MAX(1u, latentSurface->height >> currentMipIndex);
        const uint32_t mipBlocksX = (mipWidth + 3) / 4;
        const uint32_t mipBlocksY = (mipHeight + 3) / 4;

        latentSurface->mipLevelOffsets[currentMipIndex] = totalSize;
        totalSize += mipBlocksX * mipBlocksY * blockSize;
    }

    return totalSize;
}

// Function to read the contents of a latent surface from a memory buffer.
static TsncReturnCode readLatentSurface(TsncMemoryBuffer* memoryBuffer, TsncLatentSurface_Private* latentSurface, uint8_t majorVersion)
{
    TSNC_ASSERT(memoryBuffer);
    TSNC_ASSERT(latentSurface);

    TsncReturnCode returnCode = TSNC_OK;

    // Read all the fields of the latent surface.
    returnCode = tsncMemoryBufferReadUInt32(memoryBuffer, &latentSurface->width);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferReadUInt32(memoryBuffer, &latentSurface->height);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferReadUInt32(memoryBuffer, &latentSurface->mipCount);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferReadUInt32(memoryBuffer, &latentSurface->shiftX);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferReadUInt32(memoryBuffer, &latentSurface->shiftY);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferReadUInt8(memoryBuffer, (uint8_t*)&latentSurface->textureFormat);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    // This is not used.
    uint8_t sampler = 0;
    returnCode      = tsncMemoryBufferReadUInt8(memoryBuffer, &sampler);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    // Validate the fields we read.
    TSNC_RETURN_ON_ERROR(latentSurface->width > 0 && latentSurface->width <= TSNC_TEXTURE_MAX_WIDTH, TSNC_ERROR_INVALID_FORMAT);
    TSNC_RETURN_ON_ERROR(latentSurface->height > 0 && latentSurface->height <= TSNC_TEXTURE_MAX_HEIGHT, TSNC_ERROR_INVALID_FORMAT);
    TSNC_RETURN_ON_ERROR(latentSurface->mipCount > 0 && latentSurface->mipCount <= TSNC_TEXTURE_MAX_MIP_LEVELS, TSNC_ERROR_INVALID_FORMAT);
    const uint32_t maximumMipCount = tsncTextureGetMaximumMipLevelsForResolution(latentSurface->width, latentSurface->height);
    TSNC_RETURN_ON_ERROR(latentSurface->mipCount <= maximumMipCount, TSNC_ERROR_INVALID_FORMAT);
    TSNC_RETURN_ON_ERROR(isValidTextureFormat(latentSurface->textureFormat), TSNC_ERROR_INVALID_FORMAT);

    // Calculate the mip offsets, and read all the data in for each mip.
    latentSurface->pixelDataSize = calculateMipOffsets(latentSurface);
    size_t bufferOffset          = 0;
    returnCode                   = tsncMemoryBufferGetOffset(memoryBuffer, &bufferOffset);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    void* bufferBase = NULL;
    returnCode       = tsncMemoryBufferGetBaseAddress(memoryBuffer, &bufferBase);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    const uintptr_t pixelDataAddress = (uintptr_t)bufferBase + (uintptr_t)bufferOffset;
    latentSurface->pixelData         = (void*)pixelDataAddress;

    return TSNC_OK;
}

static TsncReturnCode readNetworkLayer(TsncMemoryBuffer* memoryBuffer, TsncValueFormat valueFormat, TsncNetworkLayer_Private* networkLayer, uint8_t majorVersion)
{
    TSNC_ASSERT(memoryBuffer);
    TSNC_ASSERT(networkLayer);
    TSNC_ASSERT(isValidValueFormat(valueFormat));

    TsncReturnCode returnCode = TSNC_OK;

    uintptr_t baseOffset = 0;
    returnCode           = tsncMemoryBufferGetBaseAddress(memoryBuffer, (void**)&baseOffset);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferReadUInt32(memoryBuffer, &networkLayer->outputCount);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferReadUInt32(memoryBuffer, &networkLayer->inputCount);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    if (majorVersion > 1)
    {
        // Version 2 added weight & bias counts as separate quantities to allow padding.
        returnCode = tsncMemoryBufferReadUInt32(memoryBuffer, &networkLayer->weightCount);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = tsncMemoryBufferReadUInt32(memoryBuffer, &networkLayer->biasCount);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }
    else
    {
        // Version 1 computes the weight & bias counts from the input & output count values.
        networkLayer->weightCount = networkLayer->outputCount * networkLayer->inputCount;
        networkLayer->biasCount   = networkLayer->outputCount;
    }

    networkLayer->format             = valueFormat;
    const uint32_t weightSizeInBytes = tsncGetLayerBufferSize(networkLayer->weightCount, valueFormat);
    const uint32_t biasSizeInBytes   = tsncGetLayerBufferSize(networkLayer->biasCount, valueFormat);

    // Work out addresses for the weight & bias data for the layer.
    size_t weightOffset = 0;
    returnCode          = tsncMemoryBufferGetOffset(memoryBuffer, &weightOffset);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    const uintptr_t weightBufferBase = baseOffset + weightOffset;
    networkLayer->weightBuffer       = (void*)weightBufferBase;
    const uintptr_t biasBufferBase   = baseOffset + weightOffset + weightSizeInBytes;
    networkLayer->biasBuffer         = (void*)biasBufferBase;

    // Set the memory buffer offset after the bias buffer.
    returnCode = tsncMemoryBufferSetOffset(memoryBuffer, weightOffset + weightSizeInBytes + biasSizeInBytes);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    return TSNC_OK;
}

// Function to read the contents of a texture bundle network from a memory buffer.
static TsncReturnCode readNetwork(TsncMemoryBuffer* memoryBuffer, TsncTextureBundle_Private* textureBundle, uint8_t majorVersion)
{
    TSNC_ASSERT(memoryBuffer);
    TSNC_ASSERT(textureBundle);

    TsncReturnCode returnCode = TSNC_OK;

    returnCode = tsncMemoryBufferReadUInt32(memoryBuffer, &textureBundle->layerCount);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    TSNC_RETURN_ON_ERROR(textureBundle->layerCount > 0 && textureBundle->layerCount <= TSNC_TEXTURE_BUNDLE_MAX_LAYERS, TSNC_ERROR_INVALID_FORMAT);
    returnCode = tsncMemoryBufferReadUInt8(memoryBuffer, (uint8_t*)&textureBundle->format);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferReadUInt8(memoryBuffer, (uint8_t*)&textureBundle->activationFunction);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    TSNC_RETURN_ON_ERROR(isValidActivation(textureBundle->activationFunction), TSNC_ERROR_INVALID_FORMAT);

    for (uint32_t currentLayerIndex = 0; currentLayerIndex < textureBundle->layerCount; ++currentLayerIndex)
    {
        returnCode = readNetworkLayer(memoryBuffer, textureBundle->format, &textureBundle->layers[currentLayerIndex], majorVersion);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

        textureBundle->layers[currentLayerIndex].index = currentLayerIndex;
    }

    return TSNC_OK;
}

TSNC_INTERFACE tsncTextureBundleCreateFromBuffer(const void* buffer, size_t bufferSize, TsncTextureBundle* outTextureBundle)
{
    TSNC_STATIC_ASSERT(sizeof(TsncTextureBundle) >= sizeof(TsncTextureBundle_Private));
    TSNC_RETURN_ON_ERROR(buffer, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(bufferSize > 0, TSNC_ERROR_INVALID_ARGUMENT);
    TSNC_RETURN_ON_ERROR(outTextureBundle, TSNC_ERROR_NULL_POINTER);

    memset(outTextureBundle, 0, sizeof(TsncTextureBundle_Private));

    TsncReturnCode returnCode = TSNC_OK;

    TsncMemoryBuffer memoryBuffer;
    returnCode = tsncMemoryBufferInitialize(&memoryBuffer, (void*)buffer, bufferSize);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    TsncTextureBundle_Private* textureBundlePrivate = (TsncTextureBundle_Private*)outTextureBundle;

    uint32_t magicNumber = 0;
    returnCode           = tsncMemoryBufferReadUInt32(&memoryBuffer, &magicNumber);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    TSNC_RETURN_ON_ERROR(magicNumber == TSNC_FILE_FORMAT_MAGIC, TSNC_ERROR_INVALID_FORMAT);

    uint8_t majorVersion = 0;
    returnCode           = tsncMemoryBufferReadUInt8(&memoryBuffer, &majorVersion);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    textureBundlePrivate->hash = 0;
    if (majorVersion > 1)
    {
        // Version 2 added the file hash field.
        returnCode = tsncMemoryBufferReadUInt64(&memoryBuffer, &textureBundlePrivate->hash);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    uint64_t networkOffset = 0;
    returnCode             = tsncMemoryBufferReadUInt64(&memoryBuffer, &networkOffset);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    TSNC_RETURN_ON_ERROR(networkOffset < bufferSize, TSNC_ERROR_INVALID_FORMAT);

    textureBundlePrivate->latentCount = 0;
    returnCode                        = tsncMemoryBufferReadUInt32(&memoryBuffer, &textureBundlePrivate->latentCount);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    TSNC_RETURN_ON_ERROR(textureBundlePrivate->latentCount <= TSNC_TEXTURE_BUNDLE_MAX_LATENTS, TSNC_ERROR_INVALID_FORMAT);

    // Read all the latent offsets.
    uint64_t latentOffsets[TSNC_TEXTURE_BUNDLE_MAX_LATENTS];
    for (uint32_t currentLatentSurfaceIndex = 0; currentLatentSurfaceIndex < textureBundlePrivate->latentCount; ++currentLatentSurfaceIndex)
    {
        returnCode = tsncMemoryBufferReadUInt64(&memoryBuffer, &latentOffsets[currentLatentSurfaceIndex]);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    // Read the network.
    returnCode = readNetwork(&memoryBuffer, textureBundlePrivate, majorVersion);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    // Load all the latent surface data.
    for (uint32_t currentLatentSurfaceIndex = 0; currentLatentSurfaceIndex < textureBundlePrivate->latentCount; ++currentLatentSurfaceIndex)
    {
        TsncLatentSurface_Private* currentLatentSurface = &textureBundlePrivate->latents[currentLatentSurfaceIndex];

        // Hop the memory buffer to the offset and read the surface.
        returnCode = tsncMemoryBufferSetOffset(&memoryBuffer, latentOffsets[currentLatentSurfaceIndex]);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        returnCode = readLatentSurface(&memoryBuffer, currentLatentSurface, majorVersion);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    return TSNC_OK;
}

TSNC_INTERFACE tsncTextureBundleGetHash(const TsncTextureBundle* textureBundle, uint64_t* outHash)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outHash, TSNC_ERROR_NULL_POINTER);

    const TsncTextureBundle_Private* textureBundlePrivate = (const TsncTextureBundle_Private*)textureBundle;

    *outHash = textureBundlePrivate->hash;

    return TSNC_OK;
}

TSNC_INTERFACE tsncTextureBundleSetHash(TsncTextureBundle* textureBundle, uint64_t hash)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);

    TsncTextureBundle_Private* textureBundlePrivate = (TsncTextureBundle_Private*)textureBundle;
    textureBundlePrivate->hash                      = hash;

    return TSNC_OK;
}

TSNC_INTERFACE tsncTextureBundleGetActivationFunction(const TsncTextureBundle* textureBundle, TsncActiviationFunction* outActivationFunction)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outActivationFunction, TSNC_ERROR_NULL_POINTER);

    const TsncTextureBundle_Private* textureBundlePrivate = (const TsncTextureBundle_Private*)textureBundle;

    *outActivationFunction = textureBundlePrivate->activationFunction;

    return TSNC_OK;
}

TSNC_INTERFACE tsncTextureBundleSetActivationFunction(TsncTextureBundle* textureBundle, TsncActiviationFunction activationFunction)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(isValidActivation(activationFunction), TSNC_ERROR_MISSING_ARGUMENT);

    TsncTextureBundle_Private* textureBundlePrivate = (TsncTextureBundle_Private*)textureBundle;
    textureBundlePrivate->activationFunction        = activationFunction;

    return TSNC_OK;
}

TSNC_INTERFACE tsncTextureBundleGetOutputTextureCount(const TsncTextureBundle* textureBundle, uint32_t* outTextureCount)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outTextureCount, TSNC_ERROR_NULL_POINTER);

    const TsncTextureBundle_Private* textureBundlePrivate = (const TsncTextureBundle_Private*)textureBundle;
    TSNC_RETURN_ON_ERROR(textureBundlePrivate->layerCount > 0 && textureBundlePrivate->layerCount <= TSNC_TEXTURE_BUNDLE_MAX_LAYERS, TSNC_ERROR_INVALID_FORMAT);

    const uint32_t outputChannelCount = textureBundlePrivate->layers[textureBundlePrivate->layerCount - 1].outputCount;
    TSNC_RETURN_ON_ERROR(outputChannelCount > 0 && outputChannelCount % TSNC_MAX_CHANNELS_PER_TEXTURE == 0, TSNC_ERROR_INVALID_FORMAT);

    *outTextureCount = outputChannelCount / TSNC_MAX_CHANNELS_PER_TEXTURE;

    return TSNC_OK;
}

TSNC_INTERFACE tsncTextureBundleGetLatentCount(const TsncTextureBundle* textureBundle, uint32_t* outLatentCount)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outLatentCount, TSNC_ERROR_NULL_POINTER);

    const TsncTextureBundle_Private* textureBundlePrivate = (const TsncTextureBundle_Private*)textureBundle;

    *outLatentCount = textureBundlePrivate->latentCount;

    return TSNC_OK;
}

TSNC_INTERFACE tsncTextureBundleSetLatentCount(TsncTextureBundle* textureBundle, uint32_t latentCount)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(latentCount <= TSNC_TEXTURE_BUNDLE_MAX_LATENTS, TSNC_ERROR_OUT_OF_BOUNDS);

    TsncTextureBundle_Private* textureBundlePrivate = (TsncTextureBundle_Private*)textureBundle;

    textureBundlePrivate->latentCount = latentCount;

    return TSNC_OK;
}

TSNC_INTERFACE tsncTextureBundleGetLatentSurfaceAtIndex(const TsncTextureBundle* textureBundle, uint32_t latentIndex, TsncLatentSurface** outLatent)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outLatent, TSNC_ERROR_NULL_POINTER);

    const TsncTextureBundle_Private* textureBundlePrivate = (const TsncTextureBundle_Private*)textureBundle;

    TSNC_RETURN_ON_ERROR(latentIndex < textureBundlePrivate->latentCount, TSNC_ERROR_OUT_OF_BOUNDS);

    *outLatent = (TsncLatentSurface*)&textureBundlePrivate->latents[latentIndex];

    return TSNC_OK;
}

TSNC_INTERFACE tsncTextureBundleGetNetworkFormat(const TsncTextureBundle* textureBundle, TsncValueFormat* outValueFormat)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outValueFormat, TSNC_ERROR_NULL_POINTER);

    const TsncTextureBundle_Private* textureBundlePrivate = (const TsncTextureBundle_Private*)textureBundle;

    *outValueFormat = textureBundlePrivate->format;

    return TSNC_OK;
}

TSNC_INTERFACE tsncTextureBundleSetNetworkFormat(TsncTextureBundle* textureBundle, TsncValueFormat valueFormat)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(isValidValueFormat(valueFormat), TSNC_ERROR_INVALID_ARGUMENT);

    TsncTextureBundle_Private* textureBundlePrivate = (TsncTextureBundle_Private*)textureBundle;

    textureBundlePrivate->format = valueFormat;

    return TSNC_OK;
}

TSNC_INTERFACE tsncTextureBundleGetNetworkLayerCount(const TsncTextureBundle* textureBundle, uint32_t* outLayerCount)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outLayerCount, TSNC_ERROR_NULL_POINTER);

    const TsncTextureBundle_Private* textureBundlePrivate = (const TsncTextureBundle_Private*)textureBundle;

    *outLayerCount = textureBundlePrivate->layerCount;

    return TSNC_OK;
}

TSNC_INTERFACE tsncTextureBundleSetNetworkLayerCount(TsncTextureBundle* textureBundle, uint32_t layerCount)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(layerCount <= TSNC_TEXTURE_BUNDLE_MAX_LAYERS, TSNC_ERROR_OUT_OF_BOUNDS);

    TsncTextureBundle_Private* textureBundlePrivate = (TsncTextureBundle_Private*)textureBundle;

    textureBundlePrivate->layerCount = layerCount;

    return TSNC_OK;
}

TSNC_INTERFACE tsncTextureBundleGetNetworkLayerAtIndex(const TsncTextureBundle* textureBundle, uint32_t layerIndex, TsncNetworkLayer** outLayer)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outLayer, TSNC_ERROR_NULL_POINTER);

    const TsncTextureBundle_Private* textureBundlePrivate = (const TsncTextureBundle_Private*)textureBundle;

    TSNC_RETURN_ON_ERROR(layerIndex < textureBundlePrivate->layerCount, TSNC_ERROR_OUT_OF_BOUNDS);

    *outLayer = (TsncNetworkLayer*)&textureBundlePrivate->layers[layerIndex];

    return TSNC_OK;
}

TSNC_INTERFACE tsncTextureBundleGetNetworkLayers(const TsncTextureBundle* textureBundle, uint32_t layerCount, TsncNetworkLayer** outLayers)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outLayers, TSNC_ERROR_NULL_POINTER);

    const TsncTextureBundle_Private* textureBundlePrivate = (const TsncTextureBundle_Private*)textureBundle;

    const uint32_t finalLayerCount = TSNC_MIN(layerCount, textureBundlePrivate->layerCount);
    for (uint32_t currentNetworkLayerIndex = 0; currentNetworkLayerIndex < finalLayerCount; ++currentNetworkLayerIndex)
    {
        outLayers[currentNetworkLayerIndex] = (TsncNetworkLayer*)&textureBundlePrivate->layers[currentNetworkLayerIndex];
    }

    return TSNC_OK;
}

TSNC_INTERFACE tsncNetworkLayerGetOutputCount(const TsncNetworkLayer* networkLayer, uint32_t* outCount)
{
    TSNC_RETURN_ON_ERROR(networkLayer, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outCount, TSNC_ERROR_NULL_POINTER);

    const TsncNetworkLayer_Private* networkLayerPrivate = (const TsncNetworkLayer_Private*)networkLayer;

    *outCount = networkLayerPrivate->outputCount;

    return TSNC_OK;
}

TSNC_INTERFACE tsncNetworkLayerSetOutputCount(TsncNetworkLayer* networkLayer, uint32_t count)
{
    TSNC_RETURN_ON_ERROR(networkLayer, TSNC_ERROR_NULL_POINTER);

    TsncNetworkLayer_Private* networkLayerPrivate = (TsncNetworkLayer_Private*)networkLayer;

    networkLayerPrivate->outputCount = count;

    return TSNC_OK;
}

TSNC_INTERFACE tsncNetworkLayerGetInputCount(const TsncNetworkLayer* networkLayer, uint32_t* outCount)
{
    TSNC_RETURN_ON_ERROR(networkLayer, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outCount, TSNC_ERROR_NULL_POINTER);

    const TsncNetworkLayer_Private* networkLayerPrivate = (const TsncNetworkLayer_Private*)networkLayer;

    *outCount = networkLayerPrivate->inputCount;

    return TSNC_OK;
}

TSNC_INTERFACE tsncNetworkLayerSetInputCount(TsncNetworkLayer* networkLayer, uint32_t count)
{
    TSNC_RETURN_ON_ERROR(networkLayer, TSNC_ERROR_NULL_POINTER);

    TsncNetworkLayer_Private* networkLayerPrivate = (TsncNetworkLayer_Private*)networkLayer;

    networkLayerPrivate->inputCount = count;

    return TSNC_OK;
}

TSNC_INTERFACE tsncNetworkLayerGetFormat(const TsncNetworkLayer* networkLayer, TsncValueFormat* outFormat)
{
    TSNC_RETURN_ON_ERROR(networkLayer, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outFormat, TSNC_ERROR_NULL_POINTER);

    const TsncNetworkLayer_Private* networkLayerPrivate = (const TsncNetworkLayer_Private*)networkLayer;

    *outFormat = networkLayerPrivate->format;

    return TSNC_OK;
}

TSNC_INTERFACE tsncNetworkLayerSetFormat(TsncNetworkLayer* networkLayer, TsncValueFormat format)
{
    TSNC_RETURN_ON_ERROR(networkLayer, TSNC_ERROR_NULL_POINTER);

    TsncNetworkLayer_Private* networkLayerPrivate = (TsncNetworkLayer_Private*)networkLayer;

    networkLayerPrivate->format = format;

    return TSNC_OK;
}

TSNC_INTERFACE tsncNetworkLayerGetWeightCount(const TsncNetworkLayer* networkLayer, uint32_t* outWeightCount)
{
    TSNC_RETURN_ON_ERROR(networkLayer, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outWeightCount, TSNC_ERROR_NULL_POINTER);

    const TsncNetworkLayer_Private* networkLayerPrivate = (const TsncNetworkLayer_Private*)networkLayer;

    *outWeightCount = networkLayerPrivate->weightCount;

    return TSNC_OK;
}

TSNC_INTERFACE tsncNetworkLayerGetBiasCount(const TsncNetworkLayer* networkLayer, uint32_t* outBiasCount)
{
    TSNC_RETURN_ON_ERROR(networkLayer, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outBiasCount, TSNC_ERROR_NULL_POINTER);

    const TsncNetworkLayer_Private* networkLayerPrivate = (const TsncNetworkLayer_Private*)networkLayer;

    *outBiasCount = networkLayerPrivate->biasCount;

    return TSNC_OK;
}

TSNC_INTERFACE tsncNetworkLayerGetWeights(const TsncNetworkLayer* networkLayer, void** outBuffer)
{
    TSNC_RETURN_ON_ERROR(networkLayer, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outBuffer, TSNC_ERROR_NULL_POINTER);

    const TsncNetworkLayer_Private* networkLayerPrivate = (const TsncNetworkLayer_Private*)networkLayer;

    *outBuffer = networkLayerPrivate->weightBuffer;

    return TSNC_OK;
}

TSNC_INTERFACE tsncNetworkLayerSetWeights(TsncNetworkLayer* networkLayer, void* buffer, uint32_t weightCount)
{
    TSNC_RETURN_ON_ERROR(networkLayer, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(buffer, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(weightCount > 0, TSNC_ERROR_INVALID_ARGUMENT);

    TsncNetworkLayer_Private* networkLayerPrivate = (TsncNetworkLayer_Private*)networkLayer;

    networkLayerPrivate->weightBuffer = buffer;
    networkLayerPrivate->weightCount  = weightCount;

    return TSNC_OK;
}

TSNC_INTERFACE tsncNetworkLayerGetBiases(const TsncNetworkLayer* networkLayer, void** outBuffer)
{
    TSNC_RETURN_ON_ERROR(networkLayer, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outBuffer, TSNC_ERROR_NULL_POINTER);

    const TsncNetworkLayer_Private* networkLayerPrivate = (const TsncNetworkLayer_Private*)networkLayer;

    *outBuffer = networkLayerPrivate->biasBuffer;

    return TSNC_OK;
}

TSNC_INTERFACE tsncNetworkLayerSetBiases(TsncNetworkLayer* networkLayer, void* buffer, uint32_t biasCount)
{
    TSNC_RETURN_ON_ERROR(networkLayer, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(buffer, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(biasCount > 0, TSNC_ERROR_INVALID_ARGUMENT);

    TsncNetworkLayer_Private* networkLayerPrivate = (TsncNetworkLayer_Private*)networkLayer;

    networkLayerPrivate->biasBuffer = buffer;
    networkLayerPrivate->biasCount  = biasCount;

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceGetWidth(const TsncLatentSurface* latentSurface, uint32_t* outWidth)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outWidth, TSNC_ERROR_NULL_POINTER);

    const TsncLatentSurface_Private* latentPrivate = (const TsncLatentSurface_Private*)latentSurface;
    *outWidth                                      = latentPrivate->width;

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceSetWidth(TsncLatentSurface* latentSurface, uint32_t width)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(width <= TSNC_TEXTURE_MAX_WIDTH, TSNC_ERROR_NULL_POINTER);

    TsncLatentSurface_Private* latentPrivate = (TsncLatentSurface_Private*)latentSurface;
    latentPrivate->width                     = width;

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceGetHeight(const TsncLatentSurface* latentSurface, uint32_t* outHeight)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outHeight, TSNC_ERROR_NULL_POINTER);

    const TsncLatentSurface_Private* latentPrivate = (const TsncLatentSurface_Private*)latentSurface;
    *outHeight                                     = latentPrivate->height;

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceSetHeight(TsncLatentSurface* latentSurface, uint32_t height)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(height <= TSNC_TEXTURE_MAX_HEIGHT, TSNC_ERROR_NULL_POINTER);

    TsncLatentSurface_Private* latentPrivate = (TsncLatentSurface_Private*)latentSurface;
    latentPrivate->height                    = height;

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceGetFormat(const TsncLatentSurface* latentSurface, TsncTextureFormat* outFormat)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outFormat, TSNC_ERROR_NULL_POINTER);

    const TsncLatentSurface_Private* latentPrivate = (const TsncLatentSurface_Private*)latentSurface;
    *outFormat                                     = latentPrivate->textureFormat;

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceSetFormat(TsncLatentSurface* latentSurface, TsncTextureFormat format)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);

    TsncLatentSurface_Private* latentPrivate = (TsncLatentSurface_Private*)latentSurface;
    latentPrivate->textureFormat             = format;

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceGetMipCount(const TsncLatentSurface* latentSurface, uint32_t* outMipCount)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outMipCount, TSNC_ERROR_NULL_POINTER);

    const TsncLatentSurface_Private* latentPrivate = (const TsncLatentSurface_Private*)latentSurface;
    *outMipCount                                   = latentPrivate->mipCount;

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceSetMipCount(TsncLatentSurface* latentSurface, uint32_t mipCount)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);

    TsncLatentSurface_Private* latentPrivate = (TsncLatentSurface_Private*)latentSurface;
    latentPrivate->mipCount                  = mipCount;

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceSetMipOffsets(TsncLatentSurface* latentSurface, uint32_t mipCount, uint32_t* mipOffsets)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(mipCount <= TSNC_TEXTURE_MAX_MIP_LEVELS, TSNC_ERROR_OUT_OF_BOUNDS);

    TsncLatentSurface_Private* latentPrivate = (TsncLatentSurface_Private*)latentSurface;
    latentPrivate->mipCount                  = mipCount;
    for (uint32_t currentMipIndex = 0; currentMipIndex < mipCount; ++currentMipIndex)
        latentPrivate->mipLevelOffsets[currentMipIndex] = mipOffsets[currentMipIndex];

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceGetDataSize(const TsncLatentSurface* latentSurface, size_t* outDataSize)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outDataSize, TSNC_ERROR_NULL_POINTER);

    const TsncLatentSurface_Private* latentPrivate = (const TsncLatentSurface_Private*)latentSurface;

    *outDataSize = latentPrivate->pixelDataSize;

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceGetData(const TsncLatentSurface* latentSurface, void** buffer)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(buffer, TSNC_ERROR_NULL_POINTER);

    const TsncLatentSurface_Private* latentPrivate = (const TsncLatentSurface_Private*)latentSurface;

    *buffer = latentPrivate->pixelData;

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceSetData(const TsncLatentSurface* latentSurface, void* buffer, size_t bufferSize)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(buffer, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(bufferSize > 0, TSNC_ERROR_INVALID_ARGUMENT);

    TsncLatentSurface_Private* latentPrivate = (TsncLatentSurface_Private*)latentSurface;

    latentPrivate->pixelData     = buffer;
    latentPrivate->pixelDataSize = bufferSize;

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceGetDataSizeForMipLevel(const TsncLatentSurface* latentSurface, uint32_t mipLevel, size_t* outDataSize)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outDataSize, TSNC_ERROR_NULL_POINTER);

    const TsncLatentSurface_Private* latentPrivate = (const TsncLatentSurface_Private*)latentSurface;

    TSNC_RETURN_ON_ERROR(mipLevel < latentPrivate->mipCount, TSNC_ERROR_OUT_OF_BOUNDS);

    const size_t currentMipOffset = latentPrivate->mipLevelOffsets[mipLevel];
    const size_t nextMipOffset    = ((mipLevel + 1) < latentPrivate->mipCount) ? latentPrivate->mipLevelOffsets[mipLevel + 1] : latentPrivate->pixelDataSize;

    *outDataSize = (nextMipOffset - currentMipOffset);

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceGetDataForMipLevel(const TsncLatentSurface* latentSurface, uint32_t mipLevel, void** buffer)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(buffer, TSNC_ERROR_NULL_POINTER);

    const TsncLatentSurface_Private* latentPrivate = (const TsncLatentSurface_Private*)latentSurface;

    TSNC_RETURN_ON_ERROR(mipLevel < latentPrivate->mipCount, TSNC_ERROR_OUT_OF_BOUNDS);

    const uintptr_t mipDataBaseAddress = (uintptr_t)latentPrivate->pixelData + latentPrivate->mipLevelOffsets[mipLevel];
    *buffer                            = (void*)mipDataBaseAddress;
    return TSNC_OK;
}

TSNC_INTERFACE tsncGetMipDimensionsForMipLevel(TsncLatentSurface* latentSurface, uint32_t mipLevel, uint32_t* outWidth, uint32_t* outHeight)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outWidth, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outHeight, TSNC_ERROR_NULL_POINTER);

    const TsncLatentSurface_Private* latentPrivate = (const TsncLatentSurface_Private*)latentSurface;

    TSNC_RETURN_ON_ERROR(mipLevel < latentPrivate->mipCount, TSNC_ERROR_OUT_OF_BOUNDS);

    TsncReturnCode returnCode = TSNC_OK;

    uint32_t width  = 0;
    uint32_t height = 0;
    returnCode      = tsncLatentSurfaceGetWidth(latentSurface, &width);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncLatentSurfaceGetHeight(latentSurface, &height);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    const uint32_t mipWidth  = TSNC_MAX(1u, width >> mipLevel);
    const uint32_t mipHeight = TSNC_MAX(1u, height >> mipLevel);

    *outWidth  = mipWidth;
    *outHeight = mipHeight;

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceGetRectilinearTileRectForMipLevel(const TsncLatentSurface* latentSurface, uint32_t mipLevel, const TsncRectangle* inRect, TsncRectangle* outRect)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(inRect, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outRect, TSNC_ERROR_NULL_POINTER);

    const TsncLatentSurface_Private* latentPrivate = (const TsncLatentSurface_Private*)latentSurface;

    TSNC_RETURN_ON_ERROR(mipLevel < latentPrivate->mipCount, TSNC_ERROR_OUT_OF_BOUNDS);

    const uint32_t mipWidth  = TSNC_MAX(1u, latentPrivate->width >> mipLevel);
    const uint32_t mipHeight = TSNC_MAX(1u, latentPrivate->height >> mipLevel);

    TSNC_RETURN_ON_ERROR(inRect->x < mipWidth, TSNC_ERROR_OUT_OF_BOUNDS);
    TSNC_RETURN_ON_ERROR(inRect->y < mipHeight, TSNC_ERROR_OUT_OF_BOUNDS);

    TSNC_RETURN_ON_ERROR(inRect->w != 0, TSNC_ERROR_INVALID_ARGUMENT);
    TSNC_RETURN_ON_ERROR(inRect->h != 0, TSNC_ERROR_INVALID_ARGUMENT);

    TsncRectangle rect;

    rect.x = TSNC_ALIGN_DOWN(inRect->x, TSNC_BC1_BLOCK_WIDTH);
    rect.y = TSNC_ALIGN_DOWN(inRect->y, TSNC_BC1_BLOCK_HEIGHT);

    const uint32_t inRight  = inRect->x + inRect->w;
    const uint32_t inBottom = inRect->y + inRect->h;

    const uint32_t alignedRight  = TSNC_MIN(TSNC_ALIGN_UP(inRight, TSNC_BC1_BLOCK_WIDTH), mipWidth);
    const uint32_t alignedBottom = TSNC_MIN(TSNC_ALIGN_UP(inBottom, TSNC_BC1_BLOCK_HEIGHT), mipHeight);

    rect.w = alignedRight - rect.x;
    rect.h = alignedBottom - rect.y;

    *outRect = rect;

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceGetDataSizeForRectilinearTileForMipLevel(const TsncLatentSurface* latentSurface, uint32_t mipLevel, const TsncRectangle* inRect, size_t* outDataSize)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(inRect, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outDataSize, TSNC_ERROR_NULL_POINTER);

    const TsncLatentSurface_Private* latentPrivate = (const TsncLatentSurface_Private*)latentSurface;

    TSNC_RETURN_ON_ERROR(mipLevel < latentPrivate->mipCount, TSNC_ERROR_OUT_OF_BOUNDS);

    TsncRectangle  rect;
    TsncReturnCode returnCode = tsncLatentSurfaceGetRectilinearTileRectForMipLevel(latentSurface, mipLevel, inRect, &rect);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    const uint32_t blocksX = TSNC_MAX(1u, rect.w / TSNC_BC1_BLOCK_WIDTH);
    const uint32_t blocksY = TSNC_MAX(1u, rect.h / TSNC_BC1_BLOCK_HEIGHT);

    const uint32_t totalBlocks = blocksX * blocksY;

    *outDataSize = totalBlocks * TSNC_BC1_BLOCK_BYTES;

    return TSNC_OK;
}

TSNC_INTERFACE tsncLatentSurfaceGetRectilinearTileForMipLevel(const TsncLatentSurface* latentSurface, uint32_t mipLevel, const TsncRectangle* inRect, void** outBuffer)
{
    TSNC_RETURN_ON_ERROR(latentSurface, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(inRect, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outBuffer, TSNC_ERROR_NULL_POINTER);

    const TsncLatentSurface_Private* latentPrivate = (const TsncLatentSurface_Private*)latentSurface;

    TSNC_RETURN_ON_ERROR(mipLevel < latentPrivate->mipCount, TSNC_ERROR_OUT_OF_BOUNDS);

    TsncRectangle  rect;
    TsncReturnCode returnCode = tsncLatentSurfaceGetRectilinearTileRectForMipLevel(latentSurface, mipLevel, inRect, &rect);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    const uint32_t blockOffsetX     = rect.x / TSNC_BC1_BLOCK_WIDTH;
    const uint32_t blockOffsetY     = rect.y / TSNC_BC1_BLOCK_HEIGHT;
    const uint32_t blocksX          = TSNC_MAX(1u, rect.w / TSNC_BC1_BLOCK_WIDTH);
    const uint32_t blocksY          = TSNC_MAX(1u, rect.h / TSNC_BC1_BLOCK_HEIGHT);
    const uint32_t mipWidth         = TSNC_MAX(1u, latentPrivate->width >> mipLevel);
    const uint32_t mipWidthInBlocks = TSNC_MAX(1u, mipWidth / TSNC_BC1_BLOCK_WIDTH);

    const size_t srcRowStride = mipWidthInBlocks * TSNC_BC1_BLOCK_BYTES;

    const size_t dstRowStride = blocksX * TSNC_BC1_BLOCK_BYTES;

    const uintptr_t mipBaseAddress = (uintptr_t)latentPrivate->pixelData + latentPrivate->mipLevelOffsets[mipLevel];
    const size_t    byteOffset     = (blockOffsetY * mipWidthInBlocks + blockOffsetX) * TSNC_BC1_BLOCK_BYTES;
    const uint8_t*  src            = (const uint8_t*)(mipBaseAddress + byteOffset);
    uint8_t*        dst            = (uint8_t*)*outBuffer;

    for (uint32_t row = 0; row < blocksY; ++row)
    {
        memcpy(dst, src, dstRowStride);
        src += srcRowStride;
        dst += dstRowStride;
    }

    return TSNC_OK;
}

static TsncReturnCode writeNetworkLayer(TsncMemoryBuffer* memoryBuffer, TsncValueFormat valueFormat, const TsncNetworkLayer_Private* networkLayer)
{
    TSNC_ASSERT(memoryBuffer);
    TSNC_ASSERT(networkLayer);
    TSNC_ASSERT(isValidValueFormat(valueFormat));

    TsncReturnCode returnCode = TSNC_OK;

    returnCode = tsncMemoryBufferWriteUInt32(memoryBuffer, networkLayer->outputCount);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferWriteUInt32(memoryBuffer, networkLayer->inputCount);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferWriteUInt32(memoryBuffer, networkLayer->weightCount);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferWriteUInt32(memoryBuffer, networkLayer->biasCount);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    // Write the weights.
    for (uint32_t currentWeightIndex = 0; currentWeightIndex < networkLayer->weightCount; ++currentWeightIndex)
    {
        switch (valueFormat)
        {
        case TSNC_VALUE_FORMAT_FLOAT16:
        {
            const TsncFloat16* currentWeightAddress = (const TsncFloat16*)((uintptr_t)networkLayer->weightBuffer + (currentWeightIndex * sizeof(TsncFloat16)));
            const TsncFloat16  currentWeightValue   = *currentWeightAddress;
            returnCode                              = tsncMemoryBufferWriteFloat16(memoryBuffer, currentWeightValue);
            TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        }
        break;

        case TSNC_VALUE_FORMAT_FLOAT32:
        {
            const float* currentWeightAddress = (const float*)((uintptr_t)networkLayer->weightBuffer + (currentWeightIndex * sizeof(float)));
            const float  currentWeightValue   = *currentWeightAddress;
            returnCode                        = tsncMemoryBufferWriteFloat32(memoryBuffer, currentWeightValue);
            TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        }
        break;

        default:
            TSNC_NOT_IMPLEMENTED();
            break;
        }
    }

    // Write the biases.
    for (uint32_t currentBiasIndex = 0; currentBiasIndex < networkLayer->biasCount; ++currentBiasIndex)
    {
        switch (valueFormat)
        {
        case TSNC_VALUE_FORMAT_FLOAT16:
        {
            const TsncFloat16* currentBiasAddress = (const TsncFloat16*)((uintptr_t)networkLayer->biasBuffer + (currentBiasIndex * sizeof(TsncFloat16)));
            const TsncFloat16  currentBiasValue   = *currentBiasAddress;
            returnCode                            = tsncMemoryBufferWriteFloat16(memoryBuffer, currentBiasValue);
            TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        }
        break;

        case TSNC_VALUE_FORMAT_FLOAT32:
        {
            const float* currentBiasAddress = (const float*)((uintptr_t)networkLayer->biasBuffer + (currentBiasIndex * sizeof(float)));
            const float  currentBiasValue   = *currentBiasAddress;
            returnCode                      = tsncMemoryBufferWriteFloat32(memoryBuffer, currentBiasValue);
            TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
        }
        break;

        default:
            TSNC_NOT_IMPLEMENTED();
            break;
        }
    }

    return TSNC_OK;
}

static TsncReturnCode writeNetwork(TsncMemoryBuffer* memoryBuffer, const TsncTextureBundle_Private* textureBundle)
{
    TSNC_ASSERT(memoryBuffer);
    TSNC_ASSERT(textureBundle);

    TsncReturnCode returnCode = TSNC_OK;

    returnCode = tsncMemoryBufferWriteUInt32(memoryBuffer, textureBundle->layerCount);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferWriteUInt8(memoryBuffer, (uint8_t)textureBundle->format);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferWriteUInt8(memoryBuffer, (uint8_t)textureBundle->activationFunction);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    for (uint32_t currentLayerIndex = 0; currentLayerIndex < textureBundle->layerCount; ++currentLayerIndex)
    {
        returnCode = writeNetworkLayer(memoryBuffer, textureBundle->format, &textureBundle->layers[currentLayerIndex]);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    return TSNC_OK;
}

static TsncReturnCode writeLatentSurface(TsncMemoryBuffer* memoryBuffer, const TsncLatentSurface_Private* latentSurface)
{
    TSNC_ASSERT(memoryBuffer);
    TSNC_ASSERT(latentSurface);

    TsncReturnCode returnCode = TSNC_OK;

    returnCode = tsncMemoryBufferWriteUInt32(memoryBuffer, latentSurface->width);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferWriteUInt32(memoryBuffer, latentSurface->height);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferWriteUInt32(memoryBuffer, latentSurface->mipCount);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferWriteUInt32(memoryBuffer, latentSurface->shiftX);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferWriteUInt32(memoryBuffer, latentSurface->shiftY);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferWriteUInt8(memoryBuffer, (uint8_t)latentSurface->textureFormat);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferWriteUInt8(memoryBuffer, (uint8_t)0);  // Sampler is unused.
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferWriteBytes(memoryBuffer, latentSurface->pixelData, latentSurface->pixelDataSize);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    return TSNC_OK;
}

static uint64_t getFileHeaderSizeInBytes(uint32_t latentCount)
{
    return sizeof(uint32_t) +               // magic number
           sizeof(uint8_t) +                // version number
           sizeof(uint64_t) +               // hash
           sizeof(uint64_t) +               // network offset
           sizeof(uint32_t) +               // number of latents
           latentCount * sizeof(uint64_t);  // latents offsets
}

static uint64_t getNetworkLayerSizeInBytes(const TsncNetworkLayer_Private* networkLayer)
{
    TSNC_ASSERT(networkLayer);

    uint64_t       networkSize = 0;
    const uint64_t valueSize   = tsncGetValueSizeInBytes(networkLayer->format);
    networkSize += sizeof(uint32_t);  // outputCount
    networkSize += sizeof(uint32_t);  // inputCount
    networkSize += sizeof(uint32_t);  // weightCount
    networkSize += sizeof(uint32_t);  // biasCount
    networkSize += networkLayer->weightCount * valueSize;
    networkSize += networkLayer->biasCount * valueSize;
    return networkSize;
}

static uint64_t getNetworkSizeInBytes(const TsncTextureBundle_Private* textureBundle)
{
    TSNC_ASSERT(textureBundle);

    uint64_t networkSize = 0;

    networkSize += sizeof(uint32_t);  // layerCount
    networkSize += sizeof(uint8_t);   // format
    networkSize += sizeof(uint8_t);   // activation function

    for (uint32_t currentLayerIndex = 0; currentLayerIndex < textureBundle->layerCount; ++currentLayerIndex)
    {
        networkSize += getNetworkLayerSizeInBytes(&textureBundle->layers[currentLayerIndex]);
    }

    return networkSize;
}

static uint64_t getLatentSizeInBytes(const TsncLatentSurface_Private* latentSurface)
{
    uint64_t latentSize = 0;

    latentSize += sizeof(uint32_t);  // width
    latentSize += sizeof(uint32_t);  // height
    latentSize += sizeof(uint32_t);  // mipCount
    latentSize += sizeof(uint32_t);  // shiftX
    latentSize += sizeof(uint32_t);  // shiftY
    latentSize += sizeof(uint8_t);   // format
    latentSize += sizeof(uint8_t);   // sampler
    latentSize += latentSurface->pixelDataSize;

    return latentSize;
}

TSNC_INTERFACE tsncTextureBundleGetBufferSize(const TsncTextureBundle* textureBundle, size_t* outBufferSize)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outBufferSize, TSNC_ERROR_NULL_POINTER);

    const TsncTextureBundle_Private* textureBundlePrivate = (const TsncTextureBundle_Private*)textureBundle;

    uint64_t bufferSize = 0;

    bufferSize += getFileHeaderSizeInBytes(textureBundlePrivate->latentCount);
    bufferSize += getNetworkSizeInBytes(textureBundlePrivate);
    for (uint32_t currentLatentIndex = 0; currentLatentIndex < textureBundlePrivate->latentCount; ++currentLatentIndex)
        bufferSize += getLatentSizeInBytes(&textureBundlePrivate->latents[currentLatentIndex]);

    *outBufferSize = bufferSize;
    return TSNC_OK;
}

TSNC_INTERFACE tsncTextureBundleSerializeToBuffer(const TsncTextureBundle* textureBundle, void* outBuffer, size_t outBufferSize)
{
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outBuffer, TSNC_ERROR_NULL_POINTER);

    TsncReturnCode returnCode = TSNC_OK;

    // Workout what we need to serialize the buffer.
    size_t   requiredBufferSize = 0;
    returnCode                  = tsncTextureBundleGetBufferSize(textureBundle, &requiredBufferSize);
    TSNC_RETURN_ON_ERROR(outBufferSize >= requiredBufferSize, TSNC_ERROR_NOT_ENOUGH_MEMORY);

    const TsncTextureBundle_Private* textureBundlePrivate = (const TsncTextureBundle_Private*)textureBundle;

    TsncMemoryBuffer memoryBuffer;
    returnCode = tsncMemoryBufferInitialize(&memoryBuffer, (void*)outBuffer, outBufferSize);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    // Calculate the offset of the network in the output buffer.
    const uint64_t networkOffset = getFileHeaderSizeInBytes(textureBundlePrivate->latentCount);

    // Calculate the offset for each latent in the output buffer.
    uint64_t latentOffsets[TSNC_TEXTURE_BUNDLE_MAX_LATENTS] = {0};
    latentOffsets[0]                                        = networkOffset + getNetworkSizeInBytes(textureBundlePrivate);
    for (uint32_t currentLatentIndex = 1; currentLatentIndex < textureBundlePrivate->latentCount; ++currentLatentIndex)
    {
        const uint64_t previousLatentSize = getLatentSizeInBytes(&textureBundlePrivate->latents[currentLatentIndex - 1]);
        latentOffsets[currentLatentIndex] = latentOffsets[currentLatentIndex - 1] + previousLatentSize;
    }

    // Write the file header.
    returnCode = tsncMemoryBufferWriteUInt32(&memoryBuffer, TSNC_FILE_FORMAT_MAGIC);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferWriteUInt8(&memoryBuffer, TSNC_FILE_FORMAT_CURRENT_VERSION);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferWriteUInt64(&memoryBuffer, textureBundlePrivate->hash);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferWriteUInt64(&memoryBuffer, networkOffset);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncMemoryBufferWriteUInt32(&memoryBuffer, textureBundlePrivate->latentCount);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    for (uint32_t currentLatentIndex = 0; currentLatentIndex < textureBundlePrivate->latentCount; ++currentLatentIndex)
    {
        returnCode = tsncMemoryBufferWriteUInt64(&memoryBuffer, latentOffsets[currentLatentIndex]);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    returnCode = writeNetwork(&memoryBuffer, textureBundlePrivate);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    // Write the latent surface data.
    for (uint32_t currentLatentSurfaceIndex = 0; currentLatentSurfaceIndex < textureBundlePrivate->latentCount; ++currentLatentSurfaceIndex)
    {
        const TsncLatentSurface_Private* currentLatentSurface = &textureBundlePrivate->latents[currentLatentSurfaceIndex];

        returnCode = writeLatentSurface(&memoryBuffer, currentLatentSurface);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }

    return TSNC_OK;
}

TSNC_INTERFACE tsncNetworkLayerGetConvertTargetSize(const TsncNetworkLayer* networkLayer, uint32_t* outTargetSize)
{
    TSNC_RETURN_ON_ERROR(networkLayer, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outTargetSize, TSNC_ERROR_NULL_POINTER);

    const TsncNetworkLayer_Private* privateLayer = (const TsncNetworkLayer_Private*)networkLayer;

    const uint32_t defaultBufferSize = tsncGetLayerBufferSize(privateLayer->weightCount, privateLayer->format);

    if (privateLayer->index < (TSNC_TEXTURE_BUNDLE_MAX_LAYERS - 1))
    {
        *outTargetSize = defaultBufferSize;
    }
    else
    {
        // For the last layer, make sure its a multiple of 4 wide.
        if ((privateLayer->outputCount % 4) == 0)
            *outTargetSize = defaultBufferSize;
        else
        {
            const uint32_t alignedWidth       = TSNC_ALIGN_UP(privateLayer->outputCount, 4);
            const uint32_t alignedWeightCount = alignedWidth * privateLayer->inputCount;
            const uint32_t alignedBufferSize  = tsncGetLayerBufferSize(alignedWeightCount, privateLayer->format);

            *outTargetSize = alignedBufferSize;
        }
    }

    return TSNC_OK;
}

// Transform the weight data into a pattern that is optimal for the FMA fallback path.
TSNC_INTERFACE tsncNetworkLayerConvert(void* destinationBuffer, const TsncNetworkLayer* networkLayer)
{
    TSNC_RETURN_ON_ERROR(destinationBuffer, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(networkLayer, TSNC_ERROR_NULL_POINTER);

    const TsncNetworkLayer_Private* privateLayer = (const TsncNetworkLayer_Private*)networkLayer;

    if (privateLayer->index < (TSNC_TEXTURE_BUNDLE_MAX_LAYERS - 1))
    {
        const uint8_t* sourceBytes      = (const uint8_t*)privateLayer->weightBuffer;
        uint8_t*       destinationBytes = (uint8_t*)destinationBuffer;
        const uint32_t valueSize        = tsncGetValueSizeInBytes(privateLayer->format);
        const uint32_t tileSize         = 8u;

        for (uint32_t currentX = 0u; currentX < privateLayer->outputCount; ++currentX)
        {
            const uint32_t currentTileIndex   = currentX / tileSize;        // 8 outputs per tile in the HLSL tsncDecodeLayer*
            const uint32_t currentOutputIndex = currentX & (tileSize - 1);  // output within tile (0..7)

            for (uint32_t currentY = 0u; currentY < privateLayer->inputCount; ++currentY)
            {
                const uint32_t srcIndex = (currentY * privateLayer->outputCount) + currentX;
                const uint32_t dstIndex = (currentTileIndex * privateLayer->inputCount * tileSize) + (currentY * tileSize) + currentOutputIndex;
                memcpy(destinationBytes + ((size_t)dstIndex * valueSize), sourceBytes + ((size_t)srcIndex * valueSize), valueSize);
            }
        }
    }
    else
    {
        if ((privateLayer->outputCount % 4) != 0)
        {
            const uint32_t alignedOutput = TSNC_ALIGN_UP(privateLayer->outputCount, 4);
            const uint32_t valueSize     = tsncGetValueSizeInBytes(privateLayer->format);
            const uint32_t rowBytes      = privateLayer->outputCount * valueSize;
            const uint32_t padBytes      = (alignedOutput - privateLayer->outputCount) * valueSize;

            for (uint32_t currentWeightRowIndex = privateLayer->inputCount; currentWeightRowIndex > 0; --currentWeightRowIndex)
            {
                const uint32_t rowIndex  = currentWeightRowIndex - 1;
                void*          sourceRow = TSNC_VOID_PTR_INC(privateLayer->weightBuffer, (rowIndex * privateLayer->outputCount) * valueSize);
                void*          targetRow = TSNC_VOID_PTR_INC(destinationBuffer, (rowIndex * alignedOutput) * valueSize);
                memmove(targetRow, sourceRow, rowBytes);
                memset(TSNC_VOID_PTR_INC(targetRow, rowBytes), 0, padBytes);
            }
        }
        else
        {
            memcpy(destinationBuffer, privateLayer->weightBuffer, tsncGetLayerBufferSize(privateLayer->weightCount, privateLayer->format));
        }
    }

    return TSNC_OK;
}
