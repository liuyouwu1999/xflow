// GPU 耗时采样（遥测用）：查询对象预建、循环复用，每 N 帧量一帧。
//
// 背景（2026-11-29 驱动崩溃排查）：此前合成/锐化每帧新建三个 ID3D11Query（timestamp×2 + disjoint）、
// 用完销毁——两台设备、144Hz 下每秒约 700 次 COM 对象创建/销毁；而且"读结果"是遥测线程对
// **别的线程正在用的 immediate context** 调 GetData（D3D11 的 immediate context 不是线程安全的：
// 遥测线程读锐化耗时时呈现线程正在录命令，读合成耗时时采集线程的信箱投递正在 CopyResource）。
// 拿掉每帧查询（实验键 gpuTiming=false）之后，边玩边测 9 分钟以上不再崩。现在：
//   · 查询对象只在 init 建一次，槽位循环使用；
//   · begin / end / pollMs 只在上下文的**归属线程**调用，结果由调用侧存进原子量给遥测读。
#pragma once

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cstdint>

// mingw 头缺失的 D3D11 常量（与 compose_d3d11.h / rcas.h 同款）
#ifndef D3D11_ASYNC_GETDATA_DONOTWAIT
#define D3D11_ASYNC_GETDATA_DONOTWAIT 0x1
#endif

namespace xs::present {

class GpuTimer {
public:
    // everyNth：每多少帧量一帧（144Hz 下 12 = 每秒 12 个样本）
    bool init(ID3D11Device* device, int everyNth = 12)
    {
        device_ = device;
        every_ = everyNth > 0 ? everyNth : 1;
        for (int i = 0; i < kSlots; ++i) {
            D3D11_QUERY_DESC ts{};
            ts.Query = D3D11_QUERY_TIMESTAMP;
            D3D11_QUERY_DESC dj{};
            dj.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
            if (FAILED(device_->CreateQuery(&ts, &slot_[i].beg))
                || FAILED(device_->CreateQuery(&ts, &slot_[i].end))
                || FAILED(device_->CreateQuery(&dj, &slot_[i].dis))) {
                destroy();
                return false;
            }
            state_[i].store(kFree, std::memory_order_relaxed);
        }
        return true;
    }

    void destroy()
    {
        for (int i = 0; i < kSlots; ++i) {
            if (slot_[i].beg) slot_[i].beg->Release();
            if (slot_[i].end) slot_[i].end->Release();
            if (slot_[i].dis) slot_[i].dis->Release();
            slot_[i] = Slot{};
            state_[i].store(kFree, std::memory_order_relaxed);
        }
        device_ = nullptr;
    }

    void setEnabled(bool on) { enabled_.store(on, std::memory_order_relaxed); }

    // 归属线程：本帧要量就返回槽号（已打起点），否则 -1
    int begin(ID3D11DeviceContext* ctx)
    {
        if (!device_ || !enabled_.load(std::memory_order_relaxed)) return -1;
        if (++counter_ % every_ != 0) return -1;
        for (int i = 0; i < kSlots; ++i) {
            int expected = kFree;
            if (state_[i].compare_exchange_strong(expected, kArmed, std::memory_order_acq_rel)) {
                ctx->Begin(slot_[i].dis); // disjoint 的 Begin 必须在两个时间戳之前
                ctx->End(slot_[i].beg);   // timestamp 只有 End（立即打点）
                return i;
            }
        }
        return -1; // 六个槽都还没读走：这帧不量
    }

    // 归属线程：终点。disjoint 必须 End（否则 GetData 永久阻塞——compose 实测挂死教训）
    void end(ID3D11DeviceContext* ctx, int slot)
    {
        if (slot < 0) return;
        ctx->End(slot_[slot].end);
        ctx->End(slot_[slot].dis);
        state_[slot].store(kDone, std::memory_order_release);
    }

    // 归属线程：读已完成的样本；没有新样本沿用上次值
    double pollMs()
    {
        if (!device_) return last_;
        ID3D11DeviceContext* ctx = nullptr;
        device_->GetImmediateContext(&ctx);
        if (!ctx) return last_;
        for (int i = 0; i < kSlots; ++i) {
            if (state_[i].load(std::memory_order_acquire) != kDone) continue;
            UINT64 t0 = 0, t1 = 0;
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
            const HRESULT hb = ctx->GetData(slot_[i].beg, &t0, sizeof(t0),
                                            D3D11_ASYNC_GETDATA_DONOTWAIT);
            if (hb == S_FALSE) continue; // GPU 还没走到
            const bool ok = hb == S_OK
                         && ctx->GetData(slot_[i].end, &t1, sizeof(t1),
                                         D3D11_ASYNC_GETDATA_DONOTWAIT) == S_OK
                         && ctx->GetData(slot_[i].dis, &dj, sizeof(dj),
                                         D3D11_ASYNC_GETDATA_DONOTWAIT) == S_OK
                         && !dj.Disjoint && dj.Frequency > 0 && t1 > t0;
            if (ok) last_ = double(t1 - t0) * 1000.0 / double(dj.Frequency);
            state_[i].store(kFree, std::memory_order_release);
        }
        ctx->Release();
        return last_;
    }

private:
    enum State : int { kFree = 0, kArmed = 1, kDone = 2 };
    struct Slot {
        ID3D11Query* beg = nullptr;
        ID3D11Query* end = nullptr;
        ID3D11Query* dis = nullptr;
    };
    static constexpr int kSlots = 6;
    ID3D11Device* device_ = nullptr; // 不 AddRef：与宿主对象同生命周期
    Slot slot_[kSlots];
    std::atomic<int> state_[kSlots];
    std::atomic<bool> enabled_{true};
    int every_ = 12;
    uint32_t counter_ = 0; // 只在归属线程
    double last_ = 0.0;    // 只在归属线程
};

} // namespace xs::present
