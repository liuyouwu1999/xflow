// 引擎装配（live 模式）：设备/线程生命周期与让路-暂停-重建的接线。
// 线程清单（§6.2）：采集 / 呈现 / 看门狗 / 遥测 / 协议读（主线程）/ 覆盖层消息循环。
//
// 线程归属（M5 真机教训后的定稿）：
//   - 增强管线（NVOFA + 判据 + 合成）的装配/拆解只发生在采集线程；呈现线程经
//     InterpQuery::link 读取已发布的链路快照，try_lock 提交合成——两条线程谁也不等谁
//     （呈现线程阻塞 = 丢拍；旧路径里采集线程直接改写呈现引擎的句柄/对象）。
//   - 尺寸变化：帧环与呈现侧立即跟进（直通不断流）；增强管线等尺寸稳定后再重装
//     （NVOFA 重装实测约 40ms，逐次重建 = 拖拽 resize 期间持续拆装 + 看门狗闪隐）。
//   - 判定只作用于它所属的帧对（印章按帧对回写）；"上一对的判定贴到下一对"已废除。
// 退出：stdin EOF → 全部线程正常收尾（绝不强杀自己以外的任何进程）。
#pragma once

#include <windows.h>
#include <winver.h> // VS_FIXEDFILEINFO（platform.h 强制 LEAN_AND_MEAN，windows.h 不带）
#include <d3d11.h>
#include <dxgi1_2.h>
#include <timeapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <vector>

#include "capture/dda.h"
#include "capture/replay.h"
#include "capture/recorder.h"
#include "capture/shared_ring.h"
#include "capture/wgc.h"
#include "ai/ai_worker.h"
#include "common/com.h"
#include "common/crash_dump.h"
#include "common/log.h"
#include "common/mmcss.h"
#include "common/qpc.h"
#include "present/overlay.h"
#include "present/present_d3d11.h"
#include "present/compose_d3d11.h"
#include "flow/session_d3d11.h"
#include "present/watchdog.h"
#include "process/flow_stamp.h"
#include "process/criteria.h"
#include "process/criteria_gpu.h"
#include "process/route.h"
#include "timeline/controller.h"
#include "protocol/config.h"
#include "protocol/stdio.h"
#include "telemetry/telemetry.h"
#include "version.h"

namespace xs {

// 目标窗口所在显示器的适配器（采集与呈现都落在它上；跨适配器是 M5 课题）。
inline IDXGIAdapter1* adapterForWindow(HWND hwnd, IDXGIFactory1* factory)
{
    const HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    IDXGIAdapter1* adapter = nullptr;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        IDXGIOutput* output = nullptr;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC desc{};
            const bool hit = SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == mon;
            output->Release();
            if (hit) return adapter;
        }
        adapter->Release();
    }
    factory->EnumAdapters1(0, &adapter); // 兜底默认适配器
    return adapter;
}

