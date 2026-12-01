// AI 插帧 R2 桥（engine ↔ python worker）：进程管理 + 共享内存环形交接 + 采集侧降采样。
//
// 架构（2026-11-29 M2 定案）：
//   采集线程（ctxSeq_ 内）：slotA/B 槽纹理 --down.hlsl--> 960x512 BGRA8 tmp
//     --CopyResource--> staging（双缓冲，seq 奇偶） → Signal(fence) → 排队给 AI 线程
//   AI 线程：等 fence（CPU，不占 ctxSeq_）→ 锁 ctxSeq_ 映射 staging 拷入共享内存
//     → SetEvent(worker) → 等 worker 结果 → 发布 {curGen → 结果槽}
//   worker 进程（python，engine/ai_worker/trt_worker.py）：shm → CUDA → TRT → shm → SetEvent
//   呈现线程（composeSubmitFn，ctxSeq_ 内）：curGen 匹配 → UpdateSubresource(aiTex) →
//     easu 上采样 → outTex（合成拍的 AI 替换；不匹配/超时 → 现有着色器照常）
//
// 为什么进程外：pip wheel 的 nvinfer_11.dll 虚表与 OSS 头不一致（内部头不随 wheel 发布），
// C++ 进程内直推实测崩溃（trt_runtime_spike.cpp）；python wheel 自带匹配绑定，
// 同机同 plan 实测 9.85ms/帧。worker 崩溃/超时 → 自动重启 → 再失败回退着色器并如实计数。
//
// 线程协议（全部非阻塞交接）：
//   - 采集线程绝不等待（staging 满了就跳过这对，AI 拍退化为着色器拍——诚实计数）
//   - AI 线程唯一持 ctxSeq_ 的等待点是 Map staging（fence 先在 CPU 侧等到，Map 即返回）
//   - 呈现线程只读原子快照，不碰 AI 侧任何锁
#pragma once

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>

#include "../common/com.h"
#include "../common/crash_dump.h"
#include "../common/log.h"
#include "../common/qpc.h"

// down 字节码由构建链生成（fxc cs_5_0 DXBC；down.hlsl 双线性降采样）。
// easu 由合成器用（submitAiFrame 的上采样在 outTex 上，见 compose_d3d11.h）。
#include <shaders/down.h>

#ifndef CTL_FMT_SIZE
#define CTL_FMT_SIZE 4096
#endif

namespace xs::ai {

// 控制块布局（与 trt_worker.py 的 CTL_FMT 逐字对齐；packed 无内边距）
//   0:u32 magic "AI11"  4:u32 shutdown  8:u32 aiH  12:u32 aiW
//   16:f32 t[0]  20:f32 t[1]  24:u64 seq[0]  32:u64 seq[1]
//   40:f32 inferMs[0]  44:f32 inferMs[1]
static constexpr uint32_t kCtlMagic = 0x41493131u;
static constexpr uint32_t kCtlOffShutdown = 4;
static constexpr uint32_t kCtlOffT = 16;
static constexpr uint32_t kCtlOffSeq = 24;
static constexpr uint32_t kCtlOffInferMs = 40;
static constexpr uint64_t kSeqShutdownMark = ~0ull;

class AiWorker {
public:
    AiWorker() = default;
    ~AiWorker() { stop(); }
    AiWorker(const AiWorker&) = delete;
    AiWorker& operator=(const AiWorker&) = delete;

    // ---- 生命周期（遥测线程调用；不碰 D3D11 上下文，纹理创建走设备级 API）----
    // scriptPath/planPath 为绝对路径。engineStop = 引擎总停事件（AI 线程随之退出）。
    bool start(ID3D11Device* device, const wchar_t* scriptPath, const wchar_t* planPath,
               UINT aiW, UINT aiH, HANDLE engineStop, std::string& reason)
    {
        if (state_.load(std::memory_order_acquire) != kOff) return true; // 已在跑
        device_ = device;
        aiW_ = aiW;
        aiH_ = aiH;
        scriptPath_ = scriptPath;
        planPath_ = planPath;
        engineStop_ = engineStop;
        if (!createGpuObjects(reason)) return false;
        if (!createIpc(reason)) return false;
        state_.store(kStarting, std::memory_order_release);
        aiThread_ = CreateThread(nullptr, 0, &AiWorker::aiProc, this, 0, nullptr);
        if (!aiThread_) {
            reason = "CreateThread(ai) failed";
            return false;
        }
        return true;
    }

