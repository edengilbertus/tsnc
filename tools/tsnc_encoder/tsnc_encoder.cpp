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

#include "tsnc_encoder_input.h"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <host/tsnc_compress/tsnc_compress.h>
#include <host/tsnc_compress/tsnc_compress_session.h>
#include <host/tsnc_compress/tsnc_quality.h>
#include <host/tsnc_decompress/tsnc_decompress.h>
#include <host/tsnc_shared/tsnc_assert.h>
#include <host/tsnc_shared/tsnc_error.h>
#include <host/tsnc_shared/tsnc_prefilter.h>
#include <host/tsnc_shared/tsnc_texture.h>
#include <host/tsnc_shared/tsnc_texture_bundle.h>
#include <host/tsnc_shared/tsnc_types.h>
#include <host/tsnc_shared/tsnc_util.h>
#define STB_IMAGE_IMPLEMENTATION
#include <stb_image/stb_image.h>
#include <tsnc_cli_logger.h>
#include <tsnc_command_line.h>
#include <tsnc_timer.h>

#ifdef _WIN32
#    pragma comment(lib, "d3d12.lib")
#    pragma comment(lib, "dxgi.lib")
#endif

// Comment this in to use the debug device.
// #define USE_DEBUG_DEVICE (1)

#define STBIW_ASSERT(x) TSNC_ASSERT(x)
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <ctype.h>
#include <stb_image/stb_image_write.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#    include <direct.h>
#    define TSNC_MKDIR(path) _mkdir(path)
#    define TSNC_ISDIR(mode) ((mode) & _S_IFDIR)
#    define TSNC_PATH_SEPARATOR "\\"
#else
#    include <unistd.h>
#    define TSNC_MKDIR(path) mkdir(path, 0755)
#    define TSNC_ISDIR(mode) S_ISDIR(mode)
#    define TSNC_PATH_SEPARATOR "/"
#endif

static void setErrorMessage(char* errorMessage, size_t errorMessageCapacity, const char* format, ...)
{
    if (!errorMessage || errorMessageCapacity == 0)
        return;

    va_list arguments;
    va_start(arguments, format);
    vsnprintf(errorMessage, errorMessageCapacity, format, arguments);
    va_end(arguments);
    errorMessage[errorMessageCapacity - 1] = '\0';
}

static void clearErrorMessage(char* errorMessage, size_t errorMessageCapacity)
{
    if (errorMessage && errorMessageCapacity > 0)
        errorMessage[0] = '\0';
}

int32_t encoderInputGetDesiredImageChannelCount(const char* path)
{
    if (!path)
        return STBI_default;

    int32_t width;
    int32_t height;
    int32_t sourceChannelCount;
    if (!stbi_info(path, &width, &height, &sourceChannelCount))
        return STBI_default;

    return sourceChannelCount == STBI_rgb_alpha ? STBI_rgb : STBI_default;
}

bool encoderInputDimensionsAreSupported(int32_t width, int32_t height)
{
    return width > 0 && height > 0 && width <= TSNC_TEXTURE_MAX_WIDTH && height <= TSNC_TEXTURE_MAX_HEIGHT && (width % 4) == 0 && (height % 4) == 0;
}

