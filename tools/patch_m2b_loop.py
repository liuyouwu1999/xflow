# -*- coding: utf-8 -*-
# M2b 活循环接线（engine_app.h）
import io

p = 'engine/src/engine_app.h'
s = io.open(p, encoding='utf-8').read()

edits = []

# 1) include compose
edits.append((
    '#include "present/present_d3d11.h"',
    '#include "present/present_d3d11.h"\n#include "present/compose_d3d12.h"'))

# 2) 成员
edits.append((
    '    present::PresentEngineD3D11 present_;',
    '''    present::PresentEngineD3D11 present_;
    compose::ComposeEngine compose_;
    flow11::OpticalFlowSessionD3D11 of11_;
    bool composeReady_ = false;
    std::string of11Reason_;
    HANDLE composeOutTexNt_ = nullptr;
    HANDLE composeFenceNt_ = nullptr;
    ID3D11Texture2D* flowTex11_[2] = {};
    HANDLE flowTexNt_[2] = {};
    xs::SlotRing::Ticket nvPrev_{};
    int nvFlowSlot_ = 0;
    ID3D12Device* compose12owned_ = nullptr;'''))

# 3) init：NVOFA + 合成接线（watchdog 之前）
edits.append((
    '        watchdog_.start(&overlay_, &lastPresentQpc_, &overlayVisible_, &counters_.watchdogHides);',
    '''        // ---- M2b：光流（D3D11）+ 合成（D3D12）接线 ----
        {
            ID3D11DeviceContext* ctx0 = nullptr;
            device_->GetImmediateContext(&ctx0);
            std::shared_ptr<const capture::RingSpec> specNow = ring_.specSnapshot();
            composeReady_ = of11_.init(device_, ctx0, specNow->width, specNow->height,
                                       xs::flow11::kGrid4, of11Reason_);
            ctx0->Release();
            if (!composeReady_) {
                logLine("M2b: NVOFA unavailable (%s), interp off", of11Reason_.c_str());
            } else {
                D3D11_TEXTURE2D_DESC fd{};
                fd.Width = UINT((specNow->width + 3) / 4);
                fd.Height = UINT((specNow->height + 3) / 4);
                fd.MipLevels = 1;
                fd.ArraySize = 1;
                fd.Format = DXGI_FORMAT_R16G16_SINT;
                fd.SampleDesc.Count = 1;
                fd.Usage = D3D11_USAGE_DEFAULT;
                fd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                fd.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
                for (int i = 0; i < 2 && composeReady_; ++i) {
                    if (FAILED(device_->CreateTexture2D(&fd, nullptr, &flowTex11_[i]))) {
                        composeReady_ = false;
                        break;
                    }
                    IDXGIResource1* r1 = nullptr;
                    if (FAILED(flowTex11_[i]->QueryInterface(IID_PPV_ARGS(&r1)))) {
                        composeReady_ = false;
                        break;
                    }
                    r1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &flowTexNt_[i]);
                    r1->Release();
                    if (!flowTexNt_[i]) composeReady_ = false;
                }
            }
            if (composeReady_) {
                IDXGIDevice* dxgiDev = nullptr;
                IDXGIAdapter* adapterOf = nullptr;
                if (SUCCEEDED(device_->QueryInterface(IID_PPV_ARGS(&dxgiDev)))
                    && SUCCEEDED(dxgiDev->GetAdapter(&adapterOf))) {
                    ID3D12Device* d12 = nullptr;
                    if (SUCCEEDED(D3D12CreateDevice(adapterOf, D3D_FEATURE_LEVEL_11_0,
                                                    IID_PPV_ARGS(&d12)))) {
                        composeReady_ = compose_.init(d12, specNow->width, specNow->height,
                                                      nullptr, nullptr);
                        compose12owned_ = composeReady_ ? d12 : nullptr;
                        if (!composeReady_) safeRelease(d12);
                    }
                    adapterOf->Release();
                }
                dxgiDev->Release();
            }
            if (composeReady_) {
                compose_.setFlowHandle(0, flowTexNt_[0]);
                compose_.setFlowHandle(1, flowTexNt_[1]);
                if (!ring_.wireCaptureFence(specNow->fenceHandle)) composeReady_ = false;
                composeOutTexNt_ = compose_.outTexHandle();
                composeFenceNt_ = compose_.fenceHandle();
                for (int slot = 0; slot < SlotRing::kSlots && composeReady_; ++slot) {
                    composeReady_ = of11_.registerResource(ring_.slotTexture(slot),
                                                           &inReg12_[slot]);
                }
            }
            if (composeReady_) {
                logLine("M2b: compose pipeline ready (interp on)");
            } else {
                logLine("M2b: interp off (passthrough mode)");
            }
        }

        watchdog_.start(&overlay_, &lastPresentQpc_, &overlayVisible_, &counters_.watchdogHides);'''))

