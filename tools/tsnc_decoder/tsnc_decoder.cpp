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

#include <host/tsnc_compress/tsnc_compress.h>
#include <host/tsnc_decompress/tsnc_decompress.h>
#include <host/tsnc_shared/tsnc_assert.h>
#include <host/tsnc_shared/tsnc_error.h>
#include <host/tsnc_shared/tsnc_texture_bundle.h>
#include <host/tsnc_shared/tsnc_types.h>
#include <tsnc_cli_logger.h>
#include <tsnc_command_line.h>
#include <tsnc_job_system.h>
#include <tsnc_timer.h>

#define STBIW_ASSERT(x) TSNC_ASSERT(x)
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <ctype.h>
#include <stb_image/stb_image_write.h>
#include <stdio.h>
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

// Enumeration of the supported format types for dumping latent surfaces.
typedef enum ImageFormatType
{
    IMAGE_FORMAT_TYPE_BMP  = 0,  // dump in BMP format
    IMAGE_FORMAT_TYPE_PNG  = 1,  // dump in PNG format
    IMAGE_FORMAT_TYPE_JPEG = 2   // dump in JPEG format
} ImageFormatType;

typedef enum DecoderBackend
{
    DECODER_BACKEND_CPU = 0,
    DECODER_BACKEND_GPU = 1
} DecoderBackend;

enum
{
    DECODER_GPU_DESCRIPTION_CAPACITY = 512
};

// Parameters controlling data dumping which are driven from the command line interface.
static const char*     s_inputPaths            = NULL;
static const char*     s_outputPath            = NULL;
static bool            s_suppressHeader        = false;
static uint32_t        s_workerThreadCount     = 1;
static uint32_t        s_blocksPerThread       = 8;
static int32_t         s_dumpBcImageJpgQuality = 100;
static ImageFormatType s_dumpBcImageFormat     = IMAGE_FORMAT_TYPE_BMP;
static bool            s_forceOverwrite        = false;
static DecoderBackend  s_backend               = DECODER_BACKEND_CPU;
static bool            s_listGpus              = false;
static const char*     s_gpuName               = NULL;