TsncReturnCode encoderInputAddBasePath(EncoderInputPathSet* pathSet, const char* path, char* errorMessage, size_t errorMessageCapacity)
{
    TSNC_RETURN_ON_ERROR(pathSet, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(path, TSNC_ERROR_NULL_POINTER);
    clearErrorMessage(errorMessage, errorMessageCapacity);

    if (pathSet->inputCount >= TSNC_COMPRESSION_MAX_INPUT_IMAGES)
    {
        setErrorMessage(errorMessage, errorMessageCapacity, "No more than %u input images may be supplied.", TSNC_COMPRESSION_MAX_INPUT_IMAGES);
        return TSNC_ERROR_OUT_OF_BOUNDS;
    }

    pathSet->paths[pathSet->inputCount][0] = path;
    pathSet->inputCount++;
    return TSNC_OK;
}

TsncReturnCode encoderInputAddMipPath(EncoderInputPathSet* pathSet, int32_t inputIndex, int32_t mipLevel, const char* path, char* errorMessage, size_t errorMessageCapacity)
{
    TSNC_RETURN_ON_ERROR(pathSet, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(path, TSNC_ERROR_NULL_POINTER);
    clearErrorMessage(errorMessage, errorMessageCapacity);

    if (inputIndex < 0 || inputIndex >= TSNC_COMPRESSION_MAX_INPUT_IMAGES)
    {
        setErrorMessage(errorMessage, errorMessageCapacity, "Input mip index %d must be between 0 and %u.", inputIndex, TSNC_COMPRESSION_MAX_INPUT_IMAGES - 1);
        return TSNC_ERROR_OUT_OF_BOUNDS;
    }
    if (mipLevel <= 0 || mipLevel >= TSNC_TEXTURE_MAX_MIP_LEVELS)
    {
        setErrorMessage(errorMessage, errorMessageCapacity, "Input mip level %d must be between 1 and %u; mip 0 is supplied with --input.", mipLevel, TSNC_TEXTURE_MAX_MIP_LEVELS - 1);
        return TSNC_ERROR_OUT_OF_BOUNDS;
    }
    if (pathSet->paths[inputIndex][mipLevel])
    {
        setErrorMessage(errorMessage, errorMessageCapacity, "Input %d already has a path for mip level %d.", inputIndex, mipLevel);
        return TSNC_ERROR_DUPLICATE_COMMAND;
    }

    pathSet->paths[inputIndex][mipLevel] = path;
    return TSNC_OK;
}

bool encoderInputHasMipPaths(const EncoderInputPathSet* pathSet)
{
    if (!pathSet)
        return false;

    for (uint32_t inputIndex = 0; inputIndex < TSNC_COMPRESSION_MAX_INPUT_IMAGES; ++inputIndex)
    {
        for (uint32_t mipLevel = 1; mipLevel < TSNC_TEXTURE_MAX_MIP_LEVELS; ++mipLevel)
        {
            if (pathSet->paths[inputIndex][mipLevel])
                return true;
        }
    }
    return false;
}

uint32_t encoderInputGetMipCount(const EncoderInputPathSet* pathSet, uint32_t inputIndex)
{
    if (!pathSet || inputIndex >= pathSet->inputCount)
        return 0;

    uint32_t mipCount = 1;
    while (mipCount < TSNC_TEXTURE_MAX_MIP_LEVELS && pathSet->paths[inputIndex][mipCount])
        mipCount++;
    return mipCount;
}

TsncReturnCode encoderInputValidatePathSet(const EncoderInputPathSet* pathSet, bool generateMipChain, char* errorMessage, size_t errorMessageCapacity)
{
    TSNC_RETURN_ON_ERROR(pathSet, TSNC_ERROR_NULL_POINTER);
    clearErrorMessage(errorMessage, errorMessageCapacity);

    const bool hasMipPaths = encoderInputHasMipPaths(pathSet);
    if (generateMipChain && hasMipPaths)
    {
        setErrorMessage(errorMessage, errorMessageCapacity, "--input-mip and --generate-mip-chain are mutually exclusive.");
        return TSNC_ERROR_INVALID_ARGUMENT;
    }

    for (uint32_t inputIndex = pathSet->inputCount; inputIndex < TSNC_COMPRESSION_MAX_INPUT_IMAGES; ++inputIndex)
    {
        for (uint32_t mipLevel = 1; mipLevel < TSNC_TEXTURE_MAX_MIP_LEVELS; ++mipLevel)
        {
            if (pathSet->paths[inputIndex][mipLevel])
            {
                setErrorMessage(errorMessage, errorMessageCapacity, "Input mip references input index %u, but only %u input images were supplied.", inputIndex, pathSet->inputCount);
                return TSNC_ERROR_INVALID_ARGUMENT;
            }
        }
    }

    uint32_t expectedMipCount = 0;
    for (uint32_t inputIndex = 0; inputIndex < pathSet->inputCount; ++inputIndex)
    {
        uint32_t mipCount = 1;
        for (uint32_t mipLevel = 1; mipLevel < TSNC_TEXTURE_MAX_MIP_LEVELS; ++mipLevel)
        {
            if (!pathSet->paths[inputIndex][mipLevel])
                continue;
            if (mipLevel != mipCount)
            {
                setErrorMessage(errorMessage, errorMessageCapacity, "Input %u supplies mip level %u but is missing mip level %u.", inputIndex, mipLevel, mipCount);
                return TSNC_ERROR_INVALID_ARGUMENT;
            }
            mipCount++;
        }

        if (inputIndex == 0)
            expectedMipCount = mipCount;
        else if (mipCount != expectedMipCount)
        {
            setErrorMessage(errorMessage, errorMessageCapacity, "Input %u supplies %u mip levels; every input must supply %u.", inputIndex, mipCount, expectedMipCount);
            return TSNC_ERROR_INVALID_ARGUMENT;
        }
    }

    return TSNC_OK;
}

void encoderInputReleaseTextureCollection(TsncCompressTextureCollection* textures)
{
    if (!textures)
        return;

    for (uint32_t inputIndex = 0; inputIndex < textures->textureCount; ++inputIndex)
        free((void*)textures->textures[inputIndex].data);
    memset(textures, 0, sizeof(*textures));
}

static TsncReturnCode loadTexture(const EncoderInputPathSet* pathSet, uint32_t inputIndex, TsncCompressTexture* outTexture, char* errorMessage, size_t errorMessageCapacity)
{
    const uint32_t mipCount = encoderInputGetMipCount(pathSet, inputIndex);
    int32_t        baseWidth;
    int32_t        baseHeight;
    int32_t        baseSourceChannelCount;
    if (!stbi_info(pathSet->paths[inputIndex][0], &baseWidth, &baseHeight, &baseSourceChannelCount))
    {
        setErrorMessage(errorMessage, errorMessageCapacity, "Could not inspect input %u mip 0: %s.", inputIndex, pathSet->paths[inputIndex][0]);
        return TSNC_ERROR_FILE_NOT_FOUND;
    }
    const int32_t baseDesiredChannelCount = encoderInputGetDesiredImageChannelCount(pathSet->paths[inputIndex][0]);
    const int32_t baseChannelCount        = baseDesiredChannelCount ? baseDesiredChannelCount : baseSourceChannelCount;
    if (!encoderInputDimensionsAreSupported(baseWidth, baseHeight))
    {
        setErrorMessage(errorMessage, errorMessageCapacity, "Input %u mip 0 has unsupported dimensions %dx%d.", inputIndex, baseWidth, baseHeight);
        return TSNC_ERROR_INVALID_ARGUMENT;
    }
    if (baseChannelCount <= 0 || baseChannelCount > TSNC_COMPRESSION_MAX_CHANNELS_PER_INPUT_IMAGE)
    {
        setErrorMessage(errorMessage, errorMessageCapacity, "Input %u mip 0 has unsupported channel count %d.", inputIndex, baseChannelCount);
        return TSNC_ERROR_INVALID_ARGUMENT;
    }

    const uint32_t maximumMipCount = tsncTextureGetMaximumMipLevelsForResolution((uint32_t)baseWidth, (uint32_t)baseHeight);
    if (mipCount > maximumMipCount)
    {
        setErrorMessage(errorMessage, errorMessageCapacity, "Input %u supplies %u mip levels, but %dx%d supports at most %u.", inputIndex, mipCount, baseWidth, baseHeight, maximumMipCount);
        return TSNC_ERROR_OUT_OF_BOUNDS;
    }

    size_t totalSize = 0;
    for (uint32_t mipLevel = 0; mipLevel < mipCount; ++mipLevel)
    {
        int32_t width;
        int32_t height;
        int32_t sourceChannelCount;
        if (!stbi_info(pathSet->paths[inputIndex][mipLevel], &width, &height, &sourceChannelCount))
        {
            setErrorMessage(errorMessage, errorMessageCapacity, "Could not inspect input %u mip %u: %s.", inputIndex, mipLevel, pathSet->paths[inputIndex][mipLevel]);
            return TSNC_ERROR_FILE_NOT_FOUND;
        }
        const int32_t desiredChannelCount = encoderInputGetDesiredImageChannelCount(pathSet->paths[inputIndex][mipLevel]);
        const int32_t channelCount        = desiredChannelCount ? desiredChannelCount : sourceChannelCount;

        const uint32_t expectedWidth  = tsncTextureGetMipDimension((uint32_t)baseWidth, mipLevel);
        const uint32_t expectedHeight = tsncTextureGetMipDimension((uint32_t)baseHeight, mipLevel);
        if (width != (int32_t)expectedWidth || height != (int32_t)expectedHeight)
        {
            setErrorMessage(errorMessage, errorMessageCapacity, "Input %u mip %u must be %ux%u, but %s is %dx%d.", inputIndex, mipLevel, expectedWidth, expectedHeight, pathSet->paths[inputIndex][mipLevel], width, height);
            return TSNC_ERROR_INVALID_ARGUMENT;
        }
        if (channelCount != baseChannelCount)
        {
            setErrorMessage(errorMessage, errorMessageCapacity, "Input %u mip %u has %d channels; mip 0 has %d.", inputIndex, mipLevel, channelCount, baseChannelCount);
            return TSNC_ERROR_INVALID_ARGUMENT;
        }

        const size_t pixelCount = (size_t)width * (size_t)height;
        if (pixelCount > SIZE_MAX / (size_t)channelCount || totalSize > SIZE_MAX - pixelCount * (size_t)channelCount)
        {
            setErrorMessage(errorMessage, errorMessageCapacity, "Input %u mip chain is too large.", inputIndex);
            return TSNC_ERROR_OUT_OF_BOUNDS;
        }
        totalSize += pixelCount * (size_t)channelCount;
    }

    uint8_t* textureData = (uint8_t*)malloc(totalSize);
    if (!textureData)
    {
        setErrorMessage(errorMessage, errorMessageCapacity, "Could not allocate %zu bytes for input %u.", totalSize, inputIndex);
        return TSNC_ERROR_OUT_OF_MEMORY;
    }

    size_t writeOffset = 0;
    for (uint32_t mipLevel = 0; mipLevel < mipCount; ++mipLevel)
    {
        int32_t       width;
        int32_t       height;
        int32_t       sourceChannelCount;
        const int32_t desiredChannelCount = encoderInputGetDesiredImageChannelCount(pathSet->paths[inputIndex][mipLevel]);
        uint8_t*      mipData             = stbi_load(pathSet->paths[inputIndex][mipLevel], &width, &height, &sourceChannelCount, desiredChannelCount);
        if (!mipData)
        {
            free(textureData);
            setErrorMessage(errorMessage, errorMessageCapacity, "Could not decode input %u mip %u: %s.", inputIndex, mipLevel, pathSet->paths[inputIndex][mipLevel]);
            return TSNC_ERROR_FILE_NOT_FOUND;
        }

        const uint32_t expectedWidth  = tsncTextureGetMipDimension((uint32_t)baseWidth, mipLevel);
        const uint32_t expectedHeight = tsncTextureGetMipDimension((uint32_t)baseHeight, mipLevel);
        const int32_t  channelCount   = desiredChannelCount ? desiredChannelCount : sourceChannelCount;
        if (width != (int32_t)expectedWidth || height != (int32_t)expectedHeight || channelCount != baseChannelCount)
        {
            stbi_image_free(mipData);
            free(textureData);
            setErrorMessage(errorMessage, errorMessageCapacity, "Input %u mip %u changed while it was being loaded.", inputIndex, mipLevel);
            return TSNC_ERROR_IO;
        }

        const size_t mipSize = (size_t)width * (size_t)height * (size_t)channelCount;
        memcpy(textureData + writeOffset, mipData, mipSize);
        writeOffset += mipSize;
        stbi_image_free(mipData);
    }

    memset(outTexture, 0, sizeof(*outTexture));
    outTexture->data                     = textureData;
    outTexture->dataSize                 = totalSize;
    outTexture->description.dimensions   = TSNC_COMPRESS_TEXTURE_DIMENSIONS_2D;
    outTexture->description.width        = (uint32_t)baseWidth;
    outTexture->description.height       = (uint32_t)baseHeight;
    outTexture->description.mipLevels    = (uint16_t)mipCount;
    outTexture->description.channelCount = (uint16_t)baseChannelCount;
    outTexture->description.format       = TSNC_TEXTURE_FORMAT_UNCOMPRESSED;
    outTexture->description.valueFormat  = TSNC_VALUE_FORMAT_UINT8;
    return TSNC_OK;
}

TsncReturnCode encoderInputLoadTextureCollection(const EncoderInputPathSet* pathSet, TsncCompressTextureCollection* outTextures, uint32_t* outTotalChannelCount, char* errorMessage, size_t errorMessageCapacity)
{
    TSNC_RETURN_ON_ERROR(pathSet, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outTextures, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(outTotalChannelCount, TSNC_ERROR_NULL_POINTER);
    clearErrorMessage(errorMessage, errorMessageCapacity);
    memset(outTextures, 0, sizeof(*outTextures));
    *outTotalChannelCount = 0;

    TsncReturnCode returnCode = encoderInputValidatePathSet(pathSet, false, errorMessage, errorMessageCapacity);
    if (returnCode != TSNC_OK)
        return returnCode;

    for (uint32_t inputIndex = 0; inputIndex < pathSet->inputCount; ++inputIndex)
    {
        TsncCompressTexture* texture = &outTextures->textures[inputIndex];
        returnCode                   = loadTexture(pathSet, inputIndex, texture, errorMessage, errorMessageCapacity);
        if (returnCode != TSNC_OK)
        {
            encoderInputReleaseTextureCollection(outTextures);
            return returnCode;
        }
        outTextures->textureCount++;

        if (inputIndex > 0)
        {
            const TsncCompressTextureDescription* baseDescription = &outTextures->textures[0].description;
            if (texture->description.width != baseDescription->width || texture->description.height != baseDescription->height || texture->description.mipLevels != baseDescription->mipLevels)
            {
                setErrorMessage(errorMessage,
                                errorMessageCapacity,
                                "Input %u is %ux%u with %u mip levels; input 0 is %ux%u with %u mip levels.",
                                inputIndex,
                                texture->description.width,
                                texture->description.height,
                                texture->description.mipLevels,
                                baseDescription->width,
                                baseDescription->height,
                                baseDescription->mipLevels);
                encoderInputReleaseTextureCollection(outTextures);
                return TSNC_ERROR_INVALID_ARGUMENT;
            }
        }

        if (*outTotalChannelCount > TSNC_COMPRESSION_MAX_INPUT_CHANNELS - texture->description.channelCount)
        {
            setErrorMessage(errorMessage, errorMessageCapacity, "Input images contain more than %u channels.", TSNC_COMPRESSION_MAX_INPUT_CHANNELS);
            encoderInputReleaseTextureCollection(outTextures);
            return TSNC_ERROR_INVALID_ARGUMENT;
        }
        *outTotalChannelCount += texture->description.channelCount;
    }

    return TSNC_OK;
}

// Enumeration of the supported format types for dumping latent surfaces.
typedef enum ImageFormatType
{
    IMAGE_FORMAT_TYPE_BMP  = 0,  // dump in BMP format
    IMAGE_FORMAT_TYPE_PNG  = 1,  // dump in PNG format
    IMAGE_FORMAT_TYPE_JPEG = 2   // dump in JPEG format
} ImageFormatType;

enum
{
    GPU_NAME_CAPACITY        = 32,
    GPU_DESCRIPTION_CAPACITY = 512,
    INPUT_ERROR_MESSAGE_SIZE = TSNC_MAX_PATH + 256
};

// Parameters controlling data dumping which are driven from the command line interface.
static const char*               s_outputPath                                  = NULL;
static EncoderInputPathSet       s_inputPathSet                                = {};
static char                      s_inputErrorMessage[INPUT_ERROR_MESSAGE_SIZE] = {};
static bool                      s_suppressHeader                              = false;
static TsncCompressQualityPreset s_compressQuality                             = TSNC_COMPRESS_QUALITY_PRESET_HIGH;
static uint32_t                  s_compressDepth                               = 16;
static bool                      s_compressDepthOverride                       = false;
static uint32_t                  s_compressWindow                              = 512;
static bool                      s_compressWindowOverride                      = false;
static uint32_t                  s_compressIterationCount                      = 10000;
static bool                      s_compressIterationCountOverride              = false;
static TsncActiviationFunction   s_compressActivationFunction                  = TSNC_ACTIVATION_FUNCTION_RELU;
static bool                      s_compressActivationFunctionOverride          = false;
static float                     s_compressLearningRateForLatent               = 0.0001f;
static bool                      s_compressLearningRateForLatentOverride       = false;
static float                     s_compressLearningRateForMlp                  = 0.0001f;
static bool                      s_compressLearningRateForMlpOverride          = false;
static uint32_t                  s_compressDownscaleFactors[]                  = {1, 1, 2, 2};
static bool                      s_compressDownscaleFactorsOverride            = false;
static bool                      s_generateMipChain                            = false;
static TsncPrefilterType         s_prefilterType                               = TSNC_PREFILTER_GAUSSIAN;
static bool                      s_prefilterTypeOverride                       = false;
static TsncMipGenerationMode     s_mipGenerationMode                           = TSNC_MIP_GENERATION_RECURSIVE;
static bool                      s_mipPrefilterProgressive                     = false;
static bool                      s_mipPrefilterBase                            = false;
static bool                      s_printQualityMetric                          = false;
static const char*               s_dumpGeneratedMipPath                        = NULL;
static bool                      s_dumpGeneratedMips                           = false;
static ImageFormatType           s_dumpGeneratedMipsFormat                     = IMAGE_FORMAT_TYPE_BMP;
static int32_t                   s_dumpGeneratedMipsJpgQuality                 = 100;
static bool                      s_forceOverwrite                              = false;
static bool                      s_listGpus                                    = false;
static const char*               s_gpuName                                     = NULL;

static void writeToOutput(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
}

static void mipGenerationProgress(void* userContext, uint32_t completedMipLevelCount, uint32_t totalMipLevelCount)
{
    tsncCliLoggerUpdateProgress((TsncCliLogger*)userContext, completedMipLevelCount, totalMipLevelCount);
}

static const char* getGeneratedMipExtension()
{
    switch (s_dumpGeneratedMipsFormat)
    {
    case IMAGE_FORMAT_TYPE_BMP:
        return "bmp";
    case IMAGE_FORMAT_TYPE_JPEG:
        return "jpg";
    case IMAGE_FORMAT_TYPE_PNG:
        return "png";
    }
    return "";
}

static TsncPixelFormat getUint8PixelFormat(uint32_t channelCount)
{
    switch (channelCount)
    {
    case 1:
        return TSNC_PIXEL_FORMAT_R8_UNORM;
    case 2:
        return TSNC_PIXEL_FORMAT_RG8_UNORM;
    case 3:
        return TSNC_PIXEL_FORMAT_RGB8_UNORM;
    case 4:
        return TSNC_PIXEL_FORMAT_RGBA8_UNORM;
    default:
        return TSNC_PIXEL_FORMAT_UNKNOWN;
    }
}

static uint8_t getPackedColorChannel(TsncColorRgba8 color, uint32_t channelIndex)
{
    switch (channelIndex)
    {
    case 0:
        return color.r;
    case 1:
        return color.g;
    case 2:
        return color.b;
    default:
        return 0;
    }
}

static bool formatGeneratedMipPath(char path[TSNC_MAX_PATH], uint32_t inputIndex, uint32_t mipIndex)
{
    return sprintf_s(path, TSNC_MAX_PATH, "%s" TSNC_PATH_SEPARATOR "tsnc_generated_mip_%d_mip_%d.%s", s_dumpGeneratedMipPath, inputIndex, mipIndex, getGeneratedMipExtension()) >= 0;
}

static TsncReturnCode ensureDirectory(const char* path)
{
    TSNC_RETURN_ON_ERROR(path, TSNC_ERROR_FILE_NOT_FOUND);
    TSNC_RETURN_ON_ERROR(*path != '\0', TSNC_ERROR_FILE_NOT_FOUND);

    char buffer[TSNC_MAX_PATH];

    strncpy(buffer, path, sizeof(buffer) - 1);
    buffer[sizeof(buffer) - 1] = '\0';

    for (char* currentSubPath = buffer; *currentSubPath; ++currentSubPath)
    {
        if (*currentSubPath == '\\' || *currentSubPath == '/')
        {
            char saved = *currentSubPath;

            *currentSubPath = '\0';

            if (strlen(buffer) > 0)
            {
                if (TSNC_MKDIR(buffer) != 0 && errno != EEXIST)
                {
                    return TSNC_ERROR_IO;
                }
            }

            *currentSubPath = saved;
        }
    }

    if (TSNC_MKDIR(buffer) != 0 && errno != EEXIST)
    {
        return TSNC_ERROR_IO;
    }

    return TSNC_OK;
}

static TsncReturnCode suppressHeaderCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    TSNC_UNUSED(argumentCount);
    TSNC_UNUSED(arguments);
    s_suppressHeader = true;
    return TSNC_OK;
}

static TsncReturnCode outputCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    s_outputPath = arguments[0].value.pathValue;
    return TSNC_OK;
}

static TsncReturnCode forceOverwriteCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    TSNC_UNUSED(argumentCount);
    TSNC_UNUSED(arguments);
    s_forceOverwrite = true;
    return TSNC_OK;
}

