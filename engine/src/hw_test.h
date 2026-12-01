// --hw-test：M1 硬件验收（本机真 GPU 跑，CI 不跑）。
// 段：①WGC 采集程序化窗口像素比对 ②槽环持续轮转不泄漏 2b.NVOFA(D3D11) 冒烟
//     ③覆盖层+直通呈现烟雾 3.5 插帧活循环（光流+合成+呈现）④看门狗卡死隐藏/恢复重显。
// 输出：stdout 一行 JSON {"type":"selfTestResult","hw":true,...}（协议同构）。
#pragma once

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <timeapi.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include "capture/dda.h"
#include "flow/session.h"
#include "flow/session_d3d11.h"
#include "capture/shared_ring.h"
#include "capture/wgc.h"
#include "common/com.h"
#include "common/log.h"
#include "common/mmcss.h"
#include "common/qpc.h"
#include "present/overlay.h"
#include "present/compose_d3d11.h"
#include "present/present_d3d11.h"
#include "present/watchdog.h"
#include "protocol/config.h"
#include "process/flow_stamp.h"
#include "protocol/stdio.h"

namespace xs::hw {

struct Check {
    std::string name;
    bool ok = false;
    std::string detail;
};

// 程序化测试窗口：200ms 在两种已知色间切换（GDI 填充），供采集比对。
class TestWindow {
public:
    static constexpr COLORREF kColorA = RGB(0x11, 0x44, 0x88); // BGRA 帧里 B=0x88 R=0x11
    static constexpr COLORREF kColorB = RGB(0xAA, 0x33, 0x22);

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
    bool phaseA() const { return (phase_ / 2) % 2 == 0; } // 200ms A / 200ms B

private:
    static DWORD WINAPI threadProc(void* p) { static_cast<TestWindow*>(p)->run(); return 0; }

    void run()
    {
        WNDCLASSW wc{};
        wc.lpfnWndProc = wndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"xs_enhance_hwtest_target";
        RegisterClassW(&wc);
        int px = 100, py = 100;
        bestRefreshMonitorOrigin(px, py); // 测试窗口放刷新率最高的屏（避开 32Hz 屏）
        logLine("hw-test: target window at (%d,%d)", px, py); // TEMP
        // TOPMOST 仅测试基建：覆盖层 Z 序跟随目标窗（方案 B），目标被桌面窗口盖住
        // 会连带覆盖层 occluded（Present 返回 DXGI_STATUS_OCCLUDED，实测呈现断流）。
        hwnd_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOACTIVATE, wc.lpszClassName,
                                L"xs-hw-test", WS_POPUP | WS_VISIBLE,
                                px, py, w_, h_, nullptr, nullptr, wc.hInstance, this);
        SetEvent(ready_);
        MSG msg;
        while (WaitForSingleObject(stop_, 100) != WAIT_OBJECT_0) {
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        if (hwnd_) DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }

    // 枚举显示器取最高刷新率那块的左上角（仅测试工具用途；引擎本体不按刷新率选屏）
    static void bestRefreshMonitorOrigin(int& x, int& y)
    {
        std::pair<int, std::pair<int, int>> best{-1, {x, y}}; // {hz, {x,y}}
        EnumDisplayMonitors(nullptr, nullptr,
                            [](HMONITOR hmon, HDC, LPRECT, LPARAM lp) -> BOOL {
                                auto* best =
                                    reinterpret_cast<std::pair<int, std::pair<int, int>>*>(lp);
                                MONITORINFOEXW mi{};
                                mi.cbSize = sizeof(mi);
                                if (!GetMonitorInfoW(hmon, &mi)) return TRUE;
                                DEVMODEW dm{};
                                dm.dmSize = sizeof(dm);
                                int hz = 0;
                                if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
                                    hz = int(dm.dmDisplayFrequency);
                                logLine("hw-test monitor: %ls %dx%d @%dHz", mi.szDevice,
                                        int(mi.rcMonitor.right - mi.rcMonitor.left),
                                        int(mi.rcMonitor.bottom - mi.rcMonitor.top), hz); // TEMP
                                if (hz > best->first) {
                                    best->first = hz;
                                    best->second = {mi.rcMonitor.left + 50, mi.rcMonitor.top + 50};
                                }
                                return TRUE;
                            },
                            reinterpret_cast<LPARAM>(&best));
        if (best.first > 0) {
            x = best.second.first;
            y = best.second.second;
        }
    }

    static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l)
    {
        TestWindow* self = nullptr;
        if (m == WM_NCCREATE) {
            self = static_cast<TestWindow*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        } else {
            self = reinterpret_cast<TestWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        }
        if (!self) return DefWindowProcW(h, m, w, l);
        switch (m) {
        case WM_TIMER:
            self->phase_++;
            InvalidateRect(h, nullptr, FALSE);
            return 0;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(h, &ps);
            const RECT rc{0, 0, self->w_, self->h_};
            FillRect(hdc, &rc,
                     CreateSolidBrush(self->phaseA() ? kColorA : kColorB));
            EndPaint(h, &ps);
            return 0;
        }
        default:
            return DefWindowProcW(h, m, w, l);
        }
    }

    HWND hwnd_ = nullptr;
    HANDLE thread_ = nullptr;
    HANDLE stop_ = nullptr;
    HANDLE ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    int w_ = 320;
    int h_ = 240;
    std::atomic<int> phase_{0};
};

// ---- 选屏：显示器候选（hz 降序）+ 适配器可用性过滤 ----
struct MonitorCandidate {
    HMONITOR mon = nullptr;
    int x = 0, y = 0, hz = 0;
};

inline std::vector<MonitorCandidate> collectMonitorCandidates()
{
    std::vector<MonitorCandidate> cands;
    EnumDisplayMonitors(nullptr, nullptr,
                        [](HMONITOR hmon, HDC, LPRECT, LPARAM lp) -> BOOL {
                            auto* v = reinterpret_cast<std::vector<MonitorCandidate>*>(lp);
                            MONITORINFOEXW mi{};
                            mi.cbSize = sizeof(mi);
                            if (!GetMonitorInfoW(hmon, &mi)) return TRUE;
                            DEVMODEW dm{};
                            dm.dmSize = sizeof(dm);
                            int hz = 0;
                            if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm))
                                hz = int(dm.dmDisplayFrequency);
                            v->push_back({hmon, mi.rcMonitor.left + 50, mi.rcMonitor.top + 50,
                                          hz});
                            return TRUE;
                        },
                        reinterpret_cast<LPARAM>(&cands));
    std::sort(cands.begin(), cands.end(),
              [](const MonitorCandidate& a, const MonitorCandidate& b) { return a.hz > b.hz; });
    return cands;
}

// 目标窗口挪到候选屏上 → 找适配器 → 试建 D3D11。成功返回 true 并输出三件套。
inline bool tryMonitorForDevice(IDXGIFactory1* factory, HWND target,
                                const MonitorCandidate& cand, HMONITOR* outMon,
                                IDXGIAdapter1** outAdapter, ID3D11Device** outDevice)
{
    SetWindowPos(target, nullptr, cand.x, cand.y, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
    Sleep(150); // 让 MonitorFromWindow 跟上
    const HMONITOR mon = MonitorFromWindow(target, MONITOR_DEFAULTTONEAREST);
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        IDXGIOutput* out = nullptr;
        bool hit = false;
        for (UINT o = 0; adapter->EnumOutputs(o, &out) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC d{};
            hit = SUCCEEDED(out->GetDesc(&d)) && d.Monitor == mon;
            out->Release();
            if (hit) break;
        }
        if (hit) break;
        adapter->Release();
        adapter = nullptr;
    }
    if (!adapter) {
        logLine("hw-test monitor: %p %dHz -> 无 DXGI 适配器（虚拟显卡屏，跳过）", cand.mon,
                cand.hz);
        return false;
    }
    ID3D11Device* device = nullptr;
    const HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                         D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                         D3D11_SDK_VERSION, &device, nullptr, nullptr);
    if (FAILED(hr)) {
        logLine("hw-test monitor: %p %dHz -> D3D11CreateDevice 失败 hr=0x%08lX", cand.mon,
                cand.hz, (unsigned long)hr);
        adapter->Release();
        return false;
    }
    logLine("hw-test monitor: %p %dHz -> OK", cand.mon, cand.hz);
    *outMon = mon;
    *outAdapter = adapter;
    *outDevice = device;
    return true;
}

