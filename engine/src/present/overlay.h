// 覆盖层窗口（M1.4，§6.9）：
//   无标题栏 WS_POPUP + WS_EX_TRANSPARENT|WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE，不用 TOPMOST；
//   Z 序：覆盖层始终贴在应用窗口的正上方——以应用"此刻"的 Z 位置为基准把覆盖层插到它前面
//   （placeAboveTarget），绝不移动应用。自身 WDA_EXCLUDEFROMCAPTURE 防采集回环；
//   窗口生命周期独立线程（消息循环）。
//   教训（2026-11-29 两次真机复现）：早先是反过来"把应用插到覆盖层后面"。覆盖层一旦处在别的
//   窗口下面（应用刚被激活、或应用最小化后覆盖层留在低处），这一下就把应用拽到别的窗口底下——
//   用户看到的是"从任务栏点回来一秒后又没了 / 一点就最小化"，以及覆盖层浮在别的程序上面。
// 呈现线程只拿 hwnd 用（swapchain 跨线程合法）；显隐由看门狗/让路经原子量驱动。
#pragma once

#include <windows.h>
#include <dwmapi.h>

#include <memory>
#include <mutex>
#include <vector>

#include <atomic>
#include <cstdint>

#include "../common/com.h"
#include "../common/crash_dump.h"
#include "../common/log.h"

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif
#ifndef WM_MOUSEHWHEEL
#define WM_MOUSEHWHEEL 0x020E
#endif

namespace xs::present {

class OverlayWindow {
public:
    ~OverlayWindow() { stop(); }

    // 启动覆盖层线程并创建窗口（物理像素矩形）。成功返回后 hwnd() 可用。
    // excludeFromCapture=false 仅供 --hw-latency 实测台：让桌面复制能读到覆盖层。
    bool start(HWND target, int x, int y, int w, int h, bool excludeFromCapture = true)
    {
        target_ = target;
        exclude_ = excludeFromCapture;
        rectX_ = x;
        rectY_ = y;
        rectW_ = w;
        rectH_ = h;
        current_ = this;
        ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ready_ || !stop_) return false;
        thread_ = CreateThread(nullptr, 0, threadProc, this, 0, nullptr);
        if (!thread_) return false;
        WaitForSingleObject(ready_, 5000);
        return hwnd_ != nullptr;
    }

    HWND hwnd() const { return hwnd_; }

    // 视口变化（应用持续发 viewport 时跟随）。物理像素。
    void setRect(int x, int y, int w, int h)
    {
        const bool sizeChanged = w != rectW_ || h != rectH_;
        rectX_ = x;
        rectY_ = y;
        rectW_ = w;
        rectH_ = h;
        rectDirty_ = true;
        if (hwnd_) PostMessageW(hwnd_, WM_APP_MOVE, sizeChanged ? 1 : 0, 0);
    }

    // 呈现线程每拍上报"实际呈现的画面尺寸"（present_d3d11 freshCb）。窗口尺寸变化时覆盖层先隐藏，
    // 直到呈现尺寸追上窗口尺寸才重新显示（WM_APP_FRESH）——旧尺寸画面被 DWM 拉伸的那几秒不再可见。
    void notifyPresentedSize(int w, int h)
    {
        presentedW_.store(w, std::memory_order_relaxed);
        presentedH_.store(h, std::memory_order_relaxed);
        if (hwnd_) PostMessageW(hwnd_, WM_APP_FRESH, 0, 0);
    }

    // 镂空矩形（M5，§6.9 excludeRects）：屏幕物理像素坐标。跨线程发布快照，
    // 覆盖层线程 1Hz 定时器应用 SetWindowRgn（呈现线程只写快照，不碰 hwnd）。
    void setExcludeRects(const std::vector<RECT>& rects)
    {
        {
            std::lock_guard<std::mutex> lock(exclMutex_);
            exclRects_ = rects;
        }
        // E5：镂空立即应用（不等 1Hz 定时器——抽屉开关瞬间就生效）
        if (hwnd_) PostMessageW(hwnd_, WM_APP_EXCLUDE, 0, 0);
    }

    void setVisible(bool v)
    {
        wantVisible_ = v;
        if (hwnd_) PostMessageW(hwnd_, WM_APP_VIS, v ? 1 : 0, 0);
    }

    void stop()
    {
        if (stop_) SetEvent(stop_);
        if (thread_) {
            WaitForSingleObject(thread_, 3000);
            CloseHandle(thread_);
            thread_ = nullptr;
        }
        if (ready_) CloseHandle(ready_);
        if (stop_) CloseHandle(stop_);
        ready_ = stop_ = nullptr;
    }

