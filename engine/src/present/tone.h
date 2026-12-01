// 影调增强 pass（E6）：对比 S 曲线 + 饱和度 + 高光拉伸。视频级观感调整，默认关。
// 算法与声明见 shaders/tone.hlsl；档位在宿主侧（config toneLevel 0=关 1..3=轻/中/强）。
// 结构镜像 VsrPass：src（任意尺寸 BGRA8）→ temp（同尺寸）→ 返回 temp 给调用侧
// （再走 RCAS 拷后备缓冲）。本 pass 的 temp 在下一次 apply 前有效；呈现线程独占本对象。
// 预算：1080p 一遍读+写 ≈ 0.3~0.4ms（144Hz 拍内可承受）。
#pragma once

#include <windows.h>
#include <d3d11.h>

#include <cstdint>

#include "../common/com.h"
#include "../common/log.h"

// tone 字节码由构建链生成（fxc cs_5_0 DXBC）
#include <shaders/tone.h>

namespace xs::present {

class TonePass {
public:
    TonePass() = default;
    ~TonePass() { destroy(); }
    TonePass(const TonePass&) = delete;
    TonePass& operator=(const TonePass&) = delete;

    bool init(ID3D11Device* device)
    {
        device_ = device;
        const HRESULT hr = device_->CreateComputeShader(xs::shaders::tone,
                                                        xs::shaders::tone_len, nullptr,
                                                        &cs_);
        if (FAILED(hr)) {
            logLine("tone: CS create failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = 16; // float4 gC
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device_->CreateBuffer(&bd, nullptr, &cbuf_))) {
                logLine("tone: cbuf create failed");
                return false;
            }
        }
        return true;
    }

    void destroy()
    {
        safeRelease(cs_);
        safeRelease(cbuf_);
        releaseTemps();
        for (int i = 0; i < kSrcCache; ++i) {
            safeRelease(srv_[i]);
            srvSrc_[i] = nullptr;
        }
        device_ = nullptr;
    }

    bool ready() const { return cs_ && cbuf_; }

    // src → 影调 → 同尺寸输出（调用侧当帧使用）。level 0 = 原样返回 src（零开销）。
    // 档位 → 常量（轻/中/强；对比、饱和、高光——调过头会塑料感，档位随用户校准）。
    ID3D11Texture2D* apply(ID3D11DeviceContext* ctx, ID3D11Texture2D* src, int level)
    {
        static const float kPresets[4][3] = {
            {0.0f, 0.0f, 0.0f},   // 关（不进 dispatch）
            {0.16f, 0.09f, 0.10f}, // 轻
            {0.30f, 0.18f, 0.22f}, // 中
            {0.44f, 0.28f, 0.36f}, // 强
        };
        if (!ready() || !src || level < 1 || level > 3) return src;
        return applyRaw(ctx, src, kPresets[level][0], kPresets[level][1], kPresets[level][2]);
    }

    // 直接喂常量（tone_test.cpp 逐项锁死着色器性质用；生产路径走 apply(level)）
    ID3D11Texture2D* applyRaw(ID3D11DeviceContext* ctx, ID3D11Texture2D* src, float contrast,
                              float sat, float highlight, float enable = 1.0f)
    {
        if (!ready() || !src) return src;
        D3D11_TEXTURE2D_DESC sd{};
        src->GetDesc(&sd);
        if (!ensureTemps(sd.Width, sd.Height, sd.Format)) return src;
        ID3D11ShaderResourceView* srv = srvFor(src, sd.Format);
        if (!srv) return src;

        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx->Map(cbuf_, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            float* c = static_cast<float*>(m.pData);
            c[0] = contrast;
            c[1] = sat;
            c[2] = enable;
            c[3] = highlight;
            ctx->Unmap(cbuf_, 0);
        }
        ID3D11Buffer* cb = cbuf_;
        ctx->CSSetShader(cs_, nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, &cb);
        ctx->CSSetShaderResources(0, 1, &srv);
        ctx->CSSetUnorderedAccessViews(0, 1, &tempUav_, nullptr);
        ctx->Dispatch((sd.Width + 7) / 8, (sd.Height + 7) / 8, 1);
        ID3D11UnorderedAccessView* nullUav = nullptr;
        ID3D11ShaderResourceView* nullSrv = nullptr;
        ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
        ctx->CSSetShaderResources(0, 1, &nullSrv);
        ctx->CSSetShader(nullptr, nullptr, 0);
        return temp_;
    }

private:
    static constexpr int kSrcCache = 4;
    bool ensureTemps(UINT w, UINT h, DXGI_FORMAT fmt)
    {
        if (temp_ && w == w_ && h == h_ && fmt == fmt_) return true;
        releaseTemps();
        D3D11_TEXTURE2D_DESC d{};
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = fmt;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
        d.Width = w;
        d.Height = h;
        if (FAILED(device_->CreateTexture2D(&d, nullptr, &temp_))) {
            logLine("tone: temp create failed");
            return false;
        }
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = fmt;
        ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        ud.Texture2D.MipSlice = 0;
        if (FAILED(device_->CreateUnorderedAccessView(temp_, &ud, &tempUav_))) {
            logLine("tone: temp uav create failed");
            releaseTemps();
            return false;
        }
        w_ = w;
        h_ = h;
        fmt_ = fmt;
        return true;
    }

    void releaseTemps()
    {
        safeRelease(tempUav_);
        safeRelease(temp_);
        w_ = h_ = 0;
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
            logLine("tone: src srv create failed");
            srvSrc_[freeSlot] = nullptr;
            return nullptr;
        }
        srvSrc_[freeSlot] = src;
        return srv_[freeSlot];
    }

    ID3D11Device* device_ = nullptr;
    ID3D11ComputeShader* cs_ = nullptr;
    ID3D11Buffer* cbuf_ = nullptr;
    ID3D11Texture2D* temp_ = nullptr;
    ID3D11UnorderedAccessView* tempUav_ = nullptr;
    UINT w_ = 0, h_ = 0;
    DXGI_FORMAT fmt_ = DXGI_FORMAT_UNKNOWN;
    ID3D11Texture2D* srvSrc_[kSrcCache] = {};
    ID3D11ShaderResourceView* srv_[kSrcCache] = {};
};

} // namespace xs::present