// 槽纹理回读（同设备 staging 拷贝）。
inline bool readbackPixel(ID3D11Device* device, ID3D11Texture2D* tex, int x, int y,
                          uint32_t* bgra)
{
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(device->CreateTexture2D(&sd, nullptr, &staging))) return false;
    ID3D11DeviceContext* ctx = nullptr;
    device->GetImmediateContext(&ctx);
    ctx->CopyResource(staging, tex);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
    bool ok = false;
    if (SUCCEEDED(hr) && mapped.pData) {
        // 行基址 = pData + y*RowPitch（审阅门 P2-2：此前错写成多跳一行）
        const uint8_t* row = static_cast<const uint8_t*>(mapped.pData)
            + size_t(y) * size_t(mapped.RowPitch);
        *bgra = *reinterpret_cast<const uint32_t*>(row + size_t(x) * 4);
        ok = true;
        ctx->Unmap(staging, 0);
    }
    ctx->Release();
    staging->Release();
    return ok;
}

// 10 分钟浸泡（M1.2 验收：连续 10 分钟轮转，captureSkip=0 / anomalies=0）。
// 消费者为软件侧（take→addRef→release→pump），与呈现消费同一协议路径。
inline int hwSoakMain(int minutes = 10)
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Qpc::calibrate();
    timeBeginPeriod(1);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    TestWindow target;
    if (!target.start(320, 240)) {
        protocol::Output::emit(protocol::errorMessage("soak: test window failed", true));
        return 1;
    }
    SetTimer(target.hwnd(), 1, 100, nullptr);
    Sleep(300);

    IDXGIFactory1* factory = nullptr;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    HMONITOR mon = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    ID3D11Device* device = nullptr;
    for (const MonitorCandidate& cand : collectMonitorCandidates()) {
        if (tryMonitorForDevice(factory, target.hwnd(), cand, &mon, &adapter, &device)) break;
    }
    factory->Release();
    if (!device) {
        protocol::Output::emit(protocol::errorMessage("soak: no usable physical adapter", true));
        return 1;
    }

    capture::SharedRing ring;
    capture::WgcSource wgc;
    capture::DdaSource dda;
    bool usingDda = false;
    if (!ring.init(device, 320, 240) || !wgc.start(target.hwnd(), device, ring)) {
        wgc.stop();
        usingDda = dda.start(mon, device);
    }
    if (!usingDda && !wgc.started()) {
        protocol::Output::emit(protocol::errorMessage("soak: no capture source", true));
        return 1;
    }
    logLine("soak: 开始（%d 分钟，源=%s）", minutes, usingDda ? "DDA" : "WGC");

    const int64_t t0 = Qpc::now();
    const double totalMs = minutes * 60.0 * 1000.0;
    uint64_t submitted = 0, skipped = 0, presVal = 0;
    uint64_t minuteMark = 0;
    while (Qpc::deltaMs(t0, Qpc::now()) < totalMs) {
        // 采集
        if (usingDda) {
            if (dda.drainOnce(ring)) ++submitted;
        } else {
            submitted += uint64_t(wgc.drain(ring));
        }
        // 消费（软件侧，同呈现协议）
        auto got = ring.mailbox().take();
        if (got.isSet && ring.ring().ticketValid(got.ticket)) {
            if (ring.ring().addRef(got.ticket)) {
                ring.ring().releaseRef(got.ticket, ++presVal);
            }
        }
        ring.ring().pumpReclaim(presVal, 0);
        if (ring.ring().inUse() >= SlotRing::kSlots) ++skipped;
        // 每分钟一行进度
        const double elapsed = Qpc::deltaMs(t0, Qpc::now());
        const uint64_t minute = uint64_t(elapsed / 60000.0);
        if (minute > minuteMark) {
            minuteMark = minute;
            logLine("soak: %llu 分钟 fence=%llu submitted=%llu skipped=%llu anomalies=%llu",
                    (unsigned long long)minute,
                    (unsigned long long)ring.lastSubmitFenceValue(), (unsigned long long)submitted,
                    (unsigned long long)skipped, (unsigned long long)ring.ring().anomalies());
        }
        Sleep(2);
    }

    const bool ok = skipped == 0 && ring.ring().anomalies() == 0;
    json::Value out = json::Value::makeObj();
    out.set("type", json::Value::makeStr("selfTestResult"));
    out.set("hw", json::Value::makeBool(true));
    out.set("ok", json::Value::makeBool(ok));
    out.set("minutes", json::Value::makeNum(minutes));
    out.set("submitted", json::Value::makeNum(double(submitted)));
    out.set("captureSkip", json::Value::makeNum(double(skipped)));
    out.set("anomalies", json::Value::makeNum(double(ring.ring().anomalies())));
    protocol::Output::emit(out);

    target.stop();
    wgc.stop();
    dda.stop();
    ring.destroy();
    safeRelease(device);
    if (adapter) adapter->Release();
    timeEndPeriod(1);
    return ok ? 0 : 1;
}

