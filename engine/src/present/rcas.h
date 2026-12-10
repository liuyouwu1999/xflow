// RCAS 呈现端宿主（E3 锐化）：
//   引擎自身 1:1（合成输出/直通槽 → 后备缓冲），不缩放——FSR1 里 RCAS 本来就是
//   EASU 之后的独立锐化 pass，我们的分辨率不变所以只有 RCAS。
//   算法移植自 AMD 官方开源（MIT）：
//     https://github.com/GPUOpen-Effects/FidelityFX-FSR ffx-fsr/ffx_fsr1.h v1.20210629
//     Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
//     MIT 许可证全文见仓库 THIRD_PARTY_NOTICES.md；着色器侧同款声明见 shaders/rcas.hlsl。
//   整合方式：把"拷贝进后备缓冲"的 CopyResource 换成 RCAS dispatch + 一次回拷
//   （读源 SRV → 写同尺寸 temp UAV → CopyResource(temp→后备缓冲)）。SRV/UAV 按资源
//   实际格式建（BGRA 槽 / RGBA 合成输出），字节序全程一致，红蓝不换位。
//   注：D3D11 后备缓冲资源没有 UAV 绑定位（CreateUAV 实测 E_INVALIDARG）——这是
//   实测结论不是猜测；temp+回拷是标准替代（比像素着色器方案少动构建链）。
//   序号条码在 RCAS 之后、Present 之前盖章（stampMarker_），不受锐化影响。
#pragma once

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cstdint>

#include "../common/com.h"
#include "../common/log.h"
#include "gpu_timer.h"

// rcas 字节码由构建链生成（build/<cfg>/shaders/rcas.h，-I 提供；fxc cs_5_0 DXBC）
#include <shaders/rcas.h>

// mingw 头缺失的 D3D11 常量（与 compose_d3d11.h 同款）
#ifndef D3D11_ASYNC_GETDATA_DONOTWAIT
#define D3D11_ASYNC_GETDATA_DONOTWAIT 0x1
#endif

namespace xs::present {

class RcasPass {
public:
    RcasPass() = default;
    ~RcasPass() { destroy(); }
    RcasPass(const RcasPass&) = delete;
    RcasPass& operator=(const RcasPass&) = delete;

