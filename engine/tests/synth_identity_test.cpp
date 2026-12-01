// 合成着色器回归测试（真实 GPU + 构建链产出的真实字节码 <shaders/synth.h>）。
//
// 断言：
//   1) 静止内容（两帧相同、光流为 0）：任何 φ 下合成输出必须逐像素等于输入。
//      「直通显示真实帧、插帧帧走合成」两条路若不一致，144Hz 下就是整幅画面 47Hz 的抖动。
//      2026-11-29 真机事故：synth.hlsl 取样 UV 多加了半个像素，每张合成帧都被半像素模糊，
//      静止文字锐度逐帧 4050↔4800 来回跳（用户反馈"闪烁"）。本测试当时会直接报
//      32767/32768 像素不等。
//   2) 匀速平移（光流 = +8px/帧）：φ=0.5 的输出必须等于输入右移 4px（整数位移应落在像素
//      中心上，逐像素相等）。验证扭曲方向与像素对齐；外推 φ=1.25 同理。
//   3) 界面保护：平移画面上叠一块不动的界面，uiProtection=0.75 时这块必须原样输出。
//
// 需要 GPU，不进 CI：python tools/build_local.py --zig ... --synth-test（编译并运行）。
// 退出码 0 = 全过。
#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>

#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <vector>

#include "present/compose_d3d11.h"

namespace {

constexpr UINT kW = 256, kH = 128;

uint8_t pat(int x, int y, int c)
{
    uint32_t v = uint32_t(x) * 73856093u ^ uint32_t(y) * 19349663u ^ uint32_t(c) * 83492791u;
    v ^= v >> 13;
    v *= 0x5bd1e995u;
    v ^= v >> 15;
    const bool line = (x % 5 == 0) || (y % 7 == 0);
    return line ? uint8_t(200 + (v & 55)) : uint8_t(v & 0x7F);
}

// 槽纹理内存布局（B8G8R8A8）：B,G,R,A；c = 0..2 对应 R,G,B
std::vector<uint8_t> makePattern()
{
    std::vector<uint8_t> d(size_t(kW) * kH * 4);
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = 0; x < kW; ++x) {
            uint8_t* p = &d[(size_t(y) * kW + x) * 4];
            p[0] = pat(int(x), int(y), 2);
            p[1] = pat(int(x), int(y), 1);
            p[2] = pat(int(x), int(y), 0);
            p[3] = 255;
        }
    // 平移用例里 B = P 右移 8px：保证 P[x] 与 P[x-8] 至少有一个通道相差 >= 40 级。
    // 着色器靠"颜色对不对得上"选运动矢量；同位置前后两帧颜色太接近时，"没动"和"动了"在光度上
    // 分不开（真实画面里这种地方怎么选都看不出来，但这里要求逐像素精确，所以把图样做足对比度）。
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = 8; x < kW; ++x) {
            uint8_t* a = &d[(size_t(y) * kW + x) * 4];
            const uint8_t* b = &d[(size_t(y) * kW + x - 8) * 4];
            int best = 0;
            for (int c = 0; c < 3; ++c) best = std::max(best, std::abs(int(a[c]) - int(b[c])));
            if (best >= 40) continue;
            bool fixed = false;
            for (int c = 0; c < 3 && !fixed; ++c) {
                const int target = (int(b[c]) >= 128) ? int(b[c]) - 70 : int(b[c]) + 70;
                if (target < 0 || target > 255) continue;
                a[c] = uint8_t(target);
                fixed = true;
            }
        }
    return d;
}

ID3D11Texture2D* makeTex(ID3D11Device* dev, DXGI_FORMAT fmt, UINT w, UINT h, const void* init,
                         size_t initBytes)
{
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sd{};
    sd.pSysMem = init;
    sd.SysMemPitch = UINT(initBytes / h);
    ID3D11Texture2D* t = nullptr;
    if (FAILED(dev->CreateTexture2D(&d, init ? &sd : nullptr, &t))) {
        std::printf("CreateTexture2D failed\n");
        ExitProcess(2);
    }
    return t;
}