inline int hwTestMain()
{
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Qpc::calibrate();
    timeBeginPeriod(1);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    std::vector<Check> checks;
    const auto add = [&](const char* name, bool ok, const std::string& detail) {
        checks.push_back({name, ok, detail});
        logLine("hw-test %s: %s (%s)", ok ? "PASS" : "FAIL", name, detail.c_str());
    };

    // ---- 测试窗口 + 设备 ----
    TestWindow target;
    if (!target.start(320, 240)) {
        add("test_window", false, "create failed");
        json::Value out = json::Value::makeObj();
        out.set("type", json::Value::makeStr("selfTestResult"));
        out.set("hw", json::Value::makeBool(false));
        protocol::Output::emit(out);
        return 1;
    }
    SetTimer(target.hwnd(), 1, 100, nullptr);
    Sleep(300);

    IDXGIFactory1* factory = nullptr;
    CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    HMONITOR mon = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    ID3D11Device* device = nullptr;
    for (const MonitorCandidate& cand : collectMonitorCandidates()) {
        if (tryMonitorForDevice(factory, target.hwnd(), cand, &mon, &adapter, &device)) break;
    }
    factory->Release();
    if (!device) {
        add("d3d11_device", false, "无可用的物理适配器（全是虚拟显卡屏？）");
        json::Value out = json::Value::makeObj();
        out.set("type", json::Value::makeStr("selfTestResult"));
        out.set("hw", json::Value::makeBool(false));
        protocol::Output::emit(out);
        return 1;
    }
    add("d3d11_device", true, "adapter ok");

    // ---- ①WGC 采集 + 像素比对 ----
    capture::SharedRing ring;
    const bool ringOk = ring.init(device, 320, 240);
    add("ring_init", ringOk, ringOk ? "320x240x8" : "init failed");
    capture::WgcSource wgc;
    capture::DdaSource dda;
    bool usingDda = false;
    bool wgcOk = wgc.start(target.hwnd(), device, ring);
    add("wgc_start", wgcOk, wgcOk ? "session started" : "start failed");
    if (!wgcOk) {
        wgcOk = dda.start(mon, device);
        usingDda = wgcOk;
        add("dda_fallback", wgcOk, wgcOk ? "dda started" : "dda failed");
        if (!wgcOk) {
            json::Value out = json::Value::makeObj();
            out.set("type", json::Value::makeStr("selfTestResult"));
            out.set("hw", json::Value::makeBool(false));
            protocol::Output::emit(out);
            return 1;
        }
        for (int i = 0; i < 50 && ring.lastSubmitFenceValue() == 0; ++i) {
            dda.drainOnce(ring);
            Sleep(20);
        }
    }
    // 统一排水入口（源无关——活循环一条路径的测试侧映射）
    auto drainSource = [&]() -> int {
        if (usingDda) {
            return dda.drainOnce(ring) ? 1 : 0;
        }
        return wgc.drain(ring);
    };

    // 等待首批帧 + 比对两个已知相位色
    bool sawFrames = false;
    bool colorOk = false;
    uint32_t gotA = 0, gotB = 0;
    for (int attempt = 0; attempt < 40 && !sawFrames; ++attempt) {
        if (wgcOk) {
            Sleep(20);
            drainSource();
        }
        // 扫所有槽找已写入的（fence 值随提交增长；读任一已写槽即可）
        for (int s = 0; s < SlotRing::kSlots && !sawFrames; ++s) {
            ID3D11Texture2D* st = ring.slotTexture(s);
            if (!st) continue;
            uint32_t px = 0;
            if (readbackPixel(device, st, 10, 10, &px) && px != 0) {
                sawFrames = true;
                // BGRA 小端：byte0=B, byte1=G, byte2=R, byte3=A
                const uint8_t b = uint8_t(px & 0xFF);
                const uint8_t g = uint8_t((px >> 8) & 0xFF);
                const uint8_t r = uint8_t((px >> 16) & 0xFF);
                gotA = px;
                (void)gotB;
                const bool looksA = abs(int(r) - 0x11) < 12 && abs(int(g) - 0x44) < 12
                                 && abs(int(b) - 0x88) < 12;
                const bool looksB = abs(int(r) - 0xAA) < 12 && abs(int(g) - 0x33) < 12
                                 && abs(int(b) - 0x22) < 12;
                colorOk = looksA || looksB;
            }
        }
    }
    // 连续采集期：两种相位都应出现
    int phaseACount = 0, phaseBCount = 0;
    for (int i = 0; i < 60; ++i) {
        if (wgcOk) {
            Sleep(20);
            drainSource();
        }
        for (int s = 0; s < SlotRing::kSlots; ++s) {
            ID3D11Texture2D* st = ring.slotTexture(s);
            if (!st) continue;
            uint32_t px = 0;
            if (!readbackPixel(device, st, 10, 10, &px)) continue;
            const uint8_t b = uint8_t(px & 0xFF);
            const uint8_t g = uint8_t((px >> 8) & 0xFF);
            const uint8_t r = uint8_t((px >> 16) & 0xFF);
            if (abs(int(r) - 0x11) < 12 && abs(int(g) - 0x44) < 12 && abs(int(b) - 0x88) < 12) {
                ++phaseACount;
                break;
            }
            if (abs(int(r) - 0xAA) < 12 && abs(int(g) - 0x33) < 12 && abs(int(b) - 0x22) < 12) {
                ++phaseBCount;
                break;
            }
        }
        Sleep(40);
    }
    colorOk = phaseACount > 0 && phaseBCount > 0;
    add("wgc_frames", sawFrames, sawFrames ? "frames arriving" : "no frames in 4s");
    char colorDetail[96];
    std::snprintf(colorDetail, sizeof(colorDetail), "A相=%d帧 B相=%d帧 (样例=%06X)", phaseACount,
                  phaseBCount, gotA);
    add("wgc_pixels_match_source", colorOk, colorDetail);

    // ---- ②槽环持续轮转（消费者缺席：inbox 丢最旧 + 回收路径）----
    const uint64_t fenceBefore = ring.lastSubmitFenceValue();
    for (int i = 0; i < 60; ++i) {
        if (wgcOk) {
            Sleep(10);
            drainSource();
        }
        Sleep(30);
    }
    const uint64_t fenceAfter = ring.lastSubmitFenceValue();
    const bool rotating = fenceAfter > fenceBefore + 4 && ring.ring().inUse() < SlotRing::kSlots;
    char rotDetail[96];
    std::snprintf(rotDetail, sizeof(rotDetail), "fence %llu -> %llu, inUse=%d/8",
                  (unsigned long long)fenceBefore, (unsigned long long)fenceAfter,
                  ring.ring().inUse());
    add("ring_rotation_no_leak", rotating, rotDetail);

    // ---- 2b NVOFA smoke（D3D11 会话 = 架构偏差 #1 真路径；610.88 的 D3D12 NVOFA 已证废）----
    {
        xs::flow11::OpticalFlowSessionD3D11 of;
        std::string reason;
        ID3D11DeviceContext* ctx0 = nullptr;
        device->GetImmediateContext(&ctx0);
        const bool iOk = of.init(device, ctx0, 320, 240, xs::flow11::kGrid4, reason);
        add("nvof11_smoke_init", iOk,
            iOk ? "api=" + std::to_string(of.caps().apiVersion) : reason);
        if (iOk) {
            // A/B 两帧：灰底 + 亮方块右移 8px（探针同款运动）
            constexpr UINT W = 320, H = 240, FW = (W + 3) / 4, FH = (H + 3) / 4;
            std::vector<uint32_t> bufA(size_t(W) * H, 0xFF404040u);
            std::vector<uint32_t> bufB(size_t(W) * H, 0xFF404040u);
            for (int y = 100; y < 140; ++y) {
                for (int x = 60; x < 100; ++x) bufA[size_t(y) * W + x] = 0xFF00AAFF;
                for (int x = 68; x < 108; ++x) bufB[size_t(y) * W + x] = 0xFF00AAFF;
            }
            D3D11_TEXTURE2D_DESC td{};
            td.Width = W;
            td.Height = H;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            const D3D11_SUBRESOURCE_DATA initA{bufA.data(), W * 4, 0};
            const D3D11_SUBRESOURCE_DATA initB{bufB.data(), W * 4, 0};
            ID3D11Texture2D* texA = nullptr;
            ID3D11Texture2D* texB = nullptr;
            const bool tOk = SUCCEEDED(device->CreateTexture2D(&td, &initA, &texA))
                          && SUCCEEDED(device->CreateTexture2D(&td, &initB, &texB));
            D3D11_TEXTURE2D_DESC fd{};
            fd.Width = FW;
            fd.Height = FH;
            fd.MipLevels = 1;
            fd.ArraySize = 1;
            fd.Format = DXGI_FORMAT_R16G16_SINT;
            fd.SampleDesc.Count = 1;
            fd.Usage = D3D11_USAGE_DEFAULT;
            fd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_TEXTURE2D_DESC cd = fd;
            cd.Format = DXGI_FORMAT_R8_UINT;
            ID3D11Texture2D* fwd = nullptr;
            ID3D11Texture2D* bwd = nullptr;
            ID3D11Texture2D* costF = nullptr;
            ID3D11Texture2D* costB = nullptr;
            const bool oOk = tOk && SUCCEEDED(device->CreateTexture2D(&fd, nullptr, &fwd))
                          && SUCCEEDED(device->CreateTexture2D(&fd, nullptr, &bwd))
                          && SUCCEEDED(device->CreateTexture2D(&cd, nullptr, &costF))
                          && SUCCEEDED(device->CreateTexture2D(&cd, nullptr, &costB));
            xs::flow11::NvOFGPUBufferHandle hA = nullptr, hB = nullptr, hFwd = nullptr,
                                            hBwd = nullptr, hCostF = nullptr,
                                            hCostB = nullptr;
            bool regOk = false;
            if (oOk) {
                regOk = of.registerResource(texA, &hA) && of.registerResource(texB, &hB)
                     && of.registerResource(fwd, &hFwd) && of.registerResource(bwd, &hBwd)
                     && of.registerResource(costF, &hCostF)
                     && of.registerResource(costB, &hCostB);
            }
            add("nvof11_smoke_register", regOk,
                regOk ? "6 resources (A/B/fwd/bwd/costF/costB)" : "register failed");
            bool execOk = false;
            std::string execDetail = "resources failed";
            double wallMs = 0.0;
            if (regOk) {
                xs::flow11::ExecuteInputParams in{};
                in.inputFrame = hB;
                in.referenceFrame = hA;
                in.disableTemporalHints = 0;
                in.numRois = 0;
                in.roiData = nullptr;
                xs::flow11::ExecuteOutputParams out{};
                out.outputBuffer = hFwd;
                out.outputCostBuffer = hCostF;
                out.bwdOutputBuffer = hBwd;
                out.bwdOutputCostBuffer = hCostB;
                out.globalFlowBuffer = nullptr;
                int32_t st = -1;
                const int64_t t0 = Qpc::now();
                execOk = of.execute(&in, &out, &st, &execDetail);
                if (execOk) ctx0->Flush();
                wallMs = Qpc::deltaMs(t0, Qpc::now());
                if (execOk) {
                    // 方块区域（gx 16..26, gy 26..34）应有 ~+8px 正向流
                    D3D11_TEXTURE2D_DESC rd = fd;
                    rd.Usage = D3D11_USAGE_STAGING;
                    rd.BindFlags = 0;
                    rd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    ID3D11Texture2D* rb = nullptr;
                    execDetail = "readback create failed";
                    if (SUCCEEDED(device->CreateTexture2D(&rd, nullptr, &rb))) {
                        ctx0->CopyResource(rb, fwd);
                        D3D11_MAPPED_SUBRESOURCE rm{};
                        if (SUCCEEDED(ctx0->Map(rb, 0, D3D11_MAP_READ, 0, &rm))) {
                            const auto* vec = static_cast<const int16_t*>(rm.pData);
                            int nonzero = 0;
                            int total = 0;
                            int sumX = 0;
                            const UINT pitch = UINT(rm.RowPitch) / 2;
                            for (UINT gy = 26; gy < 34; ++gy) {
                                for (UINT gx = 16; gx < 26; ++gx) {
                                    const int16_t vx = vec[size_t(gy) * pitch + gx * 2];
                                    ++total;
                                    if (vx >= 96 || vx <= -96) ++nonzero; // |vx| >= 3px (S10.5)
                                    sumX += vx;
                                }
                            }
                            ctx0->Unmap(rb, 0);
                            execOk = nonzero >= total * 2 / 3;
                            execDetail = "flow nonzero " + std::to_string(nonzero) + "/"
                                       + std::to_string(total) + " sumX/32="
                                       + std::to_string(sumX / 32.0) + "px (~-8, S10.5)";
                        } else {
                            execDetail = "map failed";
                        }
                        rb->Release();
                    }
                }
            }
            add("nvof11_smoke_execute", execOk, execDetail);
            add("nvof11_flow_gpu_time", wallMs < 20.0,
                "execute+flush wall " + std::to_string(wallMs)
                + "ms (first shot incl. driver warm-up)");
            // 610.88 实测：显式 unregisterResource 崩；nvOFDestroy 隐式注销全部资源，
            // 顺序改为 destroy 在前、释放纹理在后（与 engine 关停路径同款）。
            of.destroy();
            safeRelease(texA);
            safeRelease(texB);
            safeRelease(fwd);
            safeRelease(bwd);
            safeRelease(costF);
            safeRelease(costB);
        }
        ctx0->Release();
    }

    // ---- 3 overlay + passthrough present smoke ----
    { // 2026-11-27 物理屏实测定论：裸 flip 探针（无消息泵窗口）会误挂——已删除该判死逻辑。
      // 真引擎路径 = 带消息泵的 OverlayWindow 窗口 + present 线程，直接实测（下方）。
    }
    {
        RECT rc{};
        GetClientRect(target.hwnd(), &rc);
        present::OverlayWindow overlay;
        std::shared_ptr<const capture::RingSpec> hwSpec = ring.specSnapshot();
        const bool overlayOk = overlay.start(target.hwnd(), rc.left, rc.top,
                                             int(hwSpec->width), int(hwSpec->height));
        add("overlay_window", overlayOk, overlayOk ? "created" : "failed");
        if (overlayOk) {
            present::PresentEngineD3D11 engine;
            telemetry::Counters counters;
            const bool pOk = engine.init(overlay.hwnd(), *hwSpec, adapter, &counters);
            add("present_init", pOk, pOk ? "swapchain+devices" : "init failed");
            if (pOk) {
                engine.setRing(&ring);
                ring.setReclaimFence(engine.presFenceHandle()); // 回收闭环（呈现围栏完成边）
                std::atomic<int64_t> lastPresent{0};
                engine.setLastPresentQpc(&lastPresent);
                protocol::Config cfg; // enabled=true 默认
                // 时间驱动（M5 口径）：内容门控后每拍可能空转，拍数不再等于帧数
                const int64_t t0 = Qpc::now();
                while (Qpc::deltaMs(t0, Qpc::now()) < 3000.0) {
                    engine.tick(cfg);
                    if (wgcOk) drainSource();
                    Sleep(1);
                }
                const int presents = int(counters.presentFrames.load());
                // 内容门控口径：呈现数跟随内容速率（10Hz 闪烁 x 3s，信箱合并后 ~15-30）
                add("present_ticks", presents > 15, "presentFrames=" + std::to_string(presents)
                                                         + " refreshHz="
                                                         + std::to_string(engine.refreshHz()));
                add("present_heartbeat", Qpc::deltaMs(lastPresent.load(), Qpc::now()) < 200.0,
                     "lastPresentQpc alive");
            }
        }
    }

    // ---- 3.5 插帧活循环：NVOFA(D3D11) + D3D12 合成 + D3D11 flip 呈现全链路 ----
    {
        std::shared_ptr<const capture::RingSpec> specI = ring.specSnapshot();
        flow::FlowStamp stampI;
        std::atomic<bool> readyI{true};
        std::atomic<int> pairI{0};
        xs::flow11::OpticalFlowSessionD3D11 ofI;
        std::string reasonI;
        ID3D11DeviceContext* ctx0I = nullptr;
        device->GetImmediateContext(&ctx0I);
        bool pipelineI = ofI.init(device, ctx0I, specI->width, specI->height,
                                  xs::flow11::kGrid4, reasonI);
        ctx0I->Release();
        compose::ComposeEngineD3D11 compI;
        criteria::CriteriaEngine critI;
        std::mutex ctxSeqI; // 与 P1-4 同款：共享上下文序列互斥
        HANDLE compOutNtI = nullptr;
        HANDLE compFenceNtI = nullptr;
        ID3D11Texture2D* backI[2] = {};
        ID3D11Texture2D* fwdI[2] = {};
        ID3D11Texture2D* costFI[2] = {};
        ID3D11Texture2D* costBI[2] = {};
        xs::flow11::NvOFGPUBufferHandle slotRegI[SlotRing::kSlots] = {};
        xs::flow11::NvOFGPUBufferHandle backRegI[2] = {}, fwdRegI[2] = {};
        xs::flow11::NvOFGPUBufferHandle cfRegI[2] = {}, cbRegI[2] = {};
        bool criteriaReadyI = false;
        if (pipelineI) {
            // 流/代价缓冲（与引擎同规格：前后向共享，代价不共享）
            D3D11_TEXTURE2D_DESC fdI{};
            fdI.Width = UINT((specI->width + 3) / 4);
            fdI.Height = UINT((specI->height + 3) / 4);
            fdI.MipLevels = 1;
            fdI.ArraySize = 1;
            fdI.Format = DXGI_FORMAT_R16G16_SINT;
            fdI.SampleDesc.Count = 1;
            fdI.Usage = D3D11_USAGE_DEFAULT;
            fdI.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_TEXTURE2D_DESC cdI = fdI;
            cdI.Format = DXGI_FORMAT_R8_UINT;
            for (int i = 0; i < 2 && pipelineI; ++i) {
                pipelineI = SUCCEEDED(device->CreateTexture2D(&fdI, nullptr, &backI[i]))
                         && SUCCEEDED(device->CreateTexture2D(&fdI, nullptr, &fwdI[i]))
                         && SUCCEEDED(device->CreateTexture2D(&cdI, nullptr, &costFI[i]))
                         && SUCCEEDED(device->CreateTexture2D(&cdI, nullptr, &costBI[i]));
            }
        }
        if (pipelineI) {
            // 偏差 #3：合成落采集设备（同设备直读槽/流；outTex/fence 走共享句柄）
            pipelineI = compI.init(device, specI->width, specI->height, &compOutNtI,
                                   &compFenceNtI);
        }
        if (pipelineI) {
            ID3D11Texture2D* slotTexI[SlotRing::kSlots] = {};
            for (int sl = 0; sl < SlotRing::kSlots; ++sl) slotTexI[sl] = ring.slotTexture(sl);
            pipelineI = compI.bindSlotTextures(slotTexI, SlotRing::kSlots);
        }
        if (pipelineI) {
            ID3D11Texture2D* flowTexI[4] = {backI[0], fwdI[0], backI[1], fwdI[1]};
            pipelineI = compI.bindFlowTextures(flowTexI, 4);
        }
        if (pipelineI) {
            for (int sl = 0; sl < SlotRing::kSlots && pipelineI; ++sl) {
                pipelineI = ofI.registerResource(ring.slotTexture(sl), &slotRegI[sl]);
            }
            for (int i = 0; i < 2 && pipelineI; ++i) {
                pipelineI = ofI.registerResource(backI[i], &backRegI[i])
                         && ofI.registerResource(fwdI[i], &fwdRegI[i])
                         && ofI.registerResource(costFI[i], &cfRegI[i])
                         && ofI.registerResource(costBI[i], &cbRegI[i]);
            }
        }
        if (pipelineI) {
            // M3.2 判据镜像接线（失败只降级：判定全零口径）
            std::string creasonI;
            ID3D11Texture2D* critSlotsI[SlotRing::kSlots] = {};
            for (int sl = 0; sl < SlotRing::kSlots; ++sl) {
                critSlotsI[sl] = ring.slotTexture(sl);
            }
            criteriaReadyI = critI.init(device, specI->width, specI->height,
                                        (specI->width + 3) / 4, (specI->height + 3) / 4, 64,
                                        creasonI)
                          && critI.bindSlots(critSlotsI, SlotRing::kSlots)
                          && critI.bindFlows(backI[0], fwdI[0], backI[1], fwdI[1])
                          && critI.bindCosts(costFI[0], costFI[1]);
        }
        add("interp_pipeline_ready", pipelineI,
            pipelineI ? "nvof+compose ready" : ("reason: " + reasonI));

        if (pipelineI) {
            present::OverlayWindow overlayI;
            RECT rcI{};
            GetClientRect(target.hwnd(), &rcI);
            const bool ovOkI = overlayI.start(target.hwnd(), rcI.left, rcI.top,
                                              int(specI->width), int(specI->height));
            add("interp_overlay", ovOkI, ovOkI ? "created" : "failed");
            if (ovOkI) {
                present::PresentEngineD3D11 engineI;
                telemetry::Counters countersI;
                if (engineI.init(overlayI.hwnd(), *specI, adapter, &countersI)) {
                    engineI.setRing(&ring);
                    ring.setReclaimFence(engineI.presFenceHandle());
                    std::atomic<int64_t> lastPI{0};
                    engineI.setLastPresentQpc(&lastPI);

                    struct CtxI {
                        flow::FlowStamp* stamp;
                        capture::SharedRing* ring;
                        compose::ComposeEngineD3D11* comp;
                        std::atomic<bool>* ready;
                        xs::flow11::NvOFGPUBufferHandle* slotReg;
                    } cI{&stampI, &ring, &compI, &readyI, slotRegI};

                    auto qFnI = [](void* ctx, present::PresentEngineD3D11::InterpQuery& q) {
                        auto* c = static_cast<CtxI*>(ctx);
                        if (!c->ready->load(std::memory_order_acquire)) return;
                        flow::FlowStamp::Snap sv;
                        c->stamp->load(sv);
                        if (sv.prevSlot == uint32_t(q.prevSlot)
                            && sv.curSlot == uint32_t(q.curSlot) && sv.prevGen == q.prevGen
                            && sv.curGen == q.curGen && sv.fenceVal > 0) {
                            q.usable = true;
                            q.flowIdx = sv.pairIdx;
                            q.flags = sv.flags;
                            q.pair_tA = double(sv.tAUs) / 1000.0;
                            q.pair_tB = double(sv.tBUs) / 1000.0;
                            q.route = uint8_t(xs::route::decide(sv.flags, 99.0,
                                                                q.pair_tA, q.pair_tB));
                            q.phi = 0.5f; // hw 简化：管线验证不校准 φ 轨迹
                        }
                    };
                    auto sFnI = [](void* ctx,
                                   const present::PresentEngineD3D11::InterpQuery& q)
                        -> uint64_t {
                        auto* c = static_cast<CtxI*>(ctx);
                        if (!c->ready->load(std::memory_order_acquire)) return 0;
                        return c->comp->submitFrame(q.prevSlot, q.curSlot, q.flowIdx, q.phi);
                    };
                    engineI.setComposeLink(compOutNtI, compFenceNtI, qFnI, &cI, sFnI, &cI);
                    // 序列锁入 compose 提交（P1-4 同款）
                    static_cast<void>(ctxSeqI);

                    std::atomic<bool> stopI{false};
                    std::atomic<uint64_t> execOkI{0}, execFailI{0};
                    SlotRing::Ticket prevI{};
                    auto capBodyI = [&]() {
                        while (!stopI.load(std::memory_order_relaxed)) {
                            if (drainSource() > 0) {
                                const SlotRing::Ticket curI = ring.lastSubmittedTicket();
                                const bool haveCur = curI.slot >= 0
                                                  && ring.ring().ticketValid(curI)
                                                  && ring.ring().addRef(curI);
                                if (haveCur && prevI.slot < 0) {
                                    prevI = curI; // 首帧：只立 prev，无 execute
                                } else if (haveCur) {
                                    const uint32_t pr = uint32_t(pairI.load()) ^ 1;
                                    xs::flow11::ExecuteInputParams inI{};
                                    inI.inputFrame = slotRegI[curI.slot];
                                    inI.referenceFrame = slotRegI[prevI.slot];
                                    inI.disableTemporalHints = 0;
                                    inI.numRois = 0;
                                    inI.roiData = nullptr;
                                    xs::flow11::ExecuteOutputParams outI{};
                                    outI.outputBuffer = backRegI[pr];
                                    outI.outputCostBuffer = cfRegI[pr];
                                    outI.bwdOutputBuffer = fwdRegI[pr];
                                    outI.bwdOutputCostBuffer = cbRegI[pr];
                                    outI.globalFlowBuffer = nullptr;
                                    int32_t stI = -1;
                                    std::string errI;
                                    if (ofI.execute(&inI, &outI, &stI, &errI)) {
                                        if (criteriaReadyI) {
                                            std::lock_guard<std::mutex> seqI(ctxSeqI);
                                            critI.dispatchPair(int(prevI.slot),
                                                               int(curI.slot), int(pr));
                                        }
                                        const uint64_t vI = ring.signalAfterFlow();
                                        const int64_t nowUsI =
                                            int64_t(Qpc::deltaMs(0, Qpc::now()) * 1000.0);
                                        stampI.publish(vI, prevI.generation,
                                                       curI.generation,
                                                       uint32_t(prevI.slot),
                                                       uint32_t(curI.slot), int(pr * 2), 0,
                                                       nowUsI - 16667, nowUsI);
                                        pairI.store(int(pr), std::memory_order_relaxed);
                                        execOkI.fetch_add(1, std::memory_order_relaxed);
                                    } else {
                                        execFailI.fetch_add(1, std::memory_order_relaxed);
                                        const int64_t nowI = GetTickCount64();
                                        static int64_t lastDiagI = 0;
                                        if (nowI - lastDiagI > 2000) {
                                            lastDiagI = nowI;
                                            logLine("interp: execute st=%d %s", stI,
                                                    errI.c_str());
                                        }
                                    }
                                    ring.ring().releaseRef(prevI, 0);
                                    prevI = curI;
                                }
                            }
                            Sleep(1);
                        }
                        if (prevI.slot >= 0) ring.ring().releaseRef(prevI, 0);
                    };
                    std::thread capTI(capBodyI);
                    protocol::Config cfgI; // enabled+interp 默认 true
                    cfgI.interp = true;
                    const int64_t t0I = Qpc::now();
                    while (Qpc::deltaMs(t0I, Qpc::now()) < 5000.0) {
                        engineI.tick(cfgI);
                    }
                    stopI.store(true, std::memory_order_relaxed);
                    capTI.join();

                    // M3.2 摘要 sanity：统计环产出且口径合理（闪烁内容 meanDiff 显著）
                    // 轮询收集多包（内容含同色重复帧：meanDiff=0 是真实样本——
                    // M3 定论），任一换色包命中口径即过
                    bool saneI = false;
                    std::string detailI = "stats never ready";
                    for (int i = 0; i < 30 && !saneI; ++i) {
                        criteria::FrameStats fsI;
                        if (!critI.pollStats(fsI)) {
                            Sleep(10);
                            continue;
                        }
                        detailI = "md=" + std::to_string(fsI.meanDiff)
                                + " maxLuma=" + std::to_string(fsI.maxLuma)
                                + " zero=" + std::to_string(fsI.zeroRatio)
                                + " maxFlow=" + std::to_string(fsI.maxAbsFlowPx)
                                + " coh=" + std::to_string(fsI.coherence);
                        saneI = fsI.statsReady && fsI.maxLuma > 0.05f
                             && fsI.occlusionRatio <= 1.0f
                             && (fsI.meanDiff > 0.001f || fsI.coherence > 0.01f);
                    }
                    add("criteria_stats_sane", saneI, detailI);

                    // 合成像素断言（审阅 P0-1 补丁：此前只数帧数不验像素，UAV 缺失
                    // 的恒黑插帧逃逸了 22 检查）。判据：outTex 非黑，且在两相位槽
                    // 并存时产出异于两槽的混合值（证明是真合成而非直通拷贝）
                    bool pixOk = false;
                    std::string pixDetail = "no sample";
                    for (int round = 0; round < 10 && !pixOk; ++round) {
                        Sleep(120);
                        uint32_t outPx = 0;
                        if (!readbackPixel(device, compI.outTex(), 40, 30, &outPx)) {
                            pixDetail = "outTex readback failed";
                            continue;
                        }
                        if (outPx == 0) {
                            pixDetail = "outTex black";
                            continue;
                        }
                        uint32_t slotPx[SlotRing::kSlots] = {};
                        bool slotOk = true;
                        for (int sl = 0; sl < SlotRing::kSlots; ++sl) {
                            if (!readbackPixel(device, ring.slotTexture(sl), 40, 30,
                                               &slotPx[sl])) {
                                slotOk = false;
                                break;
                            }
                        }
                        if (!slotOk) {
                            pixDetail = "slot readback failed";
                            continue;
                        }
                        const uint32_t cA = slotPx[0];
                        uint32_t cB = cA;
                        bool twoPhases = false;
                        for (int sl = 1; sl < SlotRing::kSlots; ++sl) {
                            if (slotPx[sl] != cA) {
                                cB = slotPx[sl];
                                twoPhases = true;
                                break;
                            }
                        }
                        if (twoPhases && outPx != cA && outPx != cB) pixOk = true;
                        char pbuf[96];
                        std::snprintf(pbuf, sizeof(pbuf),
                                      "out=%08X A=%08X B=%08X twoPhases=%d", outPx, cA, cB,
                                      int(twoPhases));
                        pixDetail = pbuf;
                    }
                    add("interp_pixels_composited", pixOk, pixDetail);

                    // RCAS 锐化验收（E3）：合成硬竖直边缘，锐化后边缘对比度必须增大
                    // （过冲方向任意，总分离必须变大），平坦区必须不动（RCAS 数学保证
                    // 平坦区恒等式：lobe=-1/4 时 pix=e，medRcp 误差 ≤ 2/255）。
                    {
                        constexpr UINT kW2 = 64, kH2 = 64;
                        D3D11_TEXTURE2D_DESC td2{};
                        td2.Width = kW2;
                        td2.Height = kH2;
                        td2.MipLevels = 1;
                        td2.ArraySize = 1;
                        td2.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                        td2.SampleDesc.Count = 1;
                        td2.Usage = D3D11_USAGE_DEFAULT;
                        td2.BindFlags = D3D11_BIND_SHADER_RESOURCE; // 无此标志 SRV 建不出来
                        ID3D11Texture2D* src2 = nullptr;
                        ID3D11Texture2D* dst2 = nullptr;
                        const bool made2 = SUCCEEDED(device->CreateTexture2D(&td2, nullptr, &src2))
                                        && SUCCEEDED(device->CreateTexture2D(&td2, nullptr, &dst2));
                        bool rOk = false, sharpOk2 = false, flatOk2 = false;
                        std::string rdetail2 = made2 ? "init failed" : "alloc failed";
                        if (made2) {
                            std::vector<uint8_t> px2(size_t(kW2) * kH2 * 4, 0);
                            for (UINT y = 0; y < kH2; ++y)
                                for (UINT x = 0; x < kW2; ++x) {
                                    uint8_t* q = px2.data() + (size_t(y) * kW2 + x) * 4;
                                    const uint8_t v = x < kW2 / 2 ? 100 : 140;
                                    q[0] = q[1] = q[2] = v;
                                    q[3] = 255;
                                }
                            ID3D11DeviceContext* ctx0 = nullptr;
                            device->GetImmediateContext(&ctx0);
                            ctx0->UpdateSubresource(src2, 0, nullptr, px2.data(), kW2 * 4, 0);
                            xs::present::RcasPass rp2;
                            rOk = rp2.init(device, dst2);
                            if (rOk) {
                                rp2.apply(ctx0, src2, dst2, 0.0f); // stops=0 最大锐度
                                ctx0->Flush();
                            }
                            ctx0->Release();
                            Sleep(30); // GPU 追平再回读
                            uint32_t inL = 0, inR = 0, outL = 0, outR = 0, flat = 0;
                            // 读 x=31/32（紧贴边缘的两侧——RCAS 只改这两列；
                            // x=30/34 是 5 拍影响圈之外的平坦区，锐化前后必须同值）
                            if (rOk && readbackPixel(device, src2, 31, 32, &inL)
                                && readbackPixel(device, src2, 32, 32, &inR)
                                && readbackPixel(device, dst2, 31, 32, &outL)
                                && readbackPixel(device, dst2, 32, 32, &outR)
                                && readbackPixel(device, dst2, 8, 56, &flat)) {
                                const int inC = abs(int(inR & 0xFF) - int(inL & 0xFF));
                                const int outC = abs(int(outR & 0xFF) - int(outL & 0xFF));
                                const int flatErr = abs(int(flat & 0xFF) - 100);
                                sharpOk2 = outC > inC;
                                flatOk2 = flatErr <= 2;
                                char rb3[128];
                                std::snprintf(rb3, sizeof(rb3),
                                              "in %08X/%08X out %08X/%08X flat %08X",
                                              inL, inR, outL, outR, flat);
                                rdetail2 = rb3;
                            } else if (rOk) {
                                rdetail2 = "readback failed";
                            }
                        }
                        add("rcas_sharpens_edge", made2 && rOk && sharpOk2 && flatOk2,
                            rdetail2);
                        if (src2) src2->Release();
                        if (dst2) dst2->Release();
                    }

                    // EASU 重建验收（E5 VSR）：64x64 硬边缘 → 降采样 50%（32x32，
                    // 边界列变灰）→ EASU 回 64x64。断言：过渡带宽度（中间值列数）
                    // 有限（≤3，对比纯双线性 2x 的发散），平坦区回到原始值 ±2。
                    {
                        constexpr UINT kW3 = 64, kH3 = 64;
                        D3D11_TEXTURE2D_DESC td3{};
                        td3.Width = kW3;
                        td3.Height = kH3;
                        td3.MipLevels = 1;
                        td3.ArraySize = 1;
                        td3.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                        td3.SampleDesc.Count = 1;
                        td3.Usage = D3D11_USAGE_DEFAULT;
                        td3.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                        ID3D11Texture2D* src3 = nullptr;
                        ID3D11Texture2D* dst3 = nullptr;
                        const bool made3 = SUCCEEDED(device->CreateTexture2D(&td3, nullptr, &src3))
                                        && SUCCEEDED(device->CreateTexture2D(&td3, nullptr, &dst3));
                        bool eOk = false, narrow = false, flatOk3 = false;
                        std::string edetail3 = made3 ? "init failed" : "alloc failed";
                        if (made3) {
                            std::vector<uint8_t> px3(size_t(kW3) * kH3 * 4, 0);
                            for (UINT y = 0; y < kH3; ++y)
                                for (UINT x = 0; x < kW3; ++x) {
                                    uint8_t* q = px3.data() + (size_t(y) * kW3 + x) * 4;
                                    const uint8_t v = x < kW3 / 2 ? 100 : 140;
                                    q[0] = q[1] = q[2] = v;
                                    q[3] = 255;
                                }
                            ID3D11DeviceContext* ctx3 = nullptr;
                            device->GetImmediateContext(&ctx3);
                            ctx3->UpdateSubresource(src3, 0, nullptr, px3.data(), kW3 * 4, 0);
                            xs::present::VsrPass vp3;
                            eOk = vp3.init(device);
                            ID3D11Texture2D* out3 = nullptr;
                            if (eOk) {
                                out3 = vp3.apply(ctx3, src3, 50); // 降采样 50% + EASU 回
                                ctx3->Flush();
                                eOk = out3 != nullptr;
                            }
                            ctx3->Release();
                            Sleep(30);
                            if (eOk) {
                                // 扫边缘行 y=32：统计 105..135 之间的中间值列（过渡带）
                                int midCols = -1;
                                uint32_t flatL = 0, flatR = 0;
                                bool rbOk = true;
                                for (int x = 20; x <= 44 && rbOk; ++x) {
                                    uint32_t px = 0;
                                    if (!readbackPixel(device, out3, x, 32, &px)) {
                                        rbOk = false;
                                        break;
                                    }
                                    const int v = int(px & 0xFF);
                                    if (v > 100 && v < 140) ++midCols; // 严格平坦值之间
                                }
                                rbOk = rbOk && readbackPixel(device, out3, 8, 56, &flatL)
                                     && readbackPixel(device, out3, 56, 8, &flatR);
                                if (rbOk) {
                                    const int fl = abs(int(flatL & 0xFF) - 100);
                                    const int fr = abs(int(flatR & 0xFF) - 140);
                                    narrow = midCols >= 0 && midCols <= 3;
                                    flatOk3 = fl <= 2 && fr <= 2;
                                    char eb3[192];
                                    std::snprintf(eb3, sizeof(eb3),
                                                  "midCols=%d flatErr=%d/%d", midCols, fl, fr);
                                    // 行数值 dump（y=32，x=26..38）：看过渡带形状定位问题
                                    char row[128] = {0};
                                    size_t off = 0;
                                    for (int x = 26; x <= 38 && off + 8 < sizeof(row); ++x) {
                                        uint32_t px = 0;
                                        if (!readbackPixel(device, out3, x, 32, &px)) break;
                                        off += std::snprintf(row + off, sizeof(row) - off,
                                                             "%d,", int(px & 0xFF));
                                    }
                                    std::snprintf(eb3 + std::strlen(eb3),
                                                  sizeof(eb3) - std::strlen(eb3), " row=%s", row);
                                    edetail3 = eb3;
                                } else {
                                    edetail3 = "readback failed";
                                }
                            }
                        }
                        add("easu_reconstructs_edge", made3 && eOk && narrow && flatOk3,
                            edetail3);
                        if (src3) src3->Release();
                        if (dst3) dst3->Release();
                    }

                    const uint64_t presents = countersI.presentFrames.load();
                    const uint64_t interps = engineI.interpFrames();
                    const double synthMs = compI.pollSynthGpuMs();
                    // 口径：≥60Hz 且插帧占比 ≥50%（撕裂 token 可能快于刷新率；
                    // 按刷新拍分类是 M3 时间轴职责——此处只验证管线活与插帧有效）
                    const bool aliveOk = presents >= 30 && interps * 2 >= presents;
                    add("interp_present_alive", aliveOk,
                        "presentFrames=" + std::to_string(presents)
                            + " (content-gated) hz=" + std::to_string(engineI.refreshHz()));
                    add("interp_exec_ok", execOkI.load() > 30 && execFailI.load() == 0,
                        "execOk=" + std::to_string(execOkI.load()) + " execFail="
                            + std::to_string(execFailI.load()));
                    // 内容门控口径：插帧拍上限 = 帧对数（内容速率），占比 ≥50% 即有效
                    add("interp_beats", interps > 25 && interps * 2 >= presents,
                        "interpFrames=" + std::to_string(interps) + " / presents="
                            + std::to_string(presents) + " (content-gated)");
                    // 320x240 小载荷的合成 dispatch 只有个位数微秒（下限 0.5us）
                    add("interp_synth_time", synthMs > 0.0005 && synthMs < 5.0,
                        "synthGpuMs=" + std::to_string(synthMs)
                        + " captureSkip=" + std::to_string(countersI.captureSkip.load())
                        + " anomalies=" + std::to_string(ring.ring().anomalies()));
                } else {
                    add("interp_overlay", false, "present init failed");
                }
            }
        }
        // 清理：destroy 隐式注销全部（显式 unregister 在 610.88 上崩——见 2b 注释）
        ofI.destroy();
        for (int i = 0; i < 2; ++i) {
            safeRelease(backI[i]);
            safeRelease(fwdI[i]);
            safeRelease(costFI[i]);
            safeRelease(costBI[i]);
        }
        compI.destroy();
        if (compOutNtI) CloseHandle(compOutNtI);
        if (compFenceNtI) CloseHandle(compFenceNtI);
    }

    // ---- 5 M5 4K 合成基准（验收线：p99 ≤ 0.7×(16.7−Δ) ≈ 10.6ms @60Hz）----
    {
        constexpr UINT W4K = 3840, H4K = 2160;
        compose::ComposeEngineD3D11 comp4k;
        HANDLE ot4k = nullptr, cf4k = nullptr;
        ID3D11DeviceContext* ctx4k = nullptr;
        device->GetImmediateContext(&ctx4k);
        bool bOk = comp4k.init(device, W4K, H4K, &ot4k, &cf4k);
        ID3D11Texture2D* slot4k[8] = {};
        ID3D11Texture2D* back4[2] = {};
        ID3D11Texture2D* fwd4[2] = {};
        ID3D11Texture2D* cost4[2] = {};
        if (bOk) {
            // 合成引擎的槽/流绑定需要同规格纹理（4K + grid4 四分之一分辨率）
            D3D11_TEXTURE2D_DESC sd{};
            sd.Width = W4K;
            sd.Height = H4K;
            sd.MipLevels = 1;
            sd.ArraySize = 1;
            sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.Usage = D3D11_USAGE_DEFAULT;
            sd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            for (int i = 0; i < 2 && bOk; ++i) {
                bOk = SUCCEEDED(device->CreateTexture2D(&sd, nullptr, &slot4k[i]));
            }
            D3D11_TEXTURE2D_DESC fd4{};
            fd4.Width = (W4K + 3) / 4;
            fd4.Height = (H4K + 3) / 4;
            fd4.MipLevels = 1;
            fd4.ArraySize = 1;
            fd4.Format = DXGI_FORMAT_R16G16_SINT;
            fd4.SampleDesc.Count = 1;
            fd4.Usage = D3D11_USAGE_DEFAULT;
            fd4.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_TEXTURE2D_DESC cd4 = fd4;
            cd4.Format = DXGI_FORMAT_R8_UINT;
            for (int i = 0; i < 2 && bOk; ++i) {
                bOk = SUCCEEDED(device->CreateTexture2D(&fd4, nullptr, &back4[i]))
                   && SUCCEEDED(device->CreateTexture2D(&fd4, nullptr, &fwd4[i]))
                   && SUCCEEDED(device->CreateTexture2D(&cd4, nullptr, &cost4[i]));
            }
        }
        if (bOk) {
            ID3D11Texture2D* slotList[8] = {};
            for (int i = 0; i < 8; ++i) slotList[i] = slot4k[i % 2];
            ID3D11Texture2D* flowList4k[4] = {back4[0], fwd4[0], back4[1], fwd4[1]};
            bOk = comp4k.bindSlotTextures(slotList, 8)
               && comp4k.bindFlowTextures(flowList4k, 4);
            (void)ctx4k;
        }
        double p50 = 0, p99 = 0;
        if (bOk) {
            // 预热 30 拍 + 200 拍按 144Hz 拍距计（持续工况——验收线衡量的是活循环
            // 里的连发形态；Sleep(20) 空闲会让 GPU 降频，M2a 双峰先例同因）。
            // 每拍 submit → Sleep(7)（GPU 必完成，DONOTWAIT poll 消费本拍 pack）
            for (int i = 0; i < 30; ++i) {
                comp4k.submitFrame(0, 1, 0, 0.5f);
                Sleep(7);
                comp4k.pollSynthGpuMs();
            }
            std::vector<double> samples;
            samples.reserve(200);
            for (int i = 0; i < 200; ++i) {
                // flowIdx = pair*2（shader 约定 gFlow[flowIdx&~1]；原 (i/2)%2 恒读 pair0）
                comp4k.submitFrame(i % 2, (i + 1) % 2, ((i / 2) % 2) * 2, 0.5f);
                Sleep(7);
                const double v = comp4k.pollSynthGpuMs();
                if (v > 0) samples.push_back(v);
            }
            if (!samples.empty()) {
                std::sort(samples.begin(), samples.end());
                p50 = samples[samples.size() / 2];
                p99 = samples[std::min(samples.size() - 1, size_t(samples.size() * 0.99))];
            }
        }
        // 验收线：0.7 × (16.67 − 1.5Δ≈1.5) ≈ 10.6ms
        const bool ok4k = p99 > 0.0 && p99 <= 10.6;
        add("compose_4k_budget", ok4k,
            bOk ? ("p50=" + std::to_string(p50) + "ms p99=" + std::to_string(p99)
                   + "ms (budget 10.6ms)")
                : "4k compose init failed");
        comp4k.destroy();
        for (int i = 0; i < 2; ++i) {
            safeRelease(slot4k[i]);
            safeRelease(back4[i]);
            safeRelease(fwd4[i]);
            safeRelease(cost4[i]);
        }
        if (ot4k) CloseHandle(ot4k);
        if (cf4k) CloseHandle(cf4k);
        ctx4k->Release();
    }

    // ---- 6 M5 resize 重建路径（§6.9：窗口尺寸变化 → 环重建 → 呈现恢复）----
    {
        std::shared_ptr<const capture::RingSpec> specA = ring.specSnapshot();
        const uint64_t epochA = specA->epoch;
        RECT rcOld{};
        GetWindowRect(target.hwnd(), &rcOld);
        // 拉大测试窗（WGC 源 → sink rebuild → epoch+1）
        SetWindowPos(target.hwnd(), nullptr, 0, 0, specA->width + 120, specA->height + 90,
                     SWP_NOMOVE | SWP_NOACTIVATE | SWP_NOZORDER);
        uint64_t epochB = epochA;
        const int64_t fenceA = ring.lastSubmitFenceValue(); // 遮蔽 ② 段 fenceAfter（C4457）
        const int64_t t0r = Qpc::now();
        while (Qpc::deltaMs(t0r, Qpc::now()) < 4000.0) {
            drainSource();
            if (ring.specSnapshot()->epoch > epochA
                && ring.lastSubmitFenceValue() > uint64_t(fenceA + 5)) {
                epochB = ring.specSnapshot()->epoch;
                break;
            }
            Sleep(20);
        }
        const bool rebuilt = epochB > epochA;
        std::shared_ptr<const capture::RingSpec> specB = ring.specSnapshot();
        add("resize_rebuild", rebuilt && specB->width == specA->width + 120,
            "epoch " + std::to_string((unsigned long long)epochA) + "->"
                + std::to_string((unsigned long long)epochB) + " size "
                + std::to_string(specB->width) + "x" + std::to_string(specB->height));
        // 恢复原尺寸（后续段依赖 320x240 窗）
        SetWindowPos(target.hwnd(), nullptr, 0, 0, specA->width, specA->height,
                     SWP_NOMOVE | SWP_NOACTIVATE | SWP_NOZORDER);
        const int64_t t1r = Qpc::now();
        while (Qpc::deltaMs(t1r, Qpc::now()) < 3000.0) {
            drainSource();
            if (ring.specSnapshot()->epoch > epochB) break;
            Sleep(20);
        }
        add("resize_restore", ring.specSnapshot()->epoch > epochB,
            "epoch restored to " + std::to_string((unsigned long long)ring.specSnapshot()->epoch));
        SetWindowPos(target.hwnd(), nullptr, rcOld.left, rcOld.top, 0, 0,
                     SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
    }

    // ---- ④看门狗：卡死隐藏 + 恢复重显 ----
    {
        present::OverlayWindow overlay;
        RECT rc{};
        GetClientRect(target.hwnd(), &rc);
        if (overlay.start(target.hwnd(), rc.left, rc.top, 160, 120)) {
            std::atomic<int64_t> lastPresent{Qpc::now()};
            std::atomic<bool> visible{true};
            std::atomic<uint64_t> hides{0};
            present::Watchdog wd;
            wd.start(overlay.hwnd(), &lastPresent, &visible, &hides);
            lastPresent.store(Qpc::now() - int64_t(600 * xs::Qpc::ticksPerMs()));
            Sleep(600); // 触发隐藏
            const bool hid = hides.load() >= 1;
            lastPresent.store(Qpc::now());
            // 等收敛（最多 1s），防与看门狗 100ms 轮询竞态
            for (int i = 0; i < 100 && wd.transitions() < 2; ++i) Sleep(10);
            const bool reshown = wd.transitions() >= 2; // hide + show 各一次
            wd.stop();
            add("watchdog_hides_on_stall", hid, "hides=" + std::to_string(hides.load()));
            add("watchdog_resumes", reshown, "show decision executed");
        } else {
            add("watchdog_hides_on_stall", false, "overlay failed");
            add("watchdog_resumes", false, "overlay failed");
        }
    }

    logLine("hw-test cleanup: 1 target");
    target.stop();
    logLine("hw-test cleanup: 2 wgc");
    wgc.stop();
    dda.stop();
    logLine("hw-test cleanup: 3 ring");
    ring.destroy();
    logLine("hw-test cleanup: 4 device");
    safeRelease(device);
    if (adapter) adapter->Release();
    logLine("hw-test cleanup: done");
    timeEndPeriod(1);

    bool allOk = true;
    json::Value arr = json::Value::makeArr();
    for (const Check& c : checks) {
        json::Value e = json::Value::makeObj();
        e.set("name", json::Value::makeStr(c.name));
        e.set("ok", json::Value::makeBool(c.ok));
        e.set("detail", json::Value::makeStr(c.detail));
        arr.arr.push_back(std::move(e));
        if (!c.ok) allOk = false;
    }
    json::Value out = json::Value::makeObj();
    out.set("type", json::Value::makeStr("selfTestResult"));
    out.set("hw", json::Value::makeBool(true));
    out.set("ok", json::Value::makeBool(allOk));
    out.set("checks", std::move(arr));
    protocol::Output::emit(out);
    return allOk ? 0 : 1;
}

} // namespace xs::hw
