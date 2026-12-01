// xflow — 入口。
//
// 约定（设计文档附录 A.1）：stdout 只写 JSON 行且每行写后立即 flush（协议通道）；
// stderr 写人类可读日志。
//
//   --hwnd <句柄>   live 模式（应用 spawn 用）：采集目标窗口 → 帧槽环 → 覆盖层直通呈现
//   --version       stdout 一行 {"type":"version",...}
//   --self-test     内建自检（契约表不变量），stdout 一行 selfTestResult
//   --hw-test       本机硬件验收（M1）：见 hw_test.h
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <thread>
#include <atomic>
#include <string>
#include <string_view>

#include <windows.h>

#include "common/com.h"
#include "common/crash_dump.h"
#include "common/log.h"
#include "common/qpc.h"
#include "engine_app.h"
#include "hw_test.h"
#include "resize_test.h"
#include "latency_test.h"
#include "version.h"

namespace {

bool validIdentifier(std::string_view s)
{
    if (s.empty()) return false;
    const auto front = static_cast<unsigned char>(s.front());
    if (!(std::isalpha(front) || front == '_')) return false;
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (!(std::isalnum(u) || u == '_')) return false;
    }
    return true;
}

int checkContractTable(const char* tableName, const char* const* keys, std::size_t count)
{
    int problems = 0;
    if (count == 0) {
        std::fprintf(stderr, "self-test: %s: empty table\n", tableName);
        return 1;
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (!validIdentifier(keys[i])) {
            std::fprintf(stderr, "self-test: %s[%zu]: invalid identifier '%s'\n", tableName, i,
                         keys[i]);
            ++problems;
        }
        for (std::size_t j = i + 1; j < count; ++j) {
            if (std::string_view(keys[i]) == std::string_view(keys[j])) {
                std::fprintf(stderr, "self-test: %s: duplicate '%s'\n", tableName, keys[i]);
                ++problems;
            }
        }
    }
    return problems;
}

int selfTest()
{
    int problems = 0;
    problems += checkContractTable("telemetryKeys", xs::contract::kTelemetryKeys,
                                   xs::contract::countOf(xs::contract::kTelemetryKeys));
    problems += checkContractTable("modeNames", xs::contract::kModeNames,
                                   xs::contract::countOf(xs::contract::kModeNames));
    problems += checkContractTable("messageTypes", xs::contract::kMessageTypes,
                                   xs::contract::countOf(xs::contract::kMessageTypes));
    problems += checkContractTable("eventNames", xs::contract::kEventNames,
                                   xs::contract::countOf(xs::contract::kEventNames));
    problems += checkContractTable("readyFields", xs::contract::kReadyFields,
                                   xs::contract::countOf(xs::contract::kReadyFields));
    problems += checkContractTable("configKeys", xs::contract::kConfigKeys,
                                   xs::contract::countOf(xs::contract::kConfigKeys));
    if (std::string_view(XS_VERSION).empty()) {
        std::fprintf(stderr, "self-test: version string is empty\n");
        ++problems;
    }

    std::printf("{\"type\":\"selfTestResult\",\"ok\":%s,\"version\":\"%s\",\"problems\":%d,"
                "\"tables\":{\"telemetryKeys\":%zu,\"modeNames\":%zu,\"messageTypes\":%zu,"
                "\"eventNames\":%zu,\"readyFields\":%zu,\"configKeys\":%zu}}\n",
                problems == 0 ? "true" : "false", XS_VERSION, problems,
                xs::contract::countOf(xs::contract::kTelemetryKeys),
                xs::contract::countOf(xs::contract::kModeNames),
                xs::contract::countOf(xs::contract::kMessageTypes),
                xs::contract::countOf(xs::contract::kEventNames),
                xs::contract::countOf(xs::contract::kReadyFields),
                xs::contract::countOf(xs::contract::kConfigKeys));
    std::fflush(stdout);
    return problems == 0 ? 0 : 1;
}

int printVersion()
{
    std::printf("{\"type\":\"version\",\"version\":\"%s\"}\n", XS_VERSION);
    std::fflush(stdout);
    return 0;
}

void printUsage()
{
    std::fprintf(stderr, "xflow (%s)\n", XS_VERSION);
    std::fprintf(stderr, "usage: xstreaming-engine.exe --hwnd <handle>\n");
    std::fprintf(stderr,
                 "       xstreaming-engine.exe --record=<file> [--record-frames=N] (with --hwnd)\n");
    std::fprintf(stderr,
                 "       xstreaming-engine.exe --replay=<file> (optional --hwnd)\n");
    std::fprintf(stderr, "       xstreaming-engine.exe --version | --self-test | --hw-test\n");
}