// 驱动版本：读实际加载的光流库 nvofapi64.dll 的文件版本（NVIDIA 版号规则：
// 取版本号后 5 位，在末两位前加点，如 32.0.16.1088 → 610.88）。读不到返回 "-"。
// version.dll 动态加载（构建链零改动）。
inline std::string nvofaDriverVersion()
{
    using FnSize = DWORD(WINAPI*)(LPCWSTR, LPDWORD);
    using FnInfo = BOOL(WINAPI*)(LPCWSTR, DWORD, DWORD, LPVOID);
    using FnQuery = BOOL(WINAPI*)(LPCVOID, LPCWSTR, LPVOID*, UINT*);
    const HMODULE ver = LoadLibraryW(L"version.dll");
    if (!ver) return "-";
    const auto fnSize = reinterpret_cast<FnSize>(
        reinterpret_cast<void*>(GetProcAddress(ver, "GetFileVersionInfoSizeW")));
    const auto fnInfo = reinterpret_cast<FnInfo>(
        reinterpret_cast<void*>(GetProcAddress(ver, "GetFileVersionInfoW")));
    const auto fnQuery = reinterpret_cast<FnQuery>(
        reinterpret_cast<void*>(GetProcAddress(ver, "VerQueryValueW")));
    std::string out = "-";
    wchar_t path[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (fnSize && fnInfo && fnQuery && n && n < MAX_PATH - 20) {
        lstrcatW(path, L"\\nvofapi64.dll");
        DWORD unused = 0;
        const DWORD sz = fnSize(path, &unused);
        if (sz) {
            std::vector<uint8_t> data(sz);
            if (fnInfo(path, 0, sz, data.data())) {
                void* pv = nullptr;
                UINT len = 0;
                if (fnQuery(data.data(), L"\\", &pv, &len) && pv) {
                    const auto* fi = static_cast<const VS_FIXEDFILEINFO*>(pv);
                    const uint32_t c = (fi->dwFileVersionLS >> 16) & 0xFFFFu;
                    const uint32_t d = fi->dwFileVersionLS & 0xFFFFu;
                    char buf[32] = {};
                    _snprintf(buf, sizeof(buf) - 1, "%u%u", c, d); // 如 "161088"
                    const std::string s(buf);
                    if (s.size() >= 5)
                        out = s.substr(s.size() - 5, 3) + "." + s.substr(s.size() - 2);
                }
            }
        }
    }
    FreeLibrary(ver);
    return out;
}

class EngineApp {
public:
    // recordPath/replayPath 非空时启用对应模式（M3.5）：录制 = live + 异步写盘；
    // 回放 = 录制文件替代采集源（--hwnd 缺省时 main 提供 stub 窗口做覆盖层背景）。
    // autoStopMs > 0（仅 --hw-resize 复现台用）：活管线跑满即自动收尾返回，不读 stdin。
    // initialCfg：线程启动前的配置初值（复现台无 stdin 通道时的唯一注入口）。
    bool run(HWND target, const std::string& recordPath = {},
             const std::string& replayPath = {}, uint32_t autoStopMs = 0,
             const protocol::Config* initialCfg = nullptr)
    {
        target_ = target;
        replayMode_ = !replayPath.empty();
        Qpc::calibrate();
        timeBeginPeriod(1);

        // 设备（适配器 = 目标窗口所在显示器）
        IDXGIFactory1* factory = nullptr;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
        adapter_ = adapterForWindow(target, factory);
        if (!adapter_) {
            factory->Release();
            return false;
        }
        factory->Release();
        {
            DXGI_ADAPTER_DESC1 d{};
            adapter_->GetDesc1(&d);
            gpuName_ = WideToUtf8(d.Description);
            adapterLuid_ = d.AdapterLuid;
        }
        driverVersion_ = nvofaDriverVersion();
        if (FAILED(D3D11CreateDevice(adapter_, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                     D3D11_SDK_VERSION, &device11_, nullptr, nullptr))) {
            logLine("fatal: D3D11CreateDevice failed");
            return false;
        }

        // 采集环：初始尺寸 = 回放文件头（回放）或目标窗口（物理像素）
        RECT rc{};
        if (replayMode_) {
            std::string rreason;
            if (!replay_.open(replayPath, replayW_, replayH_, replayFrames_, rreason)) {
                logLine("fatal: replay open failed (%s)", rreason.c_str());
                return false;
            }
            logLine("replay: %ux%u %llu frames", unsigned(replayW_), unsigned(replayH_),
                    (unsigned long long)replayFrames_);
            if (!ring_.init(device11_, replayW_, replayH_)) {
                logLine("fatal: capture ring init failed");
                return false;
            }
        } else {
            // 整窗尺寸（WGC 采集含标题栏；覆盖层按 GetWindowRect 对齐）
            GetWindowRect(target, &rc);
            if (!ring_.init(device11_, UINT(rc.right - rc.left), UINT(rc.bottom - rc.top))) {
                logLine("fatal: capture ring init failed");
                return false;
            }
        }

        // 尺寸重建钩子：换槽纹理前先拆增强管线并等 GPU 完成边（NVOFA 注册在槽纹理上）
        ring_.setPreRebuildHook(&EngineApp::preRebuildHook, this);

        // 采集源：回放模式用录制文件；live 模式 WGC 优先，失败转 DDA（M1.3）
        if (replayMode_) {
            replay_.start(device11_, ring_, &replayStop_);
        } else if (!wgc_.start(target, device11_, ring_)) {
            logLine("wgc 不可用，转 DDA");
            wgc_.stop();
            const HMONITOR mon = MonitorFromWindow(target, MONITOR_DEFAULTTONEAREST);
            if (!dda_.start(mon, device11_)) {
                logLine("fatal: WGC 与 DDA 均不可用");
                emitError("capture: both WGC and DDA unavailable", true);
                return false;
            }
            usingDda_ = true;
        }

        // 控制事件（审阅门 P1-1）：每消费者独立 auto-reset，创建必须早于任何使用方
        controlEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr); // 广播兼容保留
        captureCtl_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        presentCtl_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!controlEvent_ || !captureCtl_ || !presentCtl_ || !stopEvent_) {
            logLine("fatal: create control events failed");
            return false;
        }

        // 覆盖层（屏幕物理像素矩形；初始位置由覆盖层线程的 followTargetRect 再校正，
        // 整窗矩形对齐 WGC 采集——审阅门 P0-2 + 真机双标题栏修复）
        RECT wrc{};
        GetWindowRect(target, &wrc);
        {
            wchar_t v[8] = {};
            probeLatency_ = GetEnvironmentVariableW(L"XS_PROBE_LATENCY", v, 8) == 1 && v[0] == L'1';
        }
        ring_.setProbe(probeLatency_);
        if (!overlay_.start(target, wrc.left, wrc.top, int(wrc.right - wrc.left),
                            int(wrc.bottom - wrc.top), /*excludeFromCapture=*/!probeLatency_)) {
            logLine("fatal: overlay window failed");
            return false;
        }

        overlayHwnd_.store(overlay_.hwnd(), std::memory_order_release);
        std::shared_ptr<const capture::RingSpec> spec = ring_.specSnapshot();
        if (!present_.init(overlay_.hwnd(), *spec, adapter_, &counters_)) {
            logLine("fatal: present init failed");
            return false;
        }
        present_.setRing(&ring_);
        present_.setControlEvent(presentCtl_);
        present_.setLastPresentQpc(&lastPresentQpc_);
        present_.setVisibilityCb([](void* ctx, bool v) {
            static_cast<present::OverlayWindow*>(ctx)->setVisible(v);
        }, &overlay_);
        present_.setFreshFrameCb([](void* ctx, int w, int h) {
            static_cast<present::OverlayWindow*>(ctx)->notifyPresentedSize(w, h);
        }, &overlay_);
        present_.setEventCb([](void*, const char* name, const char* detail) {
            protocol::Output::emit(protocol::eventMessage(name, detail));
        }, nullptr);
        // 合成链路回调恒装（活路径）：某拍是否插帧由引擎回填的 q.link 决定
        present_.setComposeLink(nullptr, nullptr, &EngineApp::interpQueryFn, this,
                                &EngineApp::composeSubmitFn, this);
        if (!ring_.setReclaimFence(present_.presFenceHandle())) {
            logLine("fatal: setReclaimFence failed");
            return false;
        }

        // 增强管线首装（线程启动前）。失败不致命：采集循环按"尺寸稳定"重试——
        // 真机启动瞬间窗口只有 160x28，NVOFA 起不来，等窗口长出来自愈。
        {
            const auto specNow = ring_.specSnapshot();
            lastStartTick_ = GetTickCount64();
            if (tryStartEnhancePipeline(specNow)) {
                logLine("enhance: pipeline ready (%ux%u, grid4, interp on)", specNow->width,
                        specNow->height);
            } else {
                logLine("enhance: start failed (%s) —— 尺寸稳定后重试",
                        lastStartReason_.c_str());
            }
        }

        // 时间轴控制器（刷新周期取自呈现设备实测；Δ 初值 = 一个刷新周期，
        // 遥测循环用 GetFrameStatistics 实测的呈现→上屏 p50 替换）
        {
            timeline::ControllerConfig tcfg;
            const double hz = present_.refreshHz();
            tcfg.refreshPeriodMs = hz > 1.0 ? 1000.0 / hz : 6.94;
            tcfg.deltaMs = tcfg.refreshPeriodMs;
            tl_ = std::make_unique<timeline::LController>(tcfg);
            logLine("timeline: controller on (%.1f Hz)", hz);
        }

        watchdog_.start(&overlay_, &lastPresentQpc_, &overlayVisible_, &counters_.watchdogHides);
        watchdog_.setVisibilityCb([](void* ctx, bool v) {
            static_cast<present::OverlayWindow*>(ctx)->setVisible(v);
        }); // 审阅 P1-3：不接线则"卡死隐藏"只涨计数器不动窗口
        watchdog_.setEventCb([](void*, const char* name, const char* detail) {
            protocol::Output::emit(protocol::eventMessage(name, detail)); // E5：watchdog 事件上报
        }, nullptr);

        emitReady("startup"); // 管线随后装配，装配完再发 "ok"（应用按 reason 区分）

        // 线程
        if (!recordPath.empty()) {
            // 启动期录制：注入一次录制配置，首拍由 updateRecorder 统一启动（同款路径）
            protocol::Config rcfg; // 遮蔽外层 RECT rc（MSVC C4457）
            rcfg.recordFrames = true;
            rcfg.recordPath = recordPath;
            config_.store(std::make_shared<const protocol::Config>(rcfg));
        }
        if (initialCfg) config_.store(std::make_shared<const protocol::Config>(*initialCfg));
        captureThread_ = CreateThread(nullptr, 0,
                                      replayMode_ ? replayCaptureProc : captureProc, this,
                                      0, nullptr);
        presentThread_ = CreateThread(nullptr, 0, presentProc, this, 0, nullptr);
        telemetryThread_ = CreateThread(nullptr, 0, telemetryProc, this, 0, nullptr);

        if (replayMode_ || recorder_) {
            // 回放/录制模式：喂完（或录满）+ 2s 收尾即退出（无交互）
            while (WaitForSingleObject(stopEvent_, 250) == WAIT_TIMEOUT) {
                if (replayMode_ && replayStop_.load(std::memory_order_relaxed)) {
                    Sleep(2000);
                    break;
                }
            }
        } else if (autoStopMs) {
            // 复现台：活管线跑满 autoStopMs 即收尾（无 stdin 通道）
            WaitForSingleObject(stopEvent_, autoStopMs);
        } else {
            // 协议读（主线程；stdin EOF = 退出）
            std::string line;
            while (protocol::readLine(line)) {
                const json::ParseResult r = json::parse(line);
                if (!r.ok) {
                    ++badLines_;
                    logLine("protocol: bad line (%s)", r.error.c_str());
                    continue;
                }
                const json::Value* type = r.value.find("type");
                if (type && type->isStr() && type->str == "config") {
                    config_.store(std::make_shared<const protocol::Config>(
                        protocol::mergeConfig(*config_.load(), r.value)));
                    SetEvent(captureCtl_);
                    SetEvent(presentCtl_);
                }
                // 其他类型暂不识别即忽略（向前兼容）
            }
        }

        shutdown();
        return true;
    }

    telemetry::Counters counters_;

    // 复现台/验收观测点（只读）
    uint64_t interpFrames() const { return present_.interpFrames(); }
    uint64_t ringEpoch() const { return ring_.specSnapshot()->epoch; }
    uint64_t ringAnomalies() { return ring_.ring().anomalies(); }
    bool composeReady() const { return pipelineLive_.load(std::memory_order_acquire); }
    // 实测台访问点（--hw-latency）
    HWND overlayHwnd() const { return overlayHwnd_.load(std::memory_order_acquire); }
    const present::PresentEngineD3D11& presentEngine() const { return present_; }
    std::vector<capture::SharedRing::CapProbeRec> captureProbe() const { return ring_.probeCopy(); }

