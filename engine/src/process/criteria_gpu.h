// 判据 GPU 测量 pass（M3.2）：每帧对一次 compute dispatch，产出 FrameStats
// 充分统计量（18 words），CPU 侧换算后喂 criteria.h 状态机（附录 B）。
//
// 与活循环的协同（偏差 #3 后全部在采集设备 immediate context 上）：
//   NVOFA execute → 判据 dispatch（读槽/流/cost，同上下文 FIFO 保证数据就绪）
//   → signalAfterFlow（signal 排在两者之后 = 覆盖两者完成边）→ 异步 readback
// 回读环 4 槽，每槽自带帧对元数据（时间戳/槽位/代际）——结果回带到谁头上由 GPU
// 侧记录决定，不再靠 CPU 侧 FIFO 对账（旧 2 槽乒乓：本拍写、下拍读另一槽，GPU 一慢
// 结果就被覆盖丢失，且 FIFO 与结果错位——复现台 10 秒只送达 2 包判据）。
// pollStats 从旧到新扫描全部在途槽，取最新的就绪结果；Map 全程 DONOTWAIT，
// 绝不阻塞采集线程（M2a 教训 16 条）。
#pragma once

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

#include "../common/com.h"
#include "../common/log.h"

// criteria 字节码由构建链生成（build/<cfg>/shaders/criteria.h）
#include <shaders/criteria.h>

// mingw 头缺失的 D3D11 常量（与官方 d3d11.h 一致）
#ifndef D3D11_MAP_DO_NOT_WAIT
#define D3D11_MAP_DO_NOT_WAIT 0x100000
#endif

namespace xs::criteria {

class CriteriaEngine {
public:
    CriteriaEngine() = default;
    ~CriteriaEngine() { destroy(); }
    CriteriaEngine(const CriteriaEngine&) = delete;
    CriteriaEngine& operator=(const CriteriaEngine&) = delete;

    static constexpr int kWords = 18;

    // 一个判据结果所属的帧对（dispatchPair 传入，pollStats 原样带回）
    struct SlotMeta {
        int64_t tA = 0, tB = 0; // 帧对时间（调用方时钟域）
        uint32_t prevSlot = 0, curSlot = 0;
        uint64_t prevGen = 0, curGen = 0;
    };

