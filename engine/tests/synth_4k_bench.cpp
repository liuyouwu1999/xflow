// 4K 合成预算实测（真实 GPU + 构建链产出的 synth 字节码）：1080p / 1440p / 4K 三个尺寸
// 各跑 120 次合成 dispatch，取 GPU 耗时分位数。合成着色器在 1920×1032 是 2~4ms/拍
// （难像素邻块搜索为主开销），4K 像素数 ×4——本基准回答"到底超多少"。
// 需要 GPU，不进 CI。总是退出 0（数字是给人看的，不在这里做失败判定）。
#include <windows.h>
#include <d3d11.h>

#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <vector>

#include "present/compose_d3d11.h"

namespace {

struct Device {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    ~Device() { if (ctx) ctx->Release(); if (dev) dev->Release(); }
};

ID3D11Texture2D* makeTex(ID3D11Device* dev, DXGI_FORMAT fmt, UINT w, UINT h,
                         const void* data, size_t bytes)
{
    (void)bytes;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{data, w * 4, 0};
    ID3D11Texture2D* t = nullptr;
    if (FAILED(dev->CreateTexture2D(&d, data ? &init : nullptr, &t))) return nullptr;
    return t;
}

} // namespace

int main()
{
    Device d;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                 D3D11_SDK_VERSION, &d.dev, nullptr, &d.ctx))) {
        std::printf("D3D11CreateDevice failed\n");
        return 2;
    }
    struct Size {
        const char* name;
        UINT w, h;
    };
    const Size sizes[] = {
        {"1080p(1920x1032)", 1920, 1032},
        {"1440p(2560x1440)", 2560, 1440},
        {"4K(3840x2160)", 3840, 2160},
    };

    std::printf("%-20s %8s %8s %8s %8s\n", "尺寸", "p50ms", "p95ms", "maxms", "4K预算判定");
    for (const Size& sz : sizes) {
        // 随机噪声内容（最坏情况：邻块搜索全屏难像素）
        std::vector<uint8_t> pat(size_t(sz.w) * sz.h * 4);
        for (size_t i = 0; i < pat.size(); i += 4) {
            const uint32_t r = uint32_t(i * 2654435761u);
            pat[i] = uint8_t(r >> 16);
            pat[i + 1] = uint8_t(r >> 8);
            pat[i + 2] = uint8_t(r);
            pat[i + 3] = 255;
        }
        std::vector<int16_t> zeroFlow(size_t(sz.w / 4) * (sz.h / 4) * 2, 0);
        ID3D11Texture2D* slots[2] = {};
        slots[0] = makeTex(d.dev, DXGI_FORMAT_B8G8R8A8_UNORM, sz.w, sz.h, pat.data(),
                           pat.size());
        slots[1] = makeTex(d.dev, DXGI_FORMAT_B8G8R8A8_UNORM, sz.w, sz.h, pat.data(),
                           pat.size());
        ID3D11Texture2D* flows[4] = {};
        for (int i = 0; i < 4; ++i)
            flows[i] = makeTex(d.dev, DXGI_FORMAT_R16G16_SINT, sz.w / 4, sz.h / 4,
                               zeroFlow.data(), zeroFlow.size() * 2);
        xs::compose::ComposeEngineD3D11 comp;
        HANDLE outNt = nullptr, fenceNt = nullptr;
        if (!slots[0] || !slots[1] || !flows[0] || !comp.init(d.dev, sz.w, sz.h, &outNt,
                                                              &fenceNt)) {
            std::printf("%-20s init failed\n", sz.name);
            continue;
        }
        comp.bindSlotTextures(slots, 2);
        comp.bindFlowTextures(flows, 4);
        // 预热
        for (int i = 0; i < 12; ++i) comp.submitFrame(0, 1, 0, 0.5f, 0.75f);
        comp.waitIdle(5000);
        // 计时：自建 timestamp 查询（compose 内置 GpuTimer 有使能门，不依赖它）
        ID3D11Query* dis = nullptr;
        ID3D11Query* start = nullptr;
        ID3D11Query* end = nullptr;
        {
            D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
            d.dev->CreateQuery(&qd, &dis);
            qd.Query = D3D11_QUERY_TIMESTAMP;
            d.dev->CreateQuery(&qd, &start);
            d.dev->CreateQuery(&qd, &end);
        }
        // GetData 轮询：S_FALSE 和 DXGI_ERROR_WAS_STILL_DRAWING 都算"没好"，其余算错误
        auto waitQ = [&](ID3D11Query* q, void* out, UINT bytes) -> bool {
            for (int spins = 0; spins < 200000; ++spins) {
                const HRESULT hr = d.ctx->GetData(q, out, bytes, 0);
                if (hr == S_OK) return true;
                if (hr != S_FALSE && hr != DXGI_ERROR_WAS_STILL_DRAWING) return false;
                Sleep(0);
            }
            return false;
        };
        struct DisjointData {
            UINT64 frequency;
            BOOL disjoint;
        };
        DisjointData dd{};
        {
            d.ctx->Begin(dis);
            d.ctx->End(dis);
            if (!waitQ(dis, &dd, sizeof(dd)) || dd.disjoint) dd.frequency = 0;
        }
        std::vector<double> ms;
        for (int i = 0; i < 60 && dd.frequency; ++i) {
            UINT64 t0 = 0, t1 = 0;
            d.ctx->Begin(dis);
            d.ctx->End(start);
            comp.submitFrame(0, 1, 0, 0.5f, 0.75f);
            d.ctx->End(end);
            d.ctx->End(dis);
            if (!waitQ(start, &t0, sizeof(t0)) || !waitQ(end, &t1, sizeof(t1))) break;
            ms.push_back(double(t1 - t0) / double(dd.frequency) * 1000.0);
        }
        std::sort(ms.begin(), ms.end());
        if (ms.empty()) {
            std::printf("%-20s 无样本\n", sz.name);
            continue;
        }
        const double p50 = ms[ms.size() / 2];
        const double p95 = ms[std::min(ms.size() - 1, ms.size() * 95 / 100)];
        const double mx = ms.back();
        std::printf("%-20s %8.2f %8.2f %8.2f", sz.name, p50, p95, mx);
        // 判定：144Hz 拍预算 ~6.9ms，合成应 ≤ 一半（留采集/呈现/光流余量）
        std::printf("  %s\n", p95 <= 3.5 ? "OK" : (p95 <= 6.9 ? "偏紧" : "超预算"));
        for (int i = 0; i < 2; ++i) { slots[i]->Release(); slots[i] = nullptr; }
        for (int i = 0; i < 4; ++i) { flows[i]->Release(); flows[i] = nullptr; }
        comp.destroy();
        if (outNt) CloseHandle(outNt);
        if (fenceNt) CloseHandle(fenceNt);
    }
    return 0;
}
