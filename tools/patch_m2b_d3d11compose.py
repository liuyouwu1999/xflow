# -*- coding: utf-8 -*-
# engine_app：合成引擎 D3D12 -> D3D11（架构偏差 #3）
import io

p = 'engine/src/engine_app.h'
s = io.open(p, encoding='utf-8').read()

def rep(old, new, tag):
    global s
    assert s.count(old) == 1, 'anchor: ' + tag
    s = s.replace(old, new)

# 1) include
rep('#include "present/compose_d3d12.h"',
    '#include "present/compose_d3d11.h"',
    'include')

# 2) M2b init 块：D3D12 独立设备整段消失，合成落采集设备
rep('''            if (!composeReady_.load(std::memory_order_relaxed)) {
                logLine("M2b: NVOFA unavailable (%s), interp off", of11Reason_.c_str());
            } else {
                composeReady_.store(makeFlowTextures(specNow), std::memory_order_release);
            }
            if (composeReady_.load(std::memory_order_relaxed)) {
                IDXGIDevice* dxgiDev = nullptr;
                IDXGIAdapter* adapterOf = nullptr;
                if (SUCCEEDED(device11_->QueryInterface(IID_PPV_ARGS(&dxgiDev)))
                    && SUCCEEDED(dxgiDev->GetAdapter(&adapterOf))) {
                    ID3D12Device* d12 = nullptr;
                    if (SUCCEEDED(D3D12CreateDevice(adapterOf, D3D_FEATURE_LEVEL_11_0,
                                                    IID_PPV_ARGS(&d12)))) {
                        const bool ok = compose_.init(d12, specNow->width, specNow->height);
                        composeReady_.store(ok, std::memory_order_release);
                        compose12owned_ = ok ? d12 : nullptr;
                        if (!ok) safeRelease(d12);
                    }
                    adapterOf->Release();
                }
                dxgiDev->Release();
            }
            if (composeReady_.load(std::memory_order_relaxed)) {
                compose_.bindSlotHandles(specNow->texHandles);
                // gFlow 布局 t8..t11：pair0(back,fwd) pair1(back,fwd)（着色器 S10.5 约定）
                compose_.bindFlowHandle(0, flowBackNt_[0]);
                compose_.bindFlowHandle(1, flowFwdNt_[0]);
                compose_.bindFlowHandle(2, flowBackNt_[1]);
                compose_.bindFlowHandle(3, flowFwdNt_[1]);
                composeOutTexNt_ = compose_.outTexHandle();
                composeFenceNt_ = compose_.fenceHandle();
                ID3D12Fence* capF = nullptr;
                if (SUCCEEDED(compose12owned_->OpenSharedHandle(specNow->fenceHandle,
                                                                IID_PPV_ARGS(&capF)))) {
                    compose_.bindCaptureFence(capF);
                } else {
                    composeReady_.store(false, std::memory_order_release);
                }
            }
            if (composeReady_.load(std::memory_order_relaxed)) {
                bool regOk = true;
                for (int slot = 0; slot < SlotRing::kSlots && regOk; ++slot) {
                    regOk = of11_.registerResource(ring_.slotTexture(slot), &slotReg_[slot]);
                }
                for (int i = 0; i < 2 && regOk; ++i) {
                    regOk = of11_.registerResource(flowBack11_[i], &backReg_[i])
                         && of11_.registerResource(flowFwd11_[i], &fwdReg_[i])
                         && of11_.registerResource(flowCostF11_[i], &costFReg_[i])
                         && of11_.registerResource(flowCostB11_[i], &costBReg_[i]);
                }
                if (!regOk) composeReady_.store(false, std::memory_order_release);
            }
            if (composeReady_.load(std::memory_order_relaxed)) {
                present_.setComposeLink(composeOutTexNt_, composeFenceNt_,
                                        &EngineApp::interpQueryFn, this,
                                        &EngineApp::composeSubmitFn, this);
                logLine("M2b: compose pipeline ready (interp on)");
            } else {
                logLine("M2b: interp off (passthrough mode)");
            }''',
'''            if (!composeReady_.load(std::memory_order_relaxed)) {
                logLine("M2b: NVOFA unavailable (%s), interp off", of11Reason_.c_str());
            } else {
                composeReady_.store(makeFlowTextures(specNow), std::memory_order_release);
            }
            if (composeReady_.load(std::memory_order_relaxed)) {
                // 合成引擎落采集设备（偏差 #3）：同设备直读槽/流（零拷贝零共享）；
                // outTex/合成 fence 才走 SHARED|NTHANDLE 给呈现设备。
                HANDLE otNt = nullptr;
                HANDLE cfNt = nullptr;
                composeReady_.store(compose_.init(device11_, specNow->width, specNow->height,
                                                  &otNt, &cfNt),
                                    std::memory_order_release);
                if (composeReady_.load(std::memory_order_relaxed)) {
                    composeOutTexNt_ = otNt;
                    composeFenceNt_ = cfNt;
                }
            }
            if (composeReady_.load(std::memory_order_relaxed)) {
                // gFlow 布局 t8..t11：pair0(back,fwd) pair1(back,fwd)（着色器 S10.5 约定）
                ID3D11Texture2D* slotTex[SlotRing::kSlots] = {};
                for (int slot = 0; slot < SlotRing::kSlots; ++slot) {
                    slotTex[slot] = ring_.slotTexture(slot);
                }
                composeReady_.store(compose_.bindSlotTextures(slotTex, SlotRing::kSlots),
                                    std::memory_order_release);
            }
            if (composeReady_.load(std::memory_order_relaxed)) {
                ID3D11Texture2D* flowTex[4] = {flowBack11_[0], flowFwd11_[0],
                                               flowBack11_[1], flowFwd11_[1]};
                composeReady_.store(compose_.bindFlowTextures(flowTex, 4),
                                    std::memory_order_release);
            }
            if (composeReady_.load(std::memory_order_relaxed)) {
                bool regOk = true;
                for (int slot = 0; slot < SlotRing::kSlots && regOk; ++slot) {
                    regOk = of11_.registerResource(ring_.slotTexture(slot), &slotReg_[slot]);
                }
                for (int i = 0; i < 2 && regOk; ++i) {
                    regOk = of11_.registerResource(flowBack11_[i], &backReg_[i])
                         && of11_.registerResource(flowFwd11_[i], &fwdReg_[i])
                         && of11_.registerResource(flowCostF11_[i], &costFReg_[i])
                         && of11_.registerResource(flowCostB11_[i], &costBReg_[i]);
                }
                if (!regOk) composeReady_.store(false, std::memory_order_release);
            }
            if (composeReady_.load(std::memory_order_relaxed)) {
                present_.setComposeLink(composeOutTexNt_, composeFenceNt_,
                                        &EngineApp::interpQueryFn, this,
                                        &EngineApp::composeSubmitFn, this);
                logLine("M2b: compose pipeline ready (interp on)");
            } else {
                logLine("M2b: interp off (passthrough mode)");
            }''',
    'M2b init block')