std::vector<uint8_t> readBack(ID3D11Device* dev, ID3D11Texture2D* src, UINT w, UINT h)
{
    ID3D11DeviceContext* ctx = nullptr;
    dev->GetImmediateContext(&ctx);
    D3D11_TEXTURE2D_DESC d{};
    src->GetDesc(&d);
    D3D11_TEXTURE2D_DESC s{};
    s.Width = w;
    s.Height = h;
    s.MipLevels = 1;
    s.ArraySize = 1;
    s.Format = d.Format;
    s.SampleDesc.Count = 1;
    s.Usage = D3D11_USAGE_STAGING;
    s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(dev->CreateTexture2D(&s, nullptr, &st))) {
        std::printf("staging create failed\n");
        ExitProcess(2);
    }
    ctx->CopyResource(st, src);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        std::printf("Map failed\n");
        ExitProcess(2);
    }
    std::vector<uint8_t> out(size_t(w) * h * 4);
    for (UINT y = 0; y < h; ++y)
        std::copy_n(static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch, size_t(w) * 4,
                    out.begin() + size_t(y) * w * 4);
    ctx->Unmap(st, 0);
    st->Release();
    ctx->Release();
    return out;
}

struct Diff {
    int maxAbs = 0;
    long long unequal = 0; // 任一通道不等的像素数
    long long pixels = 0;   // 参与比较的像素数（边缘 margin 列不计：扭曲取样在画面边缘被钳位）
};

// 合成输出 R8G8B8A8 对比期望的「B8G8R8A8 源图整体右移 shiftX 像素」（边缘钳位）
Diff compare(const std::vector<uint8_t>& out, const std::vector<uint8_t>& in, int shiftX, int margin)
{
    Diff d;
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = UINT(margin); x + margin < kW; ++x) {
            ++d.pixels;
            const int sx = std::clamp(int(x) - shiftX, 0, int(kW) - 1);
            const uint8_t* o = &out[(size_t(y) * kW + x) * 4];
            const uint8_t* s = &in[(size_t(y) * kW + UINT(sx)) * 4];
            int m = 0;
            m = std::max(m, std::abs(int(o[0]) - int(s[2])));
            m = std::max(m, std::abs(int(o[1]) - int(s[1])));
            m = std::max(m, std::abs(int(o[2]) - int(s[0])));
            d.maxAbs = std::max(d.maxAbs, m);
            if (m != 0) ++d.unequal;
        }
    return d;
}

} // namespace