static const char* getOutputImageExtension()
{
    switch (s_dumpBcImageFormat)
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

static bool formatOutputImagePath(char path[TSNC_MAX_PATH], uint32_t imageIndex, uint32_t mipIndex)
{
    return sprintf_s(path, TSNC_MAX_PATH, "%s" TSNC_PATH_SEPARATOR "tsnc_output_%d_mip_%d.%s", s_outputPath, imageIndex, mipIndex, getOutputImageExtension()) >= 0;
}

// Structure containing parameters to the decode job that runs on the worker threads.
typedef struct DecodeJobParameters
{
    TsncTextureBundle*        textureBundle;
    TsncDecompressionContext* context;
    uint32_t*                 outputImageData[TSNC_COMPRESSION_MAX_OUTPUT_IMAGES];
    uint32_t                  outputImageCount;
    uint32_t                  outputWidth;
    uint32_t                  outputHeight;
    uint32_t                  outputBlockWidth;
    uint32_t                  outputBlockHeight;
    uint32_t                  outputMipLevel;
    uint32_t                  outputTotalMipLevel;
    uint32_t                  latentCount;
    uint32_t                  blocksPerThread;
} DecodeJobParameters;

// Per-latent sampling state, constant across the whole output surface, so
// it is built once per worker rather than per pixel. Holds both selected
// mip levels, their decoded-block cache, and this latent's blend factor.
typedef struct LatentSampleContext
{
    uint64_t*      mipData[2];
    uint32_t       mipWidth[2];
    uint32_t       mipHeight[2];
    uint32_t       blockWidth[2];
    float          blend;
    int32_t        cachedBlockIndex[2];
    TsncColorRgba8 cachedTexels[2][TSNC_BC1_BLOCK_PIXELS];
} LatentSampleContext;

// Sample one latent's covering texel for an output pixel at one mip level.
// The output pixel is mapped into this latent mip's own pixel space, so
// differing latent resolutions are resolved here and nowhere else. Decoded
// blocks are cached because a coarse latent block covers many output pixels.
static TsncColorRgba8 sampleLatentTexel(LatentSampleContext* latentContext, uint32_t mipSampleIndex, uint32_t globalPixelX, uint32_t globalPixelY, uint32_t outputPixelWidth, uint32_t outputPixelHeight)
{
    const uint32_t mipWidth   = latentContext->mipWidth[mipSampleIndex];
    const uint32_t mipHeight  = latentContext->mipHeight[mipSampleIndex];
    const uint32_t blockWidth = latentContext->blockWidth[mipSampleIndex];

    // Pixel-centre mapping into the latent's pixel extent, then clamp so a
    // coordinate of 1.0 stays on the last real texel rather than padding.
    const float    sampleU      = ((float)globalPixelX + 0.5f) / (float)outputPixelWidth;
    const float    sampleV      = ((float)globalPixelY + 0.5f) / (float)outputPixelHeight;
    const uint32_t latentPixelX = TSNC_MIN((uint32_t)(sampleU * (float)mipWidth), mipWidth - 1);
    const uint32_t latentPixelY = TSNC_MIN((uint32_t)(sampleV * (float)mipHeight), mipHeight - 1);

    const uint32_t blockX     = latentPixelX / TSNC_BC1_BLOCK_WIDTH;
    const uint32_t blockY     = latentPixelY / TSNC_BC1_BLOCK_HEIGHT;
    const uint32_t texelX     = latentPixelX % TSNC_BC1_BLOCK_WIDTH;
    const uint32_t texelY     = latentPixelY % TSNC_BC1_BLOCK_HEIGHT;
    const uint32_t blockIndex = (blockY * blockWidth) + blockX;

    // Decode the covering block only when it differs from the cached one.
    if (latentContext->cachedBlockIndex[mipSampleIndex] != (int32_t)blockIndex)
    {
        TsncBc1Block block;
        block.value = latentContext->mipData[mipSampleIndex][blockIndex];

        tsncDecodeBc1Block(&block, latentContext->cachedTexels[mipSampleIndex]);
        latentContext->cachedBlockIndex[mipSampleIndex] = (int32_t)blockIndex;
    }

    return latentContext->cachedTexels[mipSampleIndex][(texelY * TSNC_BC1_BLOCK_WIDTH) + texelX];
}

// Decode job that runs on the worker threads.
static void decodeWorker(void* context, uint32_t jobId, uint32_t threadId)
{
#define TSNC_LERP_U8(A, B, T) ((uint8_t)(((float)(A) + (((float)(B) - (float)(A)) * (T))) + 0.5f))

#define TSNC_BLEND_COLOR_VALUE(OUT_VALUE, A_VALUE, B_VALUE, T) \
    do                                                         \
    {                                                          \
        uint8_t*       outBytes = (uint8_t*)&(OUT_VALUE);      \
        const uint8_t* aBytes   = (const uint8_t*)&(A_VALUE);  \
        const uint8_t* bBytes   = (const uint8_t*)&(B_VALUE);  \
                                                               \
        outBytes[0] = TSNC_LERP_U8(aBytes[0], bBytes[0], (T)); \
        outBytes[1] = TSNC_LERP_U8(aBytes[1], bBytes[1], (T)); \
        outBytes[2] = TSNC_LERP_U8(aBytes[2], bBytes[2], (T)); \
        outBytes[3] = TSNC_LERP_U8(aBytes[3], bBytes[3], (T)); \
    }                                                          \
    while (0)

    TSNC_UNUSED(threadId);

    TsncReturnCode returnCode = TSNC_OK;

    const DecodeJobParameters* parameters = (const DecodeJobParameters*)context;

    // Build the per-latent sampling state once. Mip selection and surface
    // data pointers are constant across every output pixel, so there is no
    // reason to recompute them inside the pixel loop.
    LatentSampleContext latentContexts[TSNC_TEXTURE_BUNDLE_MAX_LATENTS];

    for (uint32_t currentLatentIndex = 0; currentLatentIndex < parameters->latentCount; ++currentLatentIndex)
    {
        TsncLatentSurface* currentLatentSurface         = NULL;
        uint32_t           currentLatentSurfaceMipCount = 0;

        returnCode = tsncTextureBundleGetLatentSurfaceAtIndex(parameters->textureBundle, currentLatentIndex, &currentLatentSurface);
        TSNC_ASSERT(returnCode == TSNC_OK);

        returnCode = tsncLatentSurfaceGetMipCount(currentLatentSurface, &currentLatentSurfaceMipCount);
        TSNC_ASSERT(returnCode == TSNC_OK);
        TSNC_ASSERT(currentLatentSurfaceMipCount > 0);

        // Select the continuous latent mip level that matches the requested
        // output mip level. mipCount - 1 makes a fraction of 1.0 map to the
        // last valid mip rather than one past the end.
        const float    currentLatentSurfaceMipFraction = (float)parameters->outputMipLevel / (float)parameters->outputTotalMipLevel;
        const float    currentLatentSurfaceMip         = currentLatentSurfaceMipFraction * (float)(currentLatentSurfaceMipCount - 1);
        const uint32_t currentLatentSurfaceMip0        = TSNC_MIN((uint32_t)currentLatentSurfaceMip, currentLatentSurfaceMipCount - 1);
        const uint32_t currentLatentSurfaceMip1        = TSNC_MIN(currentLatentSurfaceMip0 + 1, currentLatentSurfaceMipCount - 1);
        const float    currentLatentSurfaceMipBlend    = currentLatentSurfaceMip - (float)currentLatentSurfaceMip0;

        TSNC_ASSERT(!TSNC_IS_NAN(currentLatentSurfaceMipBlend));
        TSNC_ASSERT(currentLatentSurfaceMipBlend >= 0.0f);
        TSNC_ASSERT(currentLatentSurfaceMipBlend <= 1.0f);

        latentContexts[currentLatentIndex].blend = currentLatentSurfaceMipBlend;

        const uint32_t selectedMipLevels[2] = {currentLatentSurfaceMip0, currentLatentSurfaceMip1};

        for (uint32_t currentMipSampleIndex = 0; currentMipSampleIndex < 2; ++currentMipSampleIndex)
        {
            uint32_t  mipWidth  = 0;
            uint32_t  mipHeight = 0;
            uint64_t* mipData   = NULL;

            returnCode = tsncGetMipDimensionsForMipLevel(currentLatentSurface, selectedMipLevels[currentMipSampleIndex], &mipWidth, &mipHeight);
            TSNC_ASSERT(returnCode == TSNC_OK);

            returnCode = tsncLatentSurfaceGetDataForMipLevel(currentLatentSurface, selectedMipLevels[currentMipSampleIndex], (void**)&mipData);
            TSNC_ASSERT(returnCode == TSNC_OK);

            latentContexts[currentLatentIndex].mipData[currentMipSampleIndex]          = mipData;
            latentContexts[currentLatentIndex].mipWidth[currentMipSampleIndex]         = mipWidth;
            latentContexts[currentLatentIndex].mipHeight[currentMipSampleIndex]        = mipHeight;
            latentContexts[currentLatentIndex].blockWidth[currentMipSampleIndex]       = TSNC_ALIGN_UP(mipWidth, TSNC_BC1_BLOCK_WIDTH) / TSNC_BC1_BLOCK_WIDTH;
            latentContexts[currentLatentIndex].cachedBlockIndex[currentMipSampleIndex] = -1;
        }
    }

    for (uint32_t currentBlockJobIndex = 0; currentBlockJobIndex < parameters->blocksPerThread; ++currentBlockJobIndex)
    {
        const uint32_t currentJobIndex = ((jobId * parameters->blocksPerThread) + currentBlockJobIndex);
        const uint32_t currentOutputX  = currentJobIndex % parameters->outputBlockWidth;
        const uint32_t currentOutputY  = currentJobIndex / parameters->outputBlockWidth;

        // Check the values are inside the valid range of blocks. If not,
        // then exit from the worker early.
        if (currentOutputY >= parameters->outputBlockHeight)
        {
            continue;
        }

        const uint32_t outputBlockStartX = currentOutputX * TSNC_BC1_BLOCK_WIDTH;
        const uint32_t outputBlockStartY = currentOutputY * TSNC_BC1_BLOCK_HEIGHT;

        // Decode every pixel of this output block. Each latent is sampled at
        // this pixel's position, at that latent's own resolution, then the
        // two mip samples are blended before the MLP evaluates the pixel.
        TsncColorRgba8 outColors0[TSNC_BC1_BLOCK_PIXELS];
        TsncColorRgba8 outColors1[TSNC_BC1_BLOCK_PIXELS];
        TsncColorRgba8 outColors2[TSNC_BC1_BLOCK_PIXELS];
        TsncColorRgba8 outColors3[TSNC_BC1_BLOCK_PIXELS];

        for (uint32_t currentPixelY = 0; currentPixelY < TSNC_BC1_BLOCK_HEIGHT; ++currentPixelY)
        {
            for (uint32_t currentPixelX = 0; currentPixelX < TSNC_BC1_BLOCK_WIDTH; ++currentPixelX)
            {
                const uint32_t globalPixelX = outputBlockStartX + currentPixelX;
                const uint32_t globalPixelY = outputBlockStartY + currentPixelY;

                TsncColorRgba8 latentSamples[TSNC_TEXTURE_BUNDLE_MAX_LATENTS];

                for (uint32_t currentLatentIndex = 0; currentLatentIndex < TSNC_TEXTURE_BUNDLE_MAX_LATENTS; ++currentLatentIndex)
                {
                    if (currentLatentIndex < parameters->latentCount)
                    {
                        LatentSampleContext* latentContext = &latentContexts[currentLatentIndex];

                        const TsncColorRgba8 mip0Sample = sampleLatentTexel(latentContext, 0, globalPixelX, globalPixelY, parameters->outputWidth, parameters->outputHeight);
                        const TsncColorRgba8 mip1Sample = sampleLatentTexel(latentContext, 1, globalPixelX, globalPixelY, parameters->outputWidth, parameters->outputHeight);

                        TSNC_BLEND_COLOR_VALUE(latentSamples[currentLatentIndex].value, mip0Sample.value, mip1Sample.value, latentContext->blend);
                    }
                    else
                    {
                        latentSamples[currentLatentIndex].value = 0;
                    }
                }

                const uint32_t currentPixelIndex = (currentPixelY * TSNC_BC1_BLOCK_WIDTH) + currentPixelX;

                returnCode = tsncDecompressPixelUncompressed(parameters->context,
                                                             latentSamples[0],
                                                             latentSamples[1],
                                                             latentSamples[2],
                                                             latentSamples[3],
                                                             &outColors0[currentPixelIndex],
                                                             &outColors1[currentPixelIndex],
                                                             &outColors2[currentPixelIndex],
                                                             &outColors3[currentPixelIndex]);
                TSNC_ASSERT(returnCode == TSNC_OK);
            }
        }

        // Write the output colors to the correct places in the decompressed images.
        for (uint32_t currentOutputImageIndex = 0; currentOutputImageIndex < parameters->outputImageCount; ++currentOutputImageIndex)
        {
            uint32_t* imageBaseAddress = parameters->outputImageData[currentOutputImageIndex];

            if ((outputBlockStartX >= parameters->outputWidth) || (outputBlockStartY >= parameters->outputHeight))
            {
                continue;
            }

            const uint32_t pixelWidth  = TSNC_MIN(parameters->outputWidth - outputBlockStartX, TSNC_BC1_BLOCK_WIDTH);
            const uint32_t pixelHeight = TSNC_MIN(parameters->outputHeight - outputBlockStartY, TSNC_BC1_BLOCK_HEIGHT);

            for (uint32_t currentPixelY = 0; currentPixelY < pixelHeight; ++currentPixelY)
            {
                for (uint32_t currentPixelX = 0; currentPixelX < pixelWidth; ++currentPixelX)
                {
                    const uint32_t inputPixelIndex  = currentPixelY * TSNC_BC1_BLOCK_WIDTH + currentPixelX;
                    const uint32_t outputX          = outputBlockStartX + currentPixelX;
                    const uint32_t outputY          = outputBlockStartY + currentPixelY;
                    const uint32_t outputPixelIndex = outputY * parameters->outputWidth + outputX;

                    if (currentOutputImageIndex == 0)
                    {
                        imageBaseAddress[outputPixelIndex] = outColors0[inputPixelIndex].value;
                    }
                    else if (currentOutputImageIndex == 1)
                    {
                        imageBaseAddress[outputPixelIndex] = outColors1[inputPixelIndex].value;
                    }
                    else if (currentOutputImageIndex == 2)
                    {
                        imageBaseAddress[outputPixelIndex] = outColors2[inputPixelIndex].value;
                    }
                    else if (currentOutputImageIndex == 3)
                    {
                        imageBaseAddress[outputPixelIndex] = outColors3[inputPixelIndex].value;
                    }
                }
            }
        }
    }

#undef TSNC_BLEND_COLOR_VALUE
#undef TSNC_LERP_U8
}

static void freeOutputImages(DecodeJobParameters* parameters)
{
    for (uint32_t currentImageIndex = 0; currentImageIndex < parameters->outputImageCount; ++currentImageIndex)
    {
        free(parameters->outputImageData[currentImageIndex]);
        parameters->outputImageData[currentImageIndex] = NULL;
    }
}

static TsncReturnCode decodeTextureBundle(TsncJobSystem* jobSystem, TsncTextureBundle* textureBundle, uint32_t selectedGpuIndex, const char* selectedGpuName, TsncCliLogger* logger)
{
    if (s_backend == DECODER_BACKEND_CPU)
        TSNC_RETURN_ON_ERROR(jobSystem, TSNC_ERROR_NULL_POINTER);
    TSNC_RETURN_ON_ERROR(textureBundle, TSNC_ERROR_NULL_POINTER);

    TsncReturnCode returnCode = TSNC_OK;

    uint32_t latentCount = 0;
    returnCode           = tsncTextureBundleGetLatentCount(textureBundle, &latentCount);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    TsncLatentSurface* baseLatentSurface = NULL;
    uint32_t           outputWidth       = 0;
    uint32_t           outputHeight      = 0;
    uint32_t           outputMipCount    = 0;

    // Get the first latent image, we can use this to compute the dimensions for the
    // output textures we are producing.
    returnCode = tsncTextureBundleGetLatentSurfaceAtIndex(textureBundle, 0, &baseLatentSurface);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncLatentSurfaceGetWidth(baseLatentSurface, &outputWidth);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncLatentSurfaceGetHeight(baseLatentSurface, &outputHeight);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    returnCode = tsncLatentSurfaceGetMipCount(baseLatentSurface, &outputMipCount);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);

    uint32_t totalImageCount = 0;
    returnCode               = tsncTextureBundleGetOutputTextureCount(textureBundle, &totalImageCount);
    TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    TSNC_RETURN_ON_ERROR(totalImageCount <= TSNC_COMPRESSION_MAX_OUTPUT_IMAGES, TSNC_ERROR_INVALID_FORMAT);

    TsncDecompressionContext context    = {};
    GpuDecodeContext*        gpuContext = NULL;
    if (s_backend == DECODER_BACKEND_CPU)
    {
        returnCode = tsncDecompressCreateContext(textureBundle, &context);
        TSNC_RETURN_ON_ERROR(returnCode == TSNC_OK, returnCode);
    }
    else
    {
        char gpuDescription[DECODER_GPU_DESCRIPTION_CAPACITY];

        tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_SPINNER, "Initializing GPU decoder");
        returnCode = gpuDecodeContextCreate(textureBundle, selectedGpuIndex, totalImageCount, outputWidth, outputHeight, gpuDescription, TSNC_ARRAY_ELEMENT_COUNT(gpuDescription), logger, &gpuContext);
        if (returnCode != TSNC_OK)
        {
            tsncCliLoggerFailTask(logger, "%s", selectedGpuName);
            return returnCode;
        }
        tsncCliLoggerCompleteTask(logger, "%s (%s)", selectedGpuName, gpuDescription);
    }

    bool overwriteAll = s_forceOverwrite;
    for (uint32_t currentMipIndex = 0; currentMipIndex < outputMipCount; ++currentMipIndex)
    {
        const uint32_t currentMipWidth          = TSNC_MAX(outputWidth >> currentMipIndex, 1);
        const uint32_t currentMipHeight         = TSNC_MAX(outputHeight >> currentMipIndex, 1);
        const uint32_t currentOutputBlockWidth  = TSNC_ALIGN_UP(currentMipWidth, TSNC_BC1_BLOCK_WIDTH) / TSNC_BC1_BLOCK_WIDTH;
        const uint32_t currentOutputBlockHeight = TSNC_ALIGN_UP(currentMipHeight, TSNC_BC1_BLOCK_HEIGHT) / TSNC_BC1_BLOCK_HEIGHT;
        const uint32_t blockCount               = TSNC_MAX(currentOutputBlockWidth, 1) * TSNC_MAX(currentOutputBlockHeight, 1);
        const uint32_t blocksPerThread          = TSNC_MIN(blockCount, s_blocksPerThread);  // degrade blocks per thread as we get to small counts.

        char     outputImagePaths[TSNC_COMPRESSION_MAX_OUTPUT_IMAGES][TSNC_MAX_PATH];
        bool     writeOutputImages[TSNC_COMPRESSION_MAX_OUTPUT_IMAGES] = {};
        uint32_t writeOutputImageCount                                 = 0;
        for (uint32_t currentOutputImageIndex = 0; currentOutputImageIndex < totalImageCount; ++currentOutputImageIndex)
        {
            if (!formatOutputImagePath(outputImagePaths[currentOutputImageIndex], currentOutputImageIndex, currentMipIndex))
            {
                gpuDecodeContextDestroy(gpuContext);
                return TSNC_ERROR_INVALID_ARGUMENT;
            }

            returnCode = tsncCommandLineConfirmOutputFileOverwrite(outputImagePaths[currentOutputImageIndex], &overwriteAll, &writeOutputImages[currentOutputImageIndex]);
            if (returnCode != TSNC_OK)
            {
                gpuDecodeContextDestroy(gpuContext);
                return returnCode;
            }
            if (writeOutputImages[currentOutputImageIndex])
                writeOutputImageCount++;
        }

        if (writeOutputImageCount == 0)
        {
            tsncCliLoggerWriteWarning(logger, "Warning: Skipped mip %u/%u (%ux%u): all output files were kept.\n", currentMipIndex + 1, outputMipCount, currentMipWidth, currentMipHeight);
            continue;
        }

        char evaluationLabel[128];
        sprintf_s(evaluationLabel, TSNC_ARRAY_ELEMENT_COUNT(evaluationLabel), "Evaluating mip %u/%u (%ux%u)", currentMipIndex + 1, outputMipCount, currentMipWidth, currentMipHeight);
        tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_SPINNER, evaluationLabel);

        // Create a set of job parameters to decode the output images for this mip level.
        DecodeJobParameters decoderParams = {};
        decoderParams.textureBundle       = textureBundle;
        decoderParams.context             = s_backend == DECODER_BACKEND_CPU ? &context : NULL;
        decoderParams.outputImageCount    = totalImageCount;
        for (uint32_t currentImageIndex = 0; currentImageIndex < totalImageCount; ++currentImageIndex)
        {
            decoderParams.outputImageData[currentImageIndex] = (uint32_t*)malloc(currentMipWidth * currentMipHeight * sizeof(TsncColorRgba8));
            if (!decoderParams.outputImageData[currentImageIndex])
            {
                tsncCliLoggerFailTask(logger, "out of memory");
                freeOutputImages(&decoderParams);
                gpuDecodeContextDestroy(gpuContext);
                return TSNC_ERROR_OUT_OF_MEMORY;
            }
        }
        decoderParams.outputWidth         = currentMipWidth;
        decoderParams.outputHeight        = currentMipHeight;
        decoderParams.outputBlockWidth    = currentOutputBlockWidth;
        decoderParams.outputBlockHeight   = currentOutputBlockHeight;
        decoderParams.outputMipLevel      = currentMipIndex;
        decoderParams.outputTotalMipLevel = outputMipCount;
        decoderParams.latentCount         = latentCount;
        decoderParams.blocksPerThread     = blocksPerThread;

        if (s_backend == DECODER_BACKEND_GPU)
        {
            returnCode = gpuDecodeMipLevel(gpuContext, currentMipWidth, currentMipHeight, currentMipIndex, outputMipCount, decoderParams.outputImageData);
            if (returnCode != TSNC_OK)
            {
                tsncCliLoggerFailTask(logger, "GPU dispatch failed");
                freeOutputImages(&decoderParams);
                gpuDecodeContextDestroy(gpuContext);
                return returnCode;
            }
        }
        else
        {
            tsncAddJobMany(jobSystem, decodeWorker, &decoderParams, blockCount / blocksPerThread);
            tsncWaitAll(jobSystem);
        }
        tsncCliLoggerCompleteTask(logger, NULL);

        char writingLabel[128];
        sprintf_s(writingLabel, TSNC_ARRAY_ELEMENT_COUNT(writingLabel), "Writing files for mip %u/%u", currentMipIndex + 1, outputMipCount);
        tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_SPINNER, writingLabel);

        // Store the images to files.
        for (uint32_t currentOutputImageIndex = 0; currentOutputImageIndex < totalImageCount; ++currentOutputImageIndex)
        {
            if (!writeOutputImages[currentOutputImageIndex])
                continue;

            const char* path = outputImagePaths[currentOutputImageIndex];

            // Dump the BC images to a file.
            int32_t imageWritten = 0;
            switch (s_dumpBcImageFormat)
            {
            case IMAGE_FORMAT_TYPE_BMP:
                imageWritten = stbi_write_bmp(path, currentMipWidth, currentMipHeight, TSNC_BC1_CHANNELS, decoderParams.outputImageData[currentOutputImageIndex]);
                break;
            case IMAGE_FORMAT_TYPE_JPEG:
                imageWritten = stbi_write_jpg(path, currentMipWidth, currentMipHeight, TSNC_BC1_CHANNELS, decoderParams.outputImageData[currentOutputImageIndex], s_dumpBcImageJpgQuality);
                break;
            case IMAGE_FORMAT_TYPE_PNG:
                imageWritten = stbi_write_png(path, currentMipWidth, currentMipHeight, TSNC_BC1_CHANNELS, decoderParams.outputImageData[currentOutputImageIndex], TSNC_BC1_CHANNELS * currentMipWidth);
                break;
            }
            if (!imageWritten)
            {
                tsncCliLoggerFailTask(logger, "could not write %s", path);
                freeOutputImages(&decoderParams);
                gpuDecodeContextDestroy(gpuContext);
                return TSNC_ERROR_IO;
            }
        }

        freeOutputImages(&decoderParams);
        tsncCliLoggerCompleteTask(logger, NULL);

        for (uint32_t currentOutputImageIndex = 0; currentOutputImageIndex < totalImageCount; ++currentOutputImageIndex)
        {
            if (writeOutputImages[currentOutputImageIndex])
                tsncCliLoggerWriteOutputFile(logger, outputImagePaths[currentOutputImageIndex]);
        }
    }

    gpuDecodeContextDestroy(gpuContext);

    return TSNC_OK;
}

