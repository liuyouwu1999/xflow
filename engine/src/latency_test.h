// --hw-latency：上屏延迟 / 采集延迟实测台（本机真 GPU + 真显示器，CI 不跑）。
//
// 为什么要它：界面要显示「延迟」，而延迟里的每一项都必须是量出来的。Windows 的
// IDXGIOutput::GetFrameStatistics 在窗口化翻转模式下直接返回无效调用（实测
// 0x887A0001），拿不到「哪一帧在哪个 vblank 上屏」。所以改用不依赖任何文档承诺的办法：
//
//   引擎（XS_PROBE_LATENCY=1）：呈现线程每次 Present 前，往后台缓冲左上角拷一个
//     24 比特的序号条码，并记录「序号 → Present 提交时刻」。
//   本台：另开线程用桌面复制（DDA）盯着屏幕上那块条码，读回「序号 + 这一帧桌面的
//     合成时间（LastPresentTime）」。两边按序号对上，就是每一帧真实的
//     「提交 → DWM 合成上屏」时间。
//
// 输出：
//   提交→合成 的分布（p50 / p95 / min / max）
//   按「提交时刻在刷新周期里的相位」分箱的均值——DWM 的截单规则
//   采集侧：帧时间戳 → 引擎拿到帧 的分布，以及帧时间戳在刷新周期里的相位
#pragma once

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <map>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "common/com.h"
#include "common/crash_dump.h"
#include "common/json.h"
#include "common/log.h"
#include "common/qpc.h"
#include "engine_app.h"
#include "protocol/stdio.h"
#include "resize_test.h"

namespace xs::hw {

inline int latencyTestMain()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    crash::install();
    constexpr uint32_t kRunMs = 10000;
    std::thread([] {
        Sleep(kRunMs + 15000);
        logLine("hw-latency: HANG —— 活管线 %u ms 内未收尾，强退（退出码 3）", kRunMs + 15000);
        TerminateProcess(GetCurrentProcess(), 3);
    }).detach();

    using Present = present::PresentEngineD3D11;
    ResizeTarget target;
    target.place();
    if (!target.start(ResizeTarget::kBigW, ResizeTarget::kBigH)) {
        logLine("hw-latency: 测试窗创建失败");
        return 1;
    }

