// SPDX-License-Identifier: MIT
// The DLSS 5 stage's compute passes (dlss5_stage.h):
//
// - CSEncode / CSResolve: HDR10 (PQ) in and out of the display-referred
//   picture NVIDIA's model is trained on. The idea is RenoDX-DLSS5's legacy
//   PQ codec (MIT): PQ to linear light over a white of its own, BT.2020's
//   primaries to BT.709's (the model's; RenoDX's v6 does the same), a soft
//   shoulder above 0.75 on the brightest channel (the hue stays), sRGB; and
//   back, where the light the shoulder took from a highlight (the original
//   less its shouldered self, channel by channel: zero below the shoulder)
//   is added to what the model made, and colours outside BT.709 (negative
//   there, which the model never saw) keep that part of the original. No
//   division by the model's output: a highlight it made dark stays the
//   original's light, not an amplified hue. SDR needs none of it: the
//   picture goes to the model as it is. CSEncode also makes the model's
//   smaller picture at a resolution scale under 100 % (four taps, a box of
//   the scale's size), SDR or the proxy.
// - CSResolve: the model's change (its picture less what it was given) at
//   the picture's size: as it is at 100 %, else brought up guided by the
//   full picture (a joint bilateral of the four nearest: a change stays on
//   the side of an edge it belongs to). Color strength keeps that much of
//   the change of colour (the luma change stays); UI correction gives the
//   original back where the picture has been still a while and has sharp
//   edges. The black guard (GuardLift) takes back what the model lifts near
//   black: it makes a grey haze of true blacks and flattens dark shadows
//   (its training pictures have few deep blacks). Then SDR adds the change
//   to the picture, HDR10 to the full picture's proxy and decodes as above.
//   Temporal stability (before the black guard): the model's change is
//   blended with its own history, followed along the motion vectors (t5;
//   t6 the frame before's, u1 this frame's), where the game's picture there
//   has not changed (the source's luma, kept in the history's alpha, against
//   this frame's), mostly in the dark: there the model's change flickers
//   from frame to frame on a still scene (its own output, not the capture's
//   noise). A moving object, a flash, a part uncovered: the picture's luma
//   changed, the history is not used. The history never strays far from
//   this frame's change (kStableClamp): no trail even where it is trusted.
// - CSMeter (HDR10, HDR white Auto): the exposure governor. One group
//   measures the picture's key (the log-average of its light in nits, true
//   blacks left out) on a 64 x 64 grid and moves the proxy's white towards
//   the key's: 203 nits for a normal scene, lower (down to Lambda's) for a
//   dark one, so the model sees a dark scene at the levels it was trained
//   on, not crushed into its lowest codes. Slowly (Gain's seconds at
//   kSlew stops a second, nothing inside kHold), at once on a cut or a new
//   start. Its state is a 1 x 1 texture (t4 of CSEncode and CSResolve): both
//   use the same white for a frame, so dividing it back out is exact and
//   the picture's light stays the console's.
// - CSStill: how long each part of the picture has been still (no motion
//   vector, no change of luma), for UI correction: up a little each new
//   frame it is still, down fast when it moves.
// - CSLuma, CSDown: a luma pyramid of the picture (half, quarter, eighth,
//   sixteenth of its size), kept for the frame before.
// - CSSearch: block matching between the two pyramids, coarse to fine: a
//   full search at the smallest level, then a small one around the vector
//   from the level below (or zero). Each vector points from a pixel to where
//   it was in the frame before (DLSS's convention), in that level's pixels.
// - CSMotion: the half-size vectors to DLSSNR.MVec's full size and pixels.
//
// One root signature: 17 constants (b0), t0-t6, u0-u1, one linear clamp sampler.

