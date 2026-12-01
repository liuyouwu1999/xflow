# -*- coding: utf-8 -*-
# M2b 审阅门修复批次：P0-1 + P1-1..4 + P2-1/2/3/4/5/6/8/10/14/15 + hw 像素断言
import io

def patch(path, reps):
    s = io.open(path, encoding='utf-8').read()
    for tag, old, new in reps:
        assert s.count(old) == 1, f'{path} anchor: {tag}'
        s = s.replace(old, new)
    io.open(path, 'w', encoding='utf-8', newline='').write(s)
    print(path, 'patched', len(reps))

# ============ compose_d3d11.h ============
patch('engine/src/present/compose_d3d11.h', [
    # P0-1：合成输出 UAV 创建（缺失则 dispatch 写空 u0 = 插帧恒黑）
    ('P0-1 uav',
     '''            IDXGIResource1* r1 = nullptr;
            if (FAILED(outTex_->QueryInterface(IID_PPV_ARGS(&r1)))) return false;
            r1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, outTexNt);
            r1->Release();
            if (!*outTexNt) return false;
        }''',
     '''            IDXGIResource1* r1 = nullptr;
            if (FAILED(outTex_->QueryInterface(IID_PPV_ARGS(&r1)))) return false;
            r1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, outTexNt);
            r1->Release();
            if (!*outTexNt) return false;
            // 合成输出 UAV（审阅 P0-1：缺失则 dispatch 绑空 u0，gOut 写入全被丢弃
            // = 插帧输出恒黑；hw-test 数帧数不验像素所以此前逃逸）
            {
                D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
                ud.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
                ud.Texture2D.MipSlice = 0;
                const HRESULT uhr = device_->CreateUnorderedAccessView(outTex_, &ud,
                                                                        &outUav_);
                if (FAILED(uhr)) {
                    logLine("compose11: outUav create failed hr=0x%08lX",
                            (unsigned long)uhr);
                    return false;
                }
            }
        }'''),
    # P2-1：makeSrv 检查 HR，bind 失败不再静默 bound=true
    ('P2-1 makesrv',
     '''    void makeSrv(ID3D11Texture2D* tex, DXGI_FORMAT fmt, UINT slot)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipLevels = 1;
        safeRelease(slot < 8 ? slotSrv_[slot] : flowSrv_[slot - 8]);
        device_->CreateShaderResourceView(tex, &d, slot < 8 ? &slotSrv_[slot]
                                                            : &flowSrv_[slot - 8]);
    }''',
     '''    bool makeSrv(ID3D11Texture2D* tex, DXGI_FORMAT fmt, UINT slot)
    {
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipLevels = 1;
        ID3D11ShaderResourceView** slotAt = slot < 8 ? &slotSrv_[slot]
                                                     : &flowSrv_[slot - 8];
        safeRelease(*slotAt);
        // HR 必查：静默失败 = 合成读空 SRV 出黑帧（审阅 P2-1；resize 路径的
        // 旧纹理保活也靠它）
        return SUCCEEDED(device_->CreateShaderResourceView(tex, &d, slotAt));
    }'''),
    ('P2-1 bind slots',
     '''        for (int i = 0; i < count && i < 8; ++i) {
            if (!slots[i]) return false;
            makeSrv(slots[i], DXGI_FORMAT_B8G8R8A8_UNORM, UINT(i)); // t0..t7
        }
        slotBound_ = true;
        return true;
    }''',
     '''        for (int i = 0; i < count && i < 8; ++i) {
            if (!slots[i]) return false;
            if (!makeSrv(slots[i], DXGI_FORMAT_B8G8R8A8_UNORM, UINT(i))) return false; // t0..t7
        }
        slotBound_ = true;
        return true;
    }'''),
    ('P2-1 bind flow',
     '''        for (int i = 0; i < count && i < 4; ++i) {
            if (!flows[i]) return false;
            makeSrv(flows[i], DXGI_FORMAT_R16G16_SINT, UINT(8 + i)); // t8..t11
            flowBound_[i] = true;
        }
        return flowBound_[0] && flowBound_[1] && flowBound_[2] && flowBound_[3];
    }''',
     '''        for (int i = 0; i < count && i < 4; ++i) {
            if (!flows[i]) return false;
            if (!makeSrv(flows[i], DXGI_FORMAT_R16G16_SINT, UINT(8 + i))) return false; // t8..t11
            flowBound_[i] = true;
        }
        return flowBound_[0] && flowBound_[1] && flowBound_[2] && flowBound_[3];
    }'''),
    # P1-2：三查询打包单原子交换（消除覆盖泄漏与跨帧错配）
    ('P1-2 submit tail',
     '''        ID3D11Query* dis = makeDisjoint(ctx);
        if (dis) ctx->End(tsEnd);
        if (dis) ctx->End(dis); // disjoint 不 End = GetData 永久阻塞（实测挂死教训）
        tsBegin_.store(tsBegin, std::memory_order_release);
        tsEnd_.store(tsEnd, std::memory_order_release);
        tsDisjoint_.store(dis, std::memory_order_release);''',
     '''        ID3D11Query* dis = makeDisjoint(ctx);
        if (dis) ctx->End(tsEnd);
        if (dis) ctx->End(dis); // disjoint 不 End = GetData 永久阻塞（实测挂死教训）
        // 三查询打包整体交接（审阅 P1-2：逐个 store 会覆盖泄漏 + 遥测可能取到
        // N 帧 beg 配 N+1 帧 end 的错配对）
        TsPack* pack = new TsPack{tsBegin, tsEnd, dis};
        TsPack* old = tsPack_.exchange(pack, std::memory_order_acq_rel);
        releasePack(old);'''),
    ('P1-2 poll',
     '''    double pollSynthGpuMs()
    {
        ID3D11Query* beg = tsBegin_.exchange(nullptr, std::memory_order_acquire);
        ID3D11Query* end = tsEnd_.exchange(nullptr, std::memory_order_acquire);
        ID3D11Query* dis = tsDisjoint_.exchange(nullptr, std::memory_order_acquire);
        if (!beg || !end || !dis) return lastSynthGpuMs_;
        ID3D11DeviceContext* ctx = nullptr;
        device_->GetImmediateContext(&ctx);
        UINT64 t0 = 0, t1 = 0;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        const bool ok = ctx->GetData(beg, &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTWAIT) == S_OK
                     && ctx->GetData(end, &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTWAIT) == S_OK
                     && ctx->GetData(dis, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTWAIT) == S_OK
                     && !dj.Disjoint && dj.Frequency > 0 && t1 > t0;
        ctx->Release();
        if (ok) lastSynthGpuMs_ = double(t1 - t0) * 1000.0 / double(dj.Frequency);
        safeRelease(beg);
        safeRelease(end);
        safeRelease(dis);
        return lastSynthGpuMs_;
    }''',
     '''    double pollSynthGpuMs()
    {
        TsPack* p = tsPack_.exchange(nullptr, std::memory_order_acq_rel);
        if (!p || !p->beg || !p->end || !p->dis) {
            releasePack(p);
            return lastSynthGpuMs_;
        }
        ID3D11DeviceContext* ctx = nullptr;
        device_->GetImmediateContext(&ctx);
        UINT64 t0 = 0, t1 = 0;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        const bool ok = ctx->GetData(p->beg, &t0, sizeof(t0),
                                     D3D11_ASYNC_GETDATA_DONOTWAIT) == S_OK
                     && ctx->GetData(p->end, &t1, sizeof(t1),
                                     D3D11_ASYNC_GETDATA_DONOTWAIT) == S_OK
                     && ctx->GetData(p->dis, &dj, sizeof(dj),
                                     D3D11_ASYNC_GETDATA_DONOTWAIT) == S_OK
                     && !dj.Disjoint && dj.Frequency > 0 && t1 > t0;
        ctx->Release();
        if (ok) lastSynthGpuMs_ = double(t1 - t0) * 1000.0 / double(dj.Frequency);
        releasePack(p);
        return lastSynthGpuMs_;
    }'''),
    ('P1-2 destroy',
     '''        ID3D11Query* tb = tsBegin_.exchange(nullptr);
        ID3D11Query* te = tsEnd_.exchange(nullptr);
        ID3D11Query* td = tsDisjoint_.exchange(nullptr);
        safeRelease(tb);
        safeRelease(te);
        safeRelease(td);''',
     '''        releasePack(tsPack_.exchange(nullptr));'''),
    ('P1-2 members',
     '''    std::atomic<ID3D11Query*> tsBegin_{nullptr};
    std::atomic<ID3D11Query*> tsEnd_{nullptr};
    std::atomic<ID3D11Query*> tsDisjoint_{nullptr};
    double lastSynthGpuMs_ = 0.0;''',
     '''    struct TsPack {
        ID3D11Query* beg = nullptr;
        ID3D11Query* end = nullptr;
        ID3D11Query* dis = nullptr;
    };
    static void releasePack(TsPack* p)
    {
        if (!p) return;
        safeRelease(p->beg);
        safeRelease(p->end);
        safeRelease(p->dis);
        delete p;
    }
    std::atomic<TsPack*> tsPack_{nullptr};
    double lastSynthGpuMs_ = 0.0;'''),
])

