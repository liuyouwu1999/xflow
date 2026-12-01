// EASU - Edge Adaptive Spatial Upscaling (AMD FidelityFX SUPER RESOLUTION 1.0).
//
// PORTED VERBATIM from the official open source release (MIT license):
//   https://github.com/GPUOpen-Effects/FidelityFX-FSR  ffx-fsr/ffx_fsr1.h  v1.20210629
//   Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
//   (MIT notice: THIRD_PARTY_NOTICES.md; host side: engine/src/present/vsr.h.)
// Port notes (integration-level only):
//   - FsrEasuRF/G/B implemented with texture.Load + clamp to image (gather4 needs
//     explicit offsets per API; Load is the documented alternative callback).
//   - Input is gamma-domain LDR (stream content) - FsrEasuInputF color conversion
//     left as pass-through (official default when no conversion wanted).
//   - FsrEasuCon runs on the HOST (C++ side, same math) - constants via cbuffer.
//   - Helpers APrxLoRcpF1 / APrxLoRsqF1 / APrxMedRcpF1 copied from ffx-fsr/ffx_a.h
//     (same MIT source).
// NOTE: ASCII-only (fxc + codepage safety, same as rcas.hlsl).

Texture2D<float4> gIn : register(t0);
RWTexture2D<float4> gOut : register(u0);

cbuffer Consts : register(b0)
{
    float4 gCon0; // xy=output-px->input-viewport-px scale, zw=f(pix)-0.5 preoffset
    float4 gCon1; // xy=1/inputSize (F upper-left to uv), zw=first gather4 offset
    float4 gCon2; // gather4 offsets (1),(2)
    float4 gCon3; // gather4 offset (3), w unused
    float4 gC;    // xy=output size, zw=input (small) size for Load clamp
}

// ---- ffx_a.h helpers (MIT, AMD) -------------------------------------------
#define ASatF1(a) saturate(a)
#define AMin3F3(a, b, c) min(min(a, b), c)
#define AMax3F3(a, b, c) max(max(a, b), c)
#define ARcpF1(a) (1.0 / (a))
float APrxLoRcpF1(float a) { return asfloat(0x7ef07ebbu - asuint(a)); }
float APrxLoRsqF1(float a) { return asfloat(0x5f347d74u - (asuint(a) >> 1u)); }
float APrxMedRcpF1(float a) { float b = asfloat(0x7ef19fffu - asuint(a)); return b * (-b * a + 2.0); }
//-----------------------------------------------------------------------------

// Gather4 等价的 Load 实现：回调拿到的是 UV 坐标（con1..3 都是 1/inputSize 域），
// 官方着色器用 texture.gather4——四角顺序从官方变量名几何反推：
//   p1 四角 {e,f;i,j} → 官方 ijfe.x=i(左下) .y=j(右下) .z=f(右上) .w=e(左上)
// 即返回 = (左下, 右下, 右上, 左上) 四个标量，quad 左上角 = floor(uv*size − 0.5)。
// 通道：BGRA 资源 Load 得 (B,G,R,A)；GatherRed 取 .z，GatherGreen 取 .y，
// GatherBlue 取 .x。
float4 FsrEasuLoad(int2 p)
{
    const int2 size = int2(gC.zw);
    const int2 c = clamp(p, int2(0, 0), size - 1);
    return gIn.Load(int3(c, 0));
}
float4 FsrEasuChan(float2 p, int ch)
{
    const float2 t = p * gC.zw - 0.5;
    const int2 b = (int2)floor(t);
    const float4 tl = FsrEasuLoad(int2(b.x, b.y));
    const float4 tr = FsrEasuLoad(int2(b.x + 1, b.y));
    const float4 bl = FsrEasuLoad(int2(b.x, b.y + 1));
    const float4 br = FsrEasuLoad(int2(b.x + 1, b.y + 1));
    return float4(bl[ch], br[ch], tr[ch], tl[ch]);
}
#define FsrEasuRF(p) FsrEasuChan(p, 2) // Red = BGRA Load 的 .z
#define FsrEasuGF(p) FsrEasuChan(p, 1) // Green
#define FsrEasuBF(p) FsrEasuChan(p, 0) // Blue