cbuffer Constants : register(b0) {
    uint2 Size;        // what this pass writes
    uint2 SrcSize;     // what it reads (t0)
    uint Mode;         // CSEncode/CSResolve: 1 PQ; CSLuma: 1 when t0 is PQ; CSSearch: 1 the finest level;
                       // CSStill, CSMeter: 1 start again
    float WhiteNits;   // PQ: the nits that become the proxy's 1.0 before the shoulder; CSMeter: Auto's (the most)
    uint Radius;       // CSSearch: candidates +-Radius around the prediction
    uint Window;       // CSSearch: the block is (2 Window + 1)^2
    float Lambda;      // CSSearch: cost per pixel of a vector's distance from the prediction; CSMeter: the least white
    uint HasPrediction;// CSSearch: t2 holds the level below's vectors (else they start at zero)
    float Scale;       // CSMotion: t0's vectors to output pixels; CSMeter: the key (nits) below which a scene is dark
    uint Ui;           // CSResolve: UI correction on
    float ColorStrength; // CSResolve: how much of the model's change of colour is kept; CSMeter: stops of white a stop of key
    float Gain;        // CSStill: what a still frame adds; CSMeter: seconds since the frame before
    uint AutoWhite;    // CSEncode/CSResolve (PQ): 1 the white is the governor's (t4), else WhiteNits
    float BlackGuard;  // CSResolve: how much of the model's lift near black is taken back (0..1)
    float Stability;   // CSResolve: how much of the change's history is kept (0..1; 0: t6 is not read)
};

Texture2D<float4> T0 : register(t0);
Texture2D<float4> T1 : register(t1);
Texture2D<float4> T2 : register(t2);
Texture2D<float4> T3 : register(t3);
Texture2D<float4> T4 : register(t4);  // the exposure governor's state (CSMeter)
Texture2D<float4> T5 : register(t5);  // CSResolve: DLSSNR.MVec (SrcSize, its pixels)
Texture2D<float4> T6 : register(t6);  // CSResolve: the change's history (Size): rgb the change, a the source's luma
RWTexture2D<float4> U0 : register(u0);
RWTexture2D<float4> U1 : register(u1);  // CSResolve: this frame's history (as t6)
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

// The nits that become the proxy's 1.0 this frame: the governor's (log2 in
// its state's x) with HDR white Auto, else the one set.
float White() { return AutoWhite ? exp2(T4.Load(int3(0, 0, 0)).x) : WhiteNits; }

// PQ to the proxy's linear light, BT.709 primaries (before the shoulder;
// negative outside BT.709).
float3 PqToProxyLinear(float3 pq, float white) { return Bt2020ToBt709(PqToLinear(pq)) * (10000.0 / white); }

float3 Shoulder(float3 c) {
    const float m = max(c.r, max(c.g, c.b));
    [branch] if (m > 0.75) c *= (0.75 + 0.25 * (1.0 - exp(-5.770780 * (m - 0.75)))) / max(m, 1e-6);
    return c;
}

// The picture (PQ: as the proxy, before the shoulder's sRGB) at what the model is given.
float3 ModelEncode(float3 c, float white) {
    return Mode == 1 ? SrgbEncode(Shoulder(max(PqToProxyLinear(c, white), 0.0))) : c;
}

// t0 the picture; u0 the model's input at Size (the picture's own or smaller).
[numthreads(16, 16, 1)]
void CSEncode(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size)) return;
    const float white = White();
    float3 c;
    if (all(Size == SrcSize)) {
        c = ModelEncode(T0.Load(int3(id.xy, 0)).rgb, white);
    } else {
        // Four bilinear taps a quarter of the scale apart: a box as large as one of Size's pixels.
        const float2 uv = (float2(id.xy) + 0.5) / float2(Size);
        const float2 d = 0.25 / float2(Size);
        c = (ModelEncode(T0.SampleLevel(Linear, uv + float2(-d.x, -d.y), 0).rgb, white) +
             ModelEncode(T0.SampleLevel(Linear, uv + float2(d.x, -d.y), 0).rgb, white) +
             ModelEncode(T0.SampleLevel(Linear, uv + float2(-d.x, d.y), 0).rgb, white) +
             ModelEncode(T0.SampleLevel(Linear, uv + float2(d.x, d.y), 0).rgb, white)) * 0.25;
    }
    // Opaque: a colour input with alpha 0 makes the model put out black.
    U0[id.xy] = float4(c, 1.0);
}

