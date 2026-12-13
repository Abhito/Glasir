// SPDX-License-Identifier: MIT
// The DLSS 5 stage's compute passes (dlss5_stage.h):
//
// - CSEncode / CSDecode: HDR10 (PQ) in and out of the display-referred
//   picture NVIDIA's model is trained on. The idea is RenoDX-DLSS5's legacy
//   PQ codec (MIT): PQ to linear light over a white of its own, BT.2020's
//   primaries to BT.709's (the model's; RenoDX's v6 does the same), a soft
//   shoulder above 0.75 on the brightest channel (the hue stays), sRGB; and
//   back, where the light the shoulder took from a highlight is given back
//   on top of what the model made, in the model's hue, and colours outside
//   BT.709 (negative there, which the model never saw) keep that part of
//   the original. SDR needs none of it: the picture goes to the model as
//   it is.
// - CSLuma, CSDown: a luma pyramid of the picture (half, quarter, eighth,
//   sixteenth of its size), kept for the frame before.
// - CSSearch: block matching between the two pyramids, coarse to fine: a
//   full search at the smallest level, then a small one around the vector
//   from the level below (or zero). Each vector points from a pixel to where
//   it was in the frame before (DLSS's convention), in that level's pixels.
// - CSMotion: the half-size vectors to DLSSNR.MVec's full size and pixels.
//
// One root signature: 16 constants (b0), t0-t3, u0-u1, one linear clamp sampler.

cbuffer Constants : register(b0) {
    uint2 Size;        // what this pass writes
    uint2 SrcSize;     // what it reads (t0)
    uint Mode;         // CSEncode/CSDecode: 1 PQ; CSLuma: 1 when t0 is PQ; CSSearch: 1 the finest level
    float WhiteNits;   // PQ: the nits that become the proxy's 1.0 before the shoulder
    uint Radius;       // CSSearch: candidates +-Radius around the prediction
    uint Window;       // CSSearch: the block is (2 Window + 1)^2
    float Lambda;      // CSSearch: cost per pixel of a vector's distance from the prediction
    uint HasPrediction;// CSSearch: t2 holds the level below's vectors (else they start at zero)
    float Scale;       // CSMotion: t0's vectors to output pixels
    uint Pad0;
    float4 Pad1;
};

Texture2D<float4> T0 : register(t0);
Texture2D<float4> T1 : register(t1);
Texture2D<float4> T2 : register(t2);
Texture2D<float4> T3 : register(t3);
RWTexture2D<float4> U0 : register(u0);
SamplerState Linear : register(s0);

// ---------------------------------------------------------------- colour

static const float kM1 = 0.1593017578125, kM2 = 78.84375;
static const float kC1 = 0.8359375, kC2 = 18.8515625, kC3 = 18.6875;

float3 PqToLinear(float3 pq) {  // 1.0 = 10000 nits
    const float3 p = pow(saturate(pq), 1.0 / kM2);
    return pow(max(p - kC1, 0.0) / (kC2 - kC3 * p), 1.0 / kM1);
}
float3 LinearToPq(float3 lin) {
    const float3 x = pow(saturate(lin), kM1);
    return pow((kC1 + kC2 * x) / (1.0 + kC3 * x), kM2);
}
float3 SrgbEncode(float3 c) {
    c = saturate(c);
    return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}
float3 SrgbDecode(float3 c) {
    c = saturate(c);
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}
// Linear light between the primaries (D65; ITU-R BT.2087).
float3 Bt2020ToBt709(float3 c) {
    const float3x3 m = {1.6604910, -0.5876411, -0.0728499, -0.1245505, 1.1328999, -0.0083494,
                        -0.0181508, -0.1005789, 1.1187297};
    return mul(m, c);
}
float3 Bt709ToBt2020(float3 c) {
    const float3x3 m = {0.6274040, 0.3292820, 0.0433136, 0.0690970, 0.9195400, 0.0113612,
                        0.0163916, 0.0880132, 0.8955950};
    return mul(m, c);
}
float Luminance709(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }

float3 Cbrt(float3 v) { return sign(v) * pow(abs(v), 1.0 / 3.0); }
float3 ToOkLab(float3 c) {
    const float3x3 to_lms = {0.4122214708, 0.5363325363, 0.0514459929, 0.2119034982, 0.6806995451, 0.1073969566,
                             0.0883024619, 0.2817188376, 0.6299787005};
    const float3x3 to_lab = {0.2104542553, 0.7936177850, -0.0040720468, 1.9779984951, -2.4285922050, 0.4505937099,
                             0.0259040371, 0.7827717662, -0.8086757660};
    return mul(to_lab, Cbrt(mul(to_lms, c)));
}
float3 FromOkLab(float3 lab) {
    const float3x3 to_lms = {1.0, 0.3963377774, 0.2158037573, 1.0, -0.1055613458, -0.0638541728, 1.0, -0.0894841775,
                             -1.2914855480};
    const float3x3 to_rgb = {4.0767416621, -3.3077115913, 0.2309699292, -1.2684380046, 2.6097574011, -0.3413193965,
                             -0.0041960863, -0.7034186147, 1.7076147010};
    const float3 lms = mul(to_lms, lab);
    return mul(to_rgb, lms * lms * lms);
}
// c's lightness with the hue of `hue` (chroma scaled with c's).
float3 KeepHue(float3 c, float3 hue) {
    float3 a = ToOkLab(c);
    const float3 b = ToOkLab(hue);
    const float ca = length(a.yz), cb = length(b.yz);
    a.yz = b.yz * (cb == 0.0 ? 1.0 : ca / cb);
    return max(FromOkLab(a), 0.0);
}

// PQ to the proxy's linear light, BT.709 primaries (before the shoulder;
// negative outside BT.709).
float3 PqToProxyLinear(float3 pq) { return Bt2020ToBt709(PqToLinear(pq)) * (10000.0 / WhiteNits); }

float3 Shoulder(float3 c) {
    const float m = max(c.r, max(c.g, c.b));
    [branch] if (m > 0.75) c *= (0.75 + 0.25 * (1.0 - exp(-5.770780 * (m - 0.75)))) / max(m, 1e-6);
    return c;
}

[numthreads(16, 16, 1)]
void CSEncode(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size)) return;
    const float3 src = T0.Load(int3(id.xy, 0)).rgb;
    // Opaque: a colour input with alpha 0 makes the model put out black.
    U0[id.xy] = float4(SrgbEncode(Shoulder(max(PqToProxyLinear(src), 0.0))), 1.0);
}

// t0 the picture (PQ), t1 the proxy the model was given, t2 what it made.
[numthreads(16, 16, 1)]
void CSDecode(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size)) return;
    const float3 original = PqToProxyLinear(T0.Load(int3(id.xy, 0)).rgb);
    const float3 proxy = SrgbDecode(T1.Load(int3(id.xy, 0)).rgb);
    const float3 neural = SrgbDecode(T2.Load(int3(id.xy, 0)).rgb);
    const float3 inside = max(original, 0.0);  // what the proxy holds of it
    const float oy = Luminance709(inside), py = Luminance709(proxy), ny = Luminance709(neural);
    float3 result = original;
    [branch] if (ny > 1e-5) {
        // Below the shoulder the model's light as it made it; above, what
        // the shoulder took is added back on top of it.
        float ratio = oy / max(py, 1e-6);
        if (oy >= py) ratio = (ny + max(0.0, oy - py)) / ny;
        // The part outside BT.709 as it was.
        result = KeepHue(neural * ratio, neural) + (original - inside);
    }
    U0[id.xy] = float4(LinearToPq(max(Bt709ToBt2020(result), 0.0) * (WhiteNits / 10000.0)), 1.0);
}

// ---------------------------------------------------------------- motion

