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
// The other sharpeners (glasir.ini video.sharpen_method; scaler_d3d12.h),
// Glasir's own, after the ideas of NVIDIA Image Scaling's sharpening,
// bacondither's Adaptive Sharpen and Didée's FineSharp. They change the luma
// only, and add the same change to R, G and B (Y'CbCr's Cb and Cr stay as
// they were, and no channel is cut at 0 or 1: no colour fringes), on the
// values as they come: BT.709 luma
// for SDR, BT.2020's for PQ (hdr), where the brightest highlights are
// sharpened less. Each keeps its change within its neighbourhood's range,
// eased into it (soft_limit), so edges do not ring or halo.
//
// PSNis               NIS: a 5x5 high-pass along four directions, weighted to
//                     the one across the edge (none along a diagonal's
//                     steps), less where the contrast is already high.
// PSAdaptiveEdge      Adaptive, 1 of 2: the picture with how much of an edge
// PSAdaptiveSharpen   each pixel is (alpha); 2 of 2: sharpening by that, its
//                     overshoot and undershoot compressed past the
//                     neighbours' (weighted) brightest and darkest.
// PSLumaBilateral     Luma Bilateral: the luma's detail against a bilateral
//                     (edge-keeping) blur of it: fine texture comes up,
//                     strong edges (text, a HUD) are left alone.
// PSFineSharp         FineSharp, 1 of 2: the detail against a 3x3 median of a
//                     blur, with a curve that lifts small details most and
//                     big differences least: the change, in alpha.
// PSFineRepair        2 of 2: the change smoothed a little with its
//                     neighbours' (thin lines, text) and kept near the
//                     original 3x3 range.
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
//
// PSAdaptiveEdge and PSAdaptiveSharpen follow bacondither's Adaptive Sharpen
// (https://github.com/bacondither/Adaptive-sharpen), BSD 2-Clause License:
//
// Copyright (c) 2015-2021, bacondither
// All rights reserved.
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
// * Redistributions of source code must retain the above copyright notice, this
//   list of conditions and the following disclaimer.
//
// * Redistributions in binary form must reproduce the above copyright notice,
//   this list of conditions and the following disclaimer in the documentation
//   and/or other materials provided with the distribution.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
// DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
// FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
// DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
// SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
// CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
// OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

Texture2D<float4> src : register(t0);
SamplerState linear_clamp : register(s0);

