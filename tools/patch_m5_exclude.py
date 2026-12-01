# -*- coding: utf-8 -*-
# M5：excludeRects 镂空接线（overlay SetWindowRgn + engine_app 配置驱动）
import io

def patch(path, reps):
    s = io.open(path, encoding='utf-8').read()
    for tag, old, new in reps:
        assert s.count(old) == 1, f'{path}: {tag}'
        s = s.replace(old, new)
    io.open(path, 'w', encoding='utf-8', newline='').write(s)
    print(path, len(reps))

patch('engine/src/present/overlay.h', [
    ('includes',
     '''#include <windows.h>''',
     '''#include <windows.h>

#include <memory>
#include <mutex>
#include <vector>'''),
    ('setExcludeRects',
     '''    void setVisible(bool v)''',
     '''    // 镂空矩形（M5，§6.9 excludeRects）：屏幕物理像素坐标。跨线程发布快照，
    // 覆盖层线程 1Hz 定时器应用 SetWindowRgn（呈现线程只写快照，不碰 hwnd）。
    void setExcludeRects(const std::vector<RECT>& rects)
    {
        std::lock_guard<std::mutex> lock(exclMutex_);
        exclRects_ = rects;
    }

    void setVisible(bool v)'''),
    ('wm timer',
     '''        case WM_TIMER:
            if (w == 1) self->assertZOrder();
            return 0;''',
     '''        case WM_TIMER:
            if (w == 1) {
                self->assertZOrder();
                self->applyExcludeRegion();
            }
            return 0;'''),
    ('apply fn',
     '''    static constexpr UINT WM_APP_MOVE = WM_APP + 1;''',
     '''    // 镂空区域应用（仅覆盖层线程调用）：屏幕物理像素 → 窗口客户区相对。
    // 空表 = SetWindowRgn(nullptr) 清除 region（恢复完整矩形）。
    void applyExcludeRegion()
    {
        if (!hwnd_) return;
        std::vector<RECT> rects;
        {
            std::lock_guard<std::mutex> lock(exclMutex_);
            rects = exclRects_;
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
        // 失败仅告警级（功能降级非致命）；rgn 所有权转移给系统或就地回收
        if (!SetWindowRgn(hwnd_, rgn, TRUE)) {
            if (rgn) DeleteObject(rgn);
        }
    }

    static constexpr UINT WM_APP_MOVE = WM_APP + 1;'''),
    ('members',
     '''    HWINEVENTHOOK destroyHook_ = nullptr;''',
     '''    HWINEVENTHOOK destroyHook_ = nullptr;
    std::mutex exclMutex_;
    std::vector<RECT> exclRects_;'''),
])

# engine_app：presentLoop 配置驱动（Rect 类型 = config.h 的定义）
patch('engine/src/engine_app.h', [
    ('present loop',
     '''            present_.tick(*cfg);
            overlayVisible_ = cfg->enabled && !cfg->paused;

            // M3.4 黑场计时''',
     '''            present_.tick(*cfg);
            overlayVisible_ = cfg->enabled && !cfg->paused;

            // M5：excludeRects 镂空（抽屉等页面 UI 透出；快照发布跨线程安全）
            if (cfg->excludeRects != lastExcludeRects_) {
                lastExcludeRects_ = cfg->excludeRects;
                std::vector<RECT> rects;
                for (const auto& r : cfg->excludeRects) {
                    rects.push_back({LONG(r.x), LONG(r.y), LONG(r.x + r.w), LONG(r.y + r.h)});
                }
                overlay_.setExcludeRects(rects);
            }

            // M3.4 黑场计时'''),
    ('members',
     '''    int64_t blackSinceUs_ = 0;   // M3.4：黑场起始（µs；0=非黑）''',
     '''    int64_t blackSinceUs_ = 0;   // M3.4：黑场起始（µs；0=非黑）
    std::vector<protocol::Rect> lastExcludeRects_; // 镂空去重（M5）'''),
])

print('M5 EXCLUDE RECT DONE')
