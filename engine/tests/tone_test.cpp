// 影调增强 pass 回归测试（真实 GPU + 构建链产出的真实字节码 <shaders/tone.h>）。
//
// 断言（shaders/tone.hlsl 头注释的约定逐条落地）：
//   1) enable=0：逐像素原样输出（关档零改动）；
//   2) 纯饱和度（对比/高光=0）：每个像素的 Rec709 亮度不变（±1 量化），且饱和像素的
//      色度散布被拉开（证明"饱和"量的是真东西）；
//   3) 纯对比 S 曲线：单调——中调像素亮度只向远离 0.5 的方向动（0.6→≥0.6、0.4→≤0.4）；
//   4) 纯高光拉伸：亮区（luma≥0.75）变亮，暗区（luma≤0.4）不动（±1）。
// 需要 GPU，不进 CI。退出码 0 = 全过。
#include <windows.h>
#include <d3d11.h>

#include <cmath>
#include <cstdio>
#include <cstdint>
#include <vector>

#include "present/tone.h"

namespace {

constexpr UINT kW = 96, kH = 64;

// 三种内容：饱和色块（饱和度测试）、中调灰阶（对比单调性）、亮暗灰块（高光测试）
void fill(std::vector<uint8_t>& d)
{
    d.assign(size_t(kW) * kH * 4, 255);
    for (UINT y = 0; y < kH; ++y) {
        for (UINT x = 0; x < kW; ++x) {
            uint8_t* p = &d[(size_t(y) * kW + x) * 4]; // B,G,R,A
            const UINT col = x / (kW / 4);
            if (col == 0) { p[0] = 60; p[1] = 60; p[2] = 150; } // 饱和红（暗红：饱和放大后不出色域，
                                                                //  出色域会被 RGB 裁剪、亮度守恒测不了）
            else if (col == 1) {
                const float g = 0.35f + 0.4f * float(y) / float(kH); // 0.35..0.75 中调
                p[0] = p[1] = p[2] = uint8_t(g * 255.f + 0.5f);
            } else if (col == 2) { p[0] = p[1] = p[2] = 245; }   // 高亮灰
            else { p[0] = p[1] = p[2] = 92; }                     // 暗灰
        }
    }
}

struct Device {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ~Device() { if (ctx) ctx->Release(); if (dev) dev->Release(); }
};

bool run(float contrast, float sat, float highlight, float enable, std::vector<uint8_t>& out)
{
    Device d;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                 D3D11_SDK_VERSION, &d.dev, nullptr, &d.ctx))) {
        std::printf("no hardware D3D11 device\n");
        return false;
    }
    std::vector<uint8_t> src;
    fill(src);
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kW; td.Height = kH; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{src.data(), kW * 4, 0};
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(d.dev->CreateTexture2D(&td, &init, &tex))) return false;
    ID3D11Texture2D* dst = nullptr;
    {
        xs::present::TonePass tone;
        if (!tone.init(d.dev)) { tex->Release(); return false; }
        dst = tone.applyRaw(d.ctx, tex, contrast, sat, highlight, enable);
        if (!dst) { tex->Release(); return false; }
        dst->AddRef(); // pass 内部持有，测试自持一份
    }
    td.Usage = D3D11_USAGE_STAGING; td.BindFlags = 0; td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* read = nullptr;
    d.dev->CreateTexture2D(&td, nullptr, &read);
    d.ctx->CopyResource(read, dst);
    out.assign(size_t(kW) * kH * 4, 0);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(d.ctx->Map(read, 0, D3D11_MAP_READ, 0, &m))) {
        for (UINT y = 0; y < kH; ++y)
            for (UINT x = 0; x < kW; ++x)
                for (int c = 0; c < 4; ++c)
                    out[(size_t(y) * kW + x) * 4 + c] =
                        static_cast<const uint8_t*>(m.pData)[y * m.RowPitch + x * 4 + c];
        d.ctx->Unmap(read, 0);
    }
    read->Release();
    dst->Release();
    tex->Release();
    return true;
}

double luma709(const uint8_t* p)
{
    return (0.2126 * p[2] + 0.7152 * p[1] + 0.0722 * p[0]) / 255.0;
}

} // namespace