// The first level: t0 (the picture, or its proxy) at half its size, as
// display-referred luma: four texels averaged by one bilinear tap.
[numthreads(16, 16, 1)]
void CSLuma(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size)) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(Size);
    float3 c = T0.SampleLevel(Linear, uv, 0).rgb;
    if (Mode == 1) c = SrgbEncode(Shoulder(max(PqToProxyLinear(c), 0.0)));
    U0[id.xy] = float4(Luminance709(c), 0, 0, 0);
}

[numthreads(16, 16, 1)]
void CSDown(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size)) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(Size);
    U0[id.xy] = float4(T0.SampleLevel(Linear, uv, 0).r, 0, 0, 0);
}

float At(Texture2D<float4> t, int2 p, uint2 size) { return t.Load(int3(clamp(p, int2(0, 0), int2(size) - 1), 0)).r; }

// The block's mean is taken out: a fade or a flicker is not motion.
float BlockMean(Texture2D<float4> t, int2 p, int w) {
    float sum = 0;
    for (int y = -w; y <= w; ++y)
        for (int x = -w; x <= w; ++x) sum += At(t, p + int2(x, y), Size);
    return sum / float((2 * w + 1) * (2 * w + 1));
}
float Sad(int2 p, int2 v, int w, float cur_mean) {
    const float prev_mean = BlockMean(T1, p + v, w);
    float sad = 0;
    for (int y = -w; y <= w; ++y)
        for (int x = -w; x <= w; ++x)
            sad += abs((At(T0, p + int2(x, y), Size) - cur_mean) - (At(T1, p + v + int2(x, y), Size) - prev_mean));
    return sad / float((2 * w + 1) * (2 * w + 1));
}
// Where the lowest of three costs (at -1, 0, +1) really is, within half a
// pixel: the two lines of a V through them (block differences grow in a V
// with the distance, not a parabola).
float Vertex(float a, float b, float c) {
    const float d = 2.0 * (max(a, c) - b);
    return d > 1e-6 ? clamp((a - c) / d, -0.5, 0.5) : 0.0;
}

// t0 this frame's level, t1 the frame before's, t2 the vectors of the level
// below (half this size), u0 this level's vectors. Mode 1: the finest level,
// where the vector gets its fraction of a pixel (from the costs around
// the best).
[numthreads(8, 8, 1)]
void CSSearch(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size)) return;
    const int2 p = int2(id.xy);
    float2 predicted = 0;
    if (HasPrediction) predicted = 2.0 * T2.SampleLevel(Linear, (float2(p) + 0.5) / float2(Size), 0).xy;
    const int2 base = int2(round(predicted));
    const int r = int(Radius), w = int(Window);
    const float cur_mean = BlockMean(T0, p, w);
    float best = 1e9, best_sad = 0;
    int2 best_v = 0;
    for (int dy = -r; dy <= r + 1; ++dy) {
        for (int dx = -r; dx <= r; ++dx) {
            // The last row tries the zero vector (a still background) once.
            int2 v = base + int2(dx, dy);
            if (dy == r + 1) {
                if (dx != 0) continue;
                v = int2(0, 0);
            }
            const float sad = Sad(p, v, w, cur_mean);
            const float cost = sad + Lambda * length(float2(v) - predicted) + (all(v == 0) ? 0.0 : Lambda * 0.5);
            if (cost < best) {
                best = cost;
                best_sad = sad;
                best_v = v;
            }
        }
    }
    float2 result = float2(best_v);
    if (Mode == 1) {
        result.x += Vertex(Sad(p, best_v - int2(1, 0), w, cur_mean), best_sad, Sad(p, best_v + int2(1, 0), w, cur_mean));
        result.y += Vertex(Sad(p, best_v - int2(0, 1), w, cur_mean), best_sad, Sad(p, best_v + int2(0, 1), w, cur_mean));
    }
    U0[id.xy] = float4(result, 0, 0);
}

// t0 the finest level's vectors; u0 DLSSNR.MVec (R16G16_FLOAT), output pixels.
[numthreads(16, 16, 1)]
void CSMotion(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size)) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(Size);
    U0[id.xy] = float4(T0.SampleLevel(Linear, uv, 0).xy * Scale, 0, 0);
}
