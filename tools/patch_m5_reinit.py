# -*- coding: utf-8 -*-
# 真机核心修复：resize 后插帧管线完整重初始化（M4 遗留"re-init lands in M4"）
import io

def patch(path, reps):
    s = io.open(path, encoding='utf-8').read()
    for tag, old, new in reps:
        assert s.count(old) == 1, f'{path}: {tag}'
        s = s.replace(old, new)
    io.open(path, 'w', encoding='utf-8', newline='').write(s)
    print(path, len(reps))

# 1) present：换 NT 句柄 + 清缓存（renderInterp 自重开）
patch('engine/src/present/present_d3d11.h', [
    ('update handles',
     '''    // ---- 插帧链路注入（M2b）。engine_app 在合成管线 ready 后调用一次。----''',
     '''    // resize 重初始化（M5 真机）：NT 句柄更新 + 旧缓存释放（renderInterp 首用自开）
    void updateComposeHandles(HANDLE outTexNt, HANDLE composeFenceNt)
    {
        outTexNt_ = outTexNt;
        composeFenceNt_ = composeFenceNt;
        safeRelease(outTex11_);
        safeRelease(composeFence11_);
    }

    // ---- 插帧链路注入（M2b）。engine_app 在合成管线 ready 后调用一次。----'''),
])

