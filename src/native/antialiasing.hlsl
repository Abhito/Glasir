// SPDX-License-Identifier: MIT
// NVIDIA FXAA 3.11 Quality. The capture is display-encoded (SDR or PQ)
// without luma in alpha. Use the green channel as the shader's luma proxy.
#define FXAA_PC 1
#define FXAA_HLSL_5 1
#define FXAA_QUALITY__PRESET 12
// Equal green values can hide an edge, for example red HUD text on black.
#define FXAA_GREEN_AS_LUMA 1
#include "../../third_party/fxaa/FXAA3_11.h"

Texture2D picture : register(t0);
SamplerState linearClamp : register(s0);
cbuffer Constants : register(b0) {
    float2 inverseSize;
};

float4 PSFxaa(float4 pos : SV_Position) : SV_Target {
    FxaaTex inputTex = {linearClamp, picture};
    // PC Quality uses only the first texture. Console parameters are unused.
    const float4 zero = float4(0, 0, 0, 0);
    float4 filtered = FxaaPixelShader(pos.xy * inverseSize, zero, inputTex, inputTex, inputTex,
                                     inverseSize, zero, zero, zero, 0.50, 0.166, 0.0312, 0, 0, 0, zero);
    return float4(filtered.rgb, 1);
}
