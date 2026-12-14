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
#include "tsnc_test_shared.h"

#include <host/tsnc.h>
#include <host/tsnc_shared/tsnc_error.h>
#include <host/tsnc_shared/tsnc_serializer.h>
#include <string.h>
// clang-format on

typedef struct MipProgressContext
{
    uint32_t callbackCount;
    uint32_t completedMipLevelCounts[TSNC_TEXTURE_MAX_MIP_LEVELS];
    uint32_t totalMipLevelCount;
} MipProgressContext;

static void recordMipProgress(void* userContext, uint32_t completedMipLevelCount, uint32_t totalMipLevelCount)
{
    MipProgressContext* context                              = (MipProgressContext*)userContext;
    context->completedMipLevelCounts[context->callbackCount] = completedMipLevelCount;
    context->callbackCount++;
    context->totalMipLevelCount = totalMipLevelCount;
}

TsncTextureBundle TestTsncShared::m_textureBundle{};

void TestTsncShared::SetUp() {}

void TestTsncShared::SetUpTestSuite()
{
    FILE* file;

    file = fopen(TEST_DATA_DIR "test2.tsnc", "rb");

    fseek(file, 0, SEEK_END);
    m_fileBufferSize = ftell(file);
    fseek(file, 0, SEEK_SET);
    m_fileBuffer = malloc(m_fileBufferSize);
    fread_s(m_fileBuffer, m_fileBufferSize, m_fileBufferSize, 1, file);
    tsncTextureBundleCreateFromBuffer(m_fileBuffer, m_fileBufferSize, &m_textureBundle);
}

void TestTsncShared::TearDownTestSuite()
{
    if (m_fileBuffer)
        free(m_fileBuffer);
}

