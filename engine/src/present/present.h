// 直通呈现引擎（M1.5，§6.3）：
//   D3D12 呈现设备 + flip-model swapchain（waitable，SetMaximumFrameLatency(1)）。
//   每拍 WaitForMultipleObjects({swapchain waitable, 节拍定时器})，超时 = 一个刷新周期；
//   waitable 是许可、节拍是参考（都就绪才开拍）。
//   每拍：排 inbox 保最新帧 → 拷"最新帧"到 back buffer → Present → 记 lastPresentQpc。
//   CPU 侧绝不回读、绝不阻塞等围栏（§6.2）；GPU 侧同步用 queue->Wait（命令，非 CPU 等待）。
#pragma once

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <dxgi1_5.h>
#include <dwmapi.h>
#include <avrt.h>

#include <algorithm>
#include <atomic>

#include "../capture/shared_ring.h"
#include "../common/com.h"
#include "../common/log.h"
#include "../common/mmcss.h"
#include "../common/qpc.h"
#include "../protocol/config.h"
#include "../telemetry/telemetry.h"

namespace xs::present {

class PresentEngine {
public:
    ~PresentEngine() { destroy(); }

    // 呈现线程启动前调用一次。adapter = 目标显示器所在适配器。
    bool init(HWND hwnd, const xs::capture::RingSpec& spec, IDXGIAdapter1* adapter,
              telemetry::Counters* counters)
    {
        hwnd_ = hwnd;
        counters_ = counters;

        HRESULT hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device12_));
        if (FAILED(hr)) {
            logLine("present: D3D12CreateDevice failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        hr = device12_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_));
        if (FAILED(hr)) return false;

        // 采集侧 D3D11 共享 fence → D3D12 打开（M1.2 桥）
        if (FAILED(device12_->OpenSharedHandle(spec.fenceHandle, IID_PPV_ARGS(&captureFence12_)))) {
            logLine("present: OpenSharedHandle(capture fence) failed gle=%lu", GetLastError());
            return false;
        }
        // 呈现 fence：共享给采集侧（回收者=采集线程轮询它的完成值，不阻塞）
        if (FAILED(device12_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&presFence12_))))
            return false;
        if (FAILED(device12_->CreateSharedHandle(presFence12_, nullptr, GENERIC_ALL, nullptr,
                                                 &presFenceHandle_))) {
            logLine("present: presFence CreateSharedHandle failed gle=%lu", GetLastError());
            return false;
        }

        if (!openSharedTextures(spec)) return false;
        epochOpen_ = spec.epoch;

        // swapchain：flip + waitable + 撕裂探测
        DXGI_SWAP_CHAIN_DESC1 sd{};
        sd.Width = spec.width;
        sd.Height = spec.height;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 3;
        sd.Scaling = DXGI_SCALING_NONE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; // 主流 flip 模式（probeE 实测与 SEQUENTIAL 无差）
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
        hr = factory2->CreateSwapChainForHwnd(queue_, hwnd_, &sd, nullptr, nullptr, &swapchain_);
        factory2->Release();
        if (FAILED(hr)) {
            logLine("present: CreateSwapChainForHwnd failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        IDXGISwapChain2* sc2 = nullptr;
        if (SUCCEEDED(swapchain_->QueryInterface(IID_PPV_ARGS(&sc2)))) {
            sc2->SetMaximumFrameLatency(1);
            waitable_ = sc2->GetFrameLatencyWaitableObject();
            refreshHz_ = queryRefreshHz();
            sc2->Release();
            // 官方样板要求：创建后立即等一次，消费初始许可。
            // 跳过它 → 最大帧延迟 1 被初始帧占用 → waitable 永不再信号（hw-test 抓到过）。
            WaitForSingleObject(waitable_, 1000);
        }
        hr = swapchain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer_));
        if (FAILED(hr)) return false;

