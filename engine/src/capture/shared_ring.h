// 采集侧共享帧环：8 张可共享纹理 + D3D11 共享 fence + SlotRing 所有权 + 发布 inbox。
// WGC 与 DDA 两条源都只调 submitFrame()——活循环一条路径（§7）。
// 写方只被采集线程触碰（init/rebuild/submit/pump）；RingSpec 以不可变快照发布，
// 呈现线程/遥测线程随时 specSnapshot() 读。
//
// 重建（尺寸变化）的顺序契约（engine 侧依赖）：
//   preRebuildHook（拆 NVOFA/合成/判据并等 GPU 完成边）→ 旧纹理就地释放
//   → 推进 SlotRing 代际（旧 ticket 即刻失效）→ 发布新快照。
// 旧纹理不需要延迟释放：D3D11 对在飞命令引用的资源自持内部引用；唯一需要等的是
// NVOFA 这类驱动级会话（hook 内完成）。此前的"2 秒垃圾箱"是崩溃误判的产物——
// 真凶是 armBeat（见 present_d3d11.h），而垃圾箱在拖拽 resize 下会堆积数 GB 显存。
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h> // OpenSharedFence（ID3D11Device1）
#include <d3d11_4.h> // ID3D11Fence / CreateFence / Context4::Signal

#include "../common/com.h"
#include "../common/log.h"
#include "../common/qpc.h"
#include "../process/slot_ring.h"
#include "recorder.h"

namespace xs::capture {

// NT 句柄副本（DuplicateHandle）：归持有者所有，析构关闭。生产者关掉自己的原件
// 不影响副本——句柄值被系统复用也不会让副本"指向别的对象"。
inline HANDLE dupHandle(HANDLE h)
{
    HANDLE out = nullptr;
    if (!h) return nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &out, 0, FALSE,
                         DUPLICATE_SAME_ACCESS))
        return nullptr;
    return out;
}

struct RingSpec {
    uint32_t width = 0;
    uint32_t height = 0;
    HANDLE texHandles[SlotRing::kSlots] = {}; // NT 句柄副本（本对象所有），呈现侧 OpenSharedResource1
    HANDLE fenceHandle = nullptr;             // D3D11 共享 fence（句柄副本）
    uint64_t epoch = 0;                       // 尺寸重建时 +1，呈现侧据此重开

    RingSpec() = default;
    RingSpec(const RingSpec&) = delete;
    RingSpec& operator=(const RingSpec&) = delete;
    ~RingSpec()
    {
        for (HANDLE& h : texHandles) {
            if (h) CloseHandle(h);
        }
        if (fenceHandle) CloseHandle(fenceHandle);
    }
};

class SharedRing {
public:
    SharedRing() = default;
    ~SharedRing() { destroy(); }
    SharedRing(const SharedRing&) = delete;
    SharedRing& operator=(const SharedRing&) = delete;

