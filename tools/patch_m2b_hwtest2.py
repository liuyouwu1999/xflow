# -*- coding: utf-8 -*-
# hw_test：2b 冒烟 S10.5 判读 + 3.5 段 4 纹理拓扑（back/fwd x 2 pair）
import io

p = 'engine/src/hw_test.h'
s = io.open(p, encoding='utf-8').read()

def rep(old, new, tag):
    assert s.count(old) == 1, 'anchor: ' + tag
    return s.replace(old, new)

# ---- 2b 冒烟期望修正：S10.5 定点（-8px = -256 raw），判读 |vx|>=96 ----
s = rep('''                            const auto* vec = static_cast<const int16_t*>(rm.pData);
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
                                       + std::to_string(sumX) + " (~+8 expected)";''',
'''                            const auto* vec = static_cast<const int16_t*>(rm.pData);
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
                                       + std::to_string(sumX / 32.0) + "px (~-8, S10.5)";''',
'smoke expectations')

s = rep('''            add("nvof11_flow_gpu_time", wallMs < 5.0,
                "execute+flush wall " + std::to_string(wallMs) + "ms");''',
'''            add("nvof11_flow_gpu_time", wallMs < 20.0,
                "execute+flush wall " + std::to_string(wallMs)
                + "ms (first shot incl. driver warm-up)");''',
'wall threshold')

# ---- 3.5 段：2 纹理拓扑 -> 4 纹理 ----
s = rep('''        compose::ComposeEngine compI;
        ID3D12Device* d12I = nullptr;
        HANDLE fwdNtI[2] = {}, bwdNtI[2] = {};
        ID3D11Texture2D* fwdI[2] = {};
        ID3D11Texture2D* bwdI[2] = {};
        ID3D11Texture2D* costFI[2] = {};
        ID3D11Texture2D* costBI[2] = {};
        xs::flow11::NvOFGPUBufferHandle slotRegI[SlotRing::kSlots] = {};
        xs::flow11::NvOFGPUBufferHandle fwdRegI[2] = {}, bwdRegI[2] = {};
        xs::flow11::NvOFGPUBufferHandle cfRegI[2] = {}, cbRegI[2] = {};''',
'''        compose::ComposeEngine compI;
        ID3D12Device* d12I = nullptr;
        HANDLE backNtI[2] = {}, fwdNtI[2] = {};
        ID3D11Texture2D* backI[2] = {};
        ID3D11Texture2D* fwdI[2] = {};
        ID3D11Texture2D* costFI[2] = {};
        ID3D11Texture2D* costBI[2] = {};
        xs::flow11::NvOFGPUBufferHandle slotRegI[SlotRing::kSlots] = {};
        xs::flow11::NvOFGPUBufferHandle backRegI[2] = {}, fwdRegI[2] = {};
        xs::flow11::NvOFGPUBufferHandle cfRegI[2] = {}, cbRegI[2] = {};''',
'interp members')

s = rep('''            for (int i = 0; i < 2 && pipelineI; ++i) {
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
            }''',
'''            for (int i = 0; i < 2 && pipelineI; ++i) {
                pipelineI = SUCCEEDED(device->CreateTexture2D(&fdI, nullptr, &backI[i]))
                         && SUCCEEDED(device->CreateTexture2D(&fdI, nullptr, &fwdI[i]))
                         && SUCCEEDED(device->CreateTexture2D(&cdI, nullptr, &costFI[i]))
                         && SUCCEEDED(device->CreateTexture2D(&cdI, nullptr, &costBI[i]));
                if (pipelineI) {
                    for (int k = 0; k < 2 && pipelineI; ++k) {
                        ID3D11Texture2D* texList[2] = {backI[i], fwdI[i]};
                        HANDLE* ntList[2] = {&backNtI[i], &fwdNtI[i]};
                        IDXGIResource1* r1 = nullptr;
                        pipelineI = SUCCEEDED(texList[k]->QueryInterface(IID_PPV_ARGS(&r1)));
                        if (pipelineI) {
                            r1->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, ntList[k]);
                            pipelineI = *ntList[k] != nullptr;
                            r1->Release();
                        }
                    }
                }
            }''',
'interp create')

s = rep('''            compI.bindSlotHandles(specI->texHandles);
            compI.bindFlowHandle(0, fwdNtI[0]);
            compI.bindFlowHandle(1, fwdNtI[1]);''',
'''            compI.bindSlotHandles(specI->texHandles);
            compI.bindFlowHandle(0, backNtI[0]);
            compI.bindFlowHandle(1, fwdNtI[0]);
            compI.bindFlowHandle(2, backNtI[1]);
            compI.bindFlowHandle(3, fwdNtI[1]);''',
'interp bind')

s = rep('''            for (int i = 0; i < 2 && pipelineI; ++i) {
                pipelineI = ofI.registerResource(fwdI[i], &fwdRegI[i])
                         && ofI.registerResource(bwdI[i], &bwdRegI[i])
                         && ofI.registerResource(costFI[i], &cfRegI[i])
                         && ofI.registerResource(costBI[i], &cbRegI[i]);
            }''',
'''            for (int i = 0; i < 2 && pipelineI; ++i) {
                pipelineI = ofI.registerResource(backI[i], &backRegI[i])
                         && ofI.registerResource(fwdI[i], &fwdRegI[i])
                         && ofI.registerResource(costFI[i], &cfRegI[i])
                         && ofI.registerResource(costBI[i], &cbRegI[i]);
            }''',
'interp register')

s = rep('''                                    xs::flow11::ExecuteOutputParams outI{};
                                    outI.outputBuffer = fwdRegI[pr];
                                    outI.outputCostBuffer = cfRegI[pr];
                                    outI.bwdOutputBuffer = bwdRegI[pr];
                                    outI.bwdOutputCostBuffer = cbRegI[pr];
                                    outI.globalFlowBuffer = nullptr;''',
'''                                    xs::flow11::ExecuteOutputParams outI{};
                                    outI.outputBuffer = backRegI[pr];
                                    outI.outputCostBuffer = cfRegI[pr];
                                    outI.bwdOutputBuffer = fwdRegI[pr];
                                    outI.bwdOutputCostBuffer = cbRegI[pr];
                                    outI.globalFlowBuffer = nullptr;''',
'interp execute')

s = rep('''                                        stampI.publish(vI, prevI.generation, curI.generation,
                                                       uint32_t(prevI.slot),
                                                       uint32_t(curI.slot), int(pr));''',
'''                                        stampI.publish(vI, prevI.generation, curI.generation,
                                                       uint32_t(prevI.slot),
                                                       uint32_t(curI.slot), int(pr * 2));''',
'interp stamp')

s = rep('''        for (int i = 0; i < 2; ++i) {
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
        }''',
'''        for (int i = 0; i < 2; ++i) {
            if (backRegI[i]) ofI.unregisterResource(backRegI[i]);
            if (fwdRegI[i]) ofI.unregisterResource(fwdRegI[i]);
            if (cfRegI[i]) ofI.unregisterResource(cfRegI[i]);
            if (cbRegI[i]) ofI.unregisterResource(cbRegI[i]);
            if (backNtI[i]) CloseHandle(backNtI[i]);
            if (fwdNtI[i]) CloseHandle(fwdNtI[i]);
            safeRelease(backI[i]);
            safeRelease(fwdI[i]);
            safeRelease(costFI[i]);
            safeRelease(costBI[i]);
        }''',
'interp cleanup')

io.open(p, 'w', encoding='utf-8', newline='').write(s)
print('hw_test 4-texture topology + S10.5 expectations done')
