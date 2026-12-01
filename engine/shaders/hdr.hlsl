// SDR→HDR 反色调映射 pass（HDR-M1）：sRGB 解码 → 扩散白 203nits + 高光膝点展开（~600nits）
// → 709→2020 色域 → ST.2084 PQ 编码 → R10G10B10A2。
//
// 输入：BGRA8 sRGB（串流源，含我们烘焙的 HUD——一起当视频处理，HDR 项目书 §5）。
// 输出：R10G10B10A2，色彩空间 = DXGI_COLOR_SPACE_RGB_FULL_G2084_PQ2020（交换链侧设定）。
//
// 曲线约定（hdr_test.cpp 锁死 + 公开锚点校验）：
//   - PQ 用 ST.2084 标准多项式；锚点：100 nits → 0.5081（公开值，公式自检）。
//   - SDR 漫反射白（sRGB 1.0 线性 1.0）→ 203 nits（HDR 白基准）；0.8 以上的线性亮度沿膝点
//     线性展开到峰值 600 nits（膝点连续）。
//   - 全程亮度单调；黑保持黑。
// NOTE: ASCII-only（fxc 代码页安全）。

Texture2D<float4> gIn : register(t0);
RWTexture2D<float4> gOut : register(u0);

cbuffer Consts : register(b0)
{
    float4 gC; // x=peakNits（默认 600）, y=diffuseWhiteNits（203）, z=knee(0.8), w=enable
}

// ---- ST.2084 PQ（SMPTE RP 431-2 参考；nits ∈ [0,10000]）----
float pqEncode(float nits)
{
    // ST.2084 官方常数（锚点：PQ(100 nits)=0.50808、PQ(1000 nits)=0.75183，hdr_test 校验）
    const float m1 = 2610.0 / 16384.0;
    const float m2 = 2523.0 / 32.0;      // 78.84375
    const float c1 = 3424.0 / 4096.0;    // 0.8359375
    const float c2 = 2413.0 / 128.0;     // 18.8515625
    const float c3 = 2392.0 / 128.0;     // 18.6875
    const float L = max(nits, 0.0) / 10000.0;
    const float Lm = pow(L, m1);
    return pow((c1 + c2 * Lm) / (1.0 + c3 * Lm), m2);
}

// sRGB EOTF（精确分段）
float srgbToLinear(float c)
{
    return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

// BT.709 → BT.2020（线性 RGB 矩阵，ITU-R BT.2087 表）
float3 g709To2020(float3 c)
{
    return mul(c, float3x3(
        0.6274, 0.0691, 0.0164,
        0.3213, 0.9195, 0.0885,
        0.0513, 0.0114, 0.8951));
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
    const int2 p = int2(dtid.xy);
    const float4 src = gIn.Load(int3(p, 0));
    if (gC.w < 0.5) { gOut[p] = float4(src.rgb, 1.0); } // 不应发生（关档时引擎走 SDR 路径）；兜底
    else {
        float3 lin = float3(srgbToLinear(src.r), srgbToLinear(src.g), srgbToLinear(src.b));

        // 亮度（线性域）与高光膝点展开：nits = luma·dw 线性段 + 膝点以上线性外推到峰值
        // （膝点处连续：两段在 luma=knee 都等于 knee·dw；luma=1 恰为 peak）
        const float luma = dot(lin, float3(0.2126, 0.7152, 0.0722));
        const float dw = gC.y;                 // 扩散白 nits（SDR 1.0 的落点）
        const float peak = max(gC.x, dw);      // 峰值不低于扩散白
        const float knee = saturate(gC.z);
        float nits = luma * dw;
        if (luma > knee) {
            nits = dw * knee + (luma - knee) * (peak - dw * knee) / max(1e-4, 1.0 - knee);
        }
        // 按各通道占亮度的比例分摊 nits（色比例保持，不做精细色相映射——M2 再说）
        const float scale = luma > 1e-4 ? nits / luma : 0.0;
        float3 linHdr = lin * scale;

        linHdr = g709To2020(linHdr);
        gOut[p] = float4(pqEncode(linHdr.r), pqEncode(linHdr.g), pqEncode(linHdr.b), 1.0);
    }
}
