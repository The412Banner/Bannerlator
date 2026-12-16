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

#ifndef FFX_FRAMEINTERPOLATION_INPAINTING_H
#define FFX_FRAMEINTERPOLATION_INPAINTING_H

FfxFloat32x4 ComputeInpaintingLevel(FfxFloat32x2 fUv, const FfxInt32 iMipLevel, const FfxInt32x2 iTexSize)
{
    BilinearSamplingData bilinearInfo = GetBilinearSamplingData(fUv, iTexSize);

    FfxFloat32x4 fColor = FfxFloat32x4(0.0, 0.0, 0.0, 0.0);

    for (FfxInt32 iSampleIndex = 0; iSampleIndex < 4; iSampleIndex++) {

        const FfxInt32x2 iOffset = bilinearInfo.iOffsets[iSampleIndex];
        const FfxInt32x2 iSamplePos = bilinearInfo.iBasePos + iOffset;

        if (IsOnScreen(iSamplePos, iTexSize)) {

            FfxFloat32x4 fSample = LoadInpaintingPyramid(iMipLevel, iSamplePos);

            const FfxFloat32 fWeight = bilinearInfo.fWeights[iSampleIndex] * FfxFloat32(fSample.w > 0.0f);

            fColor += FfxFloat32x4(fSample.rgb * fWeight, fWeight);
        }
    }

    return fColor;
}

FfxFloat32x3 ComputeInpainting(FfxInt32x2 iPxPos)
{
    FfxFloat32x2 fUv = (iPxPos + 0.5f) / (DisplaySize());

    FfxFloat32x4 fColor = FfxFloat32x4(0.0, 0.0, 0.0, 0.0);
    FfxFloat32 fWeightSum = 0.0f;
    FfxInt32x2 iTexSize = DisplaySize();

    for (FfxInt32 iMipLevel = 0; iMipLevel < 10; iMipLevel++) {

        iTexSize /= 2;

        FfxFloat32x4 fMipColor = ComputeInpaintingLevel(fUv, iMipLevel, iTexSize);

        if (fMipColor.w > 0.0f) {
            const FfxFloat32x3 fNormalizedMipColor = fMipColor.rgb / fMipColor.w;
            const FfxFloat32 fMipWeight = ffxPow(1.0f - iMipLevel / 10.0f, 3.0f) * fMipColor.w;

            fColor += FfxFloat32x4(fNormalizedMipColor, 1.0f) * fMipWeight;
        }
    }

    return fColor.rgb / fColor.w;
}

void drawDebugTearLines(FfxInt32x2 iPxPos, inout FfxFloat32x3 fColor, inout FfxBoolean bWriteColor)
{
    if (iPxPos.x < 16)
    {
        fColor.g = 1.f;
        bWriteColor = true;
    }
    else if (iPxPos.x > DisplaySize().x - 16)
    {
        fColor += GetDebugBarColor();
        bWriteColor = true;
    }

}

void drawDebugResetIndicators(FfxInt32x2 iPxPos, inout FfxFloat32x3 fColor, inout FfxBoolean bWriteColor)
{
    if (iPxPos.y < 32 && Reset())
    {
        fColor.r    = 1.f;
        bWriteColor = true;
    }
    else if (iPxPos.y > 32 && iPxPos.y < 64 && HasSceneChanged())
    {
        fColor.b    = 1.f;
        bWriteColor = true;
    }
}

