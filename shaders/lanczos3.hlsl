// MangaMeeyaX64 D3D11 Shaders: Blit, Linear-Light Box Pre-Reduction, Separable Dynamic-Radius Lanczos-3

Texture2D<float4> g_srcTex : register(t0);
SamplerState g_sampPoint : register(s0);
SamplerState g_sampLinear : register(s1);

cbuffer QuadCB : register(b0) {
    float4 g_ndcRect;    // x0, y0, x1, y1 in NDC (-1..1)
    float4 g_uvRect;     // u0, v0, u1, v1
    float4 g_quadParams; // x = quarter-turns CW (0..3)
};

cbuffer ResampleCB : register(b0) {
    int2 g_srcSize;          // Current input texture dimensions (including halo)
    int2 g_dstSize;          // Current render target dimensions
    float2 g_srcOrigin;      // Input edge-space coord corresponding to dst pixel 0's left/top edge
    float2 g_srcStep;        // Input pixels per dst pixel
    float2 g_radius;         // Dynamic Lanczos-3 support radius: 3.0 * max(1.0, srcStep), <= 12.0
    float2 g_invKernelScale; // 1.0 / max(1.0, srcStep)
    int g_linearLightIn;     // 1 = convert sRGB -> linear on read
    int g_linearLightOut;    // 1 = convert linear -> sRGB on write
    float g_antiRinging;     // 0.0..1.0 local 4-tap clamp weight
    int g_premulIn;          // 1 = premultiply RGB by alpha on input (first pass only)
};

struct VSOut {
    float4 pos : SV_POSITION;
    float2 uv  : TEXCOORD0;
};

// 1. Vertex Shaders
VSOut VSFullscreen(uint vid : SV_VertexID) {
    VSOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    o.uv = uv;
    return o;
}

VSOut VSQuad(uint vid : SV_VertexID) {
    VSOut o;
    float2 corner = float2(vid & 1, (vid >> 1) & 1);
    float x = lerp(g_ndcRect.x, g_ndcRect.z, corner.x);
    float y = lerp(g_ndcRect.y, g_ndcRect.w, corner.y);
    float2 tc = corner;
    int rot = int(g_quadParams.x + 0.5);
    if (rot == 1)      tc = float2(corner.y, 1.0 - corner.x);
    else if (rot == 2) tc = float2(1.0 - corner.x, 1.0 - corner.y);
    else if (rot == 3) tc = float2(1.0 - corner.y, corner.x);
    float u = lerp(g_uvRect.x, g_uvRect.z, tc.x);
    float v = lerp(g_uvRect.y, g_uvRect.w, tc.y);
    o.pos = float4(x, y, 0.0, 1.0);
    o.uv = float2(u, v);
    return o;
}

// 2. sRGB <-> Linear Helpers (IEC 61966-2-1)
float3 SrgbToLinear(float3 c) {
    c = max(c, 0.0);
    float3 lo = c / 12.92;
    float3 hi = pow((c + 0.055) / 1.055, 2.4);
    return (c <= 0.04045) ? lo : hi;
}

float3 LinearToSrgb(float3 c) {
    c = clamp(c, 0.0, 1.0);
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(c, 1.0 / 2.4) - 0.055;
    return (c <= 0.0031308) ? lo : hi;
}

float4 LoadInput(int2 coord) {
    coord = clamp(coord, int2(0, 0), g_srcSize - int2(1, 1));
    float4 s = g_srcTex.Load(int3(coord, 0));
    if (g_linearLightIn != 0) {
        s.rgb = SrgbToLinear(s.rgb);
    }
    if (g_premulIn != 0) {
        s.rgb *= s.a;
    }
    return s;
}

// 3. Blit Shaders (settled 1:1 point blit vs interactive zoom bilinear)
float4 PSBlitPoint(VSOut i) : SV_TARGET {
    return g_srcTex.Sample(g_sampPoint, i.uv);
}

float4 PSBlitBilinear(VSOut i) : SV_TARGET {
    return g_srcTex.Sample(g_sampLinear, i.uv);
}

// 4. 2x2 Box Pre-Reduction (prevents aliasing above 4x downscale)
float4 PSBoxDownsample2x(VSOut i) : SV_TARGET {
    int2 dstPx = int2(i.pos.xy);
    int2 base = dstPx * 2;
    float4 sum =
        LoadInput(base + int2(0, 0)) +
        LoadInput(base + int2(1, 0)) +
        LoadInput(base + int2(0, 1)) +
        LoadInput(base + int2(1, 1));
    float4 avg = sum * 0.25;
    if (g_linearLightOut != 0) {
        avg.rgb = LinearToSrgb(avg.rgb);
    }
    return avg;
}

