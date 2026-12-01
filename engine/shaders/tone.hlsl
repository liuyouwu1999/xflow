// 影调增强 pass（E6 实验）：对比 S 曲线 + 饱和度 + 高光拉伸，视频级"光影好看"。
//
// 定位（诚实声明）：这不是渲染级光影——串流源是服务器渲染好的 SDR 视频，我们没有渲染管线
// 可插手（附录 I）。本 pass 做的是视频后处理层的观感调整：让画面"透"一点（对比 S 曲线）、
// "艳"一点（饱和度）、高光顶得更亮（高光拉伸）——madvr/detail-enhance 一类的标准做法。
// 默认关（toneLevel=0）；强度分档在宿主侧给出（toneLevel 1..3），调过头会塑料感/过饱和，
// 档位要和用户一起校。
//
// 约定（测试 tone_test.cpp 锁死）：
//   - gC.z == 0（关）→ 逐像素原样输出；
//   - 饱和度增减不改变每个像素的亮度（Rec709 luma，±1 量化）；
//   - 对比/高光沿亮度轴单调（同像素只增不减或只减不增）。
// NOTE: ASCII-only（fxc 代码页安全，同 rcas.hlsl）。

Texture2D<float4> gIn : register(t0);
RWTexture2D<float4> gOut : register(u0);

cbuffer Consts : register(b0)
{
    float4 gC; // x=contrast 0..1, y=saturation -0.5..0.5, z=enable(0=off), w=highlight 0..1
}

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
    const int2 p = int2(dtid.xy);
    const float4 src = gIn.Load(int3(p, 0));
    if (gC.z < 0.5) { gOut[p] = src; return; } // 关：逐像素原样

    float3 c = src.rgb;

    // 亮度（Rec709）与高光拉伸：顶部范围软膝展开，让高光"顶得起来"（SDR 显示器的余量内）
    const float luma = dot(c, float3(0.2126, 0.7152, 0.0722));
    if (gC.w > 0.001) {
        const float hi = saturate((luma - 0.6) / 0.4); // 0.6 以上算高光区
        c += (gC.w * hi * hi * 0.35) * saturate(c / max(luma, 1e-3)); // 按色比例提亮
    }

    // 对比 S 曲线（绕 0.5 中点，smoothstep 混合：中间调拉开、黑白两端不变）
    const float piv = 0.5;
    const float3 bent = smoothstep(0.0, 1.0, saturate(c));
    c = lerp(c, bent, gC.x);

    // 饱和度：只动色度，不动亮度（luma 守恒，色度渗漏不放大亮度差）
    const float l2 = dot(c, float3(0.2126, 0.7152, 0.0722));
    c = l2 + (c - l2) * (1.0 + gC.y);

    gOut[p] = float4(saturate(c), src.a);
}