int runLive(HWND hwnd)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    xs::EngineApp app;
    const bool ok = app.run(hwnd);
    CoUninitialize();
    return ok ? 0 : 1;
}

} // namespace

static std::thread stubThread_;        // M3.5 stub 背景窗线程（退出前 join）
static std::atomic<HWND> stubHwnd{nullptr};

int main(int argc, char** argv)
{
    // 崩溃现场落盘（任何模式都装：live 是它的主战场，复现台靠它给出调用栈）
    xs::crash::install();

    // M3.5: --record=<file> (live recording, with --hwnd) / --replay=<file> (replay
    // source). Equals-form avoids conflict with --hwnd two-arg parsing; --replay
    // without --hwnd creates a stub backdrop window (overlay target).
    const auto argValue = [&](const char* name) -> std::string {
        const std::string prefix = std::string(name) + "=";
        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            if (a.rfind(prefix, 0) == 0) return a.substr(prefix.size());
        }
        return {};
    };
    const std::string recordPath = argValue("--record");
    const std::string replayPath = argValue("--replay");
    // --record-frames 已并入运行时配置（updateRecorder 统一管理，帧上限引擎侧定）；
    // 参数仍接受（CLI 兼容）但不再单独解析。
    if (!recordPath.empty() || !replayPath.empty()) {
        HWND hwnd = nullptr;
        for (int i = 1; i < argc; ++i) {
            if (std::string(argv[i]) == "--hwnd" && i + 1 < argc) {
                hwnd = reinterpret_cast<HWND>(
                    static_cast<intptr_t>(std::strtoull(argv[++i], nullptr, 0)));
            }
        }
        // Per-Monitor V2（审阅 P2-9：record/replay 路径与 live 同口径）
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        if (hwnd && !IsWindow(hwnd)) {
            std::fprintf(stderr, "--hwnd not a valid window\n");
            return 2;
        }
        if ((!replayPath.empty() || !recordPath.empty()) && !hwnd) {
            // stub backdrop with a flashing animation on its OWN thread with a
            // message pump: the main thread blocks inside app.run(), so a
            // same-thread window would never dispatch WM_TIMER/WM_PAINT, and a
            // static window never produces dirty rects (WGC delivers zero frames).
            stubThread_ = std::thread([] {
                WNDCLASSW wc{};
                // M3 审阅出口条件：录制需含 静止(重复帧)/切镜/正常运动/到达坑 四段
                // （判定要有区分度——此前闪色录制全 cut，对语义零区分度）。
                // 时间表（自 WM_CREATE 起）：A 0-8s 同色重绘(重复帧) B 8-14s 双色闪烁
                // (切镜) C 14-22s 移动方块(正常运动) D 22-25s 停绘(到达坑) 然后循环。
                wc.lpfnWndProc = [](HWND h, UINT m, WPARAM wp, LPARAM lp) -> LRESULT {
                    static DWORD t0 = 0;
                    static int bx = 40, by = 40, vx = 3, vy = 2;
                    switch (m) {
                    case WM_CREATE:
                        t0 = GetTickCount();
                        SetTimer(h, 1, 100, nullptr);
                        return 0;
                    case WM_TIMER: {
                        const DWORD el = GetTickCount() - t0;
                        const DWORD phase = el % 25000;
                        if (phase >= 14000 && phase < 22000) {
                            bx += vx;
                            by += vy;
                            RECT rc;
                            GetClientRect(h, &rc);
                            if (bx < 0 || bx > rc.right - 40) vx = -vx;
                            if (by < 0 || by > rc.bottom - 40) vy = -vy;
                        }
                        if (phase >= 22000) return 0; // D 段：不重绘（到达坑）
                        InvalidateRect(h, nullptr, FALSE);
                        return 0;
                    }
                    case WM_PAINT: {
                        PAINTSTRUCT ps;
                        HDC hdc = BeginPaint(h, &ps);
                        RECT rc;
                        GetClientRect(h, &rc);
                        const DWORD el = GetTickCount() - t0;
                        const DWORD phase = el % 25000;
                        COLORREF bg = RGB(0x44, 0x22, 0x88);
                        if (phase >= 8000 && phase < 14000) {
                            bg = (el / 100) % 2 ? RGB(0x22, 0x33, 0xAA) : RGB(0x44, 0x11, 0x88);
                        }
                        FillRect(hdc, &rc, CreateSolidBrush(bg));
                        if (phase >= 14000 && phase < 22000) {
                            HBRUSH b = CreateSolidBrush(RGB(0xEE, 0xCC, 0x22));
                            RECT box{bx, by, bx + 40, by + 40};
                            FillRect(hdc, &box, b);
                            DeleteObject(b);
                        }
                        EndPaint(h, &ps);
                        return 0;
                    }
                    default:
                        return DefWindowProcW(h, m, wp, lp);
                    }
                };
                wc.hInstance = GetModuleHandleW(nullptr);
                wc.lpszClassName = L"xs_replay_backdrop";
                RegisterClassW(&wc);
                // NOACTIVATE+TOOLWINDOW：不抢焦点、不进 Alt-Tab；缩到右下角
                HWND h = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                         wc.lpszClassName, L"xs-replay",
                                         WS_POPUP | WS_VISIBLE, GetSystemMetrics(SM_CXSCREEN)
                                                 - 340,
                                         GetSystemMetrics(SM_CYSCREEN) - 260, 320, 240,
                                         nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
                stubHwnd.store(h);
                MSG msg;
                while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
            });
            for (int i = 0; i < 200 && !stubHwnd.load(); ++i) Sleep(10); // 创建超时 2s
            hwnd = stubHwnd.load();
            Sleep(300);
        }
        xs::EngineApp app;
        // WGC 激活需要主线程 COM MTA（runLive 同款；缺失 = 0x800401F0 实测）
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        // 复现台/回放验证的配置注入口（XS_INITIAL_CFG=JSON；live 模式走 stdin 协议不用它）
        xs::protocol::Config initialCfg;
        bool hasInitial = false;
        {
            char buf[4096] = {};
            if (GetEnvironmentVariableA("XS_INITIAL_CFG", buf, sizeof(buf)) > 0) {
                const xs::json::ParseResult r = xs::json::parse(std::string(buf));
                if (r.ok) {
                    initialCfg = xs::protocol::mergeConfig(initialCfg, r.value);
                    hasInitial = true;
                } else {
                    std::fprintf(stderr, "XS_INITIAL_CFG parse failed (%s)\n",
                                 r.error.c_str());
                }
            }
        }
        const bool ok = app.run(hwnd, recordPath, replayPath, 0,
                                hasInitial ? &initialCfg : nullptr);
        CoUninitialize();
        // stub 线程干净退出（审阅 P1-1：静态析构对 joinable 线程 = std::terminate）
        if (stubHwnd.load()) PostMessageW(stubHwnd.load(), WM_QUIT, 0, 0);
        if (stubThread_.joinable()) stubThread_.join();
        return ok ? 0 : 1;
    }
    if (argc >= 2) {
        const std::string_view arg = argv[1];
        if (arg == "--version") return printVersion();
        if (arg == "--self-test") return selfTest();
        if (arg == "--hw-test") return xs::hw::hwTestMain();
        if (arg == "--hw-soak") return xs::hw::hwSoakMain();
        // resize 崩溃复现台（M5 阻塞定位）：完整活管线 + 脚本化拉窗；paused 变体 =
        // 真机启动期状态（流激活门控 paused=true，只采集不呈现）
        if (arg == "--hw-resize") return xs::hw::resizeTestMain(false);
        if (arg == "--hw-resize-paused") return xs::hw::resizeTestMain(true);
        // 稳态测量（不拉窗）：插帧占比/延迟/判据分布
        if (arg == "--hw-steady") return xs::hw::resizeTestMain(false, true);
        // 稳态 + 覆盖层开洞（界面镂空的节拍风险验证）
        if (arg == "--hw-steady-hole") return xs::hw::resizeTestMain(false, true, true);
        // 上屏/采集延迟实测台（条码 + 桌面复制读回）
        if (arg == "--hw-latency") return xs::hw::latencyTestMain();
        // 崩溃现场落盘自检：--crash-test = 空指针崩一次（应落盘并立刻退出，退出码 0xC0000005）；
        // --crash-test hang = 模拟落盘卡死（看门狗应在约 2.5 秒内硬杀，退出码相同、无 dump）
        if (arg == "--crash-test") {
            if (argc >= 3 && std::string_view(argv[2]) == "hang")
                SetEnvironmentVariableW(L"XS_CRASH_TEST_HANG", L"1");
            std::fprintf(stdout, "crash-test: crashing\n");
            std::fflush(stdout);
            volatile int* null = nullptr;
            return *null;
        }
        if (arg == "--hwnd") {
            if (argc < 3) {
                std::fprintf(stderr, "--hwnd 需要窗口句柄参数\n");
                return 2;
            }
            const HWND hwnd = reinterpret_cast<HWND>(
                static_cast<intptr_t>(std::strtoull(argv[2], nullptr, 0)));
            if (!IsWindow(hwnd)) {
                std::fprintf(stderr, "--hwnd 不是有效窗口: %s\n", argv[2]);
                return 2;
            }
            // Per-Monitor V2：视口/客户区一律物理像素（§6.9）
            SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
            return runLive(hwnd);
        }
    }
    printUsage();
    return 2;
}
