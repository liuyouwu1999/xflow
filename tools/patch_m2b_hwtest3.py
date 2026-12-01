# -*- coding: utf-8 -*-
# hw_test：3.5 段合成引擎 D3D12 -> D3D11（架构偏差 #3）
import io

p = 'engine/src/hw_test.h'
s = io.open(p, encoding='utf-8').read()

def rep(old, new, tag):
    global s
    assert s.count(old) == 1, 'anchor: ' + tag
    s = s.replace(old, new)

# 1) include
rep('#include "present/compose_d3d12.h"',
    '#include "present/compose_d3d11.h"',
    'include')

# 2) 3.5 段成员：D3D12 设备与 NT 句柄消失
rep('''        compose::ComposeEngine compI;
        ID3D12Device* d12I = nullptr;
        HANDLE backNtI[2] = {}, fwdNtI[2] = {};
        ID3D11Texture2D* backI[2] = {};
        ID3D11Texture2D* fwdI[2] = {};
        ID3D11Texture2D* costFI[2] = {};
        ID3D11Texture2D* costBI[2] = {};
        xs::flow11::NvOFGPUBufferHandle slotRegI[SlotRing::kSlots] = {};
        xs::flow11::NvOFGPUBufferHandle backRegI[2] = {}, fwdRegI[2] = {};
        xs::flow11::NvOFGPUBufferHandle cfRegI[2] = {}, cbRegI[2] = {};''',
'''        compose::ComposeEngineD3D11 compI;
        HANDLE compOutNtI = nullptr;
        HANDLE compFenceNtI = nullptr;
        ID3D11Texture2D* backI[2] = {};
        ID3D11Texture2D* fwdI[2] = {};
        ID3D11Texture2D* costFI[2] = {};
        ID3D11Texture2D* costBI[2] = {};
        xs::flow11::NvOFGPUBufferHandle slotRegI[SlotRing::kSlots] = {};
        xs::flow11::NvOFGPUBufferHandle backRegI[2] = {}, fwdRegI[2] = {};
        xs::flow11::NvOFGPUBufferHandle cfRegI[2] = {}, cbRegI[2] = {};''',
    'interp members')

# 3) 流纹理创建：去共享
rep('''            D3D11_TEXTURE2D_DESC fdI{};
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
'''            D3D11_TEXTURE2D_DESC fdI{};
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
            }''',
    'interp create')

# 4) D3D12 设备块 → 合成引擎落采集设备 + 同设备绑定
rep('''        if (pipelineI) {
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
            compI.bindFlowHandle(0, backNtI[0]);
            compI.bindFlowHandle(1, fwdNtI[0]);
            compI.bindFlowHandle(2, backNtI[1]);
            compI.bindFlowHandle(3, fwdNtI[1]);
            ID3D12Fence* capFI = nullptr;
            pipelineI = SUCCEEDED(d12I->OpenSharedHandle(specI->fenceHandle,
                                                          IID_PPV_ARGS(&capFI)));
            if (pipelineI) compI.bindCaptureFence(capFI);
        }''',
'''        if (pipelineI) {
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
        }''',
    'interp compose init')

# 5) compose link：句柄来自 init 出参
rep('''                    engineI.setComposeLink(compI.outTexHandle(), compI.fenceHandle(), qFnI,
                                           &cI, sFnI, &cI);''',
'''                    engineI.setComposeLink(compOutNtI, compFenceNtI, qFnI, &cI, sFnI, &cI);''',
    'interp link')

# 6) submit 回调：无 capFenceVal
rep('''                        auto* c = static_cast<CtxI*>(ctx);
                        if (!c->ready->load(std::memory_order_acquire)) return 0;
                        c->comp->setCapFenceVal(q.capFenceVal);
                        return c->comp->submitFrame(q.prevSlot, q.curSlot, q.flowIdx, q.phi);''',
'''                        auto* c = static_cast<CtxI*>(ctx);
                        if (!c->ready->load(std::memory_order_acquire)) return 0;
                        return c->comp->submitFrame(q.prevSlot, q.curSlot, q.flowIdx, q.phi);''',
    'interp submit fn')

# 7) 清理
rep('''        // 清理：destroy 隐式注销全部（显式 unregister 在 610.88 上崩——见 2b 注释）
        ofI.destroy();
        for (int i = 0; i < 2; ++i) {
            if (backNtI[i]) CloseHandle(backNtI[i]);
            if (fwdNtI[i]) CloseHandle(fwdNtI[i]);
            safeRelease(backI[i]);
            safeRelease(fwdI[i]);
            safeRelease(costFI[i]);
            safeRelease(costBI[i]);
        }
        compI.destroy();
        safeRelease(d12I);''',
'''        // 清理：destroy 隐式注销全部（显式 unregister 在 610.88 上崩——见 2b 注释）
        ofI.destroy();
        for (int i = 0; i < 2; ++i) {
            safeRelease(backI[i]);
            safeRelease(fwdI[i]);
            safeRelease(costFI[i]);
            safeRelease(costBI[i]);
        }
        compI.destroy();
        if (compOutNtI) CloseHandle(compOutNtI);
        if (compFenceNtI) CloseHandle(compFenceNtI);''',
    'interp cleanup')

io.open(p, 'w', encoding='utf-8', newline='').write(s)
print('hw_test -> compose_d3d11 done')