static TsncReturnCode inputCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    TSNC_UNUSED(userContext);
    TSNC_UNUSED(argumentCount);
    return encoderInputAddBasePath(&s_inputPathSet, arguments[0].value.pathValue, s_inputErrorMessage, TSNC_ARRAY_ELEMENT_COUNT(s_inputErrorMessage));
}

static TsncReturnCode inputMipCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    TSNC_UNUSED(userContext);
    TSNC_UNUSED(argumentCount);
    return encoderInputAddMipPath(&s_inputPathSet, arguments[0].value.intValue, arguments[1].value.intValue, arguments[2].value.pathValue, s_inputErrorMessage, TSNC_ARRAY_ELEMENT_COUNT(s_inputErrorMessage));
}

static TsncReturnCode depthCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    s_compressDepth         = arguments[0].value.intValue;
    s_compressDepthOverride = true;
    return TSNC_OK;
}

static TsncReturnCode windowCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    s_compressWindow         = arguments[0].value.intValue;
    s_compressWindowOverride = true;
    return TSNC_OK;
}

static TsncReturnCode iterationsCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    s_compressIterationCount         = arguments[0].value.intValue;
    s_compressIterationCountOverride = true;
    return TSNC_OK;
}

static TsncReturnCode mlpCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    s_compressLearningRateForMlp         = arguments[0].value.floatValue;
    s_compressLearningRateForMlpOverride = true;
    return TSNC_OK;
}

static TsncReturnCode latentCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    s_compressLearningRateForLatent      = arguments[0].value.floatValue;
    s_compressLearningRateForMlpOverride = true;
    return TSNC_OK;
}

static TsncReturnCode downscaleCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    // Validate the input values and order
    for (int32_t currentArgumentIndex = 0; currentArgumentIndex < argumentCount; ++currentArgumentIndex)
    {
        if (arguments[currentArgumentIndex].value.intValue <= 0)
        {
            printf("Error: Downscale factors must be positive integers (>= 1). Received: %d %d %d %d\n",
                   arguments[0].value.intValue,
                   arguments[1].value.intValue,
                   arguments[2].value.intValue,
                   arguments[3].value.intValue);

            return TSNC_ERROR_INVALID_ARGUMENT;
        }
    }

    for (int32_t currentArgumentIndex = 1; currentArgumentIndex < argumentCount; ++currentArgumentIndex)
    {
        if (arguments[currentArgumentIndex - 1].value.intValue > arguments[currentArgumentIndex].value.intValue)
        {
            printf("Error: Downscale factors must be in non-decreasing order (e.g., 1 1 2 2). Received: %d %d %d %d\n",
                   arguments[0].value.intValue,
                   arguments[1].value.intValue,
                   arguments[2].value.intValue,
                   arguments[3].value.intValue);

            return TSNC_ERROR_INVALID_ARGUMENT;
        }
    }

    // Assign the values if valid
    s_compressDownscaleFactors[0]      = arguments[0].value.intValue;
    s_compressDownscaleFactors[1]      = arguments[1].value.intValue;
    s_compressDownscaleFactors[2]      = arguments[2].value.intValue;
    s_compressDownscaleFactors[3]      = arguments[3].value.intValue;
    s_compressDownscaleFactorsOverride = true;

    return TSNC_OK;
}

