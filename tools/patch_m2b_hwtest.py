# -*- coding: utf-8 -*-
# hw_test.h：2b 段 D3D12 冒烟换 D3D11 会话冒烟（架构偏差 #1 真路径）；
# 新增 3.5 插帧活循环段（NVOFA + D3D12 合成 + D3D11 flip 呈现全链路）。
import io
import re

p = 'engine/src/hw_test.h'
s = io.open(p, encoding='utf-8').read()

# 0) includes + 段清单注释
s = s.replace(
    '#include "capture/dda.h"\n#include "flow/session.h"',
    '#include "capture/dda.h"\n#include "flow/session.h"\n#include "flow/session_d3d11.h"')
s = s.replace(
    '#include "present/present_d3d11.h"',
    '#include "present/compose_d3d12.h"\n#include "present/present_d3d11.h"')
s = s.replace(
    '#include "protocol/stdio.h"',
    '#include "process/flow_stamp.h"\n#include "protocol/stdio.h"')
s = s.replace('#include <string>\n#include <vector>',
              '#include <string>\n#include <thread>\n#include <vector>')
s = s.replace(
    '// 段：①WGC 采集程序化窗口像素比对 ②槽环持续轮转不泄漏 ③覆盖层+直通呈现烟雾\n'
    '//     ④看门狗卡死隐藏/恢复重显。',
    '// 段：①WGC 采集程序化窗口像素比对 ②槽环持续轮转不泄漏 2b.NVOFA(D3D11) 冒烟\n'
    '//     ③覆盖层+直通呈现烟雾 3.5 插帧活循环（光流+合成+呈现）④看门狗卡死隐藏/恢复重显。')

# 1) 2b 段整体替换（D3D12 冒烟 → D3D11 会话冒烟）
start = s.index('    // ---- 2b NVOFA smoke (pure compute, display-independent) ----')
end = s.index('    // ---- 3 overlay + passthrough present smoke ----')
new2b = '''    // ---- 2b NVOFA smoke（D3D11 会话 = 架构偏差 #1 真路径；610.88 的 D3D12 NVOFA 已证废）----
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
                                    if (vx >= 4) ++nonzero;
                                    sumX += vx;
                                }
                            }
                            ctx0->Unmap(rb, 0);
                            execOk = nonzero >= total * 2 / 3;
                            execDetail = "flow nonzero " + std::to_string(nonzero) + "/"
                                       + std::to_string(total) + " sumX="
                                       + std::to_string(sumX) + " (~+8 expected)";
                        } else {
                            execDetail = "map failed";
                        }
                        rb->Release();
                    }
                }
            }
            add("nvof11_smoke_execute", execOk, execDetail);
            add("nvof11_flow_gpu_time", wallMs < 5.0,
                "execute+flush wall " + std::to_string(wallMs) + "ms");
            if (hA) of.unregisterResource(hA);
            if (hB) of.unregisterResource(hB);
            if (hFwd) of.unregisterResource(hFwd);
            if (hBwd) of.unregisterResource(hBwd);
            if (hCostF) of.unregisterResource(hCostF);
            if (hCostB) of.unregisterResource(hCostB);
            safeRelease(texA);
            safeRelease(texB);
            safeRelease(fwd);
            safeRelease(bwd);
            safeRelease(costF);
            safeRelease(costB);
        }
        of.destroy();
        ctx0->Release();
    }

'''
s = s[:start] + new2b + s[end:]

# 2) 段 3 重复注释行去重
s = s.replace(
    '    // ---- 3 overlay + passthrough present smoke ----\n'
    '    // ---- 3 overlay + passthrough present smoke ----',
    '    // ---- 3 overlay + passthrough present smoke ----')

# 3) 段 3 补 setReclaimFence（240 拍内槽回收真正闭环）
old3 = '''                engine.setRing(&ring);
                std::atomic<int64_t> lastPresent{0};
                engine.setLastPresentQpc(&lastPresent);
                protocol::Config cfg; // enabled=true 默认'''
new3 = '''                engine.setRing(&ring);
                ring.setReclaimFence(engine.presFenceHandle()); // 回收闭环（呈现围栏完成边）
                std::atomic<int64_t> lastPresent{0};
                engine.setLastPresentQpc(&lastPresent);
                protocol::Config cfg; // enabled=true 默认'''
assert s.count(old3) == 1
s = s.replace(old3, new3)