int main()
{
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL fl{};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                   D3D11_SDK_VERSION, &dev, &fl, &ctx);
    if (FAILED(hr)) {
        std::printf("D3D11CreateDevice failed hr=0x%08lX\n", (unsigned long)hr);
        return 2;
    }
    const std::vector<uint8_t> patBytes = makePattern();
    ID3D11Texture2D* slots[8] = {};
    for (int i = 0; i < 8; ++i) slots[i] = makeTex(dev, DXGI_FORMAT_B8G8R8A8_UNORM, kW, kH,
                                                    patBytes.data(), patBytes.size());
    std::vector<int16_t> zeroFlow(size_t(kW / 4) * (kH / 4) * 2, 0);
    ID3D11Texture2D* flows[4] = {};
    for (int i = 0; i < 4; ++i)
        flows[i] = makeTex(dev, DXGI_FORMAT_R16G16_SINT, kW / 4, kH / 4, zeroFlow.data(),
                           zeroFlow.size() * 2);

    xs::compose::ComposeEngineD3D11 comp;
    HANDLE outNt = nullptr, fenceNt = nullptr;
    if (!comp.init(dev, kW, kH, &outNt, &fenceNt)) {
        std::printf("compose init failed\n");
        return 2;
    }
    comp.bindSlotTextures(slots, 8);
    comp.bindFlowTextures(flows, 4);

    int failures = 0;
    auto run = [&](const char* name, float phi, float uiProt, int shiftX, int margin = 0) {
        const uint64_t v = comp.submitFrame(0, 1, 0, phi, uiProt);
        if (!v) {
            std::printf("%-28s submit declined\n", name);
            ++failures;
            return;
        }
        comp.waitIdle(5000);
        const std::vector<uint8_t> out = readBack(dev, comp.outTex(), kW, kH);
        const Diff d = compare(out, patBytes, shiftX, margin);
        const bool ok = d.unequal == 0;
        std::printf("%-28s phi=%.3f ui=%.2f expectShift=%+d  maxAbs=%3d unequal=%7lld / %lld  %s\n",
                    name, phi, uiProt, shiftX, d.maxAbs, d.unequal, d.pixels, ok ? "OK" : "FAIL");
        if (!ok) ++failures;
    };
    run("static_phi_0.333", 0.333f, 0.75f, 0);
    run("static_phi_0.5", 0.5f, 0.75f, 0);
    run("static_phi_1.0", 1.0f, 0.75f, 0);
    run("extrap_phi_1.333", 1.333f, 0.75f, 0);
    run("extrap_phi_1.999", 1.999f, 0.75f, 0);
    run("static_uiprot_0", 0.5f, 0.0f, 0);
    run("static_uiprot_1", 0.5f, 1.0f, 0);

    // 匀速平移：内容每帧右移 8px。A = 原图，B = 原图右移 8px（左缘钳位）。
    // fF = +8px（A->B），fB = -8px（B->A 回指）。fF = -gFlow[1]，fB = gFlow[0]。
    // 期望：φ 处的内容在 A 里位于 x-8φ → out[x] = P[x - 8φ]（右移 8φ）；
    //       外推 φ>1 从 B 往前走：out[x] = B[x - 8(φ-1)] = P[x - 8φ]。
    {
        std::vector<uint8_t> shifted(patBytes.size());
        for (UINT y = 0; y < kH; ++y)
            for (UINT x = 0; x < kW; ++x) {
                const UINT sx = x >= 8 ? x - 8 : 0;
                std::copy_n(patBytes.begin() + (size_t(y) * kW + sx) * 4, 4,
                            shifted.begin() + (size_t(y) * kW + x) * 4);
            }
        slots[1]->Release();
        slots[1] = makeTex(dev, DXGI_FORMAT_B8G8R8A8_UNORM, kW, kH, shifted.data(), shifted.size());
        comp.bindSlotTextures(slots, 8);
        std::vector<int16_t> f(zeroFlow.size());
        for (size_t i = 0; i < f.size(); i += 2) {
            f[i] = int16_t(-8 * 32);
            f[i + 1] = 0;
        }
        flows[0]->Release(); // gFlow[0] = fB = -8px（B->A 回指）
        flows[0] = makeTex(dev, DXGI_FORMAT_R16G16_SINT, kW / 4, kH / 4, f.data(), f.size() * 2);
        flows[1]->Release(); // gFlow[1] = -8px -> fF = +8px（A->B）
        flows[1] = makeTex(dev, DXGI_FORMAT_R16G16_SINT, kW / 4, kH / 4, f.data(), f.size() * 2);
        comp.bindFlowTextures(flows, 4);
        run("pan_+8px_phi_0.5", 0.5f, 0.0f, 4, 4);
        run("pan_+8px_phi_0.25", 0.25f, 0.0f, 2, 6);
        run("pan_+8px_extrap_1.25", 1.25f, 0.0f, 10, 2);

        // 界面保护：平移画面上叠一块不动的界面（A/B 里逐像素相同的 32x24 矩形），
        // 光流块是"动"的（8px）。uiProtection=0.75 时这块必须原样输出（= 原图像素）。
        {
            const UINT rx0 = 96, ry0 = 48, rw = 32, rh = 24;
            std::vector<uint8_t> shifted(patBytes.size());
            for (UINT y = 0; y < kH; ++y)
                for (UINT x = 0; x < kW; ++x) {
                    const bool ui = x >= rx0 && x < rx0 + rw && y >= ry0 && y < ry0 + rh;
                    const UINT sx = (x >= 8 && !ui) ? x - 8 : (ui ? x : 0);
                    std::copy_n(patBytes.begin() + (size_t(y) * kW + sx) * 4, 4,
                                shifted.begin() + (size_t(y) * kW + x) * 4);
                }
            slots[1]->Release();
            slots[1] = makeTex(dev, DXGI_FORMAT_B8G8R8A8_UNORM, kW, kH, shifted.data(),
                               shifted.size());
            comp.bindSlotTextures(slots, 8);
            for (float ui : {0.75f, 0.0f}) {
                comp.submitFrame(0, 1, 0, 0.5f, ui);
                comp.waitIdle(5000);
                const std::vector<uint8_t> out = readBack(dev, comp.outTex(), kW, kH);
                long long bad = 0;
                for (UINT y = ry0; y < ry0 + rh; ++y)
                    for (UINT x = rx0; x < rx0 + rw; ++x) {
                        const uint8_t* o = &out[(size_t(y) * kW + x) * 4];
                        const uint8_t* s = &patBytes[(size_t(y) * kW + x) * 4];
                        if (o[0] != s[2] || o[1] != s[1] || o[2] != s[0]) ++bad;
                    }
                char nm[64];
                std::snprintf(nm, sizeof nm, "ui_over_pan(%.2f)", ui);
                std::printf("%-28s phi=0.500          rect pixels changed=%4lld / %d  %s\n", nm, bad,
                            rw * rh, (ui > 0.5f ? bad == 0 : true) ? "OK" : "FAIL");
                if (ui > 0.5f && bad) ++failures;
            }
        }

        // 文字笔画叠在平移背景上——按真实的光流粒度：笔画（2px 宽的竖线，x=64..65）所在的
        // 光流块是 0（笔画主导），其余块是 8px。期望输出 = 原图右移 4px，笔画本身原样。
        // 这同时检验两件事：含笔画的块里的背景像素要从邻块借到运动（否则是一块按 4x4 对齐的
        // 旧画面）；取样点落进笔画的那一侧要被丢弃（否则笔画被拖进周围的背景）。
        {
            const UINT sx0 = 64, sx1 = 66;
            // 笔画用纯品红：图样里非线条像素的 R 不超过 127、线条像素的 G 不低于 200，
            // 所以任何一个图样像素和笔画的颜色差都 >= 128 级（着色器靠颜色差判断两侧是否一致）。
            const uint8_t uiBgra[4] = {255, 0, 255, 255};
            std::vector<uint8_t> aImg(patBytes), bImg(patBytes.size()), expect(patBytes.size());
            for (UINT y = 0; y < kH; ++y)
                for (UINT x = 0; x < kW; ++x) {
                    uint8_t* a = &aImg[(size_t(y) * kW + x) * 4];
                    uint8_t* b = &bImg[(size_t(y) * kW + x) * 4];
                    uint8_t* e = &expect[(size_t(y) * kW + x) * 4];
                    const bool stroke = x >= sx0 && x < sx1;
                    std::copy_n(stroke ? uiBgra : &patBytes[(size_t(y) * kW + x) * 4], 4, a);
                    std::copy_n(stroke ? uiBgra : &patBytes[(size_t(y) * kW + (x >= 8 ? x - 8 : 0)) * 4], 4, b);
                    std::copy_n(stroke ? uiBgra : &patBytes[(size_t(y) * kW + (x >= 4 ? x - 4 : 0)) * 4], 4, e);
                }
            slots[0]->Release();
            slots[0] = makeTex(dev, DXGI_FORMAT_B8G8R8A8_UNORM, kW, kH, aImg.data(), aImg.size());
            slots[1]->Release();
            slots[1] = makeTex(dev, DXGI_FORMAT_B8G8R8A8_UNORM, kW, kH, bImg.data(), bImg.size());
            comp.bindSlotTextures(slots, 8);
            std::vector<int16_t> f(zeroFlow.size());
            const UINT cw = kW / 4;
            for (UINT cy = 0; cy < kH / 4; ++cy)
                for (UINT cx = 0; cx < cw; ++cx) {
                    const bool stillBlock = cx == sx0 / 4; // x=64..67 这一列块：笔画主导
                    f[(size_t(cy) * cw + cx) * 2] = stillBlock ? int16_t(0) : int16_t(-8 * 32);
                    f[(size_t(cy) * cw + cx) * 2 + 1] = 0;
                }
            flows[0]->Release();
            flows[0] = makeTex(dev, DXGI_FORMAT_R16G16_SINT, cw, kH / 4, f.data(), f.size() * 2);
            flows[1]->Release();
            flows[1] = makeTex(dev, DXGI_FORMAT_R16G16_SINT, cw, kH / 4, f.data(), f.size() * 2);
            comp.bindFlowTextures(flows, 4);
            for (float phi : {0.5f, 0.333f}) {
                comp.submitFrame(0, 1, 0, phi, 0.75f);
                comp.waitIdle(5000);
                // 期望随 φ 变：φ=1/3 时右移 8/3 ≈ 2.67px，不是整数位移，双线性取样无法逐像素相等——
                // 只测 φ=0.5（整数位移 4px）。
                if (phi != 0.5f) continue;
                const std::vector<uint8_t> out = readBack(dev, comp.outTex(), kW, kH);
                long long bad = 0, pixels = 0, badStroke = 0, badStale = 0;
                for (UINT y = 0; y < kH; ++y)
                    for (UINT x = 4; x + 4 < kW; ++x) {
                        const uint8_t* o = &out[(size_t(y) * kW + x) * 4];
                        const uint8_t* e = &expect[(size_t(y) * kW + x) * 4];
                        ++pixels;
                        // 同位置 A/B 三个通道都差不到 6 级的像素，着色器会按"静态像素"保持 B——
                        // 这类像素换不换肉眼看不出差别，不计入（uiProtection=0.75 时阈值 ≈ 6 级）。
                        const uint8_t* pa = &aImg[(size_t(y) * kW + x) * 4];
                        const uint8_t* pb = &bImg[(size_t(y) * kW + x) * 4];
                        int md = 0;
                        for (int c = 0; c < 3; ++c)
                            md = std::max(md, std::abs(int(pa[c]) - int(pb[c])));
                        if (md <= 6) {
                            --pixels;
                            continue;
                        }
                        if (o[0] == e[2] && o[1] == e[1] && o[2] == e[0]) continue;
                        ++bad;
                        if (x >= sx0 && x < sx1) ++badStroke;
                        else if (x >= sx1 && x < sx1 + 2) ++badStale;
                        else if (bad - badStroke - badStale <= 8) {
                            std::printf("   mismatch x=%u y=%u out=(%u,%u,%u) exp=(%u,%u,%u) A=(%u,%u,%u) B=(%u,%u,%u)\n",
                                        x, y, o[0], o[1], o[2], e[2], e[1], e[0], pa[2], pa[1], pa[0],
                                        pb[2], pb[1], pb[0]);
                        }
                    }
                std::printf("%-28s phi=0.500          unequal=%5lld / %lld (stroke %lld, block right of stroke %lld)  %s\n",
                            "stroke_over_pan", bad, pixels, badStroke, badStale, bad == 0 ? "OK" : "FAIL");
                if (bad) ++failures;
            }
        }
    }

    for (int i = 0; i < 8; ++i) slots[i]->Release();
    for (int i = 0; i < 4; ++i) flows[i]->Release();
    if (outNt) CloseHandle(outNt);
    if (fenceNt) CloseHandle(fenceNt);
    ctx->Release();
    dev->Release();
    std::printf("%s (%d failure(s))\n", failures ? "SYNTH-TEST FAIL" : "SYNTH-TEST PASS", failures);
    return failures ? 1 : 0;
}