static bool stringsEqualIgnoreCase(const char* left, const char* right)
{
    while (*left && *right)
    {
        if (toupper((unsigned char)*left) != toupper((unsigned char)*right))
            return false;
        ++left;
        ++right;
    }
    return *left == *right;
}

static TsncReturnCode activationCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    if (stringsEqualIgnoreCase(arguments[0].value.stringValue, "RELU"))
    {
        s_compressActivationFunction         = TSNC_ACTIVATION_FUNCTION_RELU;
        s_compressActivationFunctionOverride = true;
        return TSNC_OK;
    }
    else if (stringsEqualIgnoreCase(arguments[0].value.stringValue, "SILU"))
    {
        s_compressActivationFunction         = TSNC_ACTIVATION_FUNCTION_SILU;
        s_compressActivationFunctionOverride = true;
        return TSNC_OK;
    }
    else if (stringsEqualIgnoreCase(arguments[0].value.stringValue, "GELU"))
    {
        s_compressActivationFunction         = TSNC_ACTIVATION_FUNCTION_GELU;
        s_compressActivationFunctionOverride = true;
        return TSNC_OK;
    }

    return TSNC_ERROR_INVALID_ARGUMENT;
}

static TsncReturnCode generateMipChainCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    s_generateMipChain = true;
    return TSNC_OK;
}

static TsncReturnCode mipPrefilterProgressiveCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    s_mipGenerationMode       = TSNC_MIP_GENERATION_RECURSIVE;
    s_mipPrefilterProgressive = true;
    return TSNC_OK;
}

static TsncReturnCode mipPrefilterBaseCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    s_mipGenerationMode = TSNC_MIP_GENERATION_DIRECT_FROM_BASE;
    s_mipPrefilterBase  = true;
    return TSNC_OK;
}

static TsncReturnCode mipChainPrefilterCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    if (!strcmp(arguments[0].value.stringValue, "point"))
    {
        s_prefilterType         = TSNC_PREFILTER_POINT;
        s_prefilterTypeOverride = true;
        return TSNC_OK;
    }
    else if (!strcmp(arguments[0].value.stringValue, "bilinear"))
    {
        s_prefilterType         = TSNC_PREFILTER_BILINEAR;
        s_prefilterTypeOverride = true;
        return TSNC_OK;
    }
    else if (!strcmp(arguments[0].value.stringValue, "triangle"))
    {
        s_prefilterType         = TSNC_PREFILTER_TRIANGLE;
        s_prefilterTypeOverride = true;
        return TSNC_OK;
    }
    else if (!strcmp(arguments[0].value.stringValue, "gaussian"))
    {
        s_prefilterType         = TSNC_PREFILTER_GAUSSIAN;
        s_prefilterTypeOverride = true;
        return TSNC_OK;
    }
    else if (!strcmp(arguments[0].value.stringValue, "lanczos2"))
    {
        s_prefilterType         = TSNC_PREFILTER_LANCZOS2;
        s_prefilterTypeOverride = true;
        return TSNC_OK;
    }
    else if (!strcmp(arguments[0].value.stringValue, "lanczos3"))
    {
        s_prefilterType         = TSNC_PREFILTER_LANCZOS3;
        s_prefilterTypeOverride = true;
        return TSNC_OK;
    }
    else if (!strcmp(arguments[0].value.stringValue, "kaiser"))
    {
        s_prefilterType         = TSNC_PREFILTER_KAISER;
        s_prefilterTypeOverride = true;
        return TSNC_OK;
    }
    else if (!strcmp(arguments[0].value.stringValue, "toksvig"))
    {
        s_prefilterType         = TSNC_PREFILTER_TOKSVIG;
        s_prefilterTypeOverride = true;
        return TSNC_OK;
    }
    else if (!strcmp(arguments[0].value.stringValue, "bicubic"))
    {
        s_prefilterType         = TSNC_PREFILTER_BICUBIC;
        s_prefilterTypeOverride = true;
        return TSNC_OK;
    }
    else if (!strcmp(arguments[0].value.stringValue, "sharpen"))
    {
        s_prefilterType         = TSNC_PREFILTER_SHARPEN;
        s_prefilterTypeOverride = true;
        return TSNC_OK;
    }

    return TSNC_ERROR_INVALID_ARGUMENT;
}

static TsncReturnCode qualityMetricCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    s_printQualityMetric = true;
    return TSNC_OK;
}

static TsncReturnCode presetCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    if (!strcmp(arguments[0].value.stringValue, "preview"))
    {
        s_compressQuality = TSNC_COMPRESS_QUALITY_PRESET_PREVIEW;
        return TSNC_OK;
    }
    else if (!strcmp(arguments[0].value.stringValue, "low"))
    {
        s_compressQuality = TSNC_COMPRESS_QUALITY_PRESET_LOW;
        return TSNC_OK;
    }
    else if (!strcmp(arguments[0].value.stringValue, "medium"))
    {
        s_compressQuality = TSNC_COMPRESS_QUALITY_PRESET_MEDIUM;
        return TSNC_OK;
    }
    else if (!strcmp(arguments[0].value.stringValue, "high"))
    {
        s_compressQuality = TSNC_COMPRESS_QUALITY_PRESET_HIGH;
        return TSNC_OK;
    }

    return TSNC_ERROR_INVALID_ARGUMENT;
}

static TsncReturnCode dumpGeneratedMipsCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    s_dumpGeneratedMips    = true;
    s_dumpGeneratedMipPath = arguments[0].value.stringValue;
    return TSNC_OK;
}

static TsncReturnCode formatCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    if (!strcmp(arguments[0].value.stringValue, "bmp"))
    {
        s_dumpGeneratedMipsFormat = IMAGE_FORMAT_TYPE_BMP;
    }
    else if (!strcmp(arguments[0].value.stringValue, "jpg"))
    {
        s_dumpGeneratedMipsFormat = IMAGE_FORMAT_TYPE_JPEG;
    }
    else if (!strcmp(arguments[0].value.stringValue, "jpeg"))
    {
        s_dumpGeneratedMipsFormat = IMAGE_FORMAT_TYPE_JPEG;
    }
    else if (!strcmp(arguments[0].value.stringValue, "png"))
    {
        s_dumpGeneratedMipsFormat = IMAGE_FORMAT_TYPE_PNG;
    }

    return TSNC_OK;
}

static TsncReturnCode jpegQualityCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    if (0 <= arguments[0].value.intValue && arguments[0].value.intValue <= 100)
    {
        s_dumpGeneratedMipsJpgQuality = arguments[0].value.intValue;
        return TSNC_OK;
    }

    return TSNC_ERROR_INVALID_ARGUMENT;
}

static TsncReturnCode gpuListCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    TSNC_UNUSED(userContext);
    TSNC_UNUSED(argumentCount);
    TSNC_UNUSED(arguments);
    s_listGpus = true;
    return TSNC_OK;
}

static TsncReturnCode gpuCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    TSNC_UNUSED(userContext);
    TSNC_UNUSED(argumentCount);
    s_gpuName = arguments[0].value.stringValue;
    return TSNC_OK;
}

static void printIntelCopyrightHeader(TsncCliLogger* logger)
{
    tsncCliLoggerWriteHeader(logger, "tsnc_encoder");
}

static const TsncCommandLineArgumentSpecification s_booleanArgument[] = {{TSNC_ARG_BOOL, "boolean"}};

static const TsncCommandLineArgumentSpecification s_pathArgument[] = {{TSNC_ARG_PATH, "path"}};

static const TsncCommandLineArgumentSpecification s_inputMipArguments[] = {{TSNC_ARG_INT, "input index"}, {TSNC_ARG_INT, "mip level"}, {TSNC_ARG_PATH, "path"}};

static const TsncCommandLineArgumentSpecification s_depthArgument[] = {{TSNC_ARG_INT, "depth"}};

static const TsncCommandLineArgumentSpecification s_windowArgument[] = {{TSNC_ARG_INT, "pixels"}};

static const TsncCommandLineArgumentSpecification s_qualityPresetArgument[] = {{TSNC_ARG_STRING, "preset"}};

static const TsncCommandLineArgumentSpecification s_activationArgument[] = {{TSNC_ARG_STRING, "activation"}};

static const TsncCommandLineArgumentSpecification s_learnRateArgument[] = {{TSNC_ARG_FLOAT, "learning rate"}};

static const TsncCommandLineArgumentSpecification s_iterationsArgument[] = {{TSNC_ARG_INT, "iterations"}};

static const TsncCommandLineArgumentSpecification s_downscaleFactorArgument[] = {{TSNC_ARG_INT, "factor"}, {TSNC_ARG_INT, "factor"}, {TSNC_ARG_INT, "factor"}, {TSNC_ARG_INT, "factor"}};

static const TsncCommandLineArgumentSpecification s_prefilterArgument[] = {{TSNC_ARG_STRING, "prefilter"}};