# ============ present_d3d11.h ============
patch('engine/src/present/present_d3d11.h', [
    # P1-1：门控哨兵（gen 0 相撞 = 首屏黑；插帧签名加槽位四元组）
    ('P1-1 members',
     '''    bool firstTick_ = true;         // 首帧节奏标志（首帧 Present 前 waitable 不入周期）
    bool presentedOnce_ = false;
    uint64_t lastInterpPrevGen_ = 0; // 内容门控：上次合成/呈现的帧签名
    uint64_t lastInterpCurGen_ = 0;
    uint64_t lastPassGen_ = 0;''',
     '''    bool firstTick_ = true; // 首帧节奏标志（首帧 Present 前 waitable 不入周期）
    // 内容门控签名（审阅 P1-1：哨兵不能用 0——SlotRing 初始代际就是 0，首屏即撞；
    // 插帧签名必须含槽位，仅代际会在 (A0,B0)→(B0,C0) 处误判已合成）
    static constexpr uint64_t kNoGen = ~0ull;
    uint64_t lastPassGen_ = kNoGen;
    int lastInterpPrevSlot_ = -1;
    uint64_t lastInterpPrevGen_ = kNoGen;
    int lastInterpCurSlot_ = -1;
    uint64_t lastInterpCurGen_ = kNoGen;'''),
    ('P1-1 gate interp',
     '''        if (interp) {
            if (q.prevGen == lastInterpPrevGen_ && q.curGen == lastInterpCurGen_) {
                Sleep(1); // 同帧对已合成（屏上保持）：空拍让 CPU
                return false;
            }
        } else if (displayTicket_.generation == lastPassGen_) {''',
     '''        if (interp) {
            if (q.prevSlot == lastInterpPrevSlot_ && q.prevGen == lastInterpPrevGen_
                && q.curSlot == lastInterpCurSlot_ && q.curGen == lastInterpCurGen_) {
                Sleep(1); // 同帧对已合成（屏上保持）：空拍让 CPU
                return false;
            }
        } else if (displayTicket_.generation == lastPassGen_) {'''),
    ('P1-1 gate store',
     '''        if (ok && interp) {
            lastInterpPrevGen_ = q.prevGen;
            lastInterpCurGen_ = q.curGen;
            interpFrames_.fetch_add(1, std::memory_order_relaxed);
        }''',
     '''        if (ok && interp) {
            lastInterpPrevSlot_ = q.prevSlot;
            lastInterpPrevGen_ = q.prevGen;
            lastInterpCurSlot_ = q.curSlot;
            lastInterpCurGen_ = q.curGen;
            interpFrames_.fetch_add(1, std::memory_order_relaxed);
        }'''),
    # P2-3：rebuild 复位门控签名
    ('P2-3 rebuild',
     '''        epochOpen_ = spec.epoch;
        rebuildFails_ = 0;
        firstTick_ = true;
        beatArmed_ = false;
        armBeat();''',
     '''        epochOpen_ = spec.epoch;
        rebuildFails_ = 0;
        firstTick_ = true;
        beatArmed_ = false;
        armBeat();
        lastPassGen_ = kNoGen; // 门控签名复位（审阅 P2-3：代际跨重建持续）
        lastInterpPrevSlot_ = -1;
        lastInterpPrevGen_ = kNoGen;
        lastInterpCurSlot_ = -1;
        lastInterpCurGen_ = kNoGen;'''),
    # P2-4：presentedOnce_ 死状态删除
    ('P2-4 write ok',
     '''        if (ok) {
            if (!interp) lastPassGen_ = displayTicket_.generation;
            presentedOnce_ = true;''',
     '''        if (ok) {
            if (!interp) lastPassGen_ = displayTicket_.generation;'''),
    ('P2-4 write else',
     '''        } else {
            presentedOnce_ = false; // 呈现断流（遮挡恢复/重建后）→ 回首帧节奏
        }''',
     '''        }'''),
    # P2-5：ctx4_ 是同步承重墙，QI 失败硬失败
    ('P2-5 ctx4',
     '''        ctx_->QueryInterface(IID_PPV_ARGS(&ctx4_));''',
     '''        if (FAILED(ctx_->QueryInterface(IID_PPV_ARGS(&ctx4_))) || !ctx4_) {
            logLine("present11: QI(ID3D11DeviceContext4) failed");
            return false; // fence Wait/Signal 承重墙（审阅 P2-5），不静默降级
        }'''),
    # P2-14：waitable 缺失 = init 失败（否则每拍空转 miss）
    ('P2-14 waitable',
     '''        IDXGISwapChain2* sc2 = nullptr;
        if (SUCCEEDED(swapchain_->QueryInterface(IID_PPV_ARGS(&sc2)))) {
            sc2->SetMaximumFrameLatency(1);
            waitable_ = sc2->GetFrameLatencyWaitableObject();
            refreshHz_ = queryRefreshHz();
            sc2->Release();
            // 官方样板：创建后立即等一次（消费初始许可；漏掉则永不信号——M1 教训）
            WaitForSingleObject(waitable_, 1000);
        }''',
     '''        IDXGISwapChain2* sc2 = nullptr;
        if (FAILED(swapchain_->QueryInterface(IID_PPV_ARGS(&sc2))) || !sc2) {
            logLine("present11: QI(IDXGISwapChain2) failed");
            return false;
        }
        sc2->SetMaximumFrameLatency(1);
        waitable_ = sc2->GetFrameLatencyWaitableObject();
        refreshHz_ = queryRefreshHz();
        sc2->Release();
        if (!waitable_) {
            logLine("present11: frame latency waitable missing"); // 审阅 P2-14
            return false;
        }
        // 官方样板：创建后立即等一次（消费初始许可；漏掉则永不信号——M1 教训）
        WaitForSingleObject(waitable_, 1000);'''),
    # P2-10：capFenceVal 已无消费者（D3D11 同上下文方案），删字段防 M3 误用
    ('P2-10 field',
     '''        // out：engine_app 回填（光流印章与帧对匹配才 usable）
        bool usable = false;
        uint64_t capFenceVal = 0; // 采集围栏完成边（覆盖 NVOFA execute），合成队列 GPU 内等它
        int flowIdx = 0;          // 本帧对的前后向流对（双缓冲）
        float phi = 0.5f;''',
     '''        // out：engine_app 回填（光流印章与帧对匹配才 usable）。
        // 同步说明（偏差 #3 后）：合成与 NVOFA 同上下文，FIFO 序保证 dispatch
        // 排在它依赖的 execute 之后——无需围栏值。
        bool usable = false;
        int flowIdx = 0; // 本帧对的流对基址（pair*2）
        float phi = 0.5f;'''),
])

