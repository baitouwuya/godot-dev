// This file is part of the FidelityFX SDK.
//
// Copyright (C) 2024 Advanced Micro Devices, Inc.
// 
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files(the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and /or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions :
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.

#pragma once

#include <stdint.h>

typedef struct Fsr3UpscalerRcasConstants {

    uint32_t                    rcasConfig[4];
} FfxRcasConstants;

typedef struct Fsr3UpscalerSpdConstants {

    uint32_t                    mips;
    uint32_t                    numworkGroups;
    uint32_t                    workGroupOffset[2];
    uint32_t                    renderSize[2];
} Fsr3UpscalerSpdConstants;

typedef struct Fsr3UpscalerGenerateReactiveConstants
{
    float       scale;
    float       threshold;
    float       binaryValue;
    uint32_t    flags;

} Fsr3UpscalerGenerateReactiveConstants;

// Constants for FSR3 Upscaler dispatches. Keep in sync with cbFSR3Upscaler in the shader callbacks.
typedef struct Fsr3UpscalerConstants {

    int32_t                     renderSize[2];
    int32_t                     previousFrameRenderSize[2];
    
    int32_t                     upscaleSize[2];
    int32_t                     previousFrameUpscaleSize[2];
    
    int32_t                     maxRenderSize[2];
    int32_t                     maxUpscaleSize[2];

    float                       deviceToViewDepth[4];

    float                       jitterOffset[2];
    float                       previousFrameJitterOffset[2];

    float                       motionVectorScale[2];
    float                       downscaleFactor[2];

    float                       motionVectorJitterCancellation[2];
    float                       tanHalfFOV;
    float                       jitterPhaseCount;

    float                       deltaTime;
    float                       deltaPreExposure;
    float                       viewSpaceToMetersFactor;    
    float                       frameIndex;

    float                       velocityFactor;
    float                       reactivenessScale;
    float                       shadingChangeScale;
    float                       accumulationAddedPerFrame;
    float                       minDisocclusionAccumulation;
} Fsr3UpscalerConstants;
