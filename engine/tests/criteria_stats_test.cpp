// 判据统计着色器回归测试（真实 GPU + 构建链产出的真实字节码 <shaders/criteria.h>）。
//
// 断言——切镜判定的增益补偿靠 w[16]/w[17]（两帧各自的亮度均值）这两个输出：
//   1) 同一幅画面整体提亮（闪光）：平均差 ≈ 亮度均值之差 ≈ 提亮量 → 结构差 ≈ 0。
//      只看平均差的旧规则把它判成切镜（那一对就不补了）；扣掉之后判据状态机不再判。
//   2) 换成另一幅画面、亮度均值不变：平均差显著，亮度均值之差 ≈ 0 → 仍是切镜。
//   3) 整幅平移：平均差显著，亮度均值之差 ≈ 0（增益补偿不会把真实的结构变化扣掉）。
//   4) 两帧完全相同：平均差 0，亮度均值之差 0（口径的零点）。
//
// 需要 GPU，不进 CI：python tools/build_local.py --zig ... --synth-test（编译并运行）。
// 退出码 0 = 全过。
#include <windows.h>
#include <d3d11.h>

#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "process/criteria.h"
#include "process/criteria_gpu.h"

namespace {

constexpr UINT kW = 256, kH = 128;
constexpr int kBoost = 40;  // 闪光：每个通道提亮 40 级（亮度均值之差 = 40/255）
constexpr int kPivot = 190; // 反相：190 - x，像素群体亮度均值不变

uint8_t pat(int x, int y, int c)
{
    uint32_t v = uint32_t(x) * 73856093u ^ uint32_t(y) * 19349663u ^ uint32_t(c) * 83492791u;
    v ^= v >> 13;
    v *= 0x5bd1e995u;
    v ^= v >> 15;
    return uint8_t(40 + (v % 111u)); // 40..150：提亮 40 级不饱和，反相 190-x 不越界
}

// 槽纹理内存布局（B8G8R8A8）。
//   brightness：每个通道整体加这么多级（闪光）
//   inverse：   每个通道换成 190-x（另一幅画面，亮度均值不变）
//   shiftX：    整幅循环右移（采样到的像素群体不变，亮度均值不变）
std::vector<uint8_t> frame(int brightness, bool inverse, int shiftX)
{
    std::vector<uint8_t> d(size_t(kW) * kH * 4);
    for (UINT y = 0; y < kH; ++y)
        for (UINT x = 0; x < kW; ++x) {
            const UINT sx = (x + kW - UINT(shiftX)) % kW;
            uint8_t* p = &d[(size_t(y) * kW + x) * 4];
            for (int ci = 0; ci < 3; ++ci) {
                int v = int(pat(int(sx), int(y), ci));
                if (inverse) v = kPivot - v;
                p[ci] = uint8_t(v + brightness);
            }
            p[3] = 255;
        }
    return d;
}

ID3D11Texture2D* makeTex(ID3D11Device* dev, DXGI_FORMAT fmt, UINT w, UINT h, const void* init,
                         size_t bytesPerPixel)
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
    sd.SysMemPitch = UINT(w * bytesPerPixel);
    ID3D11Texture2D* t = nullptr;
    if (FAILED(dev->CreateTexture2D(&d, &sd, &t))) {
        std::printf("CreateTexture2D failed\n");
        ExitProcess(2);
    }
    return t;
}