// Argument handlers.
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

static TsncReturnCode workerThreadsCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    s_workerThreadCount = arguments[0].value.intValue;
    return TSNC_OK;
}

static TsncReturnCode blocksCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    s_blocksPerThread = arguments[0].value.intValue;
    return TSNC_OK;
}

static TsncReturnCode formatCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    if (!strcmp(arguments[0].value.stringValue, "bmp"))
    {
        s_dumpBcImageFormat = IMAGE_FORMAT_TYPE_BMP;
    }
    else if (!strcmp(arguments[0].value.stringValue, "jpg"))
    {
        s_dumpBcImageFormat = IMAGE_FORMAT_TYPE_JPEG;
    }
    else if (!strcmp(arguments[0].value.stringValue, "jpeg"))
    {
        s_dumpBcImageFormat = IMAGE_FORMAT_TYPE_JPEG;
    }
    else if (!strcmp(arguments[0].value.stringValue, "png"))
    {
        s_dumpBcImageFormat = IMAGE_FORMAT_TYPE_PNG;
    }

    return TSNC_OK;
}

static TsncReturnCode jpegQualityCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    if (0 <= arguments[0].value.intValue && arguments[0].value.intValue <= 100)
    {
        s_dumpBcImageJpgQuality = arguments[0].value.intValue;
        return TSNC_OK;
    }

    return TSNC_ERROR_INVALID_ARGUMENT;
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