void ChangeTaps(int2 p, float g, inout float3 sum, inout float weight);

// The model's change at the picture's pixel p (model space: sRGB-like),
// guided by g, the full picture's luma there in the same space.
float3 Change(int2 p, float g) {
    float3 sum = 0;
    float weight = 0;
    [branch] if (all(Size == SrcSize)) {
        sum = T2.Load(int3(p, 0)).rgb - T1.Load(int3(p, 0)).rgb;
        weight = 1.0;
    } else {
        ChangeTaps(p, g, sum, weight);
    }
    return sum / weight;
}

void ChangeTaps(int2 p, float g, inout float3 sum, inout float weight) {
    const float2 at = (float2(p) + 0.5) * float2(SrcSize) / float2(Size) - 0.5;
    const int2 b = int2(floor(at));
    const float2 f = at - float2(b);
    [unroll] for (int i = 0; i < 4; ++i) {
        const int2 o = int2(i & 1, i >> 1);
        const int3 q = int3(clamp(b + o, int2(0, 0), int2(SrcSize) - 1), 0);
        const float3 given = T1.Load(q).rgb, made = T2.Load(q).rgb;
        const float bilinear = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
        const float dl = Luminance709(given) - g;
        const float w = bilinear * exp(-dl * dl * 60.0) + 1e-5;  // a luma step of ~0.11 halves it
        sum += w * (made - given);
        weight += w;
    }
}

// How sharp the picture's edges are within 2 pixels of p (0..1), from t0 in
// its own encoding: full from a step of about 0.16 (HUD text and icons on a
// scene), so the model's halo beside such an edge is covered too.
float EdgeAt(int2 p) {
    float lo = 1e9, hi = -1e9;
    [unroll] for (int y = -2; y <= 2; ++y)
        [unroll] for (int x = -2; x <= 2; ++x) {
            const float l = Luminance709(T0.Load(int3(clamp(p + int2(x, y), int2(0, 0), int2(Size) - 1), 0)).rgb);
            lo = min(lo, l);
            hi = max(hi, l);
        }
    return saturate((hi - lo - 0.035) * 8.0);
}

// The black guard. The model lifts what is near black (its training
// pictures have few deep blacks): true blacks become a grey haze and dark
// shadows lose their contrast, and the haze moves with its history. Its
// lift (a positive change; darkening is kept) is taken back in two ways,
// both nothing where the model changes nothing:
// - model space: faded out below a luma of kShadowTop, all of it at black;
// - linear light: what is added over the given light softly limited to
//   kLiftRatio times its luminance (plus kLiftFloor), so it goes to nothing
//   as the given light does; midtones are not touched (the limit is a
//   fourth-power knee: 0.03 % less at a fifth of it).
// Model space is sRGB-like for SDR and HDR10's proxy alike.
static const float kShadowTop = 0.08;   // sRGB: about 0.7 % of white in linear light
static const float kLiftRatio = 1.5;
static const float kLiftFloor = 5e-5;   // linear: 0.01 nits at a 203-nit white
float3 GuardLift(float3 given, float3 change) {
    float3 guarded = change;
    [branch] if (BlackGuard > 0.0) {
        const float fade = smoothstep(0.0, kShadowTop, Luminance709(saturate(given)));
        guarded = min(change, 0.0) + max(change, 0.0) * lerp(1.0, fade, BlackGuard);
        const float3 base = SrgbDecode(given), made = SrgbDecode(given + guarded);
        const float3 d = max(made - base, 0.0);
        float3 t = d / (kLiftRatio * Luminance709(base) + kLiftFloor);
        t *= t;
        const float3 bounded = lerp(made, base + d * rsqrt(sqrt(1.0 + t * t)), BlackGuard);
        guarded = d > 0.0 ? SrgbEncode(bounded) - given : guarded;
    }
    return guarded;
}

