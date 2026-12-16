// SPDX-License-Identifier: MIT
// Inputs remain in their display encoding (SDR or PQ). All passes are 1:1.
cbuffer Constants : register(b0) {
    float4 metrics; // 1/w, 1/h, w, h
};
Texture2D picture : register(t0);
Texture2D auxiliary : register(t1);
Texture2D searchTable : register(t2);

#define SMAA_HLSL_4
#define SMAA_PRESET_HIGH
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

float3 colour(float2 uv) {
    return picture.SampleLevel(LinearSampler, uv, 0).rgb;
}

float luma(float3 rgb) {
    return dot(rgb, float3(0.299, 0.587, 0.114));
}

// FXAA: estimate the edge tangent from diagonal neighbours, then choose
// the widest span whose filtered luma stays inside the local range.
float4 PSFxaa(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * metrics.xy;
    float3 center = colour(uv);
    float nw = luma(colour(uv - metrics.xy));
    float ne = luma(colour(uv + float2(metrics.x, -metrics.y)));
    float sw = luma(colour(uv + float2(-metrics.x, metrics.y)));
    float se = luma(colour(uv + metrics.xy));
    float lo = min(luma(center), min(min(nw, ne), min(sw, se)));
    float hi = max(luma(center), max(max(nw, ne), max(sw, se)));
    if (hi - lo < max(0.03125, hi * 0.125)) return float4(center, 1);
    float2 tangent = float2(sw + se - nw - ne, nw + sw - ne - se);
    float bias = max((nw + ne + sw + se) / 32.0, 1.0 / 128.0);
    float2 span = clamp(tangent / (min(abs(tangent.x), abs(tangent.y)) + bias), -8, 8) * metrics.xy;
    float3 inner = (colour(uv - span / 6) + colour(uv + span / 6)) * 0.5;
    float3 wide = inner * 0.5 + (colour(uv - span * 0.5) + colour(uv + span * 0.5)) * 0.25;
    return float4(luma(wide) < lo || luma(wide) > hi ? inner : wide, 1);
}
