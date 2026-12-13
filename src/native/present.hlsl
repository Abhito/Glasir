// SPDX-License-Identifier: MIT
// The native engine's two picture passes, one triangle over the viewport:
//
// PSConvert  a capture frame (Y'CbCr as the card sends it) into the picture:
//            R'G'B' in the source's own encoding (SDR: BT.709 gamma; HDR10:
//            BT.2020 PQ), at the source's size. The stages work on that.
// PSPresent  the picture the stages made into the back buffer's rectangle,
//            in the swap chain's colours.
//
// format   0 NV12, 1 P010 (planar 4:2:0: t0 = Y, t1 = CbCr at half size),
//          2 YUY2, 3 UYVY (packed 4:2:2: t0 = RGBA8 at half width, one
//          texel = two pixels: Y0 U Y1 V, or U Y0 V Y1)
// source   0 SDR: BT.709 matrix, limited range; 1 SDR, full range;
//          2 HDR10: BT.2020 non-constant luminance matrix, limited range, PQ
//          (PSPresent: 0 an SDR picture, 2 an HDR10 one)
// output   0 SDR (the swap chain is G22 / BT.709), 1 HDR10 (G2084 / BT.2020)
//
// Chroma siting as mpv assumes for a raw capture (no siting given): 4:2:0
// left (co-sited with the even luma column, between the two rows), 4:2:2
// co-sited with the even column.
//
// SDR on an SDR output and HDR10 on an HDR10 output go straight through,
// as the classic engine shows them. HDR10 on an SDR output (Windows HDR
// off) is tone-mapped with tone_map.h's curve (the screenshot's), SDR on an
// HDR10 output is put at paper white (not used yet: SDR is shown on an SDR
// swap chain and Windows composes it).

Texture2D<float4> plane0 : register(t0);
Texture2D<float4> plane1 : register(t1);
SamplerState linear_clamp : register(s0);

