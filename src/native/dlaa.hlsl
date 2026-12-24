// SPDX-License-Identifier: MIT
// HDMI post-process. Motion points from the current block to the previous
// capture, in source pixels. Only the NGX HDR input/output uses linear light.
#include "pq.hlsli"
cbuffer Constants : register(b0) {
    float2 Pixel;
    float2 Size;
    float2 HalfPixel;
    float2 GridPixel;
    float Valid;
    float DlaaHdr;
};
Texture2D<float4> Source : register(t0);
Texture2D<float4> Previous : register(t1);
Texture2D<float4> Aux : register(t2);
Texture2D<float4> Extra : register(t3);
SamplerState Linear : register(s0);

float luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }
float maximum(float3 c) { return max(c.r, max(c.g, c.b)); }

float PSMotionLuma(float4 pos : SV_Position) : SV_Target {
    return luma(Source.SampleLevel(Linear, pos.xy * HalfPixel, 0).rgb);
}

// One pixel. A broad change across the image invalidates every block,
// including accidentally plausible matches on a cut or flash.
float PSMotionCut(float4 pos : SV_Position) : SV_Target {
    float changed = 0;
    [loop] for (uint i = 0; i < 192; ++i) {
        float2 uv = (float2(i % 16, i / 16) + 0.5) / float2(16, 12);
        float d = abs(Source.SampleLevel(Linear, uv, 0).r - Previous.SampleLevel(Linear, uv, 0).r);
        changed += smoothstep(0.055, 0.20, d);
    }
    return 1 - smoothstep(0.32, 0.56, changed / 192);
}

// Nine samples per candidate on half-resolution luma. Unlike the model
// vectors in dlss5.hlsl, penalize exposure changes for history rejection.
float cost(float2 uv, float2 v) {
    float sum = 0;
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x) {
            float2 p = uv + float2(x,y) * 1.5 * HalfPixel;
            sum += abs(Source.SampleLevel(Linear, p, 0).r -
                       Previous.SampleLevel(Linear, p + v * HalfPixel, 0).r);
        }
    return sum / 9;
}

float subpixel(float a, float b, float c) {
    return clamp(0.5 * (a - c) / max(a + c - 2 * b, 0.001), -0.5, 0.5);
}

float4 PSBlockMotion(float4 pos : SV_Position) : SV_Target {
    float2 uv = pos.xy * 8 * Pixel;
    float gate = Aux.Load(int3(0,0,0)).r;
    [branch] if (gate == 0) return 0;
    float zero = cost(uv, 0);
    float best = zero;
    float2 v = 0;
    [branch] if (zero > 0.004) {
        // Keep a local search even if a distant patch of repeating texture
        // wins the coarse search. Compare both minima before subpixel fitting.
        [loop] for (uint i = 0; i < 25; ++i) {
            float2 candidate = (float2(i % 5, i / 5) - 2) * 3;
            float score = cost(uv, candidate) + 0.0008 * length(candidate);
            if (score < best) { best = score; v = candidate; }
        }
        float2 center = v;
        uint count = any(center != 0) ? 18 : 9;
        [loop] for (uint j = 0; j < count; ++j) {
            float2 delta = float2(j % 3, (j / 3) % 3) - 1;
            if (!any(delta)) continue;
            float2 candidate = (j < 9 ? center : 0) + delta;
            float score = cost(uv, candidate) + 0.0008 * length(candidate);
            if (score < best) { best = score; v = candidate; }
        }
        float b = cost(uv, v);
        float2 fracV = float2(subpixel(cost(uv,v-float2(1,0)),b,cost(uv,v+float2(1,0))),
                              subpixel(cost(uv,v-float2(0,1)),b,cost(uv,v+float2(0,1))));
        // A separable parabola can miss a diagonal minimum. Compare the
        // fitted vector with actual one-source-pixel offsets on uncertain
        // blocks. Keep the integer match on ties to avoid static jitter.
        float2 anchor = v;
        best = b;
        float fitted = cost(uv, anchor + fracV);
        if (fitted < best) { best = fitted; v = anchor + fracV; }
        [branch] if (best > 0.008) {
            [loop] for (uint k = 0; k < 9; ++k) {
                if (k == 4) continue;
                float2 candidate = anchor + (float2(k % 3,k / 3)-1)*0.5;
                float score = cost(uv,candidate);
                if (score + 0.001 < best) { best = score; v = candidate; }
            }
        }
    }
    // Store half-resolution displacement and both costs for the next pass.
    return float4(v,best,zero);
}

// Re-evaluate neighbouring proposals against THIS block. This gives repeated
// texture a second chance without smoothing motion across silhouettes or HUD.
float4 PSRefineMotion(float4 pos : SV_Position) : SV_Target {
    float gate = Extra.Load(int3(0,0,0)).r;
    [branch] if (gate == 0) return 0;
    float4 local = Aux.Load(int3(int2(pos.xy),0));
    float2 v = local.xy;
    float best = local.z, zero = local.w;
    [branch] if (zero > 0.004 && best > 0.006) {
        float2 uv = pos.xy * 8 * Pixel;
        [loop] for (uint j = 0; j < 9; ++j) {
            if (j == 4) continue;
            float2 delta = float2(j % 3, j / 3) - 1;
            float2 proposal = Aux.SampleLevel(Linear,(pos.xy + delta)*GridPixel,0).xy;
            if (all(abs(proposal-v) < 0.125)) continue;
            float score = cost(uv,proposal);
            if (score + 0.0015 + 0.0008*length(proposal) < best + 0.0008*length(v)) {
                best = score;
                v = proposal;
            }
        }
    }
    float confidence = gate * (1 - smoothstep(0.018, 0.060, best));
    float2 motion = v * HalfPixel * Size;
    // A large displacement must improve substantially on a stationary match.
    float improvement = (zero - best) / max(zero, 0.001);
    confidence *= lerp(1, smoothstep(0.10, 0.50, improvement), smoothstep(2, 8, length(motion)));
    // Filtering the second moment alongside the vector lets resolve detect
    // disagreement between blocks without another texture or extra taps.
    return float4(motion, confidence, dot(motion, motion));
}

