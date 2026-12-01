// [已退役 2026-11-27，架构偏差 #3：610.88 驱动 D3D12 CreateSharedHandle 对自家
//  DEFAULT 资源 E_INVALIDARG（与 flip 挂死、NVOFA 废同类 D3D12 路径问题）。合成层
//  改走 compose_d3d11.h（采集设备同设备 compute，零拷贝）。本文件保留供 M5 跨
//  适配器/正常驱动 revisit。]
// 呈现线程每拍调 submitFrame(phi)——CPU 提交即走（GPU 内 fence 等待排队）。
// 输入：槽纹理（D3D11 SHARED|NTHANDLE NT 句柄注入）+ 流纹理（NVOFA 输出句柄注入）
// 输出：outTex（SHARED|NTHANDLE）→ 呈现 D3D11 OpenSharedResource1 打开拷到 back buffer
#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>

#include <cstdint>
#include <cstring>
#include <string>

#include "../common/com.h"
#include "../common/log.h"

// synth 字节码由构建链生成（build/<cfg>/shaders/synth.h，-I 提供）
#include <shaders/synth.h>

namespace xs::compose {

class ComposeEngine {
public:
    ComposeEngine() = default;
    ~ComposeEngine() { destroy(); }
    ComposeEngine(const ComposeEngine&) = delete;
    ComposeEngine& operator=(const ComposeEngine&) = delete;