    bool init(ID3D11Device* device, uint32_t w, uint32_t h)
    {
        device_ = device;
        // CreateFence 在 ID3D11Device5（Win10 创意者更新+；平台下限 2004 满足）
        HRESULT hr = device->QueryInterface(IID_PPV_ARGS(&device5_));
        if (FAILED(hr)) {
            logLine("capture: QI(ID3D11Device5) failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        // 采集 fence：跨设备共享（呈现侧开成 ID3D11Fence）
        hr = device5_->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_));
        if (FAILED(hr)) {
            logLine("capture: CreateFence(shared) failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        hr = fence_->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &specFenceHandle_);
        if (FAILED(hr)) {
            logLine("capture: fence CreateSharedHandle failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        return rebuild(w, h);
    }

    // 尺寸变化 → 环换血（槽纹理/句柄/代际/快照）。呈现侧 swapchain 由它自己按 epoch 跟进。
    // preRebuildHook_：旧纹理释放前回调——NVOFA 注册/合成 SRV 必须先拆（驱动级会话
    // 不受 D3D11 内部引用保护），并等到 GPU 完成边。
    void setPreRebuildHook(void (*fn)(void*), void* ctx)
    {
        preRebuildFn_ = fn;
        preRebuildCtx_ = ctx;
    }

    bool rebuild(uint32_t w, uint32_t h)
    {
        if (w == 0 || h == 0) return false;
        if (preRebuildFn_) preRebuildFn_(preRebuildCtx_);
        for (int i = 0; i < SlotRing::kSlots; ++i) {
            safeRelease(tex_[i]);
            if (texHandles_[i]) {
                CloseHandle(texHandles_[i]);
                texHandles_[i] = nullptr;
            }
        }
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w;
        d.Height = h;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        // UAV bind：NVOFA registerResource 对输入资源的要求（D3D11 探针实证，
        // 缺则注册/execute 被驱动拒）；WGC/DDA 拷贝目标不受 bind flags 影响。
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        d.CPUAccessFlags = 0;
        d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        for (int i = 0; i < SlotRing::kSlots; ++i) {
            HRESULT hr = device_->CreateTexture2D(&d, nullptr, &tex_[i]);
            if (FAILED(hr)) {
                logLine("capture: slot texture %d failed hr=0x%08lX", i, (unsigned long)hr);
                return false;
            }
            IDXGIResource1* r1 = nullptr;
            hr = tex_[i]->QueryInterface(IID_PPV_ARGS(&r1));
            if (FAILED(hr)) {
                logLine("capture: slot %d QI(IDXGIResource1) failed hr=0x%08lX", i,
                        (unsigned long)hr);
                return false;
            }
            hr = r1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &texHandles_[i]);
            r1->Release();
            if (FAILED(hr)) {
                logLine("capture: slot %d CreateSharedHandle failed hr=0x%08lX", i,
                        (unsigned long)hr);
                return false;
            }
        }
        // 新快照持有句柄副本；任何一步副本失败 = 快照不完整，不发布
        auto next = std::make_shared<RingSpec>();
        next->width = w;
        next->height = h;
        next->fenceHandle = dupHandle(specFenceHandle_);
        bool ok = next->fenceHandle != nullptr;
        for (int i = 0; i < SlotRing::kSlots && ok; ++i)
            ok = (next->texHandles[i] = dupHandle(texHandles_[i])) != nullptr;
        if (!ok) {
            logLine("capture: DuplicateHandle for ring spec failed gle=%lu", GetLastError());
            return false;
        }
        next->epoch = epoch_.fetch_add(1, std::memory_order_relaxed) + 1;
        // 先推进代际再发布：读者看到新快照时，旧 ticket 已全部失效
        ring_.setEpoch(next->epoch);
        {
            std::lock_guard<std::mutex> lock(specMutex_);
            spec_ = std::move(next);
        }
        lastRebuildTick_.store(GetTickCount64(), std::memory_order_relaxed);
        return true;
    }

    // RingSpec 以不可变快照发布（审阅门 P1-5：消除跨线程普通变量读）
    std::shared_ptr<const RingSpec> specSnapshot() const
    {
        std::lock_guard<std::mutex> lock(specMutex_);
        return spec_;
    }
    SlotRing& ring() { return ring_; }
    // 录制钩子（M3.5，可选）：submitFrame 内捕获去重前的源帧（附录 D 语义）。
    // 采集线程启动前设置一次；回读/写盘全部异步（Recorder 内部），不阻塞活循环。
    void setRecorder(Recorder* r) { recorder_ = r; }
    xs::LatestMailbox& mailbox() { return mailbox_; }
    ID3D11Fence* fence() const { return fence_; }
    uint64_t lastSubmitFenceValue() const { return lastSubmitVal_.load(std::memory_order_relaxed); }
    // 最近一次 signal 的围栏值（提交与光流/判据完成边取大）：GPU 空闲判定用这个，
    // 只等 lastSubmitVal_ 会漏掉在飞的 execute（拆会话 = 驱动 UAF 的真路径）。
    uint64_t lastSignaledValue() const { return lastSignalVal_.load(std::memory_order_relaxed); }
    // 最近一次尺寸重建的时刻（GetTickCount64）：引擎据此做重建去抖
    ULONGLONG lastRebuildTick() const { return lastRebuildTick_.load(std::memory_order_relaxed); }
    // 采集线程专属：最后一次 submitFrame 的 ticket（呈现走 mailbox，光流走这里，
    // 两条消费路径互不抢夺——mailbox 单消费者协议不被破坏）。
    SlotRing::Ticket lastSubmittedTicket() const { return lastTicket_; }
    // 最后一帧的时间（QPC）：采集源自带帧时间戳时用它（源合成完成的时刻），
    // 否则用接收时刻。时间轴的帧对时间、延迟账都基于它。
    int64_t lastSubmitQpc() const { return lastSubmitQpc_.load(std::memory_order_relaxed); }
    // 采集延迟 c（最近 64 帧 p95，微秒）：帧时间戳 → 引擎拿到帧。只统计自带时间戳的帧。
    int64_t captureLatencyP95Us() const { return capLatP95Us_.load(std::memory_order_relaxed); }

    // 采集延迟实测探针（--hw-latency 用）：逐帧记录「帧时间戳 / 引擎拿到时刻」。
    struct CapProbeRec {
        int64_t frameQpc;
        int64_t receiptQpc;
    };
    void setProbe(bool on) { probe_ = on; }
    std::vector<CapProbeRec> probeCopy() const
    {
        std::lock_guard<std::mutex> lock(probeMtx_);
        return probeRecs_;
    }

    // 采集线程：NVOFA execute 排队（Flush）后补一发围栏 signal——同上下文 signal
    // 排在 execute 之后 = 光流写入完成边。合成队列 GPU 内等待该值再 dispatch。
    // 不更新 lastSubmitVal_（其语义 = 槽写入完成，呈现直通等待用）。
    uint64_t signalAfterFlow()
    {
        ID3D11DeviceContext* ctx = nullptr;
        device_->GetImmediateContext(&ctx);
        ID3D11DeviceContext4* ctx4 = nullptr;
        ctx->QueryInterface(IID_PPV_ARGS(&ctx4));
        const uint64_t val = ++fenceVal_;
        if (ctx4) {
            ctx4->Signal(fence_, val);
            ctx4->Release();
        }
        ctx->Flush();
        ctx->Release();
        lastSignalVal_.store(val, std::memory_order_release);
        return val;
    }

    // 呈现侧共享 fence 打开为 D3D11 fence（回收者轮询其完成值；不阻塞）。
    bool setReclaimFence(HANDLE ntHandle)
    {
        if (!device5_) return false;
        safeRelease(reclaimFence_); // 覆盖前释放旧对象（审阅门 P2-6）
        const HRESULT hr = device5_->OpenSharedFence(ntHandle, IID_PPV_ARGS(&reclaimFence_));
        if (FAILED(hr)) {
            logLine("capture: OpenSharedFence(present) failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        return true;
    }

    // 等 GPU 追平最近一次 signal（上限 maxMs）。返回是否追平。
    bool waitIdle(uint32_t maxMs) const
    {
        if (!fence_) return true;
        const ULONGLONG t0 = GetTickCount64();
        while (fence_->GetCompletedValue() < lastSignaledValue()) {
            if (GetTickCount64() - t0 > maxMs) return false;
            Sleep(0);
        }
        return true;
    }

    // 采集线程：把一帧拷进槽、signal fence、发布。失败/拥塞返回 false（调用侧计数）。
    // src 必须为 BGRA8（WGC/DDA 均满足）；尺寸不匹配返回 false（重建由调用侧触发）。
    // captureQpc：帧的采集时间戳（QPC 域；0 = 源没给，用接收时刻）。同一轮排水里
    // 一起取到的多帧若都用"接收时刻"当时间，帧对跨度会塌成 0、φ 瞬间触顶。
    // offX/offY：源帧内容的读取偏移。最大化窗口的 WGC 帧以窗口矩形原点为锚——可见区
    // 上/左的不可见边框进帧、右/下缺 ContentSize 对应的边——采集侧按 GWR→EFB 差裁回
    // 可见区域；缺边用源帧最后可用行/列补齐（贴着任务栏的暗边，肉眼不可辨）。
    // 零偏移保持整帧 CopyResource 原语义与严格尺寸门。
    bool submitFrame(ID3D11Texture2D* src, int64_t captureQpc = 0, int offX = 0, int offY = 0)
    {
        D3D11_TEXTURE2D_DESC sd;
        src->GetDesc(&sd);
        std::shared_ptr<const RingSpec> spec = specSnapshot();
        if (offX < 0 || offY < 0 || sd.Width <= UINT(offX) || sd.Height <= UINT(offY))
            return false;
        const UINT availW = sd.Width - UINT(offX);
        const UINT availH = sd.Height - UINT(offY);
        const bool exact = offX == 0 && offY == 0;
        if (exact && (sd.Width != spec->width || sd.Height != spec->height)) return false;
        if (availW < spec->width / 2 || availH < spec->height / 2)
            return false; // 偏移吃掉大半帧 = 几何算错，宁可不提交（重建路径会重来）

        // 回收者轮询（非阻塞）：完成边 = {呈现围栏}（呈现线程持引用期间不会到这）
        ring_.pumpReclaim(reclaimFence_ ? reclaimFence_->GetCompletedValue() : 0, 0);

        SlotRing::Ticket t = ring_.acquireForWrite();
        if (t.slot < 0) return false; // 全部被持有 → captureSkip（调用侧计数）

        ID3D11DeviceContext* ctx = nullptr;
        device_->GetImmediateContext(&ctx);
        ID3D11DeviceContext4* ctx4 = nullptr;
        ctx->QueryInterface(IID_PPV_ARGS(&ctx4));
        const int64_t receipt = Qpc::now();
        if (probe_ && captureQpc > 0) {
            std::lock_guard<std::mutex> lock(probeMtx_);
            if (probeRecs_.size() < 20000) probeRecs_.push_back(CapProbeRec{captureQpc, receipt});
        }
        if (captureQpc > 0) {
            capLat_.push(std::max(0.0, Qpc::deltaMs(captureQpc, receipt) * 1000.0));
            capLatP95Us_.store(int64_t(capLat_.p95()), std::memory_order_relaxed);
        }
        lastSubmitQpc_.store(captureQpc > 0 ? captureQpc : receipt, std::memory_order_relaxed);
        if (exact) {
            ctx->CopyResource(tex_[t.slot], src);
        } else {
            // 裁剪拷贝：可见区进槽，右/下缺边（源帧不含那部分屏幕）用最后可用行/列补齐。
            // 先补列（右缘）、再补行（下缘、整行宽）——角上的内容取自行条带，连续无洞。
            const UINT copyW = availW < spec->width ? availW : spec->width;
            const UINT copyH = availH < spec->height ? availH : spec->height;
            const D3D11_BOX box{UINT(offX), UINT(offY), 0, UINT(offX) + copyW,
                                UINT(offY) + copyH, 1};
            ctx->CopySubresourceRegion(tex_[t.slot], 0, 0, 0, 0, src, 0, &box);
            const D3D11_BOX colBox{UINT(offX) + copyW - 1, UINT(offY), 0, UINT(offX) + copyW,
                                   UINT(offY) + copyH, 1};
            for (UINT c = copyW; c < spec->width; ++c)
                ctx->CopySubresourceRegion(tex_[t.slot], 0, c, 0, 0, src, 0, &colBox);
            const D3D11_BOX rowBox{0, UINT(offY) + copyH - 1, 0, sd.Width,
                                   UINT(offY) + copyH, 1};
            for (UINT r = copyH; r < spec->height; ++r)
                ctx->CopySubresourceRegion(tex_[t.slot], 0, 0, r, 0, src, 0, &rowBox);
        }
        const uint64_t val = ++fenceVal_;
        if (ctx4) {
            ctx4->Signal(fence_, val); // fence signal（显式同步模型，§6.6 同款）
            ctx4->Release();
        }
        ctx->Flush();
        ctx->Release();
        lastSubmitVal_.store(val, std::memory_order_relaxed);
        lastSignalVal_.store(val, std::memory_order_release);

        if (recorder_) recorder_->submitAsync(src, Qpc::now());
        ring_.publishWritten(t); // WRITING → PUBLISHED（漏掉会永久卡死槽——hw-test 抓到过）
        lastTicket_ = t;
        auto dropped = mailbox_.publish(t);
        if (dropped.isSet) ring_.dropUnconsumed(dropped.ticket);
        return true;
    }

    // --hw-test 用：直取槽纹理（同设备回读比对）。
    ID3D11Texture2D* slotTexture(int i) const
    {
        return (i >= 0 && i < SlotRing::kSlots) ? tex_[i] : nullptr;
    }

    void destroy()
    {
        for (int i = 0; i < SlotRing::kSlots; ++i) {
            safeRelease(tex_[i]);
            if (texHandles_[i]) {
                CloseHandle(texHandles_[i]);
                texHandles_[i] = nullptr;
            }
        }
        safeRelease(fence_);
        safeRelease(reclaimFence_);
        safeRelease(device5_);
        if (specFenceHandle_) {
            CloseHandle(specFenceHandle_);
            specFenceHandle_ = nullptr;
        }
        std::lock_guard<std::mutex> lock(specMutex_);
        spec_ = std::make_shared<const RingSpec>();
    }

private:
    ID3D11Device* device_ = nullptr;
    ID3D11Device5* device5_ = nullptr;
    ID3D11Fence* fence_ = nullptr;
    ID3D11Fence* reclaimFence_ = nullptr;
    HANDLE texHandles_[SlotRing::kSlots] = {};
    SlotRing ring_;
    xs::LatestMailbox mailbox_;
    mutable std::mutex specMutex_;
    std::shared_ptr<const RingSpec> spec_ = std::make_shared<const RingSpec>();
    HANDLE specFenceHandle_ = nullptr;
    std::atomic<uint64_t> epoch_{0};
    uint64_t fenceVal_ = 0; // 采集线程专属
    std::atomic<uint64_t> lastSubmitVal_{0};
    std::atomic<uint64_t> lastSignalVal_{0};
    std::atomic<ULONGLONG> lastRebuildTick_{0};
    SlotRing::Ticket lastTicket_{}; // 采集线程专属（submit 与读同线程串行）
    std::atomic<int64_t> lastSubmitQpc_{0};
    Recorder* recorder_ = nullptr;
    void (*preRebuildFn_)(void*) = nullptr;
    void* preRebuildCtx_ = nullptr;
    ID3D11Texture2D* tex_[SlotRing::kSlots] = {};
    // 采集延迟样本环（最近 64 帧，取 p95）。采集线程单写者。
    struct LatWin {
        void push(double v)
        {
            buf_[n_ & 63u] = v;
            ++n_;
        }
        double p95() const
        {
            if (!n_) return 0.0;
            double s[64];
            const size_t c = size_t(n_ < 64 ? n_ : 64);
            for (size_t i = 0; i < c; ++i) s[i] = buf_[i];
            std::nth_element(s, s + (c - 1) * 95 / 100, s + c);
            return s[(c - 1) * 95 / 100];
        }
        double buf_[64] = {};
        uint64_t n_ = 0;
    };
    LatWin capLat_;
    std::atomic<int64_t> capLatP95Us_{0};
    bool probe_ = false;
    mutable std::mutex probeMtx_;
    std::vector<CapProbeRec> probeRecs_;
};

} // namespace xs::capture
