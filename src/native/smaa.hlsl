// SPDX-License-Identifier: MIT
// Inputs remain in their display encoding (SDR or PQ). All passes are 1:1.
cbuffer Constants : register(b0) {
    float4 metrics; // 1/w, 1/h, w, h
    float4 tuning; // edge threshold in display code values
};
Texture2D picture : register(t0);
Texture2D auxiliary : register(t1);
Texture2D searchTable : register(t2);

#define SMAA_THRESHOLD tuning.x
#define SMAA_MAX_SEARCH_STEPS 16
#define SMAA_MAX_SEARCH_STEPS_DIAG 8
#define SMAA_CORNER_ROUNDING 25
// Explicit static sampler slots even when FXC optimizes one sampler away.
#define SMAA_CUSTOM_SL
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);
#define SMAATexture2D(tex) Texture2D tex
#define SMAATexturePass2D(tex) tex
#define SMAASampleLevelZero(tex, coord) tex.SampleLevel(LinearSampler, coord, 0)
#define SMAASampleLevelZeroPoint(tex, coord) tex.SampleLevel(PointSampler, coord, 0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) tex.SampleLevel(LinearSampler, coord, 0, offset)
#define SMAASample(tex, coord) tex.Sample(LinearSampler, coord)
#define SMAASamplePoint(tex, coord) tex.Sample(PointSampler, coord)
#define SMAASampleOffset(tex, coord, offset) tex.Sample(LinearSampler, coord, offset)
#define SMAA_FLATTEN [flatten]
#define SMAA_BRANCH [branch]
#define SMAA_RT_METRICS metrics
#include "../../third_party/smaa/SMAA.hlsl"

float2 PSEdges(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * metrics.xy;
    float4 offsets[3];
    SMAAEdgeDetectionVS(uv, offsets);
    return SMAAColorEdgeDetectionPS(uv, offsets, picture);
}

float4 PSWeights(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * metrics.xy;
    float2 pixel;
    float4 offsets[3];
    SMAABlendingWeightCalculationVS(uv, pixel, offsets);
    return SMAABlendingWeightCalculationPS(uv, pixel, offsets, picture, auxiliary, searchTable, float4(0, 0, 0, 0));
}

float4 PSBlend(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * metrics.xy;
    float4 offset;
    SMAANeighborhoodBlendingVS(uv, offset);
    return SMAANeighborhoodBlendingPS(uv, offset, picture, auxiliary);
}