// Temporal stability. The model's change in the dark flickers from frame to
// frame on a still scene (its sign too, in shadows of a few nits); this keeps
// part of what it was where the game's picture is the same, followed along
// the motion vectors:
// - trust: the source's luma where the pixel was (the history's alpha)
//   against now; any real change of the picture (motion the vectors missed,
//   a flash, a part uncovered) and the history is not used;
// - most in the dark (model space luma below kStableDark's), a little in
//   bright parts (kStableBright of it), which stay as responsive as they were;
// - the history kept within kStableClamp of this frame's change: whatever is
//   trusted, it cannot pull a change from somewhere else into this pixel.
static const float2 kStableTrust = float2(0.015, 0.045);  // luma step: trusted below, not at all above
static const float2 kStableDark = float2(0.08, 0.40);     // luma: all of it below, kStableBright above
static const float kStableBright = 0.30;
static const float kStableMost = 0.85;                    // the history's weight at Stability 1, dark, trusted
static const float kStableClamp = 0.08;
float3 Stabilize(int2 p, float luma, float3 change) {
    float3 stable = change;
    [branch] if (Stability > 0.0) {
        // Where the pixel was: DLSSNR.MVec at the model's size, in its pixels.
        const int2 sp = clamp(int2((float2(p) + 0.5) * float2(SrcSize) / float2(Size)), int2(0, 0), int2(SrcSize) - 1);
        const float2 mv = T5.Load(int3(sp, 0)).xy * (float2(Size) / float2(SrcSize));
        const float2 uv = (float2(p) + 0.5 + mv) / float2(Size);
        [branch] if (all(uv >= 0.0) && all(uv <= 1.0)) {
            const float4 was = T6.SampleLevel(Linear, uv, 0);
            const float trust = 1.0 - smoothstep(kStableTrust.x, kStableTrust.y, abs(luma - was.a));
            const float dark = lerp(kStableBright, 1.0, 1.0 - smoothstep(kStableDark.x, kStableDark.y, luma));
            const float3 prev = clamp(was.rgb, change - kStableClamp, change + kStableClamp);
            stable = lerp(change, prev, saturate(Stability * kStableMost * dark * trust));
        }
    }
    return stable;
}

// t0 the picture (PQ or SDR) at Size, t1 what the model was given and t2
// what it made (SrcSize), t3 the stillness (CSStill; with UI correction),
// t4 the exposure governor's state (with AutoWhite), t5 DLSSNR.MVec and t6
// the change's history (with Stability); u1 this frame's history.
[numthreads(16, 16, 1)]
void CSResolve(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size)) return;
    const int2 p = int2(id.xy);
    const float white = White();
    const float3 src = T0.Load(int3(p, 0)).rgb;
    const float3 given = ModelEncode(src, white);
    const float luma = Luminance709(given);
    float3 change = Change(p, luma);
    const float y = Luminance709(change);
    change = Stabilize(p, luma, y + (change - y) * ColorStrength);
    U1[id.xy] = float4(change, luma);
    change = GuardLift(given, change);
    float3 result;
    if (Mode == 1) {
        const float3 original = PqToProxyLinear(src, white);
        const float3 neural = SrgbDecode(saturate(given + change));
        const float3 inside = max(original, 0.0);  // what the proxy holds of it
        // The model's light as it made it, plus what the shoulder took (zero
        // below it), plus the part outside BT.709 as it was.
        const float3 lin = neural + (inside - Shoulder(inside)) + (original - inside);
        result = LinearToPq(max(Bt709ToBt2020(lin), 0.0) * (white / 10000.0));
    } else {
        result = saturate(src + change);
    }
    if (Ui) {
        const float still = T3.SampleLevel(Linear, (float2(p) + 0.5) / float2(Size), 0).r;
        result = lerp(result, src, smoothstep(0.55, 0.95, still) * EdgeAt(p));
    }
    U0[id.xy] = float4(result, 1.0);
}