    // 幂等停机（配置关/引擎退出/重启失败）。
    void stop()
    {
        if (aiThread_) {
            stopAi_.store(true, std::memory_order_release);
            if (jobEvent_) SetEvent(jobEvent_);
            if (aiThread_) {
                WaitForSingleObject(aiThread_, 3000);
                CloseHandle(aiThread_);
                aiThread_ = nullptr;
            }
        }
        killWorker();
        destroyIpc();
        destroyGpuObjects();
        state_.store(kOff, std::memory_order_release);
        stopAi_.store(false, std::memory_order_release);
    }

    // ---- 采集侧（tryStartEnhancePipeline 装配时；start() 之前就会调到——设备在此注入）----
    bool bindSlots(ID3D11Device* device, ID3D11Texture2D* const* slots, int count,
                   UINT srcW, UINT srcH)
    {
        if (!device_) device_ = device;
        srcW_ = srcW;
        srcH_ = srcH;
        for (int i = 0; i < count && i < SlotRingMax; ++i) {
            safeRelease(slotSrv_[i]);
            if (!makeSrv(slots[i], &slotSrv_[i])) return false;
        }
        slotsBound_ = true;
        return true;
    }

    void unbindSlots()
    {
        for (int i = 0; i < SlotRingMax; ++i) safeRelease(slotSrv_[i]);
        slotsBound_ = false;
    }