# ============ engine_app.h ============
patch('engine/src/engine_app.h', [
    # P1-3：看门狗显隐回调接线（缺失 = 卡死隐藏是空操作，只有计数器在涨）
    ('P1-3 watchdog cb',
     '''        watchdog_.start(&overlay_, &lastPresentQpc_, &overlayVisible_, &counters_.watchdogHides);''',
     '''        watchdog_.start(&overlay_, &lastPresentQpc_, &overlayVisible_, &counters_.watchdogHides);
        watchdog_.setVisibilityCb([](void* ctx, bool v) {
            static_cast<present::OverlayWindow*>(ctx)->setVisible(v);
        }); // 审阅 P1-3：不接线则"卡死隐藏"只涨计数器不动窗口'''),
    # P1-4：序列锁（D3D11 线程安全是逐调用非逐序列——compose 绑定序列与 NVOFA
    # execute 内部序列可能交错互染绑定态）
    ('P1-4 compose lock',
     '''        auto* self = static_cast<EngineApp*>(ctx);
        if (!self->composeReady_.load(std::memory_order_acquire)) return 0;
        return self->compose_.submitFrame(q.prevSlot, q.curSlot, q.flowIdx, q.phi);''',
     '''        auto* self = static_cast<EngineApp*>(ctx);
        if (!self->composeReady_.load(std::memory_order_acquire)) return 0;
        std::lock_guard<std::mutex> lock(self->ctxSeq_); // 绑定序列原子（审阅 P1-4）
        return self->compose_.submitFrame(q.prevSlot, q.curSlot, q.flowIdx, q.phi);'''),
    ('P1-4 nvof lock',
     '''        if (nvPrev_.slot >= 0) {
            const uint32_t pair = uint32_t(nvPairIdx_ ^ 1);
            xs::flow11::ExecuteInputParams in{};''',
     '''        if (nvPrev_.slot >= 0) {
            std::lock_guard<std::mutex> lock(ctxSeq_); // execute+signal 序列原子（审阅 P1-4）
            const uint32_t pair = uint32_t(nvPairIdx_ ^ 1);
            xs::flow11::ExecuteInputParams in{};'''),
    ('P1-4 member',
     '''    xs::SlotRing::Ticket nvPrev_{};
    int nvPairIdx_ = 0;''',
     '''    xs::SlotRing::Ticket nvPrev_{};
    int nvPairIdx_ = 0;
    std::mutex ctxSeq_; // 采集/呈现两线程在共享 immediate context 上的多调用序列互斥'''),
    # P2-2：ready 消息回填真值
    ('P2-2 ready',
     '''        // ready（附录 A.2；M1 无光流 → interp=false；driver/apiVersion 为占位，M4 对接补真值）
        {
            protocol::Output::emit(protocol::readyMessage(
                /*interp=*/false, /*nvofa=*/false, /*crossAdapter=*/false, /*hdr=*/false,
                gpuName_, "driver", std::to_string(D3D11_SDK_VERSION)));
        }''',
     '''        // ready（附录 A.2；driver/apiVersion 为占位，M4 对接补真值；审阅 P2-2：
        // 能力位回填真值——M2b 管线已上线，谎报 interp=false 会误导应用侧）
        {
            const bool ready = composeReady_.load(std::memory_order_relaxed);
            protocol::Output::emit(protocol::readyMessage(
                /*interp=*/ready, /*nvofa=*/ready, /*crossAdapter=*/false, /*hdr=*/false,
                gpuName_, "driver", std::to_string(D3D11_SDK_VERSION)));
        }'''),
    # P2-6：compose init 中途失败的 NT 句柄对账
    ('P2-6 nt cleanup',
     '''                HANDLE otNt = nullptr;
                HANDLE cfNt = nullptr;
                composeReady_.store(compose_.init(device11_, specNow->width, specNow->height,
                                                  &otNt, &cfNt),
                                    std::memory_order_release);
                if (composeReady_.load(std::memory_order_relaxed)) {
                    composeOutTexNt_ = otNt;
                    composeFenceNt_ = cfNt;
                }''',
     '''                HANDLE otNt = nullptr;
                HANDLE cfNt = nullptr;
                composeReady_.store(compose_.init(device11_, specNow->width, specNow->height,
                                                  &otNt, &cfNt),
                                    std::memory_order_release);
                if (composeReady_.load(std::memory_order_relaxed)) {
                    composeOutTexNt_ = otNt;
                    composeFenceNt_ = cfNt;
                } else {
                    // init 中途失败时已建句柄不入台账 → 此处就地关闭（审阅 P2-6）
                    if (otNt) CloseHandle(otNt);
                    if (cfNt) CloseHandle(cfNt);
                }'''),
])