cbuffer Constants : register(b0) {
    float2 src_size;  // the input's size in pixels
    float2 dst_size;  // the output's
    float2 axis;      // PSLanczos: (1, 0) across, (0, 1) down
    float scale;      // PSLanczos: input pixels per output pixel along the axis
    float sharpness;  // PSRcas: exp2(-stops); the other sharpeners: their amount (sharpen_amount)
    float hdr;        // the sharpeners: 1 for PQ (BT.2020 luma, highlights kept), 0 for SDR
    float3 unused;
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

// ---------------------------------------------------------------- the other sharpeners

float3 kLumaWeights() { return hdr > 0.5 ? float3(0.2627, 0.6780, 0.0593) : float3(0.2126, 0.7152, 0.0722); }
float luma(float3 c) { return dot(c, kLumaWeights()); }
float4 load4(int2 p) { return src.Load(int3(clamp(p, int2(0, 0), int2(src_size) - 1), 0)); }

// HDR10: less in the brightest highlights (PQ 0.70 is about 600 nits, 0.90
// about 4000), where a small step of the value is a large one of light.
float highlight_guard(float l) { return hdr > 0.5 ? 1.0 - 0.4 * smoothstep(0.70, 0.90, l) : 1.0; }

// tanh, safe for any x (HLSL's overflows to NaN past about 44).
float tanh_safe(float x) { return tanh(clamp(x, -10.0, 10.0)); }

// A change of base, eased (tanh) into [lo - room, hi + room]: small changes
// pass as they are, none goes past the limit, none is cut flat at it.
float soft_limit(float base, float delta, float lo, float hi, float room) {
    const float up = max(hi + room - base, 0.0);
    const float down = max(base - (lo - room), 0.0);
    return delta >= 0.0 ? up * tanh_safe(delta / max(up, 1.0e-5)) : -down * tanh_safe(-delta / max(down, 1.0e-5));
}

// The luma's change added to R, G and B alike, no further than keeps each
// within 0-1: a channel cut at 0 or 1 would turn the colour (a fringe).
float3 add_luma(float3 rgb, float delta) {
    return rgb + clamp(delta, -min(min(rgb.r, rgb.g), rgb.b), 1.0 - max(max(rgb.r, rgb.g), rgb.b));
}

// Differences no larger than noise (a code value or so) are left mostly alone.
float past_noise(float d, float floor_) { return d * d * d / (d * d + floor_ * floor_); }

// ---------------------------------------------------------------- NIS

// A 5-tap high-pass along one line: the centre against [1 4 6 4 1] / 16.
float high_pass(float a2, float a1, float c, float b1, float b2) {
    return (10.0 * c - 4.0 * (a1 + b1) - (a2 + b2)) / 16.0;
}

float4 PSNis(V i) : SV_Target {
    const int2 p = int2(i.pos.xy);
    float l[5][5];
    [unroll] for (int y = 0; y < 5; ++y)
        [unroll] for (int x = 0; x < 5; ++x) l[y][x] = luma(load(p + int2(x - 2, y - 2)));
    const float3 rgb = load(p);
    const float c = l[2][2];

    // Along each direction: across (H), down (V), and the two diagonals.
    const float hp_h = high_pass(l[2][0], l[2][1], c, l[2][3], l[2][4]);
    const float hp_v = high_pass(l[0][2], l[1][2], c, l[3][2], l[4][2]);
    const float hp_d1 = high_pass(l[0][0], l[1][1], c, l[3][3], l[4][4]);
    const float hp_d2 = high_pass(l[0][4], l[1][3], c, l[3][1], l[4][0]);
    // How steep the picture is along each (Sobel): the high-pass along the
    // steepest is across the edge; along the edge it would bring up its
    // steps.
    const float g_h = abs((l[1][3] + 2.0 * l[2][3] + l[3][3]) - (l[1][1] + 2.0 * l[2][1] + l[3][1])) * 0.25;
    const float g_v = abs((l[3][1] + 2.0 * l[3][2] + l[3][3]) - (l[1][1] + 2.0 * l[1][2] + l[1][3])) * 0.25;
    const float g_d1 = abs((l[2][3] + 2.0 * l[3][3] + l[3][2]) - (l[2][1] + 2.0 * l[1][1] + l[1][2])) * 0.25;
    const float g_d2 = abs((l[2][1] + 2.0 * l[3][1] + l[3][2]) - (l[2][3] + 2.0 * l[1][3] + l[1][2])) * 0.25;
    const float flat = 0.01 * 0.01;  // where nothing is steep: all four alike
    const float4 w = float4(g_h, g_v, g_d1, g_d2) * float4(g_h, g_v, g_d1, g_d2) + flat;
    const float detail = dot(w, float4(hp_h, hp_v, hp_d1, hp_d2)) / (w.x + w.y + w.z + w.w);

    float mn = c, mx = c;
    [unroll] for (int y2 = 1; y2 <= 3; ++y2)
        [unroll] for (int x2 = 1; x2 <= 3; ++x2) {
            mn = min(mn, l[y2][x2]);
            mx = max(mx, l[y2][x2]);
        }
    const float range = mx - mn;
    // Less where the contrast is high already (NIS's sharpening limits).
    const float gain = sharpness * lerp(1.0, 0.45, smoothstep(0.08, 0.6, range)) * highlight_guard(mx);
    const float delta = soft_limit(c, gain * detail, mn, mx, 0.08 * range);
    return float4(add_luma(rgb, delta), 1.0);
}

// ---------------------------------------------------------------- Adaptive

float4 PSAdaptiveEdge(V i) : SV_Target {
    const int2 p = int2(i.pos.xy);
    const float3 rgb = load(p);
    const float c = luma(rgb);
    const float n = luma(load(p + int2(0, -1))), s = luma(load(p + int2(0, 1)));
    const float e = luma(load(p + int2(1, 0))), w = luma(load(p + int2(-1, 0)));
    const float nw = luma(load(p + int2(-1, -1))), ne = luma(load(p + int2(1, -1)));
    const float sw = luma(load(p + int2(-1, 1))), se = luma(load(p + int2(1, 1)));
    const float blur = (4.0 * c + 2.0 * (n + s + e + w) + (nw + ne + sw + se)) / 16.0;
    // How far the 3x3 is from its blur: an edge's or a texture's strength.
    const float edge = (1.38 * abs(c - blur) + 1.15 * (abs(n - blur) + abs(s - blur) + abs(e - blur) + abs(w - blur)) +
                        0.92 * (abs(nw - blur) + abs(ne - blur) + abs(sw - blur) + abs(se - blur))) / 9.66;
    // The same step counts for more in the dark (as it is seen).
    const float seen = saturate(4.0 / 15.0 + 0.9 * exp2(-7.4 * blur));
    return float4(rgb, saturate(edge * seen * 4.0));
}

static const int2 kDiamond[13] = {int2(0, 0),  int2(0, -1), int2(-1, 0), int2(1, 0),  int2(0, 1),
                                  int2(-1, -1), int2(1, -1), int2(-1, 1), int2(1, 1),  int2(0, -2),
                                  int2(-2, 0), int2(2, 0),  int2(0, 2)};
static const float kDiamondWeight[13] = {0.0, 0.607, 0.607, 0.607, 0.607, 0.368, 0.368, 0.368, 0.368,
                                         0.135, 0.135, 0.135, 0.135};

float4 PSAdaptiveSharpen(V i) : SV_Target {
    const int2 p = int2(i.pos.xy);
    const float4 centre = load4(p);
    const float c = luma(centre.rgb);
    float sum = 0.0, weight = 0.0, edge_near = 0.0;
    float max1 = c, max2 = c, min1 = c, min2 = c;  // the 3x3's two brightest and two darkest
    [unroll] for (int k = 1; k < 13; ++k) {
        const float4 t = load4(p + kDiamond[k]);
        const float l = luma(t.rgb);
        // Neighbours on an edge count less in the blur (their step is the edge's).
        const float wk = kDiamondWeight[k] / (1.0 + 4.0 * t.a);
        sum += wk * l;
        weight += wk;
        if (k < 9) {
            edge_near = max(edge_near, t.a);
            max2 = max(max2, min(max1, l));
            max1 = max(max1, l);
            min2 = min(min2, max(min1, l));
            min1 = min(min1, l);
        }
    }
    const float detail = c - sum / weight;
    // Strongest on edges and textures, gentle in flat parts (noise, grain).
    const float edge = max(centre.a, 0.5 * edge_near);
    float delta = sharpness * lerp(0.35, 1.0, smoothstep(0.01, 0.12, edge)) * highlight_guard(c) * detail;
    delta = 0.25 * tanh_safe(delta / 0.25);  // never more than a quarter of the range
    // Past the neighbours' weighted brightest / darkest: compressed hard.
    const float hi = max((2.0 * max1 + max2) / 3.0 - c, 0.0);
    const float lo = min((2.0 * min1 + min2) / 3.0 - c, 0.0);
    if (delta > hi) delta = hi + (delta - hi) * 0.1;
    if (delta < lo) delta = lo + (delta - lo) * 0.15;
    return float4(add_luma(centre.rgb, delta), 1.0);
}

// ---------------------------------------------------------------- Luma Bilateral

float4 PSLumaBilateral(V i) : SV_Target {
    const int2 p = int2(i.pos.xy);
    const float3 rgb = load(p);
    const float c = luma(rgb);
    const float range_sigma = 0.075;
    float sum = 0.0, weight = 0.0, mn = c, mx = c;
    [unroll] for (int y = -2; y <= 2; ++y)
        [unroll] for (int x = -2; x <= 2; ++x) {
            const float l = luma(load(p + int2(x, y)));
            const float d = l - c;
            // Spatial (sigma 1.2 pixels) and range weights: across a strong
            // edge the other side does not count.
            const float wk = exp(-float(x * x + y * y) * 0.347 - d * d / (2.0 * range_sigma * range_sigma));
            sum += wk * l;
            weight += wk;
            if (abs(x) <= 1 && abs(y) <= 1) {
                mn = min(mn, l);
                mx = max(mx, l);
            }
        }
    const float detail = past_noise(c - sum / weight, 0.003);
    const float delta = soft_limit(c, sharpness * highlight_guard(c) * detail, mn, mx, 0.05 * (mx - mn));
    return float4(add_luma(rgb, delta), 1.0);
}

// ---------------------------------------------------------------- FineSharp

#define SORT2(a, b) { const float t_ = min(a, b); b = max(a, b); a = t_; }

// The median of nine (Devillard's network, 19 exchanges).
float median9(float p0, float p1, float p2, float p3, float p4, float p5, float p6, float p7, float p8) {
    SORT2(p1, p2) SORT2(p4, p5) SORT2(p7, p8)
    SORT2(p0, p1) SORT2(p3, p4) SORT2(p6, p7)
    SORT2(p1, p2) SORT2(p4, p5) SORT2(p7, p8)
    SORT2(p0, p3) SORT2(p5, p8) SORT2(p4, p7)
    SORT2(p3, p6) SORT2(p1, p4) SORT2(p2, p5)
    SORT2(p4, p7) SORT2(p4, p2) SORT2(p6, p4)
    SORT2(p4, p2)
    return p4;
}

float4 PSFineSharp(V i) : SV_Target {
    const int2 p = int2(i.pos.xy);
    float l[5][5];
    [unroll] for (int y = 0; y < 5; ++y)
        [unroll] for (int x = 0; x < 5; ++x) l[y][x] = luma(load(p + int2(x - 2, y - 2)));
    const float3 rgb = load(p);
    const float c = l[2][2];
    // A 3x3 blur at each of the nine around the centre, then their median:
    // thin details are gone from it, edges stay where they are.
    float g[9];
    [unroll] for (int k = 0; k < 9; ++k) {
        const int y0 = k / 3 + 1, x0 = k % 3 + 1;
        g[k] = (4.0 * l[y0][x0] + 2.0 * (l[y0 - 1][x0] + l[y0 + 1][x0] + l[y0][x0 - 1] + l[y0][x0 + 1]) +
                (l[y0 - 1][x0 - 1] + l[y0 - 1][x0 + 1] + l[y0 + 1][x0 - 1] + l[y0 + 1][x0 + 1])) / 16.0;
    }
    const float d = c - median9(g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7], g[8]);
    // FineSharp's curve: a power under 1 (small details are lifted most), no
    // more than noise left alone, and large differences (strong edges) let
    // go of.
    const float a = abs(d);
    const float lstr = 1.49 / 255.0;
    float s = lstr * pow(a / lstr, 1.0 / 1.272);
    s *= a * a / (a * a + 0.002 * 0.002);
    s /= 1.0 + (a / 0.12) * (a / 0.12);
    const float delta = sign(d) * s * sharpness * highlight_guard(c);
    // The picture as it was, and the change in alpha (a 16-bit unorm target: -0.5 to 0.5 as 0 to 1).
    return float4(rgb, saturate(delta + 0.5));
}

float4 PSFineRepair(V i) : SV_Target {
    const int2 p = int2(i.pos.xy);
    const float4 centre = load4(p);
    const float c = luma(centre.rgb);
    const float delta = centre.a - 0.5;
    float mn = c, mx = c, around = 0.0;
    [unroll] for (int y = -1; y <= 1; ++y)
        [unroll] for (int x = -1; x <= 1; ++x) {
            if (x == 0 && y == 0) continue;
            const float4 t = load4(p + int2(x, y));
            const float l = luma(t.rgb);
            mn = min(mn, l);
            mx = max(mx, l);
            around += (x == 0 || y == 0 ? 2.0 : 1.0) * (t.a - 0.5);
        }
    // A change that flips from pixel to pixel along a thin line is aliasing:
    // a little of the neighbours' change evens it out.
    const float smoothed = (4.0 * delta + around) / 16.0;
    float repaired = lerp(delta, smoothed, 0.3);
    // No ringing: kept near what the original's 3x3 spans.
    repaired = soft_limit(c, repaired, mn, mx, 0.06 * (mx - mn));
    return float4(add_luma(centre.rgb, repaired), 1.0);
}
