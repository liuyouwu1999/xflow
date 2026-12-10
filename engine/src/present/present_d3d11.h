// D3D11 flip 呈现引擎（架构偏差 #2，2026-11-27 物理屏实测驱动定论）：
// 610.88 驱动的 D3D12 swapchain present 路径挂 GPU（裸探针纯 barriers 也挂，
// NVOFA D3D12 同批劣化）；D3D11 flip 路径长期真机稳定 → 呈现层走 D3D11。
//
// 直通阶段的额外红利：槽纹理本来就在 D3D11 共享环里——独立呈现设备
// OpenSharedHandle 打开即可 CopyResource，无需 D3D12 中转。
//
// 每拍（§6.3）：
//   排信箱保最新帧 → 等帧令牌（上一帧已被取走 = 许可）→ 合成/直通 → Present(0, …)
//   → 等下一个垂直同步沿（节拍）
// 不变量：**取了令牌必呈现**（无呈现的令牌消耗会断绝供给 = 永久饿死，实测 presents=1）。
// 节拍由 vblank 步进：撕裂呈现下帧令牌即取即还、本身不限速——不另设节拍则空转
// （复现台实测 8000~14000fps：烧 GPU、饿死光流与判据回读；7788fps 真机教训同因）。
// CPU 侧绝不回读；呈现设备自己发 fence 供回收者轮询（回收协议与 M1 相同）。
// 本类状态只归呈现线程：引擎侧经 InterpQuery::link 按代际发布合成链路快照，
// 跨线程改写本对象的旧活路径（updateComposeHandles/setComposeLink 换句柄）已废除。
#pragma once

#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <dxgi1_5.h>
#include <wingdi.h> // DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO（桌面 HDR 状态；LEAN_AND_MEAN 会跳过它，须显式引入）

// mingw 头缺 DXGI 色彩空间枚举常量（SetColorSpace1 的类型在，值不在）：官方 dxgi.h 值
#ifndef DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709
#define DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 0
#endif
#ifndef DXGI_COLOR_SPACE_RGB_FULL_G2084_P2020
#define DXGI_COLOR_SPACE_RGB_FULL_G2084_P2020 2
#endif
#include <dwmapi.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <memory>
#include <vector>

#include "../capture/shared_ring.h"
#include "../common/com.h"
#include "../process/route.h"
#include "../common/log.h"
#include "../common/mmcss.h"
#include "../common/qpc.h"
#include "../protocol/config.h"
#include "../telemetry/telemetry.h"
#include "hdr.h"
#include "rcas.h"
#include "tone.h"
#include "vsr.h"

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002 // Win10 1803+（mingw 头可能缺）
#endif

namespace xs::present {

// 合成链路快照：某一代环尺寸（epoch）对应的合成输出纹理 + 完成围栏的 NT 句柄。
// 引擎侧在尺寸重建后发布新快照；呈现侧只在 link->epoch == 自己已打开的环代际时使用。
// 句柄归引擎所有——呈现设备打开资源的那一刻句柄必须仍有效，所以快照经
// shared_ptr 交到呈现线程手里（InterpQuery::link），本拍结束前不会被动。
struct ComposeLink {
    uint64_t gen = 0; // 链路实例号（引擎每次装配 +1）：呈现侧缓存的换血依据（句柄值会被系统复用，不能当身份）
    uint64_t epoch = 0;
    HANDLE outTexNt = nullptr;
    HANDLE fenceNt = nullptr;

    ComposeLink() = default;
    ComposeLink(const ComposeLink&) = delete;
    ComposeLink& operator=(const ComposeLink&) = delete;
    // 句柄归本快照所有：最后一个引用（含呈现线程手里的 q.link）消失才关——
    // 呈现设备 OpenSharedResource1 的那一刻句柄必然有效。
    ~ComposeLink()
    {
        if (outTexNt) CloseHandle(outTexNt);
        if (fenceNt) CloseHandle(fenceNt);
    }
};

class PresentEngineD3D11 {
public:
    ~PresentEngineD3D11() { destroy(); }