        hr = device12_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                               IID_PPV_ARGS(&alloc_));
        if (FAILED(hr)) return false;
        hr = device12_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc_, nullptr,
                                          IID_PPV_ARGS(&list_));
        if (FAILED(hr)) return false;
        list_->Close();

        beatTimer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        if (!beatTimer_) return false;
        armBeat();
        const HMONITOR mon = MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        wchar_t dev[64] = L"?";
        if (GetMonitorInfoW(mon, &mi)) lstrcpynW(dev, mi.szDevice, 64);
        logLine("present: init refreshHz=%.1f monitor=%ls tearing=%d", refreshHz_, dev,
                int(tearingSupported_));
        return true;
    }

    double refreshHz() const { return refreshHz_; }
    HANDLE presFenceHandle() const { return presFenceHandle_; }
    bool deviceRemoved() const { return deviceRemoved_; }
    void clearDeviceRemoved() { deviceRemoved_ = false; }
    void setControlEvent(HANDLE ev) { controlEvent_ = ev; }
    void setLastPresentQpc(std::atomic<int64_t>* qpc) { lastPresentQpc_ = qpc; }
    void setRing(capture::SharedRing* r) { ring_ = r; }
    // 覆盖层显隐与事件上报回调（审阅门 P2-15：不跨线程直调 ShowWindow）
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

    // 呈现线程每拍调用（让路的睡眠也在本函数内，不空转）。返回 false = 本拍未呈现。
    bool tick(const xs::protocol::Config& cfg)
    {
        if (!ring_) return false;

        // 采集侧尺寸重建（epoch 变化）→ 重开纹理 + 重设 swapchain
        std::shared_ptr<const xs::capture::RingSpec> spec = ring_->specSnapshot();
        if (spec->epoch != epochOpen_) {
            rebuildForSpec(*spec); // 失败不消费 epoch，下一拍重试（审阅门 P1-2）
            if (spec->epoch != epochOpen_) {
                ++rebuildFails_;
                if (rebuildFails_ == 5 && emitEvent_) {
                    emitEvent_(eventCtx_, "degraded", "present rebuild failed repeatedly");
                }
                return false;
            }
        }

        const bool wantShow = cfg.enabled && !cfg.paused;
        if (!wantShow) {
            // 让路/暂停（§6.9 语义写死）：隐藏覆盖层，睡眠等控制事件，不空转
            if (visible_) {
                setVisible_(false);
                visible_ = false;
                if (counters_)
                    counters_->yieldCount.fetch_add(1, std::memory_order_relaxed);
            }
            WaitForSingleObject(controlEvent_ ? controlEvent_ : beatTimer_, 50);
            return false;
        }
        if (!visible_) {
            setVisible_(true);
            visible_ = true;
        }
        tearing_ = cfg.allowTearing && tearingSupported_;

        // 三句柄等待（§6.2 允许的阻塞点全部在此）。
        // 首拍例外：waitable 初始不信号，必须先裸 Present 一次进入帧节奏。
        const int64_t wakeStart = Qpc::now();
        HANDLE hs[2] = {waitable_, beatTimer_};
        const DWORD periodMs =
            DWORD(refreshHz_ > 1.0 ? std::max(1.0, 1000.0 / refreshHz_) : 16.0);
        const DWORD w = firstTick_
            ? WAIT_OBJECT_0 // 首拍不等 waitable（它初始不信号），直接渲染进去
            : WaitForMultipleObjects(2, hs, TRUE, periodMs);
        firstTick_ = false;
        if (w == WAIT_TIMEOUT) {
            // waitable 未给许可（被遮挡/最小化）：维持节拍，错拍计数（§6.8）
            if (counters_)
                counters_->missedVblanks.fetch_add(1, std::memory_order_relaxed);
            armBeat();
            return false;
        }
        if (counters_) {
            const double waited = Qpc::deltaMs(wakeStart, Qpc::now());
            counters_->wakeJitterUs.store(int64_t(waited * 1000.0), std::memory_order_relaxed);
        }
        armBeat();

        drainInbox();
        if (displayTicket_.slot < 0) return false;
        const bool ok = renderPassthrough(displayTicket_);
        if (ok) {
            const int64_t now = Qpc::now();
            if (counters_) {
                counters_->presentFrames.fetch_add(1, std::memory_order_relaxed);
                counters_->outRate.push(now);
            }
            if (lastPresentQpc_) lastPresentQpc_->store(now, std::memory_order_relaxed);
        }
        return ok;
    }

    void destroy()
    {
        if (displayTicket_.slot >= 0 && ring_) {
            ring_->ring().releaseRef(displayTicket_, displayedPresVal_);
            displayTicket_ = SlotRing::Ticket{};
        }
        for (int i = 0; i < SlotRing::kSlots; ++i) safeRelease(slotTex12_[i]);
        safeRelease(backBuffer_);
        waitable_ = nullptr; // 归 DXGI 所有
        safeRelease(swapchain_);
        safeRelease(list_);
        safeRelease(alloc_);
        safeRelease(captureFence12_);
        safeRelease(presFence12_);
        if (presFenceHandle_) {
            CloseHandle(presFenceHandle_);
            presFenceHandle_ = nullptr;
        }
        safeRelease(queue_);
        safeRelease(device12_);
        if (beatTimer_) CloseHandle(beatTimer_);
        beatTimer_ = nullptr;
    }