// 5. Lanczos-3 Kernel
static const float kPi = 3.14159265359;

float Sinc(float x) {
    float ax = abs(x);
    if (ax < 1e-5) return 1.0;
    float px = kPi * x;
    return sin(px) / px;
}

float Lanczos3Weight(float dist, float invScale) {
    float u = abs(dist) * invScale;
    if (u >= 3.0) return 0.0;
    return Sinc(u) * Sinc(u / 3.0);
}

// 6. Horizontal Separable Pass (input -> intermediate R16G16B16A16_FLOAT, preserving rows)
float4 PSLanczosH(VSOut i) : SV_TARGET {
    int2 dstPx = int2(i.pos.xy);
    int y = clamp(dstPx.y, 0, g_srcSize.y - 1);
    float coord = g_srcOrigin.x + (float(dstPx.x) + 0.5) * g_srcStep.x - 0.5;
    float r = g_radius.x;
    float invS = g_invKernelScale.x;

    int startX = int(ceil(coord - r));
    int endX = int(floor(coord + r));

    float4 sum = float4(0.0, 0.0, 0.0, 0.0);
    float wsum = 0.0;
    for (int x = startX; x <= endX; ++x) {
        float w = Lanczos3Weight(float(x) - coord, invS);
        sum += LoadInput(int2(x, y)) * w;
        wsum += w;
    }

    float4 res = (abs(wsum) > 1e-6) ? (sum / wsum) : LoadInput(int2(int(floor(coord + 0.5)), y));

    if (g_antiRinging > 0.0) {
        int b = int(floor(coord));
        float4 c0 = LoadInput(int2(b - 1, y));
        float4 c1 = LoadInput(int2(b + 0, y));
        float4 c2 = LoadInput(int2(b + 1, y));
        float4 c3 = LoadInput(int2(b + 2, y));
        float4 mn = min(min(c0, c1), min(c2, c3));
        float4 mx = max(max(c0, c1), max(c2, c3));
        res = lerp(res, clamp(res, mn, mx), g_antiRinging);
    }

    if (g_linearLightOut != 0) {
        res.rgb = LinearToSrgb(res.rgb);
    }
    return res;
}

// 7. Vertical Separable Pass (intermediate -> cached BGRA8 output tile)
float4 PSLanczosV(VSOut i) : SV_TARGET {
    int2 dstPx = int2(i.pos.xy);
    int x = clamp(dstPx.x, 0, g_srcSize.x - 1);
    float coord = g_srcOrigin.y + (float(dstPx.y) + 0.5) * g_srcStep.y - 0.5;
    float r = g_radius.y;
    float invS = g_invKernelScale.y;

    int startY = int(ceil(coord - r));
    int endY = int(floor(coord + r));

    float4 sum = float4(0.0, 0.0, 0.0, 0.0);
    float wsum = 0.0;
    for (int y = startY; y <= endY; ++y) {
        float w = Lanczos3Weight(float(y) - coord, invS);
        sum += LoadInput(int2(x, y)) * w;
        wsum += w;
    }

    float4 res = (abs(wsum) > 1e-6) ? (sum / wsum) : LoadInput(int2(x, int(floor(coord + 0.5))));

    if (g_antiRinging > 0.0) {
        int b = int(floor(coord));
        float4 c0 = LoadInput(int2(x, b - 1));
        float4 c1 = LoadInput(int2(x, b + 0));
        float4 c2 = LoadInput(int2(x, b + 1));
        float4 c3 = LoadInput(int2(x, b + 2));
        float4 mn = min(min(c0, c1), min(c2, c3));
        float4 mx = max(max(c0, c1), max(c2, c3));
        res = lerp(res, clamp(res, mn, mx), g_antiRinging);
    }

    float rawA = res.a;
    res.rgb = (rawA > 1e-5) ? clamp(res.rgb / rawA, 0.0, 1.0) : float3(0.0, 0.0, 0.0);
    res.a = saturate(rawA);
    if (g_linearLightOut != 0) {
        res.rgb = LinearToSrgb(res.rgb);
    } else {
        res.rgb = clamp(res.rgb, 0.0, 1.0);
    }
    return res;
}
