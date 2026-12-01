// 合成引擎（M2b，架构偏差 #3）：D3D11 compute dispatch。
//
// 为什么不是 D3D12（610.88 驱动三处实测定论，2026-11-27 物理屏）：
//   1. D3D12 flip 呈现挂 GPU（0x887A002B，裸探针也挂）→ 偏差 #2，呈现转 D3D11
//   2. D3D12 NVOFA execute 恒 GENERIC → 偏差 #1，光流转 D3D11
//   3. D3D12 CreateSharedHandle 对自家 DEFAULT 资源 E_INVALIDARG（GENERIC_ALL 与
//      READ|WRITE 皆拒；mingw 头与官方头 vtable 一致已排除接口错位）→ 本件转 D3D11
//
// 与 D3D12 版相比的红利（合成落在采集设备上）：
//   - 槽纹理/流纹理同设备 SRV 直读，零拷贝、零共享句柄
//   - 同上下文 FIFO 命令流：present 线程的 dispatch 必然排在采集线程它所依赖的
//     execute 之后（印章发布先于 dispatch 入队调用）——跨队列 fence 等待整个消失
//   - outTex = D3D11 SHARED|NTHANDLE 纹理，呈现设备 OpenSharedResource1（与槽同款，久经考验）
//   - 完成边 = D3D11 共享 fence，呈现侧 OpenSharedFence 轮询（M1 同款）
//
// 每拍 submitFrame(prevSlot, curSlot, flowIdx, phi)：
//   CSSetShaderResources(8 槽 SRV + 4 流 SRV) → CSSetUnorderedAccessView →
//   Dispatch(ceil(w/8), ceil(h/8)) → timestamp 对 → Signal(fence, ++val)
// 返回 signal 的 fence 值；呈现侧 GPU 内 Wait 该值后拷 outTex。
#pragma once

#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>

#include <cstdint>
#include <string>

#include "../common/com.h"
#include "../common/log.h"
#include "gpu_timer.h"

// synth 字节码由构建链生成（build/<cfg>/shaders/synth.h，-I 提供；fxc cs_5_0 DXBC）
#include <shaders/synth.h>
// easu 字节码：AI 拍的上采样（合成输出替代路径，见 submitAiFrame）
#include <shaders/easu.h>

// mingw 头缺失的 D3D11 常量（与官方 d3d11.h 一致）
#ifndef D3D11_ASYNC_GETDATA_DONOTWAIT
#define D3D11_ASYNC_GETDATA_DONOTWAIT 0x1
#endif

namespace xs::compose {

class ComposeEngineD3D11 {
public:
    ComposeEngineD3D11() = default;
    ~ComposeEngineD3D11() { destroy(); }
    ComposeEngineD3D11(const ComposeEngineD3D11&) = delete;
    ComposeEngineD3D11& operator=(const ComposeEngineD3D11&) = delete;