    // 看门狗输入：当前是否真的可见（PostMessage 异步，由消息循环维护 actualVisible_）
    bool actuallyVisible() const { return actualVisible_; }

private:
    static DWORD WINAPI threadProc(void* p)
    {
        static_cast<OverlayWindow*>(p)->run();
        return 0;
    }

    void run()
    {
        crash::nameThread(L"xs-overlay");
        WNDCLASSW wc{};
        wc.lpfnWndProc = wndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"xs_enhance_overlay_v2";
        // 类光标必须是箭头。留空（nullptr）时系统在鼠标移入本窗口后显示「繁忙」光标——
        // 2026-11-29 用户真机反馈"鼠标放上面一直是繁忙的"。两层保险：类光标 + WM_SETCURSOR
        // 里本线程显式 SetCursor（见下）。
        arrowCursor_ = LoadCursorW(nullptr, IDC_ARROW);
        wc.hCursor = arrowCursor_;
        RegisterClassW(&wc);

        // WS_POPUP 无边框；扩展：点击穿透 + 不进 Alt-Tab + 不抢焦点。绝不用 TOPMOST（方案 B）。
        // 例外：实测台（exclude_=false）默认加 TOPMOST——条码必须任何窗口都盖不住，
        // 桌面复制才能读到；XS_PROBE_TOPMOST=0 关掉（对照组合成模式的延迟）。生产不受影响。
        bool topmost = false;
        if (!exclude_) {
            wchar_t v[8] = {};
            topmost = !(GetEnvironmentVariableW(L"XS_PROBE_TOPMOST", v, 8) == 1 && v[0] == L'0');
        }
        const DWORD exStyle = WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE
                            | (topmost ? WS_EX_TOPMOST : 0);
        hwnd_ = CreateWindowExW(exStyle, wc.lpszClassName, L"", WS_POPUP, rectX_, rectY_, rectW_,
                                rectH_, nullptr, nullptr, wc.hInstance, this);
        if (hwnd_) {
            // 采集排除自身：驱动层不把我们画进任何 WGC/DDA 画面（2004+；失败仅告警）
            if (exclude_ && !SetWindowDisplayAffinity(hwnd_, WDA_EXCLUDEFROMCAPTURE)) {
                logLine("overlay: SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE) failed gle=%lu",
                        GetLastError());
            }
            SetWindowPos(hwnd_, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_NOZORDER);
            followTargetRect(); // 初始矩形按目标窗口屏幕矩形重算（审阅门 P0-2）
            placeAboveTarget(true);
        }
        SetEvent(ready_);

        // 目标窗口移动/缩放/销毁跟随（审阅门 P0-2 处方）：WinEventHook 派发到本线程
        // 消息循环——本线程常驻泵消息，回调及时。
        hook_ = SetWinEventHook(EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE,
                                nullptr, winEventProc, 0, 0,
                                WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        destroyHook_ = SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_DESTROY,
                                       nullptr, winEventProc, 0, 0,
                                       WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
        // 任何窗口被激活都会重排 Z 序：应用被点到最上层时，覆盖层要立刻跟到它上面
        fgHook_ = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
                                  nullptr, winEventProc, 0, 0, WINEVENT_OUTOFCONTEXT);

        // 消息循环 + 250ms 兜底定时器（Z 序复查 + 洞兜底重算）；MsgWait 让消息即到即醒（审阅门 P2-5）
        if (hwnd_) SetTimer(hwnd_, kZTimer, 250, nullptr);
        MSG msg;
        while (MsgWaitForMultipleObjects(1, &stop_, FALSE, 1000, QS_ALLINPUT)
               != WAIT_OBJECT_0) {
            BOOL quit = FALSE;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    quit = TRUE;
                    break;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (quit) break;
        }
        if (hook_) UnhookWinEvent(hook_);
        if (destroyHook_) UnhookWinEvent(destroyHook_);
        if (fgHook_) UnhookWinEvent(fgHook_);
        if (hwnd_) DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }

    // 目标窗口的可见边框在屏幕上的矩形（PMv2 进程下即物理像素），PostMessage 应用到覆盖层。
    // WinEventHook 回调在本线程执行。含标题栏（不能用客户区：采集画面含标题栏，按客户区定位
    // 会错位一个标题栏高度 = 双标题栏，真机截图实证），但不含看不见的缩放边框：
    // 覆盖层必须对齐「采集到的那块画面」。WGC 给的是窗口的可见边框——不含系统加在窗口上的
    // 看不见的缩放边框（普通窗口左/右/下各 7px；最大化时窗口矩形是 (-8,-8,1928,1040)，
    // 四周各 8px 在屏幕外）——也就是 DWM 的扩展边框边界。
    // 真机实测（2026-11-29）：窗口矩形 1282x858 时采集帧是 1268x851；1936x1048 时是 1920x1032。
    // 此前按 GetWindowRect（整窗矩形）摆覆盖层：画面在覆盖层里整体偏左上 7~8px，右/下还多出
    // 一条露出原画。面板挖洞露出的是页面真位置，洞周围却是偏移过的烘焙画面 →「两层」重影。
    void followTargetRect()
    {
        if (!target_ || !IsWindow(target_)) return;
        RECT rc{};
        if (FAILED(DwmGetWindowAttribute(target_, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
            if (!GetWindowRect(target_, &rc)) return;
        }
        const int oldX = rectX_, oldY = rectY_, oldW = rectW_, oldH = rectH_;
        rectX_ = rc.left;
        rectY_ = rc.top;
        rectW_ = int(rc.right - rc.left);
        rectH_ = int(rc.bottom - rc.top);
        // 没动就不发：EVENT_OBJECT_LOCATIONCHANGE 在应用窗口上远比"位置真变了"频繁
        if (oldX == rectX_ && oldY == rectY_ && oldW == rectW_ && oldH == rectH_) return;
        // 尺寸变化必须带标记（2026-11-30 用户复现"一进串流立马有重影"）：此前这条最常用的
        // 跟随路径恒发 0，覆盖层的"尺寸变了先隐藏、等呈现尺寸追上再显示"门根本没被触发——
        // 进串流（窗口化→全屏）时旧尺寸采集画面被 DWM 拉伸上新尺寸，烘焙 UI 与真实 UI 错位成重影。
        const bool sizeChanged = oldW != rectW_ || oldH != rectH_;
        if (hwnd_) PostMessageW(hwnd_, WM_APP_MOVE, sizeChanged ? 1 : 0, 0);
    }

    static void CALLBACK winEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject,
                                      LONG, DWORD, DWORD)
    {
        if (idObject != OBJID_WINDOW) return;
        OverlayWindow* self = current_;
        if (!self) return;
        if (event == EVENT_SYSTEM_FOREGROUND) {
            if (self->hwnd_) PostMessageW(self->hwnd_, WM_APP_ZCHECK, 0, 0);
            return;
        }
        if (hwnd != self->target_) return;
        if (event == EVENT_OBJECT_LOCATIONCHANGE) {
            self->followTargetRect();
        } else if (event == EVENT_OBJECT_DESTROY) {
            if (self->hwnd_) PostMessageW(self->hwnd_, WM_APP_VIS, 0, 0);
        }
    }

    // Z 序里 h 上方（GW_HWNDPREV）/下方（GW_HWNDNEXT）第一个可见窗口（跳过隐藏的，如线程的 "IME" 窗口）
    static HWND visibleNeighbor(HWND h, UINT cmd)
    {
        for (HWND w = GetWindow(h, cmd); w; w = GetWindow(w, cmd))
            if (IsWindowVisible(w)) return w;
        return nullptr;
    }

    // 把覆盖层放到应用窗口的正上方。基准是应用"此刻"的 Z 位置（它上面紧挨着的那个可见窗口），
    // 覆盖层插到两者之间。已经在正上方时什么都不做。
    // show=true 顺带显示（SWP_SHOWWINDOW）：不用 ShowWindow，它会先把窗口提到最上层，
    // 应用在后台时覆盖层就会浮在别的程序上面。
    // 教训一（2026-11-29 14:23 真机）：应用自己就是前台窗口时，本进程是后台进程。这时覆盖层如果
    // 已经在应用正下方，把应用挪到覆盖层后面只是相邻互换，碰不到任何别的窗口。
    // （早先无条件这么做、覆盖层却在别处时，应用就被拽到别的窗口底下——"失焦就最小化"。）
    // 教训二（14:34 / 14:37 / 14:44 三次真机，用户从别的窗口切回应用就复现）：应用在前台时它
    // 上面没有可见窗口，旧代码走 HWND_TOP——对后台进程的**可见**窗口这一下完全不生效（覆盖层
    // 停在应用下面 2~3 位，每 250ms 复查也是白跑，用户一直看原画；只有引擎崩溃重启、新覆盖层
    // 恰好建在应用正下方时才靠互换蒙对）。隐藏窗口实验（zhidden_probe.py）量出来的规则：
    //   · 以某个具体窗口为基准插入：后台进程也有效（往上提也有效）；
    //   · HWND_TOP：隐藏窗口有效，可见窗口无效。
    // 所以现在：上面有可见窗口 → 以它为基准；上面没人 → 先置顶再取消置顶（取消置顶时系统把
    // 窗口放回普通带最上面 = 应用上面）；最后校验，没贴上再退到"以应用为基准 + 相邻互换"。
    void placeAboveTarget(bool show)
    {
        if (!hwnd_ || !target_ || !IsWindow(target_)) return;
        const bool targetTopmost = (GetWindowLongPtrW(target_, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
        // 保险：生产模式下覆盖层绝不能停留在置顶带（会浮在别的程序上面 = "叠层"）。下面的"置顶再
        // 取消"万一第二步没生效，这里每次复查都会再摘一次。
        if (exclude_ && !targetTopmost
            && (GetWindowLongPtrW(hwnd_, GWL_EXSTYLE) & WS_EX_TOPMOST))
            SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        // 已经贴在应用正上方、也不需要显示：什么都不做。SetWindowPos 以别的线程的窗口为基准时，
        // 会同步通知那个线程——本线程要一直保持响应（鼠标转交、光标），不能每 250ms 白跑一趟。
        if (visibleNeighbor(hwnd_, GW_HWNDNEXT) == target_ && (!show || IsWindowVisible(hwnd_))) return;
        // 基准 = 应用上面紧挨着的那个"可见"窗口。拿隐藏窗口当基准 SetWindowPos 会被系统拒绝
        // （ERROR_ACCESS_DENIED；2026-11-29 实验，应用在最上层时基准正好就是 "IME" 窗口）。
        HWND above = visibleNeighbor(target_, GW_HWNDPREV);
        if (above == hwnd_) above = visibleNeighbor(hwnd_, GW_HWNDPREV);
        // 应用不在置顶带时，不跨进置顶带：基准是置顶窗口就当作"上面没人"
        if (above && !targetTopmost && (GetWindowLongPtrW(above, GWL_EXSTYLE) & WS_EX_TOPMOST))
            above = nullptr;
        const UINT keep = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER;
        if (above) {
            SetWindowPos(hwnd_, above, 0, 0, 0, 0, keep | (show ? SWP_SHOWWINDOW : 0));
        } else if (targetTopmost) {
            SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, keep | (show ? SWP_SHOWWINDOW : 0));
        } else {
            // 两步紧挨着：中间那一瞬是置顶，但此刻应用就在普通带最上面，画面位置和最终结果一样。
            // （实测台 exclude_=false 本来就是置顶的：只做第一步。）
            SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, keep | (show ? SWP_SHOWWINDOW : 0));
            if (exclude_) SetWindowPos(hwnd_, HWND_NOTOPMOST, 0, 0, 0, 0, keep);
        }
        if (visibleNeighbor(hwnd_, GW_HWNDNEXT) != target_) {
            // 没贴上：以应用为基准把覆盖层放到它正下方（后台进程也有效），再相邻互换
            SetWindowPos(hwnd_, target_, 0, 0, 0, 0, keep);
            if (visibleNeighbor(hwnd_, GW_HWNDPREV) == target_)
                SetWindowPos(target_, hwnd_, 0, 0, 0, 0, keep);
        }
        if (show) actualVisible_ = (GetWindowLongPtrW(hwnd_, GWL_STYLE) & WS_VISIBLE) != 0;
    }

    // 应用最小化时覆盖层不跟着去 -32000：藏起来，等应用还原、且引擎这时仍要它显示时再出来
    void syncWithTargetState()
    {
        if (!hwnd_ || !target_ || !IsWindow(target_)) return;
        if (IsIconic(target_)) {
            if (IsWindowVisible(hwnd_)) {
                ShowWindow(hwnd_, SW_HIDE);
                actualVisible_ = false;
                logLine("overlay: hidden (target minimized)");
            }
        } else if (wantVisible_ && !IsWindowVisible(hwnd_) && !staleHidden_.load(std::memory_order_relaxed)) {
            placeAboveTarget(true);
            logLine("overlay: shown (target restored)");
        }
    }

    // 复显评估（2026-11-30「全屏化边缘叠窗」修复）：藏起后必须等三件事齐了才露面——
    //   ① 呈现尺寸已追上窗口矩形（交换链不再被 DWM 拉伸）；
    //   ② 窗口矩形变化风暴已安静 ≥250ms（DWM 的全屏/最大化动画会让窗口视觉边界比
    //      GetWindowRect 晚几百毫秒到位——旧代码立即按最终矩形贴上去 = 应用画面还在
    //      动画中，两套边缘同屏 = "边缘叠窗"）；
    //   ③ 露面前先按当前矩形把镂空重算好（洞的去抖是 40ms，早于安静期，旧代码露面时
    //      可能还挂着旧洞位）。
    // 条件没齐就 100ms 步进复评（kFreshTimer），齐了立即露。
    void freshEval_(HWND h)
    {
        if (!staleHidden_) {
            KillTimer(h, kFreshTimer);
            return;
        }
        const bool sizeSettled
            = presentedW_.load(std::memory_order_relaxed) == rectW_
              && presentedH_.load(std::memory_order_relaxed) == rectH_;
        const bool quiet = GetTickCount64() - lastMoveTick_ >= kFreshQuietMs;
        const bool wantShow = wantVisible_.load(std::memory_order_relaxed)
                              && !(target_ && IsIconic(target_));
        if (!sizeSettled || !quiet || !wantShow) {
            SetTimer(h, kFreshTimer, 100, nullptr);
            return;
        }
        KillTimer(h, kFreshTimer);
        staleHidden_ = false;
        applyExcludeRegion(); // 先重算洞（当前矩形），再露面
        placeAboveTarget(true);
        logLine("overlay: shown (settled: size+region+quiet %dms)",
                int(GetTickCount64() - lastMoveTick_));
    }

    static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l)
    {
        OverlayWindow* self = nullptr;
        if (m == WM_NCCREATE) {
            self = static_cast<OverlayWindow*>(
                reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<OverlayWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        }
        if (!self) return DefWindowProcW(h, m, w, l);
        switch (m) {
        case WM_APP_MOVE:
            self->syncWithTargetState();
            if (self->target_ && IsIconic(self->target_)) return 0; // 最小化期间不动覆盖层
            self->lastMoveTick_ = GetTickCount64(); // 复显的"安静期"起点（全屏化时 LOCATIONCHANGE 会连发）
            if (w && !self->staleHidden_ && IsWindowVisible(h)) {
                // 尺寸变了：交换链里还是旧尺寸画面（会被 DWM 拉伸，烘焙面板错位 = "叠层"）。
                // 先藏起来；安静期后（WM_APP_FRESH/kFreshTimer）补回来。
                ShowWindow(h, SW_HIDE);
                self->actualVisible_ = false;
                self->staleHidden_ = true;
                logLine("overlay: hidden (window resizing)");
            }
            SetWindowPos(h, nullptr, self->rectX_, self->rectY_, self->rectW_, self->rectH_,
                         SWP_NOACTIVATE | SWP_NOZORDER);
            if (self->staleHidden_) SetTimer(h, kFreshTimer, kFreshQuietMs, nullptr);
            // 窗口矩形变了：洞按屏幕坐标存，窗口相对位置必须重算——但不是每次移动都重算。
            // 拖动应用窗口时这条消息以鼠标回报率的频率涌来（2026-11-29 13:31 实测 ~500 次/秒，
            // 一次拖动 = 上千次 SetWindowRgn 改一个正在逐帧呈现的 flip 窗口的可见区域）。
            // 纯平移时洞的窗口相对偏移其实不变；重算去抖到停下来 40ms 后做一次，1Hz 定时器兜底。
            self->regionApplied_ = false;
            SetTimer(h, kRegionTimer, kRegionSettleMs, nullptr);
            return 0;
        case WM_APP_VIS:
            if (w == 0) {
                if (IsWindowVisible(h)) logLine("overlay: hidden");
                ShowWindow(h, SW_HIDE);
                self->actualVisible_ = false;
            } else if (self->target_ && IsIconic(self->target_)) {
                // 应用最小化着：先不显示，还原时 syncWithTargetState 会补上
            } else if (self->staleHidden_.load(std::memory_order_relaxed)) {
                // 在等新尺寸画面（窗口刚改过大小）：WM_APP_FRESH 会补显示
            } else {
                if (!IsWindowVisible(h)) logLine("overlay: shown");
                self->placeAboveTarget(true);
            }
            return 0;
        case WM_APP_ZCHECK:
            if (IsWindowVisible(h)) self->placeAboveTarget(false);
            return 0;
        case WM_APP_FRESH:
            self->freshEval_(h);
            return 0;
        case WM_TIMER:
            if (w == kZTimer) {
                if (IsWindowVisible(h)) self->placeAboveTarget(false);
                self->applyExcludeRegion();
            } else if (w == kRegionTimer) {
                KillTimer(h, kRegionTimer);
                self->applyExcludeRegion();
            } else if (w == kFreshTimer) {
                self->freshEval_(h); // 复显条件没齐时 100ms 步进复评
            }
            return 0;
        case WM_APP_EXCLUDE:
            self->applyExcludeRegion();
            return 0;
        case WM_DISPLAYCHANGE:
            if (IsWindowVisible(h)) self->placeAboveTarget(false);
            return 0;
        case WM_SETCURSOR:
            // 必须由本线程（覆盖层线程）自己 SetCursor。光标归「鼠标所在窗口的线程」管：
            // 之前把 WM_SETCURSOR 转交给应用窗口、让 Chromium 去 SetCursor 是无效的——
            // 鼠标不在它的窗口上，它设了也不上屏（2026-11-29 实测：别的线程 SetCursor 后
            // GetCursorInfo 纹丝不动）。页面在视频上的光标是 CSS auto = 箭头，所以这里给箭头。
            SetCursor(self->arrowCursor_ ? self->arrowCursor_
                                         : LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        case WM_MOUSELEAVE:
            self->forwardLeave();
            return 0;
        default:
            if (m >= WM_MOUSEMOVE && m <= WM_MOUSEHWHEEL && self->forwardMouse(h, m, w, l)) return 0;
            return DefWindowProcW(h, m, w, l);
        }
    }

    // ---- 鼠标转交（仅覆盖层线程）----
    // 覆盖层不是真正的鼠标穿透：系统只对 WS_EX_LAYERED+WS_EX_TRANSPARENT 的窗口跳过 hit-test
    // （2026-11-29 实测：TRANSPARENT 单独、加 NOREDIRECTIONBITMAP 都不穿透），而 flip 交换链不能放在
    // layered 窗口上。结果是鼠标落在游戏画面上时被覆盖层截住，到不了应用——只有挖洞的地方能点。
    // 所以覆盖层把收到的鼠标消息转交给应用窗口。
    // 鼠标离开覆盖层：给应用补一个"在窗口外"的移动，让它清掉悬停态
    void forwardLeave()
    {
        trackingMouse_ = false;
        if (target_ && IsWindow(target_))
            PostMessageW(target_, WM_MOUSEMOVE, 0, MAKELPARAM(-10000, -10000));
    }

    bool forwardMouse(HWND h, UINT m, WPARAM w, LPARAM l)
    {
        if (!target_ || !IsWindow(target_)) return false;
        if (!trackingMouse_) { // 只要还在覆盖层上就收 WM_MOUSELEAVE
            TRACKMOUSEEVENT tme{sizeof(TRACKMOUSEEVENT), TME_LEAVE, h, 0};
            trackingMouse_ = TrackMouseEvent(&tme) != FALSE;
        }
        const bool wheel = (m == WM_MOUSEWHEEL || m == WM_MOUSEHWHEEL);
        POINT pt{};
        pt.x = static_cast<short>(LOWORD(l)); // 滚轮消息带的是屏幕坐标，其余是覆盖层客户区坐标
        pt.y = static_cast<short>(HIWORD(l));
        if (wheel) {
            PostMessageW(target_, m, w, MAKELPARAM(pt.x, pt.y));
            return true;
        }
        pt.x += rectX_;
        pt.y += rectY_;
        const bool down = (m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN || m == WM_MBUTTONDOWN
                           || m == WM_XBUTTONDOWN);
        const bool up = (m == WM_LBUTTONUP || m == WM_RBUTTONUP || m == WM_MBUTTONUP
                         || m == WM_XBUTTONUP);
        // 按下时抓捕获：拖出覆盖层后移动/松开仍然转交得出去（否则应用会卡在"一直按住"）
        if (down) {
            SetCapture(h);
            // 覆盖层是 NOACTIVATE：点它系统不会激活应用。点游戏画面 = 要跟应用交互，
            // 应用不在前台时把它带到前台（系统拒绝就算了，不影响转交）。
            if (GetForegroundWindow() != target_) SetForegroundWindow(target_);
        }

        // 这一点落在应用的客户区还是非客户区（标题栏/边框）由应用自己判
        DWORD_PTR res = 0;
        LRESULT hit = HTCLIENT;
        if (SendMessageTimeoutW(target_, WM_NCHITTEST, 0, MAKELPARAM(pt.x, pt.y), SMTO_ABORTIFHUNG, 50,
                                &res))
            hit = static_cast<LRESULT>(res);

        // 标题栏按钮（最小化 / 最大化 / 关闭）不能靠转交点击：系统是靠"按下 → 跟踪 → 松开"的
        // 模态循环做这几个按钮的，而鼠标捕获在覆盖层上，应用那边收不到跟踪用的移动和松开
        // （2026-11-29 用户反馈"右上角的最大化根本点不了"）。按下时不转交，记下是哪个按钮；
        // 松开时直接发对应的系统命令。
        if (down && (hit == HTMINBUTTON || hit == HTMAXBUTTON || hit == HTCLOSE)) {
            pendingHit_ = hit;
            pendingSys_ = hit == HTMINBUTTON ? SC_MINIMIZE
                          : hit == HTCLOSE   ? SC_CLOSE
                                             : (IsZoomed(target_) ? SC_RESTORE : SC_MAXIMIZE);
            return true;
        }
        // 标题栏双击 = 最大化 / 还原（系统对真实标题栏就是这么做的）
        if (down && hit == HTCAPTION) {
            const DWORD now = GetTickCount();
            const int dx = pt.x > capDownPt_.x ? pt.x - capDownPt_.x : capDownPt_.x - pt.x;
            const int dy = pt.y > capDownPt_.y ? pt.y - capDownPt_.y : capDownPt_.y - pt.y;
            if (now - capDownTick_ <= GetDoubleClickTime() && dx <= 4 && dy <= 4) {
                PostMessageW(target_, WM_SYSCOMMAND, IsZoomed(target_) ? SC_RESTORE : SC_MAXIMIZE, 0);
                swallowUp_ = true;
                capDownTick_ = 0;
                return true;
            }
            capDownTick_ = now;
            capDownPt_ = pt;
        }
        if (up) {
            const bool lastUp = !(w & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2));
            if (pendingSys_) {
                // 松开时已经不在那个按钮上了（按住拖走）：取消，不发命令
                if (hit == pendingHit_) PostMessageW(target_, WM_SYSCOMMAND, pendingSys_, 0);
                pendingSys_ = 0;
                if (lastUp && GetCapture() == h) ReleaseCapture();
                return true;
            }
            if (swallowUp_) {
                swallowUp_ = false;
                if (lastUp && GetCapture() == h) ReleaseCapture();
                return true;
            }
            if (lastUp && GetCapture() == h) ReleaseCapture();
        }

        if (hit == HTCLIENT || hit == HTNOWHERE || hit == HTTRANSPARENT) {
            ScreenToClient(target_, &pt);
            PostMessageW(target_, m, w, MAKELPARAM(pt.x, pt.y));
            return true;
        }
        // 非客户区：换成对应的 NC 消息（拖动标题栏照常可用——应用的 DefWindowProc 会自己抢走捕获）。
        // WM_MOUSEMOVE(0x200)/WM_LBUTTONDOWN(0x201)… ↔ WM_NCMOUSEMOVE(0xA0)/WM_NCLBUTTONDOWN(0xA1)…
        PostMessageW(target_, m - 0x160, MAKEWPARAM(hit, HIWORD(w)), MAKELPARAM(pt.x, pt.y));
        return true;
    }

    // 镂空区域应用（仅覆盖层线程调用）：屏幕物理像素 → 窗口客户区相对。
    // 空表 = SetWindowRgn(nullptr) 清除 region（恢复完整矩形）。
    // 只在矩形真的变了时才调 SetWindowRgn：1Hz 兜底定时器每次都重设同一个区域，等于在
    // 呈现线程逐帧 Present 的同时每秒无故改一次可见区域（2026-11-29 真机在驱动里崩溃后收紧）。
    void applyExcludeRegion()
    {
        if (!hwnd_) return;
        std::vector<RECT> rects;
        {
            std::lock_guard<std::mutex> lock(exclMutex_);
            rects = exclRects_;
        }
        // 标题栏三个按键（最小化/最大化/关闭）也镂空：它们的悬停高亮是 DWM 画的，前提是
        // 鼠标物理落在应用窗口上——覆盖层盖住标题栏时 DWM 永远看不到鼠标（2026-11-29 用户
        // 反馈"没有悬停示意"）。镂空后鼠标物理落在真实按键上：高亮/按下/点击全部走原生
        // 路径，不再依赖转发。实测台模式（exclude_=false）不镂空（条码必须完整）。
        if (exclude_ && target_ && IsWindow(target_)) {
            RECT cb{};
            if (SUCCEEDED(DwmGetWindowAttribute(target_, DWMWA_CAPTION_BUTTON_BOUNDS,
                                                &cb, sizeof(cb)))) {
                RECT wr{};
                GetWindowRect(target_, &wr);
                RECT cap{wr.left + cb.left, wr.top + cb.top,
                         wr.left + cb.right, wr.top + cb.bottom};
                RECT ov{rectX_, rectY_, rectX_ + rectW_, rectY_ + rectH_};
                IntersectRect(&cap, &cap, &ov);
                if (cap.right > cap.left && cap.bottom > cap.top) rects.push_back(cap);
            }
        }
        if (regionApplied_ && rects.size() == appliedRects_.size()) {
            bool same = true; // RECT 没有 operator==：逐字段比
            for (size_t i = 0; i < rects.size() && same; ++i)
                same = rects[i].left == appliedRects_[i].left && rects[i].top == appliedRects_[i].top
                    && rects[i].right == appliedRects_[i].right
                    && rects[i].bottom == appliedRects_[i].bottom;
            if (same) return;
        }
        HRGN rgn = nullptr;
        if (!rects.empty()) {
            RECT self{0, 0, rectW_, rectH_};
            rgn = CreateRectRgnIndirect(&self);
            for (const RECT& r : rects) {
                RECT local{r.left - rectX_, r.top - rectY_, r.right - rectX_,
                           r.bottom - rectY_};
                HRGN hole = CreateRectRgnIndirect(&local);
                CombineRgn(rgn, rgn, hole, RGN_DIFF);
                DeleteObject(hole);
            }
        }
        // 失败仅告警级（功能降级非致命）；rgn 所有权转移给系统或就地回收。
        // bRedraw=FALSE：不触发整窗重绘（呈现是连续的，下一拍自然会画新区域）
        if (SetWindowRgn(hwnd_, rgn, FALSE)) {
            regionApplied_ = true;
            appliedRects_ = rects;
            logLine("overlay: region applied (%u hole%s)", unsigned(rects.size()),
                    rects.size() == 1 ? "" : "s");
        } else {
            if (rgn) DeleteObject(rgn);
        }
    }

    static constexpr UINT WM_APP_MOVE = WM_APP + 1;
    static constexpr UINT WM_APP_VIS = WM_APP + 2;
    static constexpr UINT WM_APP_EXCLUDE = WM_APP + 3;
    static constexpr UINT WM_APP_ZCHECK = WM_APP + 4;
    static constexpr UINT WM_APP_FRESH = WM_APP + 5;
    static constexpr UINT_PTR kZTimer = 1;         // 250ms：Z 序复查 + 洞兜底重算
    static constexpr UINT_PTR kRegionTimer = 2;    // 窗口移动停稳后的洞重算（去抖）
    static constexpr UINT_PTR kFreshTimer = 3;     // 复显条件的步进复评
    static constexpr UINT kRegionSettleMs = 40;
    static constexpr ULONGLONG kFreshQuietMs = 250; // 复显前要求矩形变化风暴安静这么久（DWM 动画）

    inline static OverlayWindow* current_ = nullptr; // WinEventHook 回调入口（引擎单覆盖层实例）

    HWND target_ = nullptr;
    HWND hwnd_ = nullptr;
    bool exclude_ = true;
    HANDLE thread_ = nullptr;
    HANDLE ready_ = nullptr;
    HANDLE stop_ = nullptr;
    HWINEVENTHOOK hook_ = nullptr;
    HWINEVENTHOOK destroyHook_ = nullptr;
    HWINEVENTHOOK fgHook_ = nullptr;
    std::mutex exclMutex_;
    std::vector<RECT> exclRects_;
    std::vector<RECT> appliedRects_; // 已应用到窗口的区域（仅覆盖层线程读写）
    bool regionApplied_ = false;     // 上次 SetWindowRgn 成功过（窗口矩形变化后由调用方失效）
    bool trackingMouse_ = false;     // 已请求 WM_MOUSELEAVE
    HCURSOR arrowCursor_ = nullptr;  // 类光标 + WM_SETCURSOR 用（覆盖层线程）
    UINT pendingSys_ = 0;           // 鼠标正按在标题栏按钮上：松开时发这条 WM_SYSCOMMAND
    LRESULT pendingHit_ = 0;        // 按下时所在的标题栏按钮
    bool swallowUp_ = false;         // 这次松开只配上面的命令/双击，不转交
    DWORD capDownTick_ = 0;          // 上次在标题栏上按下的时刻/位置（判双击）
    POINT capDownPt_{};
    std::atomic<int> rectX_{0}, rectY_{0}, rectW_{0}, rectH_{0};
    std::atomic<bool> rectDirty_{false};
    std::atomic<bool> wantVisible_{true};
    ULONGLONG lastMoveTick_ = 0; // 最近一次窗口矩形变化（复显安静期的起点；仅覆盖层线程）
    std::atomic<bool> actualVisible_{false};
    std::atomic<bool> staleHidden_{false};      // 尺寸变化后、呈现尺寸追上前的临时隐藏
    std::atomic<int> presentedW_{-1};
    std::atomic<int> presentedH_{-1};
};

} // namespace xs::present