// A luma match cannot distinguish similarly bright colours. Suppress
// history that changes hue, but allow achromatic flicker to accumulate.
float colourAgreement(float3 delta) {
    float spread = maximum(delta) + maximum(-delta);
    return 1-smoothstep(0.035,0.105,spread);
}

// DLAA receives full-size color and backward motion in input pixels.
// HDMI supplies no geometry. Keep depth flat rather than inferring it from brightness.
float PSDlaaDepth(float4 pos : SV_Position) : SV_Target { return 0.5; }
float4 PSDlaaColor(float4 pos : SV_Position) : SV_Target {
    float3 rgb = Source.Load(int3(int2(pos.xy),0)).rgb;
    // NGX expects linear HDR. One unit represents 100 nits, so even a
    // 10,000 nit PQ highlight fits in FP16 without clipping to SDR white.
    if (DlaaHdr) rgb = pq_to_nits(rgb) / 100.0;
    return float4(rgb, 1);
}
// Validate the interpolated vector at the same 2x2 footprint as the luma
// pyramid. A good block match can still uncover a different surface here.
float3 dlaaMotion(float2 pos) {
    float4 flow = Aux.SampleLevel(Linear, pos * GridPixel / 8, 0);
    float variance = max(0, flow.w - dot(flow.xy, flow.xy));
    float reliability = flow.z * (1 - smoothstep(1, 16, variance));
    float2 uv = (floor(pos * 0.5) + 0.5) * HalfPixel;
    float2 oldUV = uv + flow.xy * Pixel;
    if (any(oldUV < 0) || any(oldUV > 1)) return 0;
    float now = luma(Source.SampleLevel(Linear, uv, 0).rgb);
    float error = abs(now - Extra.SampleLevel(Linear, oldUV, 0).r);
    float stationary = abs(now - Extra.SampleLevel(Linear, uv, 0).r);
    // Favor stationary text over moving scenery. Ease unreliable vectors
    // toward zero instead of switching abruptly at a confidence threshold.
    reliability *= 1 - smoothstep(0.015, 0.075, error - stationary);
    reliability *= 1 - smoothstep(0.045, 0.16, error);
    float2 mv = flow.xy * smoothstep(0.08, 0.70, reliability);
    mv *= smoothstep(0.08, 0.45, length(mv));
    return float3(mv, reliability);
}

float2 PSDlaaVectors(float4 pos : SV_Position) : SV_Target {
    if (!Valid) return 0;
    return dlaaMotion(pos.xy).xy;
}

float4 PSDlaaResolve(float4 pos : SV_Position) : SV_Target {
    int3 p = int3(int2(pos.xy),0);
    float3 c = Source.Load(p).rgb;
    if (!Valid) return float4(c,1);
    // Block confidence already includes the scene-cut gate.
    float trust = dlaaMotion(pos.xy).z;
    [branch] if (trust <= 0) return float4(c,1);
    float3 lo = c, hi = c;
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x) {
            float3 n = Source.SampleLevel(Linear, (pos.xy + float2(x,y))*Pixel, 0).rgb;
            lo = min(lo,n);
            hi = max(hi,n);
        }
    float3 raw = Previous.Load(p).rgb;
    if (DlaaHdr) {
        if (!all(isfinite(raw))) return float4(c,1);
        raw = nits_to_pq(raw * 100.0);
    }
    float3 delta = clamp(raw,lo,hi) - c;
    // Limit the correction as a single RGB vector so an edge cannot
    // change hue or pulse when the neural prediction overshoots.
    float edge = smoothstep(0.16, 0.55, maximum(hi-lo));
    float limit = lerp(0.105, 0.035, edge);
    // A sharp, stationary edge is often a HUD glyph. Preserve it when
    // the current and previous luma footprints agree at zero displacement.
    float2 uv = (floor(pos.xy * 0.5) + 0.5) * HalfPixel;
    float stationary = abs(luma(Source.SampleLevel(Linear, uv, 0).rgb) -
                           Extra.SampleLevel(Linear, uv, 0).r);
    float stable = 1 - smoothstep(0.003, 0.025, stationary);
    // PQ codes compress bright steps and a small code change can shift
    // luminance substantially. Protect stationary steps sooner in HDR.
    float contrast = maximum(hi-lo);
    float protect = DlaaHdr ? smoothstep(0.025, 0.075, contrast) : smoothstep(0.12, 0.40, contrast);
    trust *= 1 - stable * protect;

    trust *= 1 - smoothstep(0.025, 0.12, maximum(abs(raw-c-delta)));
    trust *= (1 - 0.70 * edge) * colourAgreement(raw-c);
    return float4(c + delta * (trust * limit / (limit + maximum(abs(delta)))), 1);
}
