# -*- coding: utf-8 -*-
# hw-test 加 NVOFA 冒烟段：会话创建/注册/执行/矢量合理性 + flowGpu 墙钟
import io

p = 'engine/src/hw_test.h'
s = io.open(p, encoding='utf-8').read()

# 1) includes
old = '#include "capture/dda.h"'
assert s.count(old) == 1, 'inc1'
s = s.replace(old, '#include "capture/dda.h"\n#include "flow/session.h"')

old = """#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>"""
assert s.count(old) == 1, 'inc2'
s = s.replace(old, """#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_2.h>""")

# 2) 冒烟段：插在 ③覆盖层 段之前
smoke = '''    // ---- 2b NVOFA smoke (pure compute, display-independent) ----
    {
        ID3D12Device* d12 = nullptr;
        HRESULT hrD = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12));
        if (FAILED(hrD)) {
            add("nvof_smoke", false, "D3D12 device failed");
        } else {
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            ID3D12CommandQueue* q = nullptr;
            ID3D12CommandAllocator* al = nullptr;
            ID3D12GraphicsCommandList* cl = nullptr;
            const bool plumbing = SUCCEEDED(d12->CreateCommandQueue(&qd, IID_PPV_ARGS(&q)))
                && SUCCEEDED(d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                         IID_PPV_ARGS(&al)))
                && SUCCEEDED(d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al,
                                                    nullptr, IID_PPV_ARGS(&cl)));
            if (!plumbing) {
                add("nvof_smoke", false, "queue/alloc/list failed");
            } else {
                const UINT W = 256, H = 256;
                D3D12_HEAP_PROPERTIES upHp{};
                upHp.Type = D3D12_HEAP_TYPE_UPLOAD;
                ID3D12Resource* upA = nullptr;
                ID3D12Resource* upB = nullptr;
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = SIZE_T(W) * H * 4;
                bd.Height = 1;
                bd.DepthOrArraySize = 1;
                bd.MipLevels = 1;
                bd.Format = DXGI_FORMAT_UNKNOWN;
                bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                d12->CreateCommittedResource(&upHp, D3D12_HEAP_FLAG_NONE, &bd,
                                             D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                             IID_PPV_ARGS(&upA));
                d12->CreateCommittedResource(&upHp, D3D12_HEAP_FLAG_NONE, &bd,
                                             D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                             IID_PPV_ARGS(&upB));
                uint8_t* mA = nullptr;
                uint8_t* mB = nullptr;
                D3D12_RANGE zr{};
                upA->Map(0, &zr, reinterpret_cast<void**>(&mA));
                upB->Map(0, &zr, reinterpret_cast<void**>(&mB));
                for (UINT y = 0; y < H; ++y) {
                    for (UINT x = 0; x < W; ++x) {
                        uint8_t* pa = mA + (SIZE_T(y) * W + x) * 4;
                        uint8_t* pb = mB + (SIZE_T(y) * W + x) * 4;
                        const bool c = ((x / 32) + (y / 32)) % 2 == 0;
                        const uint8_t v = c ? 200 : 30;
                        pa[0] = pa[1] = pa[2] = v;
                        pa[3] = 255;
                        const int bx = (int(x) - 8 + int(W)) % int(W);
                        const bool cb = ((bx / 32) + (y / 32)) % 2 == 0;
                        const uint8_t vb = cb ? 200 : 30;
                        pb[0] = pb[1] = pb[2] = vb;
                        pb[3] = 255;
                    }
                }
                upA->Unmap(0, nullptr);
                upB->Unmap(0, nullptr);

                ID3D12Resource* texA = nullptr;
                ID3D12Resource* texB = nullptr;
                D3D12_HEAP_PROPERTIES defHp{};
                defHp.Type = D3D12_HEAP_TYPE_DEFAULT;
                D3D12_RESOURCE_DESC td{};
                td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                td.Width = W;
                td.Height = H;
                td.DepthOrArraySize = 1;
                td.MipLevels = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                td.SampleDesc.Count = 1;
                d12->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &td,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&texA));
                d12->CreateCommittedResource(&defHp, D3D12_HEAP_FLAG_NONE, &td,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&texB));
                ID3D12Resource* flowOut = nullptr;
                ID3D12Resource* flowOutBwd = nullptr;
                ID3D12Resource* costOut = nullptr;
                D3D12_HEAP_PROPERTIES rdHp{};
                rdHp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC obd = bd;
                obd.Width = SIZE_T(W / 4) * H * 4;
                d12->CreateCommittedResource(&rdHp, D3D12_HEAP_FLAG_NONE, &obd,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&flowOut));
                d12->CreateCommittedResource(&rdHp, D3D12_HEAP_FLAG_NONE, &obd,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&flowOutBwd));
                D3D12_RESOURCE_DESC cbd = bd;
                cbd.Width = SIZE_T(W / 4) * H;
                d12->CreateCommittedResource(&rdHp, D3D12_HEAP_FLAG_NONE, &cbd,
                                             D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&costOut));

                list->Close();
                al->Reset();
                cl->Reset(al, nullptr);
                auto cp = [&](ID3D12Resource* tex, ID3D12Resource* up) {
                    D3D12_TEXTURE_COPY_LOCATION dst{};
                    dst.pResource = tex;
                    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    dst.SubresourceIndex = 0;
                    D3D12_TEXTURE_COPY_LOCATION src{};
                    src.pResource = up;
                    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    src.PlacedFootprint.Footprint.Width = W;
                    src.PlacedFootprint.Footprint.Height = H;
                    src.PlacedFootprint.Footprint.Depth = 1;
                    src.PlacedFootprint.Footprint.RowPitch = W * 4;
                    src.PlacedFootprint.Footprint.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                    cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                };
                cp(texA, upA);
                cp(texB, upB);
                D3D12_RESOURCE_BARRIER tb[2] = {};
                tb[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                tb[0].Transition.pResource = texA;
                tb[0].Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                tb[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                tb[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                tb[1] = tb[0];
                tb[1].Transition.pResource = texB;
                cl->ResourceBarrier(2, tb);
                cl->Close();
                ID3D12CommandList* clv = cl;
                q->ExecuteCommandLists(1, &clv);

                ID3D12Fence* fence = nullptr;
                d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
                HANDLE fEv = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                UINT64 fVal = 0;
                auto flush = [&]() {
                    q->Signal(fence, ++fVal);
                    fence->SetEventOnCompletion(fVal, fEv);
                    WaitForSingleObject(fEv, 5000);
                };
                flush();

                flow::OpticalFlowSession of;
                std::string reason;
                const bool sOk = of.init(d12, W, H, reason);
                add("nvof_smoke_init", sOk,
                    sOk ? ("api=" + std::to_string(of.caps().apiVersion)
                          + " maxWH=" + std::to_string(of.caps().widthMax) + "x"
                          + std::to_string(of.caps().heightMax))
                        : reason);

                NvOFGPUBufferHandle hA = nullptr, hB = nullptr, hFlow = nullptr,
                                    hFlowBwd = nullptr, hCost = nullptr;
                bool regOk = false;
                if (sOk) {
                    nvof::FencePoint wpt{fence, fVal};
                    nvof::FencePoint spt{fence, fVal + 1};
                    regOk = of.registerResource(texA, wpt, spt, &hA)
                         && of.registerResource(texB, wpt, spt, &hB)
                         && of.registerResource(flowOut, wpt, spt, &hFlow)
                         && of.registerResource(flowOutBwd, wpt, spt, &hFlowBwd)
                         && of.registerResource(costOut, wpt, spt, &hCost);
                    if (regOk) {
                        fence->SetEventOnCompletion(fVal + 1, fEv);
                        WaitForSingleObject(fEv, 5000);
                    }
                }
                add("nvof_smoke_register", regOk, regOk ? "5 resources" : "register failed");

                if (regOk) {
                    nvof::ExecuteInputParamsD3D12 in{};
                    in.inputFrame = hA;
                    in.referenceFrame = hB;
                    in.disableTemporalHints = 1;
                    in.numRois = 0;
                    in.roiData = nullptr;
                    in.numFencePoints = 0;
                    in.fencePoint = nullptr;
                    nvof::ExecuteOutputParamsD3D12 out{};
                    out.outputBuffer = hFlow;
                    out.outputCostBuffer = hCost;
                    out.bwdOutputBuffer = hFlowBwd;
                    out.bwdOutputCostBuffer = nullptr;
                    out.globalFlowBuffer = nullptr;
                    out.fencePoint = nullptr;
                    const int64_t t0 = Qpc::now();
                    const bool exOk = of.execute(&in, &out);
                    flush();
                    const double wallMs = Qpc::deltaMs(t0, Qpc::now());
                    if (!exOk) {
                        add("nvof_smoke_execute", false, "execute failed");
                    } else {
                        void* fm = nullptr;
                        D3D12_RANGE rr{};
                        int nonzero = 0;
                        int total = 0;
                        if (SUCCEEDED(flowOut->Map(0, &rr, &fm))) {
                            const auto* vec = static_cast<const int16_t*>(fm);
                            for (int gx = 4; gx < 12; ++gx) {
                                const int idx = (128 * (W / 4) + gx) * 2;
                                const int16_t vx = vec[idx];
                                ++total;
                                if (vx != 0) ++nonzero;
                            }
                            D3D12_RANGE none{};
                            flowOut->Unmap(0, &none);
                        }
                        char detail[128];
                        std::snprintf(detail, sizeof(detail),
                                      "wallMs=%.2f moving-region nonzero %d/%d (expect~2)",
                                      wallMs, nonzero, total);
                        add("nvof_smoke_execute", nonzero >= 4, detail);
                        add("nvof_flow_gpu_time", wallMs < 5.0,
                            "execute->fence wall clock (incl. submit overhead)");
                    }
                }

                if (hA) of.unregisterResource(hA);
                if (hB) of.unregisterResource(hB);
                if (hFlow) of.unregisterResource(hFlow);
                if (hFlowBwd) of.unregisterResource(hFlowBwd);
                if (hCost) of.unregisterResource(hCost);
                of.destroy();
                safeRelease(costOut);
                safeRelease(flowOutBwd);
                safeRelease(flowOut);
                safeRelease(texB);
                safeRelease(texA);
                safeRelease(upB);
                safeRelease(upA);
                safeRelease(fence);
                CloseHandle(fEv);
                safeRelease(cl);
                safeRelease(al);
                safeRelease(q);
            }
            safeRelease(d12);
        }
    }

    // ---- 3 overlay + passthrough present smoke ----'''
old_anchor = '    // ---- ③覆盖层 + 直通呈现烟雾 ----'
assert s.count(old_anchor) == 1, 'smoke anchor'
s = s.replace(old_anchor, smoke)

io.open(p, 'w', encoding='utf-8', newline='').write(s)
print('nvof smoke applied')
