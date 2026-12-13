// SPDX-License-Identifier: MIT
// The native engine's scaling passes (scaler_d3d12.h), one triangle over a
// render target the output's size. Values are taken as they come (gamma or
// PQ encoded), as the classic engine's shaders take mpv's.
//
// PSLanczos  Lanczos 3 along one axis (axis), separable: run across, then
//            down. Scaling down, the kernel is widened by the ratio
//            (scale > 1), as mpv's dscale=lanczos does, so a supersampled
//            picture is averaged rather than aliased.
// PSEasu     AMD FidelityFX Super Resolution 1's EASU: edge-adaptive
//            upscaling (scaling up only).
// PSRcas     FSR 1's RCAS: sharpening at the output's size, strength
//            exp2(-stops) (glasir.ini video.sharpen).
//
// EASU and RCAS are ported from Glasir's mpv shaders
// (src/app/mpv_config/shaders/glasir_fsr1.glsl, glasir_rcas.glsl), which
// ported them from AMD's ffx_fsr1.h (FidelityFX-FSR v1.0.2, the 32-bit
// float path): https://github.com/GPUOpen-Effects/FidelityFX-FSR
//
// Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
// Copyright (c) 2026 Abhito (the ports).
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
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

Texture2D<float4> src : register(t0);
SamplerState linear_clamp : register(s0);

cbuffer Constants : register(b0) {
    float2 src_size;  // the input's size in pixels
    float2 dst_size;  // the output's
    float2 axis;      // PSLanczos: (1, 0) across, (0, 1) down
    float scale;      // PSLanczos: input pixels per output pixel along the axis
    float sharpness;  // PSRcas: exp2(-stops)
};