static const TsncCommandLineArgumentSpecification s_formatArgument[] = {{TSNC_ARG_STRING, "format"}};

static const TsncCommandLineArgumentSpecification s_qualityArgument[] = {{TSNC_ARG_INT, "quality"}};

static const TsncCommandLineArgumentSpecification s_gpuArgument[] = {{TSNC_ARG_STRING, "name"}};

// List of commands supported by the encoder CLI.
static const TsncCommandLineDefinition s_commands[] = {

    {"force", "f", NULL, 0, TSNC_COMMAND_LINE_ONCE, forceOverwriteCallback, "Overwrite existing output files without prompting"},
    {"silent", "S", NULL, 0, TSNC_COMMAND_LINE_ONCE, suppressHeaderCallback, "Suppress header output during encoding"},
    {"gpu-list", "GL", NULL, 0, TSNC_COMMAND_LINE_ONCE, gpuListCallback, "List GPUs that can run the encoder and exit"},
    {"gpu", "G", s_gpuArgument, 1, TSNC_COMMAND_LINE_ONCE, gpuCallback, "Select a GPU by the name reported by --gpu-list. The default is 'gpu-0'"},
    {"output", "O", s_pathArgument, 1, TSNC_COMMAND_LINE_ONCE, outputCallback, "Output file to write encoded TSNC file to"},
    {"input", "I", s_pathArgument, 1, TSNC_COMMAND_LINE_REPEATABLE, inputCallback, "Input file including an image to compress"},
    {"input-mip", "IM", s_inputMipArguments, 3, TSNC_COMMAND_LINE_REPEATABLE, inputMipCallback, "Add a mip level to an input image using a zero-based input index. Mip 0 is supplied by --input"},
    {"quality", "Q", s_qualityPresetArgument, 1, TSNC_COMMAND_LINE_ONCE, presetCallback, "The quality preset to use for hyperparameters during compression. Valid values are 'low', 'medium' or 'high'. The default is 'high'"},
    {"depth",
     "D",
     s_depthArgument,
     1,
     TSNC_COMMAND_LINE_ONCE,
     depthCallback,
     "The depth of the MLP, this adjusts compression quality. Valid values are 8, 16, 32, 64. The default value is 32.\nThis will override the value set by the selected quality level."},
    {"window",
     "W",
     s_windowArgument,
     1,
     TSNC_COMMAND_LINE_ONCE,
     windowCallback,
     "The size of the window to use. Valid values are in the range [1..n]. The default value is 512.\nThis will override the value set by the selected quality level."},
    {"iterations",
     "IT",
     s_iterationsArgument,
     1,
     TSNC_COMMAND_LINE_ONCE,
     iterationsCallback,
     "The number of training steps to perform. Valid values are in the range [1..n]. The default value is 10,000. \nThis will override the value set by the selected quality level."},
    {"activation", "A", s_activationArgument, 1, TSNC_COMMAND_LINE_ONCE, activationCallback, "The type of activation function to use. Valid values are 'RELU', 'SILU', 'GELU' (case-insensitive). The default value is 'RELU'. \nThis will override the value set by the selected quality level."},
    {"mlp-learn",
     "ML",
     s_learnRateArgument,
     1,
     TSNC_COMMAND_LINE_ONCE,
     mlpCallback,
     "The learning rate to use for the MLP. Valid values are in the range (0..n]. The default value is 0.001.\nThis will override the value set by the selected quality level."},
    {"latent-learn",
     "LL",
     s_learnRateArgument,
     1,
     TSNC_COMMAND_LINE_ONCE,
     latentCallback,
     "The learning rate to use for the latent values. Valid values are in the range (0..n]. The default value is 0.001.\nThis will override the value set by the selected quality level."},
    {"factor",
     "F",
     s_downscaleFactorArgument,
     4,
     TSNC_COMMAND_LINE_ONCE,
     downscaleCallback,
     "The set of downscale factors to apply for latent surfaces. The default values are 1, 1, 2, 2. This will override the value set by the selected quality level."},
    {"generate-mip-chain", "GMC", NULL, 0, TSNC_COMMAND_LINE_ONCE, generateMipChainCallback, "Generate a mip-map chain for the input images."},
    {"mip-chain-prefilter", "MCP", s_prefilterArgument, 1, TSNC_COMMAND_LINE_ONCE, mipChainPrefilterCallback, "Set the prefilter for map chain generation for the input images. The default value for this is 'gaussian'."},
    {"mip-prefilter-progressive", "MPP", NULL, 0, TSNC_COMMAND_LINE_ONCE, mipPrefilterProgressiveCallback, "Generate each mip level from the preceding mip level. This is the default."},
    {"mip-prefilter-base", "MPB", NULL, 0, TSNC_COMMAND_LINE_ONCE, mipPrefilterBaseCallback, "Generate each mip level directly from mip 0."},
    {"quality-metrics", "QM", NULL, 0, TSNC_COMMAND_LINE_ONCE, qualityMetricCallback, "Generate quality metrics for compressed images against the input reference."},
    {"dump-generated-mips", "DM", s_pathArgument, 1, TSNC_COMMAND_LINE_ONCE, dumpGeneratedMipsCallback, "Dump the mip levels which were generated as part of the encoding process."},
    {"format", "FM", s_formatArgument, 1, TSNC_COMMAND_LINE_ONCE, formatCallback, "Specify the format to use for writing the generated mips. Default is 'bmp'"},
    {"jpg-quality", "JQ", s_qualityArgument, 1, TSNC_COMMAND_LINE_ONCE, jpegQualityCallback, "Specify the quality level to use when writing JPEG images. Default is '100'"}};

static TsncReturnCode confirmOutputOverwrite()
{
    TsncOutputCollisionCheck collisionCheck = {0, s_forceOverwrite};
    tsncCommandLineCheckOutputCollision(&collisionCheck, s_outputPath);

    if (!s_forceOverwrite && s_generateMipChain && s_dumpGeneratedMips)
    {
        for (uint32_t inputIndex = 0; inputIndex < s_inputPathSet.inputCount; ++inputIndex)
        {
            int32_t inputWidth  = 0;
            int32_t inputHeight = 0;
            TSNC_RETURN_ON_ERROR(stbi_info(s_inputPathSet.paths[inputIndex][0], &inputWidth, &inputHeight, NULL), TSNC_ERROR_FILE_NOT_FOUND);
            TSNC_RETURN_ON_ERROR(encoderInputDimensionsAreSupported(inputWidth, inputHeight), TSNC_ERROR_INVALID_ARGUMENT);

            const uint32_t mipLevelCount = tsncTextureGetMaximumMipLevelsForResolution((uint32_t)inputWidth, (uint32_t)inputHeight);
            for (uint32_t mipIndex = 1; mipIndex < mipLevelCount; ++mipIndex)
            {
                char path[TSNC_MAX_PATH];
                TSNC_RETURN_ON_ERROR(formatGeneratedMipPath(path, inputIndex, mipIndex), TSNC_ERROR_INVALID_ARGUMENT);
                tsncCommandLineCheckOutputCollision(&collisionCheck, path);
            }
        }
    }

    return tsncCommandLineConfirmOverwrite(&collisionCheck);
}

static void releaseEncoderResources(TsncCompressContext*           context,
                                    bool                           contextCreated,
                                    TsncCompressTextureCollection* inputTextures,
                                    void*                          serializedBuffer,
                                    void*                          dataBuffer,
                                    ID3D12Device*                  device,
                                    IDXGIAdapter1*                 adapter,
                                    IDXGIFactory4*                 factory)
{
    if (contextCreated)
        tsncCompressContextDestroy(context);

    free(serializedBuffer);
    free(dataBuffer);

    if (inputTextures)
    {
        for (uint32_t inputIndex = 0; inputIndex < inputTextures->textureCount; ++inputIndex)
            free((void*)inputTextures->textures[inputIndex].data);
    }

    if (device)
        device->Release();
    if (adapter)
        adapter->Release();
    if (factory)
        factory->Release();
}

static bool formatGpuName(uint32_t gpuIndex, char* outGpuName, size_t gpuNameCapacity)
{
    return sprintf_s(outGpuName, gpuNameCapacity, "gpu-%u", gpuIndex) > 0;
}

static bool parseGpuName(const char* gpuName, uint32_t* outGpuIndex)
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

static TsncReturnCode listCompatibleGpus(TsncCliLogger* logger)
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