# 4) 插入 3.5 插帧活循环段（看门狗段之前）
anchor = '    // ---- \\u246c\\u770b\\u95e8\\u72d7'.replace('\\\\u', '\\u')  # placeholder, replaced below
anchorReal = '    // ---- ④看门狗：卡死隐藏 + 恢复重显 ----'
interp_section = '''    // ---- 3.5 插帧活循环：NVOFA(D3D11) + D3D12 合成 + D3D11 flip 呈现全链路 ----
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
        compose::ComposeEngine compI;
        ID3D12Device* d12I = nullptr;
        HANDLE fwdNtI[2] = {}, bwdNtI[2] = {};
        ID3D11Texture2D* fwdI[2] = {};
        ID3D11Texture2D* bwdI[2] = {};
        ID3D11Texture2D* costFI[2] = {};
        ID3D11Texture2D* costBI[2] = {};
        xs::flow11::NvOFGPUBufferHandle slotRegI[SlotRing::kSlots] = {};
        xs::flow11::NvOFGPUBufferHandle fwdRegI[2] = {}, bwdRegI[2] = {};
        xs::flow11::NvOFGPUBufferHandle cfRegI[2] = {}, cbRegI[2] = {};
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
            fdI.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
            D3D11_TEXTURE2D_DESC cdI = fdI;
            cdI.Format = DXGI_FORMAT_R8_UINT;
            cdI.MiscFlags = 0;
            for (int i = 0; i < 2 && pipelineI; ++i) {
                pipelineI = SUCCEEDED(device->CreateTexture2D(&fdI, nullptr, &fwdI[i]))
                         && SUCCEEDED(device->CreateTexture2D(&fdI, nullptr, &bwdI[i]))
                         && SUCCEEDED(device->CreateTexture2D(&cdI, nullptr, &costFI[i]))
                         && SUCCEEDED(device->CreateTexture2D(&cdI, nullptr, &costBI[i]));
                if (pipelineI) {
                    for (int k = 0; k < 2 && pipelineI; ++k) {
                        ID3D11Texture2D* texList[2] = {fwdI[i], bwdI[i]};
                        HANDLE* ntList[2] = {&fwdNtI[i], &bwdNtI[i]};
                        IDXGIResource1* r1 = nullptr;
                        pipelineI = SUCCEEDED(texList[k]->QueryInterface(IID_PPV_ARGS(&r1)));
                        if (pipelineI) {
                            r1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, ntList[k]);
                            pipelineI = *ntList[k] != nullptr;
                            r1->Release();
                        }
                    }
                }
            }
        }
        if (pipelineI) {
            IDXGIDevice* dxgiDev = nullptr;
            IDXGIAdapter* adapterOf = nullptr;
            pipelineI = SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dxgiDev)))
                     && SUCCEEDED(dxgiDev->GetAdapter(&adapterOf));
            if (pipelineI) {
                pipelineI = SUCCEEDED(D3D12CreateDevice(adapterOf, D3D_FEATURE_LEVEL_11_0,
                                                        IID_PPV_ARGS(&d12I)))
                         && compI.init(d12I, specI->width, specI->height);
                adapterOf->Release();
            }
            dxgiDev->Release();
        }
        if (pipelineI) {
            compI.bindSlotHandles(specI->texHandles);
            compI.bindFlowHandle(0, fwdNtI[0]);
            compI.bindFlowHandle(1, fwdNtI[1]);
            ID3D12Fence* capFI = nullptr;
            pipelineI = SUCCEEDED(d12I->OpenSharedHandle(specI->fenceHandle,
                                                          IID_PPV_ARGS(&capFI)));
            if (pipelineI) compI.bindCaptureFence(capFI);
        }
        if (pipelineI) {
            for (int sl = 0; sl < SlotRing::kSlots && pipelineI; ++sl) {
                pipelineI = ofI.registerResource(ring.slotTexture(sl), &slotRegI[sl]);
            }
            for (int i = 0; i < 2 && pipelineI; ++i) {
                pipelineI = ofI.registerResource(fwdI[i], &fwdRegI[i])
                         && ofI.registerResource(bwdI[i], &bwdRegI[i])
                         && ofI.registerResource(costFI[i], &cfRegI[i])
                         && ofI.registerResource(costBI[i], &cbRegI[i]);
            }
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
                        compose::ComposeEngine* comp;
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
                            q.capFenceVal = sv.fenceVal;
                            q.flowIdx = sv.pairIdx;
                            q.phi = 0.5f;
                        }
                    };
                    auto sFnI = [](void* ctx,
                                   const present::PresentEngineD3D11::InterpQuery& q)
                        -> uint64_t {
                        auto* c = static_cast<CtxI*>(ctx);
                        if (!c->ready->load(std::memory_order_acquire)) return 0;
                        c->comp->setCapFenceVal(q.capFenceVal);
                        return c->comp->submitFrame(q.prevSlot, q.curSlot, q.flowIdx, q.phi);
                    };
                    engineI.setComposeLink(compI.outTexHandle(), compI.fenceHandle(), qFnI,
                                           &cI, sFnI, &cI);

                    std::atomic<bool> stopI{false};
                    std::atomic<uint64_t> execOkI{0}, execFailI{0};
                    SlotRing::Ticket prevI{};
                    auto capBodyI = [&]() {
                        while (!stopI.load(std::memory_order_relaxed)) {
                            if (drainSource() > 0) {
                                const SlotRing::Ticket curI = ring.lastSubmittedTicket();
                                if (curI.slot >= 0 && prevI.slot >= 0) {
                                    const uint32_t pr = uint32_t(pairI.load()) ^ 1;
                                    xs::flow11::ExecuteInputParams inI{};
                                    inI.inputFrame = slotRegI[curI.slot];
                                    inI.referenceFrame = slotRegI[prevI.slot];
                                    inI.disableTemporalHints = 0;
                                    inI.numRois = 0;
                                    inI.roiData = nullptr;
                                    xs::flow11::ExecuteOutputParams outI{};
                                    outI.outputBuffer = fwdRegI[pr];
                                    outI.outputCostBuffer = cfRegI[pr];
                                    outI.bwdOutputBuffer = bwdRegI[pr];
                                    outI.bwdOutputCostBuffer = cbRegI[pr];
                                    outI.globalFlowBuffer = nullptr;
                                    int32_t stI = -1;
                                    std::string errI;
                                    if (ofI.execute(&inI, &outI, &stI, &errI)) {
                                        const uint64_t vI = ring.signalAfterFlow();
                                        stampI.publish(vI, prevI.generation, curI.generation,
                                                       uint32_t(prevI.slot),
                                                       uint32_t(curI.slot), int(pr));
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
                                }
                                if (prevI.slot >= 0) ring.ring().releaseRef(prevI, 0);
                                prevI = curI;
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

                    const uint64_t presents = countersI.presentFrames.load();
                    const uint64_t interps = engineI.interpFrames();
                    const double synthMs = compI.pollSynthGpuMs();
                    const double expect = engineI.refreshHz() * 5.0;
                    add("interp_present_alive", double(presents) > expect * 0.5,
                        "presentFrames=" + std::to_string(presents) + " expect~"
                            + std::to_string(uint64_t(expect)) + " hz="
                            + std::to_string(engineI.refreshHz()));
                    add("interp_exec_ok", execOkI.load() > 50 && execFailI.load() == 0,
                        "execOk=" + std::to_string(execOkI.load()) + " execFail="
                            + std::to_string(execFailI.load()));
                    add("interp_beats", interps > 50,
                        "interpFrames=" + std::to_string(interps) + " / presents="
                            + std::to_string(presents));
                    add("interp_synth_time", synthMs > 0.01 && synthMs < 5.0,
                        "synthGpuMs=" + std::to_string(synthMs)
                        + " captureSkip=" + std::to_string(countersI.captureSkip.load())
                        + " anomalies=" + std::to_string(ring.ring().anomalies()));
                } else {
                    add("interp_overlay", false, "present init failed");
                }
            }
        }
        // 清理（逆序注销）
        for (int sl = 0; sl < SlotRing::kSlots; ++sl) {
            if (slotRegI[sl]) ofI.unregisterResource(slotRegI[sl]);
        }
        for (int i = 0; i < 2; ++i) {
            if (fwdRegI[i]) ofI.unregisterResource(fwdRegI[i]);
            if (bwdRegI[i]) ofI.unregisterResource(bwdRegI[i]);
            if (cfRegI[i]) ofI.unregisterResource(cfRegI[i]);
            if (cbRegI[i]) ofI.unregisterResource(cbRegI[i]);
            if (fwdNtI[i]) CloseHandle(fwdNtI[i]);
            if (bwdNtI[i]) CloseHandle(bwdNtI[i]);
            safeRelease(fwdI[i]);
            safeRelease(bwdI[i]);
            safeRelease(costFI[i]);
            safeRelease(costBI[i]);
        }
        ofI.destroy();
        compI.destroy();
        safeRelease(d12I);
    }

'''
assert s.count(anchorReal) == 1
s = s.replace(anchorReal, interp_section + anchorReal)

io.open(p, 'w', encoding='utf-8', newline='').write(s)
print('hw_test patched: 2b D3D11 smoke + 3.5 interp live section')