// t0 this frame's half-size luma, t1 the frame before's, t2 the half-size
// vectors (that level's pixels), t3 the stillness so far; Mode 1 starts again.
[numthreads(16, 16, 1)]
void CSStill(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size)) return;
    if (Mode == 1) {
        U0[id.xy] = 0;
        return;
    }
    const int3 p = int3(id.xy, 0);
    const float2 v = T2.Load(p).xy;
    const bool still = abs(T0.Load(p).r - T1.Load(p).r) < 0.012 && dot(v, v) < 0.0625;
    const float was = T3.Load(p).r;
    U0[id.xy] = float4(still ? min(1.0, was + Gain) : max(0.0, was - 0.34), 0, 0, 0);
}

// ---------------------------------------------------------------- exposure

static const float kMeterFloor = 0.01;  // nits: below it a sample is black (bars, true blacks, their noise)
static const float kMeterTop = 1000.0;  // nits: a highlight counts as this much at most
static const float kKeySeconds = 0.5;   // the key's smoothing
static const float kSlew = 1.2;         // stops a second the white moves at most (0.02 a frame at 60 fps)
static const float kHold = 0.1;         // stops: nearer the target than this, the white stays
static const float kCut = 1.5;          // stops the key jumps from one frame to the next: a cut

// log2 of the white for a key (log2 nits): WhiteNits from Scale's key up,
// ColorStrength stops lower a stop darker, never below Lambda.
float AutoTarget(float key) {
    const float stops = clamp(ColorStrength * (log2(Scale) - key), 0.0, log2(WhiteNits / Lambda));
    return log2(WhiteNits) - stops;
}

groupshared float g_sum[256];
groupshared float g_count[256];

// t0 the picture (PQ), t1 the governor's state so far; u0 its new state
// (1 x 1): x log2 of the white (nits), y the smoothed key, z this frame's
// key (log2 nits), w the cuts seen. Mode 1: start again (the white snaps).
// Dispatched as one group.
[numthreads(16, 16, 1)]
void CSMeter(uint3 tid : SV_GroupThreadID, uint gi : SV_GroupIndex) {
    float sum = 0, count = 0;
    [unroll] for (uint j = 0; j < 4; ++j)
        [unroll] for (uint i = 0; i < 4; ++i) {
            const float2 uv = (float2(tid.xy * 4 + uint2(i, j)) + 0.5) / 64.0;
            const float nits = dot(PqToLinear(T0.SampleLevel(Linear, uv, 0).rgb), float3(0.2627, 0.6780, 0.0593)) * 10000.0;
            if (nits > kMeterFloor) {
                sum += log2(min(nits, kMeterTop));
                count += 1.0;
            }
        }
    g_sum[gi] = sum;
    g_count[gi] = count;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = 128; s > 0; s >>= 1) {
        if (gi < s) {
            g_sum[gi] += g_sum[gi + s];
            g_count[gi] += g_count[gi + s];
        }
        GroupMemoryBarrierWithGroupSync();
    }
    if (gi != 0) return;
    // The lit samples' log-average, taken towards black when fewer than a
    // quarter of the picture is lit (a night scene; bars alone do not).
    const float lit = g_count[0] / 4096.0;
    const float floor_key = log2(kMeterFloor);
    const float key = g_count[0] > 0.0 ? lerp(floor_key, g_sum[0] / g_count[0], saturate(lit * 4.0)) : floor_key;
    const float4 was = T1.Load(int3(0, 0, 0));
    const bool start = Mode == 1 || was.x <= 0.0;  // x is log2 of at least 64 nits once valid
    float4 now = was;
    now.z = key;
    if (start || abs(key - was.z) > kCut) {
        now.x = AutoTarget(key);
        now.y = key;
        if (!start) now.w += 1.0;
    } else {
        const float dt = clamp(Gain, 0.0, 0.1);
        now.y = was.y + (key - was.y) * (1.0 - exp(-dt / kKeySeconds));
        const float d = AutoTarget(now.y) - was.x;
        const float step = kSlew * dt;
        now.x = abs(d) <= kHold ? was.x : was.x + clamp(d - sign(d) * kHold, -step, step);
    }
    U0[uint2(0, 0)] = now;
}

// ---------------------------------------------------------------- motion

