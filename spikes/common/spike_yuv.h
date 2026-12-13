// SPDX-License-Identifier: MIT
// The capture side of the spikes: moving test frames in P010 (BT.2020 PQ,
// 10-bit 4:2:0, as a console's HDR signal arrives) and NV12 (BT.709 SDR,
// 8-bit 4:2:0), and the HLSL that turns them into the swap chain's colours.
#pragma once
#include "spike_common.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace spike {

enum class Yuv { Nv12, P010 };

// One frame's two planes, tightly packed: Y (w*h samples), then interleaved
// CbCr (w/2*h/2 pairs). Samples are 8-bit for NV12, 16-bit (10 bits in the
// top) for P010.
struct YuvFrame {
    std::vector<uint8_t> y, uv;
    UINT y_row = 0, uv_row = 0;
};

// Bars and blobs that move `n` steps to the right; HDR gets highlights.
inline YuvFrame make_yuv_frame(Yuv kind, UINT w, UINT h, int n) {
    const bool hdr = kind == Yuv::P010;
    // Non-linear R'G'B' in [0,1]: PQ-coded for P010 (0.75 is ~1000 nits), gamma for NV12.
    auto rgb = [&](UINT x, UINT y, double out[3]) {
        const double u = double(x) - n * 16.0, v = double(y);
        const double a = 0.5 + 0.5 * std::sin(u * 0.011) * std::cos(v * 0.015);
        const double b = 0.5 + 0.5 * std::sin((u + v) * 0.04);
        const bool check = ((int(std::floor(u / 80)) + int(v / 80)) & 1) != 0;
        const double scale = hdr ? 0.58 : 0.9;
        out[0] = a * scale;
        out[1] = b * scale;
        out[2] = (check ? 0.7 : 0.25) * scale;
        if (hdr && ((int(std::floor(u / 320)) & 3) == 0) && v > h * 0.4 && v < h * 0.45)
            out[0] = out[1] = out[2] = 0.75;  // a highlight stripe
    };
    // Y'CbCr, limited range, the format's matrix.
    const double kr = hdr ? 0.2627 : 0.2126, kb = hdr ? 0.0593 : 0.0722, kg = 1 - kr - kb;
    const double ymax = hdr ? 1023 : 255, yoff = hdr ? 64 : 16, yrange = hdr ? 876 : 219, crange = hdr ? 896 : 224,
                 cmid = hdr ? 512 : 128;
    YuvFrame f;
    const UINT bps = hdr ? 2 : 1;
    f.y_row = w * bps;
    f.uv_row = w * bps;  // w/2 pairs of two samples
    f.y.resize(size_t(f.y_row) * h);
    f.uv.resize(size_t(f.uv_row) * (h / 2));
    auto put = [&](std::vector<uint8_t> &plane, size_t index, double code) {
        code = std::fmin(std::fmax(code, 0.0), ymax);
        if (hdr) {
            const uint16_t s = uint16_t(uint32_t(code + 0.5) << 6);
            memcpy(&plane[index * 2], &s, 2);
        } else {
            plane[index] = uint8_t(code + 0.5);
        }
    };
    for (UINT y = 0; y < h; y += 2)
        for (UINT x = 0; x < w; x += 2) {
            double cb = 0, cr = 0;
            for (UINT dy = 0; dy < 2; ++dy)
                for (UINT dx = 0; dx < 2; ++dx) {
                    double c[3];
                    rgb(x + dx, y + dy, c);
                    const double luma = kr * c[0] + kg * c[1] + kb * c[2];
                    put(f.y, size_t(y + dy) * w + x + dx, yoff + yrange * luma);
                    cb += (c[2] - luma) / (2 * (1 - kb));
                    cr += (c[0] - luma) / (2 * (1 - kr));
                }
            const size_t i = (size_t(y / 2) * (w / 2) + x / 2) * 2;
            put(f.uv, i, cmid + crange * cb / 4);
            put(f.uv, i + 1, cmid + crange * cr / 4);
        }
    return f;
}