    // device = 采集设备（同设备直读槽/流）。NT 句柄 outTexNt 供呈现设备打开。
    bool init(ID3D11Device* device, UINT w, UINT h, HANDLE* outTexNt, HANDLE* fenceNt)
    {
        device_ = device;
        w_ = w;
        h_ = h;

        // compute shader（DXBC 字节码来自构建链）
        {
            const HRESULT hr = device_->CreateComputeShader(xs::shaders::synth,
                                                             xs::shaders::synth_len, nullptr,
                                                             &cs_);
            if (FAILED(hr)) {
                logLine("compose11: CreateComputeShader failed hr=0x%08lX",
                        (unsigned long)hr);
                return false;
            }
        }

        // cbuffer b0：8 floats（gC/gC2）
        {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = 32;
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            const HRESULT hr = device_->CreateBuffer(&bd, nullptr, &cbuf_);
            if (FAILED(hr)) {
                logLine("compose11: cbuf create failed hr=0x%08lX", (unsigned long)hr);
                return false;
            }
        }

        // outTex：SHARED|NTHANDLE（呈现设备打开拷后备缓冲）
        {
            D3D11_TEXTURE2D_DESC d{};
            d.Width = w;
            d.Height = h;
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
            d.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
            const HRESULT hr = device_->CreateTexture2D(&d, nullptr, &outTex_);
            if (FAILED(hr)) {
                logLine("compose11: outTex create failed hr=0x%08lX", (unsigned long)hr);
                return false;
            }
            IDXGIResource1* r1 = nullptr;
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
        }

        // 采样器：显式双线性 + 钳位（合成取样的正确口径）。此前未绑定——靠运行时的
        // "空采样器 = 默认状态"兜底，调试层会报，且默认口径不是契约。
        {
            D3D11_SAMPLER_DESC sd{};
            sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
            sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.MaxAnisotropy = 1;
            sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
            sd.MaxLOD = 0.0f;
            const HRESULT hr = device_->CreateSamplerState(&sd, &sampler_);
            if (FAILED(hr)) {
                logLine("compose11: sampler create failed hr=0x%08lX", (unsigned long)hr);
                return false;
            }
        }

        // 合成 fence：共享（呈现侧 OpenSharedFence 轮询完成值）
        {
            ID3D11Device5* d5 = nullptr;
            if (FAILED(device_->QueryInterface(IID_PPV_ARGS(&d5)))) return false;
            const HRESULT hr = d5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_));
            d5->Release();
            if (FAILED(hr)) {
                logLine("compose11: fence create failed hr=0x%08lX", (unsigned long)hr);
                return false;
            }
            const HRESULT shr = fence_->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr,
                                                            fenceNt);
            if (FAILED(shr)) {
                logLine("compose11: fence share failed hr=0x%08lX", (unsigned long)shr);
                return false;
            }
        }
        if (!timer_.init(device_)) logLine("compose11: gpu timer init failed（遥测没有合成耗时）");
        return true;
    }

    // 采集设备直接 SRV（零拷贝；调用一次，线程无关——设备级对象创建）
    bool bindSlotTextures(ID3D11Texture2D* const* slots, int count)
    {
        for (int i = 0; i < count && i < 8; ++i) {
            if (!slots[i]) return false;
            if (!makeSrv(slots[i], DXGI_FORMAT_B8G8R8A8_UNORM, UINT(i))) return false; // t0..t7
        }
        slotBound_ = true;
        return true;
    }

    // gFlow[4] 布局：pair0(back, fwd), pair1(back, fwd)（着色器 S10.5 约定）
    bool bindFlowTextures(ID3D11Texture2D* const* flows, int count)
    {
        for (int i = 0; i < count && i < 4; ++i) {
            if (!flows[i]) return false;
            if (!makeSrv(flows[i], DXGI_FORMAT_R16G16_SINT, UINT(8 + i))) return false; // t8..t11
            flowBound_[i] = true;
        }
        return flowBound_[0] && flowBound_[1] && flowBound_[2] && flowBound_[3];
    }

    // 呈现线程调用。返回本次 dispatch 将 signal 的合成 fence 值（0 = 未提交）。
    // uiProtection = 界面保护强度 0..1（synth 着色器 gC2.w；静态像素直接显示 B）
    uint64_t submitFrame(int prevSlot, int curSlot, int flowIdx, float phi,
                         float uiProtection = 0.75f)
    {
        if (!slotBound_ || !flowBound_[0] || !flowBound_[1] || !flowBound_[2]
            || !flowBound_[3]) return 0;
        if (prevSlot < 0 || prevSlot > 7 || curSlot < 0 || curSlot > 7) return 0;
        ID3D11DeviceContext* ctx = nullptr;
        device_->GetImmediateContext(&ctx);

        ID3D11ShaderResourceView* srvs[12] = {};
        for (int i = 0; i < 8; ++i) srvs[i] = slotSrv_[i];
        for (int i = 0; i < 4; ++i) srvs[8 + i] = flowSrv_[i];
        ID3D11UnorderedAccessView* uav = outUav_;

        // GPU 耗时：预建的查询环，每 12 帧量一帧（gpu_timer.h）；-1 = 本帧不量
        const int ts = timer_.begin(ctx);

        ctx->CSSetShader(cs_, nullptr, 0);
        ctx->CSSetShaderResources(0, 12, srvs);
        ID3D11SamplerState* samp = sampler_;
        ctx->CSSetSamplers(0, 1, &samp);
        ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        {
            // cbuffer b0：8 floats = 2×float4（gC/gC2，与着色器布局逐字对齐）
            const float consts[8] = {phi,   float(w_),          float(h_),          0.0f,
                                     float(prevSlot), float(curSlot), float(flowIdx & 3),
                                     uiProtection};
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(cbuf_, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                std::memcpy(m.pData, consts, sizeof(consts));
                ctx->Unmap(cbuf_, 0);
            }
            ID3D11Buffer* cb = cbuf_;
            ctx->CSSetConstantBuffers(0, 1, &cb);
        }
        ctx->Dispatch(UINT((w_ + 7) / 8), UINT((h_ + 7) / 8), 1);
        ctx->CSSetShader(nullptr, nullptr, 0);
        ctx->CSSetShaderResources(0, 12, kNullSrvs);
        ID3D11UnorderedAccessView* nullUav = nullptr;
        ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);

        timer_.end(ctx, ts);

        // 完成边：signal 排在 dispatch 之后（同上下文 FIFO），呈现侧等该值
        ID3D11DeviceContext4* ctx4 = nullptr;
        ctx->QueryInterface(IID_PPV_ARGS(&ctx4));
        const uint64_t val = ++fenceVal_;
        if (ctx4) {
            ctx4->Signal(fence_, val);
            ctx4->Release();
        }
        // Flush：本上下文没有 Present，不冲则 dispatch 可能滞留在命令缓冲里，直到
        // 采集线程下一次提交才真正下发——呈现侧的 GPU 内等待被拖到下一帧。
        ctx->Flush();
        ctx->Release();
        return val;
    }

    // ---- AI 拍（R2：worker 推理结果经 UpdateSubresource 进 aiTex，EASU 上采样直写 outTex）----
    // aiW×aiH 固定工作尺寸（960×512，与 worker 的 plan 一致）；src 全尺寸在常量里给出。
    bool initAi(UINT aiW, UINT aiH)
    {
        // 管线尺寸重建会重复调用：先释放上一套（CS/常量缓冲/纹理）
        safeRelease(aiSrv_);
        safeRelease(aiTex_);
        safeRelease(aiCbuf_);
        safeRelease(csEasu_);
        aiReady_ = false;
        aiW_ = aiW;
        aiH_ = aiH;
        {
            const HRESULT hr = device_->CreateComputeShader(xs::shaders::easu,
                                                            xs::shaders::easu_len, nullptr,
                                                            &csEasu_);
            if (FAILED(hr)) {
                logLine("compose11: ai easu CS create failed hr=0x%08lX", (unsigned long)hr);
                return false;
            }
        }
        {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = 80; // easu 5×float4
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device_->CreateBuffer(&bd, nullptr, &aiCbuf_))) {
                logLine("compose11: ai cbuf create failed");
                return false;
            }
        }
        {
            D3D11_TEXTURE2D_DESC d{};
            d.Width = aiW;
            d.Height = aiH;
            d.MipLevels = 1;
            d.ArraySize = 1;
            d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(device_->CreateTexture2D(&d, nullptr, &aiTex_))) {
                logLine("compose11: aiTex create failed");
                return false;
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
            sd.Format = d.Format;
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = 1;
            if (FAILED(device_->CreateShaderResourceView(aiTex_, &sd, &aiSrv_))) {
                logLine("compose11: aiSrv create failed");
                return false;
            }
        }
        aiReady_ = true;
        return true;
    }

    // AI 拍提交：worker 结果（BGRA8 aiW×aiH，行紧排）→ aiTex → EASU → outUav。
    // 返回 signal 的 fence 值（0 = 拒绝，本拍退直通/着色器由调用侧决定）。
    // 调用侧 = 呈现线程（ctxSeq_ 持有中），与 submitFrame 同一上下文 FIFO。
    uint64_t submitAiFrame(const void* shmResult)
    {
        if (!aiReady_ || !outUav_) return 0;
        ID3D11DeviceContext* ctx = nullptr;
        device_->GetImmediateContext(&ctx);
        // worker 写完共享内存才发布（CPU 内存序），UpdateSubresource 直接吃指针
        ctx->UpdateSubresource(aiTex_, 0, nullptr, shmResult, aiW_ * 4, 0);
        {
            // EASU 常量 = 官方 FsrEasuCon 宿主版（vsr.h 同式，输入=aiTex，输出=outTex）
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(aiCbuf_, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                float* c = static_cast<float*>(m.pData);
                const float invX = 1.0f / float(aiW_), invY = 1.0f / float(aiH_);
                c[0] = float(aiW_) / float(w_);
                c[1] = float(aiH_) / float(h_);
                c[2] = 0.5f * float(aiW_) / float(w_) - 0.5f;
                c[3] = 0.5f * float(aiH_) / float(h_) - 0.5f;
                c[4] = invX;
                c[5] = invY;
                c[6] = invX;
                c[7] = -invY;
                c[8] = -invX;
                c[9] = 2.0f * invY;
                c[10] = invX;
                c[11] = 2.0f * invY;
                c[12] = 0.0f;
                c[13] = 4.0f * invY;
                c[14] = 0.0f;
                c[15] = 0.0f;
                c[16] = float(w_);
                c[17] = float(h_);
                c[18] = float(aiW_);
                c[19] = float(aiH_);
                ctx->Unmap(aiCbuf_, 0);
            }
        }
        ctx->CSSetShader(csEasu_, nullptr, 0);
        ID3D11Buffer* cb = aiCbuf_;
        ctx->CSSetConstantBuffers(0, 1, &cb);
        ctx->CSSetShaderResources(0, 1, &aiSrv_);
        ctx->CSSetUnorderedAccessViews(0, 1, &outUav_, nullptr);
        ctx->Dispatch(UINT((w_ + 7) / 8), UINT((h_ + 7) / 8), 1);
        ID3D11ShaderResourceView* nullSrv = nullptr;
        ID3D11UnorderedAccessView* nullUav = nullptr;
        ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
        ctx->CSSetShaderResources(0, 1, &nullSrv);
        ctx->CSSetShader(nullptr, nullptr, 0);

        // 完成边同 submitFrame（呈现侧等该值后拷 outTex）
        ID3D11DeviceContext4* ctx4 = nullptr;
        ctx->QueryInterface(IID_PPV_ARGS(&ctx4));
        const uint64_t val = ++fenceVal_;
        if (ctx4) {
            ctx4->Signal(fence_, val);
            ctx4->Release();
        }
        ctx->Flush();
        ctx->Release();
        return val;
    }

    bool aiReady() const { return aiReady_; }
    UINT aiW() const { return aiW_; }
    UINT aiH() const { return aiH_; }

    // 等合成围栏追平（拆引擎前调用；上限 maxMs）。返回是否追平。
    bool waitIdle(uint32_t maxMs) const
    {
        if (!fence_) return true;
        const ULONGLONG t0 = GetTickCount64();
        while (fence_->GetCompletedValue() < fenceVal_) {
            if (GetTickCount64() - t0 > maxMs) return false;
            Sleep(0);
        }
        return true;
    }

    void setTiming(bool on) { timer_.setEnabled(on); } // 实验键 gpuTiming

    // 采集线程调用（上下文归属线程）：上一批 dispatch 的 GPU 耗时（ms）；未就绪沿用上次值。
    // 以前是遥测线程持 ctxSeq_ 来读——和采集线程信箱投递里的 CopyResource（不持 ctxSeq_）撞同一个
    // immediate context（D3D11 的 immediate context 不是线程安全的）。
    double pollSynthGpuMs() { return timer_.pollMs(); }

    ID3D11Texture2D* outTex() const { return outTex_; }

    void destroy()
    {
        for (int i = 0; i < 8; ++i) safeRelease(slotSrv_[i]);
        for (int i = 0; i < 4; ++i) safeRelease(flowSrv_[i]);
        safeRelease(outUav_);
        safeRelease(outTex_);
        safeRelease(fence_);
        safeRelease(sampler_);
        safeRelease(cs_);
        safeRelease(cbuf_);
        safeRelease(aiSrv_);
        safeRelease(aiTex_);
        safeRelease(aiCbuf_);
        safeRelease(csEasu_);
        aiReady_ = false;
        timer_.destroy();
        device_ = nullptr;
    }

