// VSR 重建实验 pass（E5，spatial-only）：src(整窗分辨率) → 双线性降到 vsrScale%
// → FSR1 EASU 边缘自适应重建回原尺寸 → 返回整尺寸纹理给调用侧（再走 RCAS/拷贝）。
//
// 定位（诚实声明，也写进设计文档）：这不是"低分辨率流变高分"。采集的内容已经
// 被浏览器双线性放大过一遍；本 pass 做的是「轻微降采样 → 边缘自适应重建」，
// 实验性对冲双线性糊。EASU 是纯空间单帧算法，无时域累积、无运动矢量
// 依赖，时域降级判决不适用于它。
// 默认关（vsrScale=100）；效果要和驱动层 RTX Video 对照实测。
//
// EASU 算法移植自 AMD 官方开源（MIT）：
//   https://github.com/GPUOpen-Effects/FidelityFX-FSR ffx-fsr/ffx_fsr1.h v1.20210629
//   Copyright (c) 2021 Advanced Micro Devices, Inc. All rights reserved.
//   常量计算 = 官方 FsrEasuCon 的宿主版（同一公式，float 直存不再走 asuint）。
//   许可证全文见仓库 THIRD_PARTY_NOTICES.md；着色器侧声明见 shaders/easu.hlsl。
#pragma once

#include <windows.h>
#include <d3d11.h>

#include <cstdint>

#include "../common/com.h"
#include "../common/log.h"

// down/easu 字节码由构建链生成（fxc cs_5_0 DXBC）
#include <shaders/down.h>
#include <shaders/easu.h>

namespace xs::present {

class VsrPass {
public:
    VsrPass() = default;
    ~VsrPass() { destroy(); }
    VsrPass(const VsrPass&) = delete;
    VsrPass& operator=(const VsrPass&) = delete;

    bool init(ID3D11Device* device)
    {
        device_ = device;
        {
            const HRESULT hr = device_->CreateComputeShader(xs::shaders::down,
                                                            xs::shaders::down_len, nullptr,
                                                            &csDown_);
            const HRESULT hr2 = device_->CreateComputeShader(xs::shaders::easu,
                                                             xs::shaders::easu_len, nullptr,
                                                             &csEasu_);
            if (FAILED(hr) || FAILED(hr2)) {
                logLine("vsr: CS create failed hr=0x%08lX/0x%08lX",
                        (unsigned long)(hr), (unsigned long)(hr2));
                return false;
            }
        }
        {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = 80; // 2×float4（down）+ 5×float4（easu）
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device_->CreateBuffer(&bd, nullptr, &cbuf_))) {
                logLine("vsr: cbuf create failed");
                return false;
            }
        }
        {
            D3D11_SAMPLER_DESC sd{};
            sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
            sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
            sd.MaxLOD = D3D11_FLOAT32_MAX;
            if (FAILED(device_->CreateSamplerState(&sd, &sampler_))) {
                logLine("vsr: sampler create failed");
                return false;
            }
        }
        return true;
    }

    void destroy()
    {
        safeRelease(csDown_);
        safeRelease(csEasu_);
        safeRelease(cbuf_);
        safeRelease(sampler_);
        releaseTemps();
        for (int i = 0; i < kSrcCache; ++i) {
            safeRelease(srv_[i]);
            srvSrc_[i] = nullptr;
        }
        device_ = nullptr;
    }

    bool ready() const { return csDown_ && csEasu_ && cbuf_ && sampler_; }

    // src（任意尺寸）→ 降到 scale%（50..95）→ EASU 回 src 原尺寸。返回整尺寸输出
    // 纹理（调用侧当帧使用；本 pass 的 temp 在下一次 apply 前有效）。
    // 尺寸/比例变化时重建 temp（呈现线程独占本对象，无并发）。
    ID3D11Texture2D* apply(ID3D11DeviceContext* ctx, ID3D11Texture2D* src, int scalePercent)
    {
        if (!ready() || !src || scalePercent >= 100 || scalePercent < 50) return src;
        D3D11_TEXTURE2D_DESC sd{};
        src->GetDesc(&sd);
        const UINT sw = sd.Width, sh = sd.Height;
        const UINT ww = std::max<UINT>(16, sw * UINT(scalePercent) / 100);
        const UINT wh = std::max<UINT>(16, sh * UINT(scalePercent) / 100);
        if (!ensureTemps(ww, wh, sw, sh, sd.Format)) return src;
        ID3D11ShaderResourceView* srv = srvFor(src, sd.Format);
        if (!srv) return src;

        // 1) 双线性降采样 src → small
        //    常量 = {ww, wh, sw, sh}（down.hlsl gC）
        {
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(cbuf_, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                float* c = static_cast<float*>(m.pData);
                c[0] = float(ww);
                c[1] = float(wh);
                c[2] = float(sw);
                c[3] = float(sh);
                ctx->Unmap(cbuf_, 0);
            }
        }
        ID3D11UnorderedAccessView* uav = smallUav_;
        ctx->CSSetShader(csDown_, nullptr, 0);
        ID3D11Buffer* cb = cbuf_;
        ctx->CSSetConstantBuffers(0, 1, &cb);
        ctx->CSSetShaderResources(0, 1, &srv);
        ID3D11SamplerState* samp = sampler_;
        ctx->CSSetSamplers(0, 1, &samp);
        ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        ctx->Dispatch((ww + 7) / 8, (wh + 7) / 8, 1);
        unbindCs(ctx);

        // 2) EASU small → full（官方 FsrEasuCon 宿主版常量）
        {
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(cbuf_, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                float* c = static_cast<float*>(m.pData); // gCon0..3 + gC，共 20 floats
                const float invX = 1.0f / float(ww), invY = 1.0f / float(wh);
                c[0] = float(ww) / float(sw); // con0.x: inVpX/outX
                c[1] = float(wh) / float(sh); // con0.y: inVpY/outY
                c[2] = 0.5f * float(ww) / float(sw) - 0.5f; // con0.z
                c[3] = 0.5f * float(wh) / float(sh) - 0.5f; // con0.w
                c[4] = invX; // con1.xy: 1/inputSize
                c[5] = invY;
                c[6] = invX; // con1.zw: 首个 gather4 偏移 (+1,-1)
                c[7] = -invY;
                c[8] = -invX; // con2.xy: (-1,+2)
                c[9] = 2.0f * invY;
                c[10] = invX; // con2.zw: (+1,+2)
                c[11] = 2.0f * invY;
                c[12] = 0.0f; // con3.xy: (0,+4)
                c[13] = 4.0f * invY;
                c[14] = 0.0f;
                c[15] = 0.0f;
                c[16] = float(sw); // gC.xy: 输出尺寸
                c[17] = float(sh);
                c[18] = float(ww); // gC.zw: 输入尺寸（Load clamp 用）
                c[19] = float(wh);
                ctx->Unmap(cbuf_, 0);
            }
        }
        uav = fullUav_;
        ID3D11ShaderResourceView* smallSrv = smallSrv_;
        ctx->CSSetShader(csEasu_, nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, &cb);
        ctx->CSSetShaderResources(0, 1, &smallSrv);
        ctx->CSSetSamplers(0, 1, &samp);
        ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        ctx->Dispatch((sw + 7) / 8, (sh + 7) / 8, 1);
        unbindCs(ctx);
        return full_;
    }