private:
    using SlotRing = xs::SlotRing;

    bool openSharedTextures(const xs::capture::RingSpec& spec)
    {
        for (int i = 0; i < SlotRing::kSlots; ++i) safeRelease(slotTex12_[i]);
        for (int i = 0; i < SlotRing::kSlots; ++i) {
            const HRESULT hr = device12_->OpenSharedHandle(spec.texHandles[i],
                                                           IID_PPV_ARGS(&slotTex12_[i]));
            if (FAILED(hr)) {
                logLine("present: OpenSharedHandle(slot %d) failed gle=%lu", i, GetLastError());
                return false;
            }
        }
        return true;
    }

    void rebuildForSpec(const xs::capture::RingSpec& spec)
    {
        logLine("present: 重建（epoch -> %llu，%ux%u）", (unsigned long long)spec.epoch,
                spec.width, spec.height);
        if (displayTicket_.slot >= 0) {
            ring_->ring().releaseRef(displayTicket_, displayedPresVal_);
            displayTicket_ = SlotRing::Ticket{};
        }
        // 任一步失败：不消费 epoch（下一拍重试），旧状态保持（审阅门 P1-2）
        if (!openSharedTextures(spec)) return;
        if (swapchain_) {
            safeRelease(backBuffer_);
            const HRESULT hr = swapchain_->ResizeBuffers(
                0, spec.width, spec.height, DXGI_FORMAT_UNKNOWN,
                DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT
                    | (tearingSupported_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0));
            if (FAILED(hr)) {
                logLine("present: ResizeBuffers failed hr=0x%08lX", (unsigned long)hr);
                return;
            }
            if (FAILED(swapchain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer_)))) return;
        }
        epochOpen_ = spec.epoch;
        rebuildFails_ = 0;
        firstTick_ = true; // swapchain 重建后同样先裸 Present 进节奏
    }

    void drainInbox()
    {
        // 取信箱最新帧：被替换的旧显示帧挂"它最后渲染的围栏值"释放——它的最后一次
        // GPU 读必须完成才能复写（§6.4 GPU 完成边）。信箱换出的旧票从未被认领，
        // 由采集线程 dropUnconsumed 处理（refs==0 硬保证，信箱协议）。
        auto got = ring_->mailbox().take();
        if (!got.isSet) return;
        if (!ring_->ring().ticketValid(got.ticket)) return;
        if (!ring_->ring().addRef(got.ticket)) return;
        if (displayTicket_.slot >= 0)
            ring_->ring().releaseRef(displayTicket_, displayedPresVal_);
        displayTicket_ = got.ticket;
    }

    bool renderPassthrough(const SlotRing::Ticket& t)
    {
        ID3D12Resource* tex = slotTex12_[t.slot];
        if (!tex || !backBuffer_) return false;

        HRESULT hr = alloc_->Reset();
        if (FAILED(hr)) return false;
        hr = list_->Reset(alloc_, nullptr);
        if (FAILED(hr)) return false;

        // 共享纹理（D3D11 NTHANDLE 打开）不做状态转换——保持 COMMON 直读；
        // 对它 transition 在 NVIDIA 上会挂 GPU → TDR → DEVICE_REMOVED（hw-test 抓到过）。
        D3D12_RESOURCE_BARRIER b[2];
        b[0] = transition(backBuffer_, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        list_->ResourceBarrier(1, b);
        list_->CopyResource(backBuffer_, tex);
        b[0] = transition(backBuffer_, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        list_->ResourceBarrier(1, b);
        list_->Close();

        // GPU 侧等采集写完成（呈现队列内的命令；CPU 不等待）
        queue_->Wait(captureFence12_, ring_->lastSubmitFenceValue());
        queue_->ExecuteCommandLists(1, reinterpret_cast<ID3D12CommandList* const*>(&list_));

        // 本轮呈现围栏值：旧显示帧（若被替换）挂此值交给回收者（完成边回收）
        const uint64_t presVal = ++presFenceVal_;
        queue_->Signal(presFence12_, presVal);
        displayedPresVal_ = presVal; // displayTicket_ 的最后一次读到此边为止

        // §6.3：Present(0, tearing ? ALLOW_TEARING : 0)——flip 下无 tearing 标志的
        // interval 0 不撕裂，由 waitable+MFL=1 节流；interval 1 平白多一拍延迟（审阅门 P1-4）。
        hr = swapchain_->Present(0, tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0);
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            deviceRemoved_ = true;
            const HRESULT reason = device12_->GetDeviceRemovedReason();
            logLine("present: 设备移除 reason=0x%08lX，走重建路径（§6.9）", (unsigned long)reason);
            return false;
        }
        if (hr == DXGI_STATUS_OCCLUDED) return false;
        return SUCCEEDED(hr);
    }

    static D3D12_RESOURCE_BARRIER transition(ID3D12Resource* res, D3D12_RESOURCE_STATES from,
                                             D3D12_RESOURCE_STATES to)
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.StateBefore = from;
        b.Transition.StateAfter = to;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        return b;
    }

    void armBeat()
    {
        if (!beatTimer_ || refreshHz_ <= 1.0) return;
        LARGE_INTEGER due{};
        due.QuadPart = -int64_t(1e7 / refreshHz_); // 相对时间，100ns 单位
        SetWaitableTimer(beatTimer_, &due, 0, nullptr, nullptr, FALSE);
    }

    double queryRefreshHz()
    {
        // 混合刷新率多屏下 DWM 全局值会错——按覆盖层所在显示器的当前模式取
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
        return 60.0; // 探测失败兜底；M2a 按刷新率实测替换
    }

    HWND hwnd_ = nullptr;
    telemetry::Counters* counters_ = nullptr;
    xs::capture::SharedRing* ring_ = nullptr;
    std::atomic<int64_t>* lastPresentQpc_ = nullptr;
    HANDLE controlEvent_ = nullptr;
    void (*visCb_)(void*, bool) = nullptr;
    void* visCtx_ = nullptr;
    void (*emitEvent_)(void*, const char*, const char*) = nullptr;
    void* eventCtx_ = nullptr;
    int rebuildFails_ = 0;

    void setVisible_(bool v)
    {
        if (visCb_) visCb_(visCtx_, v);
        else if (hwnd_) ShowWindow(hwnd_, v ? SW_SHOWNOACTIVATE : SW_HIDE);
    }

    ID3D12Device* device12_ = nullptr;
    ID3D12CommandQueue* queue_ = nullptr;
    ID3D12CommandAllocator* alloc_ = nullptr;
    ID3D12GraphicsCommandList* list_ = nullptr;
    ID3D12Fence* captureFence12_ = nullptr;
    ID3D12Fence* presFence12_ = nullptr;
    uint64_t presFenceVal_ = 0;
    uint64_t displayedPresVal_ = 0;
    bool firstTick_ = true;
    bool deviceRemoved_ = false;
    HANDLE presFenceHandle_ = nullptr;
    IDXGISwapChain1* swapchain_ = nullptr;
    ID3D12Resource* backBuffer_ = nullptr;
    ID3D12Resource* slotTex12_[SlotRing::kSlots] = {};
    HANDLE waitable_ = nullptr;
    HANDLE beatTimer_ = nullptr;
    double refreshHz_ = 0.0;
    bool tearingSupported_ = false;
    bool tearing_ = false;
    uint64_t epochOpen_ = 0;
    SlotRing::Ticket displayTicket_{};
    bool visible_ = false;
};

} // namespace xs::present
