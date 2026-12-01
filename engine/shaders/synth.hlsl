// Synthesis pass: frame synthesis from a pair of captured frames and NVOFA optical flow.
//
// Inputs:
//   gSlots[8]  capture ring slots (BGRA8); prev/cur selected per tick via root
//              constants (dynamic descriptor indexing, statically bound once).
//   gFlow[4]   NVOFA flow, R16G16_SINT, quarter-res grid-4. Layout per pair p
//              (root const flowIdx = p*2): gFlow[flowIdx]   = outputBuffer
//              (B->A back-pointing), gFlow[flowIdx+1] = bwdOutputBuffer
//              (A->B back-pointing). Vectors are S10.5 fixed point (lowest 5
//              bits fractional) in full-pixel units -> divide by 32.
//   gC         x=phi (0=A, 1=B, >1 = extrapolate past B), yz=full texel size
//   gC2        x=prevSlot, y=curSlot, z=flowIdx (=pair*2), w=uiProtection 0..1
// Output: gOut RGBA8 synthesized frame.
//
// Field semantics (NVOFA convention verified by hw-test 2b smoke against an
// 8px-shifted square: raw -256/32 = -8px exactly):
//   fB    = gFlow[flowIdx]    B->A back-pointing: A-pos = B-pos + fB
//   fF    = -gFlow[flowIdx+1] A->B displacement +d: B-pos = A-pos + fF
// For a pixel at pf with forward displacement d (content moved by d from A to B):
//   its content is at A position pf - phi*d and at B position pf + (1-phi)*d.
//
// Algorithm (written from scratch):
//   1. Static pixel (same colour in A and B): show B untouched. Nothing to
//      interpolate; any resampling/blend only differs from the passthrough
//      frames of the same still scene (47Hz shimmer at 144Hz out).
//   2. Pick THIS pixel's displacement by photometric cost. Flow is one vector
//      per 4x4 block; a block holding static text over a panning background
//      gets ~0, an object edge gets its neighbour's vector. Candidates: the
//      block's own vectors, zero, and neighbours whose trajectory actually
//      crosses this pixel. The cost is the colour mismatch of A and B at the
//      positions the candidate implies. Correct vectors match, wrong ones do
//      not, so no explicit "is this UI" decision is needed.
//   3. Compose: if both warped sides agree, blend by time (a true in-between
//      frame). If they disagree (occlusion, or one side is on another layer),
//      take the side whose local flow agrees with the chosen vector instead of
//      averaging two different things (that average is a ghost). If neither
//      side is trustworthy, hold the real pixel.
//
// Regression test: engine/tests/synth_identity_test.cpp (still content must be
// pixel-identical, pans must land exactly, UI over motion must stay put).
// NOTE: ASCII-only (fxc + codepage safety).

SamplerState gSam : register(s0); // bilinear, clamp (state created in compose_d3d11.h)
Texture2D<float4> gSlots[8] : register(t0);
Texture2D<int2> gFlow[4] : register(t8);
RWTexture2D<float4> gOut : register(u0);

cbuffer Consts : register(b0)
{
    float4 gC;  // x=phi, y=width, z=height, w=unused
    float4 gC2; // x=prevSlot, y=curSlot, z=flowIdx, w=uiProtection
}

// pos is in "pixel-center" coordinates: the center of pixel p is p + 0.5, so the
// legal range is [0.5, size - 0.5].
float2 clampPix(float2 pos)
{
    return clamp(pos, float2(0.5, 0.5), gC.yz - 0.5);
}