static int32_t runEncoder(int32_t argc, const char** argv, TsncCliLogger* logger)
{
    if (argc < 2)
    {
        printIntelCopyrightHeader(logger);
        tsncCommandLinePrintUsage(argv[0], s_commands, TSNC_ARRAY_ELEMENT_COUNT(s_commands));
        return 1;
    }

    TsncReturnCode returnCode = TSNC_OK;

    returnCode = tsncCommandLineParse(argc - 1, &argv[1], s_commands, TSNC_ARRAY_ELEMENT_COUNT(s_commands), NULL);

    if (returnCode != TSNC_OK)
    {
        printIntelCopyrightHeader(logger);
        tsncCliLoggerWriteError(logger, "Error: %s\n\n", s_inputErrorMessage[0] ? s_inputErrorMessage : tsncCommandLineParseResultToString(returnCode));
        tsncCommandLinePrintUsage(argv[0], s_commands, TSNC_ARRAY_ELEMENT_COUNT(s_commands));
        return 1;
    }

    if (s_mipPrefilterProgressive && s_mipPrefilterBase)
    {
        printIntelCopyrightHeader(logger);
        tsncCliLoggerWriteError(logger, "Error: --mip-prefilter-progressive and --mip-prefilter-base are mutually exclusive.\n");
        return 1;
    }

    if (s_listGpus)
    {
        printIntelCopyrightHeader(logger);
        if (argc > 2)
            tsncCliLoggerWriteWarning(logger, "Warning: Other arguments are not valid with --gpu-list and will be ignored.\n");
        return listCompatibleGpus(logger);
    }

    returnCode = encoderInputValidatePathSet(&s_inputPathSet, s_generateMipChain, s_inputErrorMessage, TSNC_ARRAY_ELEMENT_COUNT(s_inputErrorMessage));
    if (returnCode != TSNC_OK)
    {
        printIntelCopyrightHeader(logger);
        tsncCliLoggerWriteError(logger, "Error: %s\n", s_inputErrorMessage);
        return 1;
    }

    const char* selectedGpuName = s_gpuName ? s_gpuName : "gpu-0";
    uint32_t    selectedGpuIndex;
    if (!parseGpuName(selectedGpuName, &selectedGpuIndex))
    {
        tsncCliLoggerWriteError(logger, "Error: Invalid GPU name '%s'. Use --gpu-list to list valid GPU names.\n", selectedGpuName);
        return 1;
    }

    // Ensure output path is specified
    if (s_outputPath == NULL || strlen(s_outputPath) == 0)
    {
        tsncCliLoggerWriteError(logger, "Error: No output path specified. Use --output to specify the output file.\n");
        return 1;
    }

    tsncCliLoggerSetSilent(logger, s_suppressHeader);
    if (!s_suppressHeader)
    {
        printIntelCopyrightHeader(logger);
    }

    returnCode = confirmOutputOverwrite();
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    // Load all the input images into the input texture collection.
    TsncCompressTextureCollection inputTextures          = {};
    uint32_t                      totalInputChannelCount = 0;
    const bool                    hasSuppliedMipChain    = encoderInputHasMipPaths(&s_inputPathSet);
    if (hasSuppliedMipChain)
    {
        tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_SPINNER, "Loading supplied mip chains");
        returnCode = encoderInputLoadTextureCollection(&s_inputPathSet, &inputTextures, &totalInputChannelCount, s_inputErrorMessage, TSNC_ARRAY_ELEMENT_COUNT(s_inputErrorMessage));
        if (returnCode != TSNC_OK)
        {
            tsncCliLoggerFailTask(logger, "%s", s_inputErrorMessage);
            return returnCode;
        }
        tsncCliLoggerCompleteTask(logger, "%u images, %u mip levels", inputTextures.textureCount, inputTextures.textures[0].description.mipLevels);
    }

    const uint32_t firstBaseOnlyInputIndex = hasSuppliedMipChain ? s_inputPathSet.inputCount : 0;
    for (uint32_t currentInputIndex = firstBaseOnlyInputIndex; currentInputIndex < s_inputPathSet.inputCount; ++currentInputIndex)
    {
        // Check the path exists.
        const char* currentInputPath = s_inputPathSet.paths[currentInputIndex][0];
        tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_SPINNER, "Loading input image");
        tsncCliLoggerUpdateTask(logger, "%s", currentInputPath);

        FILE* currentInputFile = NULL;
        fopen_s(&currentInputFile, currentInputPath, "rb");
        if (currentInputFile == NULL)
        {
            returnCode = TSNC_ERROR_FILE_NOT_FOUND;
            tsncCliLoggerFailTask(logger, "%s not found", currentInputPath);
            break;
        }
        fclose(currentInputFile);
        const int32_t desiredImageChannelCount = encoderInputGetDesiredImageChannelCount(currentInputPath);

        // Attempt to load the image.
        int32_t  decodedImageWidth       = 0;
        int32_t  decodedImageHeight      = 0;
        int32_t  sourceImageChannelCount = 0;
        uint8_t* currentImageData        = stbi_load(currentInputPath, &decodedImageWidth, &decodedImageHeight, &sourceImageChannelCount, desiredImageChannelCount);
        uint32_t currentMipCount         = 1;
        if (currentImageData == NULL)
        {
            returnCode = TSNC_ERROR_FILE_NOT_FOUND;
            tsncCliLoggerFailTask(logger, "could not decode %s", currentInputPath);
            break;
        }

        const uint32_t        currentImageWidth        = (uint32_t)decodedImageWidth;
        const uint32_t        currentImageHeight       = (uint32_t)decodedImageHeight;
        const uint32_t        currentImageChannelCount = (uint32_t)(desiredImageChannelCount ? desiredImageChannelCount : sourceImageChannelCount);
        const TsncPixelFormat currentPixelFormat       = getUint8PixelFormat(currentImageChannelCount);
        if (currentPixelFormat == TSNC_PIXEL_FORMAT_UNKNOWN || totalInputChannelCount + currentImageChannelCount > TSNC_COMPRESSION_MAX_INPUT_CHANNELS)
        {
            free(currentImageData);
            returnCode = TSNC_ERROR_INVALID_ARGUMENT;
            tsncCliLoggerFailTask(logger, "unsupported channel layout");
            break;
        }

        const size_t currentPixelSize = tsncGetPixelSize(currentPixelFormat);
        uint64_t     currentImageSize = (uint64_t)currentImageWidth * currentImageHeight * currentPixelSize;
        totalInputChannelCount += currentImageChannelCount;
        tsncCliLoggerCompleteTask(logger, "%ux%u, %u channels", currentImageWidth, currentImageHeight, currentImageChannelCount);

        // Generate the mip-map chain for the images if requested.
        if (s_generateMipChain)
        {
            // Get the number of mips we are going to have in a fully generated chain.
            const uint32_t mipLevelCount = tsncTextureGetMaximumMipLevelsForResolution(currentImageWidth, currentImageHeight);
            const size_t   baseMipSize   = currentPixelSize * currentImageWidth * currentImageHeight;

            TsncMipPyramidGeneratorSource source;
            source.imageData     = currentImageData;
            source.imageDataSize = baseMipSize;
            source.width         = currentImageWidth;
            source.height        = currentImageHeight;
            source.pixelFormat   = currentPixelFormat;
            source.mipLevel      = 0;

            // Calculate mip pyramid size and allocate the memory for it.
            size_t totalSize = 0;
            returnCode       = tsncMipPyramidGetTotalSize(&source, mipLevelCount, &totalSize);
            TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

            void* mipPyramid = malloc(totalSize);
            currentImageSize = totalSize;
            TSNC_RETURN_ON_ERROR(mipPyramid, TSNC_ERROR_OUT_OF_MEMORY);

            // Copy the image data into the start of new buffer so we end up with a tightly packed
            // buffer containing all mip levels.
            memcpy(mipPyramid, currentImageData, baseMipSize);

            TsncMipPyramidGeneratorDestination destination;
            destination.outBuffer     = TSNC_VOID_PTR_INC(mipPyramid, baseMipSize);
            destination.outBufferSize = totalSize - baseMipSize;

            // Generate the mip pyramid.
            tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_PROGRESS, "Generating mip chain");
            tsncCliLoggerUpdateProgress(logger, 0, mipLevelCount - 1);
            TsncMipPyramidDescription description;
            returnCode = tsncMipPyramidGeneratorWithProgress(&source, &destination, s_prefilterType, s_mipGenerationMode, 1, mipLevelCount - 1, &description, mipGenerationProgress, logger);
            if (returnCode != TSNC_OK)
            {
                tsncCliLoggerFailTask(logger, "error 0x%08x", returnCode);
                free(mipPyramid);
                free(currentImageData);
                return returnCode;
            }

            free(currentImageData);
            currentImageData = (uint8_t*)mipPyramid;
            currentMipCount  = mipLevelCount;

            // Should always be one less descripton that the total mips, as we didn't generate the top mip.
            TSNC_ASSERT(currentMipCount == (description.descriptionCount + 1));
            tsncCliLoggerCompleteTask(logger, "%u levels", currentMipCount);

            if (s_dumpGeneratedMips)
            {
                // Make sure output directory is valid.
                if (ensureDirectory(s_dumpGeneratedMipPath) != TSNC_OK)
                {
                    tsncCliLoggerWriteError(logger, "Error: Could not create %s.\n", s_dumpGeneratedMipPath);
                    return TSNC_ERROR_FILE_NOT_FOUND;
                }

                for (uint32_t currentMipIndex = 1; currentMipIndex < currentMipCount; ++currentMipIndex)
                {
                    const TsncMipLevelDescription* currentDescription = &description.descriptions[currentMipIndex - 1];
                    const void*                    currentMipData     = TSNC_VOID_PTR_INC(destination.outBuffer, currentDescription->offset);

                    char pathBuffer[TSNC_MAX_PATH];
                    if (!formatGeneratedMipPath(pathBuffer, currentInputIndex, currentMipIndex))
                    {
                        tsncCliLoggerWriteError(logger, "Error: Generated mip output path is too long.\n");
                        return TSNC_ERROR_INVALID_ARGUMENT;
                    }

                    tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_SPINNER, pathBuffer);

                    // Dump the BC images to a file.
                    int32_t imageWritten = 0;
                    switch (s_dumpGeneratedMipsFormat)
                    {
                    case IMAGE_FORMAT_TYPE_BMP:
                        imageWritten = stbi_write_bmp(pathBuffer, currentDescription->width, currentDescription->height, currentImageChannelCount, currentMipData);
                        break;
                    case IMAGE_FORMAT_TYPE_JPEG:
                        imageWritten = stbi_write_jpg(pathBuffer, currentDescription->width, currentDescription->height, currentImageChannelCount, currentMipData, s_dumpGeneratedMipsJpgQuality);
                        break;
                    case IMAGE_FORMAT_TYPE_PNG:
                        imageWritten =
                            stbi_write_png(pathBuffer, currentDescription->width, currentDescription->height, currentImageChannelCount, currentMipData, currentImageChannelCount * currentDescription->width);
                        break;
                    }
                    if (!imageWritten)
                    {
                        tsncCliLoggerFailTask(logger, "could not write output image");
                        return TSNC_ERROR_IO;
                    }

                    tsncCliLoggerCompleteTask(logger, NULL);
                    tsncCliLoggerWriteOutput(logger, "Generated mip written to %s\n", pathBuffer);
                }
            }
        }

        // Set up the texture.
        inputTextures.textures[currentInputIndex].data                     = currentImageData;
        inputTextures.textures[currentInputIndex].dataSize                 = currentImageSize;
        inputTextures.textures[currentInputIndex].description.dimensions   = TSNC_COMPRESS_TEXTURE_DIMENSIONS_2D;
        inputTextures.textures[currentInputIndex].description.width        = currentImageWidth;
        inputTextures.textures[currentInputIndex].description.height       = currentImageHeight;
        inputTextures.textures[currentInputIndex].description.mipLevels    = currentMipCount;
        inputTextures.textures[currentInputIndex].description.channelCount = (uint16_t)currentImageChannelCount;
        inputTextures.textures[currentInputIndex].description.format       = TSNC_TEXTURE_FORMAT_UNCOMPRESSED;
        inputTextures.textures[currentInputIndex].description.valueFormat  = TSNC_VALUE_FORMAT_UINT8;
        inputTextures.textureCount++;
    }

    if (returnCode != TSNC_OK || totalInputChannelCount < TSNC_COMPRESSION_MIN_INPUT_CHANNELS)
    {
        if (returnCode == TSNC_OK)
        {
            returnCode = TSNC_ERROR_INVALID_ARGUMENT;
            tsncCliLoggerWriteError(logger,
                                    "Error: Input images contain %u channels; compression requires between %u and %u total channels.\n",
                                    totalInputChannelCount,
                                    TSNC_COMPRESSION_MIN_INPUT_CHANNELS,
                                    TSNC_COMPRESSION_MAX_INPUT_CHANNELS);
        }
        releaseEncoderResources(NULL, false, &inputTextures, NULL, NULL, NULL, NULL, NULL);
        return returnCode;
    }

    IDXGIFactory4* factory = NULL;
    ID3D12Device*  device  = NULL;

