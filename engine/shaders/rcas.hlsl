// RCAS - Robust Contrast Adaptive Sharpening (AMD FidelityFX SUPER RESOLUTION 1.0).
//
// PORTED VERBATIM from the official open source release (MIT license):
//   https://github.com/GPUOpen-Effects/FidelityFX-FSR  ffx-fsr/ffx_fsr1.h  v1.20210629
//   Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
//   (MIT permission notice reproduced in this repository's THIRD_PARTY_NOTES.md
//    and in engine/src/present/rcas.h next to the host side.)
// Port notes (the only deviations, all integration-level):
//   - FsrRcasLoadF clamps coordinates to the image (official sample assumes the
//     caller handles edges; Load out-of-range would read black and dim borders).
//   - FSR_RCAS_PASSTHROUGH_ALPHA enabled (compose/passthrough alpha must survive).
//   - FSR_RCAS_DENOISE left OFF (official recommendation: prefer film grain after;
//     stream content has compression noise where we keep true edges).
//   - APrxMedRcpF1 / helper math copied from ffx-fsr/ffx_a.h (same MIT source).
//   - XS addition (gC.w != 0, the default): "luma-only" output stage at the end of main() — the
//     sharpening is computed exactly as upstream, but only the sharpened *luma* difference is added
//     back to all three channels, so chroma is left untouched. Streams are 4:2:0: sharpening R/G/B
//     separately turns the chroma bleed at moving colour edges into red/green ringing
//     (2026-11-29 user report). gC.w == 0 gives the unmodified upstream result.
// Sharpness constant: FsrRcasCon(con, stops) where 0.0 = maximum sharpness and
// N>0 = N stops (halvings) of sharpness reduction; engine maps config
// sharpenStrength (0..2) straight to stops.
// NOTE: ASCII-only (fxc + codepage safety, same as synth.hlsl).

Texture2D<float4> gIn : register(t0);
RWTexture2D<float4> gOut : register(u0);

cbuffer Consts : register(b0)
{
    float4 gC; // x=sharpness (linear, exp2(-stops)), y=width, z=height, w=luma-only (0/1)
}

// ---- ffx_a.h helpers (MIT, AMD) -------------------------------------------
#define ASatF1(a) saturate(a)
#define AMin3F1(a, b, c) min(min(a, b), c)
#define AMax3F1(a, b, c) max(max(a, b), c)
#define ARcpF1(a) (1.0 / (a))
// Medium precision reciprocal approximation (ffx_a.h line 1844, verbatim).
float APrxMedRcpF1(float a)
{
    float b = asfloat(0x7ef19fffu - asuint(a));
    return b * (-b * a + 2.0);
}
#define FSR_RCAS_LIMIT (0.25 - (1.0 / 16.0))
//-----------------------------------------------------------------------------

float4 FsrRcasLoadF(int2 p)
{
    const int2 c = clamp(p, int2(0, 0), int2(gC.y, gC.z) - 1);
    return gIn.Load(int3(c, 0));
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
    const int2 ip = int2(dtid.xy);
    if (ip.x >= int(gC.y) || ip.y >= int(gC.z)) return;

    // Algorithm uses minimal 3x3 pixel neighborhood.
    //    b
    //  d e f
    //    h
    const int2 sp = ip;
    const float3 b = FsrRcasLoadF(sp + int2(0, -1)).rgb;
    const float3 d = FsrRcasLoadF(sp + int2(-1, 0)).rgb;
    const float4 ee = FsrRcasLoadF(sp); // FSR_RCAS_PASSTHROUGH_ALPHA
    const float3 e = ee.rgb;
    const float3 f = FsrRcasLoadF(sp + int2(1, 0)).rgb;
    const float3 h = FsrRcasLoadF(sp + int2(0, 1)).rgb;

    // Luma times 2. (official: bL = bB*0.5 + (bR*0.5 + bG), etc.)
    const float bL = b.b * 0.5 + (b.r * 0.5 + b.g);
    const float dL = d.b * 0.5 + (d.r * 0.5 + d.g);
    const float eL = e.b * 0.5 + (e.r * 0.5 + e.g);
    const float fL = f.b * 0.5 + (f.r * 0.5 + f.g);
    const float hL = h.b * 0.5 + (h.r * 0.5 + h.g);
    // Noise detection.
    float nz = 0.25 * bL + 0.25 * dL + 0.25 * fL + 0.25 * hL - eL;
    nz = ASatF1(abs(nz)
                * APrxMedRcpF1(AMax3F1(AMax3F1(bL, dL, eL), fL, hL)
                               - AMin3F1(AMin3F1(bL, dL, eL), fL, hL)));
    nz = -0.5 * nz + 1.0;

    // Min and max of ring.
    const float mn4R = min(AMin3F1(b.r, d.r, f.r), h.r);
    const float mn4G = min(AMin3F1(b.g, d.g, f.g), h.g);
    const float mn4B = min(AMin3F1(b.b, d.b, f.b), h.b);
    const float mx4R = max(AMax3F1(b.r, d.r, f.r), h.r);
    const float mx4G = max(AMax3F1(b.g, d.g, f.g), h.g);
    const float mx4B = max(AMax3F1(b.b, d.b, f.b), h.b);
    // Immediate constants for peak range.
    const float2 peakC = float2(1.0, -1.0 * 4.0);
    // Limiters, these need to be high precision RCPs.
    const float hitMinR = min(mn4R, e.r) * ARcpF1(4.0 * mx4R);
    const float hitMinG = min(mn4G, e.g) * ARcpF1(4.0 * mx4G);
    const float hitMinB = min(mn4B, e.b) * ARcpF1(4.0 * mx4B);
    const float hitMaxR = (peakC.x - max(mx4R, e.r)) * ARcpF1(4.0 * mn4R + peakC.y);
    const float hitMaxG = (peakC.x - max(mx4G, e.g)) * ARcpF1(4.0 * mn4G + peakC.y);
    const float hitMaxB = (peakC.x - max(mx4B, e.b)) * ARcpF1(4.0 * mn4B + peakC.y);
    const float lobeR = max(-hitMinR, hitMaxR);
    const float lobeG = max(-hitMinG, hitMaxG);
    const float lobeB = max(-hitMinB, hitMaxB);
    float lobe = max(-FSR_RCAS_LIMIT, min(AMax3F1(lobeR, lobeG, lobeB), 0.0)) * gC.x;
    // (FSR_RCAS_DENOISE off: lobe *= nz skipped, see header.)

    // Resolve, which needs the medium precision rcp approximation to avoid
    // visible tonality changes.
    const float rcpL = APrxMedRcpF1(4.0 * lobe + 1.0);
    const float pixR = (lobe * b.r + lobe * d.r + lobe * h.r + lobe * f.r + e.r) * rcpL;
    const float pixG = (lobe * b.g + lobe * d.g + lobe * h.g + lobe * f.g + e.g) * rcpL;
    const float pixB = (lobe * b.b + lobe * d.b + lobe * h.b + lobe * f.b + e.b) * rcpL;

    // XS luma-only stage (see header): keep the sharpened luma, keep the pixel's original chroma.
    float3 outc = float3(pixR, pixG, pixB);
    if (gC.w > 0.5) {
        const float pixL = pixB * 0.5 + (pixR * 0.5 + pixG); // luma x2, same weights as eL
        const float dL = (pixL - eL) * 0.5;
        outc = e.rgb + dL;
    }
    gOut[ip] = float4(outc, ee.a);
}
