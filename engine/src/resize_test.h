// --hw-resize：真机 resize 崩溃复现台（M5 遗留阻塞的定位工具；本机真 GPU，CI 不跑）。
//
// 与 --hw-test 第 6 段（环重建）的本质差别：这里跑的是**完整 EngineApp 活管线**
// （WGC → 环 → NVOFA → 判据 → 合成 → 覆盖层呈现，全部线程照常），只把应用窗口换成
// 自带动画的测试窗——NVOFA/判据/合成会话在环上有活注册，与真机崩溃条件一致。
//
// 脚本（模拟真实应用的生命周期）：
//   0s    以"开机瞬间"尺寸启动（默认 160x28——真机踩坑录 §5 同款）
//   2s    单次拉大到常规尺寸（真机"第一次尺寸变化"）
//   4s    拖拽式连续 resize（20 步 × 16ms，每步尺寸都不同）
//   6s    再拉大（最大化式跳变）
//   8s    还原
//   10s   收尾，输出结果
// 存活 = 退出码 0；崩溃 = 崩溃现场落盘（common/crash_dump.h）+ 异常码退出；
// 卡死 = 15s 兜底线程 TerminateProcess(3)（复现台绝不能挂着不退）。
// 输出：stdout 一行 JSON {"type":"selfTestResult","hw":true,"mode":"resize",...}（协议同构）。
#pragma once

#include <windows.h>
#include <timeapi.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "common/com.h"
#include "common/crash_dump.h"
#include "common/json.h"
#include "common/log.h"
#include "engine_app.h"
#include "protocol/stdio.h"

namespace xs::hw {

class ResizeTarget {
public:
    // 常规尺寸：非 2 的幂、非对齐——贴近真实窗口
    static constexpr int kBigW = 1104;
    static constexpr int kBigH = 621;

    ~ResizeTarget() { stop(); }

    bool start(int w, int h)
    {
        w_ = w;
        h_ = h;
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        thread_ = CreateThread(nullptr, 0, threadProc, this, 0, nullptr);
        WaitForSingleObject(ready_, 4000);
        return hwnd_ != nullptr;
    }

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

    HWND hwnd() const { return hwnd_; }

    static void resize(HWND h, int w, int hgt)
    {
        SetWindowPos(h, nullptr, 0, 0, w, hgt, SWP_NOMOVE | SWP_NOACTIVATE | SWP_NOZORDER);
    }

private:
    static DWORD WINAPI threadProc(void* p)
    {
        crash::nameThread(L"xs-hw-target");
        static_cast<ResizeTarget*>(p)->run();
        return 0;
    }

    void run()
    {
        WNDCLASSW wc{};
        wc.lpfnWndProc = wndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"xs_enhance_resize_target";
        RegisterClassW(&wc);
        // TOPMOST 仅测试基建：覆盖层 Z 序跟随目标窗（方案 B），目标被别的窗盖住会连带
        // 覆盖层 occluded（Present 返回 DXGI_STATUS_OCCLUDED，呈现断流）。
        hwnd_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE, wc.lpszClassName,
                                L"xs-hw-resize", WS_POPUP | WS_VISIBLE, x_, y_, w_, h_, nullptr,
                                nullptr, wc.hInstance, this);
        SetEvent(ready_);
        // 动画节拍：1ms 定时器分辨率下 ~8ms 一拍（WGC 只在内容变化时出帧）
        timeBeginPeriod(1);
        if (hwnd_) SetTimer(hwnd_, 1, 8, nullptr);
        // 消息即到即醒（WM_TIMER 才能按 8ms 节拍触发重绘；单纯定时轮询会把动画
        // 压到轮询频率——台架第一版就是这样只有 22fps 源帧率）
        MSG msg;
        while (MsgWaitForMultipleObjects(1, &stop_, FALSE, INFINITE, QS_ALLINPUT)
               == WAIT_OBJECT_0 + 1) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        timeEndPeriod(1);
        if (hwnd_) DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }

    static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM wp, LPARAM lp)
    {
        ResizeTarget* self = nullptr;
        if (m == WM_NCCREATE) {
            self = static_cast<ResizeTarget*>(
                reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<ResizeTarget*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        }
        if (!self) return DefWindowProcW(h, m, wp, lp);
        switch (m) {
        case WM_TIMER:
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        case WM_ERASEBKGND:
            return 1; // 自绘，防闪烁
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(h, &ps);
            RECT rc{};
            GetClientRect(h, &rc);
            // 深色底 + 静态网格（光流特征）+ 移动方块（真实运动，驱动合成路径）
            HBRUSH bg = CreateSolidBrush(RGB(0x18, 0x20, 0x38));
            FillRect(hdc, &rc, bg);
            DeleteObject(bg);
            HPEN grid = CreatePen(PS_SOLID, 1, RGB(0x60, 0x70, 0x90));
            HGDIOBJ old = SelectObject(hdc, grid);
            for (int x = 0; x < rc.right; x += 64) {
                MoveToEx(hdc, x, 0, nullptr);
                LineTo(hdc, x, rc.bottom);
            }
            for (int y = 0; y < rc.bottom; y += 64) {
                MoveToEx(hdc, 0, y, nullptr);
                LineTo(hdc, rc.right, y);
            }
            SelectObject(hdc, old);
            DeleteObject(grid);
            const int travel = (rc.right > 260) ? rc.right - 260 : 1;
            const int bx = 20 + int((GetTickCount64() / 8) % uint64_t(travel > 0 ? travel : 1));
            RECT box{bx, rc.bottom / 3, bx + 240, rc.bottom / 3 + 160};
            HBRUSH bb = CreateSolidBrush(RGB(0xFF, 0x99, 0x22));
            FillRect(hdc, &box, bb);
            DeleteObject(bb);
            wchar_t label[96] = {};
            _snwprintf(label, 95, L"xs-hw-resize %ldx%ld", rc.right, rc.bottom);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, RGB(0xEE, 0xEE, 0xF0));
            TextOutW(hdc, 12, 12, label, int(wcslen(label)));
            EndPaint(h, &ps);
            return 0;
        }
        default:
            return DefWindowProcW(h, m, wp, lp);
        }
    }

public:
    // 刷新率最高那块屏的中央（引擎本体不按刷新率选屏；这里只为避开低刷/虚拟屏）
    void place()
    {
        struct Best {
            int hz = -1;
            int cx = 0, cy = 0;
        } best;
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR hmon, HDC, LPRECT, LPARAM lp) -> BOOL {
            auto* b = reinterpret_cast<Best*>(lp);
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            DEVMODEW dm{};
            dm.dmSize = sizeof(dm);
            if (GetMonitorInfoW(hmon, &mi)
                && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)
                && int(dm.dmDisplayFrequency) > b->hz) {
                b->hz = int(dm.dmDisplayFrequency);
                b->cx = (mi.rcMonitor.left + mi.rcMonitor.right) / 2;
                b->cy = (mi.rcMonitor.top + mi.rcMonitor.bottom) / 2;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&best));
        x_ = best.cx - kBigW / 2;
        y_ = best.cy - kBigH / 2;
        logLine("hw-resize: target on %dHz monitor at (%d,%d)", best.hz, x_, y_);
    }

private:
    HWND hwnd_ = nullptr;    HANDLE thread_ = nullptr;
    HANDLE stop_ = nullptr;
    HANDLE ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    int w_ = 160;
    int h_ = 28;
    int x_ = 100;
    int y_ = 100;
};

struct ResizeStep {
    uint32_t atMs;
    int w;
    int h;
    const char* tag;
};

// 脚本表（相对引擎 run 起点）。拖拽段：20 步、每步 16ms、宽高逐级递增（每个尺寸都触发
// WGC ContentSize 变化 → 环重建 → 全链路重初始化）。
inline std::vector<ResizeStep> buildScript(int startW, int startH)
{
    std::vector<ResizeStep> s;
    const int W = ResizeTarget::kBigW;
    const int H = ResizeTarget::kBigH;
    s.push_back({2000, W, H, "single grow (first size change)"});
    for (int i = 1; i <= 20; ++i)
        s.push_back({4000 + uint32_t(i) * 16, W + i * 17, H + i * 11, "drag burst"});
    s.push_back({6000, W + 373, H + 243, "maximize-like jump"});
    s.push_back({8000, W, H, "restore"});
    (void)startW;
    (void)startH;
    return s;
}