    bool init(ID3D12Device* dev, UINT w, UINT h)
    {
        dev_ = dev;
        w_ = w;
        h_ = h;

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(dev_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_)))) return false;
        if (FAILED(dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                IID_PPV_ARGS(&alloc_))))
            return false;
        if (FAILED(dev_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc_, nullptr,
                                           IID_PPV_ARGS(&list_))))
            return false;
        list_->Close();

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.NumDescriptors = 13; // 8 槽 SRV + 4 流 SRV（2 对×双向）+ 1 UAV（静态绑定，每帧零描述符写）
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap_)))) return false;
        inc_ = dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        cpu0_ = heap_->GetCPUDescriptorHandleForHeapStart();
        gpu0_ = heap_->GetGPUDescriptorHandleForHeapStart();

        {
            D3D12_DESCRIPTOR_RANGE srv{};
            srv.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            srv.NumDescriptors = 12;
            srv.BaseShaderRegister = 0;
            D3D12_DESCRIPTOR_RANGE uav{};
            uav.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            uav.NumDescriptors = 1;
            uav.BaseShaderRegister = 0;
            D3D12_ROOT_PARAMETER params[3]{};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[0].DescriptorTable.NumDescriptorRanges = 1;
            params[0].DescriptorTable.pDescriptorRanges = &srv;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable.NumDescriptorRanges = 1;
            params[1].DescriptorTable.pDescriptorRanges = &uav;
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[2].Constants.Num32BitValues = 8;
            params[2].Constants.ShaderRegister = 0;
            params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            D3D12_STATIC_SAMPLER_DESC samp{};
            samp.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
            samp.AddressU = samp.AddressV = samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            samp.MaxLOD = D3D12_FLOAT32_MAX;
            samp.ShaderRegister = 0;
            samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            D3D12_ROOT_SIGNATURE_DESC rd{};
            rd.NumParameters = 3;
            rd.pParameters = params;
            rd.NumStaticSamplers = 1;
            rd.pStaticSamplers = &samp;
            rd.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
            using SerializeFn = HRESULT(WINAPI*)(const D3D12_ROOT_SIGNATURE_DESC*,
                                                 D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**,
                                                 ID3DBlob**);
            const HMODULE d3d12 = GetModuleHandleW(L"d3d12.dll");
            const auto serialize = reinterpret_cast<SerializeFn>(
                reinterpret_cast<void*>(GetProcAddress(d3d12, "D3D12SerializeRootSignature")));
            ID3DBlob* blob = nullptr;
            ID3DBlob* err = nullptr;
            if (!serialize || FAILED(serialize(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err)))
                return false;
            if (FAILED(dev_->CreateRootSignature(0, blob->GetBufferPointer(),
                                                 blob->GetBufferSize(), IID_PPV_ARGS(&rs_))))
                return false;
        }

        {
            D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
            pd.pRootSignature = rs_;
            pd.CS.pShaderBytecode = xs::shaders::synth;
            pd.CS.BytecodeLength = xs::shaders::synth_len;
            if (FAILED(dev_->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso_)))) return false;
        }

        {
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_DEFAULT;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = w;
            d.Height = h;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                    | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
            if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                     D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                     IID_PPV_ARGS(&outTex_)))) {
                logLine("compose: outTex failed");
                return false;
            }
            // 610.88 实测：D3D12 CreateSharedHandle 拒 GENERIC_ALL（E_INVALIDARG）；
            // 标准 GENERIC_READ|GENERIC_WRITE 可过（D3D11 fence 共享不受影响，仍 GENERIC_ALL）。
            const HRESULT shr = dev_->CreateSharedHandle(outTex_, nullptr,
                                                          GENERIC_READ | GENERIC_WRITE,
                                                          nullptr, &outTexHandle_);
            if (FAILED(shr)) {
                logLine("compose: outTex shared handle failed hr=0x%08lX gle=%lu",
                        (unsigned long)shr, GetLastError());
                return false;
            }
            if (FAILED(dev_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_))))
                return false;
            const HRESULT fhr = dev_->CreateSharedHandle(fence_, nullptr,
                                                          GENERIC_READ | GENERIC_WRITE,
                                                          nullptr, &fenceHandle_);
            if (FAILED(fhr)) {
                logLine("compose: fence shared handle failed hr=0x%08lX", (unsigned long)fhr);
                return false;
            }
        }

        {
            D3D12_QUERY_HEAP_DESC qhd{};
            qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
            qhd.Count = 2;
            if (FAILED(dev_->CreateQueryHeap(&qhd, IID_PPV_ARGS(&qheap_)))) return false;
            D3D12_HEAP_PROPERTIES hp{};
            hp.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            d.Width = sizeof(uint64_t) * 2;
            d.Height = 1;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.Format = DXGI_FORMAT_UNKNOWN;
            d.SampleDesc.Count = 1;
            d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d,
                                                     D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                     IID_PPV_ARGS(&tsRead_))))
                return false;
        }

        {
            D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
            d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            D3D12_CPU_DESCRIPTOR_HANDLE cpuH = cpu0_;
            cpuH.ptr += SIZE_T(12) * inc_; // 索引 12 = UAV（0-11 为 SRV）
            dev_->CreateUnorderedAccessView(outTex_, nullptr, &d, cpuH);
        }
        return true;
    }

    void bindSlotHandles(HANDLE const* slotHandles)
    {
        for (int slot = 0; slot < 8; ++slot) {
            if (FAILED(dev_->OpenSharedHandle(slotHandles[slot],
                                              IID_PPV_ARGS(&slotTex12_[slot])))) {
                logLine("compose: OpenSharedHandle(slot %d) failed gle=%lu", slot,
                        GetLastError());
                return;
            }
            makeSrv(slotTex12_[slot], DXGI_FORMAT_B8G8R8A8_UNORM, UINT(slot)); // t0..t7
        }
        slotBound_ = true;
    }

    void bindFlowHandle(int i, HANDLE ntHandle)
    {
        if (FAILED(dev_->OpenSharedHandle(ntHandle, IID_PPV_ARGS(&flowTex12_[i])))) {
            logLine("compose: OpenSharedHandle(flow %d) failed gle=%lu", i, GetLastError());
            return;
        }
        makeSrv(flowTex12_[i], DXGI_FORMAT_R16G16_SINT, UINT(8 + i)); // t8..t11
        flowBound_[i] = true;
    }

    void bindCaptureFence(ID3D12Fence* capFence12) { capFence12_ = capFence12; }
    void setCapFenceVal(uint64_t v) { capFenceVal_ = v; }

    ID3D12Fence* fence() const { return fence_; }
    HANDLE outTexHandle() const { return outTexHandle_; }
    HANDLE fenceHandle() const { return fenceHandle_; }
    double lastSynthGpuMs() const { return lastSynthGpuMs_; }

    // 呈现线程每拍调用。prevSlot/curSlot 动态索引槽 SRV（root 常量），flowIdx 选
    // 本帧对的前后向流对（双缓冲）。返回本次 dispatch 将 signal 的合成 fence 值
    // （0 = 未提交；呈现侧 GPU 内等待该值后再拷 outTex——等旧值等于不等）。
    uint64_t submitFrame(int prevSlot, int curSlot, int flowIdx, float phi)
    {
        if (!slotBound_ || !flowBound_[0] || !flowBound_[1] || !flowBound_[2]
            || !flowBound_[3]) return 0;
        if (prevSlot < 0 || prevSlot > 7 || curSlot < 0 || curSlot > 7) return 0;
        alloc_->Reset();
        list_->Reset(alloc_, nullptr);
        ID3D12DescriptorHeap* heaps[] = {heap_};
        list_->SetDescriptorHeaps(1, heaps);
        list_->SetComputeRootSignature(rs_);
        list_->SetPipelineState(pso_); // 漏这行 = dispatch 全 no-op（D3D12 调试层抓过）
        list_->SetComputeRootDescriptorTable(0, gpuAt(0));
        list_->SetComputeRootDescriptorTable(1, gpuAt(10));
        const float consts[8] = {phi,   float(w_),          float(h_),          0.0f,
                                 float(prevSlot), float(curSlot), float(flowIdx & 3), 0.0f};
        list_->SetComputeRoot32BitConstants(2, 8, consts, 0);
        list_->EndQuery(qheap_, D3D12_QUERY_TYPE_TIMESTAMP, 0);
        list_->Dispatch(UINT((w_ + 7) / 8), UINT((h_ + 7) / 8), 1);
        D3D12_RESOURCE_BARRIER uavB{};
        uavB.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        list_->ResourceBarrier(1, &uavB);
        list_->EndQuery(qheap_, D3D12_QUERY_TYPE_TIMESTAMP, 1);
        list_->ResolveQueryData(qheap_, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, tsRead_, 0);
        list_->Close();
        if (capFence12_) queue_->Wait(capFence12_, capFenceVal_);
        queue_->ExecuteCommandLists(1, reinterpret_cast<ID3D12CommandList* const*>(&list_));
        queue_->Signal(fence_, ++fenceVal_);
        return fenceVal_;
    }

    double pollSynthGpuMs()
    {
        if (!tsRead_) return lastSynthGpuMs_;
        void* m = nullptr;
        D3D12_RANGE rr{};
        if (SUCCEEDED(tsRead_->Map(0, &rr, &m))) {
            uint64_t ts[2] = {};
            std::memcpy(ts, m, sizeof(ts));
            D3D12_RANGE none{};
            tsRead_->Unmap(0, &none);
            UINT64 freq = 1;
            queue_->GetTimestampFrequency(&freq);
            if (freq && ts[1] > ts[0]) lastSynthGpuMs_ = double(ts[1] - ts[0]) * 1000.0 / double(freq);
        }
        return lastSynthGpuMs_;
    }

    void destroy()
    {
        for (int i = 0; i < 8; ++i) safeRelease(slotTex12_[i]);
        for (int i = 0; i < 4; ++i) safeRelease(flowTex12_[i]);
        safeRelease(outTex_);
        safeRelease(fence_);
        safeRelease(qheap_);
        safeRelease(tsRead_);
        safeRelease(pso_);
        safeRelease(rs_);
        safeRelease(heap_);
        safeRelease(list_);
        safeRelease(alloc_);
        safeRelease(queue_);
        safeRelease(dev_);
        dev_ = nullptr;
    }