#if defined(USE_DEBUG_DEVICE)
    ID3D12Debug* debug;
    if (D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))
    {
        debug->EnableDebugLayer();
    }
#endif  // #if defined(USE_DEBUG_DEVICE)

    tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_SPINNER, "Initializing Direct3D 12");
    const HRESULT factoryResult = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    if (factoryResult != S_OK)
    {
        tsncCliLoggerFailTask(logger, "could not create DXGI factory");
        releaseEncoderResources(NULL, false, &inputTextures, NULL, NULL, device, NULL, factory);
        return TSNC_ERROR_DX12_ERROR;
    }

    IDXGIAdapter1*     adapter            = NULL;
    DXGI_ADAPTER_DESC1 adapterDescription = {};
    const HRESULT      adapterResult      = selectCompatibleGpu(factory, selectedGpuIndex, &adapter, &device, &adapterDescription);
    if (adapterResult != S_OK)
    {
        if (adapterResult == DXGI_ERROR_NOT_FOUND)
            tsncCliLoggerFailTask(logger, "GPU '%s' is not available; use --gpu-list to list valid GPU names", selectedGpuName);
        else
            tsncCliLoggerFailTask(logger, "could not enumerate DXGI adapters (0x%08x)", (uint32_t)adapterResult);
        releaseEncoderResources(NULL, false, &inputTextures, NULL, NULL, device, adapter, factory);
        return TSNC_ERROR_DX12_ERROR;
    }

    char gpuDescription[GPU_DESCRIPTION_CAPACITY];
    getGpuDescription(&adapterDescription, gpuDescription, TSNC_ARRAY_ELEMENT_COUNT(gpuDescription));
    tsncCliLoggerCompleteTask(logger, "%s: %s", selectedGpuName, gpuDescription);

    TsncContextParameters contextParameters;
    contextParameters.device             = device;
    contextParameters.allocationFunction = malloc;
    contextParameters.freeFunction       = free;

    // Create a compression context, and set up the compression parameters. Then compress the input texture collection.
    TsncCompressContext context = {};
    tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_SPINNER, "Creating compression context");
    returnCode                = tsncCompressContextCreate(&contextParameters, &context);
    const bool contextCreated = returnCode == TSNC_OK;
    if (returnCode != TSNC_OK)
    {
        tsncCliLoggerFailTask(logger, "error 0x%08x", returnCode);
        releaseEncoderResources(&context, contextCreated, &inputTextures, NULL, NULL, device, adapter, factory);
        return returnCode;
    }
    tsncCliLoggerCompleteTask(logger, NULL);

    TsncCompressParameters compressParameters;
    returnCode = tsncCompressGetOptionsForPreset(s_compressQuality, &compressParameters);
    if (returnCode != TSNC_OK)
    {
        releaseEncoderResources(&context, contextCreated, &inputTextures, NULL, NULL, device, adapter, factory);
        return returnCode;
    }

    // Populate the customized compression parameters.
    if (s_compressDepthOverride)
        compressParameters.depth = s_compressDepth;

    if (s_compressWindowOverride)
        compressParameters.window = s_compressWindow;

    if (s_compressIterationCountOverride)
        compressParameters.iterationCount = s_compressIterationCount;

    if (s_compressActivationFunctionOverride)
        compressParameters.activationFunction = s_compressActivationFunction;

    if (s_compressLearningRateForLatentOverride)
        compressParameters.learningRateForLatent = s_compressLearningRateForLatent;

    if (s_compressLearningRateForMlpOverride)
        compressParameters.learningRateForMlp = s_compressLearningRateForMlp;

    if (s_compressDownscaleFactorsOverride)
    {
        for (uint32_t currentDownscaleFactorIndex = 0; currentDownscaleFactorIndex < TSNC_ARRAY_ELEMENT_COUNT(s_compressDownscaleFactors); ++currentDownscaleFactorIndex)
        {
            compressParameters.downscaleFactors[currentDownscaleFactorIndex] = s_compressDownscaleFactors[currentDownscaleFactorIndex];
        }
    }

    tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_SPINNER, "Preparing compression");
    size_t dataBufferSize = 0;
    returnCode            = tsncCompressGetCompressedBundleDataSize(&compressParameters, &inputTextures, &dataBufferSize);
    if (returnCode != TSNC_OK)
    {
        tsncCliLoggerFailTask(logger, "error 0x%08x", returnCode);
        releaseEncoderResources(&context, contextCreated, &inputTextures, NULL, NULL, device, adapter, factory);
        return returnCode;
    }

    void* dataBuffer = malloc(dataBufferSize);
    if (!dataBuffer)
    {
        tsncCliLoggerFailTask(logger, "out of memory");
        releaseEncoderResources(&context, contextCreated, &inputTextures, NULL, NULL, device, adapter, factory);
        return TSNC_ERROR_OUT_OF_MEMORY;
    }

    TsncTextureBundle textureBundle;
    returnCode = tsncCompressSessionBegin(&context, &compressParameters, &inputTextures, TSNC_COMPRESS_SESSION_TELEMETRY_DISABLED);
    if (returnCode != TSNC_OK)
    {
        tsncCliLoggerFailTask(logger, "error 0x%08x", returnCode);
        releaseEncoderResources(&context, contextCreated, &inputTextures, NULL, dataBuffer, device, adapter, factory);
        return returnCode;
    }
    tsncCliLoggerCompleteTask(logger, "%u training steps", compressParameters.iterationCount);

    TsncCompressSessionStatus sessionStatus = {};
    TsncTimer                 trainingTimer;
    tsncTimerStart(&trainingTimer);
    tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_PROGRESS, "Training network");
    tsncCliLoggerUpdateProgress(logger, 0, compressParameters.iterationCount);

    uint32_t iterationChunkSize = 1;
    while (sessionStatus.completedIterationCount < compressParameters.iterationCount)
    {
        const uint32_t remainingIterationCount = compressParameters.iterationCount - sessionStatus.completedIterationCount;
        iterationChunkSize                     = TSNC_MIN(iterationChunkSize, remainingIterationCount);

        TsncTimer chunkTimer;
        tsncTimerStart(&chunkTimer);
        returnCode                   = tsncCompressSessionRunIterations(&context, iterationChunkSize, &sessionStatus);
        const uint64_t chunkDuration = tsncTimerStop(&chunkTimer);
        if (returnCode != TSNC_OK)
        {
            tsncCliLoggerFailTask(logger, "error 0x%08x", returnCode);
            tsncCompressSessionCancel(&context);
            releaseEncoderResources(&context, contextCreated, &inputTextures, NULL, dataBuffer, device, adapter, factory);
            return returnCode;
        }

        tsncCliLoggerUpdateProgress(logger, sessionStatus.completedIterationCount, sessionStatus.totalIterationCount);

        if (chunkDuration > 0)
        {
            const uint64_t targetChunkDuration = 100000000ull;
            const uint64_t suggestedChunkSize  = (targetChunkDuration * iterationChunkSize) / chunkDuration;
            const uint32_t maximumChunkSize    = TSNC_MAX((compressParameters.iterationCount + 19) / 20, 1u);
            iterationChunkSize                 = (uint32_t)TSNC_CLAMP(suggestedChunkSize, 1ull, (uint64_t)maximumChunkSize);
        }
    }

    const uint64_t trainingDuration = tsncTimerStop(&trainingTimer);
    char           trainingDurationText[64];
    tsncCliLoggerFormatDuration(trainingDuration, trainingDurationText, TSNC_ARRAY_ELEMENT_COUNT(trainingDurationText));
    tsncCliLoggerCompleteTask(logger, "%s", trainingDurationText);

    tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_SPINNER, "Finalizing texture bundle");
    returnCode = tsncCompressSessionFinish(&context, dataBuffer, dataBufferSize, &textureBundle);
    if (returnCode != TSNC_OK)
    {
        tsncCliLoggerFailTask(logger, "error 0x%08x", returnCode);
        tsncCompressSessionCancel(&context);
        releaseEncoderResources(&context, contextCreated, &inputTextures, NULL, dataBuffer, device, adapter, factory);
        return returnCode;
    }
    tsncCliLoggerCompleteTask(logger, NULL);

    // Serialize the texture bundle to a buffer & write it to the output file.
    // Roughly ~14857579 in texture bundle for 3x 4K images.
    size_t bufferSize = 0;
    returnCode        = tsncTextureBundleGetBufferSize(&textureBundle, &bufferSize);
    if (returnCode != TSNC_OK)
    {
        releaseEncoderResources(&context, contextCreated, &inputTextures, NULL, dataBuffer, device, adapter, factory);
        return returnCode;
    }

    void* buffer = malloc(bufferSize);
    if (!buffer)
    {
        releaseEncoderResources(&context, contextCreated, &inputTextures, NULL, dataBuffer, device, adapter, factory);
        return TSNC_ERROR_OUT_OF_MEMORY;
    }

    returnCode = tsncTextureBundleSerializeToBuffer(&textureBundle, buffer, bufferSize);
    if (returnCode != TSNC_OK)
    {
        releaseEncoderResources(&context, contextCreated, &inputTextures, buffer, dataBuffer, device, adapter, factory);
        return returnCode;
    }

    tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_SPINNER, "Writing output file");
    tsncCliLoggerUpdateTask(logger, "%s", s_outputPath);
    FILE* file = NULL;
    fopen_s(&file, s_outputPath, "wb");
    if (!file)
    {
        tsncCliLoggerFailTask(logger, "could not open %s", s_outputPath);
        releaseEncoderResources(&context, contextCreated, &inputTextures, buffer, dataBuffer, device, adapter, factory);
        return TSNC_ERROR_IO;
    }
    const size_t writeSize = fwrite(buffer, 1, bufferSize, file);
    fclose(file);
    if (writeSize != bufferSize)
    {
        tsncCliLoggerFailTask(logger, "could not write %s", s_outputPath);
        releaseEncoderResources(&context, contextCreated, &inputTextures, buffer, dataBuffer, device, adapter, factory);
        return TSNC_ERROR_IO;
    }
    tsncCliLoggerCompleteTask(logger, "%s, %llu bytes", s_outputPath, (unsigned long long)bufferSize);

    TsncDecompressionContext decompressContext  = {};
    TsncColorRgba8*          decompressedImages = NULL;
    size_t                   qualityPixelCount  = 0;
    if (s_printQualityMetric)
    {
        returnCode = tsncDecompressCreateContext(&textureBundle, &decompressContext);
        if (returnCode != TSNC_OK)
        {
            tsncCliLoggerWriteError(logger, "Error: Could not initialize quality metric evaluation.\n");
            releaseEncoderResources(&context, contextCreated, &inputTextures, buffer, dataBuffer, device, adapter, factory);
            return returnCode;
        }

        qualityPixelCount                = (size_t)inputTextures.textures[0].description.width * inputTextures.textures[0].description.height;
        const uint32_t packedOutputCount = (totalInputChannelCount + TSNC_MAX_CHANNELS_PER_TEXTURE - 1) / TSNC_MAX_CHANNELS_PER_TEXTURE;
        decompressedImages               = (TsncColorRgba8*)malloc(qualityPixelCount * packedOutputCount * sizeof(TsncColorRgba8));
        if (!decompressedImages)
        {
            tsncCliLoggerWriteError(logger, "Error: Could not allocate quality metric output.\n");
            releaseEncoderResources(&context, contextCreated, &inputTextures, buffer, dataBuffer, device, adapter, factory);
            return TSNC_ERROR_OUT_OF_MEMORY;
        }

        for (uint32_t packedOutputIndex = 0; packedOutputIndex < packedOutputCount; ++packedOutputIndex)
        {
            TsncColorRgba8* packedOutput = decompressedImages + qualityPixelCount * packedOutputIndex;
            returnCode                   = tsncDecompressMipLevel(&decompressContext, packedOutputIndex, 0, packedOutput, qualityPixelCount * sizeof(TsncColorRgba8));
            if (returnCode != TSNC_OK)
            {
                free(decompressedImages);
                releaseEncoderResources(&context, contextCreated, &inputTextures, buffer, dataBuffer, device, adapter, factory);
                return returnCode;
            }
        }
    }

    uint32_t sourceChannelOffset = 0;
    for (uint32_t currentInputTextureIndex = 0; currentInputTextureIndex < inputTextures.textureCount; ++currentInputTextureIndex)
    {
        char compressionLabel[TSNC_MAX_PATH + 32];
        sprintf_s(compressionLabel, TSNC_ARRAY_ELEMENT_COUNT(compressionLabel), "Compressed %s", s_inputPathSet.paths[currentInputTextureIndex][0]);

        if (s_printQualityMetric)
        {
            tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_SPINNER, compressionLabel);
            tsncCliLoggerUpdateTask(logger, "computing quality metric");

            const uint32_t channelCount       = inputTextures.textures[currentInputTextureIndex].description.channelCount;
            const size_t   reconstructedSize  = qualityPixelCount * channelCount;
            uint8_t*       reconstructedImage = (uint8_t*)malloc(reconstructedSize);
            if (!reconstructedImage)
            {
                free(decompressedImages);
                tsncCliLoggerFailTask(logger, "out of memory");
                releaseEncoderResources(&context, contextCreated, &inputTextures, buffer, dataBuffer, device, adapter, factory);
                return TSNC_ERROR_OUT_OF_MEMORY;
            }

            for (size_t pixelIndex = 0; pixelIndex < qualityPixelCount; ++pixelIndex)
            {
                for (uint32_t channelIndex = 0; channelIndex < channelCount; ++channelIndex)
                {
                    const uint32_t       flattenedChannelIndex                   = sourceChannelOffset + channelIndex;
                    const uint32_t       packedOutputIndex                       = flattenedChannelIndex / TSNC_MAX_CHANNELS_PER_TEXTURE;
                    const uint32_t       packedChannelIndex                      = flattenedChannelIndex % TSNC_MAX_CHANNELS_PER_TEXTURE;
                    const TsncColorRgba8 packedColor                             = decompressedImages[packedOutputIndex * qualityPixelCount + pixelIndex];
                    reconstructedImage[pixelIndex * channelCount + channelIndex] = getPackedColorChannel(packedColor, packedChannelIndex);
                }
            }

            TsncCompressTexture referenceTexture;
            referenceTexture.data     = reconstructedImage;
            referenceTexture.dataSize = reconstructedSize;
            memcpy(&referenceTexture.description, &inputTextures.textures[currentInputTextureIndex].description, sizeof(TsncCompressTextureDescription));

            float currentPsnrValue = 0.0f;
            returnCode             = tsncQualityGetPsnr(&inputTextures.textures[currentInputTextureIndex], &referenceTexture, &currentPsnrValue);
            if (returnCode != TSNC_OK)
            {
                free(reconstructedImage);
                free(decompressedImages);
                tsncCliLoggerFailTask(logger, "error 0x%08x", returnCode);
                releaseEncoderResources(&context, contextCreated, &inputTextures, buffer, dataBuffer, device, adapter, factory);
                return returnCode;
            }
            tsncCliLoggerCompleteTask(logger, "%.3f dB", currentPsnrValue);
            if (s_suppressHeader)
                tsncCliLoggerWriteOutput(logger, "%s [%.3f dB]\n", compressionLabel, currentPsnrValue);

            free(reconstructedImage);
        }
        else
        {
            tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_SPINNER, compressionLabel);
            tsncCliLoggerCompleteTask(logger, NULL);
            if (s_suppressHeader)
                tsncCliLoggerWriteOutput(logger, "%s\n", compressionLabel);
        }

        sourceChannelOffset += inputTextures.textures[currentInputTextureIndex].description.channelCount;
    }

    free(decompressedImages);

    releaseEncoderResources(&context, contextCreated, &inputTextures, buffer, dataBuffer, device, adapter, factory);

    return TSNC_OK;
}

#if !defined(TSNC_ENCODER_NO_ENTRY_POINT)
int32_t main(int32_t argc, const char** argv)
{
    TsncCliLogger* logger     = tsncCliLoggerCreate(false);
    const int32_t  returnCode = runEncoder(argc, argv, logger);
    tsncCliLoggerDestroy(logger);
    return returnCode;
}
#endif
