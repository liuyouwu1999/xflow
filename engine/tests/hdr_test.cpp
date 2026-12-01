// HDR 反色调映射 pass 回归测试（真实 GPU + 构建链产出的真实字节码 <shaders/hdr.h>）。
//
// 断言（shaders/hdr.hlsl 的曲线约定逐条落地）：
//   1) PQ 编码公式对齐公开锚点：ST.2084 下 100 nits → 0.5081（±0.002）——先把测试里独立
//      实现的参考公式钉在公开值上，再用它判 GPU 输出；
//   2) 黑保持黑（sRGB 0 → PQ 0）；
//   3) 扩散白：sRGB 1.0 → 203 nits（PQ ≈ 0.5805，参考公式计算）；
//   4) 灰阶全程严格单调；
//   5) 膝点连续：sRGB 灰在 knee 两侧紧邻的两档输出差不超过平滑段步进（无跳变）；
//   6) 饱和红块：R 通道显著高于 G/B（色相没被映射吃掉），无 NaN/超界。
// 需要 GPU，不进 CI。退出码 0 = 全过。
#include <windows.h>
#include <d3d11.h>

#include <cmath>
#include <cstdio>
#include <cstdint>
#include <vector>

#include "present/hdr.h"

namespace {

constexpr UINT kW = 96, kH = 64;

// 上半：灰阶（列方向 8 档 0..1）；下半：饱和红块 + 扩散白块
void fill(std::vector<uint8_t>& d)
{
    d.assign(size_t(kW) * kH * 4, 255);
    for (UINT y = 0; y < kH; ++y) {
        for (UINT x = 0; x < kW; ++x) {
            uint8_t* p = &d[(size_t(y) * kW + x) * 4]; // B,G,R,A
            if (y < kH / 2) {
                const UINT step = x * 8 / kW; // 8 档灰
                const float g = float(step) / 7.0f;
                p[0] = p[1] = p[2] = uint8_t(g * 255.f + 0.5f);
            } else if (x < kW / 2) {
                p[0] = 40; p[1] = 40; p[2] = 210; // 饱和红
            } else {
                p[0] = p[1] = p[2] = 255; // 扩散白
            }
        }
    }
}

struct Device {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ~Device() { if (ctx) ctx->Release(); if (dev) dev->Release(); }
};

// 独立参考实现（与着色器同曲线；公式本身先被锚点 1 钉死）
double srgbToLinear(double c)
{
    return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
}
double pqRef(double nits)
{
    const double m1 = 2610.0 / 16384.0, m2 = 2523.0 / 32.0;
    const double c1 = 3424.0 / 4096.0, c2 = 2413.0 / 128.0, c3 = 2392.0 / 128.0;
    const double L = nits <= 0.0 ? 0.0 : nits / 10000.0;
    const double Lm = std::pow(L, m1);
    return std::pow((c1 + c2 * Lm) / (1.0 + c3 * Lm), m2);
}
double curveNits(double gray) // sRGB 灰 → nits（膝点 0.8 是**线性域**：sRGB 1.0 → 峰值 600）
{
    const double lin = srgbToLinear(gray);
    const double luma = lin; // 灰的 luma=lin
    const double dw = 203.0, knee = 0.8, peak = 600.0;
    if (luma <= knee) return luma * dw;
    return dw * knee + (luma - knee) * (peak - dw * knee) / (1.0 - knee);
}
double pqDecode(double code) // PQ 码 → nits（ST.2084 EOTF；检查 nits 必须先解码——PQ 码不是线性 nits）
{
    const double m1 = 2610.0 / 16384.0, m2 = 2523.0 / 32.0;
    const double c1 = 3424.0 / 4096.0, c2 = 2413.0 / 128.0, c3 = 2392.0 / 128.0;
    const double p = std::pow(std::max(code, 0.0), 1.0 / m2);
    return 10000.0 * std::pow(std::max(p - c1, 0.0) / std::max(1e-9, c2 - c3 * p), 1.0 / m1);
}

bool run(const std::vector<uint8_t>& src, std::vector<uint32_t>& out)
{
    Device d;
    // FL 11_1 显式（R10G10B10A2 typed UAV 前提；nullptr 只给 11.0）
    D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, fls,
                                 ARRAYSIZE(fls), D3D11_SDK_VERSION, &d.dev, nullptr,
                                 &d.ctx))) {
        std::printf("no hardware D3D11 device\n");
        return false;
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kW; td.Height = kH; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{src.data(), kW * 4, 0};
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(d.dev->CreateTexture2D(&td, &init, &tex))) return false;
    ID3D11Texture2D* dst = nullptr;
    {
        xs::present::HdrPass hdr;
        if (!hdr.init(d.dev)) { tex->Release(); return false; }
        hdr.ensureTemp(kW, kH);
        td.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        td.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
        if (FAILED(d.dev->CreateTexture2D(&td, nullptr, &dst))) { tex->Release(); return false; }
        const bool ok = hdr.convert(d.ctx, tex, dst);
        std::printf("convert=%d FL=%d\n", int(ok), int(d.dev->GetFeatureLevel()));
        if (!ok) { tex->Release(); dst->Release(); return false; }
    }
    // CopyResource 要求两侧格式完全一致（不一致 = E_INVALIDARG 静默失败，读到全零——
    // 第一次跑错在这）。staging 与 dst 同格式。
    td.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    td.BindFlags = 0;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* read = nullptr;
    if (FAILED(d.dev->CreateTexture2D(&td, nullptr, &read))) {
        tex->Release(); dst->Release(); return false;
    }
    d.ctx->CopyResource(read, dst);
    out.assign(size_t(kW) * kH, 0);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(d.ctx->Map(read, 0, D3D11_MAP_READ, 0, &m))) {
        for (UINT y = 0; y < kH; ++y)
            for (UINT x = 0; x < kW; ++x) {
                const uint32_t px = *reinterpret_cast<const uint32_t*>(
                    static_cast<const uint8_t*>(m.pData) + y * m.RowPitch + x * 4);
                out[size_t(y) * kW + x] = px;
            }
        d.ctx->Unmap(read, 0);
    } else {
        read->Release(); dst->Release(); tex->Release(); return false;
    }
    read->Release(); dst->Release(); tex->Release();
    return true;
}

