// Criteria measurement pass (M3.2): one compute dispatch per frame pair,
// producing the FrameStats sufficient statistics consumed by the CPU-side
// criteria state machine (process/criteria.h, appendix B).
//
// Dispatch grid = FLOW grid (ceil(W/4/8), ceil(H/4/8)); each thread = one
// grid-4 cell. Full-res luma/diff use 2x2 samples at the cell corner (1/16
// pixel sampling - judgment-grade statistics, not pixel-exact).
//
// Outputs (RWStructuredBuffer<uint>, 18 words):
//   0 cellCount           1 sumAbsV q8.8       2 zeroCount      3 sumVx q8.8 (int)
//   4 sumVy q8.8 (int)    5 Sxx q16.4          6 Syy q16.4      7 Sxy q16.4 (int)
//   8 costHighCount       9 occlusionCount     10 sumDiff q4.20 11 strongGroups
//  12 maxLuma q16.16      13 groupCount        14 sampledPixels 15 maxAbsV q16.4
//  16 sumLumaPrev q8.8   17 sumLumaCur q8.8   (per-thread means summed; scene-cut gain term)
//
// NOTE: ASCII-only (dxc/fxc fail on non-ASCII comments under some codepages).

Texture2D<float4> gPrev : register(t0);  // A slot (BGRA8, full res)
Texture2D<float4> gCur : register(t1);   // B slot
Texture2D<int2> gFlowBack : register(t2); // B->A back-pointing (S10.5)
Texture2D<int2> gFlowFwdB : register(t3); // A->B back-pointing (S10.5)
Texture2D<uint> gCost : register(t4);    // NVOFA fwd cost (R8_UINT, low=good)

RWStructuredBuffer<uint> gOut : register(u0);

cbuffer Params : register(b0)
{
    uint4 gGrid;  // x=gridW, y=gridH, z=fullW, w=fullH
    uint4 gConf;  // x=costHighThreshold (0..255), y=strongGroupDiff q4.20, z=reserved, w=reserved
}

groupshared uint gsLuma[64];
groupshared uint gsDiff[64];
groupshared uint gsSumA[64]; // per-thread mean luma of A, q8.8 (scene-cut gain term)
groupshared uint gsSumB[64]; // per-thread mean luma of B, q8.8

float luma(float4 c)
{
    return dot(c.rgb, float3(0.299, 0.587, 0.114));
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID, uint gtid : SV_GroupIndex,
          uint3 gid : SV_GroupID)
{
    const uint gx = dtid.x;
    const uint gy = dtid.y;
    const bool inGrid = gx < gGrid.x && gy < gGrid.y;

    float2 v = float2(0, 0);
    if (inGrid) {
        const int2 fv = gFlowBack.Load(int3(int2(gx, gy), 0)); // B->A back-pointing
        v = float2(fv) / 32.0;                                 // S10.5 -> pixels
        const float av = length(v);

        // 32 位原子累加防溢出（M3 审阅 P2-5）：幅值贡献钳 64px（全屏大位移的
        // 均值统计无意义；maxAbsV 单独不受钳）；S 统计量降量化 ×4——相干度
        // λ2/(λ1+λ2) 是尺度不变量，统一缩放不改变判定。
        const float ac = min(av, 64.0);
        const float2 cv = v * (av > 64.0 ? 64.0 / av : 1.0);
        InterlockedMax(gOut[15], uint(av * 16.0));
        if (av < 0.1) InterlockedAdd(gOut[2], 1);
        InterlockedAdd(gOut[1], uint(ac * 256.0));
        InterlockedAdd(gOut[3], int(cv.x * 256.0));
        InterlockedAdd(gOut[4], int(cv.y * 256.0));
        InterlockedAdd(gOut[5], uint(cv.x * cv.x * 4.0));
        InterlockedAdd(gOut[6], uint(cv.y * cv.y * 4.0));
        InterlockedAdd(gOut[7], int(cv.x * cv.y * 4.0));
        InterlockedAdd(gOut[0], 1);

        // Forward/backward consistency at the warped position:
        // back(p) + fwdBack(p + back(p)) ~ 0 when consistent (occluded otherwise)
        const float2 warp = clamp(float2(gx, gy) * 4.0 + v, float2(0, 0),
                                  float2(gGrid.z - 1, gGrid.w - 1));
        const int2 cell = int2(floor(warp / 4.0));
        const int2 fb = gFlowFwdB.Load(int3(cell, 0));
        const float2 fw = float2(fb) / 32.0;
        if (length(v + fw) > 1.0) InterlockedAdd(gOut[9], 1);

        const uint cost = gCost.Load(int3(int2(gx, gy), 0));
        if (cost > gConf.x) InterlockedAdd(gOut[8], 1);

        // 2x2 full-res samples at the cell corner (luma diff / max luma / luma means)
        float diffAcc = 0.0;
        float lumaMax = 0.0;
        float lumaSumA = 0.0;
        float lumaSumB = 0.0;
        [unroll]
        for (int sy = 0; sy < 2; ++sy) {
            [unroll]
            for (int sx = 0; sx < 2; ++sx) {
                const int2 fp = int2(gx, gy) * 4 + int2(sx * 2, sy * 2);
                if (fp.x < int(gGrid.z) && fp.y < int(gGrid.w)) {
                    const float4 a = gPrev.Load(int3(fp, 0));
                    const float4 b = gCur.Load(int3(fp, 0));
                    const float la = luma(a);
                    const float lb = luma(b);
                    diffAcc += abs(la - lb);
                    lumaSumA += la;
                    lumaSumB += lb;
                    lumaMax = max(lumaMax, lb);
                }
            }
        }
        gsDiff[gtid] = uint(diffAcc * 0.25 * 1048576.0); // per-thread mean, q4.20
        gsLuma[gtid] = uint(lumaMax * 65536.0);
        gsSumA[gtid] = uint(lumaSumA * 0.25 * 256.0 + 0.5); // per-thread mean, q8.8
        gsSumB[gtid] = uint(lumaSumB * 0.25 * 256.0 + 0.5);
    } else {
        gsDiff[gtid] = 0;
        gsLuma[gtid] = 0;
        gsSumA[gtid] = 0;
        gsSumB[gtid] = 0;
    }

    GroupMemoryBarrierWithGroupSync();

    // Group reduction (first thread): strong-group diff, group count, max luma, luma sums
    if (gtid == 0) {
        uint diffSum = 0;
        uint lumaMax = 0;
        uint sumA = 0;
        uint sumB = 0;
        [unroll]
        for (int i = 0; i < 64; ++i) {
            diffSum += gsDiff[i];
            lumaMax = max(lumaMax, gsLuma[i]);
            sumA += gsSumA[i];
            sumB += gsSumB[i];
        }
        const uint groupMean = diffSum / 64;
        InterlockedAdd(gOut[10], diffSum);
        InterlockedMax(gOut[12], lumaMax);
        // Per-thread mean <= 1.0 -> 256 per thread: 8K-sized grids stay far below 2^32
        InterlockedAdd(gOut[16], sumA);
        InterlockedAdd(gOut[17], sumB);
        if (groupMean > gConf.y) InterlockedAdd(gOut[11], 1);
        InterlockedAdd(gOut[13], 1);
        InterlockedAdd(gOut[14], 64);
    }
}