// Root constants: b0 = { source (0 NV12/709/SDR, 1 P010/2020/PQ), output (0 SDR gamma, 1 HDR10 PQ), paper white nits }.
inline const char *kConvertHlsl = R"(
Texture2D<float> plane_y : register(t0);
Texture2D<float2> plane_uv : register(t1);
SamplerState linear_clamp : register(s0);
cbuffer Constants : register(b0) { uint source; uint output; float paper_white; uint pad; };

struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
V vs_main(uint id : SV_VertexID) {
    V o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

static const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
float3 pq_to_linear(float3 e) {  // 1.0 = 10000 nits
    float3 p = pow(saturate(e), 1 / m2);
    return pow(max(p - c1, 0) / (c2 - c3 * p), 1 / m1);
}
float3 linear_to_pq(float3 l) {
    float3 p = pow(saturate(l), m1);
    return pow((c1 + c2 * p) / (1 + c3 * p), m2);
}

float4 ps_main(V i) : SV_Target {
    const float y = plane_y.Sample(linear_clamp, i.uv);
    const float2 c = plane_uv.Sample(linear_clamp, i.uv);
    float3 rgb;  // non-linear, the source's primaries
    if (source == 1) {  // P010: 10 bits in the top of 16
        const float yy = (y * 65535.0 / 64.0 - 64.0) / 876.0;
        const float2 cc = (c * 65535.0 / 64.0 - 512.0) / 896.0;
        rgb = float3(yy + 1.4746 * cc.y, yy - 0.16455 * cc.x - 0.57135 * cc.y, yy + 1.8814 * cc.x);
    } else {
        const float yy = (y * 255.0 - 16.0) / 219.0;
        const float2 cc = (c * 255.0 - 128.0) / 224.0;
        rgb = float3(yy + 1.5748 * cc.y, yy - 0.1873 * cc.x - 0.4681 * cc.y, yy + 1.8556 * cc.x);
    }
    rgb = saturate(rgb);
    if (source == 1 && output == 1) return float4(rgb, 1);  // PQ BT.2020 straight through
    if (source == 0 && output == 0) return float4(rgb, 1);  // gamma BT.709 straight through
    if (source == 0) {  // SDR into HDR10: BT.1886, BT.709 -> BT.2020, paper white, PQ
        float3 l = pow(rgb, 2.4);
        l = mul(float3x3(0.6274, 0.3293, 0.0433, 0.0691, 0.9195, 0.0114, 0.0164, 0.0880, 0.8956), l);
        return float4(linear_to_pq(l * paper_white / 10000.0), 1);
    }
    // HDR into SDR: a plain curve, BT.2020 -> BT.709, gamma
    float3 l = pq_to_linear(rgb) * 10000.0 / paper_white;
    l = mul(float3x3(1.6605, -0.5876, -0.0728, -0.1246, 1.1329, -0.0083, -0.0182, -0.1006, 1.1187), l);
    l = max(l, 0) / (1 + max(l, 0));
    return float4(pow(l, 1 / 2.2), 1);
}
)";

// A stand-in for DLSS 5's GPU time: ALU-heavy compute, one dispatch per chunk.
inline const char *kLoadHlsl = R"(
RWStructuredBuffer<float> sink : register(u0);
cbuffer Constants : register(b0) { uint iterations; uint seed; uint p0, p1; };
[numthreads(64, 1, 1)]
void cs_main(uint3 id : SV_DispatchThreadID) {
    float x = float(id.x ^ seed) * 1e-6, y = 1.0;
    [loop] for (uint i = 0; i < iterations; ++i) { x = x * 1.00001 + sin(y); y = y * 0.99999 + cos(x); }
    if (x == 12345.678) sink[id.x & 1023] = y;  // never true; keeps the loop
}
)";

}  // namespace spike