    bool init(ID3D11Device* device, uint32_t fullW, uint32_t fullH, uint32_t gridW,
              uint32_t gridH, uint8_t costHighThreshold, std::string& reason,
              float strongTileDiff = 0.048f)
    {
        device_ = device;
        fullW_ = fullW;
        fullH_ = fullH;
        gridW_ = gridW;
        gridH_ = gridH;
        costHigh_ = costHighThreshold;
        strongDiffQ20_ = uint32_t(strongTileDiff * 1048576.0f); // q4.20（审阅 P2-6 接线）

        {
            const HRESULT hr = device_->CreateComputeShader(
                xs::shaders::criteria, xs::shaders::criteria_len, nullptr, &cs_);
            if (FAILED(hr)) {
                reason = "criteria CS create failed";
                return false;
            }
        }
        // cbuffer（8 floats 容量，实际用 2×uint4）
        {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = 32;
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device_->CreateBuffer(&bd, nullptr, &cb_))) {
                reason = "criteria cbuf create failed";
                return false;
            }
        }
        // 输出 UAV buffer（DEFAULT 堆）
        {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = UINT(kWords * 4);
            bd.Usage = D3D11_USAGE_DEFAULT;
            bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
            bd.StructureByteStride = 4;
            if (FAILED(device_->CreateBuffer(&bd, nullptr, &outBuf_))) {
                reason = "criteria out buffer create failed";
                return false;
            }
            D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_R32_UINT;
            ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = 0;
            ud.Buffer.NumElements = kWords;
            if (FAILED(device_->CreateUnorderedAccessView(outBuf_, &ud, &outUav_))) {
                reason = "criteria out UAV create failed";
                return false;
            }
        }
        // 异步 readback 环（staging；Map 全程 DONOTWAIT）
        for (int i = 0; i < kRing; ++i) {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = UINT(kWords * 4);
            bd.Usage = D3D11_USAGE_STAGING;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            if (FAILED(device_->CreateBuffer(&bd, nullptr, &staging_[i]))) {
                reason = "criteria staging create failed";
                return false;
            }
        }
        return true;
    }

    // 槽纹理（判据自持 SRV，与合成分开管）；流/代价每帧对绑定（见 dispatchPair）
    bool bindSlots(ID3D11Texture2D* const* slots, int count)
    {
        for (int i = 0; i < count && i < 8; ++i) {
            D3D11_SHADER_RESOURCE_VIEW_DESC d{};
            d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            d.Texture2D.MipLevels = 1;
            if (FAILED(device_->CreateShaderResourceView(slots[i], &d, &slotSrv_[i])))
                return false;
        }
        return true;
    }

    bool bindFlows(ID3D11Texture2D* back0, ID3D11Texture2D* fwd0, ID3D11Texture2D* back1,
                   ID3D11Texture2D* fwd1)
    {
        ID3D11Texture2D* texs[4] = {back0, fwd0, back1, fwd1};
        for (int i = 0; i < 4; ++i) {
            D3D11_SHADER_RESOURCE_VIEW_DESC d{};
            d.Format = DXGI_FORMAT_R16G16_SINT;
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            d.Texture2D.MipLevels = 1;
            if (FAILED(device_->CreateShaderResourceView(texs[i], &d, &flowSrv_[i])))
                return false;
        }
        return true;
    }

    bool bindCosts(ID3D11Texture2D* costF0, ID3D11Texture2D* costF1)
    {
        ID3D11Texture2D* texs[2] = {costF0, costF1};
        for (int i = 0; i < 2; ++i) {
            D3D11_SHADER_RESOURCE_VIEW_DESC d{};
            d.Format = DXGI_FORMAT_R8_UINT;
            d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            d.Texture2D.MipLevels = 1;
            if (FAILED(device_->CreateShaderResourceView(texs[i], &d, &costSrv_[i])))
                return false;
        }
        return true;
    }

    // 采集线程：本帧对的判据 dispatch（prev/cur 槽、本对流对、本对 cost）。
    // 前缀零清（小 buffer 走 UpdateSubstitute 清零成本高——用 fillUav 序列：
    // Direct 清零 UAV buffer 需要 dispatch 或 Copy——这里用一次性 16×0 的
    // CPU buffer CopyResource 覆盖（staging→default 的 copy 合法）。
    bool dispatchPair(int prevSlot, int curSlot, int pairIdx, int64_t tA = 0, int64_t tB = 0,
                      uint64_t prevGen = 0, uint64_t curGen = 0)
    {
        if (!cs_ || !outUav_) return false;
        if (prevSlot < 0 || prevSlot > 7 || curSlot < 0 || curSlot > 7) return false;
        if (!slotSrv_[prevSlot] || !slotSrv_[curSlot]) return false;
        ID3D11DeviceContext* ctx = nullptr;
        device_->GetImmediateContext(&ctx);

        // 零清输出（16 uint）：专用 1 次 staging 清零 + copy（每帧对一次，微秒级）
        if (!zero_) {
            D3D11_BUFFER_DESC bd{};
            bd.ByteWidth = UINT(kWords * 4);
            bd.Usage = D3D11_USAGE_STAGING;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(device_->CreateBuffer(&bd, nullptr, &zero_))) {
                ctx->Release();
                return false;
            }
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(zero_, 0, D3D11_MAP_WRITE, 0, &m))) {
                std::memset(m.pData, 0, size_t(kWords * 4));
                ctx->Unmap(zero_, 0);
            }
        }
        ctx->CopyResource(outBuf_, zero_);

        ID3D11ShaderResourceView* srvs[5] = {slotSrv_[prevSlot], slotSrv_[curSlot],
                                             flowSrv_[pairIdx * 2],     // back
                                             flowSrv_[pairIdx * 2 + 1], // fwdB
                                             costSrv_[pairIdx]};
        {
            // 位型必须 uint（审阅 P0-3：shader 读 uint4，float 位型被读成 1e9：
            // inGrid 恒真（padding 越界）、cost/strongTile 阈值恒不触发）
            const uint32_t params[8] = {gridW_, gridH_, fullW_, fullH_, costHigh_,
                                        strongDiffQ20_, 0, 0};
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(cb_, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                std::memcpy(m.pData, params, sizeof(params));
                ctx->Unmap(cb_, 0);
            }
            ID3D11Buffer* cb = cb_;
            ctx->CSSetConstantBuffers(0, 1, &cb);
        }
        ctx->CSSetShader(cs_, nullptr, 0);
        ctx->CSSetShaderResources(0, 5, srvs);
        ctx->CSSetUnorderedAccessViews(0, 1, &outUav_, nullptr);
        ctx->Dispatch((gridW_ + 7) / 8, (gridH_ + 7) / 8, 1);
        ctx->CSSetShader(nullptr, nullptr, 0);
        ID3D11ShaderResourceView* nullSrvs[5] = {};
        ctx->CSSetShaderResources(0, 5, nullSrvs);
        ID3D11UnorderedAccessView* nullUav = nullptr;
        ctx->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);

        // 本拍结果拷到环槽；槽里还有没读走的结果 = 被顶替（记龄期，不再静默丢）
        const int w = int(dispatchIndex_ % uint64_t(kRing));
        if (pending_[w]) ++overwritten_;
        ctx->CopyResource(staging_[w], outBuf_);
        pending_[w] = true;
        meta_[w] = SlotMeta{tA, tB, uint32_t(prevSlot), uint32_t(curSlot), prevGen, curGen};
        ++dispatchIndex_;
        ctx->Release();
        return true;
    }

    // 未读就被新结果覆盖的包数（龄期超限；遥测 verdictStale 口径）
    uint64_t overwritten() const { return overwritten_; }

    // 非阻塞收摘要：在途槽从旧到新逐个试读，返回**最新**的就绪结果（meta 带回它
    // 所属的帧对）。途经的更旧就绪结果直接消费掉（已被更新的一包代表）。
    // GPU 一个都没完成 → false（绝不等待）。
    bool pollStats(FrameStats& out, SlotMeta* meta = nullptr)
    {
        if (!device_) return false;
        ID3D11DeviceContext* ctx = nullptr;
        device_->GetImmediateContext(&ctx);
        uint32_t w[kWords] = {};
        bool ok = false;
        SlotMeta gotMeta{};
        const uint64_t first = dispatchIndex_ > uint64_t(kRing) ? dispatchIndex_ - kRing : 0;
        for (uint64_t n = first; n < dispatchIndex_; ++n) {
            const int slot = int(n % uint64_t(kRing));
            if (!pending_[slot]) continue;
            D3D11_MAPPED_SUBRESOURCE mapped{};
            const HRESULT hr = ctx->Map(staging_[slot], 0, D3D11_MAP_READ,
                                        D3D11_MAP_DO_NOT_WAIT, &mapped);
            if (!SUCCEEDED(hr)) continue; // GPU 未完成：留在途里，下次再试
            std::memcpy(w, mapped.pData, sizeof(w));
            ctx->Unmap(staging_[slot], 0);
            pending_[slot] = false;
            gotMeta = meta_[slot];
            ok = true; // 继续扫更新的槽：新结果优先
        }
        ctx->Release();
        if (!ok) return false;
        if (meta) *meta = gotMeta;

        const float cellN = float(w[0] ? w[0] : 1);
        const float sumVx = float(int32_t(w[3])) / 256.0f;
        const float sumVy = float(int32_t(w[4])) / 256.0f;
        const float sxx = float(w[5]) / 4.0f; // q2.2（shader 侧 ×4，P2-5 降量化）
        const float syy = float(w[6]) / 4.0f;
        const float sxy = float(int32_t(w[7])) / 4.0f;

        out.maxAbsFlowPx = float(w[15]) / 16.0f;
        out.zeroRatio = float(w[2]) / cellN;
        out.costHighRatio = float(w[8]) / cellN;
        out.occlusionRatio = float(w[9]) / cellN;
        const float sampled = float(w[14] ? w[14] : 1);
        out.meanDiff = float(w[10]) / 1048576.0f / sampled;
        out.strongTileRatio = float(w[11]) / float(w[13] ? w[13] : 1);
        out.maxLuma = float(w[12]) / 65536.0f;
        // 两帧各自的亮度均值：着色器写的是每线程均值（q8.8）之和，w[14] 是线程数
        //（每组记 64）——与 meanDiff 同一个分母、同一套边缘零贡献口径
        const float meanLumaA = float(w[16]) / 256.0f / sampled;
        const float meanLumaB = float(w[17]) / 256.0f / sampled;
        out.meanLumaDelta = meanLumaB - meanLumaA;
        out.statsReady = true;

        // 杂乱度 = λ2/(λ1+λ2)：中心化二阶矩的特征值（充分统计 CPU 侧拟合）
        const float mx = sumVx / cellN;
        const float my = sumVy / cellN;
        const float cxx = sxx / cellN - mx * mx;
        const float cyy = syy / cellN - my * my;
        const float cxy = sxy / cellN - mx * my;
        const float tr = cxx + cyy;
        const float det = cxx * cyy - cxy * cxy;
        const float disc = std::sqrt(std::max(0.0f, tr * tr * 0.25f - det));
        const float l1 = tr * 0.5f + disc;
        const float l2 = std::max(0.0f, tr * 0.5f - disc);
        out.coherence = l2 / (l1 + l2 + 1e-6f);
        return true;
    }

    void destroy()
    {
        for (int i = 0; i < 8; ++i) safeRelease(slotSrv_[i]);
        for (int i = 0; i < 4; ++i) safeRelease(flowSrv_[i]);
        for (int i = 0; i < 2; ++i) safeRelease(costSrv_[i]);
        for (int i = 0; i < kRing; ++i) safeRelease(staging_[i]);
        safeRelease(zero_);
        safeRelease(outUav_);
        safeRelease(outBuf_);
        safeRelease(cb_);
        safeRelease(cs_);
        for (int i = 0; i < kRing; ++i) pending_[i] = false; // 审阅 P2-10：重建路径防残留
        dispatchIndex_ = 0;
        overwritten_ = 0;
        device_ = nullptr;
    }

private:
    ID3D11Device* device_ = nullptr;
    uint32_t fullW_ = 0, fullH_ = 0, gridW_ = 0, gridH_ = 0;
    uint8_t costHigh_ = 64;
    uint32_t strongDiffQ20_ = 50332; // 0.048 x 2^20
    ID3D11ComputeShader* cs_ = nullptr;
    ID3D11Buffer* cb_ = nullptr;
    ID3D11Buffer* outBuf_ = nullptr;
    ID3D11UnorderedAccessView* outUav_ = nullptr;
    ID3D11Buffer* zero_ = nullptr;
    static constexpr int kRing = 4; // 在途结果数（GPU 延迟上限 = 3 帧对的余量）
    ID3D11Buffer* staging_[kRing] = {};
    bool pending_[kRing] = {};
    SlotMeta meta_[kRing] = {};
    uint64_t dispatchIndex_ = 0;
    uint64_t overwritten_ = 0;
    ID3D11ShaderResourceView* slotSrv_[8] = {};
    ID3D11ShaderResourceView* flowSrv_[4] = {};
    ID3D11ShaderResourceView* costSrv_[2] = {};
};

} // namespace xs::criteria