float4 samplePix(int slotIdx, float2 pos)
{
    // pos is already pixel-center based: uv = pos / size lands exactly on a texel
    // center, so with zero flow the sample IS the original pixel. Do NOT add 0.5
    // here again -- that put every sample between two texels, i.e. a half-pixel
    // bilinear blur on every synthesized frame while passthrough frames stayed
    // crisp: at 144Hz that is 1 sharp + 2 soft frames per source frame = the
    // whole picture "boiling" at 47Hz (static text measured 4050<->4800 gradient
    // energy frame to frame; user report "flicker").
    const float2 uv = clampPix(pos) / gC.yz;
    // SM5 (DXBC) cannot dynamically index resource arrays -> literal-index
    // select; indices are uniform per dispatch so the branch is cheap.
    // (Result pre-initialized: fxc X4000 false positive on the if-ladder.)
    float4 px = gSlots[7].SampleLevel(gSam, uv, 0);
    if (slotIdx == 0) px = gSlots[0].SampleLevel(gSam, uv, 0);
    if (slotIdx == 1) px = gSlots[1].SampleLevel(gSam, uv, 0);
    if (slotIdx == 2) px = gSlots[2].SampleLevel(gSam, uv, 0);
    if (slotIdx == 3) px = gSlots[3].SampleLevel(gSam, uv, 0);
    if (slotIdx == 4) px = gSlots[4].SampleLevel(gSam, uv, 0);
    if (slotIdx == 5) px = gSlots[5].SampleLevel(gSam, uv, 0);
    if (slotIdx == 6) px = gSlots[6].SampleLevel(gSam, uv, 0);
    return px;
}

// Quarter-res flow (grid 4): integer Load at cell floor(pos/4); S10.5 -> px.
// (SINT resources cannot be sampled.)
float2 loadFlow(int flowIdx, float2 pos)
{
    const int2 cell = int2(floor(pos / 4.0));
    int2 v;
    if (flowIdx == 0) v = gFlow[0].Load(int3(cell, 0));
    else if (flowIdx == 1) v = gFlow[1].Load(int3(cell, 0));
    else if (flowIdx == 2) v = gFlow[2].Load(int3(cell, 0));
    else v = gFlow[3].Load(int3(cell, 0));
    return float2(v) / 32.0;
}

// Largest channel difference of two colours (0..1).
float maxDiff3(float3 a, float3 b)
{
    const float3 d = abs(a - b);
    return max(d.r, max(d.g, d.b));
}

// Codec noise sits below this; a pair closer than it counts as "the same".
static const float kNoise = 0.03;
// Cost given to a candidate that cannot be checked because one of its samples
// is hidden behind something that did not move (UI, a still object).
static const float kUnverifiable = 0.05;

// Photometric cost of a candidate displacement d for the output pixel pf at
// time phi: the content of pf is at pf-phi*d in A and pf+(1-phi)*d in B; if d is
// right those two are the same scene point and must have the same colour.
// If one of the two positions holds content that is identical in A and B, that
// position is a still layer and hides what is behind it in that frame: the
// mismatch says nothing about d, so the candidate gets a neutral cost (worse than
// a real match, better than a clear miss).
float candCost(float2 pf, float2 d, int prevIdx, int curIdx, float phi)
{
    const float2 posA = clampPix(pf - phi * d);
    const float2 posB = clampPix(pf + (1.0 - phi) * d);
    const float3 a = samplePix(prevIdx, posA).rgb;
    const float3 b = samplePix(curIdx, posB).rgb;
    const float diff = maxDiff3(a, b);
    if (diff > kNoise
        && (maxDiff3(a, samplePix(curIdx, posA).rgb) < kNoise
            || maxDiff3(b, samplePix(prevIdx, posB).rgb) < kNoise)) {
        return kUnverifiable;
    }
    return diff;
}

static const int2 kDirs[8] = {
    int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1),
    int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1)
};

