# -*- coding: utf-8 -*-
# 真机体验修复批：双标题栏 / 抽屉忙指针 / 镂空坐标 / 切镜阈值实测分布
import io

def patch(path, reps):
    s = io.open(path, encoding='utf-8').read()
    n = 0
    for tag, old, new in reps:
        if new in s:
            continue
        assert s.count(old) == 1, f'{path}: {tag}'
        s = s.replace(old, new)
        n += 1
    io.open(path, 'w', encoding='utf-8', newline='').write(s)
    print(path, n)

# 1) 双标题栏根因：WGC 采集含标题栏的整窗，覆盖层却定位在客户区原点 →
#    采集画面（含标题栏）叠在客户区顶部 = 双标题栏错位。改 GetWindowRect 对齐整窗。
patch('engine/src/present/overlay.h', [
    ('follow rect window',
     '''    // 目标窗口当前屏幕矩形（PMv2 进程下 GetClientRect+ClientToScreen 即物理像素），
    // PostMessage 应用到覆盖层。WinEventHook 回调在本线程执行。
    void followTargetRect()
    {
        if (!target_ || !IsWindow(target_)) return;
        RECT rc{};
        if (!GetClientRect(target_, &rc)) return;
        POINT tl{rc.left, rc.top};
        ClientToScreen(target_, &tl);
        rectX_ = tl.x;
        rectY_ = tl.y;
        rectW_ = int(rc.right - rc.left);
        rectH_ = int(rc.bottom - rc.top);
        if (hwnd_) PostMessageW(hwnd_, WM_APP_MOVE, 0, 0);
    }''',
     '''    // 目标窗口当前屏幕矩形（PMv2 进程下即物理像素），PostMessage 应用到覆盖层。
    // WinEventHook 回调在本线程执行。
    // 必须用 GetWindowRect（整窗含标题栏）：WGC 采集的是整窗画面（含标题栏），
    // 客户区定位会让采集画面错位一个标题栏高度 = 双标题栏（真机截图实证）。
    void followTargetRect()
    {
        if (!target_ || !IsWindow(target_)) return;
        RECT rc{};
        if (!GetWindowRect(target_, &rc)) return;
        rectX_ = rc.left;
        rectY_ = rc.top;
        rectW_ = int(rc.right - rc.left);
        rectH_ = int(rc.bottom - rc.top);
        if (hwnd_) PostMessageW(hwnd_, WM_APP_MOVE, 0, 0);
    }'''),
])

patch('engine/src/engine_app.h', [
    ('initial rect comment',
     '''        } else {
            GetClientRect(target, &rc);
            if (!ring_.init(device11_, UINT(rc.right - rc.left), UINT(rc.bottom - rc.top))) {''',
     '''        } else {
            // 整窗尺寸（WGC 采集含标题栏；覆盖层按 GetWindowRect 对齐）
            GetWindowRect(target, &rc);
            if (!ring_.init(device11_, UINT(rc.right - rc.left), UINT(rc.bottom - rc.top))) {'''),
    ('overlay start rect',
     '''        // 覆盖层（屏幕物理像素矩形；初始位置由覆盖层线程的 followTargetRect 再校正，
        // 此处 ClientToScreen 给出正确起点——审阅门 P0-2）
        POINT origin{rc.left, rc.top};
        ClientToScreen(target, &origin);
        if (!overlay_.start(target, origin.x, origin.y, int(rc.right - rc.left),
                            int(rc.bottom - rc.top))) {''',
     '''        // 覆盖层（屏幕物理像素矩形；初始位置由覆盖层线程的 followTargetRect 再校正，
        // 整窗矩形对齐 WGC 采集——审阅门 P0-2 + 真机双标题栏修复）
        RECT wrc{};
        GetWindowRect(target, &wrc);
        if (!overlay_.start(target, wrc.left, wrc.top, int(wrc.right - wrc.left),
                            int(wrc.bottom - wrc.top))) {'''),
])

# 2) 抽屉：显式 default 光标（页面 busy 指针不再盖到我们面板）
#    + reportRect 改屏幕绝对（window.screenX/Y + viewport rect，×dpr = 物理屏幕坐标）
patch('app/drawer_script.ts', [
    ('cursor',
     '''    '#xs-drawer{position:fixed;top:12px;right:12px;width:260px;z-index:2147483647;',
    'background:rgba(20,22,28,.94);color:#e8e8ee;font:12px/1.5 system-ui,sans-serif;',
    'border-radius:10px;padding:12px 14px;box-shadow:0 4px 20px rgba(0,0,0,.5);',
    'user-select:none;display:none}',
''',
     '''    '#xs-drawer{position:fixed;top:12px;right:12px;width:260px;z-index:2147483647;',
    'background:rgba(20,22,28,.94);color:#e8e8ee;font:12px/1.5 system-ui,sans-serif;',
    'border-radius:10px;padding:12px 14px;box-shadow:0 4px 20px rgba(0,0,0,.5);',
    'user-select:none;display:none;cursor:default}',
'''),
    ('rect screen absolute',
     '''  function reportRect() {
    var r = d.getBoundingClientRect();
    send({
      _drawerRect: { x: r.left, y: r.top, w: r.width, h: r.height },
      _dpr: window.devicePixelRatio || 1,
    });
  }''',
     '''  function reportRect() {
    // 屏幕绝对坐标（overlay = 整窗矩形；viewport rect + window 原点 = 屏幕 CSS px）
    var r = d.getBoundingClientRect();
    send({
      _drawerRect: {
        x: (window.screenX || 0) + r.left,
        y: (window.screenY || 0) + r.top,
        w: r.width,
        h: r.height,
      },
      _dpr: window.devicePixelRatio || 1,
    });
  }'''),
])

# 3) 切镜阈值实测分布：runCriteriaOnce 加 2s 节流的统计行（stderr → launcher 日志）
patch('engine/src/engine_app.h', [
    ('stats log',
     '''        if (verdict.dup) counters_.dupCount.fetch_add(1, std::memory_order_relaxed);
        if (verdict.stall) counters_.stallCount.fetch_add(1, std::memory_order_relaxed);
        if (verdict.cut) counters_.cutCount.fetch_add(1, std::memory_order_relaxed);''',
     '''        // M5 实测分布（2s 节流）：真实串流内容的 meanDiff/strongTile/coh 分布
        // 是 θ_coh/切镜阈值校准的数据源（附录 B"实验"口径的兑现）
        {
            static int64_t lastStat = 0;
            const int64_t nowMs = GetTickCount64();
            if (nowMs - lastStat > 2000) {
                lastStat = nowMs;
                logLine("M5 stats: md=%.4f strong=%.3f coh=%.3f cost=%.3f occ=%.3f "
                        "maxFlow=%.1f dup=%d cut=%d stall=%d",
                        fs.meanDiff, fs.strongTileRatio, fs.coherence, fs.costHighRatio,
                        fs.occlusionRatio, fs.maxAbsFlowPx, int(verdict.dup),
                        int(verdict.cut), int(verdict.stall));
            }
        }
        if (verdict.dup) counters_.dupCount.fetch_add(1, std::memory_order_relaxed);
        if (verdict.stall) counters_.stallCount.fetch_add(1, std::memory_order_relaxed);
        if (verdict.cut) counters_.cutCount.fetch_add(1, std::memory_order_relaxed);'''),
])

print('REAL-MACHINE FIX BATCH DONE')