int main()
{
    std::vector<uint8_t> in, off, sat, con, hi;
    fill(in);
    if (!run(0, 0, 0, 0, off) || !run(0, 0.5, 0, 1, sat) || !run(1, 0, 0, 1, con)
        || !run(0, 0, 1, 1, hi)) {
        std::printf("TONE-TEST FAIL (device)\n");
        return 1;
    }
    int fails = 0;

    // 1) 关档逐像素原样
    int offDiff = 0;
    for (size_t i = 0; i < in.size(); ++i)
        if (off[i] != in[i]) ++offDiff;
    std::printf("off: 逐像素差 %d\n", offDiff);
    if (offDiff != 0) { std::printf("FAIL: 关档必须逐像素原样\n"); ++fails; }

    // 2) 纯饱和：亮度守恒 ±1；饱和红色块的色度散布拉开
    int lumaDrift = 0;
    int satIncrease = 0;
    for (UINT y = 0; y < kH; ++y) {
        for (UINT x = 0; x < kW; ++x) {
            const uint8_t* a = &in[(size_t(y) * kW + x) * 4];
            const uint8_t* s = &sat[(size_t(y) * kW + x) * 4];
            if (std::abs(luma709(s) - luma709(a)) * 255.0 > 1.5) ++lumaDrift;
            if (x < kW / 4 && y == kH / 2) {
                const int chromaA = std::abs(a[2] - a[1]);
                const int chromaS = std::abs(s[2] - s[1]);
                if (chromaS <= chromaA) ++satIncrease; // 期望变 0（即未拉开）的计数
            }
        }
    }
    std::printf("sat: 亮度漂移像素 %d；红块色度未拉开的行样本 %d\n", lumaDrift, satIncrease);
    if (lumaDrift > 0) { std::printf("FAIL: 饱和度改变亮度（%d 像素）\n", lumaDrift); ++fails; }
    if (satIncrease > 0) { std::printf("FAIL: 饱和度没有拉开色度\n"); ++fails; }

    // 3) 纯对比：中调灰阶单调（>0.5 变亮、<0.5 变暗），0.5 附近不动
    int mono = 0, midTouched = 0;
    for (UINT y = 0; y < kH; ++y) {
        for (UINT x = kW / 4; x < kW / 2; ++x) {
            const uint8_t* a = &in[(size_t(y) * kW + x) * 4];
            const uint8_t* c = &con[(size_t(y) * kW + x) * 4];
            const double la = luma709(a), lc = luma709(c);
            const UINT yStep = UINT(0.375 * (kH - 1) + 0.5); // 输入恰为 0.5 的行（0.35+0.4·t=0.5）
            if (la > 0.53 && lc < la - 1.5 / 255.0) ++mono;
            if (la < 0.47 && lc > la + 1.5 / 255.0) ++mono;
            if (y == yStep && std::abs(lc - la) * 255.0 > 3.0) ++midTouched;
        }
    }
    std::printf("contrast: 单调违例 %d；中点漂移样本 %d\n", mono, midTouched);
    if (mono > 0) { std::printf("FAIL: S 曲线不单调（%d 像素）\n", mono); ++fails; }
    if (midTouched > 0) { std::printf("FAIL: 0.5 中点被移动\n"); ++fails; }

    // 4) 高光：亮灰（245≈0.96）变亮、暗灰（92≈0.36）不动
    int hiUp = 0, hiUpRows = 0, darkTouched = 0;
    for (UINT y = 0; y < kH; ++y) {
        const uint8_t* a = &in[(size_t(y) * kW + 2 * (kW / 4)) * 4];
        const uint8_t* h = &hi[(size_t(y) * kW + 2 * (kW / 4)) * 4];
        if (h[1] > a[1]) ++hiUp;
        const uint8_t* a2 = &in[(size_t(y) * kW + 3 * (kW / 4)) * 4];
        const uint8_t* h2 = &hi[(size_t(y) * kW + 3 * (kW / 4)) * 4];
        if (std::abs(int(h2[1]) - int(a2[1])) > 1) ++darkTouched;
    }
    hiUpRows = hiUp;
    std::printf("highlight: 亮灰变亮行 %d/%d；暗灰被改动行 %d/%d\n", hiUpRows, kH, darkTouched, kH);
    if (hiUpRows < int(kH / 2)) { std::printf("FAIL: 高光拉伸没把亮区顶起来\n"); ++fails; }
    if (darkTouched > 0) { std::printf("FAIL: 暗区不该被高光拉伸碰到\n"); ++fails; }

    std::printf(fails ? "TONE-TEST FAIL (%d)\n" : "TONE-TEST PASS\n", fails);
    return fails ? 1 : 0;
}