static TsncReturnCode backendCallback(void* userContext, int32_t argumentCount, const TsncArgument* arguments)
{
    TSNC_UNUSED(userContext);
    TSNC_UNUSED(argumentCount);

    if (stringsEqualIgnoreCase(arguments[0].value.stringValue, "cpu"))
    {
        s_backend = DECODER_BACKEND_CPU;
        return TSNC_OK;
    }
    if (stringsEqualIgnoreCase(arguments[0].value.stringValue, "gpu"))
    {
        s_backend = DECODER_BACKEND_GPU;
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
    tsncCliLoggerWriteHeader(logger, "tsnc_decoder");
}

static const TsncCommandLineArgumentSpecification s_pathArgument[] = {{TSNC_ARG_PATH, "path"}};

static const TsncCommandLineArgumentSpecification s_workerThreadArgument[] = {{TSNC_ARG_INT, "threads"}};

static const TsncCommandLineArgumentSpecification s_blocksArgument[] = {{TSNC_ARG_INT, "blocks"}};

static const TsncCommandLineArgumentSpecification s_formatArgument[] = {{TSNC_ARG_STRING, "format"}};

static const TsncCommandLineArgumentSpecification s_qualityArgument[] = {{TSNC_ARG_INT, "quality"}};

static const TsncCommandLineArgumentSpecification s_backendArgument[] = {{TSNC_ARG_STRING, "backend"}};

static const TsncCommandLineArgumentSpecification s_gpuArgument[] = {{TSNC_ARG_STRING, "name"}};

static const TsncCommandLineDefinition s_commands[] = {

    {"force", "f", NULL, 0, TSNC_COMMAND_LINE_ONCE, forceOverwriteCallback, "Overwrite existing output files without prompting."},
    {"silent", "S", NULL, 0, TSNC_COMMAND_LINE_ONCE, suppressHeaderCallback, "Suppress header output during decoding."},
    {"backend", "BE", s_backendArgument, 1, TSNC_COMMAND_LINE_ONCE, backendCallback, "Select the decoding backend. Valid values are 'cpu' and 'gpu'. The default is 'cpu'."},
    {"gpu-list", "GL", NULL, 0, TSNC_COMMAND_LINE_ONCE, gpuListCallback, "List GPUs that can run the decoder and exit."},
    {"gpu", "G", s_gpuArgument, 1, TSNC_COMMAND_LINE_ONCE, gpuCallback, "Select a GPU by the name reported by --gpu-list. The default is 'gpu-0'."},
    {"output", "O", s_pathArgument, 1, TSNC_COMMAND_LINE_ONCE, outputCallback, "Output folder path to write decoded images to."},
    {"worker-threads", "WT", s_workerThreadArgument, 1, TSNC_COMMAND_LINE_ONCE, workerThreadsCallback, "Specify number of worker threads to use for decoding. Default is 1."},
    {"blocks", "B", s_blocksArgument, 1, TSNC_COMMAND_LINE_ONCE, blocksCallback, "Specify number of BC1 blocks to process in a batch on a thread. Default is 8."},
    {"format", "F", s_formatArgument, 1, TSNC_COMMAND_LINE_ONCE, formatCallback, "Specify the format to use for writing the decompressed images. Default is 'bmp'"},
    {"jpg-quality", "Q", s_qualityArgument, 1, TSNC_COMMAND_LINE_ONCE, jpegQualityCallback, "Specify the quality level to use when writing JPEG images. Default is '100'"}};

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

static int32_t runDecoder(int32_t argc, const char** argv, TsncCliLogger* logger)
{
    if (argc < 2)
    {
        printIntelCopyrightHeader(logger);
        tsncCommandLinePrintUsage(argv[0], s_commands, TSNC_ARRAY_ELEMENT_COUNT(s_commands));
        return 1;
    }

    TsncReturnCode returnCode = TSNC_OK;

    const bool    hasInputPath              = argv[1][0] != '-';
    const int32_t firstCommandArgumentIndex = hasInputPath ? 2 : 1;

    returnCode = tsncCommandLineParse(argc - firstCommandArgumentIndex, &argv[firstCommandArgumentIndex], s_commands, TSNC_ARRAY_ELEMENT_COUNT(s_commands), NULL);

    if (returnCode != TSNC_OK)
    {
        printIntelCopyrightHeader(logger);
        tsncCliLoggerWriteError(logger, "Error: %s\n\n", tsncCommandLineParseResultToString(returnCode));
        tsncCommandLinePrintUsage(argv[0], s_commands, TSNC_ARRAY_ELEMENT_COUNT(s_commands));
        return 1;
    }

    if (s_listGpus)
    {
        printIntelCopyrightHeader(logger);
        if (argc > 2)
            tsncCliLoggerWriteWarning(logger, "Warning: Other arguments are not valid with --gpu-list and will be ignored.\n");
        return gpuDecodeListGpus(logger);
    }

    if (!hasInputPath)
    {
        printIntelCopyrightHeader(logger);
        tsncCliLoggerWriteError(logger, "Error: No input texture bundle specified.\n\n");
        tsncCommandLinePrintUsage(argv[0], s_commands, TSNC_ARRAY_ELEMENT_COUNT(s_commands));
        return 1;
    }

    const char* selectedGpuName  = s_gpuName ? s_gpuName : "gpu-0";
    uint32_t    selectedGpuIndex = 0;
    if ((s_backend == DECODER_BACKEND_GPU || s_gpuName) && !gpuDecodeParseGpuName(selectedGpuName, &selectedGpuIndex))
    {
        tsncCliLoggerWriteError(logger, "Error: Invalid GPU name '%s'. Use --gpu-list to list valid GPU names.\n", selectedGpuName);
        return 1;
    }

    s_inputPaths     = argv[1];
    FILE* fileExists = NULL;
    fopen_s(&fileExists, s_inputPaths, "rb");
    if (fileExists == NULL)
    {
        printIntelCopyrightHeader(logger);
        tsncCliLoggerWriteError(logger, "Error: %s not found.\n", s_inputPaths);
        return TSNC_ERROR_FILE_NOT_FOUND;
    }
    fclose(fileExists);

    tsncCliLoggerSetSilent(logger, s_suppressHeader);
    if (!s_suppressHeader)
    {
        printIntelCopyrightHeader(logger);
    }

    // Make sure output directory is valid.
    tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_SPINNER, "Preparing output directory");
    returnCode = ensureDirectory(s_outputPath);
    if (returnCode != TSNC_OK)
    {
        tsncCliLoggerFailTask(logger, "%s", s_outputPath ? s_outputPath : "no output path specified");
        return returnCode;
    }
    tsncCliLoggerCompleteTask(logger, "%s", s_outputPath);

    // Open the TSNC file and read the contents into a memory buffer.
    tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_SPINNER, "Loading texture bundle");
    tsncCliLoggerUpdateTask(logger, "%s", s_inputPaths);
    FILE* file = NULL;
    fopen_s(&file, s_inputPaths, "rb");
    if (!file)
    {
        tsncCliLoggerFailTask(logger, "file not found");
        return TSNC_ERROR_FILE_NOT_FOUND;
    }

    fseek(file, 0, SEEK_END);
    int64_t bufferSize = ftell(file);
    fseek(file, 0, SEEK_SET);
    if (bufferSize <= 0)
    {
        fclose(file);
        tsncCliLoggerFailTask(logger, "file is empty");
        return TSNC_ERROR_FILE_NOT_FOUND;
    }

    void* buffer = malloc(bufferSize);
    if (!buffer)
    {
        fclose(file);
        tsncCliLoggerFailTask(logger, "out of memory");
        return TSNC_ERROR_OUT_OF_MEMORY;
    }

    const size_t readElements = fread_s(buffer, bufferSize, bufferSize, 1, file);
    fclose(file);
    if (readElements != 1)
    {
        free(buffer);
        tsncCliLoggerFailTask(logger, "could not read file");
        return TSNC_ERROR_IO;
    }

    // Create a texture bundle from the buffer we read into memory.
    TsncTextureBundle textureBundle;
    returnCode = tsncTextureBundleCreateFromBuffer(buffer, bufferSize, &textureBundle);
    if (returnCode != TSNC_OK)
    {
        free(buffer);
        tsncCliLoggerFailTask(logger, "invalid texture bundle");
        return returnCode;
    }
    tsncCliLoggerCompleteTask(logger, "%lld bytes", (long long)bufferSize);

    TsncTimer timer;
    tsncTimerStart(&timer);

    TsncJobSystem* jobSystem = NULL;
    if (s_backend == DECODER_BACKEND_CPU)
    {
        tsncCliLoggerBeginTask(logger, TSNC_CLI_TASK_MODE_SPINNER, "Initializing CPU decoder");
        TsncJobSystemConfig jobSystemConfig;
        jobSystemConfig.maxJobs     = 200;
        jobSystemConfig.workerCount = s_workerThreadCount;
        jobSystem                   = tsncJobSystemCreate(&jobSystemConfig);
        if (!jobSystem)
        {
            free(buffer);
            tsncCliLoggerFailTask(logger, "out of memory");
            return TSNC_ERROR_OUT_OF_MEMORY;
        }
        tsncCliLoggerCompleteTask(logger, "%u worker threads", s_workerThreadCount);
    }

    returnCode = decodeTextureBundle(jobSystem, &textureBundle, selectedGpuIndex, selectedGpuName, logger);
    if (jobSystem)
        tsncJobSystemDestroy(jobSystem);
    if (returnCode != TSNC_OK)
    {
        free(buffer);
        return returnCode;
    }

    const uint64_t decodeTime = tsncTimerStop(&timer);
    char           decodeDuration[64];
    tsncCliLoggerFormatDuration(decodeTime, decodeDuration, TSNC_ARRAY_ELEMENT_COUNT(decodeDuration));
    tsncCliLoggerWriteStatus(logger, "Decode completed in %s\n", decodeDuration);

    free(buffer);

    return TSNC_OK;
}

int32_t main(int32_t argc, const char** argv)
{
    TsncCliLogger* logger     = tsncCliLoggerCreate(false);
    const int32_t  returnCode = runDecoder(argc, argv, logger);
    tsncCliLoggerDestroy(logger);
    return returnCode;
}