// Filtering for a given tap for the scalar. (official, verbatim)
void FsrEasuTapF(
    inout float3 aC, inout float1 aW, float2 off, float2 dir, float2 len,
    float1 lob, float1 clp, float3 c)
{
    float2 v;
    v.x = (off.x * (dir.x)) + (off.y * dir.y);
    v.y = (off.x * (-dir.y)) + (off.y * dir.x);
    v *= len;
    float1 d2 = v.x * v.x + v.y * v.y;
    d2 = min(d2, clp);
    float1 wB = (2.0 / 5.0) * d2 + (-1.0);
    float1 wA = lob * d2 + (-1.0);
    wB *= wB;
    wA *= wA;
    wB = (25.0 / 16.0) * wB + (-(25.0 / 16.0 - 1.0));
    float1 w = wB * wA;
    aC += c * w;
    aW += w;
}

// Accumulate direction and length. (official, verbatim)
void FsrEasuSetF(
    inout float2 dir, inout float1 len, float2 pp,
    bool biS, bool biT, bool biU, bool biV,
    float1 lA, float1 lB, float1 lC, float1 lD, float1 lE)
{
    float1 w = 0.0;
    if (biS) w = (1.0 - pp.x) * (1.0 - pp.y);
    if (biT) w = pp.x * (1.0 - pp.y);
    if (biU) w = (1.0 - pp.x) * pp.y;
    if (biV) w = pp.x * pp.y;
    float1 dc = lD - lC;
    float1 cb = lC - lB;
    float1 lenX = max(abs(dc), abs(cb));
    lenX = APrxLoRcpF1(lenX);
    float1 dirX = lD - lB;
    dir.x += dirX * w;
    lenX = ASatF1(abs(dirX) * lenX);
    lenX *= lenX;
    len += lenX * w;
    float1 ec = lE - lC;
    float1 ca = lC - lA;
    float1 lenY = max(abs(ec), abs(ca));
    lenY = APrxLoRcpF1(lenY);
    float1 dirY = lE - lA;
    dir.y += dirY * w;
    lenY = ASatF1(abs(dirY) * lenY);
    lenY *= lenY;
    len += lenY * w;
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
    const int2 ip = int2(dtid.xy);
    if (ip.x >= int(gC.x) || ip.y >= int(gC.y)) return;

    // FsrEasuF body (official, verbatim math)
    float2 pp = float2(ip) * gCon0.xy + gCon0.zw;
    float2 fp = floor(pp);
    pp -= fp;

    float2 p0 = fp * gCon1.xy + gCon1.zw;
    float2 p1 = p0 + gCon2.xy;
    float2 p2 = p0 + gCon2.zw;
    float2 p3 = p0 + gCon3.xy;
    float4 bczzR = FsrEasuRF(p0);
    float4 bczzG = FsrEasuGF(p0);
    float4 bczzB = FsrEasuBF(p0);
    float4 ijfeR = FsrEasuRF(p1);
    float4 ijfeG = FsrEasuGF(p1);
    float4 ijfeB = FsrEasuBF(p1);
    float4 klhgR = FsrEasuRF(p2);
    float4 klhgG = FsrEasuGF(p2);
    float4 klhgB = FsrEasuBF(p2);
    float4 zzonR = FsrEasuRF(p3);
    float4 zzonG = FsrEasuGF(p3);
    float4 zzonB = FsrEasuBF(p3);

    float4 bczzL = bczzB * 0.5 + (bczzR * 0.5 + bczzG);
    float4 ijfeL = ijfeB * 0.5 + (ijfeR * 0.5 + ijfeG);
    float4 klhgL = klhgB * 0.5 + (klhgR * 0.5 + klhgG);
    float4 zzonL = zzonB * 0.5 + (zzonR * 0.5 + zzonG);
    float1 bL = bczzL.x;
    float1 cL = bczzL.y;
    float1 iL = ijfeL.x;
    float1 jL = ijfeL.y;
    float1 fL = ijfeL.z;
    float1 eL = ijfeL.w;
    float1 kL = klhgL.x;
    float1 lL = klhgL.y;
    float1 hL = klhgL.z;
    float1 gL = klhgL.w;
    float1 oL = zzonL.z;
    float1 nL = zzonL.w;

    float2 dir = float2(0.0, 0.0);
    float1 len = 0.0;
    FsrEasuSetF(dir, len, pp, true, false, false, false, bL, eL, fL, gL, jL);
    FsrEasuSetF(dir, len, pp, false, true, false, false, cL, fL, gL, hL, kL);
    FsrEasuSetF(dir, len, pp, false, false, true, false, fL, iL, jL, kL, nL);
    FsrEasuSetF(dir, len, pp, false, false, false, true, gL, jL, kL, lL, oL);

    float2 dir2 = dir * dir;
    float1 dirR = dir2.x + dir2.y;
    bool zro = dirR < (1.0 / 32768.0);
    dirR = APrxLoRsqF1(dirR);
    dirR = zro ? 1.0 : dirR;
    dir.x = zro ? 1.0 : dir.x;
    dir *= float2(dirR, dirR);
    len = len * 0.5;
    len *= len;
    float1 stretch = (dir.x * dir.x + dir.y * dir.y) * APrxLoRcpF1(max(abs(dir.x), abs(dir.y)));
    float2 len2 = float2(1.0 + (stretch - 1.0) * len, 1.0 + (-0.5) * len);
    float1 lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
    float1 clp = APrxLoRcpF1(lob);

    float3 min4 = min(AMin3F3(float3(ijfeR.z, ijfeG.z, ijfeB.z), float3(klhgR.w, klhgG.w, klhgB.w), float3(ijfeR.y, ijfeG.y, ijfeB.y)),
                      float3(klhgR.x, klhgG.x, klhgB.x));
    float3 max4 = max(AMax3F3(float3(ijfeR.z, ijfeG.z, ijfeB.z), float3(klhgR.w, klhgG.w, klhgB.w), float3(ijfeR.y, ijfeG.y, ijfeB.y)),
                      float3(klhgR.x, klhgG.x, klhgB.x));
    float3 aC = float3(0.0, 0.0, 0.0);
    float1 aW = 0.0;
    FsrEasuTapF(aC, aW, float2(0.0, -1.0) - pp, dir, len2, lob, clp, float3(bczzR.x, bczzG.x, bczzB.x)); // b
    FsrEasuTapF(aC, aW, float2(1.0, -1.0) - pp, dir, len2, lob, clp, float3(bczzR.y, bczzG.y, bczzB.y)); // c
    FsrEasuTapF(aC, aW, float2(-1.0, 1.0) - pp, dir, len2, lob, clp, float3(ijfeR.x, ijfeG.x, ijfeB.x)); // i
    FsrEasuTapF(aC, aW, float2(0.0, 1.0) - pp, dir, len2, lob, clp, float3(ijfeR.y, ijfeG.y, ijfeB.y));  // j
    FsrEasuTapF(aC, aW, float2(0.0, 0.0) - pp, dir, len2, lob, clp, float3(ijfeR.z, ijfeG.z, ijfeB.z));  // f
    FsrEasuTapF(aC, aW, float2(-1.0, 0.0) - pp, dir, len2, lob, clp, float3(ijfeR.w, ijfeG.w, ijfeB.w)); // e
    FsrEasuTapF(aC, aW, float2(1.0, 1.0) - pp, dir, len2, lob, clp, float3(klhgR.x, klhgG.x, klhgB.x));  // k
    FsrEasuTapF(aC, aW, float2(2.0, 1.0) - pp, dir, len2, lob, clp, float3(klhgR.y, klhgG.y, klhgB.y));  // l
    FsrEasuTapF(aC, aW, float2(2.0, 0.0) - pp, dir, len2, lob, clp, float3(klhgR.z, klhgG.z, klhgB.z));  // h
    FsrEasuTapF(aC, aW, float2(1.0, 0.0) - pp, dir, len2, lob, clp, float3(klhgR.w, klhgG.w, klhgB.w));  // g
    FsrEasuTapF(aC, aW, float2(1.0, 2.0) - pp, dir, len2, lob, clp, float3(zzonR.z, zzonG.z, zzonB.z));  // o
    FsrEasuTapF(aC, aW, float2(0.0, 2.0) - pp, dir, len2, lob, clp, float3(zzonR.w, zzonG.w, zzonB.w));  // n

    // Normalize and dering.
    float3 pix = min(max4, max(min4, aC * (1.0 / aW)));
    gOut[ip] = float4(pix, 1.0);
}