// The first level: t0 (the picture, or its proxy) at half its size, as
// display-referred luma: four texels averaged by one bilinear tap.
[numthreads(16, 16, 1)]
void CSLuma(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size)) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(Size);
    float3 c = T0.SampleLevel(Linear, uv, 0).rgb;
    if (Mode == 1) c = SrgbEncode(Shoulder(max(PqToProxyLinear(c, WhiteNits), 0.0)));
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
// How much detail the block has: its mean absolute difference from its mean.
float BlockDetail(Texture2D<float4> t, int2 p, int w, float mean) {
    float sum = 0;
    for (int y = -w; y <= w; ++y)
        for (int x = -w; x <= w; ++x) sum += abs(At(t, p + int2(x, y), Size) - mean);
    return sum / float((2 * w + 1) * (2 * w + 1));
}

// Flat blocks at the finest level (dark shadows, a clear sky): the
// capture's noise is all there is to match, so any vector fits about as
// well, a new one each frame, and DLSS 5's history shimmers with them. A
// block with less detail than kFlatDetail whose zero vector costs no more
// than the noise (kNoiseSad) is still; up to 2.5 times that detail, another
// vector must beat zero by up to the noise, and its fraction of a pixel
// fades. Luma in model space (sRGB-like); a 10-bit capture's noise in dark
// parts of the picture is a few thousandths there.
static const float kFlatDetail = 0.006;
static const float kNoiseSad = 0.012;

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
    if (HasPrediction) {
        uint pw = 0, ph = 0;
        T2.GetDimensions(pw, ph);
        const int2 cp = int2(min(id.xy >> 1, uint2(pw - 1, ph - 1)));
        predicted = 2.0 * T2.Load(int3(cp, 0)).xy;
    }
    const int2 base = int2(round(predicted));
    const int r = int(Radius), w = int(Window);
    const float cur_mean = BlockMean(T0, p, w);
    float flat = 0;
    if (Mode == 1) {
        flat = 1.0 - smoothstep(kFlatDetail, 2.5 * kFlatDetail, BlockDetail(T0, p, w, cur_mean));
        [branch] if (flat >= 1.0) {
            [branch] if (Sad(p, int2(0, 0), w, cur_mean) <= kNoiseSad) {
                U0[id.xy] = float4(0, 0, 0, 0);
                return;
            }
        }
    }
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
            // The zero-motion rescue (dy == r + 1) must not pay the distance penalty
            // against a fast-orbiting background, or still characters lose to the scenery.
            const float penalty = (dy == r + 1) ? (Lambda * 2.0)
                                                : (Lambda * length(float2(v) - predicted) +
                                                   (all(v == 0) ? 0.0 : Lambda * 0.5 + flat * kNoiseSad));
            const float cost = sad + penalty;
            if (cost < best) {
                best = cost;
                best_sad = sad;
                best_v = v;
            }
        }
    }
    float2 result = float2(best_v);
    if (Mode == 1 && flat < 1.0) {
        const float keep = 1.0 - flat;
        result.x += keep * Vertex(Sad(p, best_v - int2(1, 0), w, cur_mean), best_sad, Sad(p, best_v + int2(1, 0), w, cur_mean));
        result.y += keep * Vertex(Sad(p, best_v - int2(0, 1), w, cur_mean), best_sad, Sad(p, best_v + int2(0, 1), w, cur_mean));
    }
    U0[id.xy] = float4(result, 0, 0);
}

// t0 the finest level's vectors; u0 DLSSNR.MVec (R16G16_FLOAT), output pixels.
[numthreads(16, 16, 1)]
void CSMotion(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy >= Size)) return;
    // Nearest-neighbour lookup avoids blending a fast-orbiting background vector
    // with a still character's zero vector across the silhouette edge.
    uint sw = 0, sh = 0;
    T0.GetDimensions(sw, sh);
    const int2 sp = clamp(int2((id.xy * uint2(sw, sh)) / Size), int2(0, 0), int2(int(sw) - 1, int(sh) - 1));
    U0[id.xy] = float4(T0.Load(int3(sp, 0)).xy * Scale, 0, 0);
}