# 4) presentLoop：插帧拍分支
edits.append((
    '''        bool rebuiltOnce = false;
        while (WaitForSingleObject(stopEvent_, 0) != WAIT_OBJECT_0) {
            const auto cfg = config_.load();
            present_.tick(*cfg);
            overlayVisible_ = cfg->enabled && !cfg->paused;''',
    '''        bool rebuiltOnce = false;
        float phi = 0.5f; // M3 接时间轴
        while (WaitForSingleObject(stopEvent_, 0) != WAIT_OBJECT_0) {
            const auto cfg = config_.load();
            if (composeReady_ && cfg->interp) {
                // 插帧拍：合成 dispatch 提交（D3D12 queue）→ D3D11 GPU 内等合成 fence
                compose_.setCapFenceVal(ring_.lastSubmitFenceValue());
                present_.composeTick(composeOutTexNt_, composeFenceNt_,
                                     compose_.fenceCompletedValue(), phi);
            } else {
                present_.tick(*cfg);
            }
            overlayVisible_ = cfg->enabled && !cfg->paused;'''))

# 5) captureLoop：新帧触发 NVOFA execute
edits.append((
    '''                    const int submitted = wgc_.drain(ring_);
                    if (submitted > 0) {
                        const int64_t now = Qpc::now();
                        counters_.srcRate.push(now);
                        counters_.srcFrames.fetch_add(uint64_t(submitted), std::memory_order_relaxed);
                    }
                }''',
    '''                    const int submitted = wgc_.drain(ring_);
                    if (submitted > 0) {
                        const int64_t now = Qpc::now();
                        counters_.srcRate.push(now);
                        counters_.srcFrames.fetch_add(uint64_t(submitted), std::memory_order_relaxed);
                        runNvofOnce(); // M2b：新帧对光流（采集线程串行）
                    }
                }'''))

# 6) runNvofOnce + 成员
edits.append((
    '    void telemetryLoop()',
    '''    // M2b：一次 NVOFA execute（prev→cur），采集线程串行调用。
    void runNvofOnce()
    {
        auto got = ring_.mailbox().take();
        if (!got.isSet) return;
        if (!ring_.ring().ticketValid(got.ticket)) return;
        if (!ring_.ring().addRef(got.ticket)) return;
        if (nvPrev_.slot >= 0) {
            xs::flow11::ExecuteInputParams in{};
            in.inputFrame = inReg12_[got.ticket.slot];
            in.referenceFrame = inReg12_[nvPrev_.slot];
            in.disableTemporalHints = 0;
            in.numRois = 0;
            in.roiData = nullptr;
            xs::flow11::ExecuteOutputParams out{};
            out.outputBuffer = regFlow11_[nvFlowSlot_ ^ 1];
            out.outputCostBuffer = nullptr;
            out.bwdOutputBuffer = nullptr;
            out.bwdOutputCostBuffer = nullptr;
            out.globalFlowBuffer = nullptr;
            int32_t st = -1;
            std::string err;
            if (!of11_.execute(&in, &out, &st, &err)) {
                static int64_t lastDiag = 0;
                const int64_t nowDiag = GetTickCount64();
                if (nowDiag - lastDiag > 2000) {
                    lastDiag = nowDiag;
                    logLine("M2b: nvof execute st=%d %s", st, err.c_str());
                }
            } else {
                nvFlowSlot_ ^= 1;
            }
        }
        if (nvPrev_.slot >= 0) ring_.ring().releaseRef(nvPrev_, 0);
        nvPrev_ = got.ticket;
    }

    void telemetryLoop()'''))

edits.append((
    '    std::atomic<bool> heartbeatAlive_{true};',
    '''    std::atomic<bool> heartbeatAlive_{true};
    xs::SlotRing::Ticket nvPrev_{};
    int nvFlowSlot_ = 0;
    bool inReg12_[xs::SlotRing::kSlots] = {};
    xs::flow11::NvOFGPUBufferHandle regFlow11_[2] = {};'''))

# 7) shutdown
edits.append((
    """        watchdog_.stop();
        present_.destroy();""",
    """        watchdog_.stop();
        compose_.destroy();
        safeRelease(compose12owned_);
        present_.destroy();"""))

for old, new in edits:
    assert s.count(old) == 1, old[:60]
    s = s.replace(old, new)

io.open(p, 'w', encoding='utf-8', newline='').write(s)
print('engine_app M2b loop wired')