# 2) engine_app：reinit 管线方法 + epoch 分支调用
patch('engine/src/engine_app.h', [
    ('reinit fn',
     '''    // resize 拆解（pre-rebuild 钩子，framepool 线程）：与采集线程 execute、
    // 呈现线程 compose submit 共用 ctxSeq_ 互斥——序列化后再销毁会话
    static void teardownForResize(void* ctx)
    {
        auto* self = static_cast<EngineApp*>(ctx);
        self->composeReady_.store(false, std::memory_order_release);
        self->criteriaReady_.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> lock(self->ctxSeq_);
        self->of11_.destroy();
        self->criteriaGpu_.destroy();
        logLine("M5: resize -> nvof/criteria torn down (pre-rebuild)");
    }''',
     '''    // resize 拆解（pre-rebuild 钩子，framepool 线程）：与采集线程 execute、
    // 呈现线程 compose submit 共用 ctxSeq_ 互斥——序列化后再销毁会话
    static void teardownForResize(void* ctx)
    {
        auto* self = static_cast<EngineApp*>(ctx);
        self->composeReady_.store(false, std::memory_order_release);
        self->criteriaReady_.store(false, std::memory_order_release);
        std::lock_guard<std::mutex> lock(self->ctxSeq_);
        self->of11_.destroy();
        self->criteriaGpu_.destroy();
        logLine("M5: resize -> nvof/criteria torn down (pre-rebuild)");
    }

    // resize 后完整重初始化（M4 遗留账，真机体验必需）：新尺寸全链路重建。
    // 采集线程串行调用（D3D11 device 线程安全）。
    bool reinitEnhancePipeline(const std::shared_ptr<const capture::RingSpec>& spec)
    {
        std::lock_guard<std::mutex> lock(ctxSeq_);
        compose_.destroy();
        criteriaGpu_.destroy();
        std::string reason;
        ID3D11DeviceContext* ctx0 = nullptr;
        device11_->GetImmediateContext(&ctx0);
        bool ok = of11_.init(device11_, ctx0, spec->width, spec->height,
                             xs::flow11::kGrid4, reason);
        ctx0->Release();
        HANDLE otNt = nullptr, cfNt = nullptr;
        if (ok) ok = makeFlowTextures(spec);
        if (ok) ok = compose_.init(device11_, spec->width, spec->height, &otNt, &cfNt);
        if (ok) {
            ID3D11Texture2D* slotTex[SlotRing::kSlots] = {};
            for (int sl = 0; sl < SlotRing::kSlots; ++sl) slotTex[sl] = ring_.slotTexture(sl);
            ok = compose_.bindSlotTextures(slotTex, SlotRing::kSlots);
        }
        if (ok) {
            ID3D11Texture2D* flowTex[4] = {flowBack11_[0], flowFwd11_[0],
                                           flowBack11_[1], flowFwd11_[1]};
            ok = compose_.bindFlowTextures(flowTex, 4);
        }
        if (ok) {
            bool regOk = true;
            for (int sl = 0; sl < SlotRing::kSlots && regOk; ++sl) {
                regOk = of11_.registerResource(ring_.slotTexture(sl), &slotReg_[sl]);
            }
            for (int i = 0; i < 2 && regOk; ++i) {
                regOk = of11_.registerResource(flowBack11_[i], &backReg_[i])
                     && of11_.registerResource(flowFwd11_[i], &fwdReg_[i])
                     && of11_.registerResource(flowCostF11_[i], &costFReg_[i])
                     && of11_.registerResource(flowCostB11_[i], &costBReg_[i]);
            }
            ok = regOk;
        }
        if (ok) {
            ID3D11Texture2D* critSlots[SlotRing::kSlots] = {};
            for (int sl = 0; sl < SlotRing::kSlots; ++sl) critSlots[sl] = ring_.slotTexture(sl);
            ok = criteriaGpu_.init(device11_, spec->width, spec->height,
                                   (spec->width + 3) / 4, (spec->height + 3) / 4, 64, reason)
              && criteriaGpu_.bindSlots(critSlots, SlotRing::kSlots)
              && criteriaGpu_.bindFlows(flowBack11_[0], flowFwd11_[0],
                                        flowBack11_[1], flowFwd11_[1])
              && criteriaGpu_.bindCosts(flowCostF11_[0], flowCostF11_[1]);
        }
        if (ok) {
            if (composeOutTexNt_) CloseHandle(composeOutTexNt_);
            if (composeFenceNt_) CloseHandle(composeFenceNt_);
            composeOutTexNt_ = otNt;
            composeFenceNt_ = cfNt;
            composeEpoch_ = spec->epoch;
            present_.updateComposeHandles(otNt, cfNt);
            present_.setComposeLink(composeOutTexNt_, composeFenceNt_,
                                    &EngineApp::interpQueryFn, this,
                                    &EngineApp::composeSubmitFn, this);
        } else {
            logLine("M5: reinit failed (%s) —— interp off this session", reason.c_str());
        }
        return ok;
    }'''),
    ('epoch branch reinit',
     '''        if (composeReady_.load(std::memory_order_acquire)
            && ring_.specSnapshot()->epoch != composeEpoch_) {
            // 槽纹理已换血（重建），全部注册失效。M4 做插帧内重建；本会话让路直通。
            composeReady_.store(false, std::memory_order_release);
            of11_.destroy();
            logLine("M2b: resize -> interp off this session (re-init lands in M4)");
        }
        if (criteriaReady_.load(std::memory_order_acquire)
            && ring_.specSnapshot()->epoch != composeEpoch_) {
            // 判据的槽 SRV 同样挂旧纹理（不拆 = dispatch 碰已销毁纹理 → 驱动崩）
            criteriaReady_.store(false, std::memory_order_release);
            criteriaGpu_.destroy();
            logLine("M3.2: resize -> criteria off this session");
        }''',
     '''        if (composeReady_.load(std::memory_order_acquire)
            && ring_.specSnapshot()->epoch != composeEpoch_) {
            // 槽纹理已换血（重建）：先拆（pre-rebuild 钩子已拆过则跳过）再完整重初始化
            // （真机体验必需——串流一开窗必 resize，永久直通 = 功能不存在）
            std::lock_guard<std::mutex> lock(ctxSeq_);
            of11_.destroy();
            criteriaGpu_.destroy();
            logLine("M2b: resize -> teardown (reinit follows)");
        }
        if (!composeReady_.load(std::memory_order_acquire)
            && ring_.specSnapshot()->epoch != composeEpoch_) {
            const auto specNow = ring_.specSnapshot();
            if (reinitEnhancePipeline(specNow)) {
                composeReady_.store(true, std::memory_order_release);
                criteriaReady_.store(true, std::memory_order_release);
                logLine("M5: resize -> enhance pipeline re-initialized (%ux%u, interp on)",
                        specNow->width, specNow->height);
            }
        }'''),
])

print('RESIZE REINIT DONE')