    // 呈现线程启动前调用一次。adapter = 目标显示器所在适配器（独立 D3D11 设备）。
    bool init(HWND hwnd, const xs::capture::RingSpec& spec, IDXGIAdapter1* adapter,
              telemetry::Counters* counters)
    {
        hwnd_ = hwnd;
        counters_ = counters;

        // 显式申请 FL 11_1（失败退 11_0）：R10G10B10A2 的 typed UAV（HDR 后备缓冲写入）
        // 是 11_1 能力；传 nullptr 会拿到 11_0，UAV 写静默无效（2026-11-30 hdr_test 实测）。
        D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, ARRAYSIZE(fls),
                                       D3D11_SDK_VERSION, &device_, nullptr, &ctx_);
        if (FAILED(hr)) {
            logLine("present11: D3D11CreateDevice failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        logLine("present11: device FL 0x%X", unsigned(device_->GetFeatureLevel()));
        // Device5（OpenSharedFence）/Context4（Signal fence）
        if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&device5_)))) {
            logLine("present11: QI(ID3D11Device5) failed");
            return false;
        }
        if (FAILED(ctx_->QueryInterface(IID_PPV_ARGS(&ctx4_))) || !ctx4_) {
            logLine("present11: QI(ID3D11DeviceContext4) failed");
            return false; // fence Wait/Signal 承重墙（审阅 P2-5），不静默降级
        }

        // 采集侧共享 fence（D3D11 同族，直接 OpenSharedFence）
        if (FAILED(device5_->OpenSharedFence(spec.fenceHandle, IID_PPV_ARGS(&captureFence_)))) {
            logLine("present11: OpenSharedFence(capture) failed gle=%lu", GetLastError());
            return false;
        }
        // 自有呈现 fence（回收者轮询其完成值）。CreateFence 在 Device5，
        // CreateSharedHandle 在 fence 对象上（同 shared_ring 的采集 fence 用法）。
        if (FAILED(device5_->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&presFence_)))) {
            logLine("present11: CreateFence failed gle=%lu", GetLastError());
            return false;
        }
        if (FAILED(presFence_->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr,
                                                  &presFenceHandle_))) {
            logLine("present11: presFence CreateSharedHandle failed gle=%lu", GetLastError());
            return false;
        }

        if (!openSharedTextures(spec)) return false;
        epochOpen_ = spec.epoch;

        // swapchain：flip + waitable + 撕裂探测（D3D11 设备无 queue 参数）
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = spec.width;
        sd.Height = spec.height;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 3;
        sd.Scaling = DXGI_SCALING_NONE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        sd.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        {
            IDXGIFactory5* f5 = nullptr;
            if (SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(&f5)))) {
                BOOL tearing = FALSE;
                if (SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                                      &tearing, sizeof(tearing))) && tearing) {
                    sd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
                    tearingSupported_ = true;
                }
                f5->Release();
            }
        }
        IDXGIFactory2* factory2 = nullptr;
        if (FAILED(adapter->GetParent(IID_PPV_ARGS(&factory2)))) return false;
        // D3D11 版：直接传 device（非 queue）
        hr = factory2->CreateSwapChainForHwnd(device_, hwnd_, &sd, nullptr, nullptr,
                                              &swapchain_);
        factory2->Release();
        if (FAILED(hr)) {
            logLine("present11: CreateSwapChainForHwnd failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        if (FAILED(swapchain_->QueryInterface(IID_PPV_ARGS(&swapchain2_))) || !swapchain2_) {
            logLine("present11: QI(IDXGISwapChain2) failed");
            return false;
        }
        swapchain2_->SetMaximumFrameLatency(1);
        waitable_ = swapchain2_->GetFrameLatencyWaitableObject();
        if (!waitable_) {
            logLine("present11: frame latency waitable missing"); // 审阅 P2-14
            return false;
        }
        // 官方样板：创建后立即等一次（消费初始许可；漏掉则永不信号——M1 教训）
        WaitForSingleObject(waitable_, 1000);
        hr = swapchain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer_));
        if (FAILED(hr)) return false;
        {
            D3D11_TEXTURE2D_DESC bd{};
            backBuffer_->GetDesc(&bd);
            bufW_ = bd.Width;
            bufH_ = bd.Height; // 分屏对比拷贝用（宽按配置算）
        }
        // RCAS 锐化 pass（E3）：后备缓冲 UAV 绑定失败则 ready()=false，逐帧退回拷贝
        rcas_.init(device_, backBuffer_);
        tone_.init(device_); // 影调增强（E6）：init 失败只影响该 pass，ready()=false 自动跳过
        hdr_.init(device_);  // HDR 输出（HDR-M1）：同上。此前从未初始化——桌面 HDR 开启时
                             // activate HDR 会走 ensureTemp 在 device_=NULL 上崩（2026-12-09 转储实锤）
        splitVerifyOn_ = splitVerifyEnv_();
        // 覆盖层帧转储（诊断）：触发文件 = <exe目录>\dump	rigger。
        // 存在即开始：每秒存一帧 BMP（最多 20 帧），然后删除触发文件。
        // 用途：查"静止时肉眼可见、系统截图却拍不到"的叠窗——覆盖层被系统排除在截图之外，
        // 只有把它实际呈现的帧存下来才能和页面渲染对比。无需重启/环境变量。
        {
            wchar_t exe_[MAX_PATH] = {};
            GetModuleFileNameW(nullptr, exe_, MAX_PATH);
            std::wstring dir(exe_);
            const size_t slash = dir.find_last_of(L"\\/");
            if (slash != std::wstring::npos) dir.resize(slash);
            dumpDir_ = dir + L"\\dump";
            dumpPrefix_ = dumpDir_ + L"\\f";
        }

        adapter_ = adapter;
        adapter->AddRef();
        {
            wchar_t v[8] = {};
            probeMarker_ = GetEnvironmentVariableW(L"XS_PROBE_LATENCY", v, 8) == 1 && v[0] == L'1';
            if (probeMarker_) {
                D3D11_TEXTURE2D_DESC md{};
                md.Width = UINT(kMarkerBits);
                md.Height = UINT(kMarkerH);
                md.MipLevels = 1;
                md.ArraySize = 1;
                md.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                md.SampleDesc.Count = 1;
                md.Usage = D3D11_USAGE_DEFAULT;
                md.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                if (FAILED(device_->CreateTexture2D(&md, nullptr, &markerTex_))) probeMarker_ = false;
            }
        }
        paceTimer_ = createHighResTimer();
        {
            // E1b 实验档：XS_PRESENT_LATE_MS=N → 渲染提交贴 vblank 尾（默认 0 = 关）
            wchar_t v[16] = {};
            if (GetEnvironmentVariableW(L"XS_PRESENT_LATE_MS", v, 16) == 1)
                lateMs_ = _wtof(v);
            if (lateMs_ > 0.0)
                logLine("present11: E1b 晚提交档 %.2f ms（周期 %.2f ms）", lateMs_,
                        1000.0 / (refreshHz_ > 1.0 ? refreshHz_ : 144.0));
            // 诊断/实验档：XS_TRACE=1（Present 结果直方图）、XS_RESUME_RESIZE=1（恢复前复位交换链）
            resumeResize_ = GetEnvironmentVariableW(L"XS_RESUME_RESIZE", v, 16) == 1 && v[0] == L'1';
            trace_ = GetEnvironmentVariableW(L"XS_TRACE", v, 16) == 1 && v[0] == L'1';
            if (resumeResize_) logLine("present11: 实验档 XS_RESUME_RESIZE=1（长时间隐藏后恢复前复位交换链）");
        }
        refreshOutputForWindow();

        const HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        wchar_t dev[64] = L"?";
        if (GetMonitorInfoW(mon, &mi)) lstrcpynW(dev, mi.szDevice, 64);
        logLine("present11: init refreshHz=%.1f monitor=%ls tearing=%d vblankPace=%d",
                refreshHz_, dev, int(tearingSupported_), int(vblankOutput_ != nullptr));
        return true;
    }

    double refreshHz() const { return refreshHz_; }
    HANDLE presFenceHandle() const { return presFenceHandle_; }
    bool deviceRemoved() const { return deviceRemoved_; }
    void clearDeviceRemoved() { deviceRemoved_ = false; }
    void setControlEvent(HANDLE ev) { controlEvent_ = ev; }
    void setLastPresentQpc(std::atomic<int64_t>* qpc) { lastPresentQpc_ = qpc; }
    void setRing(xs::capture::SharedRing* r) { ring_ = r; }

    // ---- 插帧链路注入（M2b）。engine_app 在合成管线 ready 后调用一次。----
    // 每拍 tick 内部路由：interp 查询可用 → renderInterp；否则直通。
    struct InterpQuery {
        // in/out：呈现线程当前帧对（prev/cur 均持环引用）。
        // out：引擎以光流印章为准——印章与信箱历史不一致时会把四个字段改写成印章里的那一对，
        //      呈现侧用 ensurePairRefs 保证两侧各有本线程的引用。
        int prevSlot = -1;
        int curSlot = -1;
        uint64_t prevGen = 0;
        uint64_t curGen = 0;
        uint64_t epoch = 0; // in：呈现侧已打开的环代际（引擎据此给出对应代际的链路）
        // out：engine_app 回填（光流印章可用才 usable）。
        // 同步说明（偏差 #3 后）：合成与 NVOFA 同上下文，FIFO 序保证 dispatch
        // 排在它依赖的 execute 之后——无需围栏值。
        bool usable = false;
        // out：印章比信箱里的最新帧旧（新帧刚到、它的光流还没发布；引擎侧已短暂等过）。本拍不能
        // 合成，也不能把新帧顶上屏（它还没到时间）——呈现侧保持印章里的当前帧（tick 的 staleHold）。
        bool stale = false;
        // out：时间轴已走出这一对、下一帧还没到（源掉帧/晚到）——φ>1，着色器只沿 B 侧外推。
        bool late = false;
        // out：非空 = 本拍允许合成（链路句柄保活到本拍结束）。空 = 直通。
        std::shared_ptr<const ComposeLink> link;
        int flowIdx = 0;  // 本帧对的流对基址（pair*2）
        float phi = 0.5f; // 时间轴 φ（engine 侧 LController 步进产出）
        uint8_t route = 0; // xs::route::Route（COMPOSE/PASSTHROUGH/HOLD）
        uint32_t flags = 0; // 判定位（遥测观测用）
        double pair_tA = 0.0; // 帧对时间（ms，绝对 QPC 域；观测用）
        double pair_tB = 0.0;
    };
    using InterpQueryFn = void (*)(void*, InterpQuery&);
    using ComposeSubmitFn = uint64_t (*)(void*, const InterpQuery&);

    // 活路径：查询回调按拍回填 q.link（见 ComposeLink）。两个 static 句柄仅给
    // hw-test 这类"尺寸不变"的台架用（q.link 为空时退回它）。
    void setComposeLink(HANDLE staticOutTexNt, HANDLE staticFenceNt, InterpQueryFn qfn,
                        void* qctx, ComposeSubmitFn sfn, void* sctx)
    {
        staticOutNt_ = staticOutTexNt;
        staticFenceNt_ = staticFenceNt;
        interpQFn_ = qfn;
        interpQCtx_ = qctx;
        composeSubmitFn_ = sfn;
        composeSubmitCtx_ = sctx;
    }

    // ---- 上屏延迟实测（XS_PROBE_LATENCY=1，--hw-latency 用）----
    // 两条独立测量路径：
    //   A. 运行时（产品可用）：每次 Present 后轮询 IDXGISwapChain::GetFrameStatistics
    //      （微软文档：flip 模型窗口化交换链可用）。PresentRefreshCount == SyncRefreshCount
    //      表示「最近一次提交已在这个 vblank 上屏」，SyncQPCTime 即该 vblank 的 QPC——
    //      Δ = SyncQPCTime − Present 前时刻 = 提交→上屏（ PresentMon 的 MsUntilDisplayed
    //      同口径，不需要 ETW 管理员会话）。
    //   B. 条码（交叉验证，仅探针模式）：每次 Present 前往后台缓冲左上角拷 24 比特序号
    //      条码；外部桌面复制读回「序号 + DWM 合成时刻」，按序号对上。
    // 两条路径互相独立（B 走屏幕像素，A 走交换链统计），对上了才算量准。
    struct ProbeRec {
        uint32_t seq;
        int64_t qBefore;    // Present 调用前
        int64_t qAfter;     // Present 调用返回后
        int64_t qDisplayed; // B：本轮实现为 0；A：GetFrameStatistics 报告的上屏 vblank QPC
    };
    static constexpr int kMarkerBits = 24, kMarkerH = 8, kMarkerX = 4, kMarkerY = 4;
    bool probeEnabled() const { return probeMarker_; }
    std::vector<ProbeRec> probeRecords() const
    {
        std::lock_guard<std::mutex> lock(probeMtx_);
        return probeRecs_;
    }
    std::vector<int64_t> vblankTimes() const
    {
        std::lock_guard<std::mutex> lock(probeMtx_);
        return vblankLog_;
    }
    // A 路径（GetFrameStatistics）的「提交→上屏」分位数；无样本返回 0
    double displayLatencyP50Ms() const { return deltaP50Ms_.load(std::memory_order_relaxed); }
    double displayLatencyP95Ms() const { return deltaP95Ms_.load(std::memory_order_relaxed); }
    uint64_t frameStatsOk() const { return frameStatsOk_.load(std::memory_order_relaxed); }
    uint64_t frameStatsFail() const { return frameStatsFail_.load(std::memory_order_relaxed); }
    uint64_t frameStatFuture() const { return frameStatFuture_.load(std::memory_order_relaxed); }
    uint64_t frameStatStale() const { return frameStatStale_.load(std::memory_order_relaxed); }
    uint64_t displaySamples() const
    {
        std::lock_guard<std::mutex> lock(probeMtx_);
        return displaySamples_;
    }
    void stampMarker_(int64_t qBefore)
    {
        if (!probeMarker_ || !markerTex_) return;
        const uint32_t seq = ++probeSeq_;
        std::vector<uint8_t> px(size_t(kMarkerBits) * 4 * kMarkerH, 0);
        for (int bit = 0; bit < kMarkerBits; ++bit) {
            const bool on = (seq >> (kMarkerBits - 1 - bit)) & 1u; // MSB first
            const uint8_t v = on ? 0xFF : 0x00;
            for (int y = 0; y < kMarkerH; ++y) {
                uint8_t* q = px.data() + (size_t(y) * kMarkerBits + bit) * 4;
                q[0] = q[1] = q[2] = v;
                q[3] = 0xFF;
            }
        }
        ctx_->UpdateSubresource(markerTex_, 0, nullptr, px.data(), kMarkerBits * 4, 0);
        const D3D11_BOX box{0, 0, 0, UINT(kMarkerBits), UINT(kMarkerH), 1};
        ctx_->CopySubresourceRegion(backBuffer_, 0, kMarkerX, kMarkerY, 0, markerTex_, 0, &box);
        std::lock_guard<std::mutex> lock(probeMtx_);
        if (probeRecs_.size() < 4000) {
            const ProbeRec rec{seq, qBefore, 0, 0};
            probeRecs_.push_back(rec);
        }
    }

    // A 路径：GetFrameStatistics 轮询（产品运行时测量）。每个 vblank 沿后调用（pace_）。
    // 实测（hw-latency）：PresentCount 随提交 1:1 递增，但起点/滞后随合成模式与首拍
    // 双提交漂移 ±1——按计数对齐自己的队列不可靠（对齐错一位 = 样本全灭）。
    // 改按时间消费：事件 = PresentCount 变化 且 PRefresh ≤ SRefresh（有帧已上屏）；
    // 上屏时刻用刷新栅格重构 displayQpc = SyncQPCTime + (PRefresh−SRefresh)×周期；
    // 队列里「提交早于该 vblank 的最老未消费条目」就是刚上屏的那条（DWM 按序上屏，
    // 每周期至多一提交）——太老（>2.5 周期）的先丢弃（被跳过的提交）。规则与
    // 合成模式无关、对初始错位自愈。
    void pollDisplayLatency_()
    {
        if (!swapchain_) return;
        DXGI_FRAME_STATISTICS fs{};
        if (FAILED(swapchain_->GetFrameStatistics(&fs))) {
            ++frameStatsFail_;
            return;
        }
        ++frameStatsOk_;
        // 诊断（节流，仅探针模式）：计数 + 等待队列深度——上屏事件判据为何不成立看这里
        if (probeMarker_ && (++fsPolls_ <= 3 || fsPolls_ % 240 == 0)) {
            size_t qsz = 0;
            {
                std::lock_guard<std::mutex> lk(probeMtx_);
                qsz = pendingPresents_.size();
            }
            logLine("present11: fs#%llu PCount=%u PRefresh=%u SRefresh=%u SyncQpc=%lld 队列=%zu",
                    (unsigned long long)fsPolls_, unsigned(fs.PresentCount),
                    unsigned(fs.PresentRefreshCount), unsigned(fs.SyncRefreshCount),
                    (long long)fs.SyncQPCTime.QuadPart, qsz);
        }
        if (fs.PresentCount == 0 || fs.SyncQPCTime.QuadPart <= 0) return;
        if (fs.PresentRefreshCount > fs.SyncRefreshCount) {
            ++frameStatFuture_; // 最新提交还没上屏（未来 vblank）
            return;
        }
        if (fs.PresentCount == lastSeenPresentCount_) return; // 没有新的已处理提交
        lastSeenPresentCount_ = fs.PresentCount;
        const double periodTicks =
            refreshHz_ > 1.0 ? double(Qpc::frequency()) / refreshHz_ : 0.0;
        const int64_t displayQpc =
            fs.SyncQPCTime.QuadPart
            + (periodTicks > 0.0
                   ? int64_t(double(int64_t(fs.PresentRefreshCount)
                                    - int64_t(fs.SyncRefreshCount))
                             * periodTicks)
                   : 0);
        const int64_t staleBefore =
            periodTicks > 0.0 ? displayQpc - int64_t(2.5 * periodTicks) : displayQpc;
        std::lock_guard<std::mutex> lock(probeMtx_);
        while (!pendingPresents_.empty() && pendingPresents_.front().qBefore < staleBefore) {
            pendingPresents_.pop_front(); // 被跳过/覆盖的提交：不产样本
            ++frameStatStale_;
        }
        if (pendingPresents_.empty() || pendingPresents_.front().qBefore >= displayQpc)
            return; // 队首比上屏 vblank 还新：它还没上屏（事件对应更老的、已消费过的）
        const Pending p = pendingPresents_.front();
        pendingPresents_.pop_front();
        const double dMs = Qpc::deltaMs(p.qBefore, displayQpc);
        if (dMs >= 0.0 && dMs < 500.0) {
            if (deltaSamples_.size() >= kDeltaSamples) deltaSamples_.erase(deltaSamples_.begin());
            deltaSamples_.push_back(dMs);
            std::vector<double> s = deltaSamples_;
            const auto q = [&s](double f) {
                const size_t i = std::min(s.size() - 1, size_t(double(s.size()) * f));
                std::nth_element(s.begin(), s.begin() + ptrdiff_t(i), s.end());
                return s[i];
            };
            deltaP50Ms_.store(q(0.50), std::memory_order_relaxed);
            deltaP95Ms_.store(q(0.95), std::memory_order_relaxed);
            ++displaySamples_;
        }
        if (p.index >= 0 && p.index < int(probeRecs_.size()))
            probeRecs_[size_t(p.index)].qDisplayed = displayQpc;
    }

    // 插帧拍计数（hw-test/遥测观测点）
    uint64_t interpFrames() const { return interpFrames_.load(std::memory_order_relaxed); }

    // RCAS 锐化（E3）：上一 dispatch 的 GPU 耗时（遥测）
    // 锐化 GPU 耗时：呈现线程每拍读一次存原子量，遥测只读原子量（不在别的线程碰 immediate context）
    double rcasGpuMs() const { return double(rcasGpuUs_.load(std::memory_order_relaxed)) / 1000.0; }
    void setRcasTiming(bool on) { rcas_.setTiming(on); } // 实验键 gpuTiming

    // 遥测：自上次取走以来的"呈现提交耗时累计（微秒）/ 令牌次数"（读侧清零）
    void takeDiag(uint64_t& renderUs, uint64_t& tokens)
    {
        renderUs = renderUs_.exchange(0, std::memory_order_relaxed);
        tokens = tokens_.exchange(0, std::memory_order_relaxed);
    }

    void setVisibilityCb(void (*cb)(void*, bool), void* ctx)
    {
        visCb_ = cb;
        visCtx_ = ctx;
    }
    void setEventCb(void (*cb)(void*, const char*, const char*), void* ctx)
    {
        emitEvent_ = cb;
        eventCtx_ = ctx;
    }
    // 每次成功呈现后上报本拍画面尺寸（覆盖层用它判断"呈现尺寸已追上窗口尺寸"）
    void setFreshFrameCb(void (*cb)(void*, int, int), void* ctx)
    {
        freshCb_ = cb;
        freshCtx_ = ctx;
    }

    // 呈现线程每拍（让路的睡眠在函数内）。返回 true = 本拍完成了一次呈现。
    bool tick(const xs::protocol::Config& cfg)
    {
        if (!ring_) return false;
        // 原画模式（cfg.enhance=false）：锐化/影调/清晰度重建整体旁路——采集帧（或合成帧）原样上屏。
        // 只动局部生效值，不动配置本身；插帧（着色器拍与 AI 拍）不受影响。HDR 输出独立于此开关。
        const bool enhanceOn = cfg.enhance;
        sharpenOn_ = enhanceOn && cfg.sharpen; // E3：锐化随配置逐拍生效（插值+直通两路共用）
        sharpenStops_ = float(cfg.sharpenStrength);
        rcas_.setLumaOnly(cfg.sharpenLumaOnly);
        toneLevel_ = enhanceOn ? int(cfg.toneLevel) : 0; // E6 影调档位（0=关）
        {
            const bool wantHdr = cfg.hdrOutput && hdrDesktopOn_; // 显示器不在 HDR 模式 = 不可用
            if (wantHdr != hdrActive_) {
                if (applyHdrMode(wantHdr)) hdrActive_ = wantHdr;
                else hdrActive_ = false; // 切换失败留在 SDR，如实降级
            }
            hdrState_.store(hdrActive_ ? 1 : (cfg.hdrOutput ? 2 : 0),
                            std::memory_order_relaxed);
        }
        rcasGpuUs_.store(int64_t(rcas_.pollGpuMs() * 1000.0), std::memory_order_relaxed);

        std::shared_ptr<const xs::capture::RingSpec> spec = ring_->specSnapshot();
        // VSR 重建实验（E5）：scale<100 时渲染链路走 降采样→EASU→原尺寸（原画模式强制关）
        vsrScale_ = enhanceOn ? int(cfg.vsrScale) : 100;
        // 分屏对比：左带宽度（renderInterp 在 Present 前拷原画 B；0=关）
        splitW_ = cfg.splitCompare > 0.001
                    ? std::min(int(spec->width), int(double(spec->width) * cfg.splitCompare))
                    : 0;
        if (spec->epoch != epochOpen_) {
            rebuildForSpec(*spec); // 失败不消费 epoch，下一拍重试
            if (spec->epoch != epochOpen_) {
                ++rebuildFails_;
                if (rebuildFails_ == 5 && emitEvent_)
                    emitEvent_(eventCtx_, "degraded", "present rebuild failed repeatedly");
                return false;
            }
        }

        const bool wantShow = cfg.enabled && !cfg.paused;
        if (!wantShow) {
            if (visible_) {
                setVisible_(false);
                visible_ = false;
                hiddenSince_ = Qpc::now();
                logLine("present11: stop presenting");
                if (counters_)
                    counters_->yieldCount.fetch_add(1, std::memory_order_relaxed);
            }
            if (controlEvent_) WaitForSingleObject(controlEvent_, 50);
            else Sleep(50);
            return false;
        }
        if (!visible_) {
            const double hiddenMs =
                hiddenSince_ > 0 ? Qpc::deltaMs(hiddenSince_, Qpc::now()) : 0.0;
            logLine("present11: resume presenting (hidden %.0f ms%s)", hiddenMs,
                    (resumeResize_ && hiddenMs > 1500.0) ? ", swapchain reset" : "");
            // 实验档 XS_RESUME_RESIZE=1：长时间隐藏后交换链里可能压着 DWM 从未取走的旧帧
            //（窗口隐藏时 DWM 不消费）——恢复前重建后备缓冲，丢掉积压帧
            if (resumeResize_ && hiddenMs > 1500.0) {
                if (resizeSwapchain(bufW_, bufH_)) firstTick_ = true;
            }
            setVisible_(true);
            visible_ = true;
        }
        tearing_ = cfg.allowTearing && tearingSupported_;

        // 内容盘点先行（不耗帧令牌）：令牌协议 = 呈现一张才补一张（DWM 消费上一帧
        // 后发放）。无呈现的令牌消耗会断绝供给 → 永久饿死（实测 presents=1 死锁）。
        drainInbox();
        if (displayTicket_.slot < 0) {
            Sleep(1); // 尚无可显示帧（首帧前/重建后）：不碰令牌
            return false;
        }

        // 路由：以光流印章为准（interpQueryFn 回填）。印章 = 采集线程刚算完流的那一对。
        // 上一拍临时认领的引用先还。
        releaseExtras_();
        InterpQuery q;
        q.epoch = epochOpen_;
        if (composeSubmitFn_ && cfg.interp && prevTicket_.slot >= 0) {
            q.prevSlot = prevTicket_.slot;
            q.curSlot = displayTicket_.slot;
            q.prevGen = prevTicket_.generation;
            q.curGen = displayTicket_.generation;
            interpQFn_(interpQCtx_, q);
        }
        // 路由执行（M3.3）：engine 侧决策（判定位 + 时间轴），本侧只执行。
        // COMPOSE：φ<1 才合成（φ 触顶 = 时间轴走出帧对 = 直通显示 B）。
        //   低延迟外推模式（E4）已按用户要求删除（2026-11-30）。
        // φ 门控：φ≈0 的合成结果就是 A、φ≈1 就是 B——直接显示原帧，不计插帧
        const bool hasLink = q.link || staticOutNt_;
        const float phiMax = 0.98f; // 低延迟外推模式已删除
        // 插帧上限（interpMultiplier）：每帧对最多 N-1 张合成帧（N=2 → 1 张，3 → 2 张）。
        // 0 = 自动不封顶（合成频率本来就受刷新率约束）。帧对身份 = 印章里的 cur 槽位+代际。
        const uint64_t pairKey = (uint64_t(q.curGen) << 32) ^ uint32_t(q.curSlot);
        if (pairKey != capPairKey_) {
            capPairKey_ = pairKey;
            composedThisPair_ = 0;
        }
        const uint32_t capN = cfg.interpMultiplier >= 2 ? uint32_t(cfg.interpMultiplier - 1)
                                                       : 0xFFFFFFFFu;
        const bool capOk = composedThisPair_ < capN;
        // 本拍帧对的两侧都必须有本线程持有的引用（信箱历史里的直接用，没有的按票面临时认领）
        const bool pairOk = (q.usable || q.stale) && ensurePairRefs(q);
        // 晚到帧外推：φ 走出 [0,0.98) 但下一帧还没来（q.late）→ 照常合成（着色器 φ>1 分支）
        const bool inGate = q.phi > 0.02f && (q.phi < phiMax || q.late);
        const bool compose = q.usable && pairOk && q.route == xs::route::kCompose && hasLink
                             && capOk && inGate;
        const bool holdA = q.usable && pairOk
                         && (q.route == xs::route::kHold
                             || (q.route == xs::route::kCompose && q.phi <= 0.02f));
        // 新帧刚进信箱、它的光流还没发布（引擎侧已短暂等过）：保持印章里的当前帧。时间轴此刻在
        // 新帧对的起点上，正确内容就是它。旧实现这一拍把信箱里的新帧直接上屏 = 画面提前一整个
        // 帧间隔，下一拍又跳回来按时间轴合成——2026-11-29 用户反馈"有些地方掉帧很严重"的主因
        //（每来一帧都有几率抖一下，越快越明显；信箱两拍之间跳过一张时整对帧对都在抖）。
        // 新帧等太久（光流停了）才退回原画直通。
        const bool staleHold = q.stale && hasLink && pairOk && newestAgeMs_() < kStaleHoldMs;

        // 帧令牌 = 许可（上一帧已被取走才可提交下一帧）。撕裂呈现下令牌即取即还，
        // 节拍由拍尾的 vblank 等待给出。
        if (firstTick_) {
            firstTick_ = false; // 首帧免等（初始/重建后许可已在 init 等过）
        } else {
            const int64_t tt = Qpc::now();
            const DWORD w = WaitForSingleObject(waitable_, DWORD(2.0 * periodMs_ + 16.0));
            tokenUs_.fetch_add(uint64_t(Qpc::deltaMs(tt, Qpc::now()) * 1000.0),
                               std::memory_order_relaxed);
            if (w != WAIT_OBJECT_0) {
                // 断供：窗口遮挡/停用/挂起——计漏拍让路（看门狗接管隐藏；可见后自愈）
                missed_.fetch_add(1, std::memory_order_relaxed);
                if (counters_)
                    counters_->missedVblanks.fetch_add(1, std::memory_order_relaxed);
                releaseExtras_();
                return false;
            }
            tokens_.fetch_add(1, std::memory_order_relaxed);
        }

        const int64_t trStart = Qpc::now();
        bool ok = false;
        bool composed = false;
        SlotRing::Ticket shown{}; // 本拍实际显示的真实帧（合成拍为空）
        if (holdA) {
            shown = pairA_;
            ok = renderPassthrough(pairA_);
        } else if (compose) {
            ok = renderInterp(q);
            composed = ok;
            // 合成没成（链路代际不符/提交被拒）：链路还在就显示离时间轴最近的那张真实帧（绝不
            // 提前显示还没到时间的 B）；链路没了才是原画直通
            if (!ok) {
                shown = hasLink ? (q.phi >= 0.5f ? pairB_ : pairA_) : displayTicket_;
                ok = renderPassthrough(shown);
            }
        } else if (staleHold) {
            shown = pairB_;
            ok = renderPassthrough(pairB_);
        } else {
            shown = pairOk ? pairB_ : displayTicket_;
            ok = renderPassthrough(shown);
        }
        if (composed) {
            interpFrames_.fetch_add(1, std::memory_order_relaxed);
            ++composedThisPair_;
        }
        if (ok) {
            lastRenderTick_ = Qpc::now();
            const int64_t now = Qpc::now();
            // 画面是否真的变了：合成帧算（同一帧对 φ 没动的"时间轴冻结"拍除外）；真实帧第一次
            // 上屏算，同一张再放一遍不算（重复帧），判成"画面没变"的帧对也不算
            bool fresh = false;
            if (composed) {
                const float dPhi = q.phi > lastPhi_ ? q.phi - lastPhi_ : lastPhi_ - q.phi;
                fresh = !(lastComposed_ && pairKey == lastPairKey_ && dPhi < 0.002f);
            } else if (shown.slot >= 0 && !(q.flags & xs::route::kFlagDup)) {
                const uint64_t key = (uint64_t(shown.generation) << 32) ^ uint64_t(uint32_t(shown.slot));
                fresh = key != lastRealKey_;
                lastRealKey_ = key;
            }
            lastPairKey_ = pairKey;
            lastPhi_ = q.phi;
            lastComposed_ = composed;
            if (counters_) {
                counters_->presentFrames.fetch_add(1, std::memory_order_relaxed);
                counters_->outRate.push(now);               // 上屏拍（= 刷新率，链路健康时恒定）
                if (fresh) counters_->uniqueRate.push(now); // 画面真的变了
                if (composed) counters_->interpRate.push(now);
                if (composed && q.late) counters_->extrapTicks.fetch_add(1, std::memory_order_relaxed);
                if (!composed) {
                    // 没补帧的原因（累计拍数；UI 按区间增量显示）
                    if (staleHold) {
                        counters_->holdTicks.fetch_add(1, std::memory_order_relaxed);
                    } else if (q.usable && q.route == xs::route::kPassthrough && inGate) {
                        counters_->passTicks.fetch_add(1, std::memory_order_relaxed); // 切镜/重复/坑
                    } else if (q.usable && q.route == xs::route::kCompose && inGate) {
                        if (!capOk) counters_->capTicks.fetch_add(1, std::memory_order_relaxed);
                        else if (!hasLink || !pairOk || !ok)
                            counters_->noComposeTicks.fetch_add(1, std::memory_order_relaxed);
                    } else if (q.stale) {
                        counters_->noComposeTicks.fetch_add(1, std::memory_order_relaxed); // 光流没等到
                    }
                }
            }
            if (lastPresentQpc_) lastPresentQpc_->store(now, std::memory_order_relaxed);
            if (freshCb_) freshCb_(freshCtx_, int(bufW_), int(bufH_));
        }
        renderUs_.fetch_add(uint64_t(Qpc::deltaMs(trStart, Qpc::now()) * 1000),
                            std::memory_order_relaxed);
        // 节拍：等到下一个 vblank（令牌已消费 → 必须步进一拍，否则空转）。
        // E1b 实验档（XS_PRESENT_LATE_MS，默认关）：提前等到「下一 vblank 前档位」，
        // 渲染+提交贴着 vblank 尾——DWM 在 vblank 采样最新后备缓冲，晚提交的帧用的
        // 时间轴更新（合成模式实测可省约一个刷新周期的端到端延迟）。
        pace_();
        return ok;
    }

    void destroy()
    {
        if (displayTicket_.slot >= 0 && ring_) {
            ring_->ring().releaseRef(displayTicket_, displayedPresVal_);
            displayTicket_ = SlotRing::Ticket{};
        }
        if (prevTicket_.slot >= 0 && ring_) {
            ring_->ring().releaseRef(prevTicket_, displayedPresVal_);
            prevTicket_ = SlotRing::Ticket{};
        }
        releaseExtras_();
        for (int i = 0; i < SlotRing::kSlots; ++i) safeRelease(slotTex11_[i]);
        safeRelease(backBuffer_);
        safeRelease(markerTex_);
        safeRelease(splitVerifyStg_);
        safeRelease(dumpStg_);
        safeRelease(outTex11_);
        safeRelease(composeFence11_);
        openedLinkGen_ = ~0ull;
        waitable_ = nullptr;
        safeRelease(swapchain_);
        swapchain2_ = nullptr;
        safeRelease(swapchain3_);
        hdr_.destroy();
        safeRelease(captureFence_);
        safeRelease(presFence_);
        if (presFenceHandle_) {
            CloseHandle(presFenceHandle_);
            presFenceHandle_ = nullptr;
        }
        safeRelease(vblankOutput_);
        vblankMon_ = nullptr;
        if (paceTimer_) CloseHandle(paceTimer_);
        paceTimer_ = nullptr;
        if (adapter_) {
            adapter_->Release();
            adapter_ = nullptr;
        }
        safeRelease(ctx4_);
        safeRelease(ctx_);
        safeRelease(device5_);
        safeRelease(device1_);
        safeRelease(device_);
    }