# 3) composeSubmitFn：capFenceVal 概念消失（同上下文 FIFO 天然有序）
rep('''    // 呈现线程：一次合成 dispatch 提交（GPU 内等待印章围栏值——覆盖光流写入完成边）。
    static uint64_t composeSubmitFn(void* ctx,
                                    const present::PresentEngineD3D11::InterpQuery& q)
    {
        auto* self = static_cast<EngineApp*>(ctx);
        if (!self->composeReady_.load(std::memory_order_acquire)) return 0;
        self->compose_.setCapFenceVal(q.capFenceVal);
        return self->compose_.submitFrame(q.prevSlot, q.curSlot, q.flowIdx, q.phi);
    }''',
'''    // 呈现线程：一次合成 dispatch 提交。同上下文 FIFO 保证 dispatch 排在它依赖的
    // execute 之后（印章发布先于本次调用）——不再需要跨队列 fence 等待。
    static uint64_t composeSubmitFn(void* ctx,
                                    const present::PresentEngineD3D11::InterpQuery& q)
    {
        auto* self = static_cast<EngineApp*>(ctx);
        if (!self->composeReady_.load(std::memory_order_acquire)) return 0;
        return self->compose_.submitFrame(q.prevSlot, q.curSlot, q.flowIdx, q.phi);
    }''',
    'composeSubmitFn')