// （不叫 near：windows.h 把 near 定义成了宏）
bool closeTo(float a, float b, float tol) { return std::fabs(a - b) < tol; }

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

    const std::vector<uint8_t> base = frame(0, false, 0);
    const std::vector<uint8_t> flash = frame(kBoost, false, 0);
    const std::vector<uint8_t> other = frame(0, true, 0);
    const std::vector<uint8_t> panned = frame(0, false, 3);
    ID3D11Texture2D* slots[4] = {
        makeTex(dev, DXGI_FORMAT_B8G8R8A8_UNORM, kW, kH, base.data(), 4),
        makeTex(dev, DXGI_FORMAT_B8G8R8A8_UNORM, kW, kH, flash.data(), 4),
        makeTex(dev, DXGI_FORMAT_B8G8R8A8_UNORM, kW, kH, other.data(), 4),
        makeTex(dev, DXGI_FORMAT_B8G8R8A8_UNORM, kW, kH, panned.data(), 4),
    };
    const std::vector<int16_t> zeroFlow(size_t(kW / 4) * (kH / 4) * 2, 0);
    const std::vector<uint8_t> zeroCost(size_t(kW / 4) * (kH / 4), 0);
    ID3D11Texture2D* flows[4] = {};
    for (int i = 0; i < 4; ++i)
        flows[i] = makeTex(dev, DXGI_FORMAT_R16G16_SINT, kW / 4, kH / 4, zeroFlow.data(), 4);
    ID3D11Texture2D* costs[2] = {};
    for (int i = 0; i < 2; ++i)
        costs[i] = makeTex(dev, DXGI_FORMAT_R8_UINT, kW / 4, kH / 4, zeroCost.data(), 1);

    xs::criteria::CriteriaEngine crit;
    std::string reason;
    if (!crit.init(dev, kW, kH, (kW + 3) / 4, (kH + 3) / 4, 64, reason) || !crit.bindSlots(slots, 4)
        || !crit.bindFlows(flows[0], flows[1], flows[2], flows[3])
        || !crit.bindCosts(costs[0], costs[1])) {
        std::printf("criteria init failed: %s\n", reason.c_str());
        return 2;
    }

    auto measure = [&](int curSlot, xs::criteria::FrameStats& fs) {
        if (!crit.dispatchPair(0, curSlot, 0)) {
            std::printf("dispatch declined\n");
            ExitProcess(2);
        }
        for (int i = 0; i < 2000; ++i) {
            if (crit.pollStats(fs)) return true;
            Sleep(1);
        }
        return false;
    };
    // 判据状态机的切镜分支。光流全零的合成画面会先被判成重复帧，这里把零光流占比换成
    // 正常运动的值，只看切镜判定
    auto cutVerdict = [&](const xs::criteria::FrameStats& fs) {
        xs::criteria::FrameStats f = fs;
        f.zeroRatio = 0.1f;
        f.maxAbsFlowPx = 4.0f;
        const xs::criteria::Params p;
        return xs::criteria::Criteria(p).onPair(0.0, 16.0, 16.0, f).cut;
    };

    int failures = 0;
    const float boost = float(kBoost) / 255.0f; // 亮度权重和为 1：每通道 +40 = 亮度 +40/255

    xs::criteria::FrameStats fs{};
    // 1) 闪光：平均差 ≈ 提亮量，亮度均值之差 ≈ 提亮量 → 结构差 ≈ 0，不再判切镜
    if (!measure(1, fs)) {
        std::printf("flash: stats never ready\n");
        ++failures;
    } else {
        const bool ok = fs.statsReady && closeTo(fs.meanDiff, boost, 0.004f)
                        && closeTo(fs.meanLumaDelta, boost, 0.01f) && fs.strongTileRatio > 0.99f
                        && fs.zeroRatio > 0.99f && !cutVerdict(fs);
        std::printf("%-10s md=%.4f (expect %.4f) ld=%+.4f strong=%.3f zero=%.2f "
                    "cut=%d(need 0; mean-diff-only rule would say %d)  %s\n",
                    "flash", fs.meanDiff, boost, fs.meanLumaDelta, fs.strongTileRatio,
                    fs.zeroRatio, int(cutVerdict(fs)), int(fs.meanDiff > 0.08f),
                    ok ? "OK" : "FAIL");
        if (!ok) ++failures;
    }
    // 2) 换画面、亮度均值不变：仍是切镜
    if (!measure(2, fs)) {
        std::printf("scene_cut: stats never ready\n");
        ++failures;
    } else {
        // 反相后每个采样点的差 = |2×亮度 − 190|，全帧平均约 0.13（远高于切镜阈值 0.08）
        const bool ok = fs.meanDiff > 0.10f && closeTo(fs.meanLumaDelta, 0.0f, 0.01f)
                        && cutVerdict(fs);
        std::printf("%-10s md=%.4f ld=%+.4f cut=%d(need 1)  %s\n", "scene_cut", fs.meanDiff,
                    fs.meanLumaDelta, int(cutVerdict(fs)), ok ? "OK" : "FAIL");
        if (!ok) ++failures;
    }
    // 3) 平移：结构变化不被增益补偿扣掉
    if (!measure(3, fs)) {
        std::printf("pan: stats never ready\n");
        ++failures;
    } else {
        const bool ok = fs.meanDiff > 0.04f && closeTo(fs.meanLumaDelta, 0.0f, 0.01f);
        std::printf("%-10s md=%.4f ld=%+.4f  %s\n", "pan", fs.meanDiff, fs.meanLumaDelta,
                    ok ? "OK" : "FAIL");
        if (!ok) ++failures;
    }
    // 4) 相同两帧：零点
    if (!measure(0, fs)) {
        std::printf("identical: stats never ready\n");
        ++failures;
    } else {
        const bool ok = fs.meanDiff == 0.0f && fs.meanLumaDelta == 0.0f;
        std::printf("%-10s md=%.4f ld=%+.4f maxLuma=%.3f  %s\n", "identical", fs.meanDiff,
                    fs.meanLumaDelta, fs.maxLuma, ok ? "OK" : "FAIL");
        if (!ok) ++failures;
    }

    crit.destroy();
    for (int i = 0; i < 4; ++i) slots[i]->Release();
    for (int i = 0; i < 4; ++i) flows[i]->Release();
    for (int i = 0; i < 2; ++i) costs[i]->Release();
    ctx->Release();
    dev->Release();
    std::printf(failures ? "criteria_stats_test: %d FAILED\n" : "criteria_stats_test: all passed\n",
                failures);
    return failures ? 1 : 0;
}