// Look at the 8 blocks around pf at distance rad for a better vector. Only
// neighbours whose trajectory crosses this pixel at time phi are considered
// (A side: it is at q+phi*dn, B side: at q-(1-phi)*dn), so a parallel layer
// that merely moves nearby cannot take the pixel over.
void searchRing(float2 pf, int fIdx, int prevIdx, int curIdx, float phi, float rad,
                inout float2 d, inout float best)
{
    const float accept = 4.5 + 0.18 * rad;
    const float bias = 0.008 + 0.004 * (rad / 12.0);
    [unroll] for (int k = 0; k < 8; ++k) {
        const float2 o = float2(kDirs[k]) * rad;
        const float2 dn = -loadFlow(fIdx, pf + o);
        const bool crosses = length(o + phi * dn) <= accept
                             || length(o - (1.0 - phi) * dn) <= accept;
        const float c = (crosses ? candCost(pf, dn, prevIdx, curIdx, phi) : 9.0) + bias;
        if (c < best) {
            best = c;
            d = dn;
        }
    }
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
    const int2 p = int2(dtid.xy);
    if (p.x >= int(gC.y) || p.y >= int(gC.z)) return;
    const float2 pf = float2(p) + 0.5;
    const int prevIdx = int(gC2.x);
    const int curIdx = int(gC2.y);
    const int fIdx = (int(gC2.z) & ~1) & 3; // pair base (even)
    const float phi = gC.x;
    // Colour-difference threshold scaled by the UI-protection strength
    // (0 = practically off, 1 = wide). Two frames of codec noise sit below it.
    const float thr = lerp(0.004, 0.03, saturate(gC2.w));
    // A candidate this good needs no further search (noise + resampling).
    const float kGood = 0.08;
    // Below this the pixel counts as "did not move" (px/frame).
    const float kStill = 0.2;

    // ---- 1) Static pixel: hold the real one --------------------------------
    const float3 rawB = samplePix(curIdx, pf).rgb;
    const float3 rawA = samplePix(prevIdx, pf).rgb;
    if (length(rawA - rawB) < thr) {
        gOut[p] = float4(rawB, 1.0);
        return;
    }

    // ---- 2) This pixel's displacement, by photometric cost -------------------
    const float2 fB = loadFlow(fIdx, pf);      // B->A, back-pointing
    const float2 fF = -loadFlow(fIdx + 1, pf); // A->B
    const bool pairAgrees = length(fF + fB) < 1.0;
    float2 d = pairAgrees ? 0.5 * (fF - fB) : fF;
    float best = candCost(pf, d, prevIdx, curIdx, phi);
    if (!pairAgrees) {
        const float c = candCost(pf, -fB, prevIdx, curIdx, phi) + 0.002;
        if (c < best) {
            best = c;
            d = -fB;
        }
    }
    { // zero: the pixel itself did not move (only its codec noise changed)
        const float c = candCost(pf, float2(0.0, 0.0), prevIdx, curIdx, phi) + 0.004;
        if (c < best) {
            best = c;
            d = float2(0.0, 0.0);
        }
    }
    if (best > kGood) searchRing(pf, fIdx, prevIdx, curIdx, phi, 4.0, d, best);
    if (best > kGood) searchRing(pf, fIdx, prevIdx, curIdx, phi, 12.0, d, best);

    // ---- 3) Compose ---------------------------------------------------------
    float3 outc = rawB;
    if (length(d) < kStill) {
        // Changed in place (a flash, a subtitle line swapping, a counter): the
        // change happens at one instant, so switch instead of cross-fading --
        // a cross-fade shows both states on top of each other.
        if (phi < 1.0) outc = lerp(rawA, rawB, smoothstep(0.35, 0.65, phi));
    } else {
        const float2 posA = clampPix(pf - phi * d);
        const float2 posB = clampPix(pf + (1.0 - phi) * d);
        const float3 colA = samplePix(prevIdx, posA).rgb;
        const float3 colB = samplePix(curIdx, posB).rgb;
        const float3 cd = abs(colA - colB);
        const float colorDiff = max(cd.r, max(cd.g, cd.b));
        if (phi > 1.0) {
            // Extrapolation past B: only the B side exists. Trust it while the
            // flow along the trajectory stays the same vector, else hold.
            const float errB = length(d + loadFlow(fIdx, posB));
            outc = errB < 6.0 ? colB : rawB;
        } else if (colorDiff < thr) {
            // Both sides agree: a true in-between frame.
            outc = lerp(colA, colB, phi);
        } else {
            // They disagree. How far the flow at each sample position is from
            // the chosen vector says which side is really this pixel's content
            // (the other one is occluded there, or sits on another layer).
            const float errA = length(d + loadFlow(fIdx, posA));
            const float errB = length(d + loadFlow(fIdx, posB));
            const float pickB = smoothstep(-2.5, 2.5, errA - errB);
            // Small colour differences are still a legitimate in-between
            // frame; large ones are two different things: choose, don't average.
            const float t = lerp(phi, pickB, smoothstep(0.05, 0.15, colorDiff));
            outc = lerp(colA, colB, t);
            // Neither side consistent and the colours far apart: nothing is
            // known about this pixel -> keep the real one.
            const float hopeless = smoothstep(5.0, 12.0, min(errA, errB))
                                   * smoothstep(0.08, 0.20, colorDiff);
            outc = lerp(outc, rawB, hopeless);
        }
    }

    gOut[p] = float4(outc, 1.0);
}