    // ---- 采集线程（ctxSeq_ 持有中）：帧对 → 降采样 staging → 排队。绝不阻塞。----
    // curGen = 帧对 B 侧代际（呈现线程按它匹配 AI 结果；64 位全库唯一）。
    bool captureEnqueue(ID3D11DeviceContext* ctx, int slotA, int slotB, uint64_t curGen,
                        float t)
    {
        if (state_.load(std::memory_order_acquire) != kReady || !slotsBound_) return false;
        if (slotA < 0 || slotA >= SlotRingMax || slotB < 0 || slotB >= SlotRingMax) return false;
        if (slotSrv_[slotA] == nullptr || slotSrv_[slotB] == nullptr) return false;
        {
            std::lock_guard<std::mutex> lock(jobMtx_);
            if (jobs_.size() >= 2) { // AI/worker 管线饱和：本对放弃（回退着色器拍）
                saturated_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }
        const uint64_t seq = ++nextSeq_;
        const UINT parity = UINT(seq & 1);
        // down 常量 = {outW, outH, srcW, srcH}（down.hlsl gC）
        {
            const float consts[4] = {float(aiW_), float(aiH_), float(srcW_), float(srcH_)};
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(aiCbuf_, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                std::memcpy(m.pData, consts, sizeof(consts));
                ctx->Unmap(aiCbuf_, 0);
            }
        }
        ID3D11Buffer* cb = aiCbuf_;
        ID3D11SamplerState* samp = sampler_;
        ctx->CSSetShader(csDown_, nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, &cb);
        ctx->CSSetSamplers(0, 1, &samp);
        const UINT gw = UINT((aiW_ + 7) / 8), gh = UINT((aiH_ + 7) / 8);
        ID3D11ShaderResourceView* oneSrv[1];
        ID3D11UnorderedAccessView* oneUav[1];
        for (int f = 0; f < 2; ++f) { // A、B 各一次 dispatch（down.hlsl：t0 → u0）
            oneSrv[0] = slotSrv_[f == 0 ? slotA : slotB];
            oneUav[0] = tmpUav_[parity * 2 + f];
            ctx->CSSetShaderResources(0, 1, oneSrv);
            ctx->CSSetUnorderedAccessViews(0, 1, oneUav, nullptr);
            ctx->Dispatch(gw, gh, 1);
        }
        ID3D11ShaderResourceView* nullSrvs[1] = {nullptr};
        ID3D11UnorderedAccessView* nullUavs[1] = {nullptr};
        ctx->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
        ctx->CSSetShaderResources(0, 1, nullSrvs);
        ctx->CSSetShader(nullptr, nullptr, 0);
        // tmp → staging（AI 线程 Map 用）
        ctx->CopyResource(stag_[parity * 2 + 0], tmp_[parity * 2 + 0]);
        ctx->CopyResource(stag_[parity * 2 + 1], tmp_[parity * 2 + 1]);
        const uint64_t fenceV = ++fenceVal_;
        if (ctx4_) ctx4_->Signal(fence_, fenceV);
        {
            Job j{};
            j.seq = seq;
            j.parity = parity;
            j.fenceV = fenceV;
            j.t = t;
            j.curGen = curGen;
            j.qpc = Qpc::now();
            std::lock_guard<std::mutex> lock(jobMtx_);
            jobs_.push_back(j);
        }
        if (jobEvent_) SetEvent(jobEvent_);
        return true;
    }

    // ---- 呈现线程（composeSubmitFn，ctxSeq_ 持有中）----
    // curGen 与已发布结果完全一致才有效（64 位代际全库唯一）。
    struct Result {
        uint64_t curGen = 0;
        uint32_t shmSlot = 0; // 结果所在的共享内存输出槽（BGRA8 aiW×aiH）
        float t = 0.5f;       // 本结果的推理时间轴参数（替换门 |φ−t| 用）
    };
    Result publishedResult() const
    {
        Result r{};
        r.curGen = pubGen_.load(std::memory_order_acquire);
        r.shmSlot = pubSlot_.load(std::memory_order_acquire);
        r.t = pubT_.load(std::memory_order_relaxed);
        return r;
    }
    void markConsumed(uint64_t curGen)
    {
        consumedGen_.store(curGen, std::memory_order_release);
    }

    // ---- 状态与遥测（原子，任意线程）----
    static constexpr uint32_t kOff = 0, kStarting = 1, kReady = 2, kFailed = 3;
    uint32_t state() const { return state_.load(std::memory_order_acquire); }
    bool captureReady() const { return state_.load(std::memory_order_acquire) == kReady; }
    uint64_t aiSeqs() const { return aiSeqs_.load(std::memory_order_relaxed); }
    uint64_t saturated() const { return saturated_.load(std::memory_order_relaxed); }
    uint64_t timeouts() const { return timeouts_.load(std::memory_order_relaxed); }
    uint64_t restarts() const { return restarts_.load(std::memory_order_relaxed); }
    uint64_t aiTicks() const { return aiTicks_.load(std::memory_order_relaxed); }
    void countAiTick() { aiTicks_.fetch_add(1, std::memory_order_relaxed); }
    uint64_t aiLost() const { return aiLost_.load(std::memory_order_relaxed); }
    double rtMs() const { return double(rtMsX10_.load(std::memory_order_relaxed)) / 10.0; }
    double inferMs() const
    {
        return double(inferMsX10_.load(std::memory_order_relaxed)) / 10.0;
    }
    // 呈现线程（composeSubmitFn）：worker 结果槽的 CPU 视图 + 工作尺寸（UpdateSubresource 用）
    const void* outSlotView(uint32_t slot) const
    {
        return static_cast<const uint8_t*>(outView_) + size_t(slot) * aiW_ * aiH_ * 4;
    }
    UINT aiWidth() const { return aiW_; }
    UINT aiHeight() const { return aiH_; }

private:
    static constexpr int SlotRingMax = 8;

    struct Job {
        uint64_t seq = 0;
        uint64_t fenceV = 0;
        uint64_t curGen = 0; // 帧对 B 侧代际（呈现匹配键）
        uint32_t parity = 0;
        float t = 0.5f;
        int64_t qpc = 0;
    };

    static DWORD WINAPI aiProc(void* p)
    {
        crash::nameThread(L"xs-ai");
        static_cast<AiWorker*>(p)->aiLoop();
        return 0;
    }

    // ---- GPU 侧对象（设备级创建；dispatch 由采集/呈现线程在 ctxSeq_ 内做）----
    bool createGpuObjects(std::string& reason)
    {
        {
            const HRESULT hr = device_->CreateComputeShader(xs::shaders::down,
                                                            xs::shaders::down_len, nullptr,
                                                            &csDown_);
            if (FAILED(hr)) {
                reason = "ai: down CS create failed";
                return false;
            }
        }
        {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = 80; // down 4 floats / easu 20 floats（共用，Map DISCARD）
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device_->CreateBuffer(&bd, nullptr, &aiCbuf_))) {
                reason = "ai: cbuf create failed";
                return false;
            }
        }
        {
            D3D11_SAMPLER_DESC sd{};
            sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
            sd.MaxLOD = 0.0f;
            if (FAILED(device_->CreateSamplerState(&sd, &sampler_))) {
                reason = "ai: sampler create failed";
                return false;
            }
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = aiW_;
        td.Height = aiH_;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        for (int i = 0; i < 4; ++i) { // tmp[parity][A/B]
            if (FAILED(device_->CreateTexture2D(&td, nullptr, &tmp_[i]))) {
                reason = "ai: tmp create failed";
                return false;
            }
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = td.Format;
            ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            ud.Texture2D.MipSlice = 0;
            if (FAILED(device_->CreateUnorderedAccessView(tmp_[i], &ud, &tmpUav_[i]))) {
                reason = "ai: tmp uav create failed";
                return false;
            }
        }
        td.BindFlags = 0;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        td.MiscFlags = 0;
        for (int i = 0; i < 4; ++i) { // stag[parity][A/B]
            if (FAILED(device_->CreateTexture2D(&td, nullptr, &stag_[i]))) {
                reason = "ai: staging create failed";
                return false;
            }
        }
        // AI fence（引擎内部；AI 线程 SetEventOnCompletion 在 CPU 侧等）。
        // Context4 从 immediate context 上 QI（设备接口上查上下文接口必然失败）。
        {
            ID3D11Device5* d5 = nullptr;
            ID3D11DeviceContext* ctx0 = nullptr;
            if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&d5))) || !d5) {
                reason = "ai: QI(Device5) failed";
                return false;
            }
            const HRESULT hr = d5->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
            d5->Release();
            if (FAILED(hr)) {
                reason = "ai: fence create failed";
                return false;
            }
            device_->GetImmediateContext(&ctx0);
            if (!ctx0 || FAILED(ctx0->QueryInterface(IID_PPV_ARGS(&ctx4_)))) {
                if (ctx0) ctx0->Release();
                reason = "ai: QI(Context4) failed";
                return false;
            }
            ctx0->Release();
        }
        fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        jobEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fenceEvent_ || !jobEvent_) {
            reason = "ai: fence/job event create failed";
            return false;
        }
        return true;
    }

    void destroyGpuObjects()
    {
        unbindSlots();
        for (int i = 0; i < 4; ++i) {
            safeRelease(tmpUav_[i]);
            safeRelease(tmp_[i]);
            safeRelease(stag_[i]);
        }
        safeRelease(aiCbuf_);
        safeRelease(csDown_);
        safeRelease(sampler_);
        safeRelease(fence_);
        safeRelease(ctx4_);
        if (fenceEvent_) {
            CloseHandle(fenceEvent_);
            fenceEvent_ = nullptr;
        }
        if (jobEvent_) {
            CloseHandle(jobEvent_);
            jobEvent_ = nullptr;
        }
        safeRelease(device1_);
        safeRelease(ctxMap_);
        device_ = nullptr;
    }

    bool makeSrv(ID3D11Texture2D* tex, ID3D11ShaderResourceView** out)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipLevels = 1;
        return SUCCEEDED(device_->CreateShaderResourceView(tex, &d, out));
    }

    // ---- IPC：共享内存 + 事件 + worker 进程 ----
    bool createIpc(std::string& reason)
    {
        const DWORD pid = GetCurrentProcessId();
        wchar_t name[64] = {};
        const size_t frameBytes = size_t(aiW_) * aiH_ * 4;
        #define XS_AI_NAME(var, suffix)                                                            \
            do {                                                                                   \
                _snwprintf(name, 63, L"xs-ai-%lu-" suffix, (unsigned long)pid);                    \
                var = name;                                                                        \
            } while (0)
        XS_AI_NAME(ctlMapName_, L"ctl");
        XS_AI_NAME(inMapName_, L"in");
        XS_AI_NAME(outMapName_, L"out");
        XS_AI_NAME(evNames_[0], L"in0");
        XS_AI_NAME(evNames_[1], L"in1");
        XS_AI_NAME(evNames_[2], L"out0");
        XS_AI_NAME(evNames_[3], L"out1");
        XS_AI_NAME(evNames_[4], L"ready");
        #undef XS_AI_NAME
        auto makeMap = [&](const std::wstring& n, uint64_t bytes, HANDLE& h,
                           void*& view) -> bool {
            h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                   DWORD(bytes >> 32), DWORD(bytes & 0xFFFFFFFFu), n.c_str());
            if (!h) return false;
            view = MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, SIZE_T(bytes));
            return view != nullptr;
        };
        if (!makeMap(ctlMapName_, CTL_FMT_SIZE, hCtl_, ctlView_)
            || !makeMap(inMapName_, uint64_t(2) * 2 * frameBytes, hIn_, inView_)
            || !makeMap(outMapName_, uint64_t(2) * frameBytes, hOut_, outView_)) {
            reason = "ai: CreateFileMapping/MapView failed gle=" + std::to_string(GetLastError());
            return false;
        }
        for (int i = 0; i < 5; ++i) {
            evs_[i] = CreateEventW(nullptr, FALSE, FALSE, evNames_[i].c_str());
            if (!evs_[i]) {
                reason = "ai: event create failed gle=" + std::to_string(GetLastError());
                return false;
            }
        }
        // 控制块初始化
        uint8_t* c = static_cast<uint8_t*>(ctlView_);
        std::memcpy(c + 0, &kCtlMagic, 4);
        const uint32_t zero = 0;
        std::memcpy(c + kCtlOffShutdown, &zero, 4);
        std::memcpy(c + 8, &aiH_, 4);
        std::memcpy(c + 12, &aiW_, 4);
        std::memcpy(c + kCtlOffT, &zero, 8);
        std::memcpy(c + kCtlOffSeq, &zero, 16);
        std::memcpy(c + kCtlOffInferMs, &zero, 8);
        return true;
    }

    void destroyIpc()
    {
        killWorker();
        for (int i = 0; i < 5; ++i) {
            if (evs_[i]) {
                CloseHandle(evs_[i]);
                evs_[i] = nullptr;
            }
        }
        for (HANDLE* h : {&hCtl_, &hIn_, &hOut_}) {
            if (*h) {
                CloseHandle(*h);
                *h = nullptr;
            }
        }
        for (void** v : {&ctlView_, &inView_, &outView_}) {
            if (*v) {
                UnmapViewOfFile(*v);
                *v = nullptr;
            }
        }
    }

    // worker 进程：优雅（shm shutdown 标志）→ 超时 Terminate（自己的子进程，允许）。
    // shutdown 标志只在确有在跑的 worker 时才写：spawn 前的 killWorker 面对的是
    // 共享内存的"脏标志"（上次 killWorker 写的）——写进新映射 = 新 worker 一睁眼就退出。
    void killWorker()
    {
        if (hWorker_) {
            if (ctlView_) {
                const uint32_t one = 1;
                std::memcpy(static_cast<uint8_t*>(ctlView_) + kCtlOffShutdown, &one, 4);
            }
            if (WaitForSingleObject(hWorker_, 1500) != WAIT_OBJECT_0)
                TerminateProcess(hWorker_, 1);
            CloseHandle(hWorker_);
            hWorker_ = nullptr;
        }
    }

    bool spawnWorker(std::string& reason)
    {
        killWorker(); // 重启路径：旧进程先收尾
        wchar_t python[MAX_PATH] = {};
        wchar_t buf[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"XS_PYTHON", buf, MAX_PATH) == 1) {
            lstrcpynW(python, buf, MAX_PATH);
        } else if (!SearchPathW(nullptr, L"python.exe", nullptr, MAX_PATH, python, nullptr)) {
            lstrcpynW(python, L"python.exe", MAX_PATH);
        }
        wchar_t cmdline[1024] = {};
        _snwprintf(cmdline, 1023,
                   L"\"%s\" -u \"%s\" \"%s\" %u %u %s %s %s %s %s %s %s %s", python,
                   scriptPath_.c_str(), planPath_.c_str(), aiH_, aiW_, ctlMapName_.c_str(),
                   inMapName_.c_str(), outMapName_.c_str(), evNames_[0].c_str(),
                   evNames_[1].c_str(), evNames_[2].c_str(), evNames_[3].c_str(),
                   evNames_[4].c_str());
        STARTUPINFOW si{};
        si.cb = sizeof(si);
        // 子进程 stdout/stderr → 引擎 stderr（同一份日志；协议通道 stdout 属引擎自己）
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = GetStdHandle(STD_ERROR_HANDLE);
        si.hStdError = si.hStdOutput;
        si.hStdInput = nullptr;
        PROCESS_INFORMATION pi{};
        const BOOL ok = CreateProcessW(python, cmdline, nullptr, nullptr, TRUE, 0, nullptr,
                                       nullptr, &si, &pi);
        if (!ok) {
            reason = "ai: CreateProcess(python) failed gle=" + std::to_string(GetLastError());
            return false;
        }
        CloseHandle(pi.hThread);
        hWorker_ = pi.hProcess;
        // 清脏标志（killWorker 上次写的）：worker 启动即读它，必须归零后再让它跑
        if (ctlView_) {
            const uint32_t zero = 0;
            std::memcpy(static_cast<uint8_t*>(ctlView_) + kCtlOffShutdown, &zero, 4);
        }
        return true;
    }

    // AI 线程：spawn → 等就绪 → 消费队列（fence 等 → Map 拷 shm → 事件握手 → 发布）
    void aiLoop()
    {
        std::string reason;
        if (!spawnWorker(reason)) {
            logLine("ai: %s", reason.c_str());
            state_.store(kFailed, std::memory_order_release);
            return;
        }
        const DWORD w = WaitForSingleObject(evs_[4], 12000); // ready
        if (w != WAIT_OBJECT_0) {
            logLine("ai: worker 未在 12s 内就绪（python/依赖缺失？看引擎日志）");
            killWorker();
            state_.store(kFailed, std::memory_order_release);
            return;
        }
        state_.store(kReady, std::memory_order_release);
        logLine("ai: worker ready (%ux%u)", unsigned(aiW_), unsigned(aiH_));

        HANDLE waits[2] = {jobEvent_, engineStop_};
        for (;;) {
            if (stopAi_.load(std::memory_order_acquire)) break;
            const DWORD wr = WaitForMultipleObjects(2, waits, FALSE, 1000);
            if (wr == WAIT_OBJECT_0 + 1) break; // 引擎总停
            std::deque<Job> jobs;
            {
                std::lock_guard<std::mutex> lock(jobMtx_);
                jobs.swap(jobs_);
            }
            while (!jobs.empty() && !stopAi_.load(std::memory_order_acquire)) {
                const Job j = jobs.front();
                jobs.pop_front();
                processJob(j);
            }
        }
    }

    void processJob(const Job& j)
    {
        const int64_t phT0 = Qpc::now();
        // 1) GPU 完成（CPU 侧等；此时不持 ctxSeq_，呈现线程畅通）
        if (fence_->SetEventOnCompletion(j.fenceV, fenceEvent_) != S_OK) return;
        if (WaitForSingleObject(fenceEvent_, 500) != WAIT_OBJECT_0) {
            timeouts_.fetch_add(1, std::memory_order_relaxed);
            if (diagJobs_ < 5)
                logLine("ai: seq%llu fence 等待 500ms 超时", (unsigned long long)j.seq);
            return;
        }
        const int64_t phT1 = Qpc::now();
        // 2) staging → 共享内存（唯一持 ctxSeq_ 的点；Map 因 fence 已完成而立即返回）。
        //    管线还没装配（无锁可拿）= 本 Job 作废。
        if (!ctxSeq_) return;
        {
            std::lock_guard<std::recursive_mutex> lock(*ctxSeq_);
            const size_t rowBytes = size_t(aiW_) * 4;
            for (int f = 0; f < 2; ++f) {
                D3D11_MAPPED_SUBRESOURCE m{};
                if (FAILED(deviceCtx_Map(stag_[j.parity * 2 + f], &m))) return;
                uint8_t* dst = static_cast<uint8_t*>(inView_)
                               + (size_t(j.parity) * 2 + f) * aiH_ * rowBytes;
                const uint8_t* src = static_cast<const uint8_t*>(m.pData);
                for (UINT y = 0; y < aiH_; ++y)
                    std::memcpy(dst + size_t(y) * rowBytes, src + size_t(y) * m.RowPitch,
                                rowBytes);
                deviceCtx_Unmap(stag_[j.parity * 2 + f]);
            }
        }
        const int64_t phT2 = Qpc::now();
        if (diagJobs_ < 5)
            logLine("ai: seq%llu fence=%.1fms map+copy=%.1fms", (unsigned long long)j.seq,
                    Qpc::deltaMs(phT0, phT1), Qpc::deltaMs(phT1, phT2));
        // 3) 交接 worker：t/seq 写控制块（seq 后写 = 发布序；Interlocked64 保证
        //    worker 侧读到完整的值），事件唤起
        uint8_t* c = static_cast<uint8_t*>(ctlView_);
        std::memcpy(c + kCtlOffT + size_t(j.parity) * 4, &j.t, 4);
        InterlockedExchange64(reinterpret_cast<volatile LONG64*>(
                                  c + kCtlOffSeq + size_t(j.parity) * 8),
                              LONG64(j.seq));
        aiSeqs_.fetch_add(1, std::memory_order_relaxed);
        if (SetEvent(evs_[j.parity]) == 0) {
            static int64_t lastEvDiag = 0;
            const int64_t nowDiag = GetTickCount64();
            if (nowDiag - lastEvDiag > 2000) {
                lastEvDiag = nowDiag;
                logLine("ai: SetEvent(in%u) failed gle=%lu", unsigned(j.parity), GetLastError());
            }
        }
        // 4) 等结果（worker 串行：结果按序到达；超时计数，连续超时重启）。
        //    250ms：预热在 ready 前做完了，正常一对 ~12ms；GPU 被合成/采集挤占时留余量。
        const DWORD wr = WaitForSingleObject(evs_[2 + j.parity], 250);
        if (wr != WAIT_OBJECT_0) {
            if (diagJobs_ < 5)
                logLine("ai: seq%llu out 等待 250ms 超时（wr=%lu）", (unsigned long long)j.seq,
                        (unsigned long)wr);
            // 本任务放弃：worker 稍后仍会对同一槽 SetEvent——清掉遗留脉冲，
            // 否则同 parity 的下一个任务会立刻"假成功"读到脏槽位
            ResetEvent(evs_[2 + j.parity]);
            timeouts_.fetch_add(1, std::memory_order_relaxed);
            const uint32_t streak = ++timeoutStreak_;
            logLine("ai: worker 超时（连续 %u）", unsigned(streak));
            if (streak >= 5) {
                timeoutStreak_.store(0, std::memory_order_relaxed);
                restarts_.fetch_add(1, std::memory_order_relaxed);
                state_.store(kStarting, std::memory_order_release);
                logLine("ai: 重启 worker");
                std::string r2;
                if (spawnWorker(r2)
                    && WaitForSingleObject(evs_[4], 12000) == WAIT_OBJECT_0) {
                    state_.store(kReady, std::memory_order_release);
                    logLine("ai: worker 重启成功");
                } else {
                    logLine("ai: worker 重启失败（%s）——回退着色器", r2.c_str());
                    state_.store(kFailed, std::memory_order_release);
                }
            }
            return;
        }
        timeoutStreak_.store(0, std::memory_order_relaxed);
        ++diagJobs_;
        if (diagJobs_ <= 5)
            logLine("ai: seq%llu out 等=%.1fms 总=%.1fms", (unsigned long long)j.seq,
                    Qpc::deltaMs(phT2, Qpc::now()), Qpc::deltaMs(phT0, Qpc::now()));
        float inferMs = 0.f;
        std::memcpy(&inferMs, static_cast<const uint8_t*>(ctlView_) + kCtlOffInferMs
                                   + size_t(j.parity) * 4,
                    4);
        if (inferMs > 0.f && inferMs < 1000.f)
            inferMsX10_.store(uint64_t(inferMs * 10.0f + 0.5f), std::memory_order_relaxed);
        const double rt = Qpc::deltaMs(j.qpc, Qpc::now());
        rtMsX10_.store(uint64_t(rt * 10.0 + 0.5), std::memory_order_relaxed);
        if (aiSeqs_.load(std::memory_order_relaxed) <= 3)
            logLine("ai: job seq%llu 成功（rt=%.1fms）", (unsigned long long)j.seq, rt);
        // 5) 发布（呈现线程按 curGen 匹配）。槽位即将被 seq+2 复用：若上一结果
        //    没被呈现侧消费就丢弃它（诚实计数；正常时间轴下消费远早于复用）。
        const uint64_t prevGen = pubGen_.load(std::memory_order_acquire);
        if (prevGen != 0 && consumedGen_.load(std::memory_order_acquire) < prevGen)
            aiLost_.fetch_add(1, std::memory_order_relaxed);
        pubSlot_.store(j.parity, std::memory_order_relaxed);
        pubT_.store(j.t, std::memory_order_relaxed);
        pubGen_.store(j.curGen, std::memory_order_release);
    }

    int diagJobs_ = 0;
    // 简单封装：Map/Unmap 用成员的 immediate context（ctxSeq_ 已由调用方持有）
    HRESULT deviceCtx_Map(ID3D11Texture2D* tex, D3D11_MAPPED_SUBRESOURCE* m)
    {
        if (!ctxMap_) device_->GetImmediateContext(&ctxMap_);
        return ctxMap_->Map(tex, 0, D3D11_MAP_READ, 0, m);
    }
    void deviceCtx_Unmap(ID3D11Texture2D* tex)
    {
        if (ctxMap_) ctxMap_->Unmap(tex, 0);
    }

    ID3D11Device* device_ = nullptr;
    ID3D11Device1* device1_ = nullptr;
    ID3D11DeviceContext* ctxMap_ = nullptr; // 惰性取（Map/Unmap 专用）
    UINT aiW_ = 960, aiH_ = 512;
    UINT srcW_ = 0, srcH_ = 0;

    ID3D11ComputeShader* csDown_ = nullptr;
    ID3D11Buffer* aiCbuf_ = nullptr;
    ID3D11SamplerState* sampler_ = nullptr;
    ID3D11Texture2D* tmp_[4] = {}; // [parity][A/B]
    ID3D11UnorderedAccessView* tmpUav_[4] = {};
    ID3D11Texture2D* stag_[4] = {};
    ID3D11Fence* fence_ = nullptr;
    ID3D11DeviceContext4* ctx4_ = nullptr; // Signal(fence)（采集线程 ctxSeq_ 内）
    HANDLE fenceEvent_ = nullptr;
    HANDLE jobEvent_ = nullptr; // 采集线程 → AI 线程：有新任务
    uint64_t fenceVal_ = 0;
    ID3D11ShaderResourceView* slotSrv_[SlotRingMax] = {};
    bool slotsBound_ = false;

    HANDLE hCtl_ = nullptr, hIn_ = nullptr, hOut_ = nullptr;
    void* ctlView_ = nullptr;
    void* inView_ = nullptr;
    void* outView_ = nullptr;
    std::wstring ctlMapName_, inMapName_, outMapName_;
    std::wstring evNames_[5];
    HANDLE evs_[5] = {};
    HANDLE hWorker_ = nullptr;
    std::wstring scriptPath_, planPath_;
    HANDLE engineStop_ = nullptr;

    HANDLE aiThread_ = nullptr;
    std::atomic<bool> stopAi_{false};
    std::atomic<uint32_t> state_{kOff};
    std::atomic<uint32_t> timeoutStreak_{0};

    std::mutex jobMtx_;
    std::deque<Job> jobs_;
    uint64_t nextSeq_ = 0; // 仅采集线程写

    // 发布快照（AI 线程写，呈现线程读）
    std::atomic<uint64_t> pubGen_{0};
    std::atomic<uint32_t> pubSlot_{0};
    std::atomic<float> pubT_{0.5f};
    std::atomic<uint64_t> consumedGen_{0};

    // 遥测
    std::atomic<uint64_t> aiSeqs_{0}, saturated_{0}, timeouts_{0}, restarts_{0};
    std::atomic<uint64_t> aiTicks_{0}, aiLost_{0};
    std::atomic<uint64_t> rtMsX10_{0}, inferMsX10_{0};

public:
    // ctxSeq_ 由 EngineApp 注入（AI 线程 Map staging 与呈现提交互斥）
    std::recursive_mutex* ctxSeq_ = nullptr;
};

} // namespace xs::ai