TEST_F(TestTsncShared, Loader)
{
    TsncTextureBundle textureBundle;
    TsncReturnCode    returnCode = tsncTextureBundleCreateFromBuffer(m_fileBuffer, m_fileBufferSize, &textureBundle);
    EXPECT_EQ(returnCode, TSNC_OK);

    uint32_t latentCount = 0;
    returnCode           = tsncTextureBundleGetLatentCount(&textureBundle, &latentCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(latentCount, 4);

    for (uint32_t currentLatentIndex = 0; currentLatentIndex < latentCount; ++currentLatentIndex)
    {
        TsncLatentSurface* latentSurface = NULL;
        returnCode                       = tsncTextureBundleGetLatentSurfaceAtIndex(&textureBundle, currentLatentIndex, &latentSurface);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_NE(latentSurface, nullptr);
    }

    TsncValueFormat valueFormat;
    returnCode = tsncTextureBundleGetNetworkFormat(&textureBundle, &valueFormat);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(valueFormat, TSNC_VALUE_FORMAT_FLOAT16);

    uint32_t layerCount = 0;
    returnCode          = tsncTextureBundleGetNetworkLayerCount(&textureBundle, &layerCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(layerCount, 3);

    for (uint32_t currentLayerIndex = 0; currentLayerIndex < layerCount; ++currentLayerIndex)
    {
        TsncNetworkLayer* networkLayer = NULL;
        returnCode                     = tsncTextureBundleGetNetworkLayerAtIndex(&textureBundle, currentLayerIndex, &networkLayer);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_NE(networkLayer, nullptr);
    }
}

TEST_F(TestTsncShared, LoaderRejectsExcessiveNetworkLayerCount)
{
    void* malformedBuffer = malloc((size_t)m_fileBufferSize);
    ASSERT_NE(malformedBuffer, nullptr);
    memcpy(malformedBuffer, m_fileBuffer, (size_t)m_fileBufferSize);

    TsncMemoryBuffer memoryBuffer = {};
    ASSERT_EQ(tsncMemoryBufferInitialize(&memoryBuffer, malformedBuffer, (size_t)m_fileBufferSize), TSNC_OK);

    uint32_t magicNumber  = 0;
    uint8_t  majorVersion = 0;
    uint64_t ignored64    = 0;
    uint32_t latentCount  = 0;
    ASSERT_EQ(tsncMemoryBufferReadUInt32(&memoryBuffer, &magicNumber), TSNC_OK);
    ASSERT_EQ(tsncMemoryBufferReadUInt8(&memoryBuffer, &majorVersion), TSNC_OK);
    if (majorVersion > 1)
        ASSERT_EQ(tsncMemoryBufferReadUInt64(&memoryBuffer, &ignored64), TSNC_OK);
    ASSERT_EQ(tsncMemoryBufferReadUInt64(&memoryBuffer, &ignored64), TSNC_OK);
    ASSERT_EQ(tsncMemoryBufferReadUInt32(&memoryBuffer, &latentCount), TSNC_OK);
    for (uint32_t latentIndex = 0; latentIndex < latentCount; ++latentIndex)
        ASSERT_EQ(tsncMemoryBufferReadUInt64(&memoryBuffer, &ignored64), TSNC_OK);

    size_t layerCountOffset = 0;
    ASSERT_EQ(tsncMemoryBufferGetOffset(&memoryBuffer, &layerCountOffset), TSNC_OK);
    const uint32_t excessiveLayerCount = TSNC_TEXTURE_BUNDLE_MAX_LAYERS + 1;
    memcpy((uint8_t*)malformedBuffer + layerCountOffset, &excessiveLayerCount, sizeof(excessiveLayerCount));

    TsncTextureBundle textureBundle = {};
    EXPECT_EQ(tsncTextureBundleCreateFromBuffer(malformedBuffer, (size_t)m_fileBufferSize, &textureBundle), TSNC_ERROR_INVALID_FORMAT);
    free(malformedBuffer);
}

TEST_F(TestTsncShared, LoaderRejectsInvalidLatentDimensionsAndMipCount)
{
    void* malformedBuffer = malloc((size_t)m_fileBufferSize);
    ASSERT_NE(malformedBuffer, nullptr);
    memcpy(malformedBuffer, m_fileBuffer, (size_t)m_fileBufferSize);

    TsncMemoryBuffer memoryBuffer = {};
    ASSERT_EQ(tsncMemoryBufferInitialize(&memoryBuffer, malformedBuffer, (size_t)m_fileBufferSize), TSNC_OK);

    uint32_t magicNumber       = 0;
    uint8_t  majorVersion      = 0;
    uint64_t ignored64         = 0;
    uint32_t latentCount       = 0;
    uint64_t firstLatentOffset = 0;
    ASSERT_EQ(tsncMemoryBufferReadUInt32(&memoryBuffer, &magicNumber), TSNC_OK);
    ASSERT_EQ(tsncMemoryBufferReadUInt8(&memoryBuffer, &majorVersion), TSNC_OK);
    if (majorVersion > 1)
        ASSERT_EQ(tsncMemoryBufferReadUInt64(&memoryBuffer, &ignored64), TSNC_OK);
    ASSERT_EQ(tsncMemoryBufferReadUInt64(&memoryBuffer, &ignored64), TSNC_OK);
    ASSERT_EQ(tsncMemoryBufferReadUInt32(&memoryBuffer, &latentCount), TSNC_OK);
    ASSERT_GT(latentCount, 0u);
    ASSERT_EQ(tsncMemoryBufferReadUInt64(&memoryBuffer, &firstLatentOffset), TSNC_OK);
    ASSERT_LE(firstLatentOffset + 3 * sizeof(uint32_t), (uint64_t)m_fileBufferSize);

    const uint32_t excessiveWidth = TSNC_TEXTURE_MAX_WIDTH + 1;
    memcpy((uint8_t*)malformedBuffer + firstLatentOffset, &excessiveWidth, sizeof(excessiveWidth));
    TsncTextureBundle textureBundle = {};
    EXPECT_EQ(tsncTextureBundleCreateFromBuffer(malformedBuffer, (size_t)m_fileBufferSize, &textureBundle), TSNC_ERROR_INVALID_FORMAT);

    memcpy(malformedBuffer, m_fileBuffer, (size_t)m_fileBufferSize);
    const uint32_t zeroHeight = 0;
    memcpy((uint8_t*)malformedBuffer + firstLatentOffset + sizeof(uint32_t), &zeroHeight, sizeof(zeroHeight));
    EXPECT_EQ(tsncTextureBundleCreateFromBuffer(malformedBuffer, (size_t)m_fileBufferSize, &textureBundle), TSNC_ERROR_INVALID_FORMAT);

    memcpy(malformedBuffer, m_fileBuffer, (size_t)m_fileBufferSize);
    const uint32_t excessiveMipCount = TSNC_TEXTURE_MAX_MIP_LEVELS + 1;
    memcpy((uint8_t*)malformedBuffer + firstLatentOffset + 2 * sizeof(uint32_t), &excessiveMipCount, sizeof(excessiveMipCount));
    EXPECT_EQ(tsncTextureBundleCreateFromBuffer(malformedBuffer, (size_t)m_fileBufferSize, &textureBundle), TSNC_ERROR_INVALID_FORMAT);
    free(malformedBuffer);
}

TEST_F(TestTsncShared, TextureBundleGetHash)
{
    uint64_t       hash       = 0;
    TsncReturnCode returnCode = tsncTextureBundleGetHash(&m_textureBundle, &hash);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(hash, 16941877233831113958);
}

TEST_F(TestTsncShared, TextureBundleSetHash)
{
    uint64_t       hash       = 0;
    TsncReturnCode returnCode = TSNC_OK;

    returnCode = tsncTextureBundleSetHash(&m_textureBundle, 9999999999999999999);
    EXPECT_EQ(returnCode, TSNC_OK);

    returnCode = tsncTextureBundleGetHash(&m_textureBundle, &hash);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(hash, 9999999999999999999);

    returnCode = tsncTextureBundleSetHash(&m_textureBundle, 16941877233831113958);
    EXPECT_EQ(returnCode, TSNC_OK);

    returnCode = tsncTextureBundleGetHash(&m_textureBundle, &hash);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(hash, 16941877233831113958);
}

TEST_F(TestTsncShared, TextureBundleGetOutputTextureCount)
{
    uint32_t outputTextureCount = 0;
    EXPECT_EQ(tsncTextureBundleGetOutputTextureCount(&m_textureBundle, &outputTextureCount), TSNC_OK);
    EXPECT_EQ(outputTextureCount, 3);

    EXPECT_EQ(tsncTextureBundleGetOutputTextureCount(NULL, &outputTextureCount), TSNC_ERROR_NULL_POINTER);
    EXPECT_EQ(tsncTextureBundleGetOutputTextureCount(&m_textureBundle, NULL), TSNC_ERROR_NULL_POINTER);

    TsncTextureBundle invalidBundle = {};
    EXPECT_EQ(tsncTextureBundleGetOutputTextureCount(&invalidBundle, &outputTextureCount), TSNC_ERROR_INVALID_FORMAT);

    ASSERT_EQ(tsncTextureBundleSetNetworkLayerCount(&invalidBundle, 1), TSNC_OK);
    TsncNetworkLayer* outputLayer = NULL;
    ASSERT_EQ(tsncTextureBundleGetNetworkLayerAtIndex(&invalidBundle, 0, &outputLayer), TSNC_OK);
    EXPECT_EQ(tsncTextureBundleGetOutputTextureCount(&invalidBundle, &outputTextureCount), TSNC_ERROR_INVALID_FORMAT);

    ASSERT_EQ(tsncNetworkLayerSetOutputCount(outputLayer, 6), TSNC_OK);
    EXPECT_EQ(tsncTextureBundleGetOutputTextureCount(&invalidBundle, &outputTextureCount), TSNC_OK);
    EXPECT_EQ(outputTextureCount, 2);

    ASSERT_EQ(tsncNetworkLayerSetOutputCount(outputLayer, 8), TSNC_OK);
    EXPECT_EQ(tsncTextureBundleGetOutputTextureCount(&invalidBundle, &outputTextureCount), TSNC_ERROR_INVALID_FORMAT);
}

TEST_F(TestTsncShared, Layer0Properties)
{
    TsncReturnCode returnCode = TSNC_OK;

    TsncValueFormat valueFormat;
    returnCode = tsncTextureBundleGetNetworkFormat(&m_textureBundle, &valueFormat);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(valueFormat, TSNC_VALUE_FORMAT_FLOAT16);

    uint32_t layerCount = 0;
    returnCode          = tsncTextureBundleGetNetworkLayerCount(&m_textureBundle, &layerCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(layerCount, 3);

    /**********************/
    /* Layer 0 Properties */
    /**********************/
    TsncNetworkLayer* networkLayer = NULL;
    returnCode                     = tsncTextureBundleGetNetworkLayerAtIndex(&m_textureBundle, 0, &networkLayer);
    EXPECT_EQ(returnCode, TSNC_OK);

    uint32_t width = 0;
    returnCode     = tsncNetworkLayerGetOutputCount(networkLayer, &width);
    EXPECT_EQ(width, 32);
    EXPECT_EQ(returnCode, TSNC_OK);

    uint32_t height = 0;
    returnCode      = tsncNetworkLayerGetInputCount(networkLayer, &height);
    EXPECT_EQ(height, 12);
    EXPECT_EQ(returnCode, TSNC_OK);

    TsncValueFormat format;
    returnCode = tsncNetworkLayerGetFormat(networkLayer, &format);
    EXPECT_EQ(format, valueFormat);
    EXPECT_EQ(returnCode, TSNC_OK);

    uint32_t weightCount = 0;
    returnCode           = tsncNetworkLayerGetWeightCount(networkLayer, &weightCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(weightCount, width * height);

    uint32_t biasCount = 0;
    returnCode         = tsncNetworkLayerGetBiasCount(networkLayer, &biasCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(biasCount, width);

    void* weightBuffer = nullptr;
    returnCode         = tsncNetworkLayerGetWeights(networkLayer, &weightBuffer);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_NE(weightBuffer, nullptr);

    TsncFloat16 firstWeight = ((TsncFloat16*)weightBuffer)[0];
    EXPECT_EQ(firstWeight, 0xbc69);

    TsncFloat16 lastWeight = ((TsncFloat16*)weightBuffer)[(width * height) - 1];
    EXPECT_EQ(lastWeight, 0xbe0f);

    void* biasBuffer = nullptr;
    returnCode       = tsncNetworkLayerGetBiases(networkLayer, &biasBuffer);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_NE(biasBuffer, nullptr);

    TsncFloat16 firstBias = ((TsncFloat16*)biasBuffer)[0];
    EXPECT_EQ(firstBias, 0x3fe6);

    TsncFloat16 lastBias = ((TsncFloat16*)biasBuffer)[width - 1];
    EXPECT_EQ(lastBias, 0x41ca);
}

TEST_F(TestTsncShared, Layer1Properties)
{
    TsncReturnCode returnCode = TSNC_OK;

    TsncValueFormat valueFormat;
    returnCode = tsncTextureBundleGetNetworkFormat(&m_textureBundle, &valueFormat);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(valueFormat, TSNC_VALUE_FORMAT_FLOAT16);

    uint32_t layerCount = 0;
    returnCode          = tsncTextureBundleGetNetworkLayerCount(&m_textureBundle, &layerCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(layerCount, 3);

    /**********************/
    /* Layer 1 Properties */
    /**********************/
    TsncNetworkLayer* networkLayer = NULL;
    returnCode                     = tsncTextureBundleGetNetworkLayerAtIndex(&m_textureBundle, 1, &networkLayer);
    EXPECT_EQ(returnCode, TSNC_OK);

    uint32_t width = 0;
    returnCode     = tsncNetworkLayerGetOutputCount(networkLayer, &width);
    EXPECT_EQ(width, 32);
    EXPECT_EQ(returnCode, TSNC_OK);

    uint32_t height = 0;
    returnCode      = tsncNetworkLayerGetInputCount(networkLayer, &height);
    EXPECT_EQ(height, 32);
    EXPECT_EQ(returnCode, TSNC_OK);

    TsncValueFormat format;
    returnCode = tsncNetworkLayerGetFormat(networkLayer, &format);
    EXPECT_EQ(format, valueFormat);
    EXPECT_EQ(returnCode, TSNC_OK);

    uint32_t weightCount = 0;
    returnCode           = tsncNetworkLayerGetWeightCount(networkLayer, &weightCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(weightCount, width * height);

    uint32_t biasCount = 0;
    returnCode         = tsncNetworkLayerGetBiasCount(networkLayer, &biasCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(biasCount, width);

    void* weightBuffer = nullptr;
    returnCode         = tsncNetworkLayerGetWeights(networkLayer, &weightBuffer);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_NE(weightBuffer, nullptr);

    TsncFloat16 firstWeight = ((TsncFloat16*)weightBuffer)[0];
    EXPECT_EQ(firstWeight, 0xb220);

    TsncFloat16 lastWeight = ((TsncFloat16*)weightBuffer)[(width * height) - 1];
    EXPECT_EQ(lastWeight, 0x3593);

    void* biasBuffer = nullptr;
    returnCode       = tsncNetworkLayerGetBiases(networkLayer, &biasBuffer);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_NE(biasBuffer, nullptr);

    TsncFloat16 firstBias = ((TsncFloat16*)biasBuffer)[0];
    EXPECT_EQ(firstBias, 0xb44d);

    TsncFloat16 lastBias = ((TsncFloat16*)biasBuffer)[width - 1];
    EXPECT_EQ(lastBias, 0x3ad4);
}

TEST_F(TestTsncShared, Layer2Properties)
{
    TsncReturnCode returnCode = TSNC_OK;

    TsncValueFormat valueFormat;
    returnCode = tsncTextureBundleGetNetworkFormat(&m_textureBundle, &valueFormat);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(valueFormat, TSNC_VALUE_FORMAT_FLOAT16);

    uint32_t layerCount = 0;
    returnCode          = tsncTextureBundleGetNetworkLayerCount(&m_textureBundle, &layerCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(layerCount, 3);

    /**********************/
    /* Layer 2 Properties */
    /**********************/
    TsncNetworkLayer* networkLayer = NULL;
    returnCode                     = tsncTextureBundleGetNetworkLayerAtIndex(&m_textureBundle, 2, &networkLayer);
    EXPECT_EQ(returnCode, TSNC_OK);

    uint32_t width = 0;
    returnCode     = tsncNetworkLayerGetOutputCount(networkLayer, &width);
    EXPECT_EQ(width, 9);
    EXPECT_EQ(returnCode, TSNC_OK);

    uint32_t height = 0;
    returnCode      = tsncNetworkLayerGetInputCount(networkLayer, &height);
    EXPECT_EQ(height, 32);
    EXPECT_EQ(returnCode, TSNC_OK);

    TsncValueFormat format;
    returnCode = tsncNetworkLayerGetFormat(networkLayer, &format);
    EXPECT_EQ(format, valueFormat);
    EXPECT_EQ(returnCode, TSNC_OK);

    uint32_t weightCount = 0;
    returnCode           = tsncNetworkLayerGetWeightCount(networkLayer, &weightCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(weightCount, width * height);

    uint32_t biasCount = 0;
    returnCode         = tsncNetworkLayerGetBiasCount(networkLayer, &biasCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(biasCount, width);

    void* weightBuffer = nullptr;
    returnCode         = tsncNetworkLayerGetWeights(networkLayer, &weightBuffer);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_NE(weightBuffer, nullptr);

    TsncFloat16 firstWeight = ((TsncFloat16*)weightBuffer)[0];
    EXPECT_EQ(firstWeight, 0x3304);

    TsncFloat16 lastWeight = ((TsncFloat16*)weightBuffer)[(width * height) - 1];
    EXPECT_EQ(lastWeight, 0x0000);

    void* biasBuffer = nullptr;
    returnCode       = tsncNetworkLayerGetBiases(networkLayer, &biasBuffer);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_NE(biasBuffer, nullptr);

    TsncFloat16 firstBias = ((TsncFloat16*)biasBuffer)[0];
    EXPECT_EQ(firstBias, 0x3989);

    TsncFloat16 lastBias = ((TsncFloat16*)biasBuffer)[width - 1];
    EXPECT_EQ(lastBias, 0x84fd);
}

TEST_F(TestTsncShared, LatentSurface0Properties)
{
    FILE*       file;
    const char* path = TEST_DATA_DIR "test1.tsnc";
    fopen_s(&file, path, "rb");
    fseek(file, 0, SEEK_END);
    int64_t bufferSize = ftell(file);
    if (bufferSize < 0)
        return;

    fseek(file, 0, SEEK_SET);
    void* buffer = malloc(bufferSize);
    fread_s(buffer, bufferSize, bufferSize, 1, file);

    TsncReturnCode    returnCode = TSNC_OK;
    TsncTextureBundle textureBundle;
    returnCode = tsncTextureBundleCreateFromBuffer(buffer, bufferSize, &textureBundle);
    EXPECT_EQ(returnCode, TSNC_OK);

    uint32_t latentCount = 0;
    returnCode           = tsncTextureBundleGetLatentCount(&textureBundle, &latentCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(latentCount, 4);

    TsncValueFormat valueFormat;
    returnCode = tsncTextureBundleGetNetworkFormat(&textureBundle, &valueFormat);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(valueFormat, TSNC_VALUE_FORMAT_FLOAT16);

    uint32_t layerCount = 0;
    returnCode          = tsncTextureBundleGetNetworkLayerCount(&textureBundle, &layerCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(layerCount, 3);

    /**********************/
    /* Latent Surface 0 Properties */
    /**********************/
    TsncLatentSurface* latentSurface = NULL;
    returnCode                       = tsncTextureBundleGetLatentSurfaceAtIndex(&m_textureBundle, 0, &latentSurface);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_NE(latentSurface, nullptr);

    uint32_t width = 0;
    returnCode     = tsncLatentSurfaceGetWidth(latentSurface, &width);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(width, 4096);

    uint32_t height = 0;
    returnCode      = tsncLatentSurfaceGetHeight(latentSurface, &height);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(height, 4096);

    TsncTextureFormat format;
    returnCode = tsncLatentSurfaceGetFormat(latentSurface, &format);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(format, TSNC_TEXTURE_FORMAT_BC1);

    size_t dataSize = 0;
    returnCode      = tsncLatentSurfaceGetDataSize(latentSurface, &dataSize);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(dataSize, 11184824);

    void* data = nullptr;
    returnCode = tsncLatentSurfaceGetData(latentSurface, &data);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_NE(data, nullptr);

    TsncFloat16 firstValue = ((TsncFloat16*)data)[0];
    EXPECT_EQ(firstValue, 64563);

    TsncFloat16 lastValue = ((TsncFloat16*)data)[(dataSize / sizeof(TsncFloat16) - 1)];
    EXPECT_EQ(lastValue, 8581);

    uint32_t mipCount = 0;
    returnCode        = tsncLatentSurfaceGetMipCount(latentSurface, &mipCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(mipCount, 13);

    size_t mipSizeSum = 0;

    for (uint32_t currentMip = 0; currentMip < mipCount; ++currentMip)
    {
        uint32_t mipWidth  = 0;
        uint32_t mipHeight = 0;
        returnCode         = tsncGetMipDimensionsForMipLevel(latentSurface, currentMip, &mipWidth, &mipHeight);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(mipWidth, width >> currentMip);
        EXPECT_EQ(mipHeight, height >> currentMip);

        size_t mipDataSize = 0;
        returnCode         = tsncLatentSurfaceGetDataSizeForMipLevel(latentSurface, currentMip, &mipDataSize);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(mipDataSize, ((mipWidth + (TSNC_BC1_BLOCK_WIDTH - 1)) / TSNC_BC1_BLOCK_WIDTH) * ((mipHeight + (TSNC_BC1_BLOCK_HEIGHT - 1)) / TSNC_BC1_BLOCK_HEIGHT) * TSNC_BC1_BLOCK_BYTES);

        void* mipData = nullptr;
        returnCode    = tsncLatentSurfaceGetDataForMipLevel(latentSurface, currentMip, &mipData);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_NE(mipData, nullptr);

        mipSizeSum += mipDataSize;
    }

    EXPECT_EQ(mipSizeSum, dataSize);
}

TEST_F(TestTsncShared, LatentSurface1Properties)
{
    FILE*       file;
    const char* path = TEST_DATA_DIR "test1.tsnc";
    fopen_s(&file, path, "rb");
    fseek(file, 0, SEEK_END);
    int64_t bufferSize = ftell(file);
    if (bufferSize < 0)
        return;

    fseek(file, 0, SEEK_SET);
    void* buffer = malloc(bufferSize);
    fread_s(buffer, bufferSize, bufferSize, 1, file);

    TsncReturnCode    returnCode = TSNC_OK;
    TsncTextureBundle textureBundle;
    returnCode = tsncTextureBundleCreateFromBuffer(buffer, bufferSize, &textureBundle);
    EXPECT_EQ(returnCode, TSNC_OK);

    uint32_t latentCount = 0;
    returnCode           = tsncTextureBundleGetLatentCount(&textureBundle, &latentCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(latentCount, 4);

    TsncValueFormat valueFormat;
    returnCode = tsncTextureBundleGetNetworkFormat(&textureBundle, &valueFormat);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(valueFormat, TSNC_VALUE_FORMAT_FLOAT16);

    uint32_t layerCount = 0;
    returnCode          = tsncTextureBundleGetNetworkLayerCount(&textureBundle, &layerCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(layerCount, 3);

    /**********************/
    /* Latent Surface 1 Properties */
    /**********************/
    TsncLatentSurface* latentSurface = NULL;
    returnCode                       = tsncTextureBundleGetLatentSurfaceAtIndex(&m_textureBundle, 1, &latentSurface);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_NE(latentSurface, nullptr);

    uint32_t width = 0;
    returnCode     = tsncLatentSurfaceGetWidth(latentSurface, &width);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(width, 4096);

    uint32_t height = 0;
    returnCode      = tsncLatentSurfaceGetHeight(latentSurface, &height);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(height, 4096);

    TsncTextureFormat format;
    returnCode = tsncLatentSurfaceGetFormat(latentSurface, &format);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(format, TSNC_TEXTURE_FORMAT_BC1);

    size_t dataSize = 0;
    returnCode      = tsncLatentSurfaceGetDataSize(latentSurface, &dataSize);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(dataSize, 11184824);

    void* data = nullptr;
    returnCode = tsncLatentSurfaceGetData(latentSurface, &data);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_NE(data, nullptr);

    TsncFloat16 firstValue = ((TsncFloat16*)data)[0];
    EXPECT_EQ(firstValue, 63519);

    TsncFloat16 lastValue = ((TsncFloat16*)data)[(dataSize / sizeof(TsncFloat16)) - 1];
    EXPECT_EQ(lastValue, 33549);

    uint32_t mipCount = 0;
    returnCode        = tsncLatentSurfaceGetMipCount(latentSurface, &mipCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(mipCount, 13);

    size_t mipSizeSum = 0;

    for (uint32_t currentMip = 0; currentMip < mipCount; ++currentMip)
    {
        uint32_t mipWidth  = 0;
        uint32_t mipHeight = 0;
        returnCode         = tsncGetMipDimensionsForMipLevel(latentSurface, currentMip, &mipWidth, &mipHeight);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(mipWidth, width >> currentMip);
        EXPECT_EQ(mipHeight, height >> currentMip);

        size_t mipDataSize = 0;
        returnCode         = tsncLatentSurfaceGetDataSizeForMipLevel(latentSurface, currentMip, &mipDataSize);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(mipDataSize, ((mipWidth + (TSNC_BC1_BLOCK_WIDTH - 1)) / TSNC_BC1_BLOCK_WIDTH) * ((mipHeight + (TSNC_BC1_BLOCK_HEIGHT - 1)) / TSNC_BC1_BLOCK_HEIGHT) * TSNC_BC1_BLOCK_BYTES);

        void* mipData = nullptr;
        returnCode    = tsncLatentSurfaceGetDataForMipLevel(latentSurface, currentMip, &mipData);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_NE(mipData, nullptr);

        mipSizeSum += mipDataSize;
    }

    EXPECT_EQ(mipSizeSum, dataSize);
}

TEST_F(TestTsncShared, LatentSurface2Properties)
{
    FILE*       file;
    const char* path = TEST_DATA_DIR "test1.tsnc";
    fopen_s(&file, path, "rb");
    fseek(file, 0, SEEK_END);
    int64_t bufferSize = ftell(file);
    if (bufferSize < 0)
        return;

    fseek(file, 0, SEEK_SET);
    void* buffer = malloc(bufferSize);
    fread_s(buffer, bufferSize, bufferSize, 1, file);

    TsncReturnCode    returnCode = TSNC_OK;
    TsncTextureBundle textureBundle;
    returnCode = tsncTextureBundleCreateFromBuffer(buffer, bufferSize, &textureBundle);
    EXPECT_EQ(returnCode, TSNC_OK);

    uint32_t latentCount = 0;
    returnCode           = tsncTextureBundleGetLatentCount(&textureBundle, &latentCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(latentCount, 4);

    TsncValueFormat valueFormat;
    returnCode = tsncTextureBundleGetNetworkFormat(&textureBundle, &valueFormat);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(valueFormat, TSNC_VALUE_FORMAT_FLOAT16);

    uint32_t layerCount = 0;
    returnCode          = tsncTextureBundleGetNetworkLayerCount(&textureBundle, &layerCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(layerCount, 3);

    /**********************/
    /* Latent Surface 2 Properties */
    /**********************/
    TsncLatentSurface* latentSurface = NULL;
    returnCode                       = tsncTextureBundleGetLatentSurfaceAtIndex(&m_textureBundle, 2, &latentSurface);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_NE(latentSurface, nullptr);

    uint32_t width = 0;
    returnCode     = tsncLatentSurfaceGetWidth(latentSurface, &width);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(width, 2048);

    uint32_t height = 0;
    returnCode      = tsncLatentSurfaceGetHeight(latentSurface, &height);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(height, 2048);

    TsncTextureFormat format;
    returnCode = tsncLatentSurfaceGetFormat(latentSurface, &format);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(format, TSNC_TEXTURE_FORMAT_BC1);

    size_t dataSize = 0;
    returnCode      = tsncLatentSurfaceGetDataSize(latentSurface, &dataSize);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(dataSize, 2796216);

    void* data = nullptr;
    returnCode = tsncLatentSurfaceGetData(latentSurface, &data);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_NE(data, nullptr);

    TsncFloat16 firstValue = ((TsncFloat16*)data)[0];
    EXPECT_EQ(firstValue, 63499);

    TsncFloat16 lastValue = ((TsncFloat16*)data)[(dataSize / sizeof(TsncFloat16)) - 1];
    EXPECT_EQ(lastValue, 35111);

    uint32_t mipCount = 0;
    returnCode        = tsncLatentSurfaceGetMipCount(latentSurface, &mipCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(mipCount, 12);

    size_t mipSizeSum = 0;

    for (uint32_t currentMip = 0; currentMip < mipCount; ++currentMip)
    {
        uint32_t mipWidth  = 0;
        uint32_t mipHeight = 0;
        returnCode         = tsncGetMipDimensionsForMipLevel(latentSurface, currentMip, &mipWidth, &mipHeight);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(mipWidth, width >> currentMip);
        EXPECT_EQ(mipHeight, height >> currentMip);

        size_t mipDataSize = 0;
        returnCode         = tsncLatentSurfaceGetDataSizeForMipLevel(latentSurface, currentMip, &mipDataSize);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(mipDataSize, ((mipWidth + (TSNC_BC1_BLOCK_WIDTH - 1)) / TSNC_BC1_BLOCK_WIDTH) * ((mipHeight + (TSNC_BC1_BLOCK_HEIGHT - 1)) / TSNC_BC1_BLOCK_HEIGHT) * TSNC_BC1_BLOCK_BYTES);

        void* mipData = nullptr;
        returnCode    = tsncLatentSurfaceGetDataForMipLevel(latentSurface, currentMip, &mipData);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_NE(mipData, nullptr);

        mipSizeSum += mipDataSize;
    }

    EXPECT_EQ(mipSizeSum, dataSize);
}

TEST_F(TestTsncShared, LatentSurface3Properties)
{
    FILE*       file;
    const char* path = TEST_DATA_DIR "test1.tsnc";
    fopen_s(&file, path, "rb");
    fseek(file, 0, SEEK_END);
    int64_t bufferSize = ftell(file);
    if (bufferSize < 0)
        return;

    fseek(file, 0, SEEK_SET);
    void* buffer = malloc(bufferSize);
    fread_s(buffer, bufferSize, bufferSize, 1, file);

    TsncReturnCode    returnCode = TSNC_OK;
    TsncTextureBundle textureBundle;
    returnCode = tsncTextureBundleCreateFromBuffer(buffer, bufferSize, &textureBundle);
    EXPECT_EQ(returnCode, TSNC_OK);

    uint32_t latentCount = 0;
    returnCode           = tsncTextureBundleGetLatentCount(&textureBundle, &latentCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(latentCount, 4);

    TsncValueFormat valueFormat;
    returnCode = tsncTextureBundleGetNetworkFormat(&textureBundle, &valueFormat);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(valueFormat, TSNC_VALUE_FORMAT_FLOAT16);

    uint32_t layerCount = 0;
    returnCode          = tsncTextureBundleGetNetworkLayerCount(&textureBundle, &layerCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(layerCount, 3);

    /**********************/
    /* Latent Surface 3 Properties */
    /**********************/
    TsncLatentSurface* latentSurface = NULL;
    returnCode                       = tsncTextureBundleGetLatentSurfaceAtIndex(&m_textureBundle, 3, &latentSurface);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_NE(latentSurface, nullptr);

    uint32_t width = 0;
    returnCode     = tsncLatentSurfaceGetWidth(latentSurface, &width);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(width, 2048);

    uint32_t height = 0;
    returnCode      = tsncLatentSurfaceGetHeight(latentSurface, &height);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(height, 2048);

    TsncTextureFormat format;
    returnCode = tsncLatentSurfaceGetFormat(latentSurface, &format);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(format, TSNC_TEXTURE_FORMAT_BC1);

    size_t dataSize = 0;
    returnCode      = tsncLatentSurfaceGetDataSize(latentSurface, &dataSize);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(dataSize, 2796216);

    void* data = nullptr;
    returnCode = tsncLatentSurfaceGetData(latentSurface, &data);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_NE(data, nullptr);

    TsncFloat16 firstValue = ((TsncFloat16*)data)[0];
    EXPECT_EQ(firstValue, 64881);

    TsncFloat16 lastByte = ((TsncFloat16*)data)[(dataSize / sizeof(TsncFloat16)) - 1];
    EXPECT_EQ(lastByte, 33029);

    uint32_t mipCount = 0;
    returnCode        = tsncLatentSurfaceGetMipCount(latentSurface, &mipCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(mipCount, 12);

    size_t mipSizeSum = 0;

    for (uint32_t currentMip = 0; currentMip < mipCount; ++currentMip)
    {
        uint32_t mipWidth  = 0;
        uint32_t mipHeight = 0;
        returnCode         = tsncGetMipDimensionsForMipLevel(latentSurface, currentMip, &mipWidth, &mipHeight);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(mipWidth, width >> currentMip);
        EXPECT_EQ(mipHeight, height >> currentMip);

        size_t mipDataSize = 0;
        returnCode         = tsncLatentSurfaceGetDataSizeForMipLevel(latentSurface, currentMip, &mipDataSize);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(mipDataSize, ((mipWidth + (TSNC_BC1_BLOCK_WIDTH - 1)) / TSNC_BC1_BLOCK_WIDTH) * ((mipHeight + (TSNC_BC1_BLOCK_HEIGHT - 1)) / TSNC_BC1_BLOCK_HEIGHT) * TSNC_BC1_BLOCK_BYTES);

        void* mipData = nullptr;
        returnCode    = tsncLatentSurfaceGetDataForMipLevel(latentSurface, currentMip, &mipData);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_NE(mipData, nullptr);

        mipSizeSum += mipDataSize;
    }

    EXPECT_EQ(mipSizeSum, dataSize);
}

TEST_F(TestTsncShared, LatentSurface0RectilinearTiles)
{
    TsncReturnCode returnCode = TSNC_OK;

    /**********************/
    /* Latent Surface 0 Properties */
    /**********************/
    TsncLatentSurface* latentSurface = NULL;
    returnCode                       = tsncTextureBundleGetLatentSurfaceAtIndex(&m_textureBundle, 0, &latentSurface);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_NE(latentSurface, nullptr);

    uint32_t width = 0;
    returnCode     = tsncLatentSurfaceGetWidth(latentSurface, &width);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(width, 4096);

    uint32_t height = 0;
    returnCode      = tsncLatentSurfaceGetHeight(latentSurface, &height);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(height, 4096);

    TsncTextureFormat format;
    returnCode = tsncLatentSurfaceGetFormat(latentSurface, &format);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(format, TSNC_TEXTURE_FORMAT_BC1);

    size_t dataSize = 0;
    returnCode      = tsncLatentSurfaceGetDataSize(latentSurface, &dataSize);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(dataSize, 11184824);

    void* data = nullptr;
    returnCode = tsncLatentSurfaceGetData(latentSurface, &data);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_NE(data, nullptr);

    uint32_t mipCount = 0;
    returnCode        = tsncLatentSurfaceGetMipCount(latentSurface, &mipCount);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(mipCount, 13);

    size_t mipSizeSum = 0;

    for (uint32_t currentMip = 0; currentMip < mipCount; ++currentMip)
    {
        uint32_t mipWidth  = 0;
        uint32_t mipHeight = 0;
        returnCode         = tsncGetMipDimensionsForMipLevel(latentSurface, currentMip, &mipWidth, &mipHeight);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(mipWidth, width >> currentMip);
        EXPECT_EQ(mipHeight, height >> currentMip);

        size_t mipDataSize = 0;
        returnCode         = tsncLatentSurfaceGetDataSizeForMipLevel(latentSurface, currentMip, &mipDataSize);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(mipDataSize, ((mipWidth + (TSNC_BC1_BLOCK_WIDTH - 1)) / TSNC_BC1_BLOCK_WIDTH) * ((mipHeight + (TSNC_BC1_BLOCK_HEIGHT - 1)) / TSNC_BC1_BLOCK_HEIGHT) * TSNC_BC1_BLOCK_BYTES);

        void* mipData = nullptr;
        returnCode    = tsncLatentSurfaceGetDataForMipLevel(latentSurface, currentMip, &mipData);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_NE(mipData, nullptr);

        TsncRectangle inRect;
        TsncRectangle outRect;
        size_t        dataSize = 0;
        void*         rectData = nullptr;

        inRect.x   = 0;
        inRect.y   = 0;
        inRect.w   = 0;
        inRect.h   = 0;
        returnCode = tsncLatentSurfaceGetRectilinearTileRectForMipLevel(latentSurface, currentMip, &inRect, &outRect);
        EXPECT_EQ(returnCode, TSNC_ERROR_INVALID_ARGUMENT);

        returnCode = tsncLatentSurfaceGetDataSizeForRectilinearTileForMipLevel(latentSurface, currentMip, &inRect, &dataSize);
        EXPECT_EQ(returnCode, TSNC_ERROR_INVALID_ARGUMENT);
        EXPECT_EQ(dataSize, 0);

        returnCode = tsncLatentSurfaceGetRectilinearTileForMipLevel(latentSurface, currentMip, &inRect, &rectData);
        EXPECT_EQ(returnCode, TSNC_ERROR_INVALID_ARGUMENT);
        EXPECT_EQ(rectData, nullptr);

        inRect.x   = mipWidth;
        inRect.y   = mipHeight;
        inRect.w   = 1;
        inRect.h   = 1;
        returnCode = tsncLatentSurfaceGetRectilinearTileRectForMipLevel(latentSurface, currentMip, &inRect, &outRect);
        EXPECT_EQ(returnCode, TSNC_ERROR_OUT_OF_BOUNDS);

        returnCode = tsncLatentSurfaceGetDataSizeForRectilinearTileForMipLevel(latentSurface, currentMip, &inRect, &dataSize);
        EXPECT_EQ(returnCode, TSNC_ERROR_OUT_OF_BOUNDS);
        EXPECT_EQ(dataSize, 0);

        returnCode = tsncLatentSurfaceGetRectilinearTileForMipLevel(latentSurface, currentMip, &inRect, &rectData);
        EXPECT_EQ(returnCode, TSNC_ERROR_OUT_OF_BOUNDS);
        EXPECT_EQ(rectData, nullptr);

        inRect.x   = 0;
        inRect.y   = 0;
        inRect.w   = mipWidth;
        inRect.h   = mipHeight;
        returnCode = tsncLatentSurfaceGetRectilinearTileRectForMipLevel(latentSurface, currentMip, &inRect, &outRect);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(TSNC_ALIGN_DOWN(inRect.x, TSNC_BC1_BLOCK_WIDTH), outRect.x);
        EXPECT_EQ(TSNC_ALIGN_DOWN(inRect.y, TSNC_BC1_BLOCK_HEIGHT), outRect.y);
        EXPECT_EQ(TSNC_MIN(TSNC_ALIGN_UP(inRect.x + inRect.w, TSNC_BC1_BLOCK_WIDTH), mipWidth) - TSNC_ALIGN_DOWN(inRect.x, TSNC_BC1_BLOCK_WIDTH), outRect.w);
        EXPECT_EQ(TSNC_MIN(TSNC_ALIGN_UP(inRect.y + inRect.h, TSNC_BC1_BLOCK_HEIGHT), mipHeight) - TSNC_ALIGN_DOWN(inRect.y, TSNC_BC1_BLOCK_HEIGHT), outRect.h);

        returnCode = tsncLatentSurfaceGetDataSizeForRectilinearTileForMipLevel(latentSurface, currentMip, &inRect, &dataSize);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(TSNC_MAX(1u, (outRect.w / TSNC_BC1_BLOCK_WIDTH)) * TSNC_MAX(1u, (outRect.h / TSNC_BC1_BLOCK_HEIGHT)) * TSNC_BC1_BLOCK_BYTES, dataSize);

        rectData   = malloc(dataSize);
        returnCode = tsncLatentSurfaceGetRectilinearTileForMipLevel(latentSurface, currentMip, &inRect, &rectData);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(memcmp(rectData, mipData, dataSize), 0);

        free(rectData);

        inRect.x   = mipWidth / 2;
        inRect.y   = mipHeight / 2;
        inRect.w   = mipWidth;
        inRect.h   = mipHeight;
        returnCode = tsncLatentSurfaceGetRectilinearTileRectForMipLevel(latentSurface, currentMip, &inRect, &outRect);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(TSNC_ALIGN_DOWN(inRect.x, TSNC_BC1_BLOCK_WIDTH), outRect.x);
        EXPECT_EQ(TSNC_ALIGN_DOWN(inRect.y, TSNC_BC1_BLOCK_HEIGHT), outRect.y);
        EXPECT_EQ(TSNC_MIN(TSNC_ALIGN_UP(inRect.x + inRect.w, TSNC_BC1_BLOCK_WIDTH), mipWidth) - TSNC_ALIGN_DOWN(inRect.x, TSNC_BC1_BLOCK_WIDTH), outRect.w);
        EXPECT_EQ(TSNC_MIN(TSNC_ALIGN_UP(inRect.y + inRect.h, TSNC_BC1_BLOCK_HEIGHT), mipHeight) - TSNC_ALIGN_DOWN(inRect.y, TSNC_BC1_BLOCK_HEIGHT), outRect.h);

        returnCode = tsncLatentSurfaceGetDataSizeForRectilinearTileForMipLevel(latentSurface, currentMip, &inRect, &dataSize);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(TSNC_MAX(1u, (outRect.w / TSNC_BC1_BLOCK_WIDTH)) * TSNC_MAX(1u, (outRect.h / TSNC_BC1_BLOCK_HEIGHT)) * TSNC_BC1_BLOCK_BYTES, dataSize);

        rectData   = malloc(dataSize);
        returnCode = tsncLatentSurfaceGetRectilinearTileForMipLevel(latentSurface, currentMip, &inRect, &rectData);
        EXPECT_EQ(returnCode, TSNC_OK);

        const uint32_t blocksX          = TSNC_MAX(1u, outRect.w / TSNC_BC1_BLOCK_WIDTH);
        const uint32_t blocksY          = TSNC_MAX(1u, outRect.h / TSNC_BC1_BLOCK_HEIGHT);
        const uint32_t mipWidthInBlocks = mipWidth / TSNC_BC1_BLOCK_WIDTH;
        const size_t   srcRowStride     = mipWidthInBlocks * TSNC_BC1_BLOCK_BYTES;
        const size_t   dstRowStride     = blocksX * TSNC_BC1_BLOCK_BYTES;

        const uint8_t* rectStart = (const uint8_t*)mipData + ((outRect.y / TSNC_BC1_BLOCK_HEIGHT) * mipWidthInBlocks + (outRect.x / TSNC_BC1_BLOCK_WIDTH)) * TSNC_BC1_BLOCK_BYTES;
        const uint8_t* rectEnd   = rectStart + ((blocksY - 1) * srcRowStride) + dstRowStride - 1;

        EXPECT_EQ(*((uint8_t*)rectData), *rectStart);
        EXPECT_EQ(*((uint8_t*)rectData + dataSize - 1), *rectEnd);

        free(rectData);

        mipSizeSum += mipDataSize;
    }

    EXPECT_EQ(mipSizeSum, dataSize);
}

TEST_F(TestTsncShared, SerializerUInt8)
{
    TsncReturnCode   returnCode = TSNC_OK;
    TsncMemoryBuffer memoryBuffer;

    void*              baseAddr;
    constexpr uint32_t valueCount = 5;
    uint8_t            buffer[valueCount]{0, 1, 2, 3, 4};
    uint8_t            val;
    size_t             offset;

    returnCode = tsncMemoryBufferInitialize(&memoryBuffer, buffer, sizeof(uint8_t) * valueCount);
    EXPECT_EQ(returnCode, TSNC_OK);

    returnCode = tsncMemoryBufferGetBaseAddress(&memoryBuffer, &baseAddr);
    EXPECT_EQ(returnCode, TSNC_OK);

    for (uint32_t i = 0; i < valueCount; ++i)
    {
        returnCode = tsncMemoryBufferGetOffset(&memoryBuffer, &offset);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(offset, i * sizeof(uint8_t));

        returnCode = tsncMemoryBufferReadUInt8(&memoryBuffer, &val);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(val, buffer[i]);

        offset     = i * sizeof(uint8_t);
        returnCode = tsncMemoryBufferSetOffset(&memoryBuffer, offset);
        EXPECT_EQ(returnCode, TSNC_OK);

        returnCode = tsncMemoryBufferWriteUInt8(&memoryBuffer, 9);
        EXPECT_EQ(returnCode, TSNC_OK);

        offset     = i * sizeof(uint8_t);
        returnCode = tsncMemoryBufferSetOffset(&memoryBuffer, offset);
        EXPECT_EQ(returnCode, TSNC_OK);

        returnCode = tsncMemoryBufferReadUInt8(&memoryBuffer, &val);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(val, 9);
    }

    returnCode = tsncMemoryBufferReset(&memoryBuffer);
    EXPECT_EQ(returnCode, TSNC_OK);

    returnCode = tsncMemoryBufferGetOffset(&memoryBuffer, &offset);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(offset, 0);
}

TEST_F(TestTsncShared, SerializerUInt32)
{
    TsncReturnCode   returnCode = TSNC_OK;
    TsncMemoryBuffer memoryBuffer;

    void*              baseAddr;
    constexpr uint32_t valueCount = 5;
    uint32_t           buffer[valueCount]{0, 1, 2, 3, 4};
    uint32_t           val;
    size_t             offset;

    returnCode = tsncMemoryBufferInitialize(&memoryBuffer, buffer, sizeof(uint32_t) * valueCount);
    EXPECT_EQ(returnCode, TSNC_OK);

    returnCode = tsncMemoryBufferGetBaseAddress(&memoryBuffer, &baseAddr);
    EXPECT_EQ(returnCode, TSNC_OK);

    for (uint32_t i = 0; i < valueCount; ++i)
    {
        returnCode = tsncMemoryBufferGetOffset(&memoryBuffer, &offset);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(offset, i * sizeof(uint32_t));

        returnCode = tsncMemoryBufferReadUInt32(&memoryBuffer, &val);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(val, buffer[i]);

        offset     = i * sizeof(uint32_t);
        returnCode = tsncMemoryBufferSetOffset(&memoryBuffer, offset);
        EXPECT_EQ(returnCode, TSNC_OK);

        returnCode = tsncMemoryBufferWriteUInt32(&memoryBuffer, 9);
        EXPECT_EQ(returnCode, TSNC_OK);

        offset     = i * sizeof(uint32_t);
        returnCode = tsncMemoryBufferSetOffset(&memoryBuffer, offset);
        EXPECT_EQ(returnCode, TSNC_OK);

        returnCode = tsncMemoryBufferReadUInt32(&memoryBuffer, &val);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(val, 9);
    }

    returnCode = tsncMemoryBufferReset(&memoryBuffer);
    EXPECT_EQ(returnCode, TSNC_OK);

    returnCode = tsncMemoryBufferGetOffset(&memoryBuffer, &offset);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(offset, 0);
}

TEST_F(TestTsncShared, SerializerUInt64)
{
    TsncReturnCode   returnCode = TSNC_OK;
    TsncMemoryBuffer memoryBuffer;

    void*              baseAddr;
    constexpr uint32_t valueCount = 5;
    uint64_t           buffer[valueCount]{0, 1, 2, 3, 4};
    uint64_t           val;
    size_t             offset;

    returnCode = tsncMemoryBufferInitialize(&memoryBuffer, buffer, sizeof(uint64_t) * valueCount);
    EXPECT_EQ(returnCode, TSNC_OK);

    returnCode = tsncMemoryBufferGetBaseAddress(&memoryBuffer, &baseAddr);
    EXPECT_EQ(returnCode, TSNC_OK);

    for (uint32_t i = 0; i < valueCount; ++i)
    {
        returnCode = tsncMemoryBufferGetOffset(&memoryBuffer, &offset);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(offset, i * sizeof(uint64_t));

        returnCode = tsncMemoryBufferReadUInt64(&memoryBuffer, &val);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(val, buffer[i]);

        offset     = i * sizeof(uint64_t);
        returnCode = tsncMemoryBufferSetOffset(&memoryBuffer, offset);
        EXPECT_EQ(returnCode, TSNC_OK);

        returnCode = tsncMemoryBufferWriteUInt64(&memoryBuffer, 9);
        EXPECT_EQ(returnCode, TSNC_OK);

        offset     = i * sizeof(uint64_t);
        returnCode = tsncMemoryBufferSetOffset(&memoryBuffer, offset);
        EXPECT_EQ(returnCode, TSNC_OK);

        returnCode = tsncMemoryBufferReadUInt64(&memoryBuffer, &val);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(val, 9);
    }

    returnCode = tsncMemoryBufferReset(&memoryBuffer);
    EXPECT_EQ(returnCode, TSNC_OK);

    returnCode = tsncMemoryBufferGetOffset(&memoryBuffer, &offset);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(offset, 0);
}

TEST_F(TestTsncShared, SerializerFloat32)
{
    TsncReturnCode   returnCode = TSNC_OK;
    TsncMemoryBuffer memoryBuffer;

    void*              baseAddr;
    constexpr uint32_t valueCount = 5;
    float              buffer[valueCount]{0.1f, 0.2f, 0.3f, 0.4f, 0.5f};
    float              val;
    size_t             offset;

    returnCode = tsncMemoryBufferInitialize(&memoryBuffer, buffer, sizeof(float) * valueCount);
    EXPECT_EQ(returnCode, TSNC_OK);

    returnCode = tsncMemoryBufferGetBaseAddress(&memoryBuffer, &baseAddr);
    EXPECT_EQ(returnCode, TSNC_OK);

    for (uint32_t i = 0; i < valueCount; ++i)
    {
        returnCode = tsncMemoryBufferGetOffset(&memoryBuffer, &offset);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(offset, i * sizeof(float));

        returnCode = tsncMemoryBufferReadFloat32(&memoryBuffer, &val);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(val, buffer[i]);

        offset     = i * sizeof(float);
        returnCode = tsncMemoryBufferSetOffset(&memoryBuffer, offset);
        EXPECT_EQ(returnCode, TSNC_OK);

        returnCode = tsncMemoryBufferWriteFloat32(&memoryBuffer, 0.9f);
        EXPECT_EQ(returnCode, TSNC_OK);

        offset     = i * sizeof(float);
        returnCode = tsncMemoryBufferSetOffset(&memoryBuffer, offset);
        EXPECT_EQ(returnCode, TSNC_OK);

        returnCode = tsncMemoryBufferReadFloat32(&memoryBuffer, &val);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(val, 0.9f);
    }

    returnCode = tsncMemoryBufferReset(&memoryBuffer);
    EXPECT_EQ(returnCode, TSNC_OK);

    returnCode = tsncMemoryBufferGetOffset(&memoryBuffer, &offset);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(offset, 0);
}

TEST_F(TestTsncShared, SerializerWriteBytes)
{
    TsncReturnCode   returnCode = TSNC_OK;
    TsncMemoryBuffer memoryBuffer;

    void*              baseAddr;
    constexpr uint32_t valueCount = 5;
    uint8_t            dstBuffer[valueCount]{0, 1, 2, 3, 4};
    uint8_t            srcBuffer[valueCount]{9, 9, 9, 9, 9};
    uint8_t            val;
    size_t             offset;

    returnCode = tsncMemoryBufferInitialize(&memoryBuffer, dstBuffer, sizeof(uint8_t) * valueCount);
    EXPECT_EQ(returnCode, TSNC_OK);

    returnCode = tsncMemoryBufferGetBaseAddress(&memoryBuffer, &baseAddr);
    EXPECT_EQ(returnCode, TSNC_OK);

    returnCode = tsncMemoryBufferWriteBytes(&memoryBuffer, srcBuffer, sizeof(uint8_t) * valueCount);
    EXPECT_EQ(returnCode, TSNC_OK);

    returnCode = tsncMemoryBufferReset(&memoryBuffer);
    EXPECT_EQ(returnCode, TSNC_OK);

    for (uint32_t i = 0; i < valueCount; ++i)
    {
        returnCode = tsncMemoryBufferGetOffset(&memoryBuffer, &offset);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(offset, i * sizeof(uint8_t));

        returnCode = tsncMemoryBufferReadUInt8(&memoryBuffer, &val);
        EXPECT_EQ(returnCode, TSNC_OK);
        EXPECT_EQ(val, srcBuffer[i]);
    }
}

TEST_F(TestTsncShared, TextureBundleSerializer)
{
    TsncTextureBundle textureBundle;
    TsncReturnCode    returnCode = tsncTextureBundleCreateFromBuffer(m_fileBuffer, m_fileBufferSize, &textureBundle);
    EXPECT_EQ(returnCode, TSNC_OK);

    size_t   requiredSize = 0;
    returnCode            = tsncTextureBundleGetBufferSize(&textureBundle, &requiredSize);
    EXPECT_EQ(returnCode, TSNC_OK);
    EXPECT_EQ(requiredSize, m_fileBufferSize);

    std::unique_ptr<void, decltype(&free)> serializeBuffer(malloc(requiredSize), &free);
    ASSERT_NE(serializeBuffer, nullptr);

    returnCode = tsncTextureBundleSerializeToBuffer(&textureBundle, serializeBuffer.get(), requiredSize);
    EXPECT_EQ(returnCode, TSNC_OK);

    // Check the serialized data byte for byte.
    const uint8_t* srcBuffer = (const uint8_t*)m_fileBuffer;
    const uint8_t* dstBuffer = (const uint8_t*)serializeBuffer.get();
    for (uint32_t currentByteIndex = 0; currentByteIndex < requiredSize; ++currentByteIndex)
    {
        EXPECT_EQ(srcBuffer[currentByteIndex], dstBuffer[currentByteIndex]);
    }
}

TEST_F(TestTsncShared, MipPyramidProgressMatchesDefaultGenerator)
{
    uint8_t sourcePixels[8 * 8 * 3];
    for (uint32_t valueIndex = 0; valueIndex < TSNC_ARRAY_ELEMENT_COUNT(sourcePixels); ++valueIndex)
        sourcePixels[valueIndex] = (uint8_t)valueIndex;

    TsncMipPyramidGeneratorSource source = {};
    source.imageData                     = sourcePixels;
    source.imageDataSize                 = sizeof(sourcePixels);
    source.width                         = 8;
    source.height                        = 8;
    source.pixelFormat                   = TSNC_PIXEL_FORMAT_RGB8_UNORM;
    source.mipLevel                      = 0;

    const uint32_t mipLevelCount = tsncTextureGetMaximumMipLevelsForResolution(source.width, source.height);
    size_t         totalSize     = 0;
    ASSERT_EQ(tsncMipPyramidGetTotalSize(&source, mipLevelCount, &totalSize), TSNC_OK);

    const size_t baseMipSize     = sizeof(sourcePixels);
    const size_t destinationSize = totalSize - baseMipSize;
    void*        expectedData    = malloc(destinationSize);
    void*        progressData    = malloc(destinationSize);
    ASSERT_NE(expectedData, nullptr);
    ASSERT_NE(progressData, nullptr);

    TsncMipPyramidGeneratorDestination expectedDestination = {expectedData, destinationSize};
    TsncMipPyramidGeneratorDestination progressDestination = {progressData, destinationSize};
    TsncMipPyramidDescription          expectedDescription = {};
    TsncMipPyramidDescription          progressDescription = {};

    ASSERT_EQ(tsncMipPyramidGenerator(&source, &expectedDestination, TSNC_PREFILTER_GAUSSIAN, TSNC_MIP_GENERATION_RECURSIVE, 1, mipLevelCount - 1, &expectedDescription), TSNC_OK);

    MipProgressContext progressContext = {};
    ASSERT_EQ(tsncMipPyramidGeneratorWithProgress(&source, &progressDestination, TSNC_PREFILTER_GAUSSIAN, TSNC_MIP_GENERATION_RECURSIVE, 1, mipLevelCount - 1, &progressDescription, recordMipProgress, &progressContext),
              TSNC_OK);

    EXPECT_EQ(progressContext.callbackCount, mipLevelCount - 1);
    EXPECT_EQ(progressContext.totalMipLevelCount, mipLevelCount - 1);
    for (uint32_t callbackIndex = 0; callbackIndex < progressContext.callbackCount; ++callbackIndex)
        EXPECT_EQ(progressContext.completedMipLevelCounts[callbackIndex], callbackIndex + 1);

    EXPECT_EQ(memcmp(expectedData, progressData, destinationSize), 0);
    EXPECT_EQ(memcmp(&expectedDescription, &progressDescription, sizeof(TsncMipPyramidDescription)), 0);

    free(progressData);
    free(expectedData);
}