    // ---- 桌面复制观察者 ----
    struct Obs {
        uint32_t seq = 0;
        int64_t composeQpc = 0;
        int64_t acquireQpc = 0;
        UINT accumulated = 0;
    };
    struct Observer {
        std::vector<Obs> recs;
        std::mutex m;
        std::atomic<bool> stop{false};
        std::string error;
        int frames = 0;
    } obs;
    EngineApp* appPtr = nullptr;
    std::thread obsThread([&] {
        crash::nameThread(L"xs-hw-observer");
        HWND ov = nullptr;
        for (int i = 0; i < 500 && !(ov = appPtr->overlayHwnd()); ++i) Sleep(10);
        if (!ov) {
            obs.error = "overlay never appeared";
            return;
        }
        Sleep(300); // 让覆盖层位置稳定（矩形每帧重读，这里只是等它出现）

        IDXGIFactory1* factory = nullptr;
        IDXGIAdapter1* adapter = nullptr;
        ID3D11Device* dev = nullptr;
        IDXGIOutputDuplication* dup = nullptr;
        ID3D11Texture2D* staging = nullptr;
        std::string err;
        do {
            if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
                err = "factory";
                break;
            }
            adapter = adapterForWindow(ov, factory);
            if (!adapter) {
                err = "adapter";
                break;
            }
            if (FAILED(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                                         D3D11_SDK_VERSION, &dev, nullptr, nullptr))) {
                err = "device";
                break;
            }
            IDXGIOutput* output = capture::findOutputForMonitor(
                MonitorFromWindow(ov, MONITOR_DEFAULTTONEAREST), factory);
            IDXGIOutput1* output1 = nullptr;
            if (!output || FAILED(output->QueryInterface(IID_PPV_ARGS(&output1)))) {
                err = "output";
                break;
            }
            const HRESULT hr = output1->DuplicateOutput(dev, &dup);
            output1->Release();
            output->Release();
            if (FAILED(hr)) {
                err = "DuplicateOutput hr=" + std::to_string(hr);
                break;
            }
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = UINT(Present::kMarkerBits);
            sd.Height = UINT(Present::kMarkerH);
            sd.MipLevels = 1;
            sd.ArraySize = 1;
            sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.Usage = D3D11_USAGE_STAGING;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(dev->CreateTexture2D(&sd, nullptr, &staging))) {
                err = "staging";
                break;
            }
        } while (false);
        if (factory) factory->Release();
        if (adapter) adapter->Release();
        if (!err.empty()) {
            obs.error = err;
            if (dup) dup->Release();
            if (dev) dev->Release();
            return;
        }
        logLine("hw-latency: 观察者就绪");
        ID3D11DeviceContext* ctx = nullptr;
        dev->GetImmediateContext(&ctx);
        DXGI_OUTDUPL_DESC dupDesc{};
        dup->GetDesc(&dupDesc);
        // 覆盖层跟随目标窗口（台架窗从 160x28 长到大尺寸）——矩形必须每帧重读，
        // 只读一次会盯着一小块静态桌面（上轮实测：1402 条读回全是同一个错序号）
        HMONITOR mon = nullptr;
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        ULONGLONG lastRectLog = 0;
        ULONGLONG lastPatchLog = 0;
        bool oobLogged = false;
        while (!obs.stop.load()) {
            RECT orc{};
            GetWindowRect(ov, &orc);
            const HMONITOR monNow = MonitorFromWindow(ov, MONITOR_DEFAULTTONEAREST);
            if (monNow != mon) {
                mon = monNow;
                mi.cbSize = sizeof(mi);
                GetMonitorInfoW(mon, &mi);
            }
            const int markX = int(orc.left - mi.rcMonitor.left) + Present::kMarkerX;
            const int markY = int(orc.top - mi.rcMonitor.top) + Present::kMarkerY;
            const int kW = Present::kMarkerBits;
            const int kH = Present::kMarkerH;
            const ULONGLONG nowTick = GetTickCount64();
            if (nowTick - lastRectLog > 2000) {
                lastRectLog = nowTick;
                logLine("hw-latency: 覆盖层 (%ld,%ld)-(%ld,%ld) 条码@桌面 %d,%d", orc.left,
                        orc.top, orc.right, orc.bottom, markX, markY);
            }
            if (markX < 0 || markY < 0 || markX + kW > int(dupDesc.ModeDesc.Width)
                || markY + kH > int(dupDesc.ModeDesc.Height)) {
                if (!oobLogged) {
                    oobLogged = true;
                    logLine("hw-latency: 条码出界 %d,%d（桌面 %ux%u）——本帧跳过", markX, markY,
                            unsigned(dupDesc.ModeDesc.Width), unsigned(dupDesc.ModeDesc.Height));
                }
                dup->ReleaseFrame();
                continue;
            }
            DXGI_OUTDUPL_FRAME_INFO info{};
            IDXGIResource* res = nullptr;
            const HRESULT hr = dup->AcquireNextFrame(100, &info, &res);
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
            if (FAILED(hr)) {
                obs.error = "AcquireNextFrame hr=" + std::to_string(hr);
                break;
            }
            const int64_t acquired = Qpc::now();
            ID3D11Texture2D* tex = nullptr;
            if (SUCCEEDED(res->QueryInterface(IID_PPV_ARGS(&tex)))) {
                const D3D11_BOX box{UINT(markX), UINT(markY), 0, UINT(markX + kW),
                                    UINT(markY + kH), 1};
                ctx->CopySubresourceRegion(staging, 0, 0, 0, 0, tex, 0, &box);
                D3D11_MAPPED_SUBRESOURCE mp{};
                if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mp))) {
                    const auto* row = static_cast<const uint8_t*>(mp.pData)
                                    + size_t(kH / 2) * mp.RowPitch;
                    uint32_t seq = 0;
                    for (int bit = 0; bit < kW; ++bit) {
                        const uint8_t* q = row + size_t(bit) * 4;
                        const int lum = int(q[0]) + int(q[1]) + int(q[2]);
                        seq = (seq << 1) | uint32_t(lum > 384 ? 1 : 0); // MSB first
                    }
                ctx->Unmap(staging, 0);
                if (seq != 0 && seq != 0xFFFFFFu) {
                    std::lock_guard<std::mutex> lock(obs.m);
                    if (obs.recs.size() < 6000)
                        obs.recs.push_back(Obs{seq, info.LastPresentTime.QuadPart, acquired,
                                               info.AccumulatedFrames});
                }
                // 诊断：条码附近 40x10 亮度图（节流 2s）——「条码到底在不在屏上」一望便知
                {
                    ID3D11Texture2D* patch = nullptr;
                    D3D11_TEXTURE2D_DESC pd{};
                    pd.Width = 40;
                    pd.Height = 10;
                    pd.MipLevels = 1;
                    pd.ArraySize = 1;
                    pd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    pd.SampleDesc.Count = 1;
                    pd.Usage = D3D11_USAGE_STAGING;
                    pd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    if (SUCCEEDED(dev->CreateTexture2D(&pd, nullptr, &patch))) {
                        const int px0 = std::max(0, markX - 8);
                        const int py0 = std::max(0, markY - 2);
                        const D3D11_BOX pbox{UINT(px0), UINT(py0), 0, UINT(px0 + 40),
                                             UINT(py0 + 10), 1};
                        ctx->CopySubresourceRegion(patch, 0, 0, 0, 0, tex, 0, &pbox);
                        D3D11_MAPPED_SUBRESOURCE pm{};
                        if (SUCCEEDED(ctx->Map(patch, 0, D3D11_MAP_READ, 0, &pm))) {
                            const ULONGLONG nowTick2 = GetTickCount64();
                            if (nowTick2 - lastPatchLog > 2000) {
                                lastPatchLog = nowTick2;
                                for (int y = 0; y < 10; ++y) {
                                    char line[41];
                                    for (int x = 0; x < 40; ++x) {
                                        const uint8_t* q = static_cast<const uint8_t*>(pm.pData)
                                                         + size_t(y) * pm.RowPitch + size_t(x) * 4;
                                        line[x] = (q[0] + q[1] + q[2]) > 384 ? '#' : '.';
                                    }
                                    line[40] = 0;
                                    logLine("hw-latency: 屏幕亮度图 (%d,%d)+ |%s|", px0, py0 + y,
                                            line);
                                }
                            }
                        }
                        ctx->Unmap(patch, 0);
                        patch->Release();
                    }
                }
                }
                tex->Release();
            }
            res->Release();
            dup->ReleaseFrame();
            ++obs.frames;
        }
        ctx->Release();
        staging->Release();
        dup->Release();
        dev->Release();
    });

    protocol::Config cfg; // 低延迟外推模式已删除（2026-11-30）
    EngineApp app;
    appPtr = &app;
    const bool ok = app.run(target.hwnd(), {}, {}, kRunMs, &cfg);
    obs.stop.store(true);
    obsThread.join();
    target.stop();

    // ---- 分析 ----
    const auto pr = app.presentEngine().probeRecords();
    const auto vb = app.presentEngine().vblankTimes();
    const auto cap = app.captureProbe();
    std::vector<Obs> observed;
    {
        std::lock_guard<std::mutex> lock(obs.m);
        observed = obs.recs;
    }
    auto pct = [](std::vector<double> v, double q) {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, size_t(double(v.size()) * q))];
    };
    json::Value o = json::Value::makeObj();
    o.set("type", json::Value::makeStr("selfTestResult"));
    o.set("hw", json::Value::makeBool(true));
    o.set("mode", json::Value::makeStr("latency"));
    o.set("ok", json::Value::makeBool(ok));
    auto put = [&](const char* k, double v) { o.set(k, json::Value::makeNum(v)); };
    put("presentRecords", double(pr.size()));
    put("observedRecords", double(observed.size()));
    put("ddaFrames", double(obs.frames));
    if (!obs.error.empty()) o.set("observerError", json::Value::makeStr(obs.error));

    // A 路径：IDXGISwapChain::GetFrameStatistics（产品运行时测量，不依赖条码）
    {
        const Present& pe = app.presentEngine();
        put("dxgiStatsOk", double(pe.frameStatsOk()));
        put("dxgiStatsFail", double(pe.frameStatsFail()));
        put("dxgiStatsFuture", double(pe.frameStatFuture()));
        put("dxgiStatsStale", double(pe.frameStatStale()));
        put("dxgiDisplaySamples", double(pe.displaySamples()));
        put("dxgiDisplayLatP50", pe.displayLatencyP50Ms());
        put("dxgiDisplayLatP95", pe.displayLatencyP95Ms());
        logLine("hw-latency: A 路径 GetFrameStatistics ok=%llu fail=%llu future=%llu stale=%llu 样本=%llu",
                (unsigned long long)pe.frameStatsOk(), (unsigned long long)pe.frameStatsFail(),
                (unsigned long long)pe.frameStatFuture(), (unsigned long long)pe.frameStatStale(),
                (unsigned long long)pe.displaySamples());
        logLine("hw-latency: A 路径 提交→上屏 p50=%.2f p95=%.2f ms", pe.displayLatencyP50Ms(),
                pe.displayLatencyP95Ms());
    }
    // 对位诊断：两边前 8 个序号 + 读回序号分布（上次跑两边都对不上，先看数据再下结论）
    {
        std::string pSeq, oSeq;
        for (size_t i = 0; i < pr.size() && i < 8; ++i)
            pSeq += (i ? "," : "") + std::to_string(pr[i].seq);
        for (size_t i = 0; i < observed.size() && i < 8; ++i)
            oSeq += (i ? "," : "") + std::to_string(observed[i].seq);
        uint32_t mn = 0xFFFFFFFFu, mx = 0;
        std::unordered_map<uint32_t, int> uniq;
        for (const Obs& ob : observed) {
            mn = std::min(mn, ob.seq);
            mx = std::max(mx, ob.seq);
            ++uniq[ob.seq];
        }
        put("observedSeqMin", mn == 0xFFFFFFFFu ? 0.0 : double(mn));
        put("observedSeqMax", double(mx));
        put("observedSeqUnique", double(uniq.size()));
        o.set("presentSeqFirst8", json::Value::makeStr(pSeq));
        o.set("observedSeqFirst8", json::Value::makeStr(oSeq));
        logLine("hw-latency: 提交侧前 8 序号 [%s]  读回侧前 8 序号 [%s]", pSeq.c_str(),
                oSeq.c_str());
        logLine("hw-latency: 读回序号 范围 %u..%u 去重 %zu", mn == 0xFFFFFFFFu ? 0u : mn,
                mn == 0xFFFFFFFFu ? 0u : mx, uniq.size());
    }

    if (vb.size() >= 10 && !pr.empty()) {
        // vblank 栅格：首末两个 vblank 定周期（10 秒跨度，精度远高于单个间隔）
        const double V0 = double(vb.front());
        const double T = double(vb.back() - vb.front()) / double(vb.size() - 1);
        const double tpm = Qpc::ticksPerMs();
        auto phaseMs = [&](int64_t qpc) {
            double p = std::fmod((double(qpc) - V0) / T, 1.0);
            if (p < 0) p += 1.0;
            return p * T / tpm;
        };
        std::unordered_map<uint32_t, Obs> bySeq;
        for (const Obs& ob : observed) bySeq.emplace(ob.seq, ob);
        std::vector<double> composeLat, glassLat, composePhase, presentDur, observeLag;
        std::vector<double> dxgiLat, abDelta; // A 路径（交换链统计）与 A−B 差
        std::map<int, std::vector<double>> byPhase;
        for (const auto& r : pr) {
            presentDur.push_back(Qpc::deltaMs(r.qBefore, r.qAfter));
            const auto it = bySeq.find(r.seq);
            if (it == bySeq.end()) continue;
            const double dc = Qpc::deltaMs(r.qBefore, it->second.composeQpc);
            if (dc < -5.0 || dc > 200.0) continue; // 条码读错
            composeLat.push_back(dc);
            composePhase.push_back(phaseMs(it->second.composeQpc));
            observeLag.push_back(Qpc::deltaMs(it->second.composeQpc, it->second.acquireQpc));
            if (r.qDisplayed > 0) {
                const double ddx = Qpc::deltaMs(r.qBefore, r.qDisplayed);
                if (ddx >= 0.0 && ddx < 200.0) {
                    dxgiLat.push_back(ddx);
                    abDelta.push_back(Qpc::deltaMs(r.qDisplayed, it->second.composeQpc));
                }
            }
            // 合成结果从合成时刻之后的第一个 vblank 起扫描输出（nextV 是绝对 QPC）
            const double nextV = V0 + (std::floor((double(it->second.composeQpc) - V0) / T) + 1.0) * T;
            glassLat.push_back(Qpc::deltaMs(r.qBefore, int64_t(nextV)));
            byPhase[int(phaseMs(r.qBefore))].push_back(dc);
        }
        put("vblankPeriodMs", T / tpm);
        if (!composeLat.empty()) {
            put("matched", double(composeLat.size()));
            put("composeLatP50", pct(composeLat, 0.50));
            put("composeLatP95", pct(composeLat, 0.95));
            put("composeLatMin", pct(composeLat, 0.0));
            put("composeLatMax", pct(composeLat, 1.0));
            put("glassLatP50", pct(glassLat, 0.50));
            put("glassLatP95", pct(glassLat, 0.95));
            put("presentCallP50Ms", pct(presentDur, 0.50));
            put("composePhaseP05", pct(composePhase, 0.05));
            put("composePhaseP50", pct(composePhase, 0.50));
            put("composePhaseP95", pct(composePhase, 0.95));
            put("observeLagP50", pct(observeLag, 0.50));
            logLine("hw-latency: 呈现记录 %zu 条，读回 %zu 条，对上 %zu 条", pr.size(),
                    observed.size(), composeLat.size());
            logLine("hw-latency: 提交→合成  p50=%.2f p95=%.2f min=%.2f max=%.2f ms",
                    pct(composeLat, 0.50), pct(composeLat, 0.95), pct(composeLat, 0.0),
                    pct(composeLat, 1.0));
            logLine("hw-latency: 提交→开始扫描输出（合成后的第一个 vblank）p50=%.2f p95=%.2f ms",
                    pct(glassLat, 0.50), pct(glassLat, 0.95));
            logLine("hw-latency: 合成时刻在刷新周期里的相位 p05=%.2f p50=%.2f p95=%.2f ms",
                    pct(composePhase, 0.05), pct(composePhase, 0.50), pct(composePhase, 0.95));
            // 交叉验证：A（交换链统计）vs B（桌面复制读回），同一条提交两个来源
            if (!dxgiLat.empty()) {
                put("dxgiMatched", double(dxgiLat.size()));
                put("dxgiLatP50x", pct(dxgiLat, 0.50));
                put("dxgiLatP95x", pct(dxgiLat, 0.95));
                put("abDeltaP05", pct(abDelta, 0.05));
                put("abDeltaP50", pct(abDelta, 0.50));
                put("abDeltaP95", pct(abDelta, 0.95));
                logLine("hw-latency: 交叉验证 同帧 提交→上屏（A 交换链统计）p50=%.2f p95=%.2f ms",
                        pct(dxgiLat, 0.50), pct(dxgiLat, 0.95));
                logLine("hw-latency: 交叉验证 上屏时刻差 A−B p05=%.2f p50=%.2f p95=%.2f ms"
                        "（0=两路同刻；±一个周期=语义差一拍）",
                        pct(abDelta, 0.05), pct(abDelta, 0.50), pct(abDelta, 0.95));
            }
            // 按提交相位分箱（1ms）：DWM 的截单规则就藏在这里
            json::Value bins = json::Value::makeArr();
            for (auto& kv : byPhase) {
                if (kv.second.size() < 5) continue;
                const double mean = std::accumulate(kv.second.begin(), kv.second.end(), 0.0)
                                  / double(kv.second.size());
                const double mn = *std::min_element(kv.second.begin(), kv.second.end());
                const double mx = *std::max_element(kv.second.begin(), kv.second.end());
                logLine("hw-latency:   提交相位 %2d-%2d ms: n=%4zu  提交→合成 均值 %.2f  最小 %.2f  最大 %.2f",
                        kv.first, kv.first + 1, kv.second.size(), mean, mn, mx);
                json::Value b = json::Value::makeObj();
                b.set("phaseMs", json::Value::makeNum(double(kv.first)));
                b.set("n", json::Value::makeNum(double(kv.second.size())));
                b.set("composeLatMean", json::Value::makeNum(mean));
                b.set("composeLatMin", json::Value::makeNum(mn));
                b.set("composeLatMax", json::Value::makeNum(mx));
                bins.arr.push_back(std::move(b));
            }
            o.set("phaseBins", std::move(bins));
        }
    }
    if (!cap.empty() && vb.size() >= 10) {
        const double V0 = double(vb.front());
        const double T = double(vb.back() - vb.front()) / double(vb.size() - 1);
        const double tpm = Qpc::ticksPerMs();
        uint64_t capZeroTs = 0, capNeg = 0, capBig = 0;
        for (const auto& c : cap) {
            if (c.frameQpc <= 0)
                ++capZeroTs;
            else {
                const double l = Qpc::deltaMs(c.frameQpc, c.receiptQpc);
                if (l < 0) ++capNeg;
                else if (l > 200) ++capBig;
            }
        }
        put("capRecords", double(cap.size()));
        put("capZeroTimestamps", double(capZeroTs));
        put("capNegativeLat", double(capNeg));
        put("capOver200ms", double(capBig));
        logLine("hw-latency: 采集探针 %zu 条：时间戳<=0 %llu 负延迟 %llu 超200ms %llu", cap.size(),
                (unsigned long long)capZeroTs, (unsigned long long)capNeg,
                (unsigned long long)capBig);
        for (size_t i = 0; i < cap.size() && i < 5; ++i)
            logLine("hw-latency:   cap#%zu frameQpc=%lld receipt=%lld delta=%.3f ms", i,
                    (long long)cap[i].frameQpc, (long long)cap[i].receiptQpc,
                    Qpc::deltaMs(cap[i].frameQpc, cap[i].receiptQpc));
        std::vector<double> lat, ph;
        for (const auto& c : cap) {
            const double l = Qpc::deltaMs(c.frameQpc, c.receiptQpc);
            if (l < 0 || l > 200) continue;
            lat.push_back(l);
            double p = std::fmod((double(c.frameQpc) - V0) / T, 1.0);
            if (p < 0) p += 1.0;
            ph.push_back(p * T / tpm);
        }
        if (!lat.empty()) {
            put("capSamples", double(lat.size()));
            put("capLatP50", pct(lat, 0.50));
            put("capLatP95", pct(lat, 0.95));
            put("capFramePhaseP05", pct(ph, 0.05));
            put("capFramePhaseP50", pct(ph, 0.50));
            put("capFramePhaseP95", pct(ph, 0.95));
            logLine("hw-latency: 采集 帧时间戳→引擎拿到  n=%zu p50=%.2f p95=%.2f ms", lat.size(),
                    pct(lat, 0.50), pct(lat, 0.95));
            logLine("hw-latency: 采集 帧时间戳在刷新周期里的相位 p05=%.2f p50=%.2f p95=%.2f ms",
                    pct(ph, 0.05), pct(ph, 0.50), pct(ph, 0.95));
        }
    }
    protocol::Output::emit(o);
    return ok ? 0 : 1;
}

} // namespace xs::hw
