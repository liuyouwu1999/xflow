// SDR→HDR 反色调映射 pass（HDR-M1）。算法与曲线约定见 shaders/hdr.hlsl；呈现侧的
// 能力检测/交换链格式切换在 PresentEngineD3D11（hdrDesktopOn_/hdrActive_）。
// src（BGRA8 sRGB 中间帧）→ dst（R10G10B10A2 PQ 后备缓冲）。呈现线程独占本对象。
#pragma once

#include <windows.h>
#include <d3d11.h>

#include <cstdint>

#include "../common/com.h"
#include "../common/log.h"

// hdr 字节码由构建链生成（fxc cs_5_0 DXBC）
#include <shaders/hdr.h>

namespace xs::present {

// 呈现曲线常数（与 shaders/hdr.hlsl 默认一致；M2 可做成滑条）
static constexpr float kHdrPeakNits = 600.0f;
static constexpr float kHdrDiffuseWhiteNits = 203.0f;
static constexpr float kHdrKnee = 0.8f;

class HdrPass {
public:
    HdrPass() = default;
    ~HdrPass() { destroy(); }
    HdrPass(const HdrPass&) = delete;
    HdrPass& operator=(const HdrPass&) = delete;

    bool init(ID3D11Device* device)
    {
        device_ = device;
        const HRESULT hr = device_->CreateComputeShader(xs::shaders::hdr, xs::shaders::hdr_len,
                                                        nullptr, &cs_);
        if (FAILED(hr)) {
            logLine("hdr: CS create failed hr=0x%08lX", (unsigned long)hr);
            return false;
        }
        D3D11_BUFFER_DESC bd{};
        bd.ByteWidth = 16;
        bd.Usage = D3D11_USAGE_DYNAMIC;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device_->CreateBuffer(&bd, nullptr, &cbuf_))) {
            logLine("hdr: cbuf create failed");
            return false;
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

    void ensureTemp(UINT w, UINT h)
    {
        if (!device_) return; // 未 init 时绝不下探（2026-12-09：空 device_ CreateTexture2D 崩溃）
        if (tmp_ && w == w_ && h == h_) return;
        releaseTemps();
        D3D11_TEXTURE2D_DESC d{};
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; // 锐化输出仍是 SDR 中间帧
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        d.Width = w;
        d.Height = h;
        if (FAILED(device_->CreateTexture2D(&d, nullptr, &tmp_))) {
            logLine("hdr: temp create failed");
            return;
        }
        // PQ 中间纹理：后备缓冲没有 UAV 绑定位（CreateUAV E_INVALIDARG，rcas.h 同款实测
        // 结论；2026-12-09 直接写后备缓冲导致 convert 每帧失败、整链 present=0）——
        // 先写自有 R10 纹理再 CopyResource 回后备缓冲（rcas 的 temp+回拷方案）。
        D3D11_TEXTURE2D_DESC p{};
        p.MipLevels = 1;
        p.ArraySize = 1;
        p.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
        p.SampleDesc.Count = 1;
        p.Usage = D3D11_USAGE_DEFAULT;
        p.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        p.Width = w;
        p.Height = h;
        if (FAILED(device_->CreateTexture2D(&p, nullptr, &pq_))) {
            logLine("hdr: pq temp create failed");
            return;
        }
        D3D11_UNORDERED_ACCESS_VIEW_DESC pud{};
        pud.Format = p.Format;
        pud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        pud.Texture2D.MipSlice = 0;
        if (FAILED(device_->CreateUnorderedAccessView(pq_, &pud, &pqUav_))) {
            logLine("hdr: pq uav create failed");
            return;
        }
        w_ = w;
        h_ = h;
    }

    ID3D11Texture2D* temp() { return tmp_; }

    // src（BGRA8 sRGB）→ dst（R10G10B10A2 PQ 后备缓冲）。srvFor 缓存 keyed by src 指针；
    // PQ 写进自有 pq_（后备缓冲无 UAV 绑定位），再整帧拷给 dst。
    bool convert(ID3D11DeviceContext* ctx, ID3D11Texture2D* src, ID3D11Texture2D* dst)
    {
        if (!ready() || !src || !dst || !pq_ || !pqUav_) return false;
        D3D11_TEXTURE2D_DESC dd{};
        dst->GetDesc(&dd);
        ID3D11ShaderResourceView* srv = srvFor(src, dd.Format != DXGI_FORMAT_UNKNOWN ? dd.Format : DXGI_FORMAT_R10G10B10A2_UNORM);
        if (!srv) return false;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx->Map(cbuf_, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            float* c = static_cast<float*>(m.pData);
            c[0] = kHdrPeakNits;
            c[1] = kHdrDiffuseWhiteNits;
            c[2] = kHdrKnee;
            c[3] = 1.0f;
            ctx->Unmap(cbuf_, 0);
        }
        ID3D11Buffer* cb = cbuf_;
        ctx->CSSetShader(cs_, nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, &cb);
        ctx->CSSetShaderResources(0, 1, &srv);
        ID3D11UnorderedAccessView* uav = pqUav_;
        ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        ctx->Dispatch((dd.Width + 7) / 8, (dd.Height + 7) / 8, 1);
        ID3D11UnorderedAccessView* nullUav = nullptr;
        ID3D11ShaderResourceView* nullSrv = nullptr;
        ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
        ctx->CSSetShaderResources(0, 1, &nullSrv);
        ctx->CSSetShader(nullptr, nullptr, 0);
        ctx->CopyResource(dst, pq_); // PQ 中间帧 → 后备缓冲（无 UAV 绑定位，只能拷）
        return true;
    }

private:
    static constexpr int kSrcCache = 4;
    void releaseTemps()
    {
        safeRelease(pqUav_);
        safeRelease(pq_);
        safeRelease(tmp_);
        w_ = h_ = 0;
    }

    ID3D11ShaderResourceView* srvFor(ID3D11Texture2D* src, DXGI_FORMAT fmt)
    {
        (void)fmt; // src 恒 BGRA8；占位参数防将来格式变化时忘改
        int freeSlot = -1;
        for (int i = 0; i < kSrcCache; ++i) {
            if (srvSrc_[i] == src) return srv_[i];
            if (!srvSrc_[i] && freeSlot < 0) freeSlot = i;
        }
        if (freeSlot < 0) freeSlot = 0;
        safeRelease(srv_[freeSlot]);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MipLevels = 1;
        if (FAILED(device_->CreateShaderResourceView(src, &sd, &srv_[freeSlot]))) {
            logLine("hdr: src srv create failed");
            srvSrc_[freeSlot] = nullptr;
            return nullptr;
        }
        srvSrc_[freeSlot] = src;
        return srv_[freeSlot];
    }

    ID3D11Device* device_ = nullptr;
    ID3D11ComputeShader* cs_ = nullptr;
    ID3D11Buffer* cbuf_ = nullptr;
    ID3D11Texture2D* tmp_ = nullptr; // HDR 模式下锐化的落点（SDR 中间帧）
    ID3D11Texture2D* pq_ = nullptr; // PQ 中间帧（后备缓冲无 UAV 绑定位，先写这里再拷）
    ID3D11UnorderedAccessView* pqUav_ = nullptr;
    UINT w_ = 0, h_ = 0;
    ID3D11Texture2D* srvSrc_[kSrcCache] = {};
    ID3D11ShaderResourceView* srv_[kSrcCache] = {};
};

} // namespace xs::present