    // backBuffer = flip 交换链后备缓冲（最终写入目标）。尺寸取自它的描述。
    bool init(ID3D11Device* device, ID3D11Texture2D* backBuffer)
    {
        device_ = device;
        D3D11_TEXTURE2D_DESC bd{};
        backBuffer->GetDesc(&bd);
        w_ = bd.Width;
        h_ = bd.Height;

        if (FAILED(device_->CreateComputeShader(xs::shaders::rcas, xs::shaders::rcas_len,
                                                nullptr, &cs_))) {
            logLine("rcas: CreateComputeShader failed");
            return false;
        }
        {
            D3D11_BUFFER_DESC cb{};
            cb.ByteWidth = 16;
            cb.Usage = D3D11_USAGE_DYNAMIC;
            cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device_->CreateBuffer(&cb, nullptr, &cbuf_))) {
                logLine("rcas: cbuf create failed");
                return false;
            }
        }
        {
            // temp = 与后备缓冲同尺寸的可写中间纹理（后备缓冲无 UAV 绑定位，
            // 实测 E_INVALIDARG——见文件头注）。
            // 格式恒为 BGRA8：锐化的落点恒为 SDR 中间帧——SDR 模式 = 后备缓冲
            // （BGRA8），HDR 模式 = hdr_.temp()（BGRA8，锐化在 PQ 转换之前）。
            // 此前继承后备缓冲描述的格式：HDR 时 init 拿到 R10 描述 → temp_ = R10，
            // 而回拷目标是 BGRA8——跨 typeless 组 CopyResource 非法，锐化结果永远
            // 到不了 PQ 链路，黑屏/冻结且零报错（审阅 P1，2026-12-10）。
            D3D11_TEXTURE2D_DESC td = bd;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            td.MiscFlags = 0;
            if (FAILED(device_->CreateTexture2D(&td, nullptr, &temp_))) {
                logLine("rcas: temp texture create failed（锐化停用）");
                return false;
            }
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = td.Format;
            ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
            ud.Texture2D.MipSlice = 0;
            if (FAILED(device_->CreateUnorderedAccessView(temp_, &ud, &uavOut_))) {
                logLine("rcas: temp UAV create failed（锐化停用）");
                return false;
            }
        }
        if (!timer_.init(device_)) logLine("rcas: gpu timer init failed（遥测没有锐化耗时）");
        return true;
    }

    void destroy()
    {
        safeRelease(cs_);
        safeRelease(cbuf_);
        safeRelease(uavOut_);
        safeRelease(temp_);
        for (int i = 0; i < kSrvCache; ++i) {
            safeRelease(srv_[i]);
            if (srvSrc_[i]) srvSrc_[i]->Release();
            srvSrc_[i] = nullptr;
        }
        timer_.destroy();
        device_ = nullptr;
    }

    bool ready() const { return cs_ && cbuf_ && uavOut_; }
    void setTiming(bool on) { timer_.setEnabled(on); } // 实验键 gpuTiming
    // 只锐化亮度（默认开）：4:2:0 串流里彩色边缘的色度渗漏不会被锐化成红/绿振铃。见 rcas.hlsl 尾部。
    void setLumaOnly(bool on) { lumaOnly_.store(on, std::memory_order_relaxed); }

    // 把 src 锐化后写入后备缓冲（src 已被调用侧用 fence 等到完成）。
    // strengthStops = 配置 sharpenStrength（0..2，直接当 RCAS stops 用）。
    void apply(ID3D11DeviceContext* ctx, ID3D11Texture2D* src, ID3D11Texture2D* backBuffer,
               float strengthStops)
    {
        if (!ready() || !src) return;
        ID3D11ShaderResourceView* srv = srvFor(src);
        if (!srv) return;
        {
            D3D11_MAPPED_SUBRESOURCE mp{};
            if (SUCCEEDED(ctx->Map(cbuf_, 0, D3D11_MAP_WRITE_DISCARD, 0, &mp))) {
                // 官方 FsrRcasCon：stops → 线性 = exp2(-stops)（0 = 最锐）
                const float stops = strengthStops > 0.0f ? strengthStops : 0.0f;
                float* c = static_cast<float*>(mp.pData);
                c[0] = exp2f(-stops);
                c[1] = float(w_);
                c[2] = float(h_);
                c[3] = lumaOnly_.load(std::memory_order_relaxed) ? 1.0f : 0.0f; // 只锐化亮度
                ctx->Unmap(cbuf_, 0);
            }
        }
        // GPU 耗时：预建的查询环，每 12 帧量一帧（gpu_timer.h）；-1 = 本帧不量
        const int ts = timer_.begin(ctx);
        ID3D11UnorderedAccessView* uav = uavOut_;
        ctx->CSSetShader(cs_, nullptr, 0);
        ID3D11Buffer* cb = cbuf_;
        ctx->CSSetConstantBuffers(0, 1, &cb);
        ctx->CSSetShaderResources(0, 1, &srv);
        ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        ctx->Dispatch(UINT(w_ + 7) / 8, UINT(h_ + 7) / 8, 1);
        ctx->CSSetShader(nullptr, nullptr, 0);
        // 解绑（UAV/SRV 不带绑定进下一段命令流）
        ID3D11UnorderedAccessView* nullUav = nullptr;
        ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
        ID3D11ShaderResourceView* nullSrv = nullptr;
        ctx->CSSetShaderResources(0, 1, &nullSrv);
        if (backBuffer) ctx->CopyResource(backBuffer, temp_); // temp → 后备缓冲
        timer_.end(ctx, ts);
    }

    // 呈现线程调用（上下文归属线程）：上一批 dispatch 的 GPU 耗时（ms）；未就绪沿用上次值。
    // 以前是遥测线程直接调——那是在呈现线程正用着的 immediate context 上跨线程调 GetData。
    double pollGpuMs() { return timer_.pollMs(); }

private:
    static constexpr int kSrvCache = 12; // 8 张槽纹理 + 合成输出 + 余量

    // SRV 缓存：按源纹理缓存视图（持源纹理的引用——地址不会被别的纹理复用），满了轮转替换。
    // 视图按资源实际格式建（BGRA 槽 / RGBA 合成输出），字节序全程一致。
    ID3D11ShaderResourceView* srvFor(ID3D11Texture2D* src)
    {
        for (int i = 0; i < kSrvCache; ++i) {
            if (srvSrc_[i] == src && srv_[i]) return srv_[i];
        }
        const int i = int(srvNext_++ % UINT(kSrvCache));
        safeRelease(srv_[i]);
        if (srvSrc_[i]) srvSrc_[i]->Release();
        srvSrc_[i] = nullptr;
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = DXGI_FORMAT_UNKNOWN; // 未知 = 按资源自己的格式
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipLevels = 1;
        if (FAILED(device_->CreateShaderResourceView(src, &d, &srv_[i]))) return nullptr;
        src->AddRef();
        srvSrc_[i] = src;
        return srv_[i];
    }

    ID3D11Device* device_ = nullptr; // 不 AddRef：与呈现引擎同生命周期
    UINT w_ = 0, h_ = 0;
    ID3D11ComputeShader* cs_ = nullptr;
    ID3D11Buffer* cbuf_ = nullptr;
    ID3D11UnorderedAccessView* uavOut_ = nullptr;
    ID3D11Texture2D* temp_ = nullptr;
    ID3D11Texture2D* srvSrc_[kSrvCache] = {};
    ID3D11ShaderResourceView* srv_[kSrvCache] = {};
    UINT srvNext_ = 0;
    GpuTimer timer_; // GPU 耗时（预建查询环，只在呈现线程用）
    std::atomic<bool> lumaOnly_{true};
};

} // namespace xs::present