cbuffer Constants : register(b0) {
    uint format;
    uint source;
    uint output;
    float paper_white;   // nits: SDR white on HDR10, HDR10 tone-mapped from
    float2 size;         // the capture's width and height in pixels
    float2 pad;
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

// One luma sample of a packed (4:2:2) frame.
float packed_luma(int2 p) {
    p = clamp(p, int2(0, 0), int2(size) - 1);
    const float4 t = plane0.Load(int3(p.x >> 1, p.y, 0));
    if (format == 2) return (p.x & 1) ? t.b : t.r;  // Y0 U Y1 V
    return (p.x & 1) ? t.a : t.g;                    // U Y0 V Y1
}

// Y and CbCr as 0-1 normalised samples (the code value / the format's maximum).
void sample_ycc(float2 uv, out float y, out float2 c) {
    const float2 px = uv * size;  // luma pixels, centres at k + 0.5
    if (format <= 1) {
        y = plane0.Sample(linear_clamp, uv).r;
        // 4:2:0 left: chroma k sits on luma column 2k, between rows 2k and 2k+1.
        const float2 chroma = float2(px.x * 0.5 + 0.25, px.y * 0.5) / (size * 0.5);
        c = plane1.Sample(linear_clamp, chroma).rg;
    } else {
        // Luma by hand (two samples a texel), bilinear.
        const float2 p = px - 0.5;
        const int2 i = int2(floor(p));
        const float2 f = p - i;
        const float a = lerp(packed_luma(i), packed_luma(i + int2(1, 0)), f.x);
        const float b = lerp(packed_luma(i + int2(0, 1)), packed_luma(i + int2(1, 1)), f.x);
        y = lerp(a, b, f.y);
        // 4:2:2: chroma k sits on luma column 2k; the texel holds U and V.
        const float2 chroma = float2((px.x * 0.5 + 0.25) / (size.x * 0.5), uv.y);
        const float4 t = plane0.Sample(linear_clamp, chroma);
        c = format == 2 ? t.ga : t.rb;
    }
}

static const float m1 = 0.1593017578125, m2 = 78.84375, c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;

float3 pq_to_nits(float3 e) {
    const float3 p = pow(saturate(e), 1.0 / m2);
    return 10000.0 * pow(max(p - c1, 0.0) / (c2 - c3 * p), 1.0 / m1);
}

float3 nits_to_pq(float3 nits) {
    const float3 y = pow(saturate(nits / 10000.0), m1);
    return pow((c1 + c2 * y) / (1.0 + c3 * y), m2);
}

// tone_map.h's to_sdr (the screenshot's curve), on linear BT.709 light
// with 1.0 = paper white: colours outside BT.709 brought in toward grey of
// the same luminance, then the brightest channel rolled off above the knee
// (tanh, slope 1 at the knee) and the others kept in ratio to it. Returns
// sRGB-encoded values (the screenshot's PNG and this output agree).
float3 tone_map(float3 c) {
    const float y = dot(c, float3(0.2126, 0.7152, 0.0722));
    if (!(y > 0.0)) return 0.0;
    const float low = min(min(c.r, c.g), c.b);
    if (low < 0.0) c = y + (c - y) * (y / (y - low));
    const float knee = 0.75;
    const float high = max(max(c.r, c.g), c.b);
    if (high > knee) c *= (knee + (1.0 - knee) * tanh((high - knee) / (1.0 - knee))) / high;
    c = saturate(c);
    return c <= 0.0031308 ? 12.92 * c : 1.055 * pow(c, 1.0 / 2.4) - 0.055;
}

static const float3x3 kBt709To2020 = {
    0.6274040, 0.3292820, 0.0433136,
    0.0690970, 0.9195400, 0.0113612,
    0.0163916, 0.0880132, 0.8955950,
};
static const float3x3 kBt2020To709 = {
    1.6604910, -0.5876411, -0.0728499,
    -0.1245505, 1.1328999, -0.0083494,
    -0.0181508, -0.1005789, 1.1187297,
};

float4 PSConvert(V i) : SV_Target {
    float y;
    float2 c;
    sample_ycc(i.uv, y, c);
    // Code values on the format's own scale.
    const bool ten = format == 1;
    const float scale = ten ? 65535.0 / 64.0 : 255.0;  // P010: 10 bits in the top of 16
    const float ycode = y * scale, bias = ten ? 512.0 : 128.0;
    const float2 ccode = c * scale;
    float yy;
    float2 cc;
    if (source == 1) {  // full range
        const float maxcode = ten ? 1023.0 : 255.0;
        yy = ycode / maxcode;
        cc = (ccode - bias) / maxcode;
    } else {  // limited range
        const float k = ten ? 4.0 : 1.0;
        yy = (ycode - 16.0 * k) / (219.0 * k);
        cc = (ccode - bias) / (224.0 * k);
    }
    float3 rgb;  // non-linear R'G'B', the source's primaries
    if (source == 2)
        rgb = float3(yy + 1.4746 * cc.y, yy - 0.16455 * cc.x - 0.57135 * cc.y, yy + 1.8814 * cc.x);
    else
        rgb = float3(yy + 1.5748 * cc.y, yy - 0.1873 * cc.x - 0.4681 * cc.y, yy + 1.8556 * cc.x);
    return float4(saturate(rgb), 1);
}

// The picture (in its encoding) as the output shows it.
float3 to_output(float3 rgb, bool pq) {
    float3 out_rgb = rgb;  // the same encoding: straight through
    if (pq && output != 1) {
        // HDR10 on SDR: PQ to light, BT.2020 to BT.709, tone-mapped as the screenshot is.
        out_rgb = tone_map(mul(kBt2020To709, pq_to_nits(rgb)) / paper_white);
    } else if (!pq && output != 0) {
        // SDR on HDR10: BT.1886 (gamma 2.4), BT.709 to BT.2020, at paper white.
        out_rgb = nits_to_pq(mul(kBt709To2020, pow(rgb, 2.4)) * paper_white);
    }
    return out_rgb;
}

float4 PSPresent(V i) : SV_Target {
    return float4(to_output(saturate(plane0.Sample(linear_clamp, i.uv).rgb), source == 2), 1);
}