private:
    void makeSrv(ID3D12Resource* res, DXGI_FORMAT fmt, UINT slot)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = fmt;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE h = cpu0_;
        h.ptr += SIZE_T(slot) * inc_;
        dev_->CreateShaderResourceView(res, &d, h);
    }

    D3D12_GPU_DESCRIPTOR_HANDLE gpuAt(UINT i)
    {
        D3D12_GPU_DESCRIPTOR_HANDLE h = gpu0_;
        h.ptr += SIZE_T(i) * inc_;
        return h;
    }

    ID3D12Device* dev_ = nullptr;
    ID3D12CommandQueue* queue_ = nullptr;
    ID3D12CommandAllocator* alloc_ = nullptr;
    ID3D12GraphicsCommandList* list_ = nullptr;
    ID3D12DescriptorHeap* heap_ = nullptr;
    UINT inc_ = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu0_{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu0_{};
    ID3D12RootSignature* rs_ = nullptr;
    ID3D12PipelineState* pso_ = nullptr;
    ID3D12Resource* outTex_ = nullptr;
    HANDLE outTexHandle_ = nullptr;
    ID3D12Fence* fence_ = nullptr;
    HANDLE fenceHandle_ = nullptr;
    uint64_t fenceVal_ = 0;
    ID3D12Fence* capFence12_ = nullptr;
    uint64_t capFenceVal_ = 0;
    ID3D12QueryHeap* qheap_ = nullptr;
    ID3D12Resource* tsRead_ = nullptr;
    double lastSynthGpuMs_ = 0.0;
    ID3D12Resource* slotTex12_[8] = {};
    ID3D12Resource* flowTex12_[4] = {};
    bool slotBound_ = false;
    bool flowBound_[4] = {};
    UINT w_ = 0, h_ = 0;
};

} // namespace xs::compose