private:
    static constexpr int kSrcCache = 4;
    static void unbindCs(ID3D11DeviceContext* ctx)
    {
        ID3D11UnorderedAccessView* nullUav = nullptr;
        ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
        ID3D11ShaderResourceView* nullSrv = nullptr;
        ctx->CSSetShaderResources(0, 1, &nullSrv);
        ctx->CSSetShader(nullptr, nullptr, 0);
    }

    bool ensureTemps(UINT ww, UINT wh, UINT sw, UINT sh, DXGI_FORMAT fmt)
    {
        if (small_ && full_ && ww == smallW_ && wh == smallH_ && sw == fullW_ && sh == fullH_
            && fmt == fmt_) return true;
        releaseTemps();
        D3D11_TEXTURE2D_DESC d{};
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = fmt;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        d.Width = ww;
        d.Height = wh;
        if (FAILED(device_->CreateTexture2D(&d, nullptr, &small_))) {
            logLine("vsr: small temp create failed");
            return false;
        }
        d.Width = sw;
        d.Height = sh;
        if (FAILED(device_->CreateTexture2D(&d, nullptr, &full_))) {
            logLine("vsr: full temp create failed");
            releaseTemps();
            return false;
        }
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = fmt;
        ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        ud.Texture2D.MipSlice = 0;
        D3D11_SHADER_RESOURCE_VIEW_DESC srd{};
        srd.Format = fmt;
        srd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srd.Texture2D.MipLevels = 1;
        if (FAILED(device_->CreateUnorderedAccessView(small_, &ud, &smallUav_))
            || FAILED(device_->CreateUnorderedAccessView(full_, &ud, &fullUav_))
            || FAILED(device_->CreateShaderResourceView(small_, &srd, &smallSrv_))) {
            logLine("vsr: temp views create failed");
            releaseTemps();
            return false;
        }
        smallW_ = ww;
        smallH_ = wh;
        fullW_ = sw;
        fullH_ = sh;
        fmt_ = fmt;
        return true;
    }

    void releaseTemps()
    {
        safeRelease(smallSrv_);
        safeRelease(smallUav_);
        safeRelease(fullUav_);
        safeRelease(small_);
        safeRelease(full_);
        smallW_ = smallH_ = fullW_ = fullH_ = 0;
    }

    ID3D11ShaderResourceView* srvFor(ID3D11Texture2D* src, DXGI_FORMAT fmt)
    {
        int freeSlot = -1;
        for (int i = 0; i < kSrcCache; ++i) {
            if (srvSrc_[i] == src) return srv_[i];
            if (!srvSrc_[i] && freeSlot < 0) freeSlot = i;
        }
        if (freeSlot < 0) freeSlot = 0;
        safeRelease(srv_[freeSlot]);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = fmt;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(device_->CreateShaderResourceView(src, &sd, &srv_[freeSlot]))) {
            logLine("vsr: src srv create failed");
            srvSrc_[freeSlot] = nullptr;
            return nullptr;
        }
        srvSrc_[freeSlot] = src;
        return srv_[freeSlot];
    }

    ID3D11Device* device_ = nullptr;
    ID3D11ComputeShader* csDown_ = nullptr;
    ID3D11ComputeShader* csEasu_ = nullptr;
    ID3D11Buffer* cbuf_ = nullptr;
    ID3D11SamplerState* sampler_ = nullptr;
    ID3D11Texture2D* small_ = nullptr;
    ID3D11Texture2D* full_ = nullptr;
    ID3D11UnorderedAccessView* smallUav_ = nullptr;
    ID3D11UnorderedAccessView* fullUav_ = nullptr;
    ID3D11ShaderResourceView* smallSrv_ = nullptr;
    UINT smallW_ = 0, smallH_ = 0, fullW_ = 0, fullH_ = 0;
    DXGI_FORMAT fmt_ = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D* srvSrc_[kSrcCache] = {};
    ID3D11ShaderResourceView* srv_[kSrcCache] = {};
};

} // namespace xs::present