# 4) makeFlowTextures：流纹理去共享化（合成同设备直读）
rep('''    // M2b：流/代价缓冲（grid4 四分之一分辨率，探针实证规格）。
    // 流纹理跨设备给合成读（SHARED|NTHANDLE）；代价缓冲只被 NVOFA 读写（不共享）。
    // 拓扑（着色器 gFlow[4] 约定）：flowBack = execute outputBuffer（B→A 反向指），
    // flowFwd = bwdOutputBuffer（A→B 反向指），各双缓冲。
    bool makeFlowTextures(const std::shared_ptr<const capture::RingSpec>& spec)
    {
        D3D11_TEXTURE2D_DESC fd{};
        fd.Width = UINT((spec->width + 3) / 4);
        fd.Height = UINT((spec->height + 3) / 4);
        fd.MipLevels = 1;
        fd.ArraySize = 1;
        fd.Format = DXGI_FORMAT_R16G16_SINT;
        fd.SampleDesc.Count = 1;
        fd.Usage = D3D11_USAGE_DEFAULT;
        fd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        fd.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        D3D11_TEXTURE2D_DESC cd = fd;
        cd.Format = DXGI_FORMAT_R8_UINT;
        cd.MiscFlags = 0;
        for (int i = 0; i < 2; ++i) {
            ID3D11Texture2D** flow11[] = {&flowBack11_[i], &flowFwd11_[i]};
            HANDLE* flowNt[] = {&flowBackNt_[i], &flowFwdNt_[i]};
            for (int k = 0; k < 2; ++k) {
                if (FAILED(device11_->CreateTexture2D(&fd, nullptr, flow11[k]))) return false;
                IDXGIResource1* r1 = nullptr;
                if (FAILED((*flow11[k])->QueryInterface(IID_PPV_ARGS(&r1)))) return false;
                r1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, flowNt[k]);
                r1->Release();
                if (!*flowNt[k]) return false;
            }
            ID3D11Texture2D** cost11[] = {&flowCostF11_[i], &flowCostB11_[i]};
            for (int k = 0; k < 2; ++k) {
                if (FAILED(device11_->CreateTexture2D(&cd, nullptr, cost11[k]))) return false;
            }
        }
        return true;
    }''',
'''    // M2b：流/代价缓冲（grid4 四分之一分辨率，探针实证规格）。
    // 偏差 #3 后合成同设备直读——流/代价纹理全部不需要共享句柄。
    // 拓扑（着色器 gFlow[4] 约定）：flowBack = execute outputBuffer（B→A 反向指），
    // flowFwd = bwdOutputBuffer（A→B 反向指），各双缓冲。
    bool makeFlowTextures(const std::shared_ptr<const capture::RingSpec>& spec)
    {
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
    }''',
    'makeFlowTextures')

# 5) 成员：compose12owned_/flow NT 句柄删除
rep('''    ID3D11Texture2D* flowBack11_[2] = {}; // execute outputBuffer（B→A 反向指）
    ID3D11Texture2D* flowFwd11_[2] = {};  // bwdOutputBuffer（A→B 反向指）
    ID3D11Texture2D* flowCostF11_[2] = {};
    ID3D11Texture2D* flowCostB11_[2] = {};
    HANDLE flowBackNt_[2] = {};
    HANDLE flowFwdNt_[2] = {};
    xs::SlotRing::Ticket nvPrev_{};
    int nvPairIdx_ = 0;
    ID3D12Device* compose12owned_ = nullptr;
    flow::FlowStamp fstamp_;''',
'''    ID3D11Texture2D* flowBack11_[2] = {}; // execute outputBuffer（B→A 反向指）
    ID3D11Texture2D* flowFwd11_[2] = {};  // bwdOutputBuffer（A→B 反向指）
    ID3D11Texture2D* flowCostF11_[2] = {};
    ID3D11Texture2D* flowCostB11_[2] = {};
    xs::SlotRing::Ticket nvPrev_{};
    int nvPairIdx_ = 0;
    flow::FlowStamp fstamp_;''',
    'members')

# 6) shutdown：compose12owned_/flow NT 关闭段更新
rep('''        of11_.destroy();
        compose_.destroy();
        safeRelease(compose12owned_);
        if (composeOutTexNt_) {
            CloseHandle(composeOutTexNt_);
            composeOutTexNt_ = nullptr;
        }
        if (composeFenceNt_) {
            CloseHandle(composeFenceNt_);
            composeFenceNt_ = nullptr;
        }
        for (int i = 0; i < 2; ++i) {
            if (flowBackNt_[i]) {
                CloseHandle(flowBackNt_[i]);
                flowBackNt_[i] = nullptr;
            }
            if (flowFwdNt_[i]) {
                CloseHandle(flowFwdNt_[i]);
                flowFwdNt_[i] = nullptr;
            }
            safeRelease(flowBack11_[i]);
            safeRelease(flowFwd11_[i]);
            safeRelease(flowCostF11_[i]);
            safeRelease(flowCostB11_[i]);
        }''',
'''        of11_.destroy();
        compose_.destroy();
        if (composeOutTexNt_) {
            CloseHandle(composeOutTexNt_);
            composeOutTexNt_ = nullptr;
        }
        if (composeFenceNt_) {
            CloseHandle(composeFenceNt_);
            composeFenceNt_ = nullptr;
        }
        for (int i = 0; i < 2; ++i) {
            safeRelease(flowBack11_[i]);
            safeRelease(flowFwd11_[i]);
            safeRelease(flowCostF11_[i]);
            safeRelease(flowCostB11_[i]);
        }''',
    'shutdown')

io.open(p, 'w', encoding='utf-8', newline='').write(s)
print('engine_app -> compose_d3d11 done')