// steady=true：稳态测量模式——直接以常规尺寸启动、不拉窗，量插帧占比/延迟/判据分布。
// hole=true：在覆盖层正中开一个 200×200 的镂空（excludeRects），量开洞后呈现节拍是否还稳——
// 面板镂空是界面方案的硬依赖（设计文档「已知风险」第一条）。
inline int resizeTestMain(bool paused, bool steady = false, bool hole = false)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    crash::install();

    constexpr uint32_t kRunMs = 10000;
    // 卡死兜底：活管线没在时限内收尾就强退（退出码 3 = hang，区别于崩溃）
    std::thread([] {
        Sleep(kRunMs + 15000);
        logLine("hw-resize: HANG —— 活管线 %u ms 内未收尾，强退（退出码 3）", kRunMs + 15000);
        std::fflush(stderr);
        TerminateProcess(GetCurrentProcess(), 3);
    }).detach();

    ResizeTarget target;
    target.place();
    // 开机瞬间尺寸（真机踩坑录 §5.5：引擎初始化撞上 160x28 → NVOFA init 失败 → 靠
    // 第一次 resize 的重初始化链路自愈）
    if (!target.start(steady ? ResizeTarget::kBigW : 160, steady ? ResizeTarget::kBigH : 28)) {
        logLine("hw-resize: 测试窗创建失败");
        return 1;
    }
    const auto steps = steady ? std::vector<ResizeStep>{} : buildScript(160, 28);
    std::atomic<int> applied{0};
    const int64_t t0 = GetTickCount64();
    std::thread script([&] {
        crash::nameThread(L"xs-hw-script");
        for (const ResizeStep& st : steps) {
            const int64_t due = t0 + int64_t(st.atMs);
            for (;;) {
                const int64_t now = GetTickCount64();
                if (now >= due) break;
                Sleep(DWORD(std::min<int64_t>(50, due - now)));
            }
            if (!IsWindow(target.hwnd())) return;
            ResizeTarget::resize(target.hwnd(), st.w, st.h);
            ++applied;
            if (std::strcmp(st.tag, "drag burst") != 0)
                logLine("hw-resize: %s -> %dx%d (t=%ums)", st.tag, st.w, st.h,
                        unsigned(st.atMs));
        }
    });

    protocol::Config cfg;
    cfg.paused = paused;
    if (hole) {
        RECT wr{};
        GetWindowRect(target.hwnd(), &wr);
        cfg.excludeRects.push_back(protocol::Rect{wr.left + (wr.right - wr.left) / 2 - 100,
                                                  wr.top + (wr.bottom - wr.top) / 2 - 100, 200, 200});
        logLine("hw-resize: hole at (%lld,%lld)", (long long)cfg.excludeRects[0].x,
                (long long)cfg.excludeRects[0].y);
    }
    EngineApp app;
    const bool ok = app.run(target.hwnd(), {}, {}, kRunMs, &cfg);
    script.join();
    target.stop();

    const uint64_t epochs = app.ringEpoch();
    json::Value o = json::Value::makeObj();
    o.set("type", json::Value::makeStr("selfTestResult"));
    o.set("hw", json::Value::makeBool(true));
    o.set("mode", json::Value::makeStr(hole ? "steady-hole" : (steady ? "steady" : "resize")));
    o.set("paused", json::Value::makeBool(paused));
    o.set("ok", json::Value::makeBool(ok));
    o.set("resizesApplied", json::Value::makeNum(double(applied.load())));
    o.set("ringEpochs", json::Value::makeNum(double(epochs)));
    o.set("presentFrames", json::Value::makeNum(
                               double(app.counters_.presentFrames.load())));
    o.set("interpFrames", json::Value::makeNum(double(app.interpFrames())));
    o.set("srcFrames", json::Value::makeNum(double(app.counters_.srcFrames.load())));
    o.set("ringAnomalies", json::Value::makeNum(double(app.ringAnomalies())));
    o.set("composeReady", json::Value::makeBool(app.composeReady()));
    protocol::Output::emit(o);
    return ok ? 0 : 1;
}

} // namespace xs::hw