private:
    using SlotRing = xs::SlotRing;

    bool openSharedTextures(const xs::capture::RingSpec& spec)
    {
        if (!device1_) {
            if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&device1_)))) {
                logLine("present11: QI(ID3D11Device1) failed");
                return false;
            }
        }
        for (int i = 0; i < SlotRing::kSlots; ++i) safeRelease(slotTex11_[i]);
        for (int i = 0; i < SlotRing::kSlots; ++i) {
            // D3D11.1 的 NT 句柄打开方法名是 OpenSharedResource1
            const HRESULT hr = device1_->OpenSharedResource1(spec.texHandles[i],
                                                             IID_PPV_ARGS(&slotTex11_[i]));
            if (FAILED(hr)) {
                logLine("present11: OpenSharedResource1(slot %d) failed hr=0x%08lX", i,
                        (unsigned long)hr);
                return false;
            }
        }
        return true;
    }

    void rebuildForSpec(const xs::capture::RingSpec& spec)
    {
        const int64_t t0 = Qpc::now();
        {
            // 覆盖层窗口必须和采集帧一样大：窗口比帧大一圈（例如摆成了整窗矩形而不是可见边框）
            // 画面就会整体偏移——面板挖洞后立刻能看出来（2026-11-29 真机「两层」）
            RECT cr{};
            if (hwnd_ && GetClientRect(hwnd_, &cr)
                && (cr.right != LONG(spec.width) || cr.bottom != LONG(spec.height))) {
                logLine("present11: WARNING overlay window %ldx%ld != capture %ux%u — picture will be offset",
                        cr.right, cr.bottom, spec.width, spec.height);
            }
        }
        // 旧代际帧对引用先还（旧 ticket 此后失效，回收协议不变）
        if (displayTicket_.slot >= 0) {
            ring_->ring().releaseRef(displayTicket_, displayedPresVal_);
            displayTicket_ = SlotRing::Ticket{};
        }
        if (prevTicket_.slot >= 0) {
            ring_->ring().releaseRef(prevTicket_, displayedPresVal_);
            prevTicket_ = SlotRing::Ticket{};
        }
        releaseExtras_();
        if (!openSharedTextures(spec)) return;
        if (!resizeSwapchain(spec.width, spec.height)) return;
        refreshOutputForWindow();
        logLine("present11: rebuilt -> epoch %llu (%ux%u, %.2fms)",
                (unsigned long long)spec.epoch, spec.width, spec.height,
                Qpc::deltaMs(t0, Qpc::now()));
        epochOpen_ = spec.epoch;
        rebuildFails_ = 0;
        firstTick_ = true;
    }

    // 交换链后备缓冲重建（尺寸变化 / 实验档的恢复前复位共用）。
    bool resizeSwapchain(uint32_t w, uint32_t h)
    {
        if (!swapchain_) return true;
        safeRelease(backBuffer_);
        const HRESULT hr = swapchain_->ResizeBuffers(
            0, w, h, DXGI_FORMAT_UNKNOWN,
            DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT
                | (tearingSupported_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0));
        if (FAILED(hr)) {
            logLine("present11: ResizeBuffers failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        if (FAILED(swapchain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer_)))) return false;
        {
            D3D11_TEXTURE2D_DESC bd{};
            backBuffer_->GetDesc(&bd);
            bufW_ = bd.Width;
            bufH_ = bd.Height;
        }
        rcas_.destroy(); // 尺寸变了：SRV 缓存与后备缓冲 UAV 全部随新缓冲重建
        rcas_.init(device_, backBuffer_);
        return true;
        // 影调 temp 由 apply 里的 ensureTemps 自适应尺寸，无需随换链重建
    }

    void drainInbox()
    {
        auto got = ring_->mailbox().take();
        if (!got.isSet) return;
        if (!ring_->ring().ticketValid(got.ticket)) {
            // 过期票（尺寸重建后的旧代际）：信箱不再持有它——归还，否则这个槽永久泄漏
            ring_->ring().dropUnconsumed(got.ticket);
            return;
        }
        if (!ring_->ring().addRef(got.ticket)) return;
        // 帧对引用推进：prev 持引用直到被更旧的 cur 顶替（插帧要同时读两张槽纹理，
        // 引用保证采集不会复用重写；释放携带完成边，回收协议不变）
        if (prevTicket_.slot >= 0) ring_->ring().releaseRef(prevTicket_, displayedPresVal_);
        prevTicket_ = displayTicket_;
        displayTicket_ = got.ticket;
    }

    void syncCapture_()
    {
        if (ctx4_) ctx4_->Wait(captureFence_, ring_->lastSubmitFenceValue());
    }
    void syncCompose_(uint64_t v)
    {
        if (ctx4_) ctx4_->Wait(composeFence11_, v); // GPU 内等 dispatch 完成
    }
    // 信箱里最新一帧进来多久了（ms）。印章落后于它且它已经不"新"了 = 光流停了，不能再等。
    double newestAgeMs_() const
    {
        const int64_t q = ring_ ? ring_->lastSubmitQpc() : 0;
        return q > 0 ? Qpc::deltaMs(q, Qpc::now()) : 1e9;
    }

    // 让本拍帧对的两侧都有本线程持有的引用（pairA_/pairB_）。信箱历史里有的直接用；没有的按票面
    // 临时认领——信箱"只留最新"，两拍之间到了两帧时会跳过一张，印章里的 A 就不在历史里。
    // SlotRing::addRef 是单原子字 CAS，任意线程可调；失败 = 槽已被回收重写（代际不符）。
    bool ensurePairRefs(const InterpQuery& q)
    {
        pairA_ = prevTicket_;
        pairB_ = displayTicket_;
        if (!(pairA_.slot == q.prevSlot && pairA_.generation == q.prevGen)) {
            if (q.prevSlot < 0) return false;
            extraA_ = SlotRing::Ticket{q.prevSlot, q.prevGen, epochOpen_};
            if (!ring_->ring().addRef(extraA_)) {
                extraA_ = SlotRing::Ticket{};
                return false;
            }
            pairA_ = extraA_;
        }
        if (!(pairB_.slot == q.curSlot && pairB_.generation == q.curGen)) {
            if (q.curSlot < 0) return false;
            extraB_ = SlotRing::Ticket{q.curSlot, q.curGen, epochOpen_};
            if (!ring_->ring().addRef(extraB_)) {
                extraB_ = SlotRing::Ticket{};
                releaseExtras_();
                return false;
            }
            pairB_ = extraB_;
        }
        return true;
    }

    // 临时认领的引用在下一拍开头还（完成边 = 用过它的那一拍的呈现围栏值，协议同 prevTicket_）
    void releaseExtras_()
    {
        if (extraA_.slot >= 0) {
            ring_->ring().releaseRef(extraA_, displayedPresVal_);
            extraA_ = SlotRing::Ticket{};
        }
        if (extraB_.slot >= 0) {
            ring_->ring().releaseRef(extraB_, displayedPresVal_);
            extraB_ = SlotRing::Ticket{};
        }
    }

    // 合成拍（M2b）：合成 dispatch（engine_app 回调，采集设备上下文）→ GPU 内等
    // 合成 fence → outTex 拷入后备缓冲 → Present。CPU 全程不回读。
    // 顺序要点：Wait 必须先于 Copy 入队——拷贝不受先入队的等待保护（§6.6 有序语义）。
    // 呈现侧缓存的 outTex/围栏对象按链路句柄换血（只在本线程，拍边界之外无人碰）。
    bool renderInterp(const InterpQuery& q)
    {
        const HANDLE outNt = q.link ? q.link->outTexNt : staticOutNt_;
        const HANDLE fenceNt = q.link ? q.link->fenceNt : staticFenceNt_;
        if (!outNt || !fenceNt) return false;
        const uint64_t linkGen = q.link ? q.link->gen : 0;
        if (openedLinkGen_ != linkGen) {
            safeRelease(outTex11_);
            safeRelease(composeFence11_);
            if (FAILED(device1_->OpenSharedResource1(outNt, IID_PPV_ARGS(&outTex11_)))) {
                logLine("present11: OpenSharedResource1(outTex) failed gle=%lu", GetLastError());
                return false;
            }
            if (FAILED(device5_->OpenSharedFence(fenceNt, IID_PPV_ARGS(&composeFence11_)))) {
                logLine("present11: OpenSharedFence(compose) failed gle=%lu", GetLastError());
                safeRelease(outTex11_);
                return false;
            }
            openedLinkGen_ = linkGen;
        }
        const uint64_t composeVal = composeSubmitFn_(composeSubmitCtx_, q);
        if (!composeVal) {
            throttledLog_("interp: compose submit declined");
            return false; // 引擎侧拒绝（重建中/会话忙）→ 本拍退直通
        }
        syncCompose_(composeVal);
        if (!backBuffer_) return false;
        ID3D11Texture2D* enhanced = vsrScale_ < 100 && vsr_.ready()
                                      ? vsr_.apply(ctx_, outTex11_, vsrScale_)
                                      : outTex11_; // VSR 关时直接用合成输出
        if (toneLevel_ >= 1 && tone_.ready())
            enhanced = tone_.apply(ctx_, enhanced, toneLevel_); // E6 影调（锐化前）
        if (hdrActive_) hdr_.ensureTemp(bufW_, bufH_);
        ID3D11Texture2D* dst = hdrActive_ ? hdr_.temp() : backBuffer_;
        if (sharpenOn_ && rcas_.ready())
            rcas_.apply(ctx_, enhanced, dst, sharpenStops_); // EASU→RCAS（FSR1 顺序）
        else
            ctx_->CopyResource(dst, enhanced);
        if (hdrActive_ && !hdr_.convert(ctx_, dst, backBuffer_)) return false; // SDR→PQ
        // 分屏对比：整帧（增强）入后备缓冲后、Present 前，把原画 B 拷进左带
        if (splitW_ > 0 && pairB_.slot >= 0 && slotTex11_[pairB_.slot]) {
            syncCapture_();
            const D3D11_BOX left{0, 0, 0, UINT(splitW_), bufH_, 1};
            ctx_->CopySubresourceRegion(backBuffer_, 0, 0, 0, 0,
                                        slotTex11_[pairB_.slot], 0, &left);
            if (counters_) {
                counters_->splitTicks.fetch_add(1, std::memory_order_relaxed);
                if (q.late) counters_->splitLateTicks.fetch_add(1, std::memory_order_relaxed);
            }
            splitVerify_(pairB_);
        }
        return present_("interp");
    }

    bool renderPassthrough(const SlotRing::Ticket& t)
    {
        ID3D11Texture2D* tex = t.slot >= 0 ? slotTex11_[t.slot] : nullptr;
        if (!tex || !backBuffer_) return false;
        // 采集围栏等待先于拷贝入队（GPU 内排队；后入队的等待保护不了先入队的拷贝）
        syncCapture_();
        ID3D11Texture2D* enhanced = vsrScale_ < 100 && vsr_.ready()
                                      ? vsr_.apply(ctx_, tex, vsrScale_)
                                      : tex;
        if (toneLevel_ >= 1 && tone_.ready())
            enhanced = tone_.apply(ctx_, enhanced, toneLevel_); // 直通拍同样过影调（观感一致）
        if (hdrActive_) hdr_.ensureTemp(bufW_, bufH_);
        ID3D11Texture2D* dst2 = hdrActive_ ? hdr_.temp() : backBuffer_;
        if (sharpenOn_ && rcas_.ready())
            rcas_.apply(ctx_, enhanced, dst2, sharpenStops_); // 直通路径同样锐化
        else
            ctx_->CopyResource(dst2, enhanced);
        if (hdrActive_ && !hdr_.convert(ctx_, dst2, backBuffer_)) return false;
        // 分屏对比：直通拍同样把原画拷进左带。此前只有合成拍拷——开锐化/超分时，左带在
        // 「直通拍 = 锐化过的整帧」与「合成拍 = 原画」之间逐帧跳（每帧对一次），左半边闪烁。
        if (splitW_ > 0 && slotTex11_[t.slot]) {
            const D3D11_BOX left{0, 0, 0, UINT(splitW_), bufH_, 1};
            ctx_->CopySubresourceRegion(backBuffer_, 0, 0, 0, 0, slotTex11_[t.slot], 0, &left);
            if (counters_)
                counters_->splitTicks.fetch_add(1, std::memory_order_relaxed);
            splitVerify_(t);
        }
        return present_("passthrough");
    }

    // 覆盖层实际呈现帧 → BMP（32 位自底向下；仅 BGRA8 后备缓冲；最多 20 帧）
    void maybeDumpFrame_()
    {
        if (dumpPrefix_.empty() || !backBuffer_) return;
        if (++dumpTick_ < 144) return; // ≈1 秒一次检查/转储（144Hz 节拍）
        dumpTick_ = 0;
        const std::wstring trigger = dumpDir_ + L"\\trigger";
        if (!dumpActive_
            && GetFileAttributesW(trigger.c_str()) != INVALID_FILE_ATTRIBUTES) {
            DeleteFileW(trigger.c_str());
            dumpActive_ = true;
            dumpCount_ = 0;
            logLine("present11: frame dump triggered -> %ls", dumpPrefix_.c_str());
        }
        if (!dumpActive_) return;
        if (dumpCount_ >= 20) { dumpActive_ = false; return; } // 抓满复位：可再次触发
        D3D11_TEXTURE2D_DESC bd{};
        backBuffer_->GetDesc(&bd);
        if (bd.Format != DXGI_FORMAT_B8G8R8A8_UNORM) return; // HDR 后备缓冲不转（诊断用不到）
        if (!dumpStg_) {
            D3D11_TEXTURE2D_DESC d = bd;
            d.Usage = D3D11_USAGE_STAGING;
            d.BindFlags = 0;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            d.MiscFlags = 0;
            if (FAILED(device_->CreateTexture2D(&d, nullptr, &dumpStg_))) return;
        }
        ctx_->CopyResource(dumpStg_, backBuffer_);
        D3D11_MAPPED_SUBRESOURCE m{};
        if (FAILED(ctx_->Map(dumpStg_, 0, D3D11_MAP_READ, 0, &m))) return;
        wchar_t path[MAX_PATH] = {};
        _snwprintf(path, MAX_PATH - 1, L"%ls_%03d.bmp", dumpPrefix_.c_str(),
                   unsigned(++dumpCount_));
        FILE* f = _wfopen(path, L"wb");
        if (f) {
            const UINT w = bd.Width;
            const UINT h = bd.Height;
            const uint32_t rowBytes = w * 4;
            const uint32_t imgBytes = rowBytes * h;
            uint8_t hdr[54] = {};
            hdr[0] = 'B'; hdr[1] = 'M';
            const uint32_t fileSize = 54 + imgBytes;
            std::memcpy(hdr + 2, &fileSize, 4);
            const uint32_t off = 54;
            std::memcpy(hdr + 10, &off, 4);
            const uint32_t ih = 40;
            std::memcpy(hdr + 14, &ih, 4);
            const int32_t iw32 = int32_t(w), ih32 = int32_t(h);
            std::memcpy(hdr + 18, &iw32, 4);
            std::memcpy(hdr + 22, &ih32, 4); // 正高度 = 自底向上，与 D3D 行序一致
            const uint16_t planes = 1, bpp = 32;
            std::memcpy(hdr + 26, &planes, 2);
            std::memcpy(hdr + 28, &bpp, 2);
            std::memcpy(hdr + 34, &imgBytes, 4);
            std::fwrite(hdr, 1, 54, f);
            for (UINT y = h; y-- > 0;) // BMP 正高度 = 自底向上：倒序写行（D3D 第 0 行是顶行）
                std::fwrite(static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch, 1,
                            rowBytes, f);
            std::fclose(f);
            logLine("present11: dumped %u frame(s)", unsigned(dumpCount_));
        }
        ctx_->Unmap(dumpStg_, 0);
    }

    bool present_(const char* who)
    {
        const uint64_t presVal = ++presFenceVal_;
        if (ctx4_) ctx4_->Signal(presFence_, presVal);
        displayedPresVal_ = presVal;

        const UINT flags = tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0;
        const int64_t qBefore = Qpc::now();
        if (probeMarker_) stampMarker_(qBefore);
        const HRESULT hr = swapchain_->Present(0, flags);
        const int64_t qAfter = Qpc::now();
        {
            // 每次成功提交都登记（A/B 两路共用的等待队列；上屏事件到来时按序号出队）
            std::lock_guard<std::mutex> lock(probeMtx_);
            if (probeMarker_ && !probeRecs_.empty()) probeRecs_.back().qAfter = qAfter;
        if (SUCCEEDED(hr)) {
            const int idx = probeMarker_ && !probeRecs_.empty()
                              ? int(probeRecs_.size()) - 1
                              : -1;
            pendingPresents_.push_back(Pending{qBefore, idx, ++presentCallNo_});
            if (pendingPresents_.size() > 64) pendingPresents_.pop_front();
        }
        // Present 结果直方图（XS_TRACE=1 时每 ~2 秒打一行；崩溃时间线的对照数据）
        if (hr == S_OK) ++hrOk_;
        else if (SUCCEEDED(hr)) ++hrOcc_;
        else ++hrOther_;
        if (trace_ && (hrOk_ + hrOcc_ + hrOther_) % 288 == 0)
            logLine("present11: presents ok=%llu soft=%llu failed=%llu missed=%llu",
                    (unsigned long long)hrOk_, (unsigned long long)hrOcc_,
                    (unsigned long long)hrOther_, (unsigned long long)missed_.load(std::memory_order_relaxed));
        }
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            deviceRemoved_ = true;
            logLine("present11: %s device lost hr=0x%08lX", who, (unsigned long)hr);
            return false;
        }
        if (SUCCEEDED(hr)) maybeDumpFrame_();
        if (hr == DXGI_STATUS_OCCLUDED) {
            throttledLog_("present occluded (window covered)");
            return false;
        }
        if (FAILED(hr)) throttledLog_("present failed");
        return SUCCEEDED(hr);
    }

    // ---- 节拍：等到窗口所在显示器的下一个垂直同步沿 ----
    // 撕裂呈现（SyncInterval=0 + ALLOW_TEARING）下帧令牌即取即还，不构成节拍；
    // 不等 vblank 则呈现线程满核空转、GPU 被拷贝/翻转灌满。vblank 输出随窗口
    // 所在显示器走（跨屏/换刷新率自愈）；拿不到输出（虚拟屏/拔出）退到高分辨率定时器。
    // E1b：XS_PRESENT_LATE_MS=N（0< N < 周期）→ 先睡到「vblank 前 N ms」，渲染提交
    // 落在周期尾部。N 过大（错过 DWM 采样）会 +1 周期惩罚——实验档，不做自适应。
    void pace_()
    {
        const HMONITOR mon =
            hwnd_ ? MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST) : nullptr;
        if (mon != vblankMon_) refreshOutputForWindow();
        if (lateMs_ > 0.0 && lateMs_ < periodMs_ && vblankOutput_) {
            // 相位对齐睡眠：上次 vblank 时刻 + (周期 − lateMs)
            const int64_t lastV = lastVblankQpc_.load(std::memory_order_relaxed);
            if (lastV > 0) {
                const double tpm = Qpc::ticksPerMs();
                const double sinceV = double(Qpc::now() - lastV) / tpm;
                double waitMs = periodMs_ - lateMs_ - sinceV;
                if (waitMs > 0.5) highResSleep(waitMs);
            }
        }
        if (vblankOutput_ && SUCCEEDED(vblankOutput_->WaitForVBlank())) {
            lastVblankQpc_.store(Qpc::now(), std::memory_order_relaxed);
            if (probeMarker_) {
                std::lock_guard<std::mutex> lock(probeMtx_);
                if (vblankLog_.size() < 4000) vblankLog_.push_back(Qpc::now());
            }
            pollDisplayLatency_(); // vblank 沿后统计刚刷新：上屏事件此刻可见
            return;
        }
        if (vblankOutput_) { // 输出失效（拔出/模式切换）：下次重新解析
            safeRelease(vblankOutput_);
            vblankMon_ = nullptr;
        }
        highResSleep(periodMs_);
        pollDisplayLatency_(); // 定时器路径同样轮询（无 vblank 输出时保持可用）
    }

    void refreshOutputForWindow()
    {
        const HMONITOR mon =
            hwnd_ ? MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST) : nullptr;
        IDXGIOutput* found = nullptr;
        if (adapter_ && mon) {
            IDXGIOutput* o = nullptr;
            for (UINT i = 0; adapter_->EnumOutputs(i, &o) != DXGI_ERROR_NOT_FOUND; ++i) {
                DXGI_OUTPUT_DESC d{};
                const bool hit = SUCCEEDED(o->GetDesc(&d)) && d.Monitor == mon;
                if (hit) {
                    found = o;
                    break;
                }
                o->Release();
            }
        }
        safeRelease(vblankOutput_);
        vblankOutput_ = found;
        vblankMon_ = found ? mon : nullptr;
        // 桌面 HDR 状态（HDR-M1）：显示器的高级色（HDR）在 Windows 里是否开着。
        // 开关（cfg.hdrOutput）由用户握着；这里只如实报告"当前能不能"。
        hdrDesktopOn_ = desktopHdrEnabled_(mon);
        refreshHz_ = queryRefreshHz();
        periodMs_ = refreshHz_ > 1.0 ? 1000.0 / refreshHz_ : 16.0;
    }

    static HANDLE createHighResTimer()
    {
        // 高分辨率标志属于**创建**（CreateWaitableTimerEx）；SetWaitableTimerEx 的第 7 参
        // 是 TolerableDelay（毫秒容差），不是标志位——旧代码把两者混了。
        HANDLE t = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                          TIMER_ALL_ACCESS);
        if (!t) t = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        return t;
    }

    void highResSleep(double ms)
    {
        if (!paceTimer_ || ms <= 0.0) return;
        LARGE_INTEGER due{};
        due.QuadPart = -LONGLONG(ms * 10000.0);
        if (SetWaitableTimer(paceTimer_, &due, 0, nullptr, nullptr, FALSE))
            WaitForSingleObject(paceTimer_, DWORD(ms + 50.0));
        else
            Sleep(DWORD(ms) + 1);
    }

    // 窗口所在显示器的高级色（HDR）是否在 Windows 里开启。
    // HMONITOR → szDevice →（QueryDisplayConfig 活动路径的源设备名匹配）→ 目标 advancedColor。
    // mingw 的 DXGI 头缺 IDXGIOutput6::GetDXGIOutputDesc1，走 DisplayConfig 是完整的。
    static bool desktopHdrEnabled_(HMONITOR mon)
    {
        if (!mon) return false;
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(mon, &mi)) return false;
        const UINT32 QDC_ONLY_ACTIVE = 1;
        UINT32 nPaths = 0, nModes = 0;
        if (FAILED(GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE, &nPaths, &nModes))) return false;
        std::vector<DISPLAYCONFIG_PATH_INFO> paths(nPaths);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(nModes);
        if (FAILED(QueryDisplayConfig(QDC_ONLY_ACTIVE, &nPaths, paths.data(), &nModes,
                                      modes.data(), nullptr)))
            return false;
        for (UINT32 i = 0; i < nPaths; ++i) {
            DISPLAYCONFIG_SOURCE_DEVICE_NAME src{};
            src.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
            src.header.size = sizeof(src);
            src.header.adapterId = paths[i].sourceInfo.adapterId;
            src.header.id = paths[i].sourceInfo.id;
            if (FAILED(DisplayConfigGetDeviceInfo(&src.header))) continue;
            if (wcscmp(src.viewGdiDeviceName, mi.szDevice) != 0) continue;
            DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO ac{};
            ac.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
            ac.header.size = sizeof(ac);
            ac.header.adapterId = paths[i].targetInfo.adapterId;
            ac.header.id = paths[i].targetInfo.id;
            if (SUCCEEDED(DisplayConfigGetDeviceInfo(&ac.header))) {
                return ac.advancedColorEnabled != 0;
            }
        }
        return false;
    }

    // HDR/SDR 呈现切换（呈现线程；开关翻转时调一次）：重建后备缓冲到目标格式 +
    // 设色彩空间。失败 = 留在当前格式，hdrActive_ 不翻转。
    bool applyHdrMode(bool hdr)
    {
        if (hdr && !hdr_.ready()) {
            // HDR pass 初始化失败（如 CS 建不出来）：动交换链之前就拒绝，如实留在 SDR，
            // 上层 hdrActive_ 保持 false（2026-12-09：此前从未 init，激活即空指针崩溃）
            logLine("present11: HDR pass 未就绪，留在 SDR");
            return false;
        }
        const DXGI_FORMAT fmt = hdr ? DXGI_FORMAT_R10G10B10A2_UNORM
                                    : DXGI_FORMAT_B8G8R8A8_UNORM;
        safeRelease(backBuffer_);
        const HRESULT hr = swapchain_->ResizeBuffers(
            0, bufW_, bufH_, fmt,
            DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT
                | (tearingSupported_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0));
        if (FAILED(hr)) {
            logLine("present11: HDR ResizeBuffers(%s) failed hr=0x%08lX",
                    hdr ? "R10" : "BGRA8", (unsigned long)hr);
            return false;
        }
        if (FAILED(swapchain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer_)))) return false;
        {
            D3D11_TEXTURE2D_DESC bd{};
            backBuffer_->GetDesc(&bd);
            bufW_ = bd.Width;
            bufH_ = bd.Height;
        }
        if (!swapchain3_) swapchain_->QueryInterface(IID_PPV_ARGS(&swapchain3_));
        if (swapchain3_) {
            const DXGI_COLOR_SPACE_TYPE cs = static_cast<DXGI_COLOR_SPACE_TYPE>(
                hdr ? DXGI_COLOR_SPACE_RGB_FULL_G2084_P2020
                    : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709); // mingw 枚举无值，int 常量显式转
            if (FAILED(swapchain3_->SetColorSpace1(cs)))
                logLine("present11: SetColorSpace1(%s) failed", hdr ? "PQ" : "sRGB");
        }
        rcas_.destroy(); // SRV/UAV 缓存随新后备缓冲重建
        rcas_.init(device_, backBuffer_);
        hdr_.ensureTemp(bufW_, bufH_);
        firstTick_ = true;
        logLine("present11: HDR 输出 %s（桌面 HDR=%d）", hdr ? "ON (PQ)" : "OFF (sRGB)",
                int(hdrDesktopOn_));
        return true;
    }

    double queryRefreshHz()
    {
        const HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)
                && dm.dmDisplayFrequency > 1) {
                return double(dm.dmDisplayFrequency);
            }
        }
        DWM_TIMING_INFO ti{};
        ti.cbSize = sizeof(ti);
        if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) && ti.rateRefresh.uiDenominator) {
            return double(ti.rateRefresh.uiNumerator) / double(ti.rateRefresh.uiDenominator);
        }
        return 60.0;
    }

    void setVisible_(bool v)
    {
        if (visCb_) visCb_(visCtx_, v);
        else if (hwnd_) ShowWindow(hwnd_, v ? SW_SHOWNOACTIVATE : SW_HIDE);
    }

    // 渲染失败原因节流日志（2s 一条，防日志风暴）
    void throttledLog_(const char* msg)
    {
        const int64_t now = GetTickCount64();
        if (now - lastDiagMs_ > 2000) {
            lastDiagMs_ = now;
            logLine("present11: %s (interp=%llu)", msg,
                    (unsigned long long)interpFrames_.load(std::memory_order_relaxed));
        }
    }

    HWND hwnd_ = nullptr;
    telemetry::Counters* counters_ = nullptr;
    xs::capture::SharedRing* ring_ = nullptr;
    std::atomic<int64_t>* lastPresentQpc_ = nullptr;
    HANDLE controlEvent_ = nullptr;
    void (*visCb_)(void*, bool) = nullptr;
    void* visCtx_ = nullptr;
    void (*freshCb_)(void*, int, int) = nullptr;
    void* freshCtx_ = nullptr;
    void (*emitEvent_)(void*, const char*, const char*) = nullptr;
    void* eventCtx_ = nullptr;
    int rebuildFails_ = 0;

    ID3D11Device* device_ = nullptr;
    ID3D11Device1* device1_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    ID3D11Device5* device5_ = nullptr;
    ID3D11DeviceContext4* ctx4_ = nullptr;
    ID3D11Fence* captureFence_ = nullptr;
    ID3D11Fence* presFence_ = nullptr;
    uint64_t presFenceVal_ = 0;
    uint64_t displayedPresVal_ = 0;
    IDXGIAdapter1* adapter_ = nullptr; // vblank 输出枚举用（跨屏自愈）
    IDXGISwapChain1* swapchain_ = nullptr;
    IDXGISwapChain2* swapchain2_ = nullptr; // 同一对象（改帧延迟用）
    ID3D11Texture2D* backBuffer_ = nullptr;
    ID3D11Texture2D* slotTex11_[SlotRing::kSlots] = {};
    HANDLE waitable_ = nullptr;
    IDXGIOutput* vblankOutput_ = nullptr; // 节拍源：窗口所在显示器的输出
    HMONITOR vblankMon_ = nullptr;
    HANDLE paceTimer_ = nullptr; // vblank 不可用时的退路
    double refreshHz_ = 0.0;
    double periodMs_ = 16.0;
    bool tearingSupported_ = false;
    bool tearing_ = false;
    uint64_t epochOpen_ = 0;
    SlotRing::Ticket displayTicket_{};
    SlotRing::Ticket prevTicket_{}; // 插帧前帧（持引用）
    bool firstTick_ = true; // 首帧节奏标志（重建后首拍免等令牌）
    bool deviceRemoved_ = false;
    bool visible_ = false;
    int64_t hiddenSince_ = 0;    // 转为隐藏的时刻（恢复呈现时算隐藏了多久）
    bool resumeResize_ = false;  // 实验档 XS_RESUME_RESIZE=1（见 tick 的恢复分支）
    bool trace_ = false;         // XS_TRACE=1：Present 结果直方图
    uint64_t hrOk_ = 0, hrOcc_ = 0, hrOther_ = 0; // Present 结果计数（只归呈现线程）
    HANDLE presFenceHandle_ = nullptr;
    // 合成链路缓存（按链路实例号换血；openedLinkGen_ 标识当前打开的是哪一条）
    ID3D11Texture2D* outTex11_ = nullptr;
    ID3D11Fence* composeFence11_ = nullptr;
    uint64_t openedLinkGen_ = ~0ull;
    HANDLE staticOutNt_ = nullptr; // hw-test 台架用静态链路
    HANDLE staticFenceNt_ = nullptr;
    InterpQueryFn interpQFn_ = nullptr;
    void* interpQCtx_ = nullptr;
    ComposeSubmitFn composeSubmitFn_ = nullptr;
    void* composeSubmitCtx_ = nullptr;
    std::atomic<uint64_t> interpFrames_{0};
    std::atomic<uint64_t> tokenUs_{0}, renderUs_{0}, missed_{0}, tokens_{0};
    // RCAS 锐化（E3）：配置逐拍读入，apply 用
    bool sharpenOn_ = false;
    float sharpenStops_ = 0.5f;
    RcasPass rcas_;
    std::atomic<int64_t> rcasGpuUs_{0}; // 锐化 GPU 耗时（微秒定点；呈现线程写、遥测读）
    // E1b 晚提交实验档
    double lateMs_ = 0.0;
    std::atomic<int64_t> lastVblankQpc_{0};
    // 插帧上限计数（每帧对）
    uint64_t capPairKey_ = ~0ull;
    uint32_t composedThisPair_ = 0;
    // 本拍帧对（两侧都持引用）+ 临时认领的那一侧 + "画面是否真的变了"的记账
    SlotRing::Ticket pairA_{}, pairB_{}, extraA_{}, extraB_{};
    uint64_t lastRealKey_ = ~0ull, lastPairKey_ = ~0ull;
    float lastPhi_ = 0.0f;
    bool lastComposed_ = false;
    // 印章落后于最新帧时最多保持这么久；超过 = 光流停了，退回原画直通
    static constexpr double kStaleHoldMs = 6.0;
    // 分屏对比（renderInterp 在 Present 前用）
    int splitW_ = 0;
    UINT bufW_ = 0;
    UINT bufH_ = 0;
    // VSR 重建实验（E5）
    int vsrScale_ = 100;
    VsrPass vsr_;
    // 影调增强（E6）：对比/饱和/高光，默认关
    int toneLevel_ = 0;
    TonePass tone_;
    // 覆盖层帧转储（XS_DUMP_FRAME；诊断用）
    std::wstring dumpDir_;
    std::wstring dumpPrefix_;
    bool dumpActive_ = false; // 触发文件已消费，正在转储
    ID3D11Texture2D* dumpStg_ = nullptr;
    uint32_t dumpTick_ = 0;
    uint32_t dumpCount_ = 0;
    // 对比原画的像素级自验证（XS_SPLIT_VERIFY=1 才启用；诊断用，默认零开销）
    bool splitVerifyOn_ = false;
    ID3D11Texture2D* splitVerifyStg_ = nullptr;
    UINT splitVerifyW_ = 0, splitVerifyH_ = 0;
    uint64_t splitVerifyCount_ = 0;

    static bool splitVerifyEnv_()
    {
        wchar_t v[8] = {};
        return GetEnvironmentVariableW(L"XS_SPLIT_VERIFY", v, 8) == 1 && v[0] == L'1';
    }

    // 左带逐字节 vs 原画 B 槽左带（拷贝后各读一次 staging 对比）。只归呈现线程。
    void splitVerify_(const SlotRing::Ticket& b)
    {
        if (!splitVerifyOn_ || splitW_ <= 0 || !backBuffer_ || b.slot < 0
            || !slotTex11_[b.slot])
            return;
        if (++splitVerifyCount_ % 90 != 1) return; // 每 90 次拷贝验一次
        if (!splitVerifyStg_ || splitVerifyW_ != UINT(splitW_) || splitVerifyH_ != bufH_) {
            safeRelease(splitVerifyStg_);
            D3D11_TEXTURE2D_DESC d{};
            d.Width = UINT(splitW_);
            d.Height = bufH_;
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_STAGING;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(device_->CreateTexture2D(&d, nullptr, &splitVerifyStg_))) {
                splitVerifyOn_ = false;
                return;
            }
            splitVerifyW_ = splitW_;
            splitVerifyH_ = bufH_;
        }
        const D3D11_BOX left{0, 0, 0, UINT(splitW_), bufH_, 1};
        uint8_t bandA[8] = {}, bandB[8] = {};
        int diffs = 0, samples = 0;
        for (int round = 0; round < 2; ++round) {
            ID3D11Texture2D* from = round == 0 ? backBuffer_ : slotTex11_[b.slot];
            ctx_->CopySubresourceRegion(splitVerifyStg_, 0, 0, 0, 0, from, 0, &left);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(ctx_->Map(splitVerifyStg_, 0, D3D11_MAP_READ, 0, &m))) return;
            for (UINT y = 0; y < bufH_; y += 16) {
                const uint8_t* row = static_cast<const uint8_t*>(m.pData) + y * m.RowPitch;
                for (UINT x = 0; x < UINT(splitW_); x += 16) {
                    const uint8_t* q = row + x * 4;
                    if (round == 0) {
                        bandA[0] = q[0]; bandA[1] = q[1]; bandA[2] = q[2];
                    } else {
                        bandB[0] = q[0]; bandB[1] = q[1]; bandB[2] = q[2];
                        if (std::abs(int(bandA[0]) - int(bandB[0]))
                                + std::abs(int(bandA[1]) - int(bandB[1]))
                                + std::abs(int(bandA[2]) - int(bandB[2]))
                            > 12)
                            ++diffs;
                        ++samples;
                    }
                }
            }
            ctx_->Unmap(splitVerifyStg_, 0);
        }
        logLine("split verify: 采样点 %d，与原画不一致 %d（外推拍内容≠B 属正常）", samples, diffs);
    }
    // HDR 输出（HDR-M1）：桌面在 HDR 模式 + 用户开关都成立才激活
    bool hdrDesktopOn_ = false;
    bool hdrActive_ = false;
    IDXGISwapChain3* swapchain3_ = nullptr;
    HdrPass hdr_;
    std::atomic<int> hdrState_{0}; // 遥测镜像（呈现线程写、遥测线程读）
