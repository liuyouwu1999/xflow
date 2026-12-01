// 看门狗（M1.6，§6.9）：独立线程，只读原子量，不等任何锁。
// 覆盖层可见 && >450ms 无成功呈现 → 隐藏 + 计数；呈现恢复 → 自动重显。
// 决策是纯函数（可 CI 单测），线程只负责采样与执行。
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>

#include "../common/com.h"
#include "../common/crash_dump.h"
#include "../common/log.h"
#include "../common/qpc.h"

namespace xs::present {

struct WatchdogDecision {
    bool hide = false; // 隐藏覆盖层
    bool show = false; // 重新显示
};

// 纯逻辑：visible=覆盖层当前可见；hiddenByWatchdog=此前被看门狗隐藏；
// lastPresentQpc=最近一次成功呈现时间；nowQpc=当前；timeoutMs=无呈现判定阈值。
inline WatchdogDecision watchdogDecide(bool visible, bool hiddenByWatchdog,
                                       int64_t lastPresentQpc, int64_t nowQpc,
                                       double timeoutMs)
{
    WatchdogDecision d;
    const double silentMs = Qpc::deltaMs(lastPresentQpc, nowQpc);
    if (visible && !hiddenByWatchdog && silentMs > timeoutMs) d.hide = true;
    if (hiddenByWatchdog && silentMs <= timeoutMs) d.show = true;
    return d;
}

class Watchdog {
public:
    ~Watchdog() { stop(); }

    // overlay 传 OverlayWindow*（显隐走 PostMessage，不跨线程直调 ShowWindow——审阅门 P2-15）
    void start(void* overlay, std::atomic<int64_t>* lastPresentQpc,
               std::atomic<bool>* overlayVisible, std::atomic<uint64_t>* hidesCounter)
    {
        overlay_ = overlay;
        lastPresent_ = lastPresentQpc;
        visible_ = overlayVisible;
        hides_ = hidesCounter;
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        thread_ = CreateThread(nullptr, 0, threadProc, this, 0, nullptr);
    }

    // 显隐回调（OverlayWindow::setVisible，PostMessage 路径）
    void setVisibilityCb(void (*cb)(void*, bool)) { visCb_ = cb; }

    // 事件回调（E5：watchdog 事件上报应用——契约 kEventNames 里的 "watchdog"）
    void setEventCb(void (*cb)(void*, const char*, const char*), void* ctx)
    {
        eventCb_ = cb;
        eventCtx_ = ctx;
    }

    // 观测：hide+show 总转移数（--hw-test 断言用）
    uint32_t transitions() const { return transitions_.load(std::memory_order_relaxed); }

    void stop()
    {
        if (stop_) SetEvent(stop_);
        if (thread_) {
            WaitForSingleObject(thread_, 3000);
            CloseHandle(thread_);
            thread_ = nullptr;
        }
        if (stop_) CloseHandle(stop_);
        stop_ = nullptr;
    }

private:
    static DWORD WINAPI threadProc(void* p)
    {
        static_cast<Watchdog*>(p)->run();
        return 0;
    }

    void run()
    {
        crash::nameThread(L"xs-watchdog");
        bool hiddenByWatchdog = false;
        while (WaitForSingleObject(stop_, 100) != WAIT_OBJECT_0) {
            const bool visible = visible_->load(std::memory_order_relaxed);
            const int64_t last = lastPresent_->load(std::memory_order_relaxed);
            const int64_t now = Qpc::now();
            const WatchdogDecision d =
                watchdogDecide(visible, hiddenByWatchdog, last, now, 450.0);
            if (d.hide) {
                setVisible_(false);
                hiddenByWatchdog = true;
                transitions_.fetch_add(1, std::memory_order_relaxed);
                if (hides_) hides_->fetch_add(1, std::memory_order_relaxed);
                logLine("watchdog: >450ms 无成功呈现，隐藏覆盖层");
                if (eventCb_) eventCb_(eventCtx_, "watchdog", "no present >450ms, overlay hidden");
            } else if (d.show) {
                setVisible_(true);
                hiddenByWatchdog = false;
                transitions_.fetch_add(1, std::memory_order_relaxed);
                logLine("watchdog: 呈现恢复，重新显示覆盖层");
                if (eventCb_) eventCb_(eventCtx_, "watchdog", "present recovered, overlay shown");
            }
        }
    }

    void setVisible_(bool v)
    {
        if (visCb_) visCb_(overlay_, v);
    }

    void* overlay_ = nullptr;
    std::atomic<int64_t>* lastPresent_ = nullptr;
    std::atomic<bool>* visible_ = nullptr;
    std::atomic<uint64_t>* hides_ = nullptr;
    HANDLE stop_ = nullptr;
    HANDLE thread_ = nullptr;
    std::atomic<uint32_t> transitions_{0};
    void (*visCb_)(void*, bool) = nullptr;
    void (*eventCb_)(void*, const char*, const char*) = nullptr;
    void* eventCtx_ = nullptr;
};

} // namespace xs::present
