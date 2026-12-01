// RCAS「只锐化亮度」回归测试（真实 GPU + 构建链产出的真实字节码 <shaders/rcas.h>）。
//
// 背景（2026-11-29 用户反馈"色彩不对，车两边红绿边"）：串流是 4:2:0，彩色物体的边缘本来就有色度渗漏；
// RCAS 原版对 R/G/B 三通道一起锐化，会在这种边缘上叠出彩色振铃（物体一侧更红、背景一侧发绿/青）。
// 现在默认只把锐化后的**亮度**差加回三个通道（色度原样保留），原版行为由配置 sharpenLumaOnly=false 选回。
//
// 断言：
//   1) 只锐化亮度：亮度台阶被锐化（边缘处过冲/欠冲存在），且每个像素的色度（R−G、B−G）与输入
//      逐像素相同（±1 级量化误差）。
//   2) 原版 RCAS（RGB）：同一个彩色台阶上色度会变（对照——证明本测试量的是真东西）。
//
// 需要 GPU，不进 CI。退出码 0 = 全过。
#include <windows.h>
#include <d3d11.h>

#include <cmath>
#include <cstdio>
#include <cstdint>
#include <vector>

#include "present/rcas.h"

namespace {

constexpr UINT kW = 128, kH = 64;

// 左半：红 (200,40,40)；右半：灰 (60,60,60)。亮度、色度都差很多。
void fill(std::vector<uint8_t>& d)
{
    d.assign(size_t(kW) * kH * 4, 255);
    for (UINT y = 0; y < kH; ++y) {
        for (UINT x = 0; x < kW; ++x) {
            uint8_t* p = &d[(size_t(y) * kW + x) * 4]; // B,G,R,A
            if (x < kW / 2) { p[0] = 40; p[1] = 40; p[2] = 200; }
            else { p[0] = 60; p[1] = 60; p[2] = 60; }
        }
    }
}

struct Device {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ~Device() { if (ctx) ctx->Release(); if (dev) dev->Release(); }
};

bool run(bool lumaOnly, std::vector<uint8_t>& out)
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
    ID3D11Texture2D* dst = nullptr;
    if (FAILED(d.dev->CreateTexture2D(&td, &init, &tex))) return false;
    td.BindFlags = D3D11_BIND_RENDER_TARGET; // 后备缓冲的样子
    if (FAILED(d.dev->CreateTexture2D(&td, nullptr, &dst))) { tex->Release(); return false; }
    {
        xs::present::RcasPass rcas;
        if (!rcas.init(d.dev, dst)) { tex->Release(); dst->Release(); return false; }
        rcas.setLumaOnly(lumaOnly);
        rcas.apply(d.ctx, tex, dst, 0.97f); // 用户当前的强度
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
                    out[(size_t(y) * kW + x) * 4 + c] = static_cast<const uint8_t*>(m.pData)[y * m.RowPitch + x * 4 + c];
        d.ctx->Unmap(read, 0);
    }
    read->Release(); dst->Release(); tex->Release();
    return true;
}

// 亮度 ×2（与着色器同权重：0.5R + G + 0.5B）
double luma2(const uint8_t* p) { return 0.5 * p[2] + p[1] + 0.5 * p[0]; }

} // namespace

int main()
{
    std::vector<uint8_t> in, luma, rgb;
    fill(in);
    if (!run(true, luma) || !run(false, rgb)) { std::printf("RCAS-TEST FAIL (device)\n"); return 1; }
    int chromaDriftLuma = 0, chromaDriftRgb = 0, overshoot = 0, changed = 0;
    const UINT e = kW / 2;
    for (UINT y = 1; y < kH - 1; ++y) {
        for (UINT x = 1; x < kW - 1; ++x) {
            const uint8_t* a = &in[(size_t(y) * kW + x) * 4];
            const uint8_t* l = &luma[(size_t(y) * kW + x) * 4];
            const uint8_t* r = &rgb[(size_t(y) * kW + x) * 4];
            chromaDriftLuma = std::max(chromaDriftLuma, std::abs((l[2] - l[1]) - (a[2] - a[1])));
            chromaDriftLuma = std::max(chromaDriftLuma, std::abs((l[0] - l[1]) - (a[0] - a[1])));
            chromaDriftRgb = std::max(chromaDriftRgb, std::abs((r[2] - r[1]) - (a[2] - a[1])));
            chromaDriftRgb = std::max(chromaDriftRgb, std::abs((r[0] - r[1]) - (a[0] - a[1])));
            if (std::abs(luma2(l) - luma2(a)) > 1.5) ++changed;
            // 过冲：红侧紧邻边缘的像素比红色原值更"亮"，灰侧紧邻边缘的比灰色原值更"暗"
            if (x == e - 1 && luma2(l) > luma2(a) + 1.0) ++overshoot;
            if (x == e && luma2(l) < luma2(a) - 1.0) ++overshoot;
        }
    }
    std::printf("luma-only: chroma drift max=%d (levels), pixels changed=%d, edge overshoot rows=%d\n",
                chromaDriftLuma, changed, overshoot);
    std::printf("rgb (original RCAS): chroma drift max=%d (levels)\n", chromaDriftRgb);
    int fails = 0;
    if (chromaDriftLuma > 1) { std::printf("FAIL: luma-only must keep chroma (drift %d)\n", chromaDriftLuma); ++fails; }
    if (changed == 0) { std::printf("FAIL: luma-only sharpening did nothing\n"); ++fails; }
    if (overshoot == 0) { std::printf("FAIL: no luma overshoot at the step (sharpening too weak to measure)\n"); ++fails; }
    if (chromaDriftRgb <= 1) { std::printf("FAIL: control — original RCAS was expected to change chroma at a colour step\n"); ++fails; }
    std::printf(fails ? "RCAS-TEST FAIL (%d)\n" : "RCAS-TEST PASS\n", fails);
    return fails ? 1 : 0;
}