struct V {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

V VSMain(uint id : SV_VertexID) {
    V o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

float3 load(int2 p) { return src.Load(int3(clamp(p, int2(0, 0), int2(src_size) - 1), 0)).rgb; }

// ---------------------------------------------------------------- Lanczos

static const float PI = 3.14159265358979;

float lanczos3(float x) {
    x = abs(x);
    if (x < 1e-5) return 1.0;
    if (x >= 3.0) return 0.0;
    const float px = PI * x;
    return 3.0 * sin(px) * sin(px / 3.0) / (px * px);
}

float4 PSLanczos(V i) : SV_Target {
    const int2 out_px = int2(i.pos.xy);
    // This output pixel's centre in input pixels (centres at whole numbers).
    const float along = dot(i.pos.xy, axis) * scale - 0.5;
    const float widen = max(scale, 1.0);
    const float radius = 3.0 * widen;
    const int first = int(floor(along - radius)) + 1;
    const int last = int(floor(along + radius));
    const int2 step = int2(axis);
    const int2 across = out_px * (int2(1, 1) - step);  // the other axis: the same pixel
    float3 sum = 0;
    float weight = 0;
    [loop] for (int j = first; j <= last && j < first + 64; ++j) {
        const float w = lanczos3((j - along) / widen);
        sum += w * load(across + step * j);
        weight += w;
    }
    return float4(sum / max(weight, 1e-5), 1);
}

// ---------------------------------------------------------------- EASU

float rcp_lo(float a) { return 1.0 / max(a, 1.0e-5); }
float rsq_lo(float a) { return rsqrt(max(a, 1.0e-5)); }

// One tap of the kernel (FsrEasuTapF).
void easu_tap(inout float3 ac, inout float aw, float2 off, float2 dir, float2 len, float lob, float clp, float3 c) {
    float2 v = float2(off.x * dir.x + off.y * dir.y, off.x * -dir.y + off.y * dir.x);
    v *= len;
    const float d2 = min(v.x * v.x + v.y * v.y, clp);
    float wb = 2.0 / 5.0 * d2 - 1.0;
    float wa = lob * d2 - 1.0;
    wb *= wb;
    wa *= wa;
    wb = 25.0 / 16.0 * wb - (25.0 / 16.0 - 1.0);
    const float w = wb * wa;
    ac += c * w;
    aw += w;
}

// Direction and length, weighted for one of the four nearest (FsrEasuSetF).
void easu_set(inout float2 dir, inout float len, float w, float la, float lb, float lc, float ld, float le) {
    const float dc = ld - lc;
    const float cb = lc - lb;
    float lenx = rcp_lo(max(abs(dc), abs(cb)));
    const float dirx = ld - lb;
    dir.x += dirx * w;
    lenx = saturate(abs(dirx) * lenx);
    len += lenx * lenx * w;
    const float ec = le - lc;
    const float ca = lc - la;
    float leny = rcp_lo(max(abs(ec), abs(ca)));
    const float diry = le - la;
    dir.y += diry * w;
    leny = saturate(abs(diry) * leny);
    len += leny * leny * w;
}

float luma2(float3 c) { return c.b * 0.5 + (c.r * 0.5 + c.g); }  // luma times 2

float4 PSEasu(V i) : SV_Target {
    // This output pixel's position in the input, pixel centres at whole numbers.
    float2 pp = i.pos.xy / dst_size * src_size - 0.5;
    const float2 fp = floor(pp);
    pp -= fp;
    const int2 f0 = int2(fp);
    //    b c
    //  e f g h
    //  i j k l
    //    n o
    const float3 b = load(f0 + int2(0, -1)), c = load(f0 + int2(1, -1));
    const float3 e = load(f0 + int2(-1, 0)), f = load(f0), g = load(f0 + int2(1, 0)), h = load(f0 + int2(2, 0));
    const float3 ii = load(f0 + int2(-1, 1)), j = load(f0 + int2(0, 1)), k = load(f0 + int2(1, 1)), l = load(f0 + int2(2, 1));
    const float3 n = load(f0 + int2(0, 2)), o = load(f0 + int2(1, 2));
    const float bl = luma2(b), cl = luma2(c), el = luma2(e), fl = luma2(f), gl = luma2(g), hl = luma2(h);
    const float il = luma2(ii), jl = luma2(j), kl = luma2(k), ll = luma2(l), nl = luma2(n), ol = luma2(o);

    float2 dir = 0;
    float len = 0;
    easu_set(dir, len, (1.0 - pp.x) * (1.0 - pp.y), bl, el, fl, gl, jl);
    easu_set(dir, len, pp.x * (1.0 - pp.y), cl, fl, gl, hl, kl);
    easu_set(dir, len, (1.0 - pp.x) * pp.y, fl, il, jl, kl, nl);
    easu_set(dir, len, pp.x * pp.y, gl, jl, kl, ll, ol);

    const float2 dir2 = dir * dir;
    float dirr = dir2.x + dir2.y;
    const bool zro = dirr < 1.0 / 32768.0;
    dirr = zro ? 1.0 : rsq_lo(dirr);
    dir.x = zro ? 1.0 : dir.x;
    dir *= dirr;
    len = len * 0.5;
    len *= len;
    const float stretch = (dir.x * dir.x + dir.y * dir.y) * rcp_lo(max(abs(dir.x), abs(dir.y)));
    const float2 len2 = float2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    const float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
    const float clp = rcp_lo(lob);

    const float3 min4 = min(min(f, g), min(j, k));
    const float3 max4 = max(max(f, g), max(j, k));
    float3 ac = 0;
    float aw = 0;
    easu_tap(ac, aw, float2(0.0, -1.0) - pp, dir, len2, lob, clp, b);
    easu_tap(ac, aw, float2(1.0, -1.0) - pp, dir, len2, lob, clp, c);
    easu_tap(ac, aw, float2(-1.0, 1.0) - pp, dir, len2, lob, clp, ii);
    easu_tap(ac, aw, float2(0.0, 1.0) - pp, dir, len2, lob, clp, j);
    easu_tap(ac, aw, float2(0.0, 0.0) - pp, dir, len2, lob, clp, f);
    easu_tap(ac, aw, float2(-1.0, 0.0) - pp, dir, len2, lob, clp, e);
    easu_tap(ac, aw, float2(1.0, 1.0) - pp, dir, len2, lob, clp, k);
    easu_tap(ac, aw, float2(2.0, 1.0) - pp, dir, len2, lob, clp, l);
    easu_tap(ac, aw, float2(2.0, 0.0) - pp, dir, len2, lob, clp, h);
    easu_tap(ac, aw, float2(1.0, 0.0) - pp, dir, len2, lob, clp, g);
    easu_tap(ac, aw, float2(1.0, 2.0) - pp, dir, len2, lob, clp, o);
    easu_tap(ac, aw, float2(0.0, 2.0) - pp, dir, len2, lob, clp, n);
    return float4(min(max4, max(min4, ac / aw)), 1.0);
}

// ---------------------------------------------------------------- RCAS

#define RCAS_LIMIT (0.25 - (1.0 / 16.0))

float4 PSRcas(V i) : SV_Target {
    const int2 p = int2(i.pos.xy);
    //    b
    //  d e f
    //    h
    const float3 b = load(p + int2(0, -1)), d = load(p + int2(-1, 0)), e = load(p), f = load(p + int2(1, 0)),
                 h = load(p + int2(0, 1));
    const float3 mn4 = min(min(b, d), min(f, h));
    const float3 mx4 = max(max(b, d), max(f, h));
    // Limiters (FsrRcasF), per channel (kept off 0 / 0 at pure black and white).
    const float3 hit_min = min(mn4, e) / max(4.0 * mx4, 1.0e-5);
    const float3 hit_max = (1.0 - max(mx4, e)) / min(4.0 * mn4 - 4.0, -1.0e-5);
    const float3 lobe3 = max(-hit_min, hit_max);
    const float lobe = max(-RCAS_LIMIT, min(max(max(lobe3.r, lobe3.g), lobe3.b), 0.0)) * sharpness;
    const float rcpl = 1.0 / (4.0 * lobe + 1.0);
    return float4(saturate((lobe * (b + d + h + f) + e) * rcpl), 1.0);
}
