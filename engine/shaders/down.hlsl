// Downscale pass (bilinear) for the VSR experiment: src -> work-size texture.
// The enhance pipeline output is at capture/window resolution (the browser has
// already bilinear-upscaled the stream into it). VSR mode downsamples to
// vsrScale% then EASU-reconstructs back - a reconstruction experiment against
// bilinear mush, NOT a resolution gain (see THIRD_PARTY_NOTICES.md scope note).
// Self-authored (trivial bilinear sample); not an AMD port.
// NOTE: ASCII-only.

Texture2D<float4> gIn : register(t0);
SamplerState gSam : register(s0); // linear, clamp
RWTexture2D<float4> gOut : register(u0);

cbuffer Consts : register(b0)
{
    float4 gC; // x=out width, y=out height, z=src width, w=src height
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
    const int2 p = int2(dtid.xy);
    if (p.x >= int(gC.x) || p.y >= int(gC.y)) return;
    const float2 uv = (float2(p) + 0.5) / gC.xy;
    gOut[p] = gIn.SampleLevel(gSam, uv, 0.0);
}