private:
    bool makeSrv(ID3D11Texture2D* tex, DXGI_FORMAT fmt, UINT slot)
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
    }

    ID3D11Device* device_ = nullptr;
    UINT w_ = 0, h_ = 0;
    ID3D11ComputeShader* cs_ = nullptr;
    ID3D11Buffer* cbuf_ = nullptr;
    ID3D11Texture2D* outTex_ = nullptr;
    ID3D11UnorderedAccessView* outUav_ = nullptr;
    ID3D11Fence* fence_ = nullptr;
    uint64_t fenceVal_ = 0;
    ID3D11SamplerState* sampler_ = nullptr;
    ID3D11ShaderResourceView* slotSrv_[8] = {};
    ID3D11ShaderResourceView* flowSrv_[4] = {};
    bool slotBound_ = false;
    bool flowBound_[4] = {};
    // AI 拍（R2）：结果纹理 + EASU 上采样（initAi 装配；submitAiFrame 用）
    UINT aiW_ = 0, aiH_ = 0;
    bool aiReady_ = false;
    ID3D11ComputeShader* csEasu_ = nullptr;
    ID3D11Buffer* aiCbuf_ = nullptr;
    ID3D11Texture2D* aiTex_ = nullptr;
    ID3D11ShaderResourceView* aiSrv_ = nullptr;
    present::GpuTimer timer_; // GPU 耗时（预建查询环，只在上下文归属线程用）
    static constexpr ID3D11ShaderResourceView* kNullSrvs[12] = {};
};

} // namespace xs::compose