private:
    static DWORD WINAPI captureProc(void* p)
    {
        crash::nameThread(L"xs-capture");
        static_cast<EngineApp*>(p)->captureLoop();
        return 0;
    }
    static DWORD WINAPI replayCaptureProc(void* p)
    {
        crash::nameThread(L"xs-capture");
        static_cast<EngineApp*>(p)->replayCaptureLoop();
        return 0;
    }
    static DWORD WINAPI presentProc(void* p)
    {
        crash::nameThread(L"xs-present");
        static_cast<EngineApp*>(p)->presentLoop();
        return 0;
    }
    static DWORD WINAPI telemetryProc(void* p)
    {
        crash::nameThread(L"xs-telemetry");
        static_cast<EngineApp*>(p)->telemetryLoop();
        return 0;
    }

    // 采集线程：取帧 → 光流/判据。两种源共用后半段（活循环一条路径）。
    void captureLoop()
    {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        registerMmcss(L"Capture");
        while (WaitForSingleObject(stopEvent_, 0) != WAIT_OBJECT_0) {
            const auto cfg = config_.load();
            // 让路（§6.9）：enabled=false → 停采集；paused → 采集保持热路径
            if (!cfg->enabled) {
                WaitForSingleObject(captureCtl_, INFINITE); // auto-reset：醒来即消费信号
                continue;
            }
            // 信箱投递（槽纹理的 CopyResource + 围栏 Signal）用的是和光流/合成同一个 immediate context，
            // 呈现线程的合成提交可能同时发生——必须进 ctxSeq_。D3D11 的 immediate context 不是线程安全的
            //（2026-11-29 驱动崩溃排查：此前只有光流/合成进锁，投递没进）。等待（轮询/睡眠）在锁外。
            int submitted = 0;
            if (usingDda_) {
                bool got = false;
                {
                    std::lock_guard<std::recursive_mutex> lock(ctxSeq_);
                    got = dda_.drainOnce(ring_) != 0;
                }
                if (got) {
                    submitted = 1;
                } else if (!dda_.alive()) {
                    dda_.restart(); // 模式切换/权限恢复后自愈（§6.9 重建路径）
                    Sleep(50);
                } else {
                    Sleep(2);
                }
            } else if (WaitForSingleObject(stopEvent_, capture::WgcSource::kPollMs)
                       == WAIT_TIMEOUT) {
                std::lock_guard<std::recursive_mutex> lock(ctxSeq_);
                submitted = wgc_.drain(ring_); // 尺寸变化 → 重建 → 拆装会重入这把锁（递归）
            }
            // 采集停摆自愈（2026-11-30 真机：WGC 会话在窗口尺寸反复重建后卡死，页面一直在更新
            // 但采集 0 帧——覆盖层永远重复旧帧 = 用户看到的"死掉的窗口/重影"）。
            // 判定：引擎在跑（enabled 且非暂停）且长时间没有新提交。分级恢复：
            //   1.5s：轻推目标窗口重绘（InvalidateRect，非侵入）
            //   4.0s：重建 WGC 会话（新会话的首帧不依赖内容变化，能可靠解卡）
            if (submitted == 0 && !usingDda_ && cfg->enabled && !cfg->paused && wgc_.started()) {
                const int64_t ls = ring_.lastSubmitQpc();
                const double ageMs = ls > 0 ? Qpc::deltaMs(ls, Qpc::now()) : 0.0;
                const ULONGLONG nowTick = GetTickCount64();
                // 拖动/尺寸变化期间不做任何干预（2026-11-30 真机：拖动窗口时捕获本来就会
                // 暂停出帧，旧策略每 4 秒强制重绘+重建会话，明显卡顿）。静止内容同样会
                // 长时间无新帧——这是正常的，重建只会带来无谓开销。所以门槛放高：
                //   6 秒：轻推（异步 Invalidate，不阻塞窗口线程）
                //   12 秒：重建会话（冷却 12 秒）；最小化/拖动中不重建
                bool moving = false;
                if (target_ && IsWindow(target_)) {
                    RECT tr{};
                    if (GetWindowRect(target_, &tr)) {
                        if (tr.left != lastTargetRect_.left || tr.top != lastTargetRect_.top
                            || tr.right != lastTargetRect_.right || tr.bottom != lastTargetRect_.bottom) {
                            lastTargetRect_ = tr;
                            lastTargetMoveMs_ = nowTick;
                        }
                        moving = nowTick - lastTargetMoveMs_ < 1500;
                    }
                }
                if (ls > 0 && ageMs > 6000.0 && !moving && nowTick - lastStallNudgeMs_ > 10000) {
                    lastStallNudgeMs_ = nowTick;
                    if (target_ && IsWindow(target_))
                        RedrawWindow(target_, nullptr, nullptr,
                                     RDW_INVALIDATE | RDW_ALLCHILDREN); // 异步：不卡拖动
                    logLine("wgc: 采集停摆 %.0f ms（页面可能在更新，先轻推重绘）", ageMs);
                }
                if (ls > 0 && ageMs > 12000.0 && !moving && nowTick - lastRecreateMs_ > 12000
                    && !(target_ && IsIconic(target_))) {
                    lastRecreateMs_ = nowTick;
                    {
                        std::lock_guard<std::recursive_mutex> lock(ctxSeq_);
                        wgc_.stop();
                        const bool ok = wgc_.start(target_, device11_, ring_);
                        logLine("wgc: 采集停摆 %.0f ms —— 重建会话 %s", ageMs,
                                ok ? "完成" : "失败");
                    }
                }
            }
            if (submitted > 0) {
                const int64_t now = Qpc::now();
                counters_.srcRate.push(now);
                counters_.srcFrames.fetch_add(uint64_t(submitted), std::memory_order_relaxed);
                runNvofOnce();
            } else {
                ensureEnhancePipeline(); // 无新帧也推进：重装不必等下一帧
            }
            pollCriteria();
            pollSynthGpu();
            // 拥塞计数（inUse 近似口径）
            if (ring_.ring().inUse() >= SlotRing::kSlots)
                counters_.captureSkip.fetch_add(1, std::memory_order_relaxed);
            updateRecorder(*cfg);
            if (recorder_) {
                recorder_->pollAll();
                if (recorder_->full()) {
                    // 录满只停录制不停引擎（E5）：此前 SetEvent(stopEvent_) 把整个会话
                    // 一起杀掉（实测 900 帧后引擎退出）。flush 落盘、摘除 hook、发事件。
                    ring_.setRecorder(nullptr);
                    recorder_->stop();
                    recordLimitPath_ = recorder_->path();
                    recorder_.reset();
                    protocol::Output::emit(
                        protocol::eventMessage("recordDone", "frame limit reached"));
                    logLine("record: 上限已到，录制停止（引擎继续运行）");
                }
            }
        }
    }

    // M3.5 回放模式采集循环：新票 → 光流/判据（与 WGC 分支同款消费）
    void replayCaptureLoop()
    {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        registerMmcss(L"Capture");
        SlotRing::Ticket last{};
        while (WaitForSingleObject(stopEvent_, 0) != WAIT_OBJECT_0) {
            const auto cfg = config_.load();
            if (!cfg->enabled) {
                WaitForSingleObject(captureCtl_, INFINITE);
                continue;
            }
            const SlotRing::Ticket t = ring_.lastSubmittedTicket();
            if (t.slot >= 0 && (t.slot != last.slot || t.generation != last.generation)) {
                last = t;
                runNvofOnce();
            } else {
                ensureEnhancePipeline();
            }
            pollCriteria();
            pollSynthGpu();
            Sleep(2);
        }
    }

    // ================= 增强管线（NVOFA + 判据 + 合成）：只归采集线程 =================
    // ctxSeq_ 串行化"采集线程的多调用序列"与"呈现线程的合成提交"（共享 immediate
    // context）。拆装期间采集线程持锁；呈现侧 try_lock 失败即本拍直通——永不等待。

    // 环重建钩子（采集线程内，sink.rebuild 开头）：槽纹理换血前先拆管线
    static void preRebuildHook(void* ctx)
    {
        static_cast<EngineApp*>(ctx)->teardownEnhance();
    }

    std::shared_ptr<const present::ComposeLink> linkSnapshot() const
    {
        std::lock_guard<std::mutex> lock(linkMutex_);
        return link_;
    }

    void publishLink(std::shared_ptr<const present::ComposeLink> link)
    {
        std::lock_guard<std::mutex> lock(linkMutex_);
        link_ = std::move(link);
    }

    // 呈现线程每拍：给出与"呈现侧已打开的环代际"匹配的链路；没有 = 本拍只直通
    std::shared_ptr<const present::ComposeLink> linkFor(uint64_t epoch) const
    {
        std::shared_ptr<const present::ComposeLink> l = linkSnapshot();
        return (l && l->epoch == epoch) ? l : nullptr;
    }

    void emitReady(const char* reason) const
    {
        const bool live = pipelineLive_.load(std::memory_order_acquire);
        protocol::Output::emit(protocol::readyMessage(
            /*interp=*/live, /*nvofa=*/live, /*crossAdapter=*/false, /*hdr=*/false, gpuName_,
            driverVersion_, std::to_string(D3D11_SDK_VERSION), reason));
    }

    bool makeFlowTextures(const std::shared_ptr<const capture::RingSpec>& spec)
    {
        releaseFlowTextures();
        D3D11_TEXTURE2D_DESC fd{};
        fd.Width = UINT((spec->width + 3) / 4);
        fd.Height = UINT((spec->height + 3) / 4);
        fd.MipLevels = 1;
        fd.ArraySize = 1;
        fd.Format = DXGI_FORMAT_R16G16_SINT;
        fd.SampleDesc.Count = 1;
        fd.Usage = D3D11_USAGE_DEFAULT;
        fd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_TEXTURE2D_DESC cd = fd;
        cd.Format = DXGI_FORMAT_R8_UINT;
        for (int i = 0; i < 2; ++i) {
            ID3D11Texture2D** flow11[] = {&flowBack11_[i], &flowFwd11_[i]};
            for (int k = 0; k < 2; ++k) {
                if (FAILED(device11_->CreateTexture2D(&fd, nullptr, flow11[k]))) return false;
            }
            ID3D11Texture2D** cost11[] = {&flowCostF11_[i], &flowCostB11_[i]};
            for (int k = 0; k < 2; ++k) {
                if (FAILED(device11_->CreateTexture2D(&cd, nullptr, cost11[k]))) return false;
            }
        }
        return true;
    }

    void releaseFlowTextures()
    {
        for (int i = 0; i < 2; ++i) {
            safeRelease(flowBack11_[i]);
            safeRelease(flowFwd11_[i]);
            safeRelease(flowCostF11_[i]);
            safeRelease(flowCostB11_[i]);
        }
    }

    // 装配（调用方须保证当前无活管线）。成功 = 链路已发布，插帧即刻可用。
    bool tryStartEnhancePipeline(const std::shared_ptr<const capture::RingSpec>& spec)
    {
        bool ok = false;
        bool critOk = false;
        std::string reason;
        HANDLE otNt = nullptr, cfNt = nullptr;
        {
            std::lock_guard<std::recursive_mutex> lock(ctxSeq_);
            ++composeGen_;
            ID3D11DeviceContext* ctx0 = nullptr;
            device11_->GetImmediateContext(&ctx0);
            ok = of11_.init(device11_, ctx0, spec->width, spec->height, xs::flow11::kGrid4,
                            reason);
            ctx0->Release();
            if (ok) {
                pipelineLive_.store(true, std::memory_order_release); // 会话已存在
                ok = makeFlowTextures(spec)
                  && compose_.init(device11_, spec->width, spec->height, &otNt, &cfNt);
                if (ok) {
                    // gFlow 布局 t8..t11：pair0(back,fwd) pair1(back,fwd)（着色器约定）
                    ID3D11Texture2D* slotTex[SlotRing::kSlots] = {};
                    for (int slot = 0; slot < SlotRing::kSlots; ++slot)
                        slotTex[slot] = ring_.slotTexture(slot);
                    ID3D11Texture2D* flowTex[4] = {flowBack11_[0], flowFwd11_[0],
                                                   flowBack11_[1], flowFwd11_[1]};
                    ok = compose_.bindSlotTextures(slotTex, SlotRing::kSlots)
                      && compose_.bindFlowTextures(flowTex, 4);
                }
                if (ok) {
                    for (int slot = 0; slot < SlotRing::kSlots && ok; ++slot)
                        ok = of11_.registerResource(ring_.slotTexture(slot), &slotReg_[slot]);
                    for (int i = 0; i < 2 && ok; ++i) {
                        ok = of11_.registerResource(flowBack11_[i], &backReg_[i])
                          && of11_.registerResource(flowFwd11_[i], &fwdReg_[i])
                          && of11_.registerResource(flowCostF11_[i], &costFReg_[i])
                          && of11_.registerResource(flowCostB11_[i], &costBReg_[i]);
                    }
                }
                if (ok) {
                    ID3D11Texture2D* critSlots[SlotRing::kSlots] = {};
                    for (int slot = 0; slot < SlotRing::kSlots; ++slot)
                        critSlots[slot] = ring_.slotTexture(slot);
                    std::string creason;
                    critOk = criteriaGpu_.init(device11_, spec->width, spec->height,
                                               (spec->width + 3) / 4, (spec->height + 3) / 4, 64,
                                               creason)
                          && criteriaGpu_.bindSlots(critSlots, SlotRing::kSlots)
                          && criteriaGpu_.bindFlows(flowBack11_[0], flowFwd11_[0],
                                                    flowBack11_[1], flowFwd11_[1])
                          && criteriaGpu_.bindCosts(flowCostF11_[0], flowCostF11_[1]);
                    if (!critOk) logLine("enhance: criteria pass off (%s)", creason.c_str());
                }
                // AI 拍（R2）：合成器装 AI 输出纹理 + 槽纹理 SRV（尺寸重建后随管线重装）。
                if (ok) {
                    ai_.ctxSeq_ = &ctxSeq_;
                    compose_.initAi(960, 512);
                    ID3D11Texture2D* aiSlots[SlotRing::kSlots] = {};
                    for (int slot = 0; slot < SlotRing::kSlots; ++slot)
                        aiSlots[slot] = ring_.slotTexture(slot);
                    ai_.bindSlots(device11_, aiSlots, SlotRing::kSlots, spec->width,
                                  spec->height);
                }
                if (!ok && cfNt) { // init 中途失败：句柄不入台账，就地关
                    CloseHandle(cfNt);
                    cfNt = nullptr;
                }
                if (!ok && otNt) {
                    CloseHandle(otNt);
                    otNt = nullptr;
                }
            }
        }
        if (!ok) {
            teardownEnhance(); // 半装残留（会话/纹理）一律清干净
            lastStartReason_ = reason.empty() ? "bind/register failed" : reason;
            return false;
        }
        auto link = std::make_shared<present::ComposeLink>();
        link->gen = composeGen_;
        link->epoch = spec->epoch;
        link->outTexNt = otNt;
        link->fenceNt = cfNt;
        publishLink(std::shared_ptr<const present::ComposeLink>(std::move(link)));
        pipelineEpoch_.store(spec->epoch, std::memory_order_release);
        criteriaReady_.store(critOk, std::memory_order_release);
        return true;
    }

    // 拆解（采集线程，或停机时主线程）。顺序：撤链路 → 等 GPU 完成边 → 销毁会话
    // → 销毁合成/判据 → 流纹理。NVOFA 会话必须在在飞 execute 完成之后销毁。
    void teardownEnhance()
    {
        const bool wasLive = pipelineLive_.load(std::memory_order_relaxed);
        if (!wasLive && !linkSnapshot()) return;
        {
            std::lock_guard<std::recursive_mutex> lock(ctxSeq_);
            publishLink(nullptr); // 先撤链路：此后呈现侧只直通
            if (!ring_.waitIdle(100) || !compose_.waitIdle(100))
                logLine("enhance: teardown 时 GPU 未在 100ms 内追平（继续拆）");
            of11_.destroy(); // 隐式注销全部注册（显式 unregister 在 610.88 上崩）
            criteriaGpu_.destroy();
            compose_.destroy();
            ai_.unbindSlots(); // 槽纹理随代际换血，AI 的 SRV 一并撤
            ++composeGen_;
            pipelineLive_.store(false, std::memory_order_release);
            pipelineEpoch_.store(0, std::memory_order_release);
            criteriaReady_.store(false, std::memory_order_release);
            criteriaState_.reset();
            lastVerdict_ = criteria::Verdict{};
            critOverwrittenSeen_ = 0;
        }
        releaseFlowTextures();
        if (wasLive) {
            logLine("enhance: pipeline torn down");
            if (WaitForSingleObject(stopEvent_, 0) != WAIT_OBJECT_0)
            emitReady("resizing"); // 拆管线 = 尺寸重建/设备恢复前奏，应用据此进重连态
        }
    }

    // 尺寸稳定后（去抖）装配；失败按固定间隔重试。采集线程每轮调用。
    void ensureEnhancePipeline()
    {
        const auto spec = ring_.specSnapshot();
        if (pipelineLive_.load(std::memory_order_relaxed)
            && pipelineEpoch_.load(std::memory_order_relaxed) == spec->epoch)
            return;
        const ULONGLONG now = GetTickCount64();
        if (now - ring_.lastRebuildTick() < kResizeSettleMs) return; // 尺寸还在动
        // 应用最小化时 WGC 给的是 160x28 一类的"图标尺寸"：装配必然失败，别每 400ms 试一次刷日志
        // （2026-11-29 真机：最小化期间日志每秒多两行、NVOFA 反复初始化）。还原后尺寸回来自然会装配。
        if (spec->width < 64 || spec->height < 64) {
            if (!startSuspendedSmall_) {
                startSuspendedSmall_ = true;
                logLine("enhance: capture %ux%u (window minimized?) —— pipeline on hold", spec->width,
                        spec->height);
            }
            return;
        }
        startSuspendedSmall_ = false;
        if (now - lastStartTick_ < kStartRetryMs) return;           // 失败退避
        lastStartTick_ = now;
        if (tryStartEnhancePipeline(spec)) {
            logLine("enhance: pipeline ready (%ux%u, grid4, interp on)", spec->width,
                    spec->height);
            emitReady("ok");
        } else {
            logLine("enhance: start failed (%s) —— %ums 后重试", lastStartReason_.c_str(),
                    unsigned(kStartRetryMs));
        }
    }

    // M4 审阅 P1-4：录制运行时启停（A.3 recordFrames/recordPath 是运行时键）。
    // 采集线程串行调用；启停切换在帧边界生效。录满自动停后同路径不重启——
    // 应用要再录需换路径（或先关再开）。
    void updateRecorder(const protocol::Config& cfg)
    {
        if (replayMode_) return; // 回放模式录制语义未定义，不启用
        if (cfg.recordFrames && !recorder_) {
            std::string path = cfg.recordPath;
            if (path.empty()) path = "XS_RECORD_" + std::to_string(GetTickCount64()) + ".xsr";
            if (path == recordLimitPath_) return; // 录满自动停：同路径不再重启
            recorder_ = std::make_unique<capture::Recorder>();
            std::string rreason;
            if (recorder_->init(device11_, path, ring_.specSnapshot()->width,
                                ring_.specSnapshot()->height, 900, rreason)) {
                ring_.setRecorder(recorder_.get());
                recordLimitPath_.clear();
                logLine("record: on (%s)", path.c_str());
            } else {
                logLine("record: init failed (%s)", rreason.c_str());
                recorder_.reset();
            }
        } else if (!cfg.recordFrames && recorder_) {
            ring_.setRecorder(nullptr);
            recorder_->stop();
            recorder_.reset();
            recordLimitPath_.clear();
            logLine("record: off");
        }
    }

    void presentLoop()
    {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        registerMmcss(L"Games");
        bool rebuiltOnce = false;
        while (WaitForSingleObject(stopEvent_, 0) != WAIT_OBJECT_0) {
            const auto cfg = config_.load();
            present_.tick(*cfg);
            overlayVisible_ = cfg->enabled && !cfg->paused;
            // 配置可见性真正下发（此前只写原子量没人执行——覆盖层在非串流页常驻
            // 可见并锁 Z 序 = 主页点击全部被盖，真机实测）。看门狗只管自己的
            // 卡死隐藏/恢复周期；这里的隐藏是配置性的，看门狗不会越权重现。
            if (cfgVisApplied_ != overlayVisible_.load(std::memory_order_relaxed)) {
                cfgVisApplied_.store(overlayVisible_.load(std::memory_order_relaxed),
                                     std::memory_order_relaxed);
                overlay_.setVisible(overlayVisible_.load(std::memory_order_relaxed));
            }

            // excludeRects 镂空（抽屉等页面 UI 透出；快照发布跨线程安全）
            if (cfg->excludeRects != lastExcludeRects_) {
                lastExcludeRects_ = cfg->excludeRects;
                logLine("overlay: excludeRects -> %zu", cfg->excludeRects.size());
                std::vector<RECT> rects;
                for (const auto& r : cfg->excludeRects)
                    rects.push_back({LONG(r.x), LONG(r.y), LONG(r.x + r.w), LONG(r.y + r.h)});
                overlay_.setExcludeRects(rects);
            }

            // 黑场计时（D6 → §6.9）：印章 black 连续 ≥800ms → 隐藏覆盖层；内容恢复重显
            {
                flow::FlowStamp::Snap bs;
                fstamp_.load(bs);
                const bool black = criteriaReady_.load(std::memory_order_acquire)
                                && (bs.flags & xs::route::kFlagBlack) != 0;
                const int64_t nowUs = int64_t(Qpc::deltaMs(0, Qpc::now()) * 1000.0);
                if (black) {
                    if (blackSinceUs_ == 0) {
                        blackSinceUs_ = nowUs;
                    } else if (!blackHidden_ && nowUs - blackSinceUs_ > 800000) {
                        blackHidden_ = true;
                        overlay_.setVisible(false);
                        counters_.blackHides.fetch_add(1, std::memory_order_relaxed);
                        logLine("black: overlay hidden");
                    }
                } else if (blackHidden_) {
                    blackHidden_ = false;
                    blackSinceUs_ = 0; // 复位起始点（审阅 P2-1：旧起点会让单帧黑即闪隐）
                    overlay_.setVisible(true);
                    logLine("black: content resumed, overlay shown");
                } else {
                    blackSinceUs_ = 0;
                }
            }
            if (present_.deviceRemoved()) {
                present_.clearDeviceRemoved();
                // §6.9：设备丢失 → 全量重建一次，再失败让路上报
                if (rebuiltOnce) {
                    logLine("present: 设备再次移除，停心跳让应用监督接管（fatal）");
                    protocol::Output::emit(protocol::eventMessage("degraded",
                                                                   "device removed twice"));
                    protocol::Output::emit(
                        protocol::errorMessage("present device removed twice", false));
                    heartbeatAlive_ = false; // 遥测停发 → 应用 >2s 无心跳杀+重启（§6.9）
                    break;
                }
                rebuiltOnce = true;
                protocol::Output::emit(protocol::eventMessage("deviceLost", "rebuilding once"));
                present_.destroy();
                std::shared_ptr<const capture::RingSpec> specNow = ring_.specSnapshot();
                if (present_.init(overlay_.hwnd(), *specNow, adapter_, &counters_)) {
                    present_.setRing(&ring_);
                    present_.setControlEvent(presentCtl_);
                    present_.setLastPresentQpc(&lastPresentQpc_);
                    present_.setComposeLink(nullptr, nullptr, &EngineApp::interpQueryFn, this,
                                            &EngineApp::composeSubmitFn, this);
                    if (!ring_.setReclaimFence(present_.presFenceHandle())) {
                        logLine("present: 重建后 setReclaimFence 失败，让路上报");
                        protocol::Output::emit(
                            protocol::eventMessage("degraded", "reclaim fence failed"));
                        break;
                    }
                    logLine("present: 重建完成");
                } else {
                    logLine("present: 重建失败，让路上报");
                    protocol::Output::emit(
                        protocol::eventMessage("degraded", "present rebuild failed"));
                    break;
                }
            }
        }
    }

    // 呈现线程每拍查询（present_.tick 内）：链路代际相符且印章与当前帧对（槽位+代际）
    // 完全一致才允许插帧。不匹配 = 本拍直通——除非零等待外推（E4）：印章帧对落后于
    // 信箱帧对（新帧已收、它的流还没算完）且时间轴已越过印章帧对末端，此时用印章
    // 帧对的光流外推 B（prev/cur 都指 B 槽：A 权重为 0，无需第三份槽引用）。
    static void interpQueryFn(void* ctx, present::PresentEngineD3D11::InterpQuery& q)
    {
        auto* self = static_cast<EngineApp*>(ctx);
        q.link = self->linkFor(q.epoch);
        if (!q.link) return;
        flow::FlowStamp::Snap s;
        self->fstamp_.load(s);
        if (!s.usable || s.fenceVal == 0) return;
        // 印章比信箱里的最新帧旧（新帧刚到，采集线程提交后紧接着就发布它的光流）：短暂等一下再定。
        // 等到了本拍就能合成；等不到呈现侧保持印章里的当前帧（q.stale）。旧实现在这个窗口里
        // 直接把新帧顶上屏——它还没到时间（时间轴此刻在新帧对起点），下一拍又跳回来：
        // 2026-11-29 用户反馈"有些地方掉帧很严重"的主因。
        if (s.curSlot != uint32_t(q.curSlot) || s.curGen != q.curGen) {
            self->counters_.stampWaits.fetch_add(1, std::memory_order_relaxed);
            const int64_t t0 = Qpc::now();
            for (;;) {
                SwitchToThread();
                self->fstamp_.load(s);
                if (!s.usable) break;
                if (s.curSlot == uint32_t(q.curSlot) && s.curGen == q.curGen) break;
                if (Qpc::deltaMs(t0, Qpc::now()) * 1000.0 > kStampWaitUs) break;
            }
        }
        // 时间轴步进（呈现线程；LController 内部互斥）。两个分支都要步进——t 单调。
        // v = 上屏时刻（glass time = 现在 + 实测呈现延迟 Δ）：L 的口径是「玻璃滞后」
        // （L_min = T+p+c+Δ 已含 Δ），t = v − L 的年龄才正好是 L——传墙钟会把内容
        // 显示得比设计老一个 Δ（E1 实测合成模式 13.7ms，教训记 §6.1）。
        const double deltaNow = self->present_.displayLatencyP50Ms();
        const double deltaGuess =
            deltaNow > 0.0 ? deltaNow : (self->tl_ ? self->tl_->refreshPeriodMs() : 0.0);
        const double nowMs = Qpc::deltaMs(0, Qpc::now()) + deltaGuess;
        const double s_tA = double(s.tAUs) / 1000.0;
        const double s_tB = double(s.tBUs) / 1000.0;
        const double s_span = s_tB - s_tA > 1.0 ? s_tB - s_tA : 1.0;
        const bool pairUsable = (s.flags & (xs::route::kFlagCut | xs::route::kFlagStall
                                            | xs::route::kFlagDup)) == 0;
        const double t = self->tl_ ? self->tl_->step(nowMs, s_tA, s_tB, pairUsable) : nowMs;

        // 印章的 B 就是信箱里的最新帧 = 同一对。A 以印章为准（信箱"只留最新"，两拍之间到了两帧时
        // 呈现侧的历史里没有印章的 A）——呈现侧按票面补认领引用（ensurePairRefs）。
        if (s.curSlot == uint32_t(q.curSlot) && s.curGen == q.curGen) {
            q.usable = true;
            q.flowIdx = s.pairIdx;
            q.flags = s.flags;
            q.pair_tA = s_tA;
            q.pair_tB = s_tB;
            q.route = uint8_t(xs::route::decide(s.flags, t, q.pair_tA, q.pair_tB));
            // 低延迟外推模式已按用户要求删除（2026-11-30）：时间轴走出帧对时 φ 夹到 1，
            // 呈现侧按 route 保持 B / 直通。φ>1 的着色器分支保留但不再被喂到。
            q.late = false;
            q.phi = float(std::min(1.0, std::max(0.0, (t - q.pair_tA) / s_span)));
            q.prevSlot = int(s.prevSlot);
            q.prevGen = s.prevGen;
            return;
        }
        // 还是落后（新帧的光流没等到）：本拍既不能合成、也不能提前显示新帧。把印章里的那一对
        // 交给呈现侧去"保持当前帧"。
        {
            q.stale = true;
            q.flags = s.flags;
            q.pair_tA = s_tA;
            q.pair_tB = s_tB;
            q.phi = float(std::min(1.0, std::max(0.0, (t - q.pair_tA) / s_span)));
            q.prevSlot = int(s.prevSlot);
            q.prevGen = s.prevGen;
            q.curSlot = int(s.curSlot);
            q.curGen = s.curGen;
            return;
        }
    }

    // 呈现线程：一次合成 dispatch 提交。try_lock——采集线程正在 execute/拆装时本拍
    // 不插帧（退直通），呈现线程绝不阻塞。锁内再核对链路实例号：链路可能刚被撤。
    // AI 拍（R2）：印章帧对的 AI 结果已发布、φ 落在设计点容差内 → 本拍用 AI 帧替代
    // 着色器合成；没对上（worker 没跑完/迟到了）→ 现有着色器照常，绝不等待。
    static uint64_t composeSubmitFn(void* ctx,
                                    const present::PresentEngineD3D11::InterpQuery& q)
    {
        auto* self = static_cast<EngineApp*>(ctx);
        if (!q.link) return 0;
        std::unique_lock<std::recursive_mutex> lock(self->ctxSeq_, std::try_to_lock);
        if (!lock.owns_lock()) return 0;
        if (q.link->gen != self->composeGen_
            || !self->pipelineLive_.load(std::memory_order_relaxed))
            return 0;
        const auto cfgNow = self->config_.load();
        if (cfgNow->aiInterp && q.usable && !q.late && q.phi > 0.25f && q.phi < 0.95f) {
            const ai::AiWorker::Result r = self->ai_.publishedResult();
            const float dt = q.phi > r.t ? q.phi - r.t : r.t - q.phi;
            // 0.15：2 倍倍数下每对只有一张合成拍，落点随刷新栅格相位摆动——0.12 时
            // 约十分之一对的 AI 结果等不到拍（aiLost ≈10%），放宽到 ±0.15（≈3ms@48fps）
            if (r.curGen == uint64_t(q.curGen) && dt <= 0.15f
                && self->compose_.aiReady()) {
                const uint64_t v = self->compose_.submitAiFrame(
                    self->ai_.outSlotView(r.shmSlot));
                if (v) {
                    self->ai_.markConsumed(r.curGen);
                    self->ai_.countAiTick();
                    return v;
                }
            }
        }
        return self->compose_.submitFrame(q.prevSlot, q.curSlot, q.flowIdx, q.phi,
                                          float(cfgNow->uiProtection));
    }

    static constexpr double kStampWaitUs = 1500.0; // 等光流印章的上限（微秒）

    // 采集线程：一次 NVOFA execute（prev→cur，双向流 + 双代价）。
    // 流对双缓冲：本拍写 pair^1，合成读 pair。
    // 完成边：execute → 判据 dispatch → signalAfterFlow（同上下文有序）→ 印章发布。
    void runNvofOnce()
    {
        ensureEnhancePipeline();
        if (!pipelineLive_.load(std::memory_order_acquire)) return;
        const SlotRing::Ticket cur = ring_.lastSubmittedTicket();
        if (cur.slot < 0 || !ring_.ring().ticketValid(cur)) return;
        // 旧代际的 prev（尺寸重建后）：引用是真的，还掉
        if (nvPrev_.slot >= 0 && !ring_.ring().ticketValid(nvPrev_)) {
            ring_.ring().releaseRef(nvPrev_, 0);
            nvPrev_ = SlotRing::Ticket{};
        }
        if (nvPrev_.slot == cur.slot && nvPrev_.generation == cur.generation) return; // 同一帧
        // 光流消费自己的环引用（与呈现的信箱引用独立）
        if (!ring_.ring().addRef(cur)) return;
        const int64_t curQpc = ring_.lastSubmitQpc();
        if (nvPrev_.slot >= 0) {
            std::lock_guard<std::recursive_mutex> lock(ctxSeq_); // execute+判据+signal 序列原子
            const uint32_t pair = uint32_t(nvPairIdx_ ^ 1);
            xs::flow11::ExecuteInputParams in{};
            in.inputFrame = slotReg_[cur.slot];
            in.referenceFrame = slotReg_[nvPrev_.slot];
            in.disableTemporalHints = nvofTemporalHints() ? 0 : 1;
            in.numRois = 0;
            in.roiData = nullptr;
            xs::flow11::ExecuteOutputParams out{};
            out.outputBuffer = backReg_[pair];     // B→A 反向指（着色器 fB）
            out.outputCostBuffer = costFReg_[pair];
            out.bwdOutputBuffer = fwdReg_[pair];   // A→B 反向指（着色器 fF = 取负）
            out.bwdOutputCostBuffer = costBReg_[pair];
            out.globalFlowBuffer = nullptr;
            int32_t st = -1;
            std::string err;
            const int64_t execT0 = Qpc::now();
            if (!of11_.execute(&in, &out, &st, &err)) {
                static int64_t lastDiag = 0;
                const int64_t nowDiag = GetTickCount64();
                if (nowDiag - lastDiag > 2000) {
                    lastDiag = nowDiag;
                    logLine("enhance: nvof execute st=%d %s", st, err.c_str());
                }
                // 连续失败 ≥30 次（约 0.6s@48fps）= 光流丢失（驱动/会话挂）：
                // 发 nvofaLost 事件（契约 kEventNames；应用据此降级 UI），继续直通自愈
                if (++nvofFailStreak_ == 30) {
                    protocol::Output::emit(
                        protocol::eventMessage("nvofaLost", "execute failed x30: " + err));
                }
            } else {
                nvofFailStreak_ = 0;
                // 判据 dispatch（同锁同序列：读槽/流/cost，FIFO 保证数据就绪）；
                // 结果自带这一对的元数据（时间戳/槽位/代际）
                if (criteriaReady_.load(std::memory_order_relaxed)) {
                    criteriaGpu_.dispatchPair(nvPrev_.slot, cur.slot, int(pair), nvPrevQpc_,
                                              curQpc, nvPrev_.generation, cur.generation);
                }
                const uint64_t v = ring_.signalAfterFlow();
                nvPairIdx_ = int(pair);
                lastExecWallUs_ = int64_t(Qpc::deltaMs(execT0, Qpc::now()) * 1000.0);
                // 时间轴输入 = 两帧各自的采集接收时刻（QPC ms）
                const double tAms = Qpc::deltaMs(0, nvPrevQpc_);
                const double tBms = Qpc::deltaMs(0, curQpc);
                const uint32_t fl = provisionalFlags(tBms - tAms);
                fstamp_.publish(v, nvPrev_.generation, cur.generation, uint32_t(nvPrev_.slot),
                                uint32_t(cur.slot), int(pair * 2), fl,
                                int64_t(tAms * 1000.0), int64_t(tBms * 1000.0));
                // AI 拍（R2）：印章已发布，帧对可用 → 同锁内排队降采样+推理。
                // worker 没跟上（staging 满/未就绪）就跳过——这对的 AI 拍退化为着色器拍。
                {
                    const auto cfgNow = config_.load();
                    if (cfgNow->aiInterp && cfgNow->interp && ai_.captureReady()) {
                        ID3D11DeviceContext* ctxAi = nullptr;
                        device11_->GetImmediateContext(&ctxAi);
                        ai_.captureEnqueue(ctxAi, nvPrev_.slot, cur.slot, cur.generation,
                                           aiDesignatedPhi_(tAms, tBms));
                        ctxAi->Release();
                    }
                }
            }
        }
        if (nvPrev_.slot >= 0) ring_.ring().releaseRef(nvPrev_, 0);
        nvPrev_ = cur;
        nvPrevQpc_ = curQpc;
    }

    // AI 拍设计点 φ*（采集线程；本对推理结果预计落进显示时间轴的位置）。
    // 推导：结果就绪的墙钟 = tB + flow + rt；显示滞后 L（玻璃口径）→ 就绪时刻的 φ =
    // 1 + (flow + rt − L)/span；再加半个刷新周期（结果到达后的下一拍）。未知量用
    // 保守初值（rt 未测得 14ms、L 未测得 25ms），实测值随遥测滚动更新。
    float aiDesignatedPhi_(double tAms, double tBms) const
    {
        const double span = tBms - tAms > 1.0 ? tBms - tAms : 1.0;
        const double flowMs = double(lastExecWallUs_) / 1000.0;
        const double rt = ai_.rtMs() > 1.0 ? ai_.rtMs() : 14.0;
        const timeline::LController::Stats st =
            tl_ ? tl_->stats() : timeline::LController::Stats{};
        const double L = st.L > 1.0 ? st.L : 25.0;
        const double refresh = tl_ ? tl_->refreshPeriodMs() : 6.94;
        const double phi = 1.0 + (flowMs + rt - L) / span + 0.5 * refresh / span;
        return float(std::min(0.88, std::max(0.35, phi)));
    }

    // 发布时的预置判定位（判据包还没回来）：只放零滞后可得的结论。
    //   坑：间隔 > max(2.5×T_median, 35ms)——时间戳即时可得
    //   重复/黑场：沿用上一对的判定（静止通常持续静止；判据包到达后按帧对纠正）
    //   切镜/低置信不预置——宁可在切镜后一拍内被纠正，也不把上一对的 cut 贴到新对上
    uint32_t provisionalFlags(double gapMs) const
    {
        uint32_t fl = 0;
        if (gapMs > std::max<double>(35.0, 2.5 * criteriaState_.tMedian()))
            fl |= xs::route::kFlagStall;
        if (lastVerdict_.dup) fl |= xs::route::kFlagDup;
        if (lastVerdict_.black) fl |= xs::route::kFlagBlack;
        return fl;
    }

    static uint32_t verdictFlags(const criteria::Verdict& v)
    {
        uint32_t fl = 0;
        if (v.cut) fl |= xs::route::kFlagCut;
        if (v.lowConf) fl |= xs::route::kFlagLowConf;
        if (v.black) fl |= xs::route::kFlagBlack;
        if (v.stall) fl |= xs::route::kFlagStall;
        if (v.dup) fl |= xs::route::kFlagDup;
        return fl;
    }

    // 采集线程每轮：非阻塞收判据结果 → 状态机 → 记账 → 回写它所属的那一对。
    // 回写被拒（帧对已被顶替）只计数，不外推。
    void pollCriteria()
    {
        if (!criteriaReady_.load(std::memory_order_acquire)) return;
        criteria::FrameStats fs;
        criteria::CriteriaEngine::SlotMeta meta;
        if (!criteriaGpu_.pollStats(fs, &meta)) return;
        const double tA = Qpc::deltaMs(0, meta.tA);
        const double tB = Qpc::deltaMs(0, meta.tB);
        const criteria::Verdict verdict =
            criteriaState_.onPair(tA, tB, criteriaState_.tMedian(), fs);
        lastVerdict_ = verdict;
        {
            // 判据实测分布（2s 节流）：真实内容上 θ_coh/切镜阈值的校准数据源
            static int64_t lastStat = 0;
            const int64_t nowMs = GetTickCount64();
            if (nowMs - lastStat > 2000) {
                lastStat = nowMs;
                if (!usingDda_) {
                    const auto td = wgc_.tsDiag();
                    logLine("wgc ts: calls=%llu ok=%llu nonpos=%llu fail=%llu",
                            (unsigned long long)td.calls, (unsigned long long)td.ok,
                            (unsigned long long)td.nonPositive, (unsigned long long)td.failed);
                }
                logLine("criteria stats: md=%.4f strong=%.3f coh=%.3f cost=%.3f occ=%.3f "
                        "maxFlow=%.1f zero=%.2f luma=%.3f -> dup=%d cut=%d stall=%d low=%d",
                        fs.meanDiff, fs.strongTileRatio, fs.coherence, fs.costHighRatio,
                        fs.occlusionRatio, fs.maxAbsFlowPx, fs.zeroRatio, fs.maxLuma,
                        int(verdict.dup), int(verdict.cut), int(verdict.stall),
                        int(verdict.lowConf));
            }
        }
        if (verdict.dup) counters_.dupCount.fetch_add(1, std::memory_order_relaxed);
        if (verdict.stall) counters_.stallCount.fetch_add(1, std::memory_order_relaxed);
        if (verdict.cut) counters_.cutCount.fetch_add(1, std::memory_order_relaxed);
        if (verdict.lowConf)
            counters_.lowConfCount.fetch_add(1, std::memory_order_relaxed);
        // 时间轴统计回填（valid = 非坑非切镜非重复）
        if (tl_) {
            timeline::PairArrival pa;
            pa.tA = tA;
            pa.tB = tB;
            pa.flowMs = double(lastExecWallUs_) / 1000.0;
            pa.capMs = double(ring_.captureLatencyP95Us()) / 1000.0; // c = capture latency // 采集延迟未实测
            pa.valid = !verdict.stall && !verdict.cut && !verdict.dup;
            tl_->onPair(pa);
        }
        if (!fstamp_.updateFlags(meta.prevSlot, meta.curSlot, meta.prevGen, meta.curGen,
                                 verdictFlags(verdict))) {
            counters_.lateFlagUpdates.fetch_add(1, std::memory_order_relaxed);
        }
        const uint64_t overwritten = criteriaGpu_.overwritten();
        counters_.verdictStale.fetch_add(overwritten - critOverwrittenSeen_,
                                         std::memory_order_relaxed);
        critOverwrittenSeen_ = overwritten;
    }

    // 采集线程（光流/合成上下文的归属线程）：读上一批合成 dispatch 的 GPU 耗时。
    // 以前是遥测线程拿着 ctxSeq_ 去 GetData——和本线程信箱投递里的 CopyResource（不持 ctxSeq_）撞同一个
    // immediate context（D3D11 的 immediate context 不是线程安全的）。遥测只读原子量。
    void pollSynthGpu()
    {
        if (!pipelineLive_.load(std::memory_order_relaxed)) return;
        std::lock_guard<std::recursive_mutex> lock(ctxSeq_);
        synthGpuUs_.store(int64_t(compose_.pollSynthGpuMs() * 1000.0));
    }

    // AI worker 启动退避：失败后 2s 内不再试；连败 5 次 = 环境缺失，不再自动重试
    //（开关重开才会再试；界面与遥测如实显示不可用）。
    bool aiStartable_(uint32_t st)
    {
        if (aiStartFails_ >= 5) return false;
        if (st != ai::AiWorker::kOff) return false; // 启动中/就绪/失败都由 AI 侧负责
        return aiLastStartTick_ == 0 || GetTickCount64() - aiLastStartTick_ > 2000;
    }

    void telemetryLoop()
    {
        while (WaitForSingleObject(stopEvent_, 250) != WAIT_OBJECT_0) {
            if (!heartbeatAlive_) break; // 让路性死亡：停心跳 → 应用监督接管
            const auto cfg = config_.load();
            // AI worker 生命周期（R2）：随 aiInterp 开关启停；进程/依赖失败=状态 Failed，
            // 界面如实显示，管线自动走现有着色器（不打扰用户）。
            {
                const uint32_t st = ai_.state();
                if (cfg->aiInterp && aiStartable_(st)) {
                    std::string r;
                    resolveAiPaths_();
                    if (ai_.start(device11_, aiScriptPath_.c_str(), aiPlanPath_.c_str(),
                                  960, 512, stopEvent_, r)) {
                        logLine("ai: worker 启动中（python + TensorRT）");
                    } else {
                        ++aiStartFails_;
                        aiLastStartTick_ = GetTickCount64();
                        logLine("ai: worker 启动失败（%s）%s", r.c_str(),
                                aiStartFails_ >= 5 ? "——放弃本轮（重开开关再试）" : "，2s 后重试");
                    }
                } else if (!cfg->aiInterp && st != ai::AiWorker::kOff) {
                    logLine("ai: 开关关闭，worker 停止");
                    ai_.stop();
                    aiStartFails_ = 0;
                    aiLastStartTick_ = 0;
                }
            }
            std::shared_ptr<const capture::RingSpec> spec = ring_.specSnapshot();
            const double hz = present_.refreshHz();
            counters_.refreshHz.store(hz);
            counters_.workW.store(int64_t(spec->width));
            counters_.workH.store(int64_t(spec->height));
            counters_.flowW.store(int64_t(spec->width));
            counters_.flowH.store(int64_t(spec->height));
            // 合成 GPU 耗时：采集线程（上下文归属线程）读好放在原子量里，这里只读
            counters_.synthGpuUs.store(synthGpuUs_.load(std::memory_order_relaxed));
            counters_.flowGpuUs.store(lastExecWallUs_, std::memory_order_relaxed);
            counters_.rcasGpuUs.store(int64_t(present_.rcasGpuMs() * 1000.0),
                                      std::memory_order_relaxed);
            present_.setRcasTiming(cfg->gpuTiming);
            compose_.setTiming(cfg->gpuTiming);
            // 延迟账：插帧时 = 显示滞后 L + 呈现延迟 Δ；直通 = 覆盖层不额外压帧
            const bool interpOn = cfg->interp && cfg->enabled && !cfg->paused
                               && pipelineLive_.load(std::memory_order_acquire)
                               && pipelineEpoch_.load(std::memory_order_acquire) == spec->epoch;
            const timeline::LController::Stats st =
                tl_ ? tl_->stats() : timeline::LController::Stats{};
            counters_.L_us.store(int64_t((interpOn ? st.L : 0.0) * 1000.0));
            counters_.clampHits.store(st.clampHits);
            // Δ = 呈现→上屏，GetFrameStatistics 实测 p50（E1 双路交叉验证过；
            // 0 = 尚无样本，addedLatencyMs 里不计——不造数）
            const double deltaMeasured = present_.displayLatencyP50Ms();
            counters_.delta_us.store(int64_t(deltaMeasured * 1000.0), std::memory_order_relaxed);
            if (tl_) {
                tl_->setDeltaMs(deltaMeasured);

            }
            // 判定灵敏度接线（此前是摆设；Criteria 内部原子量，跨线程安全）
            criteriaState_.setSensitivity(cfg->dedupSensitivity);
            counters_.captureMsX100.store(ring_.captureLatencyP95Us() / 10); // ms x100
            // 呈现提交耗时（窗口平均）+ 节拍抖动
            uint64_t renderUs = 0, tokens = 0;
            present_.takeDiag(renderUs, tokens);
            counters_.presentCpuUs.store(tokens ? int64_t(renderUs / tokens) : 0);
            double jitterMs = 0.0;
            counters_.outRate.snapshotJitter(hz > 1.0 ? 1000.0 / hz : 16.0, jitterMs);
            counters_.wakeJitterUs.store(int64_t(jitterMs * 1000.0));
            counters_.mode.store(uint64_t(interpOn ? 1
                                                    : (cfg->enabled && !cfg->paused ? 0 : 3)));
            counters_.degradeStage.store(0);
            // AI 拍遥测（诚实口径）：worker 状态、替换拍数、丢结果/饱和/超时/重启、
            // 端到端与推理毫秒（worker 回写）
            counters_.aiState.store(ai_.state());
            counters_.aiTicks.store(ai_.aiTicks());
            counters_.aiLost.store(ai_.aiLost());
            counters_.aiSaturated.store(ai_.saturated());
            counters_.aiTimeouts.store(ai_.timeouts());
            counters_.aiRestarts.store(ai_.restarts());
            counters_.aiRtMsX10.store(ai_.rtMs() > 0 ? uint64_t(ai_.rtMs() * 10 + 0.5) : 0);
            counters_.aiInferMsX10.store(ai_.inferMs() > 0
                                             ? uint64_t(ai_.inferMs() * 10 + 0.5)
                                             : 0);
            counters_.hdrState.store(uint64_t(present_.hdrState()));
            protocol::Output::emit(telemetry::buildMessage(counters_));
        }
    }

    // AI worker 的脚本与 plan 路径（引擎 exe 同级 ai/ 布局；全部不入库，构建期落位）
    void resolveAiPaths_()
    {
        if (!aiScriptPath_.empty()) return; // 只解析一次
        wchar_t exe[MAX_PATH] = {};
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring dir(exe);
        const size_t slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) dir.resize(slash);
        aiScriptPath_ = dir + L"\\ai\\worker\\trt_worker.py";
        aiPlanPath_ = dir + L"\\ai\\model\\rife_v425lite_fp16_ai.plan";
        if (GetFileAttributesW(aiScriptPath_.c_str()) == INVALID_FILE_ATTRIBUTES)
            logLine("ai: worker 脚本缺失 %ls（构建链未拷贝？）", aiScriptPath_.c_str());
        else if (GetFileAttributesW(aiPlanPath_.c_str()) == INVALID_FILE_ATTRIBUTES)
            logLine("ai: plan 缺失 %ls（tools/fetch_ai_runtime.py 生成）", aiPlanPath_.c_str());
    }
    std::wstring aiScriptPath_, aiPlanPath_;
    ULONGLONG aiLastStartTick_ = 0;
    int aiStartFails_ = 0;

    void shutdown()
    {
        SetEvent(stopEvent_);
        if (captureThread_) {
            WaitForSingleObject(captureThread_, 3000);
            CloseHandle(captureThread_);
            captureThread_ = nullptr;
        }
        if (presentThread_) {
            WaitForSingleObject(presentThread_, 3000);
            CloseHandle(presentThread_);
            presentThread_ = nullptr;
        }
        if (telemetryThread_) {
            WaitForSingleObject(telemetryThread_, 3000);
            CloseHandle(telemetryThread_);
            telemetryThread_ = nullptr;
        }
        watchdog_.stop();
        replayStop_.store(true, std::memory_order_relaxed);
        replay_.stop(); // 回放线程收尾（先于槽纹理销毁）
        if (recorder_) {
            ring_.setRecorder(nullptr);
            recorder_->stop();
            recorder_.reset();
        }
        ai_.stop(); // worker 进程先于设备销毁（它的 fence 已由 AI 线程收尾）
        teardownEnhance(); // NVOFA 会话先于槽纹理销毁
        present_.destroy();
        overlay_.stop();
        wgc_.stop();
        dda_.stop();
        ring_.destroy();
        safeRelease(device11_);
        if (adapter_) {
            adapter_->Release();
            adapter_ = nullptr;
        }
        if (controlEvent_) CloseHandle(controlEvent_);
        controlEvent_ = nullptr;
        if (captureCtl_) CloseHandle(captureCtl_);
        captureCtl_ = nullptr;
        if (presentCtl_) CloseHandle(presentCtl_);
        presentCtl_ = nullptr;
        timeEndPeriod(1);
        logLine("shutdown: 干净退出（badLines=%llu）", (unsigned long long)badLines_);
    }

    void emitError(const std::string& msg, bool fatal)
    {
        protocol::Output::emit(protocol::errorMessage(msg, fatal));
    }

    static std::string WideToUtf8(const wchar_t* w)
    {
        if (!w || !w[0]) return "";
        const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
        std::string s(size_t(n > 0 ? n - 1 : 0), '\0');
        if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
        return s;
    }

    // NVOFA 时域提示（上一对的光流当本对初值）：默认关。开着时重建会话后的第一对
    // 若是垃圾（半绘制帧/跳变），无特征区域的提示矢量没有图像证据可纠正 → 一直粘住，
    // 整屏被判成切镜/遮挡 → 永久直通（复现台 resize 后 coh 0.43 / 遮挡 88% 实测）。
    // 调试：环境变量 XS_NVOF_HINTS=1 打开做 A/B。
    static bool nvofTemporalHints()
    {
        static const bool on = [] {
            wchar_t v[8] = {};
            return GetEnvironmentVariableW(L"XS_NVOF_HINTS", v, 8) == 1 && v[0] == L'1';
        }();
        return on;
    }

    // 采集停摆自愈（见采集循环）：轻推/重建的节流时刻 + 目标窗口移动跟踪
    ULONGLONG lastStallNudgeMs_ = 0;
    ULONGLONG lastRecreateMs_ = 0;
    ULONGLONG lastTargetMoveMs_ = 0;
    RECT lastTargetRect_{};
    // 尺寸稳定判定：距最近一次重建不足这个时间不重装（拖拽中每步都变尺寸）
    static constexpr ULONGLONG kResizeSettleMs = 150;
    static constexpr ULONGLONG kStartRetryMs = 400;
    // 呈现延迟 Δ 不再用估计值：GetFrameStatistics 实测 p50（E1，遥测循环回填）

    HWND target_ = nullptr;
    IDXGIAdapter1* adapter_ = nullptr;
    ID3D11Device* device11_ = nullptr;
    capture::SharedRing ring_;
    std::string recordLimitPath_; // 录满自动停的路径（同路径不自动重启，E5）
    capture::WgcSource wgc_;
    capture::DdaSource dda_;
    bool usingDda_ = false;
    bool probeLatency_ = false; // --hw-latency：条码 + 采集时间戳探针
    std::atomic<HWND> overlayHwnd_{nullptr};
    present::OverlayWindow overlay_;
    present::PresentEngineD3D11 present_;
    compose::ComposeEngineD3D11 compose_;
    ai::AiWorker ai_; // AI 插帧（R2）：worker 进程 + staging + 握手（见 ai/ai_worker.h）
    std::atomic<int64_t> synthGpuUs_{0}; // 合成 GPU 耗时（微秒定点；采集线程写、遥测读）
    flow11::OpticalFlowSessionD3D11 of11_;
    // ---- 增强管线状态（采集线程写；原子量供呈现/遥测只读）----
    std::recursive_mutex ctxSeq_; // 采集设备 immediate context 上的全部使用互斥（采集线程投递/光流/合成提交、呈现线程合成提交）；递归 = 投递里的重建→拆装重入
    mutable std::mutex linkMutex_;
    std::shared_ptr<const present::ComposeLink> link_; // 已发布链路（null = 无插帧）
    uint64_t composeGen_ = 0;     // 链路实例号（每次装配/拆解 +1）
    std::atomic<bool> pipelineLive_{false};
    std::atomic<uint64_t> pipelineEpoch_{0};
    std::string lastStartReason_;
    ULONGLONG lastStartTick_ = 0;
    bool startSuspendedSmall_ = false; // 采集尺寸是最小化图标尺寸：装配暂停（已记过一次日志）
    flow::FlowStamp fstamp_;
    criteria::CriteriaEngine criteriaGpu_;
    criteria::Criteria criteriaState_;
    std::unique_ptr<timeline::LController> tl_; // 呈现线程 step / 采集线程 onPair
    int64_t nvPrevQpc_ = 0;       // 上一帧对 tB（下一对 tA），QPC ticks
    int64_t lastExecWallUs_ = 0;  // execute 墙钟（p 的近似）
    int nvofFailStreak_ = 0;      // 连续 execute 失败计数（≥30 发 nvofaLost，E5）
    uint64_t critOverwrittenSeen_ = 0;
    std::atomic<bool> criteriaReady_{false};
    criteria::Verdict lastVerdict_{};
    int64_t blackSinceUs_ = 0;   // 黑场起始（µs；0=非黑）
    std::vector<protocol::Rect> lastExcludeRects_; // 镂空去重（M5）
    bool blackHidden_ = false;   // 黑场隐藏态（恢复时重显）
    bool replayMode_ = false;    // M3.5：回放源（录制文件替代采集）
    capture::ReplaySource replay_;
    std::atomic<bool> replayStop_{false};
    uint32_t replayW_ = 0, replayH_ = 0;
    uint64_t replayFrames_ = 0;
    std::unique_ptr<capture::Recorder> recorder_;
    present::Watchdog watchdog_;
    protocol::ConfigStore config_;
    std::atomic<int64_t> lastPresentQpc_{0};
    std::atomic<bool> overlayVisible_{false};
    std::atomic<bool> cfgVisApplied_{true}; // 配置可见性去重（presentLoop 每拍比对）
    HANDLE controlEvent_ = nullptr;
    HANDLE captureCtl_ = nullptr;
    HANDLE presentCtl_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    std::atomic<bool> heartbeatAlive_{true};
    xs::flow11::NvOFGPUBufferHandle slotReg_[xs::SlotRing::kSlots] = {};
    xs::flow11::NvOFGPUBufferHandle backReg_[2] = {}; // B→A（outputBuffer）
    xs::flow11::NvOFGPUBufferHandle fwdReg_[2] = {};  // A→B（bwdOutputBuffer）
    xs::flow11::NvOFGPUBufferHandle costFReg_[2] = {};
    xs::flow11::NvOFGPUBufferHandle costBReg_[2] = {};
    ID3D11Texture2D* flowBack11_[2] = {}; // execute outputBuffer（B→A 反向指）
    ID3D11Texture2D* flowFwd11_[2] = {};  // bwdOutputBuffer（A→B 反向指）
    ID3D11Texture2D* flowCostF11_[2] = {};
    ID3D11Texture2D* flowCostB11_[2] = {};
    SlotRing::Ticket nvPrev_{};
    int nvPairIdx_ = 0;
    HANDLE captureThread_ = nullptr;
    HANDLE presentThread_ = nullptr;
    HANDLE telemetryThread_ = nullptr;
    uint64_t badLines_ = 0;
    std::string gpuName_;
    std::string driverVersion_ = "-";
    LUID adapterLuid_{};
};

} // namespace xs