# ============ session_d3d11.h：悬垂 ctx_ 成员删除（审阅 P2-15） ============
patch('engine/src/flow/session_d3d11.h', [
    ('P2-15 store',
     '''        if (funcs_.nvCreateOpticalFlowD3D11(device, ctx, &handle_) != 0) {
            reason = "nvCreateOpticalFlowD3D11 failed";
            return false;
        }''',
     '''        if (funcs_.nvCreateOpticalFlowD3D11(device, ctx, &handle_) != 0) {
            reason = "nvCreateOpticalFlowD3D11 failed";
            return false;
        }
        (void)ctx; // 会话内部自持引用；不存裸指针（审阅 P2-15：调用方随即 Release）'''),
    ('P2-15 member',
     '''    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    NvOFHandle handle_ = nullptr;''',
     '''    ID3D11Device* device_ = nullptr;
    NvOFHandle handle_ = nullptr;'''),
    ('P2-15 assign',
     '''        device_ = device;
        ctx_ = ctx;
        HMODULE dll = LoadLibraryW(L"nvofapi64.dll");''',
     '''        device_ = device;
        HMODULE dll = LoadLibraryW(L"nvofapi64.dll");'''),
])

# ============ flow_stamp.h：可移植性边界注释（审阅 P2-8） ============
patch('engine/src/process/flow_stamp.h', [
    ('P2-8 comment',
     '''    // 任意线程。写入中/撕裂 → usable=false（有界重试，绝不自旋等待）。
    void load(Snap& out) const''',
     '''    // 任意线程。写入中/撕裂 → usable=false（有界重试，绝不自旋等待）。
    // 可移植性边界（审阅 P2-8）：普通字段跨线程读依赖写侧 fence 的 seqlock 惯例
    // （formal data race 的惯例豁免，非标准保证）；x86/ARM 实践安全，CI 有并发锤测。
    void load(Snap& out) const'''),
])

print('ALL REVIEW FIXES APPLIED')