// Machlator: how much of the scene shows through the UI at a pixel, 0 (opaque UI) .. 1 (no UI), from the frame without the
// UI and the one with it: the slope of the second over the first in five taps around the pixel (a translucent UI scales
// the scene's contrast by it). Where the scene is flat the slope says nothing and a guess from the pixel itself takes over:
// the least coverage that explains the change, times two.
FfxFloat32 MlrSceneShareUnderUi(FfxInt32x2 iPxPos, FfxFloat32x3 fScene, FfxFloat32x3 fPresent)
{
    const FfxInt32x2 iMax = DisplaySize() - FfxInt32x2(1, 1);
    FfxFloat32x3 fSumS  = fScene;
    FfxFloat32x3 fSumP  = fPresent;
    FfxFloat32x3 fSumSS = fScene * fScene;
    FfxFloat32x3 fSumSP = fScene * fPresent;
    for (FfxInt32 i = 0; i < 4; i++)
    {
        const FfxInt32x2   iOffset = FfxInt32x2((i & 1) * 4 - 2, (i >> 1) * 4 - 2);
        const FfxInt32x2   iPos    = clamp(iPxPos + iOffset, FfxInt32x2(0, 0), iMax);
        const FfxFloat32x3 fS      = LoadCurrentBackbuffer(iPos).rgb;
        const FfxFloat32x3 fP      = LoadPresentBackbuffer(iPos).rgb;
        fSumS += fS;
        fSumP += fP;
        fSumSS += fS * fS;
        fSumSP += fS * fP;
    }
    const FfxFloat32x3 fOnes = FfxFloat32x3(1.0f, 1.0f, 1.0f);
    const FfxFloat32   fCov  = dot(fSumSP * 0.2f - fSumS * fSumP * 0.04f, fOnes);
    const FfxFloat32   fVar  = dot(fSumSS * 0.2f - fSumS * fSumS * 0.04f, fOnes);

    const FfxFloat32x3 fUp     = (fPresent - fScene) / ffxMax(fOnes - fScene, FfxFloat32x3(0.001f, 0.001f, 0.001f));
    const FfxFloat32x3 fDown   = (fScene - fPresent) / ffxMax(fScene, FfxFloat32x3(0.001f, 0.001f, 0.001f));
    const FfxFloat32x3 fChange = ffxMax(fUp, fDown);  // the other one is negative
    const FfxFloat32   fLeastCoverage = ffxSaturate(ffxMax(fChange.r, ffxMax(fChange.g, fChange.b)));

    const FfxFloat32 fGuess = ffxSaturate(1.0f - 2.0f * fLeastCoverage);
    const FfxFloat32 kNoise = 0.001f;  // contrast under which the guess counts more than the slope
    return ffxMin(ffxSaturate((fCov + kNoise * fGuess) / (fVar + kNoise)), 1.0f - fLeastCoverage);
}

void computeInpainting(FfxInt32x2 iPxPos)
{
    FfxBoolean bWriteColor = false;
    FfxFloat32x4 fInterpolatedColor    = RWLoadFrameinterpolationOutput(iPxPos);

    const FfxFloat32 fInPaintingWeight = fInterpolatedColor.w;
    if (fInPaintingWeight > FFX_FRAMEINTERPOLATION_EPSILON)
    {
        fInterpolatedColor.rgb = ffxLerp(fInterpolatedColor.rgb, ComputeInpainting(iPxPos) * FfxFloat32(DisplaySize().x > 0), fInPaintingWeight);
        bWriteColor = true;
    }

    if (GetHUDLessAttachedFactor() == 1)
    {
        const FfxFloat32x3 fCurrentInterpolationSource = LoadCurrentBackbuffer(iPxPos).rgb;
        const FfxFloat32x3 fPresentColor               = LoadPresentBackbuffer(iPxPos).rgb;
        const FfxFloat32x3 fDiff                       = abs(fCurrentInterpolationSource - fPresentColor);

        if (any(FFX_GREATER_THAN(fDiff, FfxFloat32x3(0.0, 0.0, 0.0))))
        {
            // Machlator: AMD's factor takes the current frame's pixel as soon as the UI changes it by 10 %, so under a
            // translucent UI (a vignette, dimmed panels) the moving scene of the current frame stays in the generated
            // one: a ghost. In an SDR frame the UI is taken as `present = scene * share + ui` and only the scene in it
            // is replaced.
            if (BackBufferTransferFunction() == 0)
            {
                const FfxFloat32 fSceneShare = MlrSceneShareUnderUi(iPxPos, fCurrentInterpolationSource, fPresentColor);
                fInterpolatedColor.rgb = ffxSaturate(fPresentColor + fSceneShare * (fInterpolatedColor.rgb - fCurrentInterpolationSource));
                bWriteColor = true;
            }
            else
            {
                const FfxFloat32 fStaticFactor = CalculateStaticContentFactor(RawRGBToLinear(fCurrentInterpolationSource), RawRGBToLinear(fPresentColor));

                if (fStaticFactor > FFX_FRAMEINTERPOLATION_EPSILON)
                {
                    fInterpolatedColor.rgb = ffxLerp(fInterpolatedColor.rgb, fPresentColor, fStaticFactor);
                    bWriteColor = true;
                }
            }
        }
    }

    if ((GetDispatchFlags() & FFX_FRAMEINTERPOLATION_DISPATCH_DRAW_DEBUG_TEAR_LINES) != 0)
    {
        drawDebugTearLines(iPxPos, fInterpolatedColor.rgb, bWriteColor);
    }
    
    if ((GetDispatchFlags() & FFX_FRAMEINTERPOLATION_DISPATCH_DRAW_DEBUG_RESET_INDICATORS) != 0)
    {
        drawDebugResetIndicators(iPxPos, fInterpolatedColor.rgb, bWriteColor);
    }

    if (bWriteColor)
    {
        StoreFrameinterpolationOutput(iPxPos, FfxFloat32x4(fInterpolatedColor.rgb, 1.0f));
    }
    
}

#endif  // FFX_FRAMEINTERPOLATION_INPAINTING_H