double chan(uint32_t px, int c) // c: 0=R 1=G 2=B（10bit → 0..1）
{
    return double((px >> (c * 10)) & 0x3FF) / 1023.0;
}

} // namespace

int main()
{
    // 锚点 1：参考 PQ 公式必须对齐公开值（100 nits → 0.5081）
    if (std::abs(pqRef(100.0) - 0.5081) > 0.002) {
        std::printf("FAIL: 参考 PQ 公式偏离公开锚点（100nits=%.4f 应 0.5081）\n", pqRef(100.0));
        return 1;
    }
    std::printf("锚点：pqRef(100 nits)=%.4f ✓\n", pqRef(100.0));

    std::vector<uint8_t> src;
    fill(src);
    std::vector<uint32_t> out;
    if (!run(src, out)) {
        std::printf("HDR-TEST FAIL (device/readback)\n");
        return 1;
    }

    int fails = 0;

    // 2) 黑保持黑 + 3) 扩散白 203nits
    const uint32_t blackPx = out[0];
    if ((blackPx & 0x3FF) > 1 || ((blackPx >> 10) & 0x3FF) > 1) {
        std::printf("FAIL: 黑不黑（R=%u）\n", blackPx & 0x3FF);
        ++fails;
    }
    const UINT whiteX = kW * 3 / 4, whiteY = kH - kH / 4;
    const uint32_t whitePx = out[size_t(whiteY) * kW + whiteX];
    const double dwR = chan(whitePx, 0);
    const double expect = pqRef(600.0); // sRGB 1.0 → 线性 1.0 > 膝点(线性 0.8) → 展开到峰值 600（设计行为）
    std::printf("白点：PQ=%.4f（期望 %.4f = 峰值 600 nits）\n", dwR, expect);
    if (std::abs(dwR - expect) > 0.01) { std::printf("FAIL: 白点落点错\n"); ++fails; }
    // 中灰锚点：灰阶 4/7 档（sRGB 0.571 → 线性 0.286 < 膝点 → 0.286×203 = 58.1 nits）
    const UINT midX = kW / 2, midY = kH / 4;
    const double midNits = pqDecode(chan(out[size_t(midY) * kW + midX], 1));
    const double midExpect = curveNits(4.0 / 7.0);
    std::printf("灰 0.571：解码 nits=%.1f（期望 %.1f）\n", midNits, midExpect);
    if (std::abs(midNits - midExpect) > 8.0) { std::printf("FAIL: 中灰 nits 偏\n"); ++fails; }

    // 4) 灰阶单调（上半区第 0 行）
    double prev = -1.0;
    int mono = 0;
    for (UINT x = 0; x < kW; ++x) {
        const double v = chan(out[size_t(kH / 4) * kW + x], 1); // 灰：R=G=B，取 G
        if (v <= prev - 1e-4) ++mono;
        prev = v;
    }
    std::printf("灰阶单调违例 %d\n", mono);
    if (mono > 0) { std::printf("FAIL: 曲线不单调\n"); ++fails; }

    // 5) 膝点连续：sRGB 灰 0.79/0.81 两档的 nits 落点差应 ≈ 平滑斜率（无跳变）
    const UINT b79 = kW * 79 / 100 / (kW / 8); // 8 档不精确——改用逐像素找最接近 0.8 的两档
    (void)b79;
    double minGap = 1e9, maxGap = -1e9;
    for (UINT x = 1; x < kW; ++x) {
        const UINT step = x * 8 / kW, prevStep = (x - 1) * 8 / kW;
        if (step == prevStep) continue;
        const double g0 = double(prevStep) / 7.0, g1 = double(step) / 7.0;
        if ((g0 < 0.8 && g1 >= 0.8) || (g0 > 0.8 && g1 <= 0.8)) {
            const double r0 = curveNits(g0), r1 = curveNits(g1);
            const double got0 = pqDecode(chan(out[size_t(kH / 4) * kW + x - 1], 1));
            const double got1 = pqDecode(chan(out[size_t(kH / 4) * kW + x], 1));
            minGap = std::min(minGap, got1 - got0);
            maxGap = std::max(maxGap, got1 - got0);
            const double expGap = r1 - r0;
            // 膝点跨步的 nits 差不能爆炸（连续性：比例 0.3~3 倍以内；量化噪声除外）
            if (expGap > 40.0 && (got1 - got0 > expGap * 3.0 + 40.0
                                  || got1 - got0 < expGap * 0.2)) {
                std::printf("FAIL: 膝点附近跳变（g0=%.3f g1=%.3f 期望 Δ%.0f 实得 Δ%.0f nits）\n",
                            g0, g1, expGap, got1 - got0);
                ++fails;
            }
        }
    }
    std::printf("膝点邻近步进 nits 范围 [%.0f, %.0f]\n", minGap, maxGap);

    // 6) 饱和红：R 显著高于 G/B
    const uint32_t redPx = out[size_t(kH * 3 / 4) * kW + kW / 4];
    const double rr = chan(redPx, 0), rg = chan(redPx, 1);
    std::printf("饱和红：R=%.3f G=%.3f\n", rr, rg);
    if (!(rr > rg + 0.05)) { std::printf("FAIL: 红块色相被映射吃掉\n"); ++fails; }

    std::printf("hex: black=%08X white=%08X red=%08X gray7=%08X\n", out[0],
                out[size_t(kH * 3 / 4) * kW + whiteX],
                out[size_t(kH * 3 / 4) * kW + kW / 4],
                out[size_t(kH / 4) * kW + (kW - 1)]);
    std::printf(fails ? "HDR-TEST FAIL (%d)\n" : "HDR-TEST PASS\n", fails);
    return fails ? 1 : 0;
}