public:
    int hdrState() const { return hdrState_.load(std::memory_order_relaxed); }
private:
    int64_t lastRenderTick_ = 0;
    int64_t lastDiagMs_ = 0;
    // 上屏延迟实测探针状态
    bool probeMarker_ = false;
    ID3D11Texture2D* markerTex_ = nullptr;
    uint32_t probeSeq_ = 0;
    mutable std::mutex probeMtx_;
    std::vector<ProbeRec> probeRecs_;
    std::vector<int64_t> vblankLog_;
    // A 路径（GetFrameStatistics）状态；presentCallNo_/pendingPresents_ 与 B 路共用
    struct Pending {
        int64_t qBefore; // Present 调用前时刻
        int index;       // probeRecs_ 下标（条码关时 -1）
        int64_t callNo;  // 我们的提交序号（1 起）
    };
    int64_t presentCallNo_ = 0;
    UINT lastSeenPresentCount_ = 0;
    std::deque<Pending> pendingPresents_;
    static constexpr size_t kDeltaSamples = 400;
    std::vector<double> deltaSamples_;
    std::atomic<double> deltaP50Ms_{0.0}, deltaP95Ms_{0.0};
    std::atomic<uint64_t> frameStatsOk_{0}, frameStatsFail_{0}, frameStatFuture_{0}, frameStatStale_{0};
    uint64_t displaySamples_ = 0;
    uint64_t fsPolls_ = 0;
};

} // namespace xs::present